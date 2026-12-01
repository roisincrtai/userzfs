// pools.cpp — see pools.h.

#include "pools.h"

#include <cctype>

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

// zfs-style sizes: 1073741824, 512K, 1.5G, 10T.
bool parseSize(const std::string& s, uint64_t& out) {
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
    else if (unit == "P") mul = 1024.0 * 1024 * 1024 * 1024 * 1024;
    else if (!unit.empty()) return false;
    out = static_cast<uint64_t>(v * mul);
    return true;
}

std::string ratio(uint64_t compressed, uint64_t uncompressed) {
    // S18 §3.2: 100 when nothing is compressed, else floor(u * 100 / c); shown as "1.23x".
    uint64_t r = compressed == 0 ? 100 : uncompressed * 100 / compressed;
    char b[32];
    std::snprintf(b, sizeof b, "%llu.%02llux", (unsigned long long)(r / 100), (unsigned long long)(r % 100));
    return b;
}

} // namespace

PoolManager::PoolManager(const Config& config) : m_config(config) {
    m_syncThread = std::thread([this] { syncLoop(); });
}

PoolManager::~PoolManager() {
    {
        std::lock_guard<std::mutex> l(m_syncMutex);
        m_stopSync = true;
    }
    m_syncCv.notify_all();
    if (m_syncThread.joinable()) m_syncThread.join();
    exportAll();
}

void PoolManager::syncLoop() {
    std::unique_lock<std::mutex> l(m_syncMutex);
    while (!m_stopSync) {
        m_syncCv.wait_for(l, std::chrono::seconds(5));
        if (m_stopSync) break;
        l.unlock();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto& [name, p] : m_pools)
                if (m_writable[name] && uzfs_pool_sync(p) != UZFS_OK)
                    logWarn("pool", name + ": sync failed: " + uzfs_last_error());
        }
        l.lock();
    }
}

void PoolManager::exportAll() {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& [name, p] : m_pools)
        if (uzfs_pool_export(p) != UZFS_OK) logWarn("pool", name + ": export failed: " + uzfs_last_error());
    m_pools.clear();
    m_writable.clear();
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
            // A whole disk with a partition table (what stock ZFS writes when
            // given a whole disk: the pool lives in partition 1) is read
            // through its partitions; stale labels left at whole-disk offsets
            // by an earlier pool are then not mistaken for a pool.
            std::vector<std::string> parts = partitionsOf(loc);
            if (parts.empty()) add(loc);
            for (const auto& p : parts) add(p);
        }
    }
    return specs;
}

