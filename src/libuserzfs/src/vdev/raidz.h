// raidz.h — raidz block layout and parity arithmetic (spec S21).
//
// Pure computation, no I/O: the raidz vdev in vdev.cpp uses it to read and
// rebuild blocks; tests use it directly.
#pragma once

#include "../util/result.h"

#include <cstdint>
#include <span>
#include <vector>

namespace userzfs::vdev {

// GF(2^8) with the primitive polynomial 0x11d and generator 2 (S21 §5).
namespace gf {
uint8_t mul(uint8_t a, uint8_t b);
uint8_t inv(uint8_t a);              // a != 0
uint8_t pow2(unsigned e);            // 2^(e mod 255)
// Coefficient of data column j (of m) in parity row i (0 = P, 1 = Q, 2 = R):
// 2^(i·(m−1−j) mod 255) (S21 §6).
uint8_t parityCoefficient(unsigned row, unsigned m, unsigned j);
} // namespace gf

// Where one column of a block lives (S21 §4.3).
struct RaidzColumn {
    uint32_t child = 0;      // child vdev number
    uint64_t offset = 0;     // byte offset in the child's address space
    uint64_t size = 0;       // bytes; never 0 for an accessed column
};

// The column map of one block copy.  Columns 0..parity-1 are P, Q, R; the
// rest are the data columns in data order.  Only accessed columns are listed:
// skip sectors and size-0 columns hold nothing a reader needs (S21 §4.5).
struct RaidzMap {
    uint32_t parity = 0;
    uint64_t sectorSize = 0;
    uint64_t dataSectors = 0;            // s
    uint64_t totalSectors = 0;           // tot: data + parity
    uint64_t allocatedSectors = 0;       // roundup(tot, p + 1)
    std::vector<RaidzColumn> columns;    // acols entries

    uint64_t dataColumns() const { return columns.size() - parity; }
    uint64_t dataBytes() const { return dataSectors * sectorSize; }
    uint64_t asize() const { return allocatedSectors * sectorSize; }
};

// S21 §4: maps a block of `psize` bytes at raidz offset `offset` onto `children`
// children with `parity` parity columns and sector shift `ashift`, including
// the raidz1 column swap (§4.6).  Only for never-expanded vdevs.
Result<RaidzMap> raidzMapBlock(uint32_t children, uint32_t parity, uint32_t ashift, uint64_t offset,
                               uint64_t psize);

// S21 §4.7: allocated size of a block of `psize` bytes on a never-expanded
// raidz vdev of `children` children (multiple of (parity + 1) sectors).
uint64_t raidzAllocatedSize(uint32_t children, uint32_t parity, uint32_t ashift, uint64_t psize);

// Computes the parity columns of a block (S21 §6).
//   columns:  one buffer per map column; columns[0 .. parity-1] are resized to
//             the size of column 0 and overwritten with P, Q, R; the data
//             columns (index ≥ parity) are read, counting as zero past their end.
void raidzComputeParity(uint32_t parity, std::vector<std::vector<uint8_t>>& columns, uint64_t parityLength);

// Rebuilds data columns from parity (S21 §7).
//   columns:  one buffer per map column, each of that column's size; the
//             columns listed in `rebuild` are overwritten.
//   usable:   per column, whether its contents may be used as an input.
//   rebuild:  the data column numbers (map column index ≥ parity) to rebuild.
// Uses the first available parity rows that are usable.  Fails with UZFS_EIO
// when fewer usable parity rows than columns to rebuild exist.
Result<void> raidzRebuild(uint32_t parity, std::vector<std::vector<uint8_t>>& columns,
                          const std::vector<bool>& usable, const std::vector<uint32_t>& rebuild);

} // namespace userzfs::vdev
