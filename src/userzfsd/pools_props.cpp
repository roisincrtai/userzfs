// pools_props.cpp — zfs get / set / inherit and zpool get / set / upgrade
// (spec S20; features S03).  The engine does the work; this file parses the
// command lines and selects datasets.

#include "pools.h"

#include "control_protocol.h"
#include "logger.h"

#include <cstdlib>
#include <algorithm>
#include <set>

namespace userzfs::daemon {

using json::Value;

namespace {

Value fromLib(char* text) {
    Value v = text ? Value::parse(text) : Value();
    uzfs_free(text);
    return v;
}

Value libFail(int rc) { return control::makeError(uzfs_last_error(), rc); }

std::vector<std::string> commaList(const std::string& s) {
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        size_t c = s.find(',', start);
        std::string p = s.substr(start, c == std::string::npos ? std::string::npos : c - start);
        if (!p.empty()) out.push_back(p);
        if (c == std::string::npos) break;
        start = c + 1;
    }
    return out;
}

std::string poolOf(const std::string& name) { return name.substr(0, name.find_first_of("/@#")); }

// zfs get -s: local, default, inherited, received, temporary, none ("-").
bool sourceWanted(const std::set<std::string>& want, const std::string& source) {
    if (want.empty()) return true;
    if (source.rfind("inherited", 0) == 0) return want.count("inherited") > 0;
    if (source == "-") return want.count("none") > 0;
    return want.count(source) > 0;
}

} // namespace

