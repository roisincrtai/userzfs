// pools.cpp — see pools.h.

#include "pools.h"

#include "control_protocol.h"
#include "logger.h"

#include <mutex>
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <set>

namespace userzfs::daemon {

using json::Value;

namespace {

Value fromLibJson(char* text) {
    Value v = text ? Value::parse(text) : Value();
    uzfs_free(text);
    return v;
}

Value libError(int rc) { return control::makeError(uzfs_last_error(), rc); }

// Splits "a,b,c".
std::vector<std::string> splitCommas(const std::string& s) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= s.size()) {
        size_t c = s.find(',', start);
        out.push_back(s.substr(start, c == std::string::npos ? std::string::npos : c - start));
        if (c == std::string::npos) break;
        start = c + 1;
    }
    return out;
}

std::string ratio(uint64_t compressed, uint64_t uncompressed) {
    // S18 §3.2: 100 when nothing is compressed, else floor(u * 100 / c); shown as "1.23x".
    uint64_t r = compressed == 0 ? 100 : uncompressed * 100 / compressed;
    char b[32];
    std::snprintf(b, sizeof b, "%llu.%02llux", (unsigned long long)(r / 100), (unsigned long long)(r % 100));
    return b;
}

} // namespace

PoolManager::~PoolManager() { exportAll(); }

void PoolManager::exportAll() {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& [name, p] : m_pools) uzfs_pool_export(p);
    m_pools.clear();
}

std::vector<std::string> PoolManager::imported() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<std::string> out;
    for (const auto& [name, p] : m_pools) out.push_back(name);
    return out;
}

std::vector<std::string> PoolManager::deviceSpecs(const std::vector<std::string>& dirs) const {
    std::vector<std::string> locations = dirs;
    if (locations.empty()) {
        locations = m_config.scan;
        for (const PoolSection& p : m_config.pools) locations.insert(locations.end(), p.devices.begin(), p.devices.end());
    }
    std::vector<std::string> specs;
    std::set<std::string> seen;
    auto add = [&](const std::string& s) { if (seen.insert(s).second) specs.push_back(s); };
    for (const std::string& loc : locations) {
        std::error_code ec;
        if (loc.rfind("ram:", 0) != 0 && std::filesystem::is_directory(loc, ec)) {
            std::vector<std::string> files;
            for (const auto& e : std::filesystem::directory_iterator(loc, ec)) {
                if (!e.is_regular_file(ec)) continue;
                auto size = e.file_size(ec);
                if (ec || size < (64ULL << 20) || size % 512) continue;
                files.push_back(e.path().string());
            }
            std::sort(files.begin(), files.end());
            for (const auto& f : files) add(f);
        } else {
            add(loc);
        }
    }
    return specs;
}

void PoolManager::importConfigured() {
    for (const PoolSection& p : m_config.pools) {
        if (!p.import) {
            logInfo("pool", p.name + ": configured, import disabled");
            continue;
        }
        std::vector<std::string> specs = deviceSpecs(p.devices);
        std::vector<const char*> c;
        for (const auto& s : specs) c.push_back(s.c_str());
        uzfs_pool_t* pool = nullptr;
        int rc = uzfs_pool_import_paths(p.name.c_str(), c.data(), c.size(), 1, &pool);
        if (rc != UZFS_OK) {
            logWarn("pool", p.name + ": not imported: " + uzfs_last_error());
            continue;
        }
        if (!p.readOnly) logInfo("pool", p.name + ": imported read-only (writing is not implemented yet)");
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pools[p.name] = pool;
    }
}

bool PoolManager::openVolume(const std::string& name, bool readOnly, VolumeIo& out, std::string& error) {
    const std::string pool = name.substr(0, name.find_first_of("/@"));
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_pools.find(pool);
    if (it == m_pools.end()) {
        error = "pool " + pool + " is not imported";
        return false;
    }
    uzfs_volume_t* vol = nullptr;
    uint64_t size = 0;
    uint32_t blockSize = 0;
    int rc = uzfs_volume_open(it->second, name.c_str(), &vol, &size, &blockSize);
    if (rc != UZFS_OK) {
        error = uzfs_last_error();
        return false;
    }
    if (!readOnly) logInfo("pool", name + ": served read-only (writing is not implemented yet)");
    ++m_servedVolumes[pool];
    // The handle closes the volume when the service lets go of it.
    std::shared_ptr<uzfs_volume_t> handle(vol, [this, pool](uzfs_volume_t* v) {
        uzfs_volume_close(v);
        std::lock_guard<std::mutex> l(m_mutex);
        if (--m_servedVolumes[pool] <= 0) m_servedVolumes.erase(pool);
    });
    out.size = size;
    out.blockSize = 512;
    out.readOnly = true;
    out.read = [vol](uint64_t offset, void* buf, size_t len) { return uzfs_volume_read(vol, offset, buf, len) == UZFS_OK; };
    out.write = nullptr;
    out.flush = [] { return true; };
    out.owner = handle;
    logInfo("pool", name + ": volume opened for serving (" + std::to_string(size) + " bytes)");
    return true;
}

