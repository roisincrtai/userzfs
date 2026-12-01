// vdev.cpp — the read side of the vdev tree (specs S05, S07 §4.2, S21).
//
// Vertex classes:
//   RootVdev       dispatches a DVA to the top-level vdev it names (S07 §2.2)
//   LeafVdev       disk or file: data-area offset + 4 MiB on the device (S05 §2.3)
//   MirrorVdev     mirror, replacing, spare: every child holds the whole block (S05 §6.5)
//   RaidzVdev      columns and parity over the children (S21)
//   PlaceholderVdev hole and missing top-level vdevs: nothing to read
#include "vdev.h"

#include "label.h"
#include "raidz.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <optional>

namespace userzfs::vdev {

using codec::NvList;

// ---------------------------------------------------------------------------
// Base class

std::string Vdev::typeName() const {
    if (!m_typeName.empty()) return m_typeName;
    switch (m_kind) {
    case VdevKind::Root: return "root";
    case VdevKind::Mirror: return "mirror";
    case VdevKind::Raidz: return "raidz" + std::to_string(m_nparity);
    case VdevKind::Disk: return "disk";
    case VdevKind::File: return "file";
    case VdevKind::Hole: return "hole";
    case VdevKind::Missing: return "missing";
    case VdevKind::Unsupported: break;
    }
    return "unsupported";
}

Result<void> Vdev::readLeaf(uint64_t, std::span<uint8_t>) {
    return makeError(UZFS_ENOTSUP, typeName() + ": not readable by offset");
}

namespace {

// Variants past the last one end the block layer's loop (doc/design/m1-read.md).
Error noMoreVariants() { return makeError(UZFS_ENOENT, "no more variants"); }

// ---------------------------------------------------------------------------
// Leaves

class LeafVdev final : public Vdev {
public:
    std::shared_ptr<platform::Device> device() const override { return m_device; }

    Result<void> readDva(const format::Dva& dva, std::span<uint8_t> out, int variant) override {
        if (variant != 0) return noMoreVariants();
        return readLeaf(dva.offset, out);
    }

    Result<void> readLeaf(uint64_t offset, std::span<uint8_t> out) override {
        if (!m_device) return makeError(UZFS_EIO, "device " + m_state.path + " is not available: " + m_state.error);
        const uint64_t physical = offset + kDataAreaStart;       // S05 §2.3
        if (physical < offset || physical + out.size() > m_dataEnd || physical + out.size() < physical)
            return makeError(UZFS_EIO, "read beyond the data area of " + m_state.path);
        return readDeviceBytes(*m_device, physical, out);
    }

    std::shared_ptr<platform::Device> m_device;
    uint64_t m_dataEnd = 0;
};

// ---------------------------------------------------------------------------
// Hole and missing top-level vdevs

class PlaceholderVdev final : public Vdev {
public:
    Result<void> readDva(const format::Dva&, std::span<uint8_t>, int variant) override {
        if (variant != 0) return noMoreVariants();
        return makeError(UZFS_EIO, "top-level vdev " + std::to_string(m_id) + " is a " + typeName());
    }
    Result<void> readLeaf(uint64_t, std::span<uint8_t>) override {
        return makeError(UZFS_EIO, "top-level vdev " + std::to_string(m_id) + " is a " + typeName());
    }
};

// ---------------------------------------------------------------------------
// Mirror-like vertices

class MirrorVdev final : public Vdev {
public:
    // Variant k is the k-th way over the children in order: child 0's
    // variants first, then child 1's, ... (a child that is itself mirror-like
    // contributes several).
    Result<void> readDva(const format::Dva& dva, std::span<uint8_t> out, int variant) override {
        if (variant < 0) return makeError(UZFS_EINVAL, "negative variant");
        for (const auto& child : m_children) {
            const int count = child->variantCount();
            if (variant < count) return child->readDva(dva, out, variant);
            variant -= count;
        }
        return noMoreVariants();
    }

