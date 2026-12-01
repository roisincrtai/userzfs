// vdev.cpp — the vdev tree: reads, writes, flushes and allocation sizes
// (specs S05, S07 §4.2, S21).
//
// Vertex classes:
//   RootVdev       dispatches a DVA to the top-level vdev it names (S07 §2.2),
//                  after checking it against that vdev's asize (S05 §2.3)
//   LeafVdev       disk or file: data-area offset + 4 MiB on the device (S05 §2.3)
//   MirrorVdev     mirror, replacing, spare: every child holds the whole block (S05 §6.5)
//   RaidzVdev      columns and parity over the children (S21)
//   PlaceholderVdev hole and missing top-level vdevs: nothing to read or write
#include "vdev.h"

#include "label.h"
#include "raidz.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <optional>
#include <set>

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

Result<void> Vdev::writeDva(const format::Dva&, std::span<const uint8_t>) {
    return makeError(UZFS_ENOTSUP, typeName() + ": not writable by DVA");
}

Result<void> Vdev::writeLeaf(uint64_t, std::span<const uint8_t>) {
    return makeError(UZFS_ENOTSUP, typeName() + ": not writable by offset");
}

Result<void> Vdev::flush() { return {}; }

uint64_t Vdev::allocatedSize(uint64_t psize) const {
    const uint64_t sector = uint64_t(1) << m_ashift;
    return (psize + sector - 1) / sector * sector;
}

namespace {

// Variants past the last one end the block layer's loop (doc/design/m1-read.md).
Error noMoreVariants() { return makeError(UZFS_ENOENT, "no more variants"); }

// `data` padded with zeros to a whole number of 2^ashift sectors (S21 §4.1,
// S07 §4.2: the bytes past psize are written as zeros).  Returns `data`
// itself when no padding is needed; `storage` holds a padded copy otherwise.
std::span<const uint8_t> sectorPadded(std::span<const uint8_t> data, uint32_t ashift, std::vector<uint8_t>& storage) {
    const uint64_t sector = uint64_t(1) << ashift;
    if (data.size() % sector == 0) return data;
    storage.assign((data.size() + sector - 1) / sector * sector, 0);
    std::memcpy(storage.data(), data.data(), data.size());
    return storage;
}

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
        if (auto r = checkRange(offset, out.size()); !r) return r;
        return readDeviceBytes(*m_device, offset + kDataAreaStart, out);   // S05 §2.3
    }

    Result<void> writeDva(const format::Dva& dva, std::span<const uint8_t> data) override {
        std::vector<uint8_t> storage;
        return writeLeaf(dva.offset, sectorPadded(data, m_ashift, storage));
    }

    Result<void> writeLeaf(uint64_t offset, std::span<const uint8_t> data) override {
        if (auto r = checkRange(offset, data.size()); !r) return r;
        return writeDeviceBytes(*m_device, offset + kDataAreaStart, data);   // S05 §2.3
    }

    Result<void> flush() override {
        if (!m_device) return makeError(UZFS_EIO, "device " + m_state.path + " is not available: " + m_state.error);
        return m_device->flush();
    }

    std::shared_ptr<platform::Device> m_device;
    uint64_t m_dataEnd = 0;

private:
    // The device bound of S05 §2.3: block I/O stays inside the data area.
    Result<void> checkRange(uint64_t offset, uint64_t length) const {
        if (!m_device) return makeError(UZFS_EIO, "device " + m_state.path + " is not available: " + m_state.error);
        const uint64_t physical = offset + kDataAreaStart;
        if (physical < offset || physical + length < physical || physical + length > m_dataEnd)
            return makeError(UZFS_EIO, "I/O beyond the data area of " + m_state.path);
        return {};
    }
};

// ---------------------------------------------------------------------------
// Hole and missing top-level vdevs

