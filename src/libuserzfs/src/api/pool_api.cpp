// pool_api.cpp — the pool part of the C ABI (read-only import, M1).

#include "userzfs.h"

#include "../dsl/pool_view.h"
#include "../pool/pool_reader.h"

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

int uzfsFail(int code, std::string detail);
bool uzfsInitialized();
void uzfsLog(int level, const char* subsystem, const std::string& msg);

using namespace userzfs;

struct uzfs_pool {
    std::mutex mu;   // the engine's readers are not shared across threads
    std::unique_ptr<dsl::PoolView> view;
};

struct uzfs_volume {
    uzfs_pool* pool = nullptr;
    std::mutex mu;
    std::unique_ptr<dsl::VolumeReader> reader;
};

namespace {

// A minimal JSON writer: enough for the documents this ABI returns.
class Json {
public:
    Json& raw(const std::string& s) { comma(); m_out += s; m_first = false; return *this; }
    Json& key(const std::string& k) { comma(); str(k); m_out += ':'; m_first = true; m_afterKey = true; return *this; }
    Json& value(const std::string& v) { comma(); str(v); m_first = false; return *this; }
    Json& value(const char* v) { return value(std::string(v)); }
    Json& value(uint64_t v) { comma(); m_out += std::to_string(v); m_first = false; return *this; }
    Json& value(bool v) { comma(); m_out += v ? "true" : "false"; m_first = false; return *this; }
    Json& beginObject() { comma(); m_out += '{'; m_first = true; return *this; }
    Json& endObject() { m_out += '}'; m_first = false; return *this; }
    Json& beginArray() { comma(); m_out += '['; m_first = true; return *this; }
    Json& endArray() { m_out += ']'; m_first = false; return *this; }
    template <class T> Json& field(const std::string& k, const T& v) { key(k); return value(v); }
    const std::string& str() const { return m_out; }

private:
    void comma() {
        if (m_afterKey) { m_afterKey = false; return; }
        if (!m_first && !m_out.empty()) m_out += ',';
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
    *out = static_cast<char*>(std::malloc(j.str().size() + 1));
    if (!*out) return uzfsFail(UZFS_ENOMEM, "out of memory");
    std::memcpy(*out, j.str().c_str(), j.str().size() + 1);
    return UZFS_OK;
}

std::vector<std::string> specList(const char* const* specs, size_t n) {
    std::vector<std::string> v;
    for (size_t i = 0; i < n; ++i)
        if (specs && specs[i] && *specs[i]) v.emplace_back(specs[i]);
    return v;
}

// Pool state names as the zpool tool prints them (S05 pool state values).
const char* poolStateName(uint64_t s) {
    switch (s) {
    case 0: return "ACTIVE";
    case 1: return "EXPORTED";
    case 2: return "DESTROYED";
    case 3: return "SPARE";
    case 4: return "L2CACHE";
    case 5: return "UNINITIALIZED";
    case 6: return "UNAVAIL";
    case 7: return "POTENTIALLY_ACTIVE";
    default: return "UNKNOWN";
    }
}

// Health of a vdev subtree from which leaves could be opened.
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
    int n = int(v.children().size());
    int tolerated = 0;
    if (v.kind() == VdevKind::Mirror) tolerated = n - 1;
    else if (v.kind() == VdevKind::Raidz) tolerated = v.nparity();
    if (v.kind() == VdevKind::Root) {
        if (down) return "UNAVAIL";
        return degraded ? "DEGRADED" : "ONLINE";
    }
    if (down > tolerated) return "UNAVAIL";
    if (down || degraded) return "DEGRADED";
    return "ONLINE";
}

void writeVdev(Json& j, const vdev::Vdev& v) {
    j.beginObject();
    j.field("type", v.typeName());
    j.field("guid", std::to_string(v.guid()));
    j.field("id", v.id());
    j.field("state", health(v));
    if (!v.state().path.empty()) j.field("path", v.state().path);
    if (!v.state().error.empty()) j.field("error", v.state().error);
    if (v.kind() == vdev::VdevKind::Raidz) j.field("nparity", uint64_t(v.nparity()));
    if (v.ashift()) j.field("ashift", uint64_t(v.ashift()));
    if (v.asize()) j.field("asize", v.asize());
    j.key("children").beginArray();
    for (const auto& c : v.children()) writeVdev(j, *c);
    j.endArray();
    j.endObject();
}

} // namespace