    // Used when this vertex is a raidz child: the first child that reads.
    Result<void> readLeaf(uint64_t offset, std::span<uint8_t> out) override {
        Error last = makeError(UZFS_EIO, typeName() + " has no children");
        for (const auto& child : m_children) {
            auto r = child->readLeaf(offset, out);
            if (r) return r;
            last = r.error();
        }
        return last;
    }

    int variantCount() const override {
        int total = 0;
        for (const auto& child : m_children) total += child->variantCount();
        return total;
    }
};

// ---------------------------------------------------------------------------
// raidz

// The n-th (1-based) set of columns a reconstruction treats as bad: sets of
// one column first, then two, then up to `p`, each in lexicographic order.
// Sets made only of parity columns are skipped (they rebuild nothing).
bool reconstructionSet(uint32_t acols, uint32_t p, uint64_t n, std::vector<uint32_t>& out) {
    for (uint32_t k = 1; k <= p && k <= acols; ++k) {
        std::vector<uint32_t> set(k);
        for (uint32_t i = 0; i < k; ++i) set[i] = i;
        for (;;) {
            if (set.back() >= p) {          // contains a data column
                if (--n == 0) {
                    out = set;
                    return true;
                }
            }
            // Next combination.
            int i = int(k) - 1;
            while (i >= 0 && set[size_t(i)] == acols - k + uint32_t(i)) --i;
            if (i < 0) break;
            ++set[size_t(i)];
            for (uint32_t j = uint32_t(i) + 1; j < k; ++j) set[j] = set[j - 1] + 1;
        }
    }
    return false;
}

class RaidzVdev final : public Vdev {
public:
    Result<void> readDva(const format::Dva& dva, std::span<uint8_t> out, int variant) override {
        if (variant < 0) return makeError(UZFS_EINVAL, "negative variant");
        auto mapped = raidzMapBlock(uint32_t(m_children.size()), m_nparity, m_ashift, dva.offset, out.size());
        if (!mapped) return variant == 0 ? Result<void>(mapped.error()) : Result<void>(noMoreVariants());
        const RaidzMap& map = mapped.value();
        // S21 Q3: never read outside the copy's allocation.
        if (dva.asize != 0 && dva.asize < map.asize())
            return variant == 0 ? Result<void>(makeError(UZFS_ECORRUPT, "raidz: DVA asize smaller than the layout"))
                                : Result<void>(noMoreVariants());
        if (variant == 0) return readDataColumns(dva, map, out);
        return reconstruct(dva, map, out, uint64_t(variant));
    }

private:
    // Variant 0: the data columns only, concatenated in column order (S21 §4.4, §7.8).
    Result<void> readDataColumns(const format::Dva& dva, const RaidzMap& map, std::span<uint8_t> out) {
        {
            std::lock_guard<std::mutex> lock(m_cacheMutex);
            if (m_cache.valid && m_cache.offset == dva.offset && m_cache.size == out.size()) m_cache.valid = false;
        }
        std::vector<uint8_t> padded;
        std::span<uint8_t> target = out;
        if (out.size() != map.dataBytes()) {
            padded.resize(map.dataBytes());
            target = padded;
        }
        uint64_t pos = 0;
        for (size_t c = map.parity; c < map.columns.size(); ++c) {
            const RaidzColumn& col = map.columns[c];
            auto r = m_children[col.child]->readLeaf(col.offset, target.subspan(pos, col.size));
            if (!r) return makeError(UZFS_EIO, "raidz column " + std::to_string(c) + ": " + r.error().message);
            pos += col.size;
        }
        if (!padded.empty()) std::memcpy(out.data(), padded.data(), out.size());
        return {};
    }