class PlaceholderVdev final : public Vdev {
public:
    Result<void> readDva(const format::Dva&, std::span<uint8_t>, int variant) override {
        if (variant != 0) return noMoreVariants();
        return unavailable();
    }
    Result<void> readLeaf(uint64_t, std::span<uint8_t>) override { return unavailable(); }
    Result<void> writeDva(const format::Dva&, std::span<const uint8_t>) override { return unavailable(); }
    Result<void> writeLeaf(uint64_t, std::span<const uint8_t>) override { return unavailable(); }
    Result<void> flush() override { return {}; }   // nothing was written to it

private:
    Error unavailable() const {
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

    // The same column from the source numbered `k` (0 = first child, as
    // readDva numbers variants).  S21 §2.1: a column on a replacing or spare
    // vertex can be read from each of its children.
    Result<void> readLeafFrom(int k, uint64_t offset, std::span<uint8_t> out) {
        for (const auto& child : m_children) {
            const int count = child->variantCount();
            if (k < count) {
                if (k == 0 || child->kind() != VdevKind::Mirror) return child->readLeaf(offset, out);
                return static_cast<MirrorVdev&>(*child).readLeafFrom(k, offset, out);
            }
            k -= count;
        }
        return noMoreVariants();
    }

    int variantCount() const override {
        int total = 0;
        for (const auto& child : m_children) total += child->variantCount();
        return total;
    }

    // Every child receives the block; the write succeeds when at least one
    // child holds it (the vertex is then degraded).
    Result<void> writeDva(const format::Dva& dva, std::span<const uint8_t> data) override {
        std::vector<uint8_t> storage;
        const auto padded = sectorPadded(data, m_ashift, storage);
        return forEachChild([&](Vdev& c) { return c.writeDva(dva, padded); }, "write");
    }

    Result<void> writeLeaf(uint64_t offset, std::span<const uint8_t> data) override {
        return forEachChild([&](Vdev& c) { return c.writeLeaf(offset, data); }, "write");
    }

    Result<void> flush() override {
        return forEachChild([](Vdev& c) { return c.flush(); }, "flush");
    }

private:
    template <class Fn>
    Result<void> forEachChild(Fn&& fn, const char* what) {
        int done = 0;
        Error last = makeError(UZFS_EIO, typeName() + " has no children");
        for (const auto& child : m_children) {
            auto r = fn(*child);
            if (r) ++done;
            else last = r.error();
        }
        if (done == 0) return makeError(UZFS_EIO, typeName() + ": " + what + " failed on every child: " + last.message);
        return {};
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

uint64_t binomial(uint64_t n, uint64_t k) {
    if (k > n) return 0;
    uint64_t r = 1;
    for (uint64_t i = 1; i <= k; ++i) r = r * (n - k + i) / i;
    return r;
}

// Number of sets reconstructionSet enumerates.
uint64_t reconstructionSetCount(uint32_t acols, uint32_t p) {
    uint64_t total = 0;
    for (uint32_t k = 1; k <= p && k <= acols; ++k) total += binomial(acols, k) - binomial(p, k);
    return total;
}

class RaidzVdev final : public Vdev {
public:
    // Variants: 0 reads the data columns; then one variant per
    // reconstruction set (S21 §7.7); then, for data columns stored on a
    // replacing or spare vertex, one variant per other source of that column
    // (S21 §2.1).
    Result<void> readDva(const format::Dva& dva, std::span<uint8_t> out, int variant) override {
        if (variant < 0) return makeError(UZFS_EINVAL, "negative variant");
        if (!m_state.error.empty())
            return variant == 0 ? Result<void>(makeError(UZFS_EIO, typeName() + ": " + m_state.error))
                                : Result<void>(noMoreVariants());
        auto mapped = raidzMapBlock(uint32_t(m_children.size()), m_nparity, m_ashift, dva.offset, out.size());
        if (!mapped) return variant == 0 ? Result<void>(mapped.error()) : Result<void>(noMoreVariants());
        const RaidzMap& map = mapped.value();
        // S21 §4.7 (rev. 2): a non-gang DVA never has a smaller asize than its
        // layout; such a copy is refused rather than read past its allocation.
        if (dva.asize != 0 && dva.asize < map.asize())
            return variant == 0 ? Result<void>(makeError(UZFS_ECORRUPT, "raidz: DVA asize smaller than the layout"))
                                : Result<void>(noMoreVariants());
        if (variant == 0) return readDataColumns(dva, map, out, -1, 0);
        const uint64_t sets = reconstructionSetCount(uint32_t(map.columns.size()), map.parity);
        if (uint64_t(variant) <= sets) return reconstruct(dva, map, out, uint64_t(variant));
        return readAlternateSource(dva, map, out, uint64_t(variant) - sets - 1);
    }

    Result<void> writeDva(const format::Dva& dva, std::span<const uint8_t> data) override {
        if (!m_state.error.empty()) return makeError(UZFS_EIO, typeName() + ": " + m_state.error);
        std::vector<uint8_t> storage;
        const auto padded = sectorPadded(data, m_ashift, storage);
        auto mapped = raidzMapBlock(uint32_t(m_children.size()), m_nparity, m_ashift, dva.offset, padded.size());
        if (!mapped) return mapped.error();
        const RaidzMap& map = mapped.value();
        if (dva.asize != 0 && dva.asize < map.asize())
            return makeError(UZFS_EINVAL, "raidz: DVA asize smaller than the layout (S21 §4.7)");

        // §4.4: the data fills the data columns in column order; §6: parity.
        std::vector<std::vector<uint8_t>> cols(map.columns.size());
        uint64_t pos = 0;
        for (size_t c = map.parity; c < cols.size(); ++c) {
            const uint64_t n = map.columns[c].size;
            cols[c].assign(padded.begin() + std::ptrdiff_t(pos), padded.begin() + std::ptrdiff_t(pos + n));
            pos += n;
        }
        raidzComputeParity(map.parity, cols, map.columns[0].size);

        // Skip sectors (§4.5) are left unwritten.  The write succeeds while
        // the failed children leave enough parity to rebuild every column.
        std::set<uint32_t> failed;
        Error last;
        for (size_t c = 0; c < cols.size(); ++c) {
            auto r = m_children[map.columns[c].child]->writeLeaf(map.columns[c].offset, cols[c]);
            if (!r) {
                failed.insert(map.columns[c].child);
                last = r.error();
            }
        }
        if (failed.size() > m_nparity)
            return makeError(UZFS_EIO, typeName() + ": write failed on " + std::to_string(failed.size()) +
                                           " children: " + last.message);
        return {};
    }

    Result<void> flush() override {
        if (!m_state.error.empty()) return makeError(UZFS_EIO, typeName() + ": " + m_state.error);
        size_t failed = 0;
        Error last;
        for (const auto& child : m_children)
            if (auto r = child->flush(); !r) {
                ++failed;
                last = r.error();
            }
        if (failed > m_nparity) return makeError(UZFS_EIO, typeName() + ": flush failed: " + last.message);
        return {};
    }

    uint64_t allocatedSize(uint64_t psize) const override {
        return raidzAllocatedSize(uint32_t(m_children.size()), m_nparity, m_ashift, psize);
    }

private:
    // The data columns, concatenated in column order (S21 §4.4, §7.8).  With
    // `altColumn` ≥ 0, that column is read from source `altSource` of its
    // mirror-like child.
    Result<void> readDataColumns(const format::Dva& dva, const RaidzMap& map, std::span<uint8_t> out, int altColumn,
                                 int altSource) {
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
            Vdev& child = *m_children[col.child];
            const auto dst = target.subspan(pos, col.size);
            auto r = int(c) == altColumn ? static_cast<MirrorVdev&>(child).readLeafFrom(altSource, col.offset, dst)
                                         : child.readLeaf(col.offset, dst);
            if (!r) return makeError(UZFS_EIO, "raidz column " + std::to_string(c) + ": " + r.error().message);
            pos += col.size;
        }
        if (!padded.empty()) std::memcpy(out.data(), padded.data(), out.size());
        return {};
    }

    // Variants after the reconstructions: data column c on a mirror-like
    // child with v sources contributes v − 1 variants (sources 1 … v − 1).
    Result<void> readAlternateSource(const format::Dva& dva, const RaidzMap& map, std::span<uint8_t> out,
                                     uint64_t index) {
        for (size_t c = map.parity; c < map.columns.size(); ++c) {
            Vdev& child = *m_children[map.columns[c].child];
            if (child.kind() != VdevKind::Mirror) continue;
            const uint64_t extra = uint64_t(child.variantCount() - 1);
            if (index < extra) return readDataColumns(dva, map, out, int(c), int(index + 1));
            index -= extra;
        }
        return noMoreVariants();
    }

    // Reconstruction variants: every column is read once per block (kept in
    // a one-entry cache for the rest of the sweep), then the chosen set is rebuilt.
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

// S05 §2.3 rule 1 (DVA bound): the copy must lie inside the top-level vdev's
// DVA address space [0, asize).  The extent is the DVA's allocation (for a
// gang DVA the allocation of a 512-byte header, S07 §4.10 check 9) and at
// least what the I/O of `size` bytes touches.  An unknown asize (0, a
// configuration without it) cannot be checked.
Result<void> checkDvaBound(const Vdev& top, const format::Dva& dva, uint64_t size) {
    const uint64_t limit = top.asize();
    if (limit == 0) return {};
    const uint64_t own = dva.gang ? top.allocatedSize(512) : dva.asize;
    const uint64_t extent = std::max(own, top.allocatedSize(size));
    if (dva.offset > limit || extent > limit - dva.offset)
        return makeError(UZFS_ECORRUPT, "DVA " + std::to_string(dva.vdev) + ":" + std::to_string(dva.offset) +
                                            " lies beyond the asize of its top-level vdev");
    return {};
}

class RootVdev final : public Vdev {
public:
    Result<void> readDva(const format::Dva& dva, std::span<uint8_t> out, int variant) override {
        auto top = topFor(dva, out.size());
        if (!top) return variant == 0 ? Result<void>(top.error()) : Result<void>(noMoreVariants());
        return (*top)->readDva(dva, out, variant);
    }

    Result<void> writeDva(const format::Dva& dva, std::span<const uint8_t> data) override {
        auto top = topFor(dva, data.size());
        if (!top) return top.error();
        return (*top)->writeDva(dva, data);
    }

    // Every top-level vdev must make its writes durable (S16 §5.7 step 2).
    Result<void> flush() override {
        for (const auto& top : m_children)
            if (auto r = top->flush(); !r) return r;
        return {};
    }

private:
    Result<Vdev*> topFor(const format::Dva& dva, uint64_t size) {
        if (dva.vdev >= m_children.size())
            return makeError(UZFS_ECORRUPT, "DVA names top-level vdev " + std::to_string(dva.vdev) + " of " +
                                                std::to_string(m_children.size()));
        Vdev* top = m_children[dva.vdev].get();
        if (top->isConcrete())
            if (auto r = checkDvaBound(*top, dva, size); !r) return r.error();
        return top;
    }
};

} // namespace

// ---------------------------------------------------------------------------
// Builder

namespace {

constexpr int kMaxTreeDepth = 8;

struct BuildContext {
    const VdevTreeBuilder::Opener& open;
    VdevTreeBuilder::Options options;
    std::optional<uint64_t> poolGuid;
};

} // namespace

// Constructs vertex objects; a friend of Vdev so it can fill the protected fields.
class VdevTreeBuilderImpl {
public:
    static Result<std::unique_ptr<Vdev>> node(const NvList& nv, BuildContext& ctx, int depth, bool topLevel,
                                              uint32_t ashift, uint64_t requirement);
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
    static Result<void> openLeaf(LeafVdev& leaf, const NvList& nv, BuildContext& ctx, bool topLevel,
                                 uint64_t requirement);
    static Result<uint32_t> raidzParity(const NvList& nv, const BuildContext& ctx);
};

Result<void> VdevTreeBuilderImpl::openLeaf(LeafVdev& leaf, const NvList& nv, BuildContext& ctx, bool topLevel,
                                           uint64_t requirement) {
    VdevState& st = state(leaf);
    const auto path = nv.getString("path");
    if (path) st.path = *path;

    // S05 §6.3 (rev. 2): offline leaves, and leaves faulted by an external
    // request, are not opened.  Other flags (faulted for errors, degraded,
    // removed, not_present) do not stop the leaf from being opened.
    if (nv.getUint64("offline").value_or(0) != 0) {
        st.error = "offline";
        return {};
    }
    if (nv.getUint64("faulted").value_or(0) != 0 && nv.getString("aux_state") == std::optional<std::string>("external")) {
        st.error = "faulted by an external request";
        return {};
    }
    if (!path || path->empty()) {
        st.error = "no device path";
        return {};
    }
    auto dev = ctx.open(*path);
    if (!dev) {
        st.error = dev.error().message;
        return {};
    }

    uint64_t aligned = alignedDeviceSize((*dev)->info().size);
    if (ctx.options.verifyLabels) {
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
            st.error = "label guid " + std::to_string(labelGuid) + " does not match vdev guid " +
                       std::to_string(leaf.guid());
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
        aligned = labels->alignedSize;
    } else if (aligned < kMinAlignedSize) {
        st.error = "device too small for a pool member (S05 §2.5)";
        return {};
    }

    // S05 §2.3 (rev. 2): a leaf too small for every DVA its top-level vdev
    // can hold is unavailable; it is never read with clipped offsets.
    const uint64_t allocatable = dataAreaEnd(aligned) - kDataAreaStart;
    if (requirement > allocatable) {
        st.error = "device too small: " + std::to_string(allocatable) + " allocatable bytes, " +
                   std::to_string(requirement) + " needed";
        return {};
    }
    leaf.m_device = dev.value();
    leaf.m_dataEnd = dataAreaEnd(aligned);
    st.open = true;
    st.error.clear();
    return {};
}

// S05 §6.4 (rev. 2): `nparity` validity for raidz.
Result<uint32_t> VdevTreeBuilderImpl::raidzParity(const NvList& nv, const BuildContext& ctx) {
    const uint64_t version = ctx.options.poolVersion ? ctx.options.poolVersion : 5000;
    const auto stored = nv.getUint64("nparity");
    if (!stored) {
        if (version >= 3) return makeError(UZFS_ECORRUPT, "raidz vdev without nparity in a version " +
                                                              std::to_string(version) + " pool");
        return 1u;
    }
    const uint64_t p = *stored;
    if (p == 0 || p > 3) return makeError(UZFS_ECORRUPT, "raidz with nparity " + std::to_string(p));
    if ((p == 2 && version < 3) || (p == 3 && version < 17))
        return makeError(UZFS_ECORRUPT, "raidz" + std::to_string(p) + " in a version " + std::to_string(version) +
                                            " pool");
    return uint32_t(p);
}

Result<std::unique_ptr<Vdev>> VdevTreeBuilderImpl::node(const NvList& nv, BuildContext& ctx, int depth,
                                                        bool topLevel, uint32_t ashift, uint64_t requirement) {
    if (depth > kMaxTreeDepth) return makeError(UZFS_ECORRUPT, "vdev tree too deep");
    const auto type = nv.getString("type");
    if (!type) return makeError(UZFS_ECORRUPT, "vdev without a type");
    if (!nv.getUint64("guid") && *type != "hole" && *type != "missing")
        return makeError(UZFS_ECORRUPT, *type + " vdev without a guid");

    // Top-level vdevs carry the sector shift for their whole subtree (S05 §6.2),
    // and set the size every leaf below must offer (S05 §2.3): the part of
    // the address space covered by metaslabs, M = ⌊asize / 2^s⌋ × 2^s.
    if (topLevel) {
        if (auto a = nv.getUint64("ashift")) ashift = uint32_t(*a);
        const bool needsAshift = *type != "hole" && *type != "missing" && *type != "indirect";
        if (needsAshift && (ashift < 9 || ashift > 16))
            return makeError(UZFS_ECORRUPT, "top-level vdev with ashift " + std::to_string(ashift));
        const uint64_t asize = nv.getUint64("asize").value_or(0);
        const uint64_t shift = nv.getUint64("metaslab_shift").value_or(0);
        requirement = (shift > 0 && shift < 64) ? (asize >> shift) << shift : asize;
    }

    // Children of interior vertices, built with the same ashift.  The array
    // index must equal the child's id (S05 §6.1, §6.4).
    auto buildChildren = [&](Vdev& parent, bool childrenAreTop, uint64_t childRequirement) -> Result<void> {
        const auto* kids = nv.getNvListArray("children");
        if (!kids || kids->empty()) return makeError(UZFS_ECORRUPT, *type + " vdev without children");
        for (size_t i = 0; i < kids->size(); ++i) {
            const NvList& kid = (*kids)[i];
            if (kid.getUint64("id").value_or(i) != i)
                return makeError(UZFS_ECORRUPT, "vdev child " + std::to_string(i) + " has id " +
                                                    std::to_string(*kid.getUint64("id")));
            auto child = node(kid, ctx, depth + 1, childrenAreTop, ashift, childRequirement);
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
        if (auto r = buildChildren(*root, true, 0); !r) return r.error();
        return std::unique_ptr<Vdev>(std::move(root));
    }
    if (*type == "disk" || *type == "file") {
        auto leaf = std::make_unique<LeafVdev>();
        fill(*leaf, *type == "disk" ? VdevKind::Disk : VdevKind::File, nv, ashift);
        if (auto r = openLeaf(*leaf, nv, ctx, topLevel, requirement); !r) return r.error();
        v = std::move(leaf);
    } else if (*type == "mirror" || *type == "replacing" || *type == "spare") {
        // replacing and spare behave as mirrors (S05 §6.5); every child holds
        // the whole range, so it carries the vertex's requirement.
        auto m = std::make_unique<MirrorVdev>();
        fill(*m, VdevKind::Mirror, nv, ashift);
        if (*type != "mirror") setType(*m, *type);
        if (auto r = buildChildren(*m, false, requirement); !r) return r.error();
        v = std::move(m);
    } else if (*type == "raidz") {
        if (!topLevel) return makeError(UZFS_ECORRUPT, "raidz vdev below the top level");
        // Expanded raidz uses a birth-dependent layout (S21 §2, S31): not readable yet.
        if (nv.has("raidz_expanding") || nv.has("raidz_expand_txgs"))
            return makeError(UZFS_ENOTSUP, "raidz expansion layout (S31) is not supported");
        auto p = raidzParity(nv, ctx);
        if (!p) return p.error();
        auto rz = std::make_unique<RaidzVdev>();
        fill(*rz, VdevKind::Raidz, nv, ashift);
        setParity(*rz, *p);
        const auto* kids = nv.getNvListArray("children");
        const uint64_t n = kids ? kids->size() : 0;
        const uint64_t childRequirement = n ? (requirement + n - 1) / n : 0;   // ⌈requirement / n⌉
        if (auto r = buildChildren(*rz, false, childRequirement); !r) return r.error();
        // S05 §6.4: fewer than nparity + 1 children: the vdev is unavailable.
        if (rz->children().size() < *p + 1) state(*rz).error = "fewer than nparity + 1 children";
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
    return build(vdevTree, open, Options{});
}

Result<std::unique_ptr<Vdev>> VdevTreeBuilder::build(const NvList& vdevTree, const Opener& open,
                                                     const Options& options) {
    BuildContext ctx{open, options, std::nullopt};
    // A tree from a label starts at the top-level vdev (S05 §5.1); one from an
    // assembled or MOS configuration starts at the root.
    const bool isRoot = vdevTree.getString("type") == std::optional<std::string>("root");
    return VdevTreeBuilderImpl::node(vdevTree, ctx, 0, !isRoot, 9, 0);
}

} // namespace userzfs::vdev