Value PoolManager::info(const std::string& name) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_pools.find(name);
    if (it == m_pools.end()) return Value();
    char* text = nullptr;
    if (uzfs_pool_info(it->second, &text) != UZFS_OK) return Value();
    return fromLibJson(text);
}

Value PoolManager::datasets(const std::string& name) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_pools.find(name);
    if (it == m_pools.end()) return Value::array();
    char* text = nullptr;
    if (uzfs_pool_datasets(it->second, &text) != UZFS_OK) {
        logWarn("pool", name + ": listing datasets failed: " + uzfs_last_error());
        return Value::array();
    }
    Value doc = fromLibJson(text);
    return doc.get("datasets");
}

// zpool import [-d dir]... [-o prop=value]... [-a] [-N] [-f] [pool|guid [newname]]
Value PoolManager::import(const std::vector<std::string>& argv) {
    std::vector<std::string> dirs, positional;
    bool all = false;
    for (size_t i = 0; i < argv.size(); ++i) {
        const std::string& a = argv[i];
        if ((a == "-d" || a == "-o" || a == "-R" || a == "-c" || a == "-O") && i + 1 < argv.size()) {
            if (a == "-d") dirs.push_back(argv[i + 1]);
            else if (a == "-o") {
                const std::string& kv = argv[i + 1];
                if (kv.rfind("readonly=", 0) == 0 && kv != "readonly=on")
                    return control::makeError("only read-only imports are supported yet (-o readonly=on)", UZFS_EROFS);
            }
            ++i;
        } else if (a == "-a") {
            all = true;
        } else if (a == "-N" || a == "-f" || a == "-F" || a == "-m" || a == "-n" || a == "-X" || a == "-s" || a == "-l") {
            // accepted; no effect for read-only imports
        } else if (!a.empty() && a[0] == '-') {
            return control::makeError("zpool import: unsupported option " + a, UZFS_EINVAL);
        } else {
            positional.push_back(a);
        }
    }
    if (positional.size() > 1) return control::makeError("zpool import: renaming on import is not supported yet", UZFS_ENOTSUP);

    std::vector<std::string> specs = deviceSpecs(dirs);
    std::vector<const char*> c;
    for (const auto& s : specs) c.push_back(s.c_str());
    char* text = nullptr;
    int rc = uzfs_pool_scan(c.data(), c.size(), &text);
    if (rc != UZFS_OK) return libError(rc);
    Value scan = fromLibJson(text);

    std::vector<std::string> names;
    if (!positional.empty()) names.push_back(positional[0]);
    else if (all)
        for (const Value& p : scan.get("pools").items()) names.push_back(p.get("name").asString());

    if (names.empty()) {
        // No pool named: list what could be imported (like the official tool).
        Value r = Value::object();
        Value list = Value::array();
        for (const Value& p : scan.get("pools").items()) {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_pools.count(p.get("name").asString())) list.push(p);
        }
        r.set("importable", list);
        return control::makeOk(r);
    }

    Value done = Value::array();
    for (const std::string& want : names) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_pools.count(want)) return control::makeError("a pool named " + want + " is already imported", UZFS_EEXIST);
        }
        uzfs_pool_t* pool = nullptr;
        rc = uzfs_pool_import_paths(want.c_str(), c.data(), c.size(), 1, &pool);
        if (rc != UZFS_OK) return libError(rc);
        char* infoText = nullptr;
        uzfs_pool_info(pool, &infoText);
        std::string name = fromLibJson(infoText).get("name").asString();
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_pools.count(name)) {
            uzfs_pool_export(pool);
            return control::makeError("a pool named " + name + " is already imported", UZFS_EEXIST);
        }
        m_pools[name] = pool;
        done.push(name);
        logInfo("pool", name + ": imported read-only");
    }
    Value r = Value::object();
    r.set("imported", done);
    r.set("readonly", true);
    return control::makeOk(r);
}