    // Variants ≥ 1: every column is read once per block (kept in a one-entry
    // cache for the rest of the sweep), then the chosen set is rebuilt.
    Result<void> reconstruct(const format::Dva& dva, const RaidzMap& map, std::span<uint8_t> out, uint64_t variant) {
        std::vector<uint32_t> bad;
        if (!reconstructionSet(uint32_t(map.columns.size()), map.parity, variant, bad)) return noMoreVariants();

        std::vector<std::vector<uint8_t>> cols;
        std::vector<bool> readOk;
        {
            std::lock_guard<std::mutex> lock(m_cacheMutex);
            if (!(m_cache.valid && m_cache.offset == dva.offset && m_cache.size == out.size())) {
                m_cache.columns.assign(map.columns.size(), {});
                m_cache.ok.assign(map.columns.size(), false);
                for (size_t c = 0; c < map.columns.size(); ++c) {
                    const RaidzColumn& col = map.columns[c];
                    m_cache.columns[c].resize(col.size);
                    m_cache.ok[c] = bool(m_children[col.child]->readLeaf(col.offset, m_cache.columns[c]));
                }
                m_cache.offset = dva.offset;
                m_cache.size = out.size();
                m_cache.valid = true;
            }
            cols = m_cache.columns;
            readOk = m_cache.ok;
        }

        std::vector<bool> usable = readOk;
        std::vector<uint32_t> rebuild;
        for (uint32_t c : bad) {
            usable[c] = false;
            if (c >= map.parity) rebuild.push_back(c);
        }
        auto r = raidzRebuild(map.parity, cols, usable, rebuild);
        if (!r) return makeError(UZFS_EIO, r.error().message);

        uint64_t pos = 0;
        for (size_t c = map.parity; c < cols.size() && pos < out.size(); ++c) {
            const size_t n = size_t(std::min<uint64_t>(cols[c].size(), out.size() - pos));
            std::memcpy(out.data() + pos, cols[c].data(), n);
            pos += n;
        }
        return {};
    }

