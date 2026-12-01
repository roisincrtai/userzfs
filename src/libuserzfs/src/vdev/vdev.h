// vdev.h — the vdev tree: reads, writes and allocation sizes (specs S05, S21).
//
// A top-level vdev turns a DVA into the block's physical bytes.  Redundant
// layouts can produce the same block in several ways (a mirror child, a raidz
// reconstruction); each way is a numbered *variant*.  The block layer reads
// variant 0, verifies the checksum, and asks for variant 1, 2, ... until one
// verifies or the vdev answers UZFS_ENOENT (no more variants).  Vdevs know
// nothing about checksums; the block layer knows nothing about layouts.
#pragma once

#include "../codec/nvlist.h"
#include "../format/blkptr.h"
#include "../platform/device.h"
#include "../util/result.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace userzfs::vdev {

enum class VdevKind { Root, Mirror, Raidz, Disk, File, Hole, Missing, Unsupported };

struct VdevState {
    bool open = false;          // the leaf device is open and its label matches
    std::string path;           // leaves
    std::string error;          // why it is not open
};

class Vdev {
public:
    virtual ~Vdev() = default;

    VdevKind kind() const { return m_kind; }
    uint64_t guid() const { return m_guid; }
    uint64_t id() const { return m_id; }
    uint32_t ashift() const { return m_ashift; }
    uint64_t asize() const { return m_asize; }      // allocatable bytes (top-level)
    const std::vector<std::unique_ptr<Vdev>>& children() const { return m_children; }
    const VdevState& state() const { return m_state; }
    std::string typeName() const;                    // "mirror", "raidz2", "file", ...
    uint32_t nparity() const { return m_nparity; }   // raidz parity columns, else 0
    bool isLog() const { return m_isLog; }           // top-level intent-log vdev (S05 §6.2)
    bool isLeaf() const { return m_kind == VdevKind::Disk || m_kind == VdevKind::File; }
    // A top-level vdev that can hold blocks (not a hole or missing placeholder).
    bool isConcrete() const { return m_kind == VdevKind::Mirror || m_kind == VdevKind::Raidz || isLeaf(); }
    // The open device of a leaf, else nullptr.
    virtual std::shared_ptr<platform::Device> device() const { return nullptr; }

    // Physical bytes of one DVA: `out.size()` is the block's psize (rounded up
    // to whole sectors as S07/S21 define for this vdev).  Returns UZFS_ENOENT
    // when `variant` is past the last way of producing the data, UZFS_EIO when
    // this variant cannot be produced (a missing device): the caller tries the next.
    virtual Result<void> readDva(const format::Dva& dva, std::span<uint8_t> out, int variant) = 0;

    // Raw read at a byte offset of the allocatable space of a *leaf*
    // (offset already includes nothing of the label area; see S05 data start).
    // Interior mirror-like vdevs (mirror, replacing, spare) read the first
    // child that answers.
    virtual Result<void> readLeaf(uint64_t offset, std::span<uint8_t> out);

    // ---- write side (milestone M3) ----
    // Writes the physical bytes of one DVA: `data.size()` is the block's
    // psize rounded as for readDva.  Mirrors write every open child; raidz
    // computes and writes parity (S21).  A missing child makes the write fail
    // with UZFS_EIO unless enough redundancy remains (then the vdev is
    // degraded and the write succeeds).
    virtual Result<void> writeDva(const format::Dva& dva, std::span<const uint8_t> data);
    // Raw write at a byte offset of the allocatable space of a leaf (labels
    // and uberblocks are written by the pool layer, pool_writer.h).  Interior
    // mirror-like vertices write every child.
    virtual Result<void> writeLeaf(uint64_t offset, std::span<const uint8_t> data);
    // Makes every completed write of the subtree durable (S16 ordering).
    virtual Result<void> flush();
    // Allocated size of a block of `psize` physical bytes on this top-level
    // vdev: rounded to 2^ashift, plus raidz parity and padding (S21 §4.7).
    // The root answers for nothing (2^ashift rounding).
    virtual uint64_t allocatedSize(uint64_t psize) const;

    // Number of variants this vdev offers for a block that is not split
    // across children (leaves 1, mirrors the sum over their children).
    virtual int variantCount() const { return 1; }

protected:
    VdevKind m_kind = VdevKind::Unsupported;
    uint64_t m_guid = 0, m_id = 0, m_asize = 0;
    uint32_t m_ashift = 9;
    uint32_t m_nparity = 0;
    bool m_isLog = false;
    std::string m_typeName;                          // on-disk type string ("replacing", ...)
    std::vector<std::unique_ptr<Vdev>> m_children;
    VdevState m_state;
    friend class VdevTreeBuilder;
    friend class VdevTreeBuilderImpl;           // vdev.cpp
};

// Builds the tree from a vdev_tree nvlist (S05) and opens leaves through
// `open(path)` (usually DeviceRegistry), checking each leaf's label guid.
class VdevTreeBuilder {
public:
    using Opener = std::function<Result<std::shared_ptr<platform::Device>>(const std::string& path)>;

    struct Options {
        // false for devices of a pool being created: no label is expected,
        // only the device size is checked (S05 §2.5).
        bool verifyLabels = true;
        // Pool version of the configuration, for the raidz `nparity` rule of
        // S05 §6.4.  0 = unknown, treated as a current pool (5000).
        uint64_t poolVersion = 0;
    };

    static Result<std::unique_ptr<Vdev>> build(const NvList& vdevTree, const Opener& open);
    static Result<std::unique_ptr<Vdev>> build(const NvList& vdevTree, const Opener& open, const Options& options);
};

} // namespace userzfs::vdev
