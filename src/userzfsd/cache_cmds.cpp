// cache_cmds.cpp — cache commands of userzfsd: tunables, arcstats, the
// cache summary of daemon.status, and zpool add/remove of cache devices.

#include "daemon.h"
#include "pools.h"

#include "control_protocol.h"
#include "logger.h"
#include "userzfs.h"
#include "yaml.h"

#include <algorithm>

namespace userzfs::daemon {

namespace {

using json::Value;

Value fromLib(char* text) {
    Value v = text ? Value::parse(text) : Value();
    uzfs_free(text);
    return v;
}

Value libError(int rc) { return control::makeError(uzfs_last_error(), rc); }

// A tunable value from the request: a number, or a string with a size
// suffix ("4G").
bool valueOf(const Value& v, unsigned long long& out, std::string& err) {
    if (v.isNumber()) {
        if (v.asInt() < 0) { err = "value must not be negative"; return false; }
        out = static_cast<unsigned long long>(v.asInt());
        return true;
    }
    if (v.isString()) {
        try {
            out = yaml::Node::scalar(v.asString(), 0).asSize();
            return true;
        } catch (const std::exception& e) {
            err = e.what();
            return false;
        }
    }
    err = "value missing";
    return false;
}

} // namespace

bool Daemon::applyTunables() {
    for (const TunableSetting& t : m_config.tunables) {
        const int rc = uzfs_tunable_set(t.name.c_str(), t.value);
        if (rc != UZFS_OK) {
            logError("daemon", m_config.path + ": line " + std::to_string(t.line) + ": tunables." + t.name + ": " +
                                   uzfs_last_error());
            return false;
        }
        logInfo("cache", "tunable " + t.name + " = " + std::to_string(t.value));
    }
    return true;
}

Value Daemon::cmdTunable(const std::string& sub, const Value& args) {
    if (sub == "list") {
        char* text = nullptr;
        if (int rc = uzfs_tunables(&text); rc != UZFS_OK) return libError(rc);
        return control::makeOk(fromLib(text));
    }
    const std::string name = args.get("name").asString();
    if (name.empty()) return control::makeError("tunable name missing", UZFS_EINVAL);
    if (sub == "set") {
        unsigned long long v = 0;
        std::string err;
        if (!valueOf(args.get("value"), v, err)) return control::makeError(name + ": " + err, UZFS_EINVAL);
        if (int rc = uzfs_tunable_set(name.c_str(), v); rc != UZFS_OK) return libError(rc);
    } else if (sub != "get") {
        return control::makeError("unknown command 'tunable." + sub + "'", UZFS_EINVAL);
    }
    uint64_t value = 0;
    if (int rc = uzfs_tunable_get(name.c_str(), &value); rc != UZFS_OK) return libError(rc);
    Value r = Value::object();
    r.set("name", name);
    r.set("value", static_cast<long long>(value));
    // The effective value of the automatic ones (zfs_arc_max = 0, ...).
    char* text = nullptr;
    if (uzfs_tunables(&text) == UZFS_OK) {
        Value all = fromLib(text);
        for (const Value& t : all.get("tunables").items())
            if (t.get("name").asString() == name || ("zfs_" + name) == t.get("name").asString()) {
                r.set("name", t.get("name"));
                r.set("effective", t.get("effective"));
                r.set("default", t.get("default"));
                r.set("description", t.get("description"));
            }
    }
    return control::makeOk(r);
}

Value Daemon::cmdArc(const std::string& sub) {
    if (sub == "flush") {
        uzfs_arc_flush();
        return control::makeOk();
    }
    if (sub != "stats") return control::makeError("unknown command 'arc." + sub + "'", UZFS_EINVAL);
    char* text = nullptr;
    if (int rc = uzfs_arc_stats(&text); rc != UZFS_OK) return libError(rc);
    Value r = fromLib(text);
    r.set("cache_devices", m_pools ? m_pools->cacheDevices() : Value::array());
    return control::makeOk(r);
}

// The cache part of daemon.status: a few arcstats for people and the app.
Value Daemon::cacheSummary() const {
    char* text = nullptr;
    if (uzfs_arc_stats(&text) != UZFS_OK) return Value();
    Value s = fromLib(text).get("arcstats");
    Value z = Value::object();
    for (const char* k : {"size", "c", "c_min", "c_max", "p", "hits", "misses", "data_size", "metadata_size", "mru_size",
                          "mfu_size", "mru_ghost_size", "mfu_ghost_size", "demand_hit_predictive_prefetch",
                          "evictions", "memory_throttle_count", "l2_size", "l2_asize", "l2_hits", "l2_misses"})
        z.set(k, s.get(k));
    const long long hits = s.get("hits").asInt(), misses = s.get("misses").asInt();
    z.set("hit_ratio", hits + misses ? double(hits) * 100.0 / double(hits + misses) : 0.0);
    return z;
}

// ---------------------------------------------------------------------------
// zpool add POOL cache DEV...   zpool remove POOL DEV (cache devices)

std::optional<Value> PoolManager::zpoolCache(const std::string& sub, const std::vector<std::string>& argv) {
    if (sub != "add" && sub != "remove") return std::nullopt;
    bool force = false;
    std::vector<std::string> words;
    for (const auto& a : argv) {
        if (a == "-f") { force = true; continue; }
        if (a == "-n" || a == "-g" || a == "-L" || a == "-P" || a == "-s" || a == "-w" || a == "-p")
            return control::makeError("zpool " + sub + " " + a + " is not supported yet", UZFS_ENOTSUP);
        if (!a.empty() && a[0] == '-') return control::makeError("zpool " + sub + ": unknown option " + a, UZFS_EINVAL);
        words.push_back(a);
    }
    if (words.size() < 2) return control::makeError("usage: zpool " + sub + (sub == "add" ? " [-f] pool cache device..." : " pool device..."), UZFS_EINVAL);
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_pools.find(words[0]);
    if (it == m_pools.end()) return control::makeError("no such pool: " + words[0], UZFS_ENOENT);
    if (sub == "add") {
        if (words[1] != "cache")
            return control::makeError("zpool add: only cache devices can be added so far ('zpool add pool cache device...')", UZFS_ENOTSUP);
        std::vector<const char*> devs;
        for (size_t i = 2; i < words.size(); ++i) {
            if (words[i] == "log" || words[i] == "spare" || words[i] == "special" || words[i] == "dedup" ||
                words[i] == "mirror" || words[i].rfind("raidz", 0) == 0)
                return control::makeError("zpool add: '" + words[i] + "' vdevs are not supported yet", UZFS_ENOTSUP);
            devs.push_back(words[i].c_str());
        }
        if (devs.empty()) return control::makeError("zpool add: cache device missing", UZFS_EINVAL);
        if (int rc = uzfs_pool_cache_add(it->second, devs.data(), devs.size(), force ? 1 : 0); rc != UZFS_OK)
            return libError(rc);
        logInfo("pool", words[0] + ": cache device(s) added");
        return control::makeOk();
    }
    for (size_t i = 1; i < words.size(); ++i)
        if (int rc = uzfs_pool_cache_remove(it->second, words[i].c_str()); rc != UZFS_OK) {
            if (rc == UZFS_ENOENT)
                return control::makeError("zpool remove: " + words[i] + " is not a cache device of " + words[0] +
                                              " (removing other vdevs is not supported yet)", UZFS_ENOTSUP);
            return libError(rc);
        }
    logInfo("pool", words[0] + ": cache device(s) removed");
    return control::makeOk();
}

Value PoolManager::cacheDevicesOf(uzfs_pool_t* pool) const {
    char* text = nullptr;
    if (uzfs_pool_cache_devices(pool, &text) != UZFS_OK) return Value::array();
    return fromLib(text).get("cache");
}

Value PoolManager::cacheDevices() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    Value all = Value::array();
    for (const auto& [name, p] : m_pools) {
        const Value devs = cacheDevicesOf(p);   // keep it alive for the loop
        for (Value d : devs.items()) {
            d.set("pool", name);
            all.push(d);
        }
    }
    return all;
}

} // namespace userzfs::daemon
