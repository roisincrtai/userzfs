// verify.h — scan verification of one block (spec S22 §5.5) and the repair
// writes it calls for (§5.6): every DVA, every mirror child, every raidz
// column including parity, gang headers and members.
#pragma once

#include "../dmu/block_reader.h"
#include "../format/blkptr.h"
#include "../vdev/vdev.h"

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace userzfs::scan {

enum class ErrorKind { Read, Write, Checksum };

// One in-place overwrite (S22 §5.6).  Either a leaf write at a byte offset of
// the leaf's allocatable space, or a whole-copy write through a top-level
// vdev (rule 4: mirrors write every child, raidz the full layout with parity).
struct RepairWrite {
    vdev::Vdev* target = nullptr;
    bool viaDva = false;
    format::Dva dva;
    uint64_t offset = 0;
    std::vector<uint8_t> data;
    uint64_t bytes = 0;            // bytes this write puts on leaf devices
    uint64_t guid = 0;             // vdev charged in the counters
};

struct VerifyContext {
    vdev::Vdev* root = nullptr;
    dmu::BlockReader* reader = nullptr;          // ordinary reads (gang assembly)
    // Counters and events: vdev guid, path, kind, offset, size.
    std::function<void(uint64_t, const std::string&, ErrorKind, uint64_t, uint64_t)> countError;
    // Issues repair writes; false when they may no longer be issued (the
    // locations may have been reused): the scan then starts over.
    std::function<bool(std::vector<RepairWrite>&)> applyRepairs;
    bool repair = true;            // false: verify only
    bool holdLost = false;         // set when applyRepairs refused
};

struct BlockOutcome {
    bool good = false;             // at least one copy verified
    std::vector<uint8_t> logical;  // decompressed contents when asked for and good
};

// Whether `data` (psize bytes) passes the block pointer's checksum (S02).
// Blocks whose checksum cannot be computed here count as passing.
bool checksumMatches(const format::BlockPointer& bp, std::span<const uint8_t> data);

// Verifies every copy of `bp` and repairs bad copies from a good one.
BlockOutcome verifyBlock(VerifyContext& ctx, const format::BlockPointer& bp, bool wantLogical);

} // namespace userzfs::scan