// zfs get [-rHp] [-d depth] [-o field[,...]] [-s source[,...]] [-t type[,...]] all|prop[,prop...] [name...]
// zfs set prop=value... dataset...
// zfs inherit [-rS] prop dataset...
std::optional<Value> PoolManager::zfsProps(const std::string& sub, const std::vector<std::string>& argv) {
    if (sub == "get") {
        std::set<std::string> types, sources;
        std::vector<std::string> names;
        std::string props;
        bool recursive = false;
        long depth = -1;
        for (size_t i = 0; i < argv.size(); ++i) {
            const std::string& a = argv[i];
            if ((a == "-t" || a == "-s" || a == "-o" || a == "-d") && i + 1 < argv.size()) {
                const std::string& v = argv[++i];
                if (a == "-t")
                    for (const auto& t : commaList(v)) types.insert(t == "fs" ? "filesystem" : t == "vol" ? "volume" : t == "snap" ? "snapshot" : t);
                else if (a == "-s")
                    for (const auto& s : commaList(v)) sources.insert(s);
                else if (a == "-d") {
                    depth = std::atol(v.c_str());
                    recursive = true;
                }
                // -o selects columns: the client's business.
            } else if (!a.empty() && a[0] == '-' && a.size() > 1) {
                for (char f : a.substr(1)) {
                    if (f == 'r') recursive = true;
                    else if (f != 'H' && f != 'p') return control::makeError("zfs get: unsupported option -" + std::string(1, f), UZFS_EINVAL);
                }
            } else if (props.empty()) {
                props = a;
            } else {
                names.push_back(a);
            }
        }
        if (props.empty()) return control::makeError("usage: zfs get [-rHp] [-d depth] [-o field] [-s source] [-t type] all|property[,...] [name...]", UZFS_EINVAL);
        if (types.empty() || types.count("all")) types = {"filesystem", "volume", "snapshot"};
        if (names.empty()) recursive = true;   // every dataset of every pool
        auto depthOf = [](const std::string& n) { return long(std::count(n.begin(), n.end(), '/')); };
        Value rows = Value::array();
        std::set<std::string> found;
        for (const auto& pool : imported()) {
            const Value list = datasets(pool);
            for (const Value& d : list.items()) {
                const std::string& n = d.get("name").asString();
                if (!types.count(d.get("type").asString())) continue;
                bool match = names.empty();
                const std::string base = n.substr(0, n.find('@'));
                for (const auto& want : names) {
                    if (n == want) {
                        match = true;
                        found.insert(want);
                    } else if (recursive && (base == want || base.rfind(want + "/", 0) == 0) &&
                               (depth < 0 || depthOf(base) - depthOf(want) + (n.find('@') != std::string::npos ? 1 : 0) <= depth)) {
                        match = true;
                        found.insert(want);
                    }
                }
                if (!match) continue;
                std::lock_guard<std::mutex> lock(m_mutex);
                auto it = m_pools.find(pool);
                if (it == m_pools.end()) continue;
                char* text = nullptr;
                if (int rc = uzfs_dataset_props_get(it->second, n.c_str(), props.c_str(), &text); rc != UZFS_OK) return libFail(rc);
                const Value doc = fromLib(text);
                for (const Value& p : doc.get("properties").items())
                    if (sourceWanted(sources, p.get("source").asString())) rows.push(p);
            }
        }
        for (const auto& want : names) {
            if (found.count(want)) continue;
            // Named with a type that is filtered out is not an error.
            bool exists = false;
            for (const auto& pool : imported()) {
                const Value list = datasets(pool);   // items() refers into it: keep it alive
                for (const Value& d : list.items())
                    if (d.get("name").asString() == want) exists = true;
            }
            if (!exists) return control::makeError("cannot open '" + want + "': dataset does not exist", UZFS_ENOENT);
        }
        Value r = Value::object();
        r.set("properties", rows);
        return control::makeOk(r);
    }
    if (sub == "set") {
        std::vector<std::string> assigns, targets;
        for (const auto& a : argv) {
            if (!a.empty() && a[0] == '-') return control::makeError("zfs set: unsupported option " + a, UZFS_EINVAL);
            if (a.find('=') != std::string::npos && targets.empty()) assigns.push_back(a);
            else targets.push_back(a);
        }
        if (assigns.empty() || targets.empty()) return control::makeError("usage: zfs set property=value ... dataset ...", UZFS_EINVAL);
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& t : targets) {
            auto it = m_pools.find(poolOf(t));
            if (it == m_pools.end()) return control::makeError("cannot open '" + t + "': no such pool", UZFS_ENOENT);
            if (!m_writable[poolOf(t)]) return control::makeError("pool " + poolOf(t) + " is imported read-only", UZFS_EROFS);
            bool sizeChange = false;
            for (const auto& a : assigns) sizeChange = sizeChange || a.rfind("volsize=", 0) == 0;
            if (sizeChange && m_servedNames.count(t))
                return control::makeError(t + " is busy: it is served over iSCSI or NBD; stop serving it before changing volsize", UZFS_EBUSY);
            std::vector<const char*> c;
            for (const auto& a : assigns) c.push_back(a.c_str());
            if (int rc = uzfs_dataset_props_set(it->second, t.c_str(), c.data(), c.size()); rc != UZFS_OK) return libFail(rc);
            logInfo("pool", t + ": properties set");
        }
        return control::makeOk();
    }
    if (sub == "inherit") {
        bool recursive = false, received = false;
        std::vector<std::string> words;
        for (const auto& a : argv) {
            if (!a.empty() && a[0] == '-' && a.size() > 1) {
                for (char f : a.substr(1)) {
                    if (f == 'r') recursive = true;
                    else if (f == 'S') received = true;
                    else return control::makeError("zfs inherit: unsupported option -" + std::string(1, f), UZFS_EINVAL);
                }
            } else {
                words.push_back(a);
            }
        }
        if (words.size() < 2) return control::makeError("usage: zfs inherit [-rS] property dataset ...", UZFS_EINVAL);
        std::lock_guard<std::mutex> lock(m_mutex);
        for (size_t i = 1; i < words.size(); ++i) {
            const std::string& t = words[i];
            auto it = m_pools.find(poolOf(t));
            if (it == m_pools.end()) return control::makeError("cannot open '" + t + "': no such pool", UZFS_ENOENT);
            if (!m_writable[poolOf(t)]) return control::makeError("pool " + poolOf(t) + " is imported read-only", UZFS_EROFS);
            if (int rc = uzfs_dataset_prop_inherit(it->second, t.c_str(), words[0].c_str(), recursive ? 1 : 0, received ? 1 : 0); rc != UZFS_OK)
                return libFail(rc);
        }
        return control::makeOk();
    }
    return std::nullopt;
}

