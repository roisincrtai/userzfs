// l2cache.cpp — cache devices of a writable pool (spec S27 §3.1, §3.2,
// §5.1–§5.3): the MOS `l2cache` list, auxiliary labels, and handing the
// devices to the pool's cache domain (cache/arc.h, cache/l2arc.h).

#include "writable_pool.h"

#include "../cache/arc.h"
#include "../codec/byteorder.h"
#include "../pool/pool_writer.h"
#include "../vdev/label.h"
#include "../zap/zap_writer.h"

#include <bit>
#include <ctime>
#include <random>

namespace userzfs::dsl {

namespace {

constexpr uint64_t kObjectDirectory = 1;        // S08 §3.3
constexpr uint8_t kTypePackedNvlist = 3;        // S08 §3.4
constexpr uint8_t kTypePackedNvlistSize = 4;
constexpr uint32_t kPackedBlock = 16384;
constexpr uint64_t kVersion = 5000;
constexpr uint64_t kUberblockMagic = 0x00bab10c;

uint64_t newGuid() {
    static std::mt19937_64 rng{std::random_device{}() ^ (uint64_t(std::random_device{}()) << 32)};
    uint64_t v;
    do v = rng(); while (v == 0);
    return v;
}

uint32_t ashiftOf(const platform::Device& dev) {
    const uint32_t sector = std::max(dev.info().physicalSector, dev.info().logicalSector);
    return std::max<uint32_t>(9, uint32_t(std::bit_width(std::max<uint32_t>(sector, 512)) - 1));
}

bool matches(const NvList& e, const std::string& spec) {
    const std::string path = e.getString("path").value_or("");
    const auto slash = path.rfind('/');
    return path == spec || (slash != std::string::npos && path.substr(slash + 1) == spec) ||
           std::to_string(e.getUint64("guid").value_or(0)) == spec;
}

} // namespace

Result<void> WritablePool::writeL2cacheLocked() {
    // S27 §3.1 / S08 §3.4.2: one key `l2cache`, an NVLIST_ARRAY (may be empty).
    if (m_l2cacheObj == 0) {
        auto found = zapLookup(kObjectDirectory, "l2cache");
        if (found) {
            m_l2cacheObj = *found;
        } else {
            auto obj = m_mos->createObject(kTypePackedNvlist, kPackedBlock, kTypePackedNvlistSize, 8);
            if (!obj) return obj.error();
            if (auto r = zap::ZapWriter(*m_mos, kObjectDirectory).setUint64("l2cache", *obj); !r) return r;
            m_l2cacheObj = *obj;
        }
    }
    NvList list;
    list.addNvListArray("l2cache", m_l2cache);
    auto packed = codec::nvPack(list, codec::NvEncoding::Xdr);
    if (!packed) return packed.error();
    std::vector<uint8_t> data(*packed);
    data.resize((data.size() + kPackedBlock - 1) / kPackedBlock * kPackedBlock, 0);
    if (auto info = m_mos->info(m_l2cacheObj); info && info->logicalSize() > data.size())
        if (auto r = m_mos->freeRange(m_l2cacheObj, data.size(), info->logicalSize() - data.size()); !r) return r;
    if (auto r = m_mos->write(m_l2cacheObj, 0, data); !r) return r;
    std::vector<uint8_t> bonus(8);
    codec::store64(bonus.data(), packed->size(), m_mos->order());
    return m_mos->setBonus(m_l2cacheObj, bonus);
}

Result<void> WritablePool::addCacheDevices(const std::vector<std::string>& specs, bool force) {
    if (specs.empty()) return makeError(UZFS_EINVAL, "no cache device given");
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    struct Added {
        std::shared_ptr<platform::Device> dev;
        std::string path;
        uint64_t guid;
        uint32_t ashift;
    };
    std::vector<Added> added;
    for (const auto& spec : specs) {
        for (const auto& e : m_l2cache)
            if (matches(e, spec)) return makeError(UZFS_EEXIST, spec + " is already a cache device of " + m_name);
        for (const auto& a : added)
            if (a.path == spec) return makeError(UZFS_EINVAL, spec + " is named twice");
        auto dev = platform::DeviceRegistry::instance().open(spec, false);
        if (!dev) return makeError(dev.error().code, spec + ": " + dev.error().message);
        if (vdev::alignedDeviceSize((*dev)->info().size) < vdev::kMinAlignedSize)
            return makeError(UZFS_EINVAL, spec + " is too small (at least 64 MiB)");
        // In-use check (S27 §5.1 step 2).
        uint64_t guid = 0;
        bool keepLabels = false;
        if (auto labels = vdev::readDeviceLabels(**dev); labels) {
            for (const auto& l : labels->labels) {
                const uint64_t state = l.config.getUint64("state").value_or(~uint64_t(0));
                if (state == 4) {   // a cache device: keeps its GUID and labels
                    guid = l.config.getUint64("guid").value_or(0);
                    keepLabels = guid != 0;
                    continue;
                }
                if (l.config.getUint64("pool_guid") && state != 2 && !force)
                    return makeError(UZFS_EBUSY, spec + " is part of pool '" + l.config.getString("name").value_or("?") +
                                                     "' (use -f to override)");
            }
        }
        for (const auto& e : m_l2cache)
            if (guid && e.getUint64("guid").value_or(0) == guid)
                return makeError(UZFS_EEXIST, spec + " is already a cache device of " + m_name);
        if (!guid) guid = newGuid();
        const uint32_t ashift = ashiftOf(**dev);
        if (!keepLabels) {
            // S27 §3.2: the auxiliary label and a txg-0 copy of the current uberblock.
            NvList aux;
            aux.addUint64("version", kVersion);
            aux.addUint64("state", 4);
            aux.addUint64("guid", guid);
            aux.addUint64("ashift", ashift);
            aux.addString("path", spec);
            pool::Uberblock ub;
            ub.magic = kUberblockMagic;
            ub.version = kVersion;
            ub.txg = 0;
            ub.guidSum = pool::guidSumOf(m_vdevTree);
            ub.timestamp = uint64_t(std::time(nullptr));
            ub.rootBp = m_mos->rootBp();
            ub.softwareVersion = kVersion;
            ub.order = m_mos->order();
            (void)pool::writeAuxLabels(**dev, aux, ub, ashift);   // failures never stop the add (§5.1 step 3)
        }
        added.push_back({*dev, spec, guid, ashift});
    }
    // S27 §3.1: one element per device, in the order added.
    for (const auto& a : added) {
        NvList e;
        e.addString("type", a.path.rfind("/dev/", 0) == 0 ? "disk" : "file");
        e.addUint64("guid", a.guid);
        e.addUint64("ashift", a.ashift);
        e.addString("path", a.path);
        e.addUint64("rotational", a.dev->info().rotational ? 1 : 0);
        m_l2cache.push_back(std::move(e));
    }
    if (auto r = writeL2cacheLocked(); !r) return r;
    if (auto r = syncLocked(); !r) return r;
    if (cache::Domain* d = cacheDomain())
        for (const auto& a : added)
            if (auto r = d->attachCacheDevice(a.dev, a.path, a.guid, a.ashift, true); !r)
                d->noteUnavailableCacheDevice(a.path, a.guid, r.error().message);
    return {};
}

Result<void> WritablePool::removeCacheDevice(const std::string& spec) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    for (auto it = m_l2cache.begin(); it != m_l2cache.end(); ++it) {
        if (!matches(*it, spec)) continue;
        const std::string path = it->getString("path").value_or(spec);
        m_l2cache.erase(it);
        if (auto r = writeL2cacheLocked(); !r) return r;   // the object and its entry remain (§5.2)
        if (auto r = syncLocked(); !r) return r;
        if (cache::Domain* d = cacheDomain()) (void)d->detachCacheDevice(path);
        return {};
    }
    return makeError(UZFS_ENOENT, "no such cache device '" + spec + "' in " + m_name);
}