// Partition nodes of a whole-disk path: /dev/[r]diskN -> /dev/[r]diskNsM
// (macOS), /dev/sdX, /dev/vdX, /dev/xvdX -> ...1, ...2, /dev/nvme0n1 and
// /dev/mmcblk0 -> ...p1 (Linux).  Only the named disk's own nodes are looked
// at (never a sweep of /dev).
std::vector<std::string> PoolManager::partitionsOf(const std::string& path) {
    std::vector<std::string> out;
    if (path.rfind("/dev/", 0) != 0) return out;
    const std::string base = path.substr(5);
    if (base.empty() || base.find('/') != std::string::npos) return out;
    std::string prefix;
#if defined(__APPLE__)
    // whole disks only: diskN / rdiskN with no slice suffix
    std::string digits = base.rfind("rdisk", 0) == 0 ? base.substr(5) : base.rfind("disk", 0) == 0 ? base.substr(4) : "";
    if (digits.empty() || digits.find_first_not_of("0123456789") != std::string::npos) return out;
    prefix = base + "s";
#else
    if (std::isdigit(static_cast<unsigned char>(base.back()))) {
        if (base.rfind("nvme", 0) != 0 && base.rfind("mmcblk", 0) != 0 && base.rfind("loop", 0) != 0) return out;   // already a partition
        prefix = base + "p";
    } else {
        prefix = base;
    }
#endif
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator("/dev", ec)) {
        const std::string name = e.path().filename().string();
        if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0) continue;
        const std::string rest = name.substr(prefix.size());
        if (rest.find_first_not_of("0123456789") != std::string::npos) continue;
        out.push_back("/dev/" + name);
    }
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
        return a.size() != b.size() ? a.size() < b.size() : a < b;
    });
    return out;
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
        bool writable = !p.readOnly;
        int rc = uzfs_pool_import_paths(p.name.c_str(), c.data(), c.size(), writable ? 0 : 1, &pool);
        if (rc != UZFS_OK && writable && (rc == UZFS_EFEATURE || rc == UZFS_ENOTSUP)) {
            logWarn("pool", p.name + ": cannot import read-write (" + uzfs_last_error() + "); importing read-only");
            writable = false;
            rc = uzfs_pool_import_paths(p.name.c_str(), c.data(), c.size(), 1, &pool);
        }
        bool allRam = !specs.empty() && !p.readOnly;
        for (const auto& s : specs) allRam = allRam && s.rfind("ram:", 0) == 0;
        if (rc != UZFS_OK && allRam) {
            // RAM disks start empty at every start: a pool configured on RAM
            // disks only is created afresh (never over another pool's label).
            const std::string importError = uzfs_last_error();
            std::vector<const char*> v;
            if (p.layout != "stripe") v.push_back(p.layout.c_str());
            for (const auto& s : specs) v.push_back(s.c_str());
            rc = uzfs_pool_create(p.name.c_str(), v.data(), v.size(), 0, 0, &pool);
            if (rc == UZFS_OK) {
                writable = true;
                logInfo("pool", p.name + ": created afresh on RAM disks (" + p.layout + ")");
            } else {
                logWarn("pool", p.name + ": not imported: " + importError + "; creating on RAM disks failed: " +
                                    uzfs_last_error());
            }
        }
        if (rc != UZFS_OK) {
            const std::string err = uzfs_last_error();
            logWarn("pool", p.name + ": not imported: " + err);
            std::lock_guard<std::mutex> lock(m_mutex);
            m_importErrors[p.name] = err;
            continue;
        }
        logInfo("pool", p.name + (writable ? ": imported read-write" : ": imported read-only"));
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pools[p.name] = pool;
        m_writable[p.name] = writable;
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
    bool writable = !readOnly && m_writable[pool] && name.find('@') == std::string::npos;
    int rc = writable ? uzfs_volume_open_rw(it->second, name.c_str(), &vol, &size, &blockSize)
                      : uzfs_volume_open(it->second, name.c_str(), &vol, &size, &blockSize);
    if (rc != UZFS_OK && writable) {
        logWarn("pool", name + ": cannot serve writable (" + uzfs_last_error() + "); serving read-only");
        writable = false;
        rc = uzfs_volume_open(it->second, name.c_str(), &vol, &size, &blockSize);
    }
    if (rc != UZFS_OK) {
        error = uzfs_last_error();
        return false;
    }
    if (!readOnly && !writable) logInfo("pool", name + ": served read-only (pool imported read-only)");
    ++m_servedVolumes[pool];
    ++m_servedNames[name];
    // The handle closes the volume when the service lets go of it.
    std::shared_ptr<uzfs_volume_t> handle(vol, [this, pool, name](uzfs_volume_t* v) {
        uzfs_volume_close(v);
        std::lock_guard<std::mutex> l(m_mutex);
        if (--m_servedVolumes[pool] <= 0) m_servedVolumes.erase(pool);
        if (--m_servedNames[name] <= 0) m_servedNames.erase(name);
    });
    out.size = size;
    out.blockSize = 512;
    out.readOnly = !writable;
    out.read = [vol](uint64_t offset, void* buf, size_t len) { return uzfs_volume_read(vol, offset, buf, len) == UZFS_OK; };
    if (writable) {
        out.write = [vol](uint64_t offset, const void* buf, size_t len) { return uzfs_volume_write(vol, offset, buf, len) == UZFS_OK; };
        out.flush = [vol] { return uzfs_volume_flush(vol) == UZFS_OK; };
    } else {
        out.write = nullptr;
        out.flush = [] { return true; };
    }
    out.owner = handle;
    logInfo("pool", name + ": volume opened for serving (" + std::to_string(size) + " bytes" + (writable ? ", writable)" : ", read-only)"));
    return true;
}

Value PoolManager::info(const std::string& name) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_pools.find(name);
    if (it == m_pools.end()) return Value();
    char* text = nullptr;
    if (uzfs_pool_info(it->second, &text) != UZFS_OK) return Value();
    Value doc = fromLibJson(text);
    mergeScanStatus(doc, it->second);   // scan line, error counters, trim state
    doc.set("l2cache", cacheDevicesOf(it->second));   // cache devices (zpool status)
    return doc;
}

