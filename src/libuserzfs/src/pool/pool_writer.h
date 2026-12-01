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

// Opens the devices read-write, chooses guids, ashift (from the devices'
// logical sector size, at least 9; `ashift` > 0 forces it), asize (S05 data
// area), and builds the tree.  Refuses devices that hold a label of an
// active pool unless `force`.
Result<NewTree> buildNewTree(const std::vector<TopLevelSpec>& tops, uint32_t ashift, bool force);

// Writes the four labels of every leaf with `config` (the label nvlist of
// that leaf's top-level vdev, S05) and an empty uberblock ring.
Result<void> writeLabels(vdev::Vdev& root, const NvList& poolConfig, uint64_t txg);

// Commits txg `ub.txg` (S06 §6, S16): flush data, write the uberblock to its
// ring slot in every label of every leaf, flush.  With `newConfig`, the label
// nvlists are rewritten first (labels 0 and 2, then 1 and 3, as S06 orders).
Result<void> commitTxg(vdev::Vdev& root, const Uberblock& ub, const NvList* newConfig);

// The label nvlist for the leaves of top-level vdev `top` (S05 §5).
NvList labelConfigFor(const NvList& poolConfig, const NvList& topVdevTree, uint64_t leafGuid, uint64_t txg);

// Sum of all vdev guids (S06 §5.1), for the uberblock.
uint64_t guidSumOf(const NvList& vdevTree);

} // namespace userzfs::pool
