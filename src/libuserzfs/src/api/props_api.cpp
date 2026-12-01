// props_api.cpp — dataset and pool properties, features and upgrade in the
// C ABI (spec S20, S03).

#include "userzfs.h"

#include "../codec/features.h"
#include "../dsl/pool_view.h"
#include "../dsl/properties.h"
#include "../dsl/writable_pool.h"
#include "../vdev/vdev.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

int uzfsFail(int code, std::string detail);
bool uzfsInitialized();
void uzfsLog(int level, const char* subsystem, const std::string& msg);
userzfs::dsl::WritablePool* uzfsPoolWriter(uzfs_pool_t* p);
userzfs::dsl::PoolView* uzfsPoolView(uzfs_pool_t* p);
std::mutex* uzfsPoolMutex(uzfs_pool_t* p);

using namespace userzfs;

namespace {

std::string jsonString(const std::string& s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\t': out += "\\t"; break;
        case '\r': out += "\\r"; break;
        default:
            if (c < 0x20) {
                char b[8];
                std::snprintf(b, sizeof b, "\\u%04x", c);
                out += b;
            } else {
                out += char(c);
            }
        }
    }
    return out + "\"";
}

int give(const std::string& text, char** out) {
    if (!out) return uzfsFail(UZFS_EINVAL, "out_json missing");
    *out = static_cast<char*>(std::malloc(text.size() + 1));
    if (!*out) return uzfsFail(UZFS_ENOMEM, "out of memory");
    std::memcpy(*out, text.c_str(), text.size() + 1);
    return UZFS_OK;
}

std::vector<std::string> splitCommas(const char* s) {
    std::vector<std::string> out;
    if (!s || !*s) return out;
    std::string t(s);
    size_t start = 0;
    for (;;) {
        size_t c = t.find(',', start);
        std::string part = t.substr(start, c == std::string::npos ? std::string::npos : c - start);
        if (!part.empty()) out.push_back(part);
        if (c == std::string::npos) break;
        start = c + 1;
    }
    return out;
}

Result<std::vector<std::pair<std::string, std::string>>> assignments(const char* const* a, size_t n) {
    std::vector<std::pair<std::string, std::string>> out;
    for (size_t i = 0; i < n; ++i) {
        if (!a || !a[i]) return makeError(UZFS_EINVAL, "assignment missing");
        std::string s(a[i]);
        auto eq = s.find('=');
        if (eq == std::string::npos || eq == 0) return makeError(UZFS_EINVAL, "'" + s + "' is not of the form property=value");
        out.emplace_back(s.substr(0, eq), s.substr(eq + 1));
    }
    return out;
}

std::string propsJson(const std::string& owner, const std::vector<dsl::props::PropValue>& list) {
    std::string j = "{\"properties\":[";
    bool first = true;
    for (const auto& p : list) {
        if (!first) j += ",";
        first = false;
        j += "{\"name\":" + jsonString(owner) + ",\"property\":" + jsonString(p.property) + ",\"value\":" + jsonString(p.value) +
             ",\"parsable\":" + jsonString(p.parsable) + ",\"source\":" + jsonString(p.source) + "}";
    }
    return j + "]}";
}

// Health of a vdev subtree, as zpool prints it.
std::string health(const vdev::Vdev& v) {
    using vdev::VdevKind;
    switch (v.kind()) {
    case VdevKind::Disk:
    case VdevKind::File: return v.state().open ? "ONLINE" : "UNAVAIL";
    case VdevKind::Hole: return "ONLINE";
    case VdevKind::Missing: return "UNAVAIL";
    default: break;
    }
    int down = 0, degraded = 0;
    for (const auto& c : v.children()) {
        std::string h = health(*c);
        if (h == "UNAVAIL" || h == "FAULTED") ++down;
        else if (h == "DEGRADED") ++degraded;
    }
    const int n = int(v.children().size());
    int tolerated = 0;
    if (v.kind() == VdevKind::Mirror) tolerated = n - 1;
    else if (v.kind() == VdevKind::Raidz) tolerated = v.nparity();
    if (v.kind() == VdevKind::Root) return down ? "UNAVAIL" : degraded ? "DEGRADED" : "ONLINE";
    if (down > tolerated) return "UNAVAIL";
    if (down || degraded) return "DEGRADED";
    return "ONLINE";
}