std::string PoolManager::importError(const std::string& name) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_pools.count(name)) return {};
    auto it = m_importErrors.find(name);
    return it == m_importErrors.end() ? std::string() : it->second;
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
    bool all = false, destroyed = false;
    int readonlyOpt = -1;   // -1 not given, 0 off, 1 on
    for (size_t i = 0; i < argv.size(); ++i) {
        const std::string& a = argv[i];
        if ((a == "-d" || a == "-o" || a == "-R" || a == "-c" || a == "-O") && i + 1 < argv.size()) {
            if (a == "-d") dirs.push_back(argv[i + 1]);
            else if (a == "-o") {
                const std::string& kv = argv[i + 1];
                if (kv == "readonly=on") readonlyOpt = 1;
                else if (kv == "readonly=off") readonlyOpt = 0;
            }
            ++i;
        } else if (a == "-a") {
            all = true;
        } else if (a == "-D") {
            destroyed = true;   // only destroyed pools (S05 state 2)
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
    // Destroyed pools are listed and imported only with -D, and then only they.
    {
        Value kept = Value::array();
        for (const Value& p : scan.get("pools").items())
            if ((p.get("state").asString() == "DESTROYED") == destroyed) kept.push(p);
        scan.set("pools", kept);
    }
    if (!positional.empty()) {
        bool found = false;
        for (const Value& p : scan.get("pools").items())
            if (p.get("name").asString() == positional[0] || p.get("guid").asString() == positional[0]) found = true;
        if (!found)
            return control::makeError(std::string("cannot import '") + positional[0] + "': no such pool available" +
                                          (destroyed ? "" : " (a destroyed pool needs -D)"), UZFS_ENOENT);
    }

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
        bool writable = readonlyOpt != 1;
        rc = uzfs_pool_import_paths(want.c_str(), c.data(), c.size(), writable ? 0 : 1, &pool);
        if (rc != UZFS_OK && writable && readonlyOpt == -1 && (rc == UZFS_EFEATURE || rc == UZFS_ENOTSUP)) {
            // Like a pool with read-only-compatible features: fall back to read-only.
            logWarn("pool", want + ": cannot import read-write (" + uzfs_last_error() + "); importing read-only");
            writable = false;
            rc = uzfs_pool_import_paths(want.c_str(), c.data(), c.size(), 1, &pool);
        }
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
        m_writable[name] = writable;
        Value e = Value::object();
        e.set("name", name);
        e.set("readonly", !writable);
        done.push(e);
        logInfo("pool", name + (writable ? ": imported read-write" : ": imported read-only"));
    }
    Value r = Value::object();
    r.set("imported", done);
    return control::makeOk(r);
}

// zpool create [-f] [-n] [-o prop=value]... [-O prop=value]... [-m mountpoint] [-d] pool vdev...
Value PoolManager::create(const std::vector<std::string>& argv) {
    bool force = false;
    uint32_t ashift = 0;
    std::vector<std::string> positional;
    for (size_t i = 0; i < argv.size(); ++i) {
        const std::string& a = argv[i];
        if ((a == "-o" || a == "-O" || a == "-m" || a == "-R" || a == "-t") && i + 1 < argv.size()) {
            const std::string& v = argv[++i];
            if (a == "-o" && v.rfind("ashift=", 0) == 0) {
                ashift = uint32_t(std::atoi(v.c_str() + 7));
                if (ashift && (ashift < 9 || ashift > 16)) return control::makeError("ashift must be 9 - 16", UZFS_EINVAL);
            } else if (a == "-o" && v.rfind("feature@", 0) == 0 && v.size() > 8 && v.substr(v.size() - 8) != "disabled") {
                return control::makeError("pool features are not supported yet; create with -d", UZFS_ENOTSUP);
            } else if (a == "-o" && v.rfind("compatibility=", 0) == 0) {
                // all features stay disabled, which every compatibility set allows
            } else if (a == "-t") {
                return control::makeError("zpool create: -t is not supported yet", UZFS_ENOTSUP);
            }
            // other -o/-O/-m values are accepted and not stored yet
        } else if (a == "-f") {
            force = true;
        } else if (a == "-d") {
            // all features disabled: the only kind of pool created so far
        } else if (a == "-n") {
            return control::makeError("zpool create: -n is not supported yet", UZFS_ENOTSUP);
        } else if (!a.empty() && a[0] == '-') {
            return control::makeError("zpool create: unsupported option " + a, UZFS_EINVAL);
        } else {
            positional.push_back(a);
        }
    }
    if (positional.size() < 2) return control::makeError("usage: zpool create [-f] [-o ashift=N] pool vdev...", UZFS_EINVAL);
    const std::string name = positional[0];
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_pools.count(name)) return control::makeError("pool " + name + " already exists", UZFS_EEXIST);
    }
    std::vector<const char*> c;
    for (size_t i = 1; i < positional.size(); ++i) c.push_back(positional[i].c_str());
    uzfs_pool_t* pool = nullptr;
    int rc = uzfs_pool_create(name.c_str(), c.data(), c.size(), ashift, force ? 1 : 0, &pool);
    if (rc != UZFS_OK) return libError(rc);
    std::lock_guard<std::mutex> lock(m_mutex);
    m_pools[name] = pool;
    m_writable[name] = true;
    logInfo("pool", name + ": created");
    Value r = Value::object();
    r.set("created", name);
    return control::makeOk(r);
}

