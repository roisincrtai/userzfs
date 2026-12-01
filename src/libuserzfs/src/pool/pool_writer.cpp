// pool_writer.cpp — new vdev trees, labels and txg commits (specs S05, S06
// §3 and §6, S13 §4.1, S16 §5.1 and §5.7).
#include "pool_writer.h"

#include "../codec/checksum.h"
#include "../platform/device.h"
#include "../space/space_manager.h"
#include "../vdev/label.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <map>
#include <random>
#include <set>

namespace userzfs::pool {

using codec::NvList;
using codec::NvPair;

namespace {

constexpr uint64_t kUberblockMagic = 0x00bab10c;   // S06 §2
constexpr uint64_t kMmpMagic = 0xa11cea11;         // S06 §2.2
constexpr uint64_t kSoftwareVersion = 5000;        // S06 §2: current writers
constexpr uint64_t kBootEnvOffset = 8192;          // S05 §3: first byte a writer touches in a label
constexpr uint64_t kNvUsable = vdev::kLabelNvSize - codec::kEmbeddedRecordSize;   // S05 §3.3: 114 648

// Keys of the MOS copy of the tree that never go into labels (S05 §6.6).
bool mosOnlyKey(const std::string& key) {
    return key == "com.delphix:vdev_zap_leaf" || key == "com.delphix:vdev_zap_top" ||
           key == "com.klarasystems:vdev_zap_root" || key == "com.datto:resilver_defer";
}

NvList withoutMosKeys(const NvList& tree) {
    NvList out(tree.flags());
    for (const auto& p : tree.pairs()) {
        if (mosOnlyKey(p.name)) continue;
        if (p.name == "children" && p.type == codec::NvType::NvListArray) {
            std::vector<NvList> kids;
            for (const auto& k : std::get<std::vector<NvList>>(p.value)) kids.push_back(withoutMosKeys(k));
            out.addNvListArray("children", std::move(kids));
        } else {
            out.add(p);
        }
    }
    return out;
}

// A leaf of the runtime tree with the top-level vdev it belongs to.
struct LeafRef {
    vdev::Vdev* leaf;
    size_t top;
};

void collectLeaves(vdev::Vdev& v, size_t top, std::vector<LeafRef>& out) {
    if (v.isLeaf()) {
        out.push_back({&v, top});
        return;
    }
    for (const auto& c : v.children()) collectLeaves(*c, top, out);
}

std::vector<LeafRef> leavesOf(vdev::Vdev& root) {
    std::vector<LeafRef> out;
    for (size_t t = 0; t < root.children().size(); ++t) collectLeaves(*root.children()[t], t, out);
    return out;
}

// The top-level trees of a pool configuration, indexed by id.
Result<std::vector<const NvList*>> topTrees(const NvList& poolConfig, size_t expected) {
    const NvList* tree = poolConfig.getNvList("vdev_tree");
    if (!tree || tree->getString("type") != std::optional<std::string>("root"))
        return makeError(UZFS_EINVAL, "pool configuration without a root vdev_tree");
    const auto* kids = tree->getNvListArray("children");
    if (!kids || kids->size() != expected)
        return makeError(UZFS_EINVAL, "pool configuration does not match the vdev tree");
    std::vector<const NvList*> out;
    for (size_t i = 0; i < kids->size(); ++i) {
        if ((*kids)[i].getUint64("id").value_or(i) != i) return makeError(UZFS_EINVAL, "top-level id mismatch");
        out.push_back(&(*kids)[i]);
    }
    return out;
}

// The packed nvlist area of a label (S05 §3.3, §4), checksummed for its
// absolute position `areaStart`.  `area` must be kLabelNvSize bytes.
Result<void> fillNvArea(std::span<uint8_t> area, const NvList& cfg, uint64_t areaStart) {
    auto packed = codec::nvPack(cfg, codec::NvEncoding::Xdr);
    if (!packed) return packed.error();
    if (packed->size() > kNvUsable)
        return makeError(UZFS_EINVAL, "label nvlist of " + std::to_string(packed->size()) + " bytes does not fit (S05 §3.3)");
    std::fill(area.begin(), area.end(), 0);
    std::memcpy(area.data(), packed->data(), packed->size());
    return codec::embeddedChecksumWrite(codec::EmbeddedKind::Label, area, codec::labelVerifier(areaStart));
}

Result<NvList> leafLabel(const NvList& poolConfig, const std::vector<const NvList*>& tops, const LeafRef& ref,
                         uint64_t txg) {
    return labelConfigFor(poolConfig, *tops[ref.top], ref.leaf->guid(), txg);
}

// Flushes the devices of `leaves`; fails only when none could be flushed.
Result<void> flushLeaves(const std::vector<LeafRef>& leaves) {
    size_t done = 0;
    Error last = makeError(UZFS_EIO, "no device to flush");
    for (const auto& ref : leaves) {
        auto dev = ref.leaf->device();
        if (!dev) continue;
        if (auto r = dev->flush(); r) ++done;
        else last = r.error();
    }
    if (done == 0) return last;
    return {};
}

// Step 2 or 5 of S06 §6.1: the nvlist areas of labels `which` on every leaf.
Result<void> writeLabelGroup(const std::vector<LeafRef>& leaves, const NvList& poolConfig,
                             const std::vector<const NvList*>& tops, uint64_t txg, std::initializer_list<int> which) {
    size_t done = 0;
    Error last = makeError(UZFS_EIO, "no writable device");
    std::vector<uint8_t> area(vdev::kLabelNvSize);
    for (const auto& ref : leaves) {
        auto dev = ref.leaf->device();
        if (!dev || dev->info().readOnly) continue;
        auto cfg = leafLabel(poolConfig, tops, ref, txg);
        if (!cfg) return cfg.error();
        const uint64_t aligned = vdev::alignedDeviceSize(dev->info().size);
        bool ok = true;
        for (int l : which) {
            const uint64_t start = vdev::labelOffset(l, aligned) + vdev::kLabelNvOffset;
            if (auto r = fillNvArea(area, *cfg, start); !r) return r;
            if (auto r = vdev::writeDeviceBytes(*dev, start, area); !r) {
                ok = false;
                last = r.error();
            }
        }
        if (ok) ++done;
    }
    if (done == 0) return makeError(UZFS_EIO, "label write failed on every device: " + last.message);
    return flushLeaves(leaves);
}

// S05 §8.3, S06 §6.3: labels 2 and 3 that belong to another pool get rings
// rebuilt from label 0 before this pool writes them: each valid slot is
// re-encoded for its new position (the verifier is the absolute offset),
// every other slot is zeroed.
Result<void> rebuildForeignTrailingRings(platform::Device& dev, uint32_t ashift) {
    auto labels = vdev::readDeviceLabels(dev);
    if (!labels || !labels->trailingForeign) return {};
    const uint64_t aligned = labels->alignedSize;
    const uint64_t slotSize = uint64_t(1) << vdev::uberblockSlotShift(ashift);
    std::vector<uint8_t> ring0(vdev::kLabelRingSize);
    const uint64_t ring0Start = vdev::labelOffset(0, aligned) + vdev::kLabelRingOffset;
    if (auto r = vdev::readDeviceBytes(dev, ring0Start, ring0); !r) return r;
    for (int l : {2, 3}) {
        const uint64_t start = vdev::labelOffset(l, aligned) + vdev::kLabelRingOffset;
        std::vector<uint8_t> ring(vdev::kLabelRingSize, 0);
        for (uint64_t n = 0; n < vdev::kLabelRingSize / slotSize; ++n) {
            auto ub = decodeUberblockSlot(std::span<const uint8_t>(ring0.data() + n * slotSize, slotSize),
                                          ring0Start + n * slotSize);
            if (!ub) continue;
            auto slot = encodeUberblockSlot(*ub, slotSize, start + n * slotSize);
            std::memcpy(ring.data() + n * slotSize, slot.data(), slotSize);
        }
        if (auto r = vdev::writeDeviceBytes(dev, start, ring); !r) return r;
    }
    return {};
}

uint64_t randomGuid(std::mt19937_64& rng, std::set<uint64_t>& used) {
    for (;;) {
        const uint64_t g = rng();
        if (g != 0 && used.insert(g).second) return g;
    }
}

} // namespace

// ---------------------------------------------------------------------------
// New trees

Result<NewTree> buildNewTree(const std::vector<TopLevelSpec>& tops, uint32_t forcedAshift, bool force) {
    if (tops.empty()) return makeError(UZFS_EINVAL, "a pool needs at least one top-level vdev");
    if (forcedAshift != 0 && (forcedAshift < 9 || forcedAshift > 16))
        return makeError(UZFS_EINVAL, "ashift must be 9–16 (S05 §7.2)");

    struct Opened {
        std::shared_ptr<platform::Device> dev;
        uint64_t allocatable = 0;   // A − 4.5 MiB (S05 §2.3)
    };
    std::map<std::string, Opened> opened;
    std::random_device seed;
    std::mt19937_64 rng((uint64_t(seed()) << 32) ^ seed());
    std::set<uint64_t> guids;
    const uint64_t poolGuid = randomGuid(rng, guids);

    auto openDevice = [&](const std::string& spec) -> Result<Opened> {
        if (opened.count(spec)) return makeError(UZFS_EINVAL, spec + " is named twice");
        auto dev = platform::DeviceRegistry::instance().open(spec, /*readOnly*/ false);
        if (!dev) return dev.error();
        if ((*dev)->info().readOnly) return makeError(UZFS_EROFS, spec + " is read-only");
        const uint64_t aligned = vdev::alignedDeviceSize((*dev)->info().size);
        if (aligned < vdev::kMinAlignedSize)
            return makeError(UZFS_EINVAL, spec + ": device too small for a pool member (S05 §2.5)");
        if (!force) {
            // Labels of another pool (active or exported) or of a spare or
            // cache device (S05 §7.1 states 0, 1, 3, 4) protect the device.
            if (auto labels = vdev::readDeviceLabels(**dev); labels) {
                if (const auto* l = vdev::chooseLabel(labels->labels)) {
                    const uint64_t state = l->config.getUint64("state").value_or(0);
                    if (state != 2)
                        return makeError(UZFS_EBUSY, spec + " holds a label of pool '" +
                                                         l->config.getString("name").value_or("?") + "' (state " +
                                                         std::to_string(state) + "); use force to overwrite it");
                }
            }
        }
        Opened o{dev.value(), vdev::dataAreaEnd(aligned) - vdev::kDataAreaStart};
        opened[spec] = o;
        return o;
    };

    auto leafTree = [&](const std::string& spec, uint64_t id) {
        NvList v;
        v.addString("type", spec.rfind("/dev/", 0) == 0 ? "disk" : "file");
        v.addUint64("id", id);
        v.addUint64("guid", randomGuid(rng, guids));
        v.addString("path", spec);
        v.addUint64("whole_disk", 0);   // given a device or file, not partitioned by us (S05 §2.6)
        return v;
    };

    std::vector<NvList> topTrees;
    for (size_t t = 0; t < tops.size(); ++t) {
        const TopLevelSpec& spec = tops[t];
        uint32_t parity = 0;
        bool mirror = false;
        if (spec.type == "mirror") {
            mirror = true;
            if (spec.devices.size() < 2) return makeError(UZFS_EINVAL, "a mirror needs at least two devices");
        } else if (spec.type == "raidz" || spec.type == "raidz1" || spec.type == "raidz2" || spec.type == "raidz3") {
            parity = spec.type == "raidz" ? 1 : uint32_t(spec.type.back() - '0');
            if (spec.devices.size() < parity + 1)   // S05 §6.4: at least nparity + 1 children
                return makeError(UZFS_EINVAL, spec.type + " needs at least " + std::to_string(parity + 1) + " devices");
        } else if (spec.type.empty() || spec.type == "disk" || spec.type == "file" || spec.type == "stripe") {
            if (spec.devices.size() != 1) return makeError(UZFS_EINVAL, "a single-device top-level vdev needs one device");
        } else {
            return makeError(UZFS_ENOTSUP, "top-level vdev type '" + spec.type + "' is not supported");
        }

        uint64_t smallest = UINT64_MAX;
        uint32_t ashift = 9;
        for (const auto& d : spec.devices) {
            auto o = openDevice(d);
            if (!o) return o.error();
            smallest = std::min(smallest, o->allocatable);
            const uint32_t sector = std::max<uint32_t>(o->dev->info().logicalSector, 512);
            const uint32_t shift = uint32_t(std::bit_width(sector) - 1);
            if (forcedAshift != 0 && forcedAshift < shift)
                return makeError(UZFS_EINVAL, d + ": ashift " + std::to_string(forcedAshift) +
                                                  " is below the device's sector size");
            ashift = std::max(ashift, shift);
        }
        if (forcedAshift != 0) ashift = forcedAshift;
        if (ashift > 16) return makeError(UZFS_EINVAL, "device sector size beyond ashift 16");
        const uint64_t S = uint64_t(1) << ashift;

        // asize (S05 §2.3, S21 §2): the DVA address space the devices allow.
        NvList top;
        uint64_t asize = 0;
        if (mirror || parity) {
            top.addString("type", mirror ? "mirror" : "raidz");
            top.addUint64("id", t);
            top.addUint64("guid", randomGuid(rng, guids));
            if (parity) top.addUint64("nparity", parity);
            std::vector<NvList> kids;
            for (size_t i = 0; i < spec.devices.size(); ++i) kids.push_back(leafTree(spec.devices[i], i));
            top.addNvListArray("children", std::move(kids));
            asize = smallest / S * S;
            if (parity) asize *= spec.devices.size();   // each child contributes asize / n
        } else {
            top = leafTree(spec.devices[0], t);
            asize = smallest / S * S;
        }
        // S05 §6.2 top-level keys.  metaslab_array 0: no array yet (S13 §2.1).
        top.addUint64("metaslab_array", 0);
        top.addUint64("metaslab_shift", space::chooseMetaslabShift(asize));
        top.addUint64("ashift", ashift);
        top.addUint64("asize", asize);
        top.addUint64("is_log", 0);
        top.addUint64("create_txg", kFirstTxg);
        topTrees.push_back(std::move(top));
    }

    NvList root;
    root.addString("type", "root");
    root.addUint64("id", 0);
    root.addUint64("guid", poolGuid);
    root.addNvListArray("children", std::move(topTrees));

    auto opener = [&](const std::string& path) -> Result<std::shared_ptr<platform::Device>> {
        auto it = opened.find(path);
        if (it == opened.end()) return makeError(UZFS_ENOENT, path + " was not opened");
        return it->second.dev;
    };
    vdev::VdevTreeBuilder::Options options;
    options.verifyLabels = false;
    options.poolVersion = 5000;
    auto built = vdev::VdevTreeBuilder::build(root, opener, options);
    if (!built) return built.error();
    NewTree out;
    out.root = std::move(built.value());
    out.vdevTree = std::move(root);
    return out;
}

// ---------------------------------------------------------------------------
// Labels

NvList labelConfigFor(const NvList& poolConfig, const NvList& topVdevTree, uint64_t leafGuid, uint64_t txg) {
    NvList c;
    const uint64_t version = poolConfig.getUint64("version").value_or(5000);
    const NvList* root = poolConfig.getNvList("vdev_tree");
    c.addUint64("version", version);
    c.addString("name", poolConfig.getString("name").value_or(""));
    c.addUint64("state", poolConfig.getUint64("state").value_or(0));   // S05 §7.1: 0 active
    c.addUint64("txg", txg);
    c.addUint64("pool_guid", poolConfig.getUint64("pool_guid").value_or(root ? root->getUint64("guid").value_or(0) : 0));
    c.addUint64("errata", poolConfig.getUint64("errata").value_or(0));
    if (auto h = poolConfig.getUint64("hostid"); h && *h != 0) c.addUint64("hostid", *h);
    for (const char* key : {"hostname", "comment", "compatibility"})
        if (auto v = poolConfig.getString(key)) c.addString(key, *v);
    c.addUint64("top_guid", topVdevTree.getUint64("guid").value_or(0));
    c.addUint64("guid", leafGuid);
    if (topVdevTree.getUint64("is_log").value_or(0) != 0) c.addUint64("is_log", 1);
    if (const auto* holes = poolConfig.getUint64Array("hole_array")) c.addUint64Array("hole_array", *holes);
    uint64_t children = 0;
    if (auto vc = poolConfig.getUint64("vdev_children")) children = *vc;
    else if (root && root->getNvListArray("children")) children = root->getNvListArray("children")->size();
    c.addUint64("vdev_children", children);
    if (auto split = poolConfig.getUint64("split_guid")) c.addUint64("split_guid", *split);
    c.addNvList("vdev_tree", withoutMosKeys(topVdevTree));
    if (version >= 5000) {
        const NvList* f = poolConfig.getNvList("features_for_read");
        c.addNvList("features_for_read", f ? *f : NvList());
    }
    // S05 §5.3: a label of a device being added has txg 0 and carries create_txg.
    if (txg == 0) c.addUint64("create_txg", topVdevTree.getUint64("create_txg").value_or(kFirstTxg));
    return c;
}

uint64_t guidSumOf(const NvList& vdevTree) {
    uint64_t sum = vdevTree.getUint64("guid").value_or(0);   // wraps modulo 2^64 (S06 §5.1)
    if (const auto* kids = vdevTree.getNvListArray("children"))
        for (const auto& k : *kids) sum += guidSumOf(k);
    return sum;
}

Result<void> writeLabels(vdev::Vdev& root, const NvList& poolConfig, uint64_t txg) {
    if (root.kind() != vdev::VdevKind::Root) return makeError(UZFS_EINVAL, "writeLabels needs the root vdev");
    auto tops = topTrees(poolConfig, root.children().size());
    if (!tops) return tops.error();
    const auto leaves = leavesOf(root);

    // Label bytes 8 192 … 262 143: boot-environment block (zeros, S05 §3.2),
    // nvlist area (§3.3) and the uberblock ring (zeros, §5.3).  The blank
    // area (§3.1) is never written.
    std::vector<uint8_t> region(vdev::kLabelSize - kBootEnvOffset);
    const std::span<uint8_t> area(region.data() + (vdev::kLabelNvOffset - kBootEnvOffset), vdev::kLabelNvSize);
    for (const auto& ref : leaves) {
        auto dev = ref.leaf->device();
        if (!dev) continue;
        auto cfg = leafLabel(poolConfig, *tops, ref, txg);
        if (!cfg) return cfg.error();
        const uint64_t aligned = vdev::alignedDeviceSize(dev->info().size);
        for (int l = 0; l < vdev::kLabelCount; ++l) {
            const uint64_t labelStart = vdev::labelOffset(l, aligned);
            std::fill(region.begin(), region.end(), 0);
            if (auto r = fillNvArea(area, *cfg, labelStart + vdev::kLabelNvOffset); !r) return r;
            if (auto r = vdev::writeDeviceBytes(*dev, labelStart + kBootEnvOffset, region); !r)
                return makeError(r.error().code, ref.leaf->state().path + ": label " + std::to_string(l) + ": " +
                                                     r.error().message);
        }
        if (auto r = dev->flush(); !r) return r;
    }
    return {};
}

Result<void> writeAuxLabels(platform::Device& dev, const NvList& auxConfig, const Uberblock& ubTemplate, uint32_t ashift) {
    std::vector<uint8_t> region(vdev::kLabelSize - kBootEnvOffset);
    const std::span<uint8_t> area(region.data() + (vdev::kLabelNvOffset - kBootEnvOffset), vdev::kLabelNvSize);
    const uint64_t slotSize = uint64_t(1) << vdev::uberblockSlotShift(ashift);
    const uint64_t aligned = vdev::alignedDeviceSize(dev.info().size);
    for (int l = 0; l < vdev::kLabelCount; ++l) {
        const uint64_t labelStart = vdev::labelOffset(l, aligned);
        std::fill(region.begin(), region.end(), 0);
        if (auto r = fillNvArea(area, auxConfig, labelStart + vdev::kLabelNvOffset); !r) return r;
        const uint64_t ringStart = labelStart + vdev::kLabelRingOffset;
        const auto slot = encodeUberblockSlot(ubTemplate, slotSize, ringStart);
        std::memcpy(region.data() + (vdev::kLabelRingOffset - kBootEnvOffset), slot.data(), slot.size());
        if (auto r = vdev::writeDeviceBytes(dev, labelStart + kBootEnvOffset, region); !r)
            return makeError(r.error().code, dev.info().name + ": label " + std::to_string(l) + ": " + r.error().message);
    }
    return dev.flush();
}

// ---------------------------------------------------------------------------
// Uberblocks and commits

uint64_t uberblockSlotFor(const Uberblock& ub, uint64_t slotCount) {
    // S06 §3.3: n = (t − e) mod (count − m).
    const uint64_t m = (ub.mmpValid() && ub.mmpDelay != 0) ? 1 : 0;
    const uint64_t e = (ub.reflowInfo >> 55) == 1 ? 1 : 0;
    return (ub.txg - e) % (slotCount - m);
}

std::vector<uint8_t> encodeUberblockSlot(const Uberblock& ub, uint64_t slotSize, uint64_t slotOffset) {
    std::vector<uint8_t> slot(slotSize, 0);
    auto put = [&](size_t word, uint64_t v) { codec::store64(slot.data() + word * 8, v, ub.order); };
    put(0, kUberblockMagic);
    put(1, ub.version);
    put(2, ub.txg);
    put(3, ub.guidSum);
    put(4, ub.timestamp);
    // root_bp: the sixteen words, in the uberblock's byte order (S06 §2.1).
    // A pointer whose words were never filled in is encoded from its fields.
    std::array<uint64_t, 16> bpWords = ub.rootBp.words;
    const bool haveWords = std::any_of(bpWords.begin(), bpWords.end(), [](uint64_t w) { return w != 0; });
    if (!haveWords && !format::describesHole(ub.rootBp))
        if (auto enc = format::encodeBlockPointerWords(ub.rootBp)) bpWords = *enc;
    for (size_t i = 0; i < 16; ++i) put(5 + i, bpWords[i]);
    put(21, ub.softwareVersion ? ub.softwareVersion : kSoftwareVersion);
    // S06 §2.2: the multihost magic is written with delay and config 0 when
    // multihost is off.
    put(22, kMmpMagic);
    put(23, ub.mmpValid() ? ub.mmpDelay : 0);
    put(24, ub.mmpValid() ? ub.mmpConfig : 0);
    put(25, ub.checkpointTxg);
    put(26, ub.reflowInfo);
    (void)codec::embeddedChecksumWrite(codec::EmbeddedKind::Label, slot, codec::labelVerifier(slotOffset), ub.order);
    return slot;
}

Result<void> commitTxg(vdev::Vdev& root, const Uberblock& ub, const NvList* newConfig) {
    if (root.kind() != vdev::VdevKind::Root) return makeError(UZFS_EINVAL, "commitTxg needs the root vdev");
    if (ub.txg == 0) return makeError(UZFS_EINVAL, "txg 0 is never committed (S06 §5.2)");
    if (!((ub.version >= 1 && ub.version <= 28) || ub.version == 5000))
        return makeError(UZFS_EINVAL, "uberblock version " + std::to_string(ub.version));
    if (ub.guidSum != vdevGuidSum(root))
        return makeError(UZFS_EINVAL, "uberblock guid sum does not match the vdev tree (S06 §5.1)");
    std::vector<const NvList*> tops;
    if (newConfig) {
        auto t = topTrees(*newConfig, root.children().size());
        if (!t) return t.error();
        tops = std::move(t.value());
    }
    const auto leaves = leavesOf(root);

    // Step 1: every block of the txg is durable.
    if (auto r = root.flush(); !r) return makeError(r.error().code, "flush before the uberblock: " + r.error().message);

    // Step 2: even labels.  Trailing labels of another pool first get rings
    // that cannot outrank this pool's uberblocks.
    if (newConfig) {
        for (const auto& ref : leaves)
            if (auto dev = ref.leaf->device(); dev && !dev->info().readOnly)
                if (auto r = rebuildForeignTrailingRings(*dev, ref.leaf->ashift()); !r) return r;
        if (auto r = writeLabelGroup(leaves, *newConfig, tops, ub.txg, {0, 2}); !r) return r;
    }

    // Step 4: the uberblock into slot n(t) of all four labels of every leaf.
    size_t done = 0;
    Error last = makeError(UZFS_EIO, "no writable device");
    for (const auto& ref : leaves) {
        auto dev = ref.leaf->device();
        if (!dev || dev->info().readOnly) continue;
        const uint64_t slotSize = uint64_t(1) << vdev::uberblockSlotShift(ref.leaf->ashift());
        const uint64_t slot = uberblockSlotFor(ub, vdev::kLabelRingSize / slotSize);
        const uint64_t aligned = vdev::alignedDeviceSize(dev->info().size);
        bool any = false;
        for (int l = 0; l < vdev::kLabelCount; ++l) {
            const uint64_t off = vdev::labelOffset(l, aligned) + vdev::kLabelRingOffset + slot * slotSize;
            if (auto r = vdev::writeDeviceBytes(*dev, off, encodeUberblockSlot(ub, slotSize, off)); r) any = true;
            else last = r.error();
        }
        if (any) ++done;
    }
    if (done == 0) return makeError(UZFS_EIO, "uberblock write failed on every device: " + last.message);
    if (auto r = flushLeaves(leaves); !r) return r;

    // Step 5: odd labels.
    if (newConfig)
        if (auto r = writeLabelGroup(leaves, *newConfig, tops, ub.txg, {1, 3}); !r) return r;
    return {};
}

} // namespace userzfs::pool
