// deadlist.h — bpobjs (S16 §3.1–3.3, §5.8) and ZAP-form deadlists (S19 §3.1,
// §5.1–5.4) in the MOS, through an object writer.
#pragma once

#include "../format/blkptr.h"
#include "../util/result.h"
#include "../write/object_writer.h"

#include <cstdint>
#include <functional>
#include <map>
#include <vector>

namespace userzfs::dsl {

// U, C, X of S16 §5.9.1 (signed sums).
struct SpaceTotals {
    int64_t used = 0, comp = 0, uncomp = 0;
    SpaceTotals& operator+=(const SpaceTotals& o) { used += o.used; comp += o.comp; uncomp += o.uncomp; return *this; }
    SpaceTotals& operator-=(const SpaceTotals& o) { used -= o.used; comp -= o.comp; uncomp -= o.uncomp; return *this; }
    bool zero() const { return used == 0 && comp == 0 && uncomp == 0; }
};

// Sizes of one block pointer (S16 §5.9.1).
SpaceTotals blockSpace(const format::BlockPointer& bp, const write::BlockWriter& writer);

// Allocation birth a(b) of S16 §5.4.
inline uint64_t allocBirth(const format::BlockPointer& bp) { return bp.effectivePhysicalBirth(); }

class Bpobj {
public:
    static constexpr uint32_t kBlockSize = 131072;
    static constexpr uint16_t kHeaderV2 = 48;

    struct Header {
        uint64_t entries = 0;
        SpaceTotals totals;
        uint64_t subList = 0, subCount = 0, freed = 0;
    };

    // A new, empty bpobj (v2 header).
    static Result<uint64_t> create(write::ObjectWriter& mos, uint32_t blockSize = kBlockSize);

    Bpobj(write::ObjectWriter& mos, uint64_t object) : m_mos(mos), m_obj(object) {}
    uint64_t object() const { return m_obj; }

    Result<Header> header();
    Result<void> putHeader(const Header& h);
    // S16 §5.8.1 (freed flag 0).
    Result<void> append(const format::BlockPointer& bp, const SpaceTotals& sizes);
    // The entries (stored form, S16 §3.2) and the sub-bpobj objects.
    Result<std::vector<format::BlockPointer>> entries();
    Result<std::vector<uint64_t>> subObjects();
    // S16 §5.8.2, way (a) — or frees `sub` when it is empty.
    Result<void> merge(uint64_t sub);
    // S16 §5.8.3, all at once: calls `fn` for every block (own entries last
    // to first, then sub-bpobjs last to first, depth first), frees the
    // sub-bpobjs and leaves this bpobj empty.  Returns the totals removed.
    Result<SpaceTotals> processAll(const std::function<Result<void>(const format::BlockPointer&)>& fn);
    // Frees this bpobj and every sub-bpobj (S19 §5.4 op 7); blocks are not freed.
    Result<void> destroy();

private:
    write::ObjectWriter& m_mos;
    uint64_t m_obj;
};

class Deadlist {
public:
    static constexpr uint16_t kHeaderSize = 320;

    // A new deadlist with no entries (S19 §5.2).
    static Result<uint64_t> create(write::ObjectWriter& mos);

    Deadlist(write::ObjectWriter& mos, uint64_t object) : m_mos(mos), m_obj(object) {}
    uint64_t object() const { return m_obj; }

    Result<SpaceTotals> header();
    Result<void> putHeader(const SpaceTotals& h);
    // key -> bpobj object, ordered by numeric key.
    Result<std::map<uint64_t, uint64_t>> keys();

    // §5.4 op 1: block `bp` (a(b) ≤ the owner's prev_txg) into its bucket.
    Result<void> insert(const format::BlockPointer& bp, const SpaceTotals& sizes);
    // §5.4 op 2.
    Result<void> addKey(uint64_t key);
    // §5.4 op 3.
    Result<void> removeKey(uint64_t key);
    // §5.4 op 5: entries with key ≥ k merged into bpobj `target`; returns their totals.
    Result<SpaceTotals> moveToBpobj(uint64_t k, uint64_t target);
    // §5.4 op 6: every entry of deadlist `other` merged into this one.
    Result<void> mergeFrom(uint64_t other);
    // §5.4 op 7.
    Result<void> destroy();
    // §5.2 clone up to m (UINT64_MAX = every key): a new deadlist.
    Result<uint64_t> cloneUpTo(uint64_t m);
    // Totals of the entries with lo ≤ key < hi (S19 space()).
    Result<SpaceTotals> space(uint64_t lo, uint64_t hi);

private:
    write::ObjectWriter& m_mos;
    uint64_t m_obj;
};

} // namespace userzfs::dsl
