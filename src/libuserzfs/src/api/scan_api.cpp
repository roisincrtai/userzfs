// scan_api.cpp — scrub, trim, wait, clear, history, scan status and events
// in the C ABI (specs S22, S23, S08 §3.6).

#include "userzfs.h"

#include "../dmu/objset.h"
#include "../dsl/history.h"
#include "../dsl/pool_view.h"
#include "../dsl/writable_pool.h"
#include "../scan/events.h"
#include "../scan/scrub.h"
#include "../scan/trim.h"
#include "../zap/zap.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>

int uzfsFail(int code, std::string detail);
bool uzfsInitialized();
void uzfsLog(int level, const char* subsystem, const std::string& msg);
userzfs::dsl::WritablePool* uzfsPoolWriter(uzfs_pool_t* p);
userzfs::dsl::PoolView* uzfsPoolView(uzfs_pool_t* p);
std::mutex* uzfsPoolMutex(uzfs_pool_t* p);

using namespace userzfs;

namespace {

// A small JSON writer for the documents of this file.
class Json {
public:
    Json& key(const std::string& k) {
        comma();
        str(k);
        m_out += ':';
        m_afterKey = true;
        return *this;
    }
    Json& value(const std::string& v) { comma(); str(v); return *this; }
    Json& value(const char* v) { return value(std::string(v)); }
    Json& value(uint64_t v) { comma(); m_out += std::to_string(v); return *this; }
    Json& value(int64_t v) { comma(); m_out += std::to_string(v); return *this; }
    Json& value(bool v) { comma(); m_out += v ? "true" : "false"; return *this; }
    Json& beginObject() { comma(); m_out += '{'; m_first = true; return *this; }
    Json& endObject() { m_out += '}'; m_first = false; return *this; }
    Json& beginArray() { comma(); m_out += '['; m_first = true; return *this; }
    Json& endArray() { m_out += ']'; m_first = false; return *this; }
    template <class T> Json& field(const std::string& k, const T& v) { key(k); return value(v); }
    const std::string& text() const { return m_out; }

private:
    void comma() {
        if (m_afterKey) { m_afterKey = false; return; }
        if (!m_first) m_out += ',';
        m_first = false;
    }
    void str(const std::string& s) {
        m_out += '"';
        for (unsigned char c : s) {
            switch (c) {
            case '"': m_out += "\\\""; break;
            case '\\': m_out += "\\\\"; break;
            case '\n': m_out += "\\n"; break;
            case '\t': m_out += "\\t"; break;
            case '\r': m_out += "\\r"; break;
            default:
                if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); m_out += b; }
                else m_out += char(c);
            }
        }
        m_out += '"';
    }
    std::string m_out;
    bool m_first = true, m_afterKey = false;
};

int give(const Json& j, char** out) {
    if (!out) return uzfsFail(UZFS_EINVAL, "out_json missing");
    *out = static_cast<char*>(std::malloc(j.text().size() + 1));
    if (!*out) return uzfsFail(UZFS_ENOMEM, "out of memory");
    std::memcpy(*out, j.text().c_str(), j.text().size() + 1);
    return UZFS_OK;
}

int fail(const Error& e) { return uzfsFail(e.code, e.message); }

void nvToJson(Json& j, const codec::NvList& nv) {
    j.beginObject();
    for (const auto& p : nv.pairs()) {
        j.key(p.name);
        std::visit([&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::monostate>) j.value(true);
            else if constexpr (std::is_same_v<T, int64_t>) j.value(v);
            else if constexpr (std::is_same_v<T, uint64_t>) j.value(v);
            else if constexpr (std::is_same_v<T, double>) j.value(std::to_string(v));
            else if constexpr (std::is_same_v<T, std::string>) j.value(v);
            else if constexpr (std::is_same_v<T, std::shared_ptr<codec::NvList>>) {
                if (v) nvToJson(j, *v);
                else j.beginObject().endObject();
            } else if constexpr (std::is_same_v<T, std::vector<codec::NvList>>) {
                j.beginArray();
                for (const auto& x : v) nvToJson(j, x);
                j.endArray();
            } else {
                j.beginArray();
                for (const auto& x : v) {
                    if constexpr (std::is_same_v<std::decay_t<decltype(x)>, std::string>) j.value(x);
                    else if constexpr (std::is_same_v<std::decay_t<decltype(x)>, int64_t>) j.value(int64_t(x));
                    else j.value(uint64_t(x));
                }
                j.endArray();
            }
        }, p.value);
    }
    j.endObject();
}

