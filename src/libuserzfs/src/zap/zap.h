// zap.h — ZAP objects, read side (spec S11): micro and fat forms.
#pragma once

#include "../dmu/objset.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace userzfs::zap {

// One entry: a name (or a binary key for uint64-key ZAPs) and its value as an
// array of integers of `intSize` bytes (1, 2, 4 or 8), widened to uint64.
struct ZapEntry {
    std::string name;                  // for uint64-key ZAPs: the raw key bytes
    std::vector<uint64_t> keyWords;    // uint64-key ZAPs only
    uint8_t intSize = 8;
    std::vector<uint64_t> values;
    uint64_t hash = 0;                 // truncated hash H (S11 §5.1.5); 0 if it could not be computed
    uint32_t cd = 0;                   // collision differentiator (S11 §5.3)
    // Values as bytes: each integer most significant byte first in intSize
    // bytes, e.g. the characters of a string-valued entry (intSize 1).
    std::string valueString() const;
};

// How a string query is matched against stored names (S11 §5.4).  The caller
// picks the mode its consumer's spec asks for; Exact is the default.
enum class MatchMode {
    Exact,                    // stored bytes = query bytes
    Normalised,               // text-prepared forms equal, with the ZAP's flags
    NormalisedCaseSensitive,  // as Normalised, without the case-folding bit 0x02
};

// Where a ZAP's blocks come from: data block `blockId` of the object, as its
// logical bytes plus the block's byte order (S11 §2.2).  A hole is returned as
// a zero-filled block.  Lets the ZAP code run over synthetic blocks in tests.
using BlockFetcher = std::function<Result<dmu::BlockData>(uint64_t blockId)>;

class ZapCore;

// Limits the opener knows from context that the blocks cannot tell.
struct ZapOpenOptions {
    // Largest micro ZAP block accepted (S11 §5.7, §6).  1 MiB covers datasets
    // with large_microzap; MOS objects use kMosMicroMaxBlock (S11 §8 q6).
    uint32_t maxMicroBlock = 1048576;
};
// A MOS micro ZAP above 128 KiB is invalid (S11 §8 question 6).
inline constexpr uint32_t kMosMicroMaxBlock = 131072;

// An open ZAP object.  Read-only; not safe for concurrent use of one instance.
class Zap {
public:
    // Opens object `dnode` as a ZAP (its first block tells micro from fat).
    static Result<Zap> open(dmu::Dnode dnode);
    // Opens a ZAP whose data blocks are `blockSize` bytes and come from `fetch`.
    static Result<Zap> open(BlockFetcher fetch, uint32_t blockSize);
    // The same with explicit limits.
    static Result<Zap> open(dmu::Dnode dnode, const ZapOpenOptions& options);
    static Result<Zap> open(BlockFetcher fetch, uint32_t blockSize, const ZapOpenOptions& options);

    bool isMicro() const { return m_micro; }
    uint64_t salt() const { return m_salt; }
    uint64_t normFlags() const { return m_normFlags; }
    uint64_t flags() const { return m_flags; }       // fat ZAP flags (S11 §4.4); 0 for micro
    bool binaryKeys() const { return (m_flags & 2) != 0; }
    uint32_t blockSize() const { return m_blockSize; }

    // Lookup by name, matched exactly (the hash still uses the ZAP's
    // normalisation flags, S11 §5.4).  UZFS_ENOENT if absent.
    Result<ZapEntry> lookup(const std::string& name);
    // Lookup by name with an explicit match mode.
    Result<ZapEntry> lookup(const std::string& name, MatchMode mode);
    // Lookup in a uint64-key ZAP (flag bit 1, S11 §3.1).
    Result<ZapEntry> lookupKey(std::span<const uint64_t> key);
    // Convenience: a single uint64 value.
    Result<uint64_t> lookupUint64(const std::string& name);
    // Every entry in ascending (hash, cd) order (S11 §5.6): for fat ZAPs leaf
    // by leaf in ascending prefix order.  A micro ZAP whose names' hashes
    // cannot be computed here (non-ASCII names with normalisation flags)
    // reports UZFS_ENOTSUP, since its order is then unknown.  Iteration of a
    // fat ZAP ends at a pointer-table entry of 0 (S11 §8 question 5).  Stops
    // early when fn returns false.
    Result<void> forEach(const std::function<bool(const ZapEntry&)>& fn);
    Result<uint64_t> count();
    // Checks every S11 §6 invariant that can be checked from the object's
    // blocks (all leaves and chunks are visited).  UZFS_ECORRUPT names the
    // first violation; UZFS_ENOTSUP when a check needs a name transform this
    // library lacks.
    Result<void> verify();

private:
    explicit Zap(std::shared_ptr<ZapCore> core);
    std::shared_ptr<ZapCore> m_core;
    bool m_micro = false;
    uint64_t m_salt = 0, m_normFlags = 0, m_flags = 0;
    uint32_t m_blockSize = 0;
};

// The S11 name hash (salted CRC-64, §5.1.2), untruncated (H_raw), over the
// name's hashed form for `normFlags`.  Returns 0 when that form cannot be
// computed here (see zapHashChecked).
uint64_t zapHash(const std::string& name, uint64_t salt, uint64_t normFlags = 0);

// As zapHash, but reports UZFS_ENOTSUP when the name needs text preparation
// this library does not implement yet (non-ASCII names with non-zero
// normalisation flags), and UZFS_EINVAL for invalid flag combinations.
Result<uint64_t> zapHashChecked(std::string_view name, uint64_t salt, uint64_t normFlags);

// The hashed form of a string key (S11 §5.2), with the same limits.
Result<std::string> zapPrepareName(std::string_view name, uint64_t normFlags);

// H_raw of a binary key (S11 §5.1.3), or the first word for pre-hashed ZAPs
// (§5.1.4) when `zapFlags` has bits 1 and 2.
uint64_t zapHashKey(std::span<const uint64_t> key, uint64_t salt, uint64_t zapFlags);

// Number of hash bits a ZAP keeps (S11 §5.1.5): 48 for a fat ZAP with flag
// bit 0, otherwise 28.
inline int zapHashBits(bool micro, uint64_t zapFlags) { return (!micro && (zapFlags & 1)) ? 48 : 28; }
// Clears the low 64 - bits bits (S11 §5.1.5).
inline uint64_t zapTruncateHash(uint64_t raw, int bits) { return raw & ~((uint64_t(1) << (64 - bits)) - 1); }

} // namespace userzfs::zap