void WritablePool::loadCacheDevices() {
    auto obj = zapLookup(kObjectDirectory, "l2cache");
    if (!obj) return;
    m_l2cacheObj = *obj;
    auto bonus = m_mos->bonus(*obj);
    if (!bonus || bonus->size() < 8) return;
    const uint64_t packed = codec::load64(bonus->data(), m_mos->order());
    std::vector<uint8_t> bytes(packed);
    if (!m_mos->read(*obj, 0, bytes)) return;
    auto list = codec::nvUnpack(bytes);
    if (!list) return;
    if (const auto* arr = list->getNvListArray("l2cache")) m_l2cache = *arr;
    cache::Domain* d = cacheDomain();
    if (!d) return;
    for (const auto& e : m_l2cache) {
        const std::string path = e.getString("path").value_or("");
        const uint64_t guid = e.getUint64("guid").value_or(0);
        const uint32_t ashift = uint32_t(e.getUint64("ashift").value_or(9));
        if (e.getUint64("offline").value_or(0)) {
            d->noteUnavailableCacheDevice(path, guid, "offline");
            continue;
        }
        // S27 §5.3 steps 1–3: open with the list's ashift, check a label's
        // guid.  The recorded path first, then every device the import looked
        // at (a cache device that moved, or a pool made on another machine).
        auto labelMatches = [&](platform::Device& dev) {
            if (auto labels = vdev::readDeviceLabels(dev); labels)
                for (const auto& l : labels->labels)
                    if (l.config.getUint64("guid").value_or(0) == guid && l.config.getUint64("version")) return true;
            return false;
        };
        std::vector<std::string> tries{path};
        for (const auto& s : m_searchedDevices) if (s != path) tries.push_back(s);
        std::string firstError;
        bool attached = false;
        for (const auto& candidatePath : tries) {
            auto dev = platform::DeviceRegistry::instance().open(candidatePath, false);
            if (!dev) {
                if (firstError.empty()) firstError = dev.error().message;
                continue;
            }
            if (!labelMatches(**dev)) {
                if (firstError.empty() && candidatePath == path) firstError = "cannot open: corrupt or foreign label";
                continue;
            }
            if (auto r = d->attachCacheDevice(*dev, candidatePath, guid, ashift, true); !r) {
                firstError = r.error().message;
                break;
            }
            attached = true;
            break;
        }
        if (!attached) d->noteUnavailableCacheDevice(path, guid, firstError.empty() ? "not found" : firstError);
    }
}

} // namespace userzfs::dsl