const char* scanStateName(uint64_t s) {
    switch (s) {
    case scan::kStateScanning: return "scanning";
    case scan::kStateFinished: return "finished";
    case scan::kStateCanceled: return "canceled";
    default: return "none";
    }
}

const char* scanFunctionName(uint64_t f) {
    switch (f) {
    case scan::kFuncScrub: return "scrub";
    case scan::kFuncResilver: return "resilver";
    default: return "none";
    }
}

const char* trimStateName(uint64_t s) {
    switch (s) {
    case scan::kTrimActive: return "active";
    case scan::kTrimCanceled: return "canceled";
    case scan::kTrimSuspended: return "suspended";
    case scan::kTrimComplete: return "complete";
    default: return "none";
    }
}

void writeScan(Json& j, scan::ScanPhys p, bool active, bool paused) {
    j.key("scan").beginObject();
    j.field("function", scanFunctionName(p.function())).field("state", scanStateName(p.state()));
    j.field("paused", paused).field("active", active);
    j.field("start_time", p.startTime()).field("end_time", p.endTime());
    j.field("to_examine", p.toExamine()).field("examined", p.examined()).field("skipped", p.skipped());
    j.field("repaired", p.repaired()).field("errors", p.errors());
    j.field("min_txg", p.lower()).field("max_txg", p.upper()).field("flags", p.flags());
}

// The scan record of a read-only pool (S22 §3.2), from its MOS.
bool readOnlyScan(dsl::PoolView& v, scan::ScanPhys& out, uint64_t& lastScrubbed) {
    auto d = v.mos().dnode(1);
    if (!d) return false;
    auto z = zap::Zap::open(*d);
    if (!z) return false;
    if (auto l = z->lookupUint64("last_scrubbed_txg")) lastScrubbed = *l;
    auto e = z->lookup("scan");
    if (!e) return false;
    for (size_t i = 0; i < 24 && i < e->values.size(); ++i) out.w[i] = e->values[i];
    if (e->values.size() == 25) out.w[23] = e->values[24];
    return true;
}

} // namespace