extern "C" {

int uzfs_pool_scan(const char* const* specs, size_t nspecs, char** out_json) {
    if (!uzfsInitialized()) return uzfsFail(UZFS_ESTATE, "library not initialised");
    auto devices = pool::readLabels(specList(specs, nspecs));
    auto pools = pool::findPools(devices);
    Json j;
    j.beginObject().key("pools").beginArray();
    for (const auto& p : pools) {
        j.beginObject();
        j.field("name", p.name).field("guid", std::to_string(p.guid)).field("txg", p.txg);
        j.field("state", poolStateName(p.state));
        if (!p.hostname.empty()) j.field("hostname", p.hostname);
        j.key("devices").beginArray();
        for (const auto& d : p.paths) j.value(d);
        j.endArray();
        j.key("problems").beginArray();
        for (const auto& d : p.problems) j.value(d);
        j.endArray();
        j.endObject();
    }
    j.endArray().key("devices").beginArray();
    for (const auto& d : devices) {
        j.beginObject().field("path", d.path).field("readable", d.readable).field("labels", uint64_t(d.labels.size()));
        if (!d.error.empty()) j.field("error", d.error);
        j.endObject();
    }
    j.endArray().endObject();
    return give(j, out_json);
}

int uzfs_pool_import_paths(const char* name, const char* const* device_paths, size_t ndevices, int readonly,
                           uzfs_pool_t** out) {
    if (out) *out = nullptr;
    if (!uzfsInitialized()) return uzfsFail(UZFS_ESTATE, "library not initialised");
    if (!out) return uzfsFail(UZFS_EINVAL, "out missing");
    if (!readonly) return uzfsFail(UZFS_EROFS, "only read-only imports are supported yet");
    auto pools = pool::findPools(pool::readLabels(specList(device_paths, ndevices)));
    const pool::PoolCandidate* chosen = nullptr;
    std::string want = name ? name : "";
    for (const auto& p : pools)
        if (want.empty() || p.name == want || std::to_string(p.guid) == want) {
            if (chosen) return uzfsFail(UZFS_EINVAL, "more than one pool matches '" + want + "'; name it by GUID");
            chosen = &p;
        }
    if (!chosen) return uzfsFail(UZFS_ENOENT, want.empty() ? "no pool found on the devices" : "no pool '" + want + "' on the devices");
    auto reader = pool::PoolReader::open(*chosen);
    if (!reader) return uzfsFail(reader.error().code, chosen->name + ": " + reader.error().message);
    auto view = dsl::PoolView::open(std::move(*reader));
    if (!view) return uzfsFail(view.error().code, chosen->name + ": " + view.error().message);
    auto* p = new uzfs_pool();
    p->view = std::move(*view);
    uzfsLog(UZFS_LOG_INFO, "pool", "imported " + p->view->name() + " read-only (txg " + std::to_string(p->view->txg()) + ")");
    *out = p;
    return UZFS_OK;
}

int uzfs_pool_export(uzfs_pool_t* pool) {
    if (!pool) return uzfsFail(UZFS_EINVAL, "pool handle missing");
    uzfsLog(UZFS_LOG_INFO, "pool", "exported " + pool->view->name());
    delete pool;   // read-only: nothing to write back
    return UZFS_OK;
}

int uzfs_pool_info(uzfs_pool_t* pool, char** out_json) {
    if (!pool) return uzfsFail(UZFS_EINVAL, "pool handle missing");
    std::lock_guard<std::mutex> lock(pool->mu);
    auto& v = *pool->view;
    const auto& ub = v.reader().uberblock();
    Json j;
    j.beginObject();
    j.field("name", v.name()).field("guid", std::to_string(v.guid())).field("txg", v.txg()).field("version", v.version());
    j.field("state", health(v.reader().root())).field("readonly", true).field("timestamp", ub.timestamp);
    j.key("features").beginObject();
    for (const auto& [f, ref] : v.features()) j.field(f, ref);
    j.endObject();
    j.key("vdevs");
    writeVdev(j, v.reader().root());
    j.key("warnings").beginArray();
    for (const auto& w : v.reader().warnings()) j.value(w);
    j.endArray();
    const auto& st = v.blocks().stats();
    j.key("read_stats").beginObject();
    j.field("blocks", st.blocks).field("bytes", st.bytes).field("checksum_errors", st.checksumErrors);
    j.field("repairs_needed", st.repairsNeeded).field("gang_blocks", st.gangBlocks).field("embedded", st.embedded);
    j.endObject();
    j.endObject();
    return give(j, out_json);
}

int uzfs_pool_datasets(uzfs_pool_t* pool, char** out_json) {
    if (!pool) return uzfsFail(UZFS_EINVAL, "pool handle missing");
    std::lock_guard<std::mutex> lock(pool->mu);
    auto list = pool->view->datasets();
    if (!list) return uzfsFail(list.error().code, list.error().message);
    Json j;
    j.beginObject().key("datasets").beginArray();
    for (const auto& d : *list) {
        j.beginObject();
        j.field("name", d.name).field("type", dsl::datasetKindName(d.kind));
        j.field("used", d.used).field("referenced", d.referenced);
        j.field("compressed", d.compressed).field("uncompressed", d.uncompressed);
        j.field("creation", d.creationTime).field("createtxg", d.creationTxg).field("guid", std::to_string(d.guid));
        j.field("objsetid", d.object);
        if (!d.origin.empty()) j.field("origin", d.origin);
        if (d.volsize) j.field("volsize", d.volsize);
        if (d.volblocksize) j.field("volblocksize", d.volblocksize);
        if (d.kind == dsl::DatasetKind::Snapshot) j.field("volume_snapshot", d.volumeSnapshot);
        if (d.inconsistent) j.field("inconsistent", true);
        j.endObject();
    }
    j.endArray().endObject();
    return give(j, out_json);
}

int uzfs_volume_open(uzfs_pool_t* pool, const char* name, uzfs_volume_t** out, uint64_t* size, uint32_t* blockSize) {
    if (out) *out = nullptr;
    if (!pool || !name || !out) return uzfsFail(UZFS_EINVAL, "pool, name and out are required");
    std::lock_guard<std::mutex> lock(pool->mu);
    auto r = pool->view->openVolume(name);
    if (!r) return uzfsFail(r.error().code, r.error().message);
    auto* v = new uzfs_volume();
    v->pool = pool;
    v->reader = std::move(*r);
    if (size) *size = v->reader->size();
    if (blockSize) *blockSize = uint32_t(v->reader->blockSize());
    *out = v;
    return UZFS_OK;
}

int uzfs_volume_read(uzfs_volume_t* vol, uint64_t offset, void* buf, size_t len) {
    if (!vol || (!buf && len)) return uzfsFail(UZFS_EINVAL, "volume and buffer are required");
    // The volume shares the pool's block reader; serialise on the pool.
    std::lock_guard<std::mutex> lock(vol->pool->mu);
    auto r = vol->reader->read(offset, std::span<uint8_t>(static_cast<uint8_t*>(buf), len));
    if (!r) return uzfsFail(r.error().code, r.error().message);
    return UZFS_OK;
}

void uzfs_volume_close(uzfs_volume_t* vol) { delete vol; }

} // extern "C"
