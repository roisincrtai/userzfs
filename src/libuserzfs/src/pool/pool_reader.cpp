// pool_reader.cpp — device scan, configuration assembly and uberblock choice
// (spec S05 §8, S06 §5).
#include "pool_reader.h"

#include "../codec/features.h"
#include "../platform/device.h"
#include "../vdev/label.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>

namespace userzfs::pool {

using codec::NvList;
using codec::NvPair;

// ---------------------------------------------------------------------------
// Scan

std::vector<DeviceLabelInfo> readLabels(const std::vector<std::string>& specs) {
    std::vector<DeviceLabelInfo> out;
    for (const auto& spec : specs) {
        DeviceLabelInfo info;
        info.path = spec;
        auto dev = platform::DeviceRegistry::instance().open(spec, /*readOnly*/ true);
        if (!dev) {
            info.error = dev.error().message;
            out.push_back(std::move(info));
            continue;
        }
        info.readable = true;
        auto labels = vdev::readDeviceLabels(**dev);
        if (!labels) {
            info.error = labels.error().message;
        } else {
            for (auto& rec : labels->labels) info.labels.push_back(Label{rec.index, rec.txg, std::move(rec.config)});
            if (info.labels.empty()) {
                info.error = "no valid label";
                for (const auto& n : labels->notes) info.error += "; " + n;
            }
        }
        out.push_back(std::move(info));
    }
    return out;
}

namespace {

// S05 §8.3 without a txg limit, over already validated labels.
const Label* newestLabel(const std::vector<Label>& labels) {
    const Label* best = nullptr;
    for (const auto& l : labels)
        if (!best || l.txg > best->txg) best = &l;
    return best;
}

bool isLeafType(const std::string& t) { return t == "disk" || t == "file"; }

// Copy of `in` with one pair set (replacing any pair of that name).
NvList withPair(const NvList& in, NvPair pair) {
    NvList out(in.flags());
    for (const auto& p : in.pairs())
        if (p.name != pair.name) out.add(p);
    out.add(std::move(pair));
    return out;
}

struct Member {
    const DeviceLabelInfo* device;
    const Label* label;
    uint64_t leafGuid;
};

// Points each leaf of a top-level tree at the device spec where its label was
// found (S05 §8.5 item 3: paths are hints, identity is the label guid).
NvList rewriteLeafPaths(const NvList& tree, const std::map<uint64_t, std::string>& specByGuid,
                        std::set<uint64_t>& used, std::vector<std::string>& problems) {
    const std::string type = tree.getString("type").value_or("");
    if (isLeafType(type)) {
        const uint64_t guid = tree.getUint64("guid").value_or(0);
        auto it = specByGuid.find(guid);
        if (it == specByGuid.end()) {
            problems.push_back("missing device: " + type + " guid " + std::to_string(guid) + " (last path " +
                               tree.getString("path").value_or("?") + ")");
            return tree;
        }
        used.insert(guid);
        return withPair(tree, NvPair{"path", codec::NvType::String, it->second});
    }
    const auto* kids = tree.getNvListArray("children");
    if (!kids) return tree;
    std::vector<NvList> rewritten;
    for (const auto& kid : *kids) rewritten.push_back(rewriteLeafPaths(kid, specByGuid, used, problems));
    return withPair(tree, NvPair{"children", codec::NvType::NvListArray, std::move(rewritten)});
}

NvList placeholderTopLevel(const char* type, uint64_t id) {
    NvList v;
    v.addString("type", type);
    v.addUint64("id", id);
    v.addUint64("guid", 0);
    if (std::strcmp(type, "hole") == 0) v.addUint64("is_hole", 1);
    return v;
}

// Bound on top-level vdev ids and counts read from labels (corrupt values
// would otherwise make assembly build billions of placeholders).
constexpr uint64_t kMaxTopLevelVdevs = 1 << 16;

// S05 §8.4 for one pool's members.
PoolCandidate assemble(uint64_t poolGuid, const std::vector<Member>& members) {
    PoolCandidate cand;
    cand.guid = poolGuid;

    const Member* newest = nullptr;
    for (const auto& m : members)
        if (!newest || m.label->txg > newest->label->txg) newest = &m;
    const NvList& top = newest->label->config;
    cand.name = top.getString("name").value_or("");
    cand.txg = newest->label->txg;
    cand.state = top.getUint64("state").value_or(0);
    cand.hostname = top.getString("hostname").value_or("");

    // Step 2: one vdev_tree per top-level vdev, from its newest label.
    std::map<uint64_t, const Member*> byTop;
    for (const auto& m : members) {
        const uint64_t tg = m.label->config.getUint64("top_guid").value_or(0);
        auto& slot = byTop[tg];
        if (!slot || m.label->txg > slot->label->txg) slot = &m;
    }

    // Device spec per leaf guid; a second spec for the same device is a duplicate.
    std::map<uint64_t, std::string> specByGuid;
    for (const auto& m : members) {
        auto [it, inserted] = specByGuid.emplace(m.leafGuid, m.device->path);
        if (inserted) {
            cand.paths.push_back(m.device->path);
        } else {
            cand.problems.push_back("device " + m.device->path + " duplicates " + it->second + ", ignored");
        }
    }

    // Step 3: the number of top-level vdevs and the holes.
    std::map<uint64_t, std::pair<NvList, uint64_t>> trees;   // id -> (tree, label txg)
    std::set<uint64_t> used;
    for (const auto& [topGuid, m] : byTop) {
        const NvList* tree = m->label->config.getNvList("vdev_tree");
        if (!tree) {
            cand.problems.push_back("label of " + m->device->path + " has no vdev_tree");
            continue;
        }
        const uint64_t id = tree->getUint64("id").value_or(0);
        if (id >= kMaxTopLevelVdevs) {
            cand.problems.push_back("top-level vdev id " + std::to_string(id) + " is implausible, ignored");
            continue;
        }
        auto it = trees.find(id);
        if (it != trees.end()) {
            cand.problems.push_back("two top-level vdevs claim id " + std::to_string(id));
            if (it->second.second >= m->label->txg) continue;
        }
        trees[id] = {rewriteLeafPaths(*tree, specByGuid, used, cand.problems), m->label->txg};
    }
    uint64_t children = 0;
    if (auto vc = top.getUint64("vdev_children")) {
        children = *vc;
    } else {
        for (const auto& [id, t] : trees) children = std::max(children, id + 1);   // pools before version 19
    }
    if (children > kMaxTopLevelVdevs) {
        // A label whose checksum verified but whose count is absurd: a
        // corrupt configuration must not make the importer loop for ever.
        cand.problems.push_back("vdev_children " + std::to_string(children) + " is implausible");
        children = trees.empty() ? 0 : trees.rbegin()->first + 1;
    }
    if (!trees.empty() && trees.rbegin()->first >= children) {
        cand.problems.push_back("top-level vdev id beyond vdev_children");
        children = trees.rbegin()->first + 1;
    }
    std::set<uint64_t> holes;
    if (const auto* ha = top.getUint64Array("hole_array")) holes.insert(ha->begin(), ha->end());

    // Step 4: the root vertex.
    std::vector<NvList> tops;
    for (uint64_t id = 0; id < children; ++id) {
        auto it = trees.find(id);
        if (it != trees.end()) {
            tops.push_back(it->second.first);
        } else if (holes.count(id)) {
            tops.push_back(placeholderTopLevel("hole", id));
        } else {
            cand.problems.push_back("missing top-level vdev " + std::to_string(id));
            tops.push_back(placeholderTopLevel("missing", id));
        }
    }
    for (const auto& m : members)
        if (!used.count(m.leafGuid) && specByGuid[m.leafGuid] == m.device->path)
            cand.problems.push_back("device " + m.device->path + " is not in the assembled configuration");

    NvList root;
    root.addString("type", "root");
    root.addUint64("id", 0);
    root.addUint64("guid", poolGuid);
    root.addNvListArray("children", std::move(tops));

    // Step 5: pool-wide keys from the newest label, then the tree.
    NvList& cfg = cand.config;
    for (const char* key : {"version", "name", "state", "txg", "pool_guid", "errata", "hostid", "hostname", "comment",
                            "compatibility", "vdev_children", "hole_array", "features_for_read"})
        if (const NvPair* p = top.find(key)) cfg.add(*p);
    if (!cfg.has("vdev_children")) cfg.addUint64("vdev_children", children);
    cfg.addNvList("vdev_tree", std::move(root));
    return cand;
}

} // namespace

std::vector<PoolCandidate> findPools(const std::vector<DeviceLabelInfo>& devices) {
    // Step 1: group pool-member labels by pool guid (auxiliary labels, state
    // 3 or 4, have none and are skipped).
    std::map<uint64_t, std::vector<Member>> pools;
    for (const auto& dev : devices) {
        const Label* label = newestLabel(dev.labels);
        if (!label) continue;
        const auto state = label->config.getUint64("state").value_or(0);
        const auto poolGuid = label->config.getUint64("pool_guid");
        if (state == 3 || state == 4 || !poolGuid) continue;
        pools[*poolGuid].push_back(Member{&dev, label, label->config.getUint64("guid").value_or(0)});
    }
    std::vector<PoolCandidate> out;
    for (const auto& [guid, members] : pools) out.push_back(assemble(guid, members));
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        return a.name != b.name ? a.name < b.name : a.guid < b.guid;
    });
    std::vector<std::string> searched;
    for (const auto& dev : devices)
        if (dev.readable) searched.push_back(dev.path);
    for (auto& c : out) c.searched = searched;
    return out;
}

