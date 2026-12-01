// pools_scan.cpp — zpool scrub, trim, clear, wait, history and events, the
// scan part of zpool status, and the command records of the pool history.

#include "pools.h"

#include "control_protocol.h"
#include "logger.h"

#include <chrono>
#include <cstdlib>
#include <set>
#include <thread>

namespace userzfs::daemon {

using json::Value;

namespace {

Value fromLib(char* text) {
    Value v = text ? Value::parse(text) : Value();
    uzfs_free(text);
    return v;
}

Value libFail(int rc) { return control::makeError(uzfs_last_error(), rc); }

bool sizeArg(const std::string& s, uint64_t& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || v < 0) return false;
    std::string unit(end);
    for (auto& ch : unit) ch = char(std::toupper(static_cast<unsigned char>(ch)));
    if (!unit.empty() && unit.back() == 'B') unit.pop_back();
    double mul = 1;
    if (unit == "K") mul = 1024.0;
    else if (unit == "M") mul = 1024.0 * 1024;
    else if (unit == "G") mul = 1024.0 * 1024 * 1024;
    else if (unit == "T") mul = 1024.0 * 1024 * 1024 * 1024;
    else if (!unit.empty()) return false;
    out = static_cast<uint64_t>(v * mul);
    return true;
}

// The vdev tree of a status document with the counters and trim state of
// uzfs_pool_scan_status merged in (by guid).
Value mergeVdev(const Value& v, const Value& perVdev) {
    Value out = Value::object();
    for (const auto& [k, val] : v.members()) {
        if (k == "children") continue;
        out.set(k, val);
    }
    const Value& c = perVdev.get(v.get("guid").asString());
    out.set("read_errors", c.get("read").asInt());
    out.set("write_errors", c.get("write").asInt());
    out.set("checksum_errors", c.get("cksum").asInt());
    if (c.has("repaired")) out.set("repaired", c.get("repaired").asInt());
    for (const char* k : {"trim_state", "trim_action_time", "trim_next_offset", "trim_rate", "trim_partial", "trim_secure",
                          "trim_unsupported", "trim_bytes_done", "trim_bytes_est"})
        if (c.has(k)) out.set(k, c.get(k));
    Value kids = Value::array();
    for (const Value& ch : v.get("children").items()) kids.push(mergeVdev(ch, perVdev));
    out.set("children", kids);
    return out;
}

// One line as `zpool list` shows the scan column (and the app's pool list).
std::string scanSummary(const Value& s) {
    const std::string fn = s.get("function").asString(), st = s.get("state").asString();
    if (fn == "none" || fn.empty()) return "none requested";
    if (st == "scanning") {
        if (s.get("paused").asBool()) return fn + " paused";
        const double total = double(s.get("to_examine").asInt());
        const double done = double(s.get("examined").asInt());
        char b[64];
        std::snprintf(b, sizeof b, "%s in progress, %.2f%% done", fn.c_str(), total > 0 ? std::min(100.0, done * 100 / total) : 0.0);
        return b;
    }
    if (st == "canceled") return fn + " canceled";
    return fn + " finished with " + std::to_string(s.get("errors").asInt()) + " errors";
}

} // namespace

void PoolManager::mergeScanStatus(Value& doc, uzfs_pool_t* pool) const {
    char* text = nullptr;
    if (uzfs_pool_scan_status(pool, &text) != UZFS_OK) return;
    Value s = fromLib(text);
    doc.set("scan", s.get("scan"));
    doc.set("scan_summary", scanSummary(s.get("scan")));
    doc.set("errlog", s.get("errlog"));
    doc.set("trim_active", s.get("trim_active"));
    if (doc.has("vdevs")) doc.set("vdevs", mergeVdev(doc.get("vdevs"), s.get("vdevs")));
}