std::optional<Value> PoolManager::zpool(const std::string& sub, const std::vector<std::string>& argv) {
    // Positional words, skipping the values of options that take one.
    static const std::set<std::string> kWithValue = {"-o", "-T", "-d", "-c", "-R", "-O", "-s", "-S"};
    std::vector<std::string> names;
    for (size_t i = 0; i < argv.size(); ++i) {
        const std::string& a = argv[i];
        if (kWithValue.count(a)) { ++i; continue; }
        if (!a.empty() && a[0] != '-') names.push_back(a);
    }

    if (sub == "import") return import(argv);

    if (sub == "export") {
        if (names.empty()) return control::makeError("zpool export: pool name missing", UZFS_EINVAL);
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& n : names) {
            auto it = m_pools.find(n);
            if (it == m_pools.end()) return control::makeError("no such pool: " + n, UZFS_ENOENT);
            if (m_servedVolumes.count(n))
                return control::makeError("pool " + n + " is busy: its volumes are served over iSCSI or NBD", UZFS_EBUSY);
            uzfs_pool_export(it->second);
            m_pools.erase(it);
            logInfo("pool", n + ": exported");
        }
        return control::makeOk();
    }

    if (sub == "list" || sub == "status" || sub == "get") {
        std::vector<std::string> pools = names;
        if (sub == "get" && !pools.empty()) pools.erase(pools.begin());   // first word is the property list
        if (pools.empty()) pools = imported();
        Value list = Value::array();
        for (const auto& n : pools) {
            Value i = info(n);
            if (i.isNull()) return control::makeError("no such pool: " + n, UZFS_ENOENT);
            if (sub == "list") {
                Value row = Value::object();
                uint64_t size = 0;
                for (const Value& top : i.get("vdevs").get("children").items()) size += uint64_t(top.get("asize").asInt());
                row.set("name", i.get("name"));
                row.set("guid", i.get("guid"));
                row.set("size", static_cast<long long>(size));
                row.set("health", i.get("state"));
                row.set("txg", i.get("txg"));
                row.set("readonly", true);
                list.push(row);
            } else {
                list.push(i);
            }
        }
        Value r = Value::object();
        r.set("pools", list);
        if (sub == "get" && !names.empty()) r.set("properties", names[0]);
        Value configured = Value::array();
        for (const PoolSection& p : m_config.pools) {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_pools.count(p.name)) configured.push(p.name);
        }
        r.set("configured_not_imported", configured);
        return control::makeOk(r);
    }
    return std::nullopt;
}

// zfs list [-H] [-p] [-r|-d depth] [-t type[,type]] [-o props] [name...]
// zfs get [-H] [-p] [-r] [-t type] all|prop[,prop] [name...]
std::optional<Value> PoolManager::zfs(const std::string& sub, const std::vector<std::string>& argv) {
    if (sub != "list" && sub != "get") return std::nullopt;
    std::set<std::string> types;
    std::vector<std::string> names;
    std::string props;
    bool recursive = sub == "list";   // zfs list without names lists everything
    long depth = -1;
    for (size_t i = 0; i < argv.size(); ++i) {
        const std::string& a = argv[i];
        if (a == "-t" && i + 1 < argv.size()) {
            for (const auto& t : splitCommas(argv[++i])) types.insert(t == "fs" ? "filesystem" : t == "vol" ? "volume" : t == "snap" ? "snapshot" : t);
        } else if (a == "-o" && i + 1 < argv.size()) {
            if (sub == "list") props = argv[i + 1];
            ++i;
        } else if (a == "-d" && i + 1 < argv.size()) {
            depth = std::atol(argv[++i].c_str());
            recursive = true;
        } else if (a == "-r") {
            recursive = true;
        } else if (a == "-s" || a == "-S") {
            ++i;   // sort keys: our order is the tree walk
        } else if (!a.empty() && a[0] == '-') {
            // -H -p and other display options are the client's business
        } else if (sub == "get" && props.empty()) {
            props = a;
        } else {
            names.push_back(a);
        }
    }
    if (types.empty()) types = sub == "list" ? std::set<std::string>{"filesystem", "volume"} : std::set<std::string>{"filesystem", "volume", "snapshot"};
    if (types.count("all")) types = {"filesystem", "volume", "snapshot"};

    auto depthOf = [](const std::string& n) { return long(std::count(n.begin(), n.end(), '/')); };
    Value out = Value::array();
    for (const auto& pool : imported()) {
        const Value list = datasets(pool);   // keep it alive for the loop
        for (const Value& d : list.items()) {
            const std::string& n = d.get("name").asString();
            if (!types.count(d.get("type").asString())) continue;
            bool match = names.empty();
            const std::string base = n.substr(0, n.find('@'));   // a snapshot belongs to its dataset
            for (const auto& want : names) {
                if (n == want) match = true;
                else if (recursive && (base == want || base.rfind(want + "/", 0) == 0) &&
                         (depth < 0 || depthOf(base) - depthOf(want) + (n.find('@') != std::string::npos ? 1 : 0) <= depth))
                    match = true;
            }
            if (!match) continue;
            Value row = d;
            row.set("compressratio", ratio(uint64_t(d.get("compressed").asInt()), uint64_t(d.get("uncompressed").asInt())));
            row.set("logicalreferenced", d.get("uncompressed"));
            row.set("readonly", "on");
            out.push(row);
        }
    }
    for (const auto& want : names) {
        bool found = false;
        for (const Value& d : out.items())
            if (d.get("name").asString() == want || d.get("name").asString().rfind(want + "/", 0) == 0 ||
                d.get("name").asString().rfind(want + "@", 0) == 0) found = true;
        if (!found) return control::makeError("dataset does not exist: " + want, UZFS_ENOENT);
    }
    Value r = Value::object();
    r.set("datasets", out);
    if (!props.empty()) r.set("properties", props);
    return control::makeOk(r);
}

} // namespace userzfs::daemon