// ---------------------------------------------------------------------------
// Open

namespace {

struct LeafInfo {
    vdev::Vdev* leaf;
    uint32_t topAshift;
};

void collectLeaves(vdev::Vdev& v, uint32_t topAshift, std::vector<LeafInfo>& out) {
    if (v.kind() == vdev::VdevKind::Disk || v.kind() == vdev::VdevKind::File) {
        out.push_back({&v, topAshift});
        return;
    }
    for (const auto& c : v.children()) collectLeaves(*c, topAshift ? topAshift : c->ashift(), out);
}

// One distinct uberblock and the devices that hold it.
struct Found {
    Uberblock ub;
    std::vector<std::string> devices;
};

bool sameUberblock(const Uberblock& a, const Uberblock& b) {
    return compareUberblocks(a, b) == 0 && a.guidSum == b.guidSum && a.rootBp.raw == b.rootBp.raw &&
           a.reflowInfo == b.reflowInfo && a.checkpointTxg == b.checkpointTxg;
}

} // namespace

Result<std::unique_ptr<PoolReader>> PoolReader::open(const PoolCandidate& candidate, const OpenOptions& options) {
    const NvList* tree = candidate.config.getNvList("vdev_tree");
    if (!tree) return makeError(UZFS_EINVAL, "pool configuration has no vdev_tree");

    // Only devices the scan attributed to this pool are opened; other paths in
    // the configuration are stale hints.  A candidate without paths (e.g. from
    // a cache file) trusts the configuration's paths.
    const std::set<std::string> allowed(candidate.paths.begin(), candidate.paths.end());
    auto opener = [&](const std::string& path) -> Result<std::shared_ptr<platform::Device>> {
        if (!allowed.empty() && !allowed.count(path))
            return makeError(UZFS_ENOENT, "device not found by the scan");
        return platform::DeviceRegistry::instance().open(path, options.readOnly);
    };
    vdev::VdevTreeBuilder::Options buildOptions;
    buildOptions.poolVersion = candidate.config.getUint64("version").value_or(1);   // S05 §5.1: absent = 1
    auto root = vdev::VdevTreeBuilder::build(*tree, opener, buildOptions);
    if (!root) return root.error();

    auto reader = std::unique_ptr<PoolReader>(new PoolReader());
    reader->m_name = candidate.name;
    reader->m_guid = candidate.guid;
    reader->m_root = std::move(root.value());

    // S06 §5.3: every slot of every trusted label of every readable leaf.
    std::vector<LeafInfo> leaves;
    collectLeaves(*reader->m_root, reader->m_root->kind() == vdev::VdevKind::Root ? 0 : reader->m_root->ashift(),
                  leaves);
    std::map<std::string, vdev::DeviceLabels> labelsByDevice;
    std::vector<Found> found;
    std::vector<uint8_t> ring(vdev::kLabelRingSize);
    for (const auto& [leaf, topAshift] : leaves) {
        auto dev = leaf->device();
        if (!dev) {
            reader->m_warnings.push_back("leaf " + std::to_string(leaf->guid()) + " (" + leaf->state().path +
                                         ") not available: " + leaf->state().error);
            continue;
        }
        auto labels = vdev::readDeviceLabels(*dev);
        if (!labels) continue;
        // §3.1, §5.3 (rev. 2): the slot size follows the top-level ashift of
        // the configuration in use, not the label being read, so rings of
        // labels whose nvlist area is invalid are read too.
        const uint32_t shift = vdev::uberblockSlotShift(topAshift);
        const uint64_t slotSize = uint64_t(1) << shift;
        for (int l : labels->ringLabels()) {
            const uint64_t ringStart = vdev::labelOffset(l, labels->alignedSize) + vdev::kLabelRingOffset;
            if (!vdev::readDeviceBytes(*dev, ringStart, ring)) continue;
            for (uint64_t n = 0; n < vdev::kLabelRingSize / slotSize; ++n) {
                const uint64_t slotOffset = ringStart + n * slotSize;
                auto ub = decodeUberblockSlot(std::span<const uint8_t>(ring.data() + n * slotSize, slotSize), slotOffset);
                if (!ub || ub->txg == 0) continue;   // §5.2: txg 0 is never selectable
                ub->label = l;
                ub->slot = int(n);
                ub->device = leaf->state().path;
                auto same = std::find_if(found.begin(), found.end(),
                                         [&](const Found& f) { return sameUberblock(f.ub, *ub); });
                if (same == found.end()) {
                    found.push_back(Found{std::move(ub.value()), {leaf->state().path}});
                } else if (std::find(same->devices.begin(), same->devices.end(), leaf->state().path) ==
                           same->devices.end()) {
                    same->devices.push_back(leaf->state().path);
                }
            }
        }
        labelsByDevice[leaf->state().path] = std::move(labels.value());
    }
    if (found.empty()) return makeError(UZFS_ECORRUPT, "no valid uberblock on any device");

    // §5.4 ordering, newest first.
    std::stable_sort(found.begin(), found.end(),
                     [](const Found& a, const Found& b) { return compareUberblocks(a.ub, b.ub) > 0; });
    for (const auto& f : found) reader->m_uberblocks.push_back(f.ub);

    // §5.5 steps 1–4.
    const Found& latest = found.front();
    const Found* best = nullptr;
    for (const auto& f : found)
        if (options.maxTxg == 0 || f.ub.txg <= options.maxTxg) {
            best = &f;
            break;
        }
    if (!best) return makeError(UZFS_ENOENT, "no uberblock at or below txg " + std::to_string(options.maxTxg));
    if (best->ub.reflowInfo != latest.ub.reflowInfo)
        return makeError(UZFS_ENOTSUP, "cannot rewind across raidz expansion progress (S06 §5.5)");

    reader->m_nextTxg = latest.ub.txg + 1;

    // Step 5: the label configuration of a leaf that holds the chosen uberblock,
    // no newer than its txg (S05 §8.3, §8.5 item 2).  Only an extreme rewind
    // (an explicit txg bound, or a caller retrying below t_latest − 2) may
    // fall back to a label without the bound.
    const vdev::LabelRecord* label = nullptr;
    for (const auto& path : best->devices) {
        auto it = labelsByDevice.find(path);
        if (it != labelsByDevice.end() && (label = vdev::chooseLabel(it->second.labels, best->ub.txg))) break;
    }
    if (!label && (options.extremeRewind || options.maxTxg != 0)) {
        for (const auto& path : best->devices) {
            auto it = labelsByDevice.find(path);
            if (it != labelsByDevice.end() && (label = vdev::chooseLabel(it->second.labels))) break;
        }
    }
    if (!label)
        return makeError(UZFS_ECORRUPT, "no label configuration at or below txg " + std::to_string(best->ub.txg));
    if (label->config.getUint64("pool_guid") != candidate.guid)
        return makeError(UZFS_ECORRUPT, "label of the chosen uberblock names another pool");

    // Step 6: pool version, and the features the MOS needs, refused here
    // at label level before any block is read (rev. 2).
    if (auto r = checkLabelFeatures(label->config, best->ub.version); !r) return r.error();
    if (best->ub.version >= 5000)
        for (const auto& p : label->config.getNvList("features_for_read")->pairs())
            reader->m_featuresForRead.push_back(p.name);

    // S06 §5.1: informative only.  The assembled tree is untrusted; the
    // binding check is checkGuidSum() on the MOS tree (§5.6), made by the
    // import layer.  No uberblock was chosen or skipped because of it.
    const uint64_t sum = vdevGuidSum(*reader->m_root);
    if (sum != best->ub.guidSum)
        reader->m_warnings.push_back("vdev guid sum " + std::to_string(sum) + " differs from the uberblock's " +
                                     std::to_string(best->ub.guidSum) + ": some vdevs are missing");

    // Step 7: an active pool with multihost on may be in use by another host.
    // Writers must run the activity check (S32), which this library does not
    // implement: a read-write open is refused, a read-only open reports it.
    if (label->config.getUint64("state").value_or(0) == 0 && best->ub.mmpValid() && best->ub.mmpDelay != 0) {
        if (!options.readOnly)
            return makeError(UZFS_EBUSY, "pool is active with multihost on; the activity check (S32) is not supported");
        reader->m_warnings.push_back("pool is active with multihost on: it may be imported on host '" +
                                     label->config.getString("hostname").value_or("?") + "'");
    }

    reader->m_uberblock = best->ub;
    reader->m_config = label->config;
    return reader;
}

vdev::Vdev* PoolReader::topLevel(uint32_t id) {
    if (!m_root) return nullptr;
    if (m_root->kind() != vdev::VdevKind::Root) return id == m_root->id() ? m_root.get() : nullptr;
    return id < m_root->children().size() ? m_root->children()[id].get() : nullptr;
}

} // namespace userzfs::pool
