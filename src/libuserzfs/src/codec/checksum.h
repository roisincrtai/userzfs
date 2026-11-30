// checksum.h — block checksums and embedded checksums (spec S02).
#pragma once

#include "byteorder.h"
#include "../util/result.h"

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

namespace userzfs::codec {

// 256-bit checksum value: four 64-bit words (S02 §2).
struct Cksum {
    uint64_t w[4] = {0, 0, 0, 0};
    bool operator==(const Cksum& o) const {
        return w[0] == o.w[0] && w[1] == o.w[1] && w[2] == o.w[2] && w[3] == o.w[3];
    }
    bool operator!=(const Cksum& o) const { return !(*this == o); }
};

// Algorithm numbers (S02 §3).
enum class ChecksumAlgo : uint8_t {
    Inherit = 0,
    On = 1,
    Off = 2,
    Label = 3,
    GangHeader = 4,
    Zilog = 5,
    Fletcher2 = 6,
    Fletcher4 = 7,
    Sha256 = 8,
    Zilog2 = 9,
    NoParity = 10,
    Sha512 = 11,
    Skein = 12,
    Edonr = 13,
    Blake3 = 14,
};
constexpr unsigned kChecksumAlgoCount = 15;

struct ChecksumInfo {
    std::string_view name;
    bool storedInBlockPointer;  // false for inherit/on
    bool embedded;
    bool metadataCapable;
    bool dedupCapable;
    bool nopwriteCapable;
    bool salted;
    bool implemented;           // computable by this library today
};

// Returns nullptr for numbers outside the table.
const ChecksumInfo* checksumInfo(uint8_t algo);

using ChecksumSalt = std::array<uint8_t, 32>;

// --- incremental primitives ---------------------------------------------

// fletcher-2 over 64-bit words in `order`, processed in pairs (S02 §4.1).
class Fletcher2 {
public:
    explicit Fletcher2(ByteOrder order) : m_order(order) {}
    void update(std::span<const uint8_t> data);
    Cksum finish() const;  // a trailing partial pair is ignored

private:
    ByteOrder m_order;
    uint64_t m_a0 = 0, m_a1 = 0, m_b0 = 0, m_b1 = 0;
    uint8_t m_pending[16];
    size_t m_pendingLen = 0;
    void pair(const uint8_t* p);
};

// fletcher-4 over 32-bit words in `order` (S02 §4.2).
class Fletcher4 {
public:
    explicit Fletcher4(ByteOrder order) : m_order(order) {}
    void update(std::span<const uint8_t> data);
    Cksum finish() const;  // a trailing partial word is ignored

private:
    ByteOrder m_order;
    uint64_t m_a = 0, m_b = 0, m_c = 0, m_d = 0;
    uint8_t m_pending[4];
    size_t m_pendingLen = 0;
};

// --- whole-block checksums ----------------------------------------------

// Computes the checksum of a block's physical contents. `blockOrder` is the
// block's byte order (S02 §5); `salt` is needed for salted algorithms.
// Returns UZFS_ENOTSUP for algorithms not implemented yet, UZFS_EINVAL for
// values that are not computed over block contents (inherit, on, embedded).
Result<Cksum> computeChecksum(ChecksumAlgo algo, std::span<const uint8_t> data, ByteOrder blockOrder,
                              const ChecksumSalt* salt = nullptr);

// Encrypted/authenticated blocks keep only w[0..1] as checksum (S02 §7):
// folds w[2..3] into w[0..1] for algorithms that are not dedup-capable.
Cksum foldForCrypt(const Cksum& c, ChecksumAlgo algo);
inline bool cryptChecksumEqual(const Cksum& a, const Cksum& b) { return a.w[0] == b.w[0] && a.w[1] == b.w[1]; }

// --- embedded checksums (S02 §6) ----------------------------------------

constexpr uint64_t kEmbeddedMagic = 0x0210da7ab10c7a11ULL;
constexpr size_t kEmbeddedRecordSize = 40;
constexpr size_t kZilog2HeaderSize = 184;
constexpr size_t kZilog2NusedOffset = 136;
constexpr size_t kZilog2RecordOffset = 144;
constexpr size_t kZilog2Granularity = 4096;

enum class EmbeddedKind { Label, GangHeader, Zilog, Zilog2 };

Cksum labelVerifier(uint64_t deviceOffset);
Cksum gangVerifier(uint64_t vdev, uint64_t offset, uint64_t birth);

// Writes the embedded checksum record into `block` (magic in `writer` order,
// checksum computed with `verifier` in place). For Zilog2 the header's
// nused field must already be filled in.
Result<void> embeddedChecksumWrite(EmbeddedKind kind, std::span<uint8_t> block, const Cksum& verifier,
                                   ByteOrder writer = hostByteOrder());

// Verifies an embedded checksum without modifying `block`. On success,
// `writerOut` (if given) receives the writer's byte order.
Result<void> embeddedChecksumVerify(EmbeddedKind kind, std::span<const uint8_t> block, const Cksum& verifier,
                                    ByteOrder* writerOut = nullptr);

} // namespace userzfs::codec