// zfs create -V size [-b blocksize] [-s] [-o volblocksize=N] [-o prop=value]... pool/vol
Value PoolManager::zfsCreate(const std::vector<std::string>& argv) {
    uint64_t volsize = 0, block = 0;
    bool volume = false, sparse = false;
    std::vector<std::string> positional, props;
    for (size_t i = 0; i < argv.size(); ++i) {
        const std::string& a = argv[i];
        if ((a == "-V" || a == "-b" || a == "-o") && i + 1 < argv.size()) {
            const std::string& v = argv[++i];
            if (a == "-V") {
                volume = true;
                if (!parseSize(v, volsize)) return control::makeError("bad volume size '" + v + "'", UZFS_EINVAL);
            } else if (a == "-b") {
                if (!parseSize(v, block)) return control::makeError("bad block size '" + v + "'", UZFS_EINVAL);
            } else if (v.rfind("volblocksize=", 0) == 0 || v.rfind("volblock=", 0) == 0) {
                if (!parseSize(v.substr(v.find('=') + 1), block)) return control::makeError("bad volblocksize '" + v + "'", UZFS_EINVAL);
            } else if (v.find('=') == std::string::npos) {
                return control::makeError("zfs create: '" + v + "' is not of the form property=value", UZFS_EINVAL);
            } else {
                props.push_back(v);   // stored as local values (S20)
            }
        } else if (a == "-s") {
            sparse = true;   // no refreservation (S20 §6.11)
        } else if (a == "-p" || a == "-u") {
        } else if (!a.empty() && a[0] == '-') {
            return control::makeError("zfs create: unsupported option " + a, UZFS_EINVAL);
        } else {
            positional.push_back(a);
        }
    }
    if (positional.size() != 1)
        return control::makeError("usage: zfs create [-p] [-o prop=value]... pool/fs | zfs create -V size [-b blocksize] pool/volume", UZFS_EINVAL);
    const std::string& name = positional[0];
    if (!volume) {   // a filesystem (S18 §6.6, S33 §5.2)
        const std::string pool = name.substr(0, name.find('/'));
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_pools.find(pool);
        if (it == m_pools.end()) return control::makeError("no such pool: " + pool, UZFS_ENOENT);
        if (!m_writable[pool]) return control::makeError("pool " + pool + " is imported read-only", UZFS_EROFS);
        bool parents = std::find(argv.begin(), argv.end(), "-p") != argv.end();
        std::vector<const char*> pv;
        for (const auto& p : props) pv.push_back(p.c_str());
        int rc = uzfs_fs_create(it->second, name.c_str(), pv.data(), pv.size(), parents ? 1 : 0);
        if (rc != UZFS_OK) return libError(rc);
        logInfo("pool", name + ": filesystem created");
        Value r = Value::object();
        r.set("created", name);
        return control::makeOk(r);
    }
    const std::string pool = name.substr(0, name.find('/'));
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_pools.find(pool);
    if (it == m_pools.end()) return control::makeError("no such pool: " + pool, UZFS_ENOENT);
    if (!m_writable[pool]) return control::makeError("pool " + pool + " is imported read-only", UZFS_EROFS);
    std::vector<const char*> pv;
    for (const auto& p : props) pv.push_back(p.c_str());
    int rc = uzfs_volume_create_ex(it->second, name.c_str(), volsize, uint32_t(block), sparse ? 1 : 0, pv.data(), pv.size());
    if (rc != UZFS_OK) return libError(rc);
    logInfo("pool", name + ": volume created");
    Value r = Value::object();
    r.set("created", name);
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
    if (sub == "create") return create(argv);
    if (auto r = zpoolScan(sub, argv)) return r;   // scrub, trim, clear, wait, history, events
    if (auto r = zpoolProps(sub, argv)) return r;  // get, set, upgrade
    if (auto r = zpoolCache(sub, argv)) return r;  // add / remove cache devices

    if (sub == "destroy") {
        if (names.size() != 1) return control::makeError("usage: zpool destroy [-f] pool", UZFS_EINVAL);
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_pools.find(names[0]);
        if (it == m_pools.end()) return control::makeError("no such pool: " + names[0], UZFS_ENOENT);
        if (!m_writable[names[0]]) return control::makeError("pool " + names[0] + " is imported read-only", UZFS_EROFS);
        if (m_servedVolumes.count(names[0]))
            return control::makeError("pool " + names[0] + " is busy: its volumes are served over iSCSI or NBD", UZFS_EBUSY);
        int rc = uzfs_pool_destroy(it->second);
        m_pools.erase(it);
        m_writable.erase(names[0]);
        if (rc != UZFS_OK) return libError(rc);
        logInfo("pool", names[0] + ": destroyed");
        return control::makeOk();
    }

    if (sub == "sync") {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& [n, p] : m_pools) {
            if (!names.empty() && std::find(names.begin(), names.end(), n) == names.end()) continue;
            if (uzfs_pool_sync(p) != UZFS_OK) return libError(UZFS_EIO);
        }
        for (const auto& n : names)
            if (!m_pools.count(n)) return control::makeError("no such pool: " + n, UZFS_ENOENT);
        return control::makeOk();
    }

    if (sub == "export") {
        if (names.empty()) return control::makeError("zpool export: pool name missing", UZFS_EINVAL);
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& n : names) {
            auto it = m_pools.find(n);
            if (it == m_pools.end()) return control::makeError("no such pool: " + n, UZFS_ENOENT);
            if (m_servedVolumes.count(n))
                return control::makeError("pool " + n + " is busy: its volumes are served over iSCSI or NBD", UZFS_EBUSY);
            int rc = uzfs_pool_export(it->second);
            m_pools.erase(it);
            m_writable.erase(n);
            if (rc != UZFS_OK) return libError(rc);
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
                row.set("readonly", i.get("readonly"));
                if (i.has("scan_summary")) row.set("scan", i.get("scan_summary"));
                if (i.has("space")) {
                    row.set("allocated", i.get("space").get("allocated"));
                    row.set("free", static_cast<long long>(i.get("space").get("size").asInt() - i.get("space").get("allocated").asInt()));
                }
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

// zfs destroy [-f] [-r] dataset | dataset@snap[,snap...]
Value PoolManager::zfsDestroy(const std::vector<std::string>& argv) {
    bool recursive = false, deferred = false;
    std::vector<std::string> names;
    for (const auto& a : argv) {
        if (a == "-f" || a == "-p" || a == "-v") continue;
        if (a == "-r") { recursive = true; continue; }
        if (a == "-d") { deferred = true; continue; }
        if (a == "-R" || a == "-n")
            return control::makeError("zfs destroy " + a + " is not supported yet", UZFS_ENOTSUP);
        if (!a.empty() && a[0] == '-') return control::makeError("zfs destroy: unsupported option " + a, UZFS_EINVAL);
        names.push_back(a);
    }
    if (names.size() != 1) return control::makeError("usage: zfs destroy [-f] [-r] dataset[@snapshot]", UZFS_EINVAL);
    const std::string& name = names[0];
    const std::string pool = name.substr(0, name.find_first_of("/@"));
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_pools.find(pool);
    if (it == m_pools.end()) return control::makeError("no such pool: " + pool, UZFS_ENOENT);
    if (name == pool) return control::makeError("the root dataset cannot be destroyed (zpool destroy)", UZFS_EINVAL);
    if (!m_writable[pool]) return control::makeError("pool " + pool + " is imported read-only", UZFS_EROFS);
    auto at = name.find('@');
    if (at != std::string::npos) {
        // ds@a,b,c: several snapshots of one dataset.
        const std::string ds = name.substr(0, at);
        size_t start = at + 1;
        while (start <= name.size()) {
            size_t comma = name.find(',', start);
            std::string snap = ds + "@" + name.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            if (m_servedNames.count(snap)) return control::makeError(snap + " is busy: it is served over iSCSI or NBD", UZFS_EBUSY);
            int rc = deferred ? uzfs_snapshot_destroy_deferred(it->second, snap.c_str())
                              : uzfs_snapshot_destroy(it->second, snap.c_str());
            if (rc != UZFS_OK) return libError(rc);
            logInfo("pool", snap + (deferred ? ": destroyed or marked for deferred destroy" : ": destroyed"));
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
        return control::makeOk();
    }
    if (m_servedNames.count(name)) return control::makeError(name + " is busy: it is served over iSCSI or NBD", UZFS_EBUSY);
    if (recursive) {
        // The dataset's snapshots first (newest first); clones of them need -R.
        char* text = nullptr;
        if (uzfs_pool_datasets(it->second, &text) != UZFS_OK) return libError(UZFS_EIO);
        Value list = fromLibJson(text).get("datasets");
        std::vector<std::pair<uint64_t, std::string>> snaps;
        for (const Value& d : list.items()) {
            const std::string& n = d.get("name").asString();
            if (n.rfind(name + "@", 0) == 0) snaps.emplace_back(uint64_t(d.get("createtxg").asInt()), n);
        }
        std::sort(snaps.rbegin(), snaps.rend());
        for (const auto& [txg, n] : snaps) {
            if (m_servedNames.count(n)) return control::makeError(n + " is busy: it is served over iSCSI or NBD", UZFS_EBUSY);
            if (int rc = uzfs_snapshot_destroy(it->second, n.c_str()); rc != UZFS_OK) return libError(rc);
        }
    }
    int rc = uzfs_volume_destroy(it->second, name.c_str());
    if (rc != UZFS_OK) return libError(rc);
    logInfo("pool", name + ": destroyed");
    return control::makeOk();
}

// zfs list [-H] [-p] [-r|-d depth] [-t type[,type]] [-o props] [name...]
// zfs get [-H] [-p] [-r] [-t type] all|prop[,prop] [name...]
std::optional<Value> PoolManager::zfs(const std::string& sub, const std::vector<std::string>& argv) {
    if (auto r = zfsProps(sub, argv)) return r;   // get, set, inherit
    if (sub == "create") return zfsCreate(argv);
    if (sub == "destroy") return zfsDestroy(argv);
    if (sub == "snapshot" || sub == "snap") {
        bool recursive = false;
        std::vector<std::string> names;
        for (size_t i = 0; i < argv.size(); ++i) {
            const std::string& a = argv[i];
            if (a == "-o" && i + 1 < argv.size()) {
                ++i;   // snapshot properties are not stored yet
                continue;
            }
            if (a == "-r") { recursive = true; continue; }
            if (!a.empty() && a[0] == '-') return control::makeError("zfs snapshot: unsupported option " + a, UZFS_EINVAL);
            names.push_back(a);
        }
        if (names.empty()) return control::makeError("usage: zfs snapshot [-r] dataset@name...", UZFS_EINVAL);
        std::lock_guard<std::mutex> lock(m_mutex);
        std::map<std::string, std::vector<std::string>> perPool;
        for (const auto& n : names) {
            const std::string pool = n.substr(0, n.find_first_of("/@"));
            auto it = m_pools.find(pool);
            if (it == m_pools.end()) return control::makeError("zfs snapshot: no such pool: " + pool, UZFS_ENOENT);
            if (!m_writable[pool]) return control::makeError("zfs snapshot: pool " + pool + " is imported read-only", UZFS_EROFS);
            auto at = n.find('@');
            if (at == std::string::npos) return control::makeError("zfs snapshot: '" + n + "' has no @name", UZFS_EINVAL);
            if (!recursive) { perPool[pool].push_back(n); continue; }
            const std::string base = n.substr(0, at), snap = n.substr(at + 1);
            char* text = nullptr;
            if (uzfs_pool_datasets(it->second, &text) != UZFS_OK) return libError(UZFS_EIO);
            Value list = fromLibJson(text).get("datasets");
            for (const Value& d : list.items()) {
                const std::string& dn = d.get("name").asString();
                if (d.get("type").asString() == "snapshot") continue;
                if (dn == base || dn.rfind(base + "/", 0) == 0) perPool[pool].push_back(dn + "@" + snap);
            }
        }
        // One atomic request per pool (S18 §6.10.7).
        for (auto& [pool, list] : perPool) {
            std::vector<const char*> c;
            for (const auto& n : list) c.push_back(n.c_str());
            if (int rc = uzfs_snapshots_create(m_pools[pool], c.data(), c.size()); rc != UZFS_OK) return libError(rc);
            for (const auto& n : list) logInfo("pool", n + ": snapshot created");
        }
        return control::makeOk();
    }
    if (sub == "hold" || sub == "release") {
        std::vector<std::string> names;
        for (const auto& a : argv) {
            if (a == "-r") return control::makeError("zfs " + sub + " -r is not supported yet", UZFS_ENOTSUP);
            if (!a.empty() && a[0] == '-') return control::makeError("zfs " + sub + ": unsupported option " + a, UZFS_EINVAL);
            names.push_back(a);
        }
        if (names.size() < 2) return control::makeError("usage: zfs " + sub + " tag snapshot...", UZFS_EINVAL);
        std::lock_guard<std::mutex> lock(m_mutex);
        for (size_t i = 1; i < names.size(); ++i) {
            const std::string pool = names[i].substr(0, names[i].find_first_of("/@"));
            auto it = m_pools.find(pool);
            if (it == m_pools.end()) return control::makeError("no such pool: " + pool, UZFS_ENOENT);
            if (!m_writable[pool]) return control::makeError("pool " + pool + " is imported read-only", UZFS_EROFS);
            int rc = sub == "hold" ? uzfs_snapshot_hold(it->second, names[i].c_str(), names[0].c_str())
                                   : uzfs_snapshot_release(it->second, names[i].c_str(), names[0].c_str());
            if (rc != UZFS_OK) return libError(rc);
        }
        return control::makeOk();
    }
    if (sub == "holds") {
        std::vector<std::string> names;
        for (const auto& a : argv)
            if (!a.empty() && a[0] != '-') names.push_back(a);
        if (names.empty()) return control::makeError("usage: zfs holds snapshot...", UZFS_EINVAL);
        std::lock_guard<std::mutex> lock(m_mutex);
        Value rows = Value::array();
        for (const auto& n : names) {
            const std::string pool = n.substr(0, n.find_first_of("/@"));
            auto it = m_pools.find(pool);
            if (it == m_pools.end()) return control::makeError("no such pool: " + pool, UZFS_ENOENT);
            char* text = nullptr;
            if (int rc = uzfs_snapshot_holds(it->second, n.c_str(), &text); rc != UZFS_OK) return libError(rc);
            const Value doc = fromLibJson(text);   // keep it alive for the loop
            const Value holds = doc.get("holds");
            for (const Value& h : holds.items()) {
                Value row = Value::object();
                row.set("name", n);
                row.set("tag", h.get("tag"));
                row.set("time", h.get("time"));
                rows.push(row);
            }
        }
        Value r = Value::object();
        r.set("holds", rows);
        return control::makeOk(r);
    }
    if (sub == "rollback") {
        bool destroyNewer = false;
        std::vector<std::string> names;
        for (const auto& a : argv) {
            if (a == "-r") destroyNewer = true;
            else if (a == "-f") continue;
            else if (a == "-R") return control::makeError("zfs rollback -R is not supported yet", UZFS_ENOTSUP);
            else if (!a.empty() && a[0] == '-') return control::makeError("zfs rollback: unsupported option " + a, UZFS_EINVAL);
            else names.push_back(a);
        }
        if (names.size() != 1 || names[0].find('@') == std::string::npos)
            return control::makeError("usage: zfs rollback [-r] dataset@snapshot", UZFS_EINVAL);
        const std::string& snap = names[0];
        const std::string ds = snap.substr(0, snap.find('@')), pool = snap.substr(0, snap.find_first_of("/@"));
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_pools.find(pool);
        if (it == m_pools.end()) return control::makeError("no such pool: " + pool, UZFS_ENOENT);
        if (!m_writable[pool]) return control::makeError("pool " + pool + " is imported read-only", UZFS_EROFS);
        if (m_servedNames.count(ds)) return control::makeError(ds + " is busy: it is served over iSCSI or NBD", UZFS_EBUSY);
        if (destroyNewer) {
            // Snapshots of the dataset created after the target, newest first.
            char* text = nullptr;
            if (uzfs_pool_datasets(it->second, &text) != UZFS_OK) return libError(UZFS_EIO);
            Value list = fromLibJson(text).get("datasets");
            uint64_t targetTxg = 0;
            std::vector<std::pair<uint64_t, std::string>> newer;
            for (const Value& d : list.items())
                if (d.get("name").asString() == snap) targetTxg = uint64_t(d.get("createtxg").asInt());
            for (const Value& d : list.items()) {
                const std::string& n = d.get("name").asString();
                if (n.rfind(ds + "@", 0) == 0 && uint64_t(d.get("createtxg").asInt()) > targetTxg)
                    newer.emplace_back(uint64_t(d.get("createtxg").asInt()), n);
            }
            std::sort(newer.rbegin(), newer.rend());
            for (const auto& [txg, n] : newer)
                if (int rc = uzfs_snapshot_destroy(it->second, n.c_str()); rc != UZFS_OK) return libError(rc);
        }
        if (int rc = uzfs_rollback(it->second, snap.c_str()); rc != UZFS_OK) return libError(rc);
        logInfo("pool", ds + ": rolled back to " + snap);
        return control::makeOk();
    }
    if (sub == "clone") {
        std::vector<std::string> names;
        for (size_t i = 0; i < argv.size(); ++i) {
            const std::string& a = argv[i];
            if (a == "-o" && i + 1 < argv.size()) { ++i; continue; }
            if (a == "-p") continue;
            if (!a.empty() && a[0] == '-') return control::makeError("zfs clone: unsupported option " + a, UZFS_EINVAL);
            names.push_back(a);
        }
        if (names.size() != 2) return control::makeError("usage: zfs clone snapshot dataset", UZFS_EINVAL);
        const std::string pool = names[0].substr(0, names[0].find_first_of("/@"));
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_pools.find(pool);
        if (it == m_pools.end()) return control::makeError("no such pool: " + pool, UZFS_ENOENT);
        if (!m_writable[pool]) return control::makeError("pool " + pool + " is imported read-only", UZFS_EROFS);
        if (int rc = uzfs_clone(it->second, names[0].c_str(), names[1].c_str()); rc != UZFS_OK) return libError(rc);
        logInfo("pool", names[1] + ": cloned from " + names[0]);
        return control::makeOk();
    }
    if (sub == "rename") {
        // zfs rename [-f] [-u] [-p] dataset newname | zfs rename [-r] dataset@snap dataset@newsnap
        bool recursive = false, parents = false;
        std::vector<std::string> names;
        for (const auto& a : argv) {
            if (a == "-r") recursive = true;
            else if (a == "-p") parents = true;
            else if (a == "-f" || a == "-u") continue;   // nothing is mounted
            else if (!a.empty() && a[0] == '-') return control::makeError("zfs rename: unsupported option " + a, UZFS_EINVAL);
            else names.push_back(a);
        }
        if (names.size() != 2)
            return control::makeError("usage: zfs rename [-fu] [-p] dataset newname | zfs rename [-r] snapshot snapshot", UZFS_EINVAL);
        const std::string &from = names[0], &to = names[1];
        const bool snap = from.find('@') != std::string::npos;
        if (recursive && !snap) return control::makeError("zfs rename -r applies to snapshots only", UZFS_EINVAL);
        if (parents && snap) return control::makeError("zfs rename -p applies to filesystems and volumes only", UZFS_EINVAL);
        const std::string pool = from.substr(0, from.find_first_of("/@"));
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_pools.find(pool);
        if (it == m_pools.end()) return control::makeError("no such pool: " + pool, UZFS_ENOENT);
        if (!m_writable[pool]) return control::makeError("pool " + pool + " is imported read-only", UZFS_EROFS);
        // Served volumes keep their names: renaming them is refused, like destroy.
        for (const auto& [served, count] : m_servedNames) {
            if (count <= 0) continue;
            bool hit;
            if (!snap) {
                hit = served == from || served.rfind(from + "/", 0) == 0 || served.rfind(from + "@", 0) == 0;
            } else {
                const auto at = served.find('@'), fat = from.find('@');
                const std::string base = served.substr(0, at), fbase = from.substr(0, fat);
                hit = served == from || (recursive && at != std::string::npos && served.substr(at) == from.substr(fat) &&
                                         base.rfind(fbase + "/", 0) == 0);
            }
            if (hit) return control::makeError(served + " is busy: it is served over iSCSI or NBD", UZFS_EBUSY);
        }
        if (parents) {
            // -p creates missing parents (S18 §6.18.1); filesystems cannot be created yet.
            char* text = nullptr;
            if (uzfs_pool_datasets(it->second, &text) != UZFS_OK) return libError(UZFS_EIO);
            const Value doc = fromLibJson(text);
            const Value list = doc.get("datasets");
            std::set<std::string> have;
            for (const Value& d : list.items()) have.insert(d.get("name").asString());
            for (size_t slash = to.find('/'); slash != std::string::npos; slash = to.find('/', slash + 1))
                if (!have.count(to.substr(0, slash)))
                    return control::makeError("zfs rename -p: creating the filesystem " + to.substr(0, slash) + " is not supported yet",
                                              UZFS_ENOTSUP);
        }
        if (int rc = uzfs_rename(it->second, from.c_str(), to.c_str(), recursive ? 1 : 0); rc != UZFS_OK) return libError(rc);
        logInfo("pool", from + ": renamed to " + to + (recursive ? " (recursive)" : ""));
        return control::makeOk();
    }
    if (sub == "promote") {
        std::vector<std::string> names;
        for (const auto& a : argv) {
            if (!a.empty() && a[0] == '-') return control::makeError("zfs promote: unsupported option " + a, UZFS_EINVAL);
            names.push_back(a);
        }
        if (names.size() != 1) return control::makeError("usage: zfs promote clone", UZFS_EINVAL);
        const std::string& name = names[0];
        const std::string pool = name.substr(0, name.find_first_of("/@"));
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_pools.find(pool);
        if (it == m_pools.end()) return control::makeError("no such pool: " + pool, UZFS_ENOENT);
        if (!m_writable[pool]) return control::makeError("pool " + pool + " is imported read-only", UZFS_EROFS);
        // The origin snapshot and the older snapshots of its dataset get new
        // names: refused while one of them is served (S18 §6.16.2 not in use).
        char* text = nullptr;
        if (uzfs_pool_datasets(it->second, &text) != UZFS_OK) return libError(UZFS_EIO);
        const Value doc = fromLibJson(text);
        const Value list = doc.get("datasets");
        std::string origin;
        for (const Value& d : list.items())
            if (d.get("name").asString() == name) origin = d.get("origin").asString();
        if (!origin.empty()) {
            const std::string originDs = origin.substr(0, origin.find('@'));
            long long originTxg = 0;
            for (const Value& d : list.items())
                if (d.get("name").asString() == origin) originTxg = d.get("createtxg").asInt();
            for (const Value& d : list.items()) {
                const std::string& n = d.get("name").asString();
                if (n.rfind(originDs + "@", 0) == 0 && d.get("createtxg").asInt() <= originTxg && m_servedNames.count(n) &&
                    m_servedNames[n] > 0)
                    return control::makeError(n + " is busy: it is served over iSCSI or NBD", UZFS_EBUSY);
            }
        }
        if (int rc = uzfs_promote(it->second, name.c_str()); rc != UZFS_OK) return libError(rc);
        logInfo("pool", name + ": promoted");
        return control::makeOk();
    }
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
        bool poolWritable;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            poolWritable = m_writable[pool];
        }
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
            row.set("readonly", poolWritable && d.get("type").asString() != "snapshot" ? "off" : "on");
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