extern "C" {

int uzfs_pool_scrub(uzfs_pool_t* pool, int action) {
    dsl::WritablePool* w = uzfsPoolWriter(pool);
    if (!pool) return uzfsFail(UZFS_EINVAL, "pool handle missing");
    if (!w) return uzfsFail(UZFS_EROFS, "pool is imported read-only");
    Result<void> r = action == UZFS_SCRUB_PAUSE  ? w->scanEngine().pause()
                     : action == UZFS_SCRUB_STOP ? w->scanEngine().cancel()
                                                 : w->scanEngine().start();
    if (!r) return fail(r.error());
    uzfsLog(UZFS_LOG_INFO, "scan", w->name() + (action == UZFS_SCRUB_PAUSE ? ": scrub paused" : action == UZFS_SCRUB_STOP ? ": scrub canceled" : ": scrub started"));
    return UZFS_OK;
}

int uzfs_pool_trim(uzfs_pool_t* pool, int action, const char* const* devices, size_t ndevices, uint64_t rate, int secure) {
    dsl::WritablePool* w = uzfsPoolWriter(pool);
    if (!pool) return uzfsFail(UZFS_EINVAL, "pool handle missing");
    if (!w) return uzfsFail(UZFS_EROFS, "pool is imported read-only");
    std::vector<std::string> devs;
    for (size_t i = 0; i < ndevices; ++i)
        if (devices && devices[i] && *devices[i]) devs.emplace_back(devices[i]);
    scan::TrimOptions o;
    o.rate = rate;
    o.secure = secure != 0;
    Result<void> r = action == UZFS_TRIM_SUSPEND  ? w->trimEngine().suspend(devs)
                     : action == UZFS_TRIM_CANCEL ? w->trimEngine().cancel(devs)
                                                  : w->trimEngine().start(devs, o);
    if (!r) return fail(r.error());
    return UZFS_OK;
}

int uzfs_pool_wait(uzfs_pool_t* pool, const char* activity, uint64_t timeout_ms) {
    if (!pool) return uzfsFail(UZFS_EINVAL, "pool handle missing");
    dsl::WritablePool* w = uzfsPoolWriter(pool);
    if (!w) return UZFS_OK;   // read-only pools run nothing
    const std::string a = activity ? activity : "";
    if (!a.empty() && a != "scrub" && a != "trim" && a != "resilver" && a != "initialize" && a != "free" &&
        a != "remove" && a != "replace" && a != "discard" && a != "raidz_expand")
        return uzfsFail(UZFS_EINVAL, "invalid activity '" + a + "'");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    auto left = [&]() -> uint64_t {
        if (timeout_ms == 0) return 0;
        auto d = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        return d > 0 ? uint64_t(d) : 1;
    };
    if (a.empty() || a == "scrub")
        if (!w->scanEngine().wait(left())) return uzfsFail(UZFS_EBUSY, "scrub still running");
    if (a.empty() || a == "trim")
        if (!w->trimEngine().wait(left())) return uzfsFail(UZFS_EBUSY, "trim still running");
    return UZFS_OK;
}

int uzfs_pool_clear(uzfs_pool_t* pool, const char* device) {
    if (!pool) return uzfsFail(UZFS_EINVAL, "pool handle missing");
    dsl::WritablePool* w = uzfsPoolWriter(pool);
    if (!w) return UZFS_OK;   // no counters are kept for read-only pools
    if (!device || !*device) {
        w->scanEngine().clearCounters(0);
        return UZFS_OK;
    }
    // A device and everything below it.
    const std::string d = device;
    vdev::Vdev* hit = nullptr;
    std::function<void(vdev::Vdev&)> find = [&](vdev::Vdev& v) {
        const std::string& p = v.state().path;
        const std::string base = p.substr(p.find_last_of('/') == std::string::npos ? 0 : p.find_last_of('/') + 1);
        const std::string label = v.typeName() + "-" + std::to_string(v.id());
        if ((!p.empty() && (p == d || base == d)) || std::to_string(v.guid()) == d || label == d) hit = &v;
        for (const auto& c : v.children()) find(*c);
    };
    find(w->root());
    if (!hit) return uzfsFail(UZFS_ENOENT, "no such device in pool: " + d);
    std::function<void(vdev::Vdev&)> clear = [&](vdev::Vdev& v) {
        w->scanEngine().clearCounters(v.guid());
        for (const auto& c : v.children()) clear(*c);
    };
    clear(*hit);
    return UZFS_OK;
}

int uzfs_pool_history(uzfs_pool_t* pool, char** out_json) {
    if (!pool) return uzfsFail(UZFS_EINVAL, "pool handle missing");
    Result<std::vector<codec::NvList>> records = std::vector<codec::NvList>{};
    if (dsl::WritablePool* w = uzfsPoolWriter(pool)) {
        records = w->history();
    } else if (dsl::PoolView* v = uzfsPoolView(pool)) {
        std::lock_guard<std::mutex> lock(*uzfsPoolMutex(pool));
        auto d = v->mos().dnode(1);
        if (!d) return fail(d.error());
        auto z = zap::Zap::open(*d);
        if (!z) return fail(z.error());
        auto obj = z->lookupUint64("history");
        if (obj) records = dsl::history::read(v->mos(), *obj);
    }
    if (!records) return fail(records.error());
    Json j;
    j.beginObject().key("records").beginArray();
    for (const auto& r : *records) nvToJson(j, r);
    j.endArray().endObject();
    return give(j, out_json);
}

int uzfs_pool_log_command(uzfs_pool_t* pool, const char* command) {
    if (!pool || !command) return uzfsFail(UZFS_EINVAL, "pool and command are required");
    dsl::WritablePool* w = uzfsPoolWriter(pool);
    if (!w) return uzfsFail(UZFS_EROFS, "pool is imported read-only");
    auto r = w->logCommand(command);
    if (!r) return fail(r.error());
    return UZFS_OK;
}

int uzfs_pool_scan_status(uzfs_pool_t* pool, char** out_json) {
    if (!pool) return uzfsFail(UZFS_EINVAL, "pool handle missing");
    Json j;
    j.beginObject();
    dsl::WritablePool* w = uzfsPoolWriter(pool);
    if (!w) {
        scan::ScanPhys p;
        uint64_t last = 0;
        if (dsl::PoolView* v = uzfsPoolView(pool)) {
            std::lock_guard<std::mutex> lock(*uzfsPoolMutex(pool));
            readOnlyScan(*v, p, last);
        }
        const bool active = p.state() == scan::kStateScanning;
        writeScan(j, p, active, active && (p.flags() & scan::kFlagPaused));
        j.field("last_scrubbed_txg", last);
        j.endObject();
        j.key("errlog").beginObject().field("count", uint64_t(0)).key("entries").beginArray().endArray().endObject();
        j.key("vdevs").beginObject().endObject();
        j.field("trim_active", false);
        j.endObject();
        return give(j, out_json);
    }
    scan::ScanStatus s = w->scanEngine().status();
    writeScan(j, s.phys, s.active, s.paused);
    j.field("running", w->scanEngine().running());
    j.field("paused_since", s.pausedSince).field("pass_start", s.passStart);
    j.field("pass_examined", s.passExamined).field("pass_issued", s.passIssued).field("issued", s.issued);
    j.field("last_scrubbed_txg", s.lastScrubbedTxg);
    j.endObject();
    j.key("errlog").beginObject().field("count", s.errlogEntries).key("entries").beginArray();
    for (const auto& e : s.errlog) j.value(e);
    j.endArray().endObject();
    const auto counters = w->scanEngine().counters();
    const auto trims = w->trimEngine().status();
    std::map<uint64_t, bool> guids;
    for (const auto& [g, c] : counters) guids[g] = true;
    for (const auto& t : trims) guids[t.guid] = true;
    j.key("vdevs").beginObject();
    for (const auto& [g, unused] : guids) {
        (void)unused;
        j.key(std::to_string(g)).beginObject();
        auto c = counters.count(g) ? counters.at(g) : scan::VdevCounters{};
        j.field("read", c.read).field("write", c.write).field("cksum", c.cksum).field("repaired", c.repaired);
        for (const auto& t : trims) {
            if (t.guid != g) continue;
            j.field("trim_state", trimStateName(t.state)).field("trim_action_time", t.actionTime);
            j.field("trim_next_offset", t.nextOffset).field("trim_rate", t.rate);
            j.field("trim_partial", t.partial).field("trim_secure", t.secure).field("trim_unsupported", t.unsupported);
            j.field("trim_bytes_done", t.bytesDone).field("trim_bytes_est", t.bytesEstimated);
        }
        j.endObject();
    }
    j.endObject();
    j.field("trim_active", w->trimEngine().running());
    j.endObject();
    return give(j, out_json);
}

int uzfs_events(char** out_json, int clear) {
    auto list = scan::events::list();
    if (clear) scan::events::clear();
    Json j;
    j.beginObject().key("events").beginArray();
    for (const auto& e : list) {
        j.beginObject();
        j.field("eid", e.eid).field("time", e.timeSec).field("nsec", e.timeNsec).field("class", e.cls).field("pool", e.pool);
        j.key("fields").beginObject();
        for (const auto& [k, v] : e.fields) j.field(k, v);
        j.endObject();
        j.endObject();
    }
    j.endArray().endObject();
    return give(j, out_json);
}

} // extern "C"