int failWith(const Error& e) { return uzfsFail(e.code, e.message); }

} // namespace

extern "C" {

int uzfs_dataset_props_get(uzfs_pool_t* pool, const char* dataset, const char* props, char** out_json) {
    if (!pool || !dataset) return uzfsFail(UZFS_EINVAL, "pool and dataset are required");
    std::vector<std::string> names = splitCommas(props);
    if (auto* w = uzfsPoolWriter(pool)) {
        auto r = w->getProperties(dataset, names);
        if (!r) return failWith(r.error());
        return give(propsJson(dataset, *r), out_json);
    }
    auto* v = uzfsPoolView(pool);
    if (!v) return uzfsFail(UZFS_EINVAL, "pool handle missing");
    std::lock_guard<std::mutex> lock(*uzfsPoolMutex(pool));
    auto mos = dsl::props::readerFor(*v);
    auto pc = dsl::props::contextFor(*v, *mos);
    if (!pc) return failWith(pc.error());
    auto info = v->dataset(dataset);
    if (!info) return failWith(info.error());
    dsl::props::DatasetRef ref;
    ref.name = info->name;
    ref.dirObj = info->directory;
    ref.dsObj = info->object;
    ref.snapshot = info->kind == dsl::DatasetKind::Snapshot;
    ref.volume = info->kind == dsl::DatasetKind::Volume || info->volumeSnapshot;
    ref.volsize = info->volsize;
    ref.volblocksize = info->volblocksize;
    auto r = dsl::props::getDatasetProperties(*mos, *pc, ref, names);
    if (!r) return failWith(r.error());
    return give(propsJson(dataset, *r), out_json);
}

int uzfs_dataset_props_set(uzfs_pool_t* pool, const char* dataset, const char* const* assigns, size_t n) {
    if (!pool || !dataset) return uzfsFail(UZFS_EINVAL, "pool and dataset are required");
    auto* w = uzfsPoolWriter(pool);
    if (!w) return uzfsFail(UZFS_EROFS, "pool is imported read-only");
    auto a = assignments(assigns, n);
    if (!a) return failWith(a.error());
    auto r = w->setProperties(dataset, *a);
    if (!r) return failWith(r.error());
    std::string joined;
    for (const auto& [k, val] : *a) joined += (joined.empty() ? "" : " ") + k + "=" + val;
    uzfsLog(UZFS_LOG_INFO, "pool", std::string("set ") + joined + " on " + dataset);
    return UZFS_OK;
}

int uzfs_dataset_prop_inherit(uzfs_pool_t* pool, const char* dataset, const char* prop, int recursive, int received) {
    if (!pool || !dataset || !prop) return uzfsFail(UZFS_EINVAL, "pool, dataset and property are required");
    auto* w = uzfsPoolWriter(pool);
    if (!w) return uzfsFail(UZFS_EROFS, "pool is imported read-only");
    auto r = w->inheritProperty(dataset, prop, recursive != 0, received != 0);
    if (!r) return failWith(r.error());
    uzfsLog(UZFS_LOG_INFO, "pool", std::string("inherit ") + prop + " on " + dataset);
    return UZFS_OK;
}

int uzfs_pool_props_get(uzfs_pool_t* pool, const char* props, char** out_json) {
    if (!pool) return uzfsFail(UZFS_EINVAL, "pool handle missing");
    std::vector<std::string> names = splitCommas(props);
    if (auto* w = uzfsPoolWriter(pool)) {
        auto r = w->poolProperties(names, health(w->root()));
        if (!r) return failWith(r.error());
        return give(propsJson(w->name(), *r), out_json);
    }
    auto* v = uzfsPoolView(pool);
    if (!v) return uzfsFail(UZFS_EINVAL, "pool handle missing");
    std::lock_guard<std::mutex> lock(*uzfsPoolMutex(pool));
    auto mos = dsl::props::readerFor(*v);
    auto in = dsl::props::poolInputFor(*v, *mos);
    if (!in) return failWith(in.error());
    in->health = health(v->reader().root());
    uint64_t size = 0;
    for (const auto& c : v->reader().root().children()) size += c->asize();
    in->size = size;
    in->haveSize = true;
    auto r = dsl::props::getPoolProperties(*in, names);
    if (!r) return failWith(r.error());
    return give(propsJson(v->name(), *r), out_json);
}

int uzfs_pool_props_set(uzfs_pool_t* pool, const char* const* assigns, size_t n) {
    if (!pool) return uzfsFail(UZFS_EINVAL, "pool handle missing");
    auto* w = uzfsPoolWriter(pool);
    if (!w) return uzfsFail(UZFS_EROFS, "pool is imported read-only");
    auto a = assignments(assigns, n);
    if (!a) return failWith(a.error());
    auto r = w->setPoolProperties(*a);
    if (!r) return failWith(r.error());
    std::string joined;
    for (const auto& [k, val] : *a) joined += (joined.empty() ? "" : " ") + k + "=" + val;
    uzfsLog(UZFS_LOG_INFO, "pool", w->name() + ": set " + joined);
    return UZFS_OK;
}

int uzfs_pool_features(uzfs_pool_t* pool, char** out_json) {
    if (!pool) return uzfsFail(UZFS_EINVAL, "pool handle missing");
    std::vector<std::pair<std::string, std::string>> states;
    if (auto* w = uzfsPoolWriter(pool)) {
        states = w->featureStates();
    } else if (auto* v = uzfsPoolView(pool)) {
        std::lock_guard<std::mutex> lock(*uzfsPoolMutex(pool));
        for (const auto& f : codec::featureTable()) {
            auto it = v->features().find(std::string(f.name));
            states.emplace_back(std::string(f.name), it == v->features().end() ? "disabled" : it->second ? "active" : "enabled");
        }
    } else {
        return uzfsFail(UZFS_EINVAL, "pool handle missing");
    }
    std::string j = "{\"features\":[";
    bool first = true;
    for (const auto& [name, st] : states) {
        const auto* f = codec::featureByName(name);
        if (!first) j += ",";
        first = false;
        j += "{\"name\":" + jsonString(name) + ",\"guid\":" + jsonString(f ? std::string(f->guid) : name) +
             ",\"state\":" + jsonString(st) + ",\"upgrade\":" + ((f && !(f->flags & codec::kFeatureNoUpgrade)) ? "true" : "false") + "}";
    }
    return give(j + "]}", out_json);
}

int uzfs_pool_upgrade(uzfs_pool_t* pool, char** out_json) {
    if (!pool) return uzfsFail(UZFS_EINVAL, "pool handle missing");
    auto* w = uzfsPoolWriter(pool);
    if (!w) return uzfsFail(UZFS_EROFS, "pool is imported read-only");
    auto r = w->upgradeFeatures();
    if (!r) return failWith(r.error());
    std::string j = "{\"enabled\":[";
    for (size_t i = 0; i < r->size(); ++i) j += (i ? "," : "") + jsonString((*r)[i]);
    j += "]}";
    uzfsLog(UZFS_LOG_INFO, "pool", w->name() + ": upgraded (" + std::to_string(r->size()) + " features enabled)");
    if (out_json) return give(j, out_json);
    return UZFS_OK;
}

int uzfs_volume_create_ex(uzfs_pool_t* pool, const char* name, uint64_t volsize, uint32_t volblocksize, int sparse,
                          const char* const* props, size_t nprops) {
    if (!pool || !name) return uzfsFail(UZFS_EINVAL, "pool and name are required");
    auto* w = uzfsPoolWriter(pool);
    if (!w) return uzfsFail(UZFS_EROFS, "pool is imported read-only");
    auto a = assignments(props, nprops);
    if (!a) return failWith(a.error());
    dsl::WritablePool::VolumeOptions o;
    o.sparse = sparse != 0;
    o.props = *a;
    auto r = w->createVolume(name, volsize, volblocksize ? volblocksize : 16384, o);
    if (!r) return failWith(r.error());
    uzfsLog(UZFS_LOG_INFO, "pool", std::string("created volume ") + name + (sparse ? " (sparse)" : ""));
    return UZFS_OK;
}

} // extern "C"