// zpool get [-Hp] [-o field[,...]] all|prop[,...] [pool...]
// zpool set prop=value pool
// zpool upgrade [-v] | [-a] | pool...
std::optional<Value> PoolManager::zpoolProps(const std::string& sub, const std::vector<std::string>& argv) {
    if (sub == "get") {
        std::vector<std::string> words;
        for (size_t i = 0; i < argv.size(); ++i) {
            const std::string& a = argv[i];
            if (a == "-o" && i + 1 < argv.size()) {
                ++i;
                continue;
            }
            if (!a.empty() && a[0] == '-' && a.size() > 1) {
                for (char f : a.substr(1))
                    if (f != 'H' && f != 'p') return control::makeError("zpool get: unsupported option -" + std::string(1, f), UZFS_EINVAL);
                continue;
            }
            words.push_back(a);
        }
        if (words.empty()) return control::makeError("usage: zpool get [-Hp] [-o field] all|property[,...] [pool...]", UZFS_EINVAL);
        std::vector<std::string> pools(words.begin() + 1, words.end());
        if (pools.empty()) pools = imported();
        Value rows = Value::array();
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& p : pools) {
            auto it = m_pools.find(p);
            if (it == m_pools.end()) return control::makeError("cannot open '" + p + "': no such pool", UZFS_ENOENT);
            char* text = nullptr;
            if (int rc = uzfs_pool_props_get(it->second, words[0].c_str(), &text); rc != UZFS_OK) return libFail(rc);
            const Value doc = fromLib(text);
            for (const Value& x : doc.get("properties").items()) rows.push(x);
        }
        Value r = Value::object();
        r.set("properties", rows);
        return control::makeOk(r);
    }
    if (sub == "set") {
        std::vector<std::string> words;
        for (const auto& a : argv) {
            if (!a.empty() && a[0] == '-') return control::makeError("zpool set: unsupported option " + a, UZFS_EINVAL);
            words.push_back(a);
        }
        if (words.size() != 2 || words[0].find('=') == std::string::npos)
            return control::makeError("usage: zpool set property=value pool", UZFS_EINVAL);
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_pools.find(words[1]);
        if (it == m_pools.end()) return control::makeError("cannot open '" + words[1] + "': no such pool", UZFS_ENOENT);
        if (!m_writable[words[1]]) return control::makeError("pool " + words[1] + " is imported read-only", UZFS_EROFS);
        const char* c = words[0].c_str();
        if (int rc = uzfs_pool_props_set(it->second, &c, 1); rc != UZFS_OK) return libFail(rc);
        logInfo("pool", words[1] + ": " + words[0]);
        return control::makeOk();
    }
    if (sub == "upgrade") {
        bool all = false, list = false;
        std::vector<std::string> pools;
        for (const auto& a : argv) {
            if (a == "-a") all = true;
            else if (a == "-v") list = true;
            else if (a == "-V") return control::makeError("zpool upgrade -V: legacy versions are not supported (pools use feature flags)", UZFS_ENOTSUP);
            else if (!a.empty() && a[0] == '-') return control::makeError("zpool upgrade: unsupported option " + a, UZFS_EINVAL);
            else pools.push_back(a);
        }
        Value r = Value::object();
        std::lock_guard<std::mutex> lock(m_mutex);
        if (list) {
            // The features this library knows (from any pool, or none).
            Value feats = Value::array();
            uzfs_pool_t* any = m_pools.empty() ? nullptr : m_pools.begin()->second;
            if (any) {
                char* text = nullptr;
                if (int rc = uzfs_pool_features(any, &text); rc != UZFS_OK) return libFail(rc);
                const Value doc = fromLib(text);
                for (const Value& f : doc.get("features").items()) {
                    Value e = Value::object();
                    e.set("name", f.get("name"));
                    e.set("guid", f.get("guid"));
                    e.set("upgrade", f.get("upgrade"));
                    feats.push(e);
                }
            }
            r.set("supported", feats);
            return control::makeOk(r);
        }
        if (!all && pools.empty()) {
            // Pools that do not have every feature enabled.
            Value out = Value::array();
            for (const auto& [name, p] : m_pools) {
                char* text = nullptr;
                if (int rc = uzfs_pool_features(p, &text); rc != UZFS_OK) return libFail(rc);
                const Value doc = fromLib(text);
                Value missing = Value::array();
                for (const Value& f : doc.get("features").items())
                    if (f.get("state").asString() == "disabled" && f.get("upgrade").asBool()) missing.push(f.get("name"));
                if (!missing.items().empty()) {
                    Value e = Value::object();
                    e.set("pool", name);
                    e.set("disabled", missing);
                    out.push(e);
                }
            }
            r.set("upgradable", out);
            return control::makeOk(r);
        }
        if (all)
            for (const auto& [name, p] : m_pools)
                if (m_writable[name]) pools.push_back(name);
        Value done = Value::array();
        for (const auto& n : pools) {
            auto it = m_pools.find(n);
            if (it == m_pools.end()) return control::makeError("cannot open '" + n + "': no such pool", UZFS_ENOENT);
            if (!m_writable[n]) return control::makeError("pool " + n + " is imported read-only", UZFS_EROFS);
            char* text = nullptr;
            if (int rc = uzfs_pool_upgrade(it->second, &text); rc != UZFS_OK) return libFail(rc);
            Value e = Value::object();
            e.set("pool", n);
            e.set("enabled", fromLib(text).get("enabled"));
            done.push(e);
            logInfo("pool", n + ": upgraded");
        }
        r.set("upgraded", done);
        return control::makeOk(r);
    }
    return std::nullopt;
}

} // namespace userzfs::daemon