uzfs_pool_t* PoolManager::poolFor(const std::string& name, bool needWritable, Value& error) const {
    auto it = m_pools.find(name);
    if (it == m_pools.end()) {
        error = control::makeError("no such pool: " + name, UZFS_ENOENT);
        return nullptr;
    }
    auto w = m_writable.find(name);
    if (needWritable && (w == m_writable.end() || !w->second)) {
        error = control::makeError("pool " + name + " is imported read-only", UZFS_EROFS);
        return nullptr;
    }
    return it->second;
}

// Waits for `activity` ("" = scrub and trim) of `name` to end, without
// holding the manager lock while waiting.
Value PoolManager::waitFor(const std::string& name, const std::string& activity) {
    for (;;) {
        int rc;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            Value err;
            uzfs_pool_t* p = poolFor(name, false, err);
            if (!p) return err;
            rc = uzfs_pool_wait(p, activity.empty() ? nullptr : activity.c_str(), 200);
        }
        if (rc == UZFS_OK) return control::makeOk();
        if (rc != UZFS_EBUSY) return libFail(rc);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

std::optional<Value> PoolManager::zpoolScan(const std::string& sub, const std::vector<std::string>& argv) {
    if (sub == "scrub") {
        // zpool scrub [-s | -p] [-w] [-e] [-C] pool...
        int action = UZFS_SCRUB_START;
        bool wait = false;
        std::vector<std::string> pools;
        for (const auto& a : argv) {
            if (a == "-s") action = UZFS_SCRUB_STOP;
            else if (a == "-p") action = UZFS_SCRUB_PAUSE;
            else if (a == "-w") wait = true;
            else if (a == "-e") return control::makeError("zpool scrub -e (error scrub) is not supported yet", UZFS_ENOTSUP);
            else if (a == "-C") return control::makeError("zpool scrub -C is not supported yet", UZFS_ENOTSUP);
            else if (!a.empty() && a[0] == '-') return control::makeError("zpool scrub: unsupported option " + a, UZFS_EINVAL);
            else pools.push_back(a);
        }
        if (pools.empty()) return control::makeError("usage: zpool scrub [-s | -p] [-w] pool ...", UZFS_EINVAL);
        for (const auto& n : pools) {
            std::lock_guard<std::mutex> lock(m_mutex);
            Value err;
            uzfs_pool_t* p = poolFor(n, true, err);
            if (!p) return err;
            if (int rc = uzfs_pool_scrub(p, action); rc != UZFS_OK)
                return control::makeError("cannot " + std::string(action == UZFS_SCRUB_START ? "scrub" : action == UZFS_SCRUB_PAUSE ? "pause scrubbing" : "cancel scrubbing") +
                                              " " + n + ": " + uzfs_last_error(), rc);
            logInfo("pool", n + (action == UZFS_SCRUB_START ? ": scrub started" : action == UZFS_SCRUB_PAUSE ? ": scrub paused" : ": scrub canceled"));
        }
        if (wait && action == UZFS_SCRUB_START)
            for (const auto& n : pools)
                if (Value r = waitFor(n, "scrub"); !r.get("ok").asBool()) return r;
        return control::makeOk();
    }

    if (sub == "trim") {
        // zpool trim [-d] [-r rate] [-c | -s] [-w] pool [device...]
        int action = UZFS_TRIM_START;
        bool wait = false, secure = false;
        uint64_t rate = 0;
        std::vector<std::string> words;
        for (size_t i = 0; i < argv.size(); ++i) {
            const std::string& a = argv[i];
            if (a == "-c" || a == "--cancel") action = UZFS_TRIM_CANCEL;
            else if (a == "-s" || a == "--suspend") action = UZFS_TRIM_SUSPEND;
            else if (a == "-w" || a == "--wait") wait = true;
            else if (a == "-d" || a == "--secure") secure = true;
            else if ((a == "-r" || a == "--rate") && i + 1 < argv.size()) {
                if (!sizeArg(argv[++i], rate)) return control::makeError("invalid trim rate '" + argv[i] + "'", UZFS_EINVAL);
            } else if (!a.empty() && a[0] == '-') return control::makeError("zpool trim: unsupported option " + a, UZFS_EINVAL);
            else words.push_back(a);
        }
        if (words.empty()) return control::makeError("usage: zpool trim [-dw] [-r rate] [-c | -s] pool [device ...]", UZFS_EINVAL);
        const std::string name = words[0];
        std::vector<const char*> devs;
        for (size_t i = 1; i < words.size(); ++i) devs.push_back(words[i].c_str());
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            Value err;
            uzfs_pool_t* p = poolFor(name, true, err);
            if (!p) return err;
            if (int rc = uzfs_pool_trim(p, action, devs.data(), devs.size(), rate, secure ? 1 : 0); rc != UZFS_OK) return libFail(rc);
        }
        if (wait && action == UZFS_TRIM_START)
            if (Value r = waitFor(name, "trim"); !r.get("ok").asBool()) return r;
        return control::makeOk();
    }

    if (sub == "clear") {
        // zpool clear [-F [-n]] [--power] pool [device]
        std::vector<std::string> words;
        for (const auto& a : argv) {
            if (a == "-F" || a == "-n" || a == "-X" || a == "--power") continue;   // nothing to rewind: the pool is open
            if (!a.empty() && a[0] == '-') return control::makeError("zpool clear: unsupported option " + a, UZFS_EINVAL);
            words.push_back(a);
        }
        if (words.empty() || words.size() > 2) return control::makeError("usage: zpool clear [-F [-n]] pool [device]", UZFS_EINVAL);
        std::lock_guard<std::mutex> lock(m_mutex);
        Value err;
        uzfs_pool_t* p = poolFor(words[0], false, err);
        if (!p) return err;
        if (int rc = uzfs_pool_clear(p, words.size() == 2 ? words[1].c_str() : nullptr); rc != UZFS_OK) return libFail(rc);
        return control::makeOk();
    }

    if (sub == "history") {
        // zpool history [-il] [pool]...  (-i and -l are the client's to apply)
        std::vector<std::string> pools;
        for (const auto& a : argv) {
            if (a == "-i" || a == "-l" || a == "-il" || a == "-li") continue;
            if (!a.empty() && a[0] == '-') return control::makeError("zpool history: unsupported option " + a, UZFS_EINVAL);
            pools.push_back(a);
        }
        if (pools.empty()) pools = imported();
        Value list = Value::array();
        for (const auto& n : pools) {
            std::lock_guard<std::mutex> lock(m_mutex);
            Value err;
            uzfs_pool_t* p = poolFor(n, false, err);
            if (!p) return err;
            char* text = nullptr;
            if (int rc = uzfs_pool_history(p, &text); rc != UZFS_OK) return libFail(rc);
            Value doc = fromLib(text);
            Value e = Value::object();
            e.set("pool", n);
            e.set("records", doc.get("records"));
            list.push(e);
        }
        Value r = Value::object();
        r.set("history", list);
        return control::makeOk(r);
    }

    if (sub == "wait") {
        // zpool wait [-Hp] [-T d|u] [-t activity[,activity]...] pool [interval]
        std::vector<std::string> activities, words;
        for (size_t i = 0; i < argv.size(); ++i) {
            const std::string& a = argv[i];
            if (a == "-t" && i + 1 < argv.size()) {
                const std::string& v = argv[++i];
                size_t s = 0;
                while (s <= v.size()) {
                    size_t c = v.find(',', s);
                    activities.push_back(v.substr(s, c == std::string::npos ? std::string::npos : c - s));
                    if (c == std::string::npos) break;
                    s = c + 1;
                }
            } else if (a == "-T" && i + 1 < argv.size()) {
                ++i;
            } else if (a == "-H" || a == "-p" || a == "-Hp" || a == "-pH") {
                continue;
            } else if (!a.empty() && a[0] == '-') {
                return control::makeError("zpool wait: unsupported option " + a, UZFS_EINVAL);
            } else {
                words.push_back(a);
            }
        }
        if (words.empty()) return control::makeError("usage: zpool wait [-t activity[,...]] pool", UZFS_EINVAL);
        static const std::set<std::string> kActivities = {"discard", "free", "initialize", "replace", "remove",
                                                          "resilver", "scrub", "trim", "raidz_expand"};
        for (const auto& a : activities)
            if (!kActivities.count(a)) return control::makeError("invalid activity '" + a + "'", UZFS_EINVAL);
        if (activities.empty()) activities = {""};
        for (const auto& a : activities)
            if (Value r = waitFor(words[0], a); !r.get("ok").asBool()) return r;
        return control::makeOk();
    }

    if (sub == "events") {
        // zpool events [-vHf [pool] | -c]
        bool clear = false;
        std::string pool;
        for (const auto& a : argv) {
            if (a == "-c") clear = true;
            else if (a == "-f") return control::makeError("zpool events -f (follow) is not supported by the control protocol", UZFS_ENOTSUP);
            else if (!a.empty() && a[0] == '-') continue;   // -v, -H: formatting
            else pool = a;
        }
        if (!pool.empty() && !clear) {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_pools.count(pool)) return control::makeError("no such pool: " + pool, UZFS_ENOENT);
        }
        char* text = nullptr;
        if (int rc = uzfs_events(&text, clear ? 1 : 0); rc != UZFS_OK) return libFail(rc);
        Value doc = fromLib(text);
        Value list = Value::array();
        for (const Value& e : doc.get("events").items())
            if (pool.empty() || e.get("pool").asString() == pool) list.push(e);
        Value r = Value::object();
        if (clear) r.set("cleared", static_cast<long long>(doc.get("events").items().size()));
        else r.set("events", list);
        return control::makeOk(r);
    }
    return std::nullopt;
}

