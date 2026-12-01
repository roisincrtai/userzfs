// blkptr.h — block pointers and DVAs, decoded from and encoded to their
// 128-byte on-disk form (spec S07).  Pure coding: no I/O.
#pragma once

#include "../codec/byteorder.h"
#include "../codec/checksum.h"
#include "../codec/nvlist.h"
#include "../util/result.h"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace userzfs {
// Codec types used throughout the engine.
using codec::ByteOrder;
using codec::Cksum;
using codec::NvList;
} // namespace userzfs

namespace userzfs::format {

constexpr size_t kBlockPointerSize = 128;

// One data virtual address: where a copy of the block lives.
struct Dva {
    uint32_t vdev = 0;        // top-level vdev id
    uint64_t offset = 0;      // bytes, from the start of the vdev's allocatable space
    uint64_t asize = 0;       // allocated bytes on that vdev
    bool gang = false;        // the copy is a gang header (S07)
    bool empty() const { return asize == 0 && offset == 0 && vdev == 0; }
};

// Which encryption layout a block pointer with the crypt bit X uses (S07 §2.7).
enum class CryptVariant : uint8_t {
    None,           // X = 0
    Encrypted,      // X = 1, level 0, encrypted object type: salt, IV, MAC; at most 2 DVAs
    Authenticated,  // X = 1, level 0, other types: contents in clear, MAC in words 14–15
    IndirectMac,    // X = 1, level > 0: words 14–15 hold a checksum of the children's MACs
};

// Embedded types (S07 §3).
constexpr uint8_t kEmbeddedData = 0;
constexpr uint8_t kEmbeddedRedacted = 2;
constexpr size_t kEmbeddedPayloadMax = 112;
constexpr uint64_t kMaxBlockSize = uint64_t(1) << 24;   // largest valid lsize/psize (S07 §3)

struct BlockPointer {
    std::array<Dva, 3> dva{};
    uint64_t lsize = 0;            // logical (uncompressed) bytes
    uint64_t psize = 0;            // physical (stored) bytes
    uint8_t compression = 0;       // S04 algorithm number
    uint8_t checksum = 0;          // S02 algorithm number
    uint8_t type = 0;              // object type of the block's contents (S10)
    uint8_t level = 0;             // 0 = data, >0 = indirect
    ByteOrder contentOrder = ByteOrder::Little;   // byte order of the block's contents
    bool dedup = false;
    bool encrypted = false;
    bool embedded = false;
    uint8_t embeddedType = 0;      // when embedded (S07 etype)
    uint64_t logicalBirth = 0;
    uint64_t physicalBirth = 0;    // 0 when equal to logical birth
    uint64_t fill = 0;
    Cksum cksum;
    std::array<uint8_t, kBlockPointerSize> raw{};   // as stored (in the containing block's order)

    // --- additions (all decoded by decodeBlockPointer) ---
    std::array<uint64_t, 16> words{};   // the sixteen words as integers (container order applied)
    CryptVariant crypt = CryptVariant::None;   // `encrypted` above is the raw X bit
    bool rewrite = false;               // R flag, word 7 bit 63 (S07 §2.5)
    // Byte strings of the crypt forms (S07 §2.7), serialised in order B.
    // salt and iv are set for the encrypted variant, mac for every crypt variant
    // except blocks of type DMU objset (whose words 12–15 are a full checksum).
    std::array<uint8_t, 8> salt{};
    std::array<uint8_t, 12> iv{};
    std::array<uint8_t, 16> mac{};

    bool isHole() const;           // S07 hole rule
    bool isGang() const;           // S07 §4.3: not embedded, not a hole, G bit of DVA[0]
    int copies() const;            // number of non-empty DVAs
    int dvaSlots() const { return crypt == CryptVariant::Encrypted ? 2 : 3; }   // DVAs that may be addresses
    uint64_t effectivePhysicalBirth() const { return physicalBirth ? physicalBirth : logicalBirth; }   // S07 §4.4
    uint64_t totalAsize() const;   // sum of the used DVAs' asize (S07 §4.1)
    std::string describe() const;  // one line, for diagnostics (zdb-like)
};

// Decodes one block pointer.  `containerOrder` is the byte order of the block
// (or label/uberblock) that holds it.  Rejects pointers that fail the S07
// validity checks with UZFS_ECORRUPT; holes are held to checks 1–3 (S07 §4.10
// rev. 2: every hole a writer produces passes them).
Result<BlockPointer> decodeBlockPointer(std::span<const uint8_t, kBlockPointerSize> raw, ByteOrder containerOrder);

// --- encoding (the inverse of decodeBlockPointer) ---------------------------
//
// Encodes the forms a writer produces: normal block pointers (S07 §2.3–2.5),
// holes (all zero, or with birth when logicalBirth != 0, S07 §4.6) and
// embedded pointers (S07 §2.6; payload taken from the payload words of
// `bp.words`).  The form is chosen from the fields, not from `words`/`raw`:
// a non-embedded pointer whose DVA[0] is empty is a hole.  Crypt forms are
// refused with UZFS_ENOTSUP; fields that do not fit or fail the validity
// checks with UZFS_EINVAL.
Result<std::array<uint64_t, 16>> encodeBlockPointerWords(const BlockPointer& bp);
Result<std::array<uint8_t, kBlockPointerSize>> encodeBlockPointer(const BlockPointer& bp, ByteOrder containerOrder);
// Encodes and decodes again, so that `words` and `raw` match the fields
// (`raw` in `containerOrder`).
Result<BlockPointer> finishBlockPointer(const BlockPointer& bp, ByteOrder containerOrder);
// The all-zero hole (S07 §4.6, first row).
BlockPointer holeBlockPointer();
// True for a non-embedded pointer whose DVA[0] is empty, judged from the
// fields (unlike isHole(), which looks at the decoded words).
bool describesHole(const BlockPointer& bp);

// Payload of an embedded block pointer, decompressed to lsize bytes.
Result<std::vector<uint8_t>> embeddedPayload(const BlockPointer& bp);

} // namespace userzfs::format