    struct ColumnCache {
        bool valid = false;
        uint64_t offset = 0, size = 0;
        std::vector<std::vector<uint8_t>> columns;
        std::vector<bool> ok;
    };
    std::mutex m_cacheMutex;
    ColumnCache m_cache;
};

// ---------------------------------------------------------------------------
// Root

class RootVdev final : public Vdev {
public:
    Result<void> readDva(const format::Dva& dva, std::span<uint8_t> out, int variant) override {
        if (dva.vdev >= m_children.size()) {
            if (variant != 0) return noMoreVariants();
            return makeError(UZFS_ECORRUPT, "DVA names top-level vdev " + std::to_string(dva.vdev) + " of " +
                                                std::to_string(m_children.size()));
        }
        return m_children[dva.vdev]->readDva(dva, out, variant);
    }
};

} // namespace

// ---------------------------------------------------------------------------
// Builder

// Constructs vertex objects; a friend of Vdev so it can fill the protected fields.
class VdevTreeBuilderImpl;

namespace {

constexpr int kMaxTreeDepth = 8;

struct BuildContext {
    const VdevTreeBuilder::Opener& open;
    std::optional<uint64_t> poolGuid;
};

} // namespace

class VdevTreeBuilderImpl {
public:
    static Result<std::unique_ptr<Vdev>> node(const NvList& nv, BuildContext& ctx, int depth, bool topLevel,
                                              uint32_t ashift);
    static void fill(Vdev& v, VdevKind kind, const NvList& nv, uint32_t ashift) {
        v.m_kind = kind;
        v.m_guid = nv.getUint64("guid").value_or(0);
        v.m_id = nv.getUint64("id").value_or(0);
        v.m_ashift = ashift;
    }
    static void setTop(Vdev& v, const NvList& nv) {
        v.m_asize = nv.getUint64("asize").value_or(0);
        v.m_isLog = nv.getUint64("is_log").value_or(0) != 0;
    }
    static void setType(Vdev& v, std::string type) { v.m_typeName = std::move(type); }
    static void setParity(Vdev& v, uint32_t p) { v.m_nparity = p; }
    static std::vector<std::unique_ptr<Vdev>>& children(Vdev& v) { return v.m_children; }
    static VdevState& state(Vdev& v) { return v.m_state; }
    static Result<void> openLeaf(LeafVdev& leaf, const NvList& nv, BuildContext& ctx, bool topLevel);
};

Result<void> VdevTreeBuilderImpl::openLeaf(LeafVdev& leaf, const NvList& nv, BuildContext& ctx, bool topLevel) {
    VdevState& st = state(leaf);
    const auto path = nv.getString("path");
    if (!path || path->empty()) {
        st.error = "no device path";
        return {};
    }
    st.path = *path;
    auto dev = ctx.open(*path);
    if (!dev) {
        st.error = dev.error().message;
        return {};
    }
    auto labels = readDeviceLabels(**dev);
    if (!labels) {
        st.error = labels.error().message;
        return {};
    }
    const LabelRecord* label = chooseLabel(labels->labels);
    if (!label) {
        st.error = "no valid label";
        return {};
    }
    // S05 §8.5 step 4: the label must describe this leaf of this pool.
    const NvList& cfg = label->config;
    const uint64_t labelGuid = cfg.getUint64("guid").value_or(0);
    const bool sameLeaf = labelGuid == leaf.guid() ||
                          (nv.getUint64("orig_guid") && *nv.getUint64("orig_guid") == labelGuid) ||
                          (topLevel && cfg.getUint64("top_guid") == leaf.guid());
    if (!sameLeaf) {
        st.error = "label guid " + std::to_string(labelGuid) + " does not match vdev guid " + std::to_string(leaf.guid());
        return {};
    }
    if (ctx.poolGuid) {
        if (cfg.getUint64("pool_guid") != ctx.poolGuid) {
            st.error = "label belongs to another pool";
            return {};
        }
        if (cfg.getUint64("split_guid") == ctx.poolGuid) {
            st.error = "device was split off into another pool";
            return {};
        }
    }
    leaf.m_device = dev.value();
    leaf.m_dataEnd = dataAreaEnd(labels->alignedSize);
    st.open = true;
    st.error.clear();
    return {};
}

Result<std::unique_ptr<Vdev>> VdevTreeBuilderImpl::node(const NvList& nv, BuildContext& ctx, int depth,
                                                        bool topLevel, uint32_t ashift) {
    if (depth > kMaxTreeDepth) return makeError(UZFS_ECORRUPT, "vdev tree too deep");
    const auto type = nv.getString("type");
    if (!type) return makeError(UZFS_ECORRUPT, "vdev without a type");
    if (!nv.getUint64("guid") && *type != "hole" && *type != "missing")
        return makeError(UZFS_ECORRUPT, *type + " vdev without a guid");

    // Top-level vdevs carry the sector shift for their whole subtree (S05 §6.2).
    if (topLevel) {
        if (auto a = nv.getUint64("ashift")) ashift = uint32_t(*a);
        const bool needsAshift = *type != "hole" && *type != "missing" && *type != "indirect";
        if (needsAshift && (ashift < 9 || ashift > 16))
            return makeError(UZFS_ECORRUPT, "top-level vdev with ashift " + std::to_string(ashift));
    }

    // Children of interior vertices, built with the same ashift.  The array
    // index must equal the child's id (S05 §6.1, §6.4).
    auto buildChildren = [&](Vdev& parent, bool childrenAreTop) -> Result<void> {
        const auto* kids = nv.getNvListArray("children");
        if (!kids || kids->empty()) return makeError(UZFS_ECORRUPT, *type + " vdev without children");
        for (size_t i = 0; i < kids->size(); ++i) {
            const NvList& kid = (*kids)[i];
            if (kid.getUint64("id").value_or(i) != i)
                return makeError(UZFS_ECORRUPT, "vdev child " + std::to_string(i) + " has id " +
                                                    std::to_string(*kid.getUint64("id")));
            auto child = node(kid, ctx, depth + 1, childrenAreTop, ashift);
            if (!child) return child.error();
            children(parent).push_back(std::move(child.value()));
        }
        return {};
    };

    std::unique_ptr<Vdev> v;
    if (*type == "root") {
        if (depth != 0) return makeError(UZFS_ECORRUPT, "root vdev below the top");
        auto root = std::make_unique<RootVdev>();
        fill(*root, VdevKind::Root, nv, ashift);
        if (!ctx.poolGuid) ctx.poolGuid = root->guid();
        if (auto r = buildChildren(*root, true); !r) return r.error();
        return std::unique_ptr<Vdev>(std::move(root));
    }
    if (*type == "disk" || *type == "file") {
        auto leaf = std::make_unique<LeafVdev>();
        fill(*leaf, *type == "disk" ? VdevKind::Disk : VdevKind::File, nv, ashift);
        if (auto r = openLeaf(*leaf, nv, ctx, topLevel); !r) return r.error();
        v = std::move(leaf);
    } else if (*type == "mirror" || *type == "replacing" || *type == "spare") {
        // replacing and spare behave as mirrors (S05 §6.5).
        auto m = std::make_unique<MirrorVdev>();
        fill(*m, VdevKind::Mirror, nv, ashift);
        if (*type != "mirror") setType(*m, *type);
        if (auto r = buildChildren(*m, false); !r) return r.error();
        v = std::move(m);
    } else if (*type == "raidz") {
        if (!topLevel) return makeError(UZFS_ECORRUPT, "raidz vdev below the top level");
        // Expanded raidz uses a birth-dependent layout (S21 §2, S31): not readable yet.
        if (nv.has("raidz_expanding") || nv.has("raidz_expand_txgs"))
            return makeError(UZFS_ENOTSUP, "raidz expansion layout (S31) is not supported");
        const uint64_t p = nv.getUint64("nparity").value_or(1);   // absent before version 3 (S05 §6.4)
        if (p < 1 || p > 3) return makeError(UZFS_ENOTSUP, "raidz with nparity " + std::to_string(p));
        auto rz = std::make_unique<RaidzVdev>();
        fill(*rz, VdevKind::Raidz, nv, ashift);
        setParity(*rz, uint32_t(p));
        if (auto r = buildChildren(*rz, false); !r) return r.error();
        if (rz->children().size() < p + 1) return makeError(UZFS_ECORRUPT, "raidz with too few children");
        v = std::move(rz);
    } else if (*type == "hole" || *type == "missing") {
        if (!topLevel) return makeError(UZFS_ECORRUPT, *type + " vdev below the top level");
        auto ph = std::make_unique<PlaceholderVdev>();
        fill(*ph, *type == "hole" ? VdevKind::Hole : VdevKind::Missing, nv, ashift);
        v = std::move(ph);
    } else {
        // draid, dspare (S29), indirect (S30), anymirror (S31) and unknown types.
        return makeError(UZFS_ENOTSUP, "vdev type '" + *type + "' is not supported");
    }
    if (topLevel) setTop(*v, nv);
    return v;
}

Result<std::unique_ptr<Vdev>> VdevTreeBuilder::build(const NvList& vdevTree, const Opener& open) {
    BuildContext ctx{open, std::nullopt};
    // A tree from a label starts at the top-level vdev (S05 §5.1); one from an
    // assembled or MOS configuration starts at the root.
    const bool isRoot = vdevTree.getString("type") == std::optional<std::string>("root");
    return VdevTreeBuilderImpl::node(vdevTree, ctx, 0, !isRoot, 9);
}

// ---- write side: defaults until W1 implements them (milestone M3) ----
Result<void> Vdev::writeDva(const format::Dva&, std::span<const uint8_t>) {
    return makeError(UZFS_ENOTSUP, typeName() + ": writes not implemented yet");
}
Result<void> Vdev::writeLeaf(uint64_t, std::span<const uint8_t>) {
    return makeError(UZFS_ENOTSUP, typeName() + ": writes not implemented yet");
}
Result<void> Vdev::flush() { return makeError(UZFS_ENOTSUP, typeName() + ": flush not implemented yet"); }
uint64_t Vdev::allocatedSize(uint64_t psize) const {
    uint64_t sector = uint64_t(1) << m_ashift;
    return (psize + sector - 1) / sector * sector;
}

} // namespace userzfs::vdev