void PoolManager::logHistory(const std::string& group, const std::string& sub, const std::vector<std::string>& argv,
                             const Value& result) {
    // Administrative commands get a command record (S08 §3.6), as the stock
    // tools write them; queries do not.
    static const std::set<std::string> kZpool = {"create", "import", "scrub", "trim", "clear", "set", "upgrade", "add",
                                                 "attach", "detach", "online", "offline", "reguid", "initialize",
                                                 "remove", "replace", "resilver", "checkpoint"};
    static const std::set<std::string> kZfs = {"create", "destroy", "snapshot", "snap", "rollback", "clone", "promote",
                                               "rename", "set", "inherit", "hold", "release", "upgrade", "receive",
                                               "recv", "bookmark", "allow", "unallow", "redact"};
    if (!result.get("ok").asBool()) return;
    if (group == "zpool" ? !kZpool.count(sub) : !kZfs.count(sub)) return;
    std::string cmd = group + " " + sub;
    for (const auto& a : argv) cmd += " " + a;
    std::vector<std::string> targets;
    if (group == "zpool" && sub == "import") {
        for (const Value& n : result.get("result").get("imported").items()) targets.push_back(n.get("name").asString());
        for (const Value& n : result.get("imported").items()) targets.push_back(n.get("name").asString());
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    if (targets.empty()) {
        for (const auto& a : argv) {
            if (a.empty() || a[0] == '-') continue;
            const std::string pool = a.substr(0, a.find_first_of("/@"));
            auto w = m_writable.find(pool);
            if (m_pools.count(pool) && w != m_writable.end() && w->second) {
                targets.push_back(pool);
                break;
            }
        }
    }
    for (const auto& t : targets) {
        auto it = m_pools.find(t);
        auto w = m_writable.find(t);
        if (it == m_pools.end() || w == m_writable.end() || !w->second) continue;
        if (uzfs_pool_log_command(it->second, cmd.c_str()) != UZFS_OK)
            logWarn("pool", t + ": history record not written: " + uzfs_last_error());
    }
}

} // namespace userzfs::daemon
