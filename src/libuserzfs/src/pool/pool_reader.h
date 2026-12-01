// pool_reader.h — finding pools on devices and opening one read-only
// (specs S05 labels, S06 uberblocks).  Above the vdev layer, below the block
// layer: it yields the vdev tree and the active uberblock.
#pragma once

#include "../codec/nvlist.h"
#include "../format/blkptr.h"
#include "../vdev/vdev.h"
#include "../util/result.h"

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace userzfs::pool {

// One label as read from a device (S05).
struct Label {
    int index = 0;               // 0..3
    uint64_t txg = 0;
    NvList config;               // the label nvlist
};

// The decoded uberblock (S06).
struct Uberblock {
    uint64_t magic = 0;
    uint64_t version = 0;
    uint64_t txg = 0;
    uint64_t guidSum = 0;
    uint64_t timestamp = 0;      // seconds since 1970
    format::BlockPointer rootBp; // the MOS root
    uint64_t softwareVersion = 0;
    uint64_t mmpMagic = 0, mmpDelay = 0, mmpConfig = 0;
    uint64_t checkpointTxg = 0;
    ByteOrder order = ByteOrder::Little;   // the writer's byte order
    int label = -1, slot = -1;   // where it was found
    uint64_t reflowInfo = 0;     // raidz expansion progress (S06 §2.3)
    std::string device;          // device spec it was first found on
    bool mmpValid() const { return mmpMagic == 0xa11cea11; }
    uint16_t mmpSequence() const;   // S06 §5.4 item 3 (0 when not valid)
};

// S06 §5.4: >0 when `a` is newer than `b`, <0 when older, 0 when equivalent.
int compareUberblocks(const Uberblock& a, const Uberblock& b);

// Decodes one uberblock ring slot (S06 §3.2, §5.2).  `slotOffset` is the
// slot's absolute device offset (the checksum verifier).  UZFS_ENOENT for a
// slot without an uberblock, UZFS_ECKSUM when the slot checksum fails.
Result<Uberblock> decodeUberblockSlot(std::span<const uint8_t> slot, uint64_t slotOffset);

// S06 §5.1: sum of the GUIDs of every vertex of a vdev tree, modulo 2^64.
uint64_t vdevGuidSum(const vdev::Vdev& root);

// S06 §5.1, §5.6 (rev. 2): the check the import layer makes once the MOS
// configuration has replaced the label configuration and the devices were
// validated against it: the GUID sum of the trusted vdev tree (the MOS
// `vdev_tree`, root included) must equal the uberblock's.  Absent devices do
// not change the sum.  UZFS_ECORRUPT on a mismatch (the pool cannot be opened
// at that uberblock's txg).  Never used to choose an uberblock.
Result<void> checkGuidSum(const NvList& trustedVdevTree, const Uberblock& ub);

// S06 §5.5 step 6 (rev. 2), at label level: every GUID of a label's
// `features_for_read` must be a feature the registry marks supportedRead.
// Pool versions other than 1–28 and 5000 are refused too.  UZFS_EFEATURE /
// UZFS_ENOTSUP / UZFS_ECORRUPT.
Result<void> checkLabelFeatures(const NvList& labelConfig, uint64_t uberblockVersion);

// What a device scan found, grouped by pool.
struct DeviceLabelInfo {
    std::string path;
    bool readable = false;
    std::string error;
    std::vector<Label> labels;   // valid labels only
};

struct PoolCandidate {
    std::string name;
    uint64_t guid = 0;
    uint64_t txg = 0;            // newest label txg
    uint64_t state = 0;          // pool state value (S05)
    std::string hostname;
    std::vector<std::string> paths;   // devices that belong to it
    NvList config;               // assembled from the newest labels
    std::vector<std::string> problems;   // missing devices, guid-sum mismatch, ...
    // Every readable device the import looked at, for finding the pool's
    // auxiliary devices (cache) when they moved (S27 §5.3).
    std::vector<std::string> searched;
};

// Reads the labels of each device spec (paths, files, ram:NAME).
std::vector<DeviceLabelInfo> readLabels(const std::vector<std::string>& specs);

// Groups devices into pools and assembles each pool's config (S05 importer rules).
std::vector<PoolCandidate> findPools(const std::vector<DeviceLabelInfo>& devices);

struct OpenOptions {
    bool readOnly = true;        // false: devices are opened read-write (M3)
    uint64_t maxTxg = 0;         // rewind: ignore uberblocks above this txg (0 = none)
    // S06 §5.5 "extreme rewind": set by a caller that is retrying at older
    // uberblocks below t_latest − 2.  An explicit maxTxg is an extreme rewind
    // by definition.  Only then may step 5 fall back to the newest label
    // configuration when no label is old enough.
    bool extremeRewind = false;
};

class PoolReader {
public:
    // Opens the pool: builds the vdev tree, picks the active uberblock (S06
    // selection rule over all labels of all devices).
    static Result<std::unique_ptr<PoolReader>> open(const PoolCandidate& candidate, const OpenOptions& options = {});

    const std::string& name() const { return m_name; }
    uint64_t guid() const { return m_guid; }
    const Uberblock& uberblock() const { return m_uberblock; }
    const NvList& labelConfig() const { return m_config; }
    vdev::Vdev& root() { return *m_root; }
    vdev::Vdev* topLevel(uint32_t id);

    // All valid uberblocks found, newest first (for rewind / diagnostics).
    const std::vector<Uberblock>& uberblocks() const { return m_uberblocks; }

    // GUIDs in the chosen label's features_for_read (S05 §5.1).  open()
    // refuses GUIDs the registry does not support for reading (S06 §5.5 step
    // 6, S03 §7 check 1); the MOS checks (S03 §7 checks 2–3) follow in the
    // import layer.
    const std::vector<std::string>& featuresForRead() const { return m_featuresForRead; }
    // Non-fatal findings: GUID sum mismatch (missing devices), unopened leaves.
    const std::vector<std::string>& warnings() const { return m_warnings; }

    // The first txg a writer may sync after this open: the largest uberblock
    // txg found on any device + 1 (S16 §5.1, S06 §5.6 rewind rule).
    uint64_t nextTxg() const { return m_nextTxg; }

private:
    uint64_t m_nextTxg = 0;
    std::vector<std::string> m_featuresForRead;
    std::vector<std::string> m_warnings;
    std::string m_name;
    uint64_t m_guid = 0;
    NvList m_config;
    std::unique_ptr<vdev::Vdev> m_root;
    Uberblock m_uberblock;
    std::vector<Uberblock> m_uberblocks;
};

} // namespace userzfs::pool
