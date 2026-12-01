// pool_writer.h — new vdev trees, labels and uberblock commits (specs S05,
// S06, S13, S16 write ordering).
#pragma once

#include "../codec/nvlist.h"
#include "../vdev/vdev.h"
#include "pool_reader.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace userzfs::pool {

// A top-level vdev of a pool being created: "stripe" (one device per
// top-level vdev), "mirror", "raidz1".."raidz3".
struct TopLevelSpec {
    std::string type;                    // "disk"/"file" (single device), "mirror", "raidz1", ...
    std::vector<std::string> devices;    // device specs: files, /dev paths, ram:NAME
};

struct NewTree {
    std::unique_ptr<vdev::Vdev> root;    // opened read-write
    NvList vdevTree;                     // the root vdev_tree nvlist (S05), guids filled in
};

// First txg of a new pool (S16 §5.1); also the create_txg of its vdevs.
constexpr uint64_t kFirstTxg = 4;

// Opens the devices read-write, chooses guids, ashift (from the devices'
// logical sector size, at least 9; `ashift` > 0 forces it), asize (S05 data
// area), and builds the tree.  Refuses devices that hold a label of an
// active pool unless `force`.
//
// The tree carries every key S05 §6 asks of a new pool: metaslab_shift is
// already chosen by the S13 §4.1 policy (space::chooseMetaslabShift, the
// value SpaceManager::forNewPool uses); metaslab_array is 0 until the
// caller stores SpaceManager::metaslabArray() after the first syncTxg.
// Also refused without `force`: members of exported pools and spare or
// cache devices (labels with state 1, 3, 4).
Result<NewTree> buildNewTree(const std::vector<TopLevelSpec>& tops, uint32_t ashift, bool force);

// Writes the four labels of every open leaf: the label nvlist made by
// labelConfigFor() from `poolConfig` (the pool configuration: version, name,
// state, pool_guid, hostid, hostname, ..., and `vdev_tree` with the root
// vdev), an all-zero boot-environment block and an all-zero uberblock ring
// (S05 §3, §5.3).  `txg` 0 makes labels of devices being added (they carry
// create_txg).  Each device is flushed.
Result<void> writeLabels(vdev::Vdev& root, const NvList& poolConfig, uint64_t txg);

// Writes the four labels of an auxiliary device, a cache device (S05 §5.2,
// S27 §3.2): an all-zero boot-environment block, `auxConfig` in the nvlist
// area, and an uberblock ring holding `ubTemplate` (its txg should be 0) in
// slot 0 and zeros elsewhere.  The device is flushed.
Result<void> writeAuxLabels(platform::Device& dev, const NvList& auxConfig, const Uberblock& ubTemplate, uint32_t ashift);

// Commits txg `ub.txg` with the order of S06 §6.1 / S16 §5.7:
//   1. flush every leaf (the txg's blocks are durable);
//   2. with `newConfig`: nvlist areas of labels 0 and 2 of every leaf, flush;
//   4. the uberblock into ring slot n(t) (S06 §3.3) of all four labels of
//      every writable leaf, flush (succeeds if one leaf took it);
//   5. with `newConfig`: labels 1 and 3, flush.
// `newConfig` is the pool configuration as for writeLabels.  ub.guidSum must
// equal the GUID sum of `root`.  ub.rootBp is written from its words (in
// ub.order), or encoded from its fields when the words are all zero.
Result<void> commitTxg(vdev::Vdev& root, const Uberblock& ub, const NvList* newConfig);

// The 2^u bytes of one uberblock ring slot at absolute device offset
// `slotOffset` (S06 §2, §3.2), with its label checksum.
std::vector<uint8_t> encodeUberblockSlot(const Uberblock& ub, uint64_t slotSize, uint64_t slotOffset);

// S06 §3.3: the ring slot of `ub`'s txg in a ring of `slotCount` slots.
uint64_t uberblockSlotFor(const Uberblock& ub, uint64_t slotCount);

// The label nvlist for leaf `leafGuid` of top-level vdev `topVdevTree` (S05
// §5.1).  Keys only stored in the MOS (S05 §6.6) are left out of the tree.
NvList labelConfigFor(const NvList& poolConfig, const NvList& topVdevTree, uint64_t leafGuid, uint64_t txg);

// Sum of all vdev guids (S06 §5.1), for the uberblock.
uint64_t guidSumOf(const NvList& vdevTree);

} // namespace userzfs::pool
