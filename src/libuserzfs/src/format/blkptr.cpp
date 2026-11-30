// blkptr.cpp — decoding of DVAs and block pointers (spec S07).
//
// The 128 bytes are first turned into sixteen 64-bit integers using the byte
// order of the *container* (S07 §2.1); every field is then a bit range of one
// of those integers.  The block pointer's own byte-order bit B only says how
// the block's contents (and the crypt byte strings) are encoded.
#include "blkptr.h"

#include "../codec/compress.h"
#include "objtype.h"

#include <cstdio>

namespace userzfs::format {
namespace {

constexpr uint64_t bits(uint64_t word, unsigned lo, unsigned width) {
    return (word >> lo) & ((width >= 64) ? ~uint64_t(0) : ((uint64_t(1) << width) - 1));
}

constexpr uint64_t kSector = 512;

// S07 §2.2.
Dva decodeDva(uint64_t w0, uint64_t w1) {
    Dva d;
    d.asize = bits(w0, 0, 24) * kSector;
    d.vdev = uint32_t(bits(w0, 32, 24));
    d.offset = bits(w1, 0, 63) * kSector;
    d.gang = bits(w1, 63, 1) != 0;
    return d;
}

// Serialises the low `n` bytes of an integer in byte order `o` (S07 §2.7
// "byte strings in words"): little-endian puts the least significant byte
// first, big-endian the most significant of the n bytes.
void serialise(uint64_t value, ByteOrder o, uint8_t* out, unsigned n) {
    for (unsigned k = 0; k < n; ++k) {
        unsigned shift = (o == ByteOrder::Little) ? 8 * k : 8 * (n - 1 - k);
        out[k] = uint8_t(value >> shift);
    }
}

std::string hex(uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "%llx", static_cast<unsigned long long>(v));
    return buf;
}

std::string hexBytes(const uint8_t* p, size_t n) {
    static const char* digits = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        s += digits[p[i] >> 4];
        s += digits[p[i] & 15];
    }
    return s;
}

std::string checksumName(uint8_t algo) {
    const codec::ChecksumInfo* info = codec::checksumInfo(algo);
    return info ? std::string(info->name) : "checksum " + std::to_string(algo);
}

std::string compressName(uint8_t algo) {
    const codec::CompressInfo* info = codec::compressInfo(algo);
    return info ? std::string(info->name) : "compression " + std::to_string(algo);
}

Error corrupt(const std::string& why) { return makeError(UZFS_ECORRUPT, "block pointer: " + why); }

// The words that carry the embedded payload, in payload order (S07 §4.7).
constexpr std::array<int, 14> kPayloadWords = {0, 1, 2, 3, 4, 5, 7, 8, 9, 11, 12, 13, 14, 15};

} // namespace

bool BlockPointer::isHole() const { return !embedded && words[0] == 0 && words[1] == 0; }

bool BlockPointer::isGang() const { return !embedded && !isHole() && dva[0].gang; }

int BlockPointer::copies() const {
    if (embedded || isHole()) return 0;
    int n = 0;
    for (int d = 0; d < dvaSlots(); ++d)
        if (dva[d].asize != 0) ++n;
    return n;
}

uint64_t BlockPointer::totalAsize() const {
    if (embedded || isHole()) return 0;
    uint64_t sum = 0;
    for (int d = 0; d < dvaSlots(); ++d) sum += dva[d].asize;
    return sum;
}

// zdb-like one-liner (S07 §4.12).
std::string BlockPointer::describe() const {
    const std::string typeLevel = "[L" + std::to_string(level) + " " + objectTypeName(type) + "]";
    if (embedded) {
        return "EMBEDDED " + typeLevel + " et=" + std::to_string(embeddedType) + " " + compressName(compression) +
               " size=" + hex(lsize) + "L/" + hex(psize) + "P birth=" + std::to_string(logicalBirth) + "L";
    }
    if (isHole()) {
        return "HOLE " + typeLevel + " size=" + hex(lsize) + "L birth=" + std::to_string(logicalBirth) + "L";
    }
    std::string s;
    for (int d = 0; d < dvaSlots(); ++d) {
        if (dva[d].asize == 0) continue;
        s += "DVA[" + std::to_string(d) + "]=<" + std::to_string(dva[d].vdev) + ":" + hex(dva[d].offset) + ":" +
             hex(dva[d].asize) + "> ";
    }
    if (crypt == CryptVariant::Encrypted)
        s += "salt=" + hexBytes(salt.data(), salt.size()) + " iv=" + hexBytes(iv.data(), iv.size()) + " ";
    static const char* cryptNames[] = {"unencrypted", "encrypted", "authenticated", "indirect-MAC"};
    static const char* copyNames[] = {"none", "single", "double", "triple"};
    s += typeLevel + " " + checksumName(checksum) + " " + compressName(compression) + " " +
         cryptNames[int(crypt)] + " " + (contentOrder == ByteOrder::Little ? "LE" : "BE") + " " +
         (isGang() ? "gang" : "contiguous") + " " + (dedup ? "dedup" : "unique") + " " + copyNames[copies()];
    s += " size=" + hex(lsize) + "L/" + hex(psize) + "P birth=" + std::to_string(logicalBirth) + "L/" +
         std::to_string(effectivePhysicalBirth()) + "P fill=" + std::to_string(fill);
    s += " cksum=" + hex(cksum.w[0]) + ":" + hex(cksum.w[1]) + ":" + hex(cksum.w[2]) + ":" + hex(cksum.w[3]);
    return s;
}

Result<BlockPointer> decodeBlockPointer(std::span<const uint8_t, kBlockPointerSize> raw, ByteOrder containerOrder) {
    BlockPointer bp;
    std::copy(raw.begin(), raw.end(), bp.raw.begin());
    for (int i = 0; i < 16; ++i) bp.words[i] = codec::load64(raw.data() + 8 * i, containerOrder);
    const auto& w = bp.words;
    const uint64_t prop = w[6];

    // Fields common to both forms (S07 §2.4, §2.6).
    bp.compression = uint8_t(bits(prop, 32, 7));
    bp.embedded = bits(prop, 39, 1) != 0;
    bp.type = uint8_t(bits(prop, 48, 8));
    bp.level = uint8_t(bits(prop, 56, 5));
    bp.encrypted = bits(prop, 61, 1) != 0;
    bp.dedup = bits(prop, 62, 1) != 0;
    bp.contentOrder = bits(prop, 63, 1) ? ByteOrder::Little : ByteOrder::Big;
    bp.logicalBirth = w[10];

    if (bp.embedded) {
        // S07 §2.6: sizes in bytes, no DVAs, births, fill or checksum.
        bp.lsize = bits(prop, 0, 25) + 1;
        bp.psize = bits(prop, 25, 7) + 1;
        bp.embeddedType = uint8_t(bits(prop, 40, 8));
        bp.fill = 1;   // S07 §4.5: not stored, counts as 1
        // Validity checks 1–5 (S07 §4.10).
        if (!isValidObjectType(bp.type)) return corrupt("invalid object type " + std::to_string(bp.type));
        if (bp.compression >= codec::kCompressAlgoCount)
            return corrupt("invalid compression " + std::to_string(bp.compression));
        if (bp.lsize > kMaxBlockSize) return corrupt("embedded lsize too large");
        if (bp.embeddedType > kEmbeddedRedacted)
            return corrupt("invalid embedded type " + std::to_string(bp.embeddedType));
        if (bp.psize > kEmbeddedPayloadMax) return corrupt("embedded payload larger than 112 bytes");
        return bp;
    }

    // Normal form (S07 §2.3–2.5).
    bp.lsize = (bits(prop, 0, 16) + 1) * kSector;
    bp.psize = (bits(prop, 16, 16) + 1) * kSector;
    bp.checksum = uint8_t(bits(prop, 40, 8));
    bp.rewrite = bits(w[7], 63, 1) != 0;
    bp.physicalBirth = w[9];
    bp.fill = w[11];
    for (int i = 0; i < 4; ++i) bp.cksum.w[i] = w[12 + i];

    if (bp.encrypted) {
        const ObjectTypeInfo t = objectTypeInfo(bp.type);
        if (bp.level > 0)
            bp.crypt = CryptVariant::IndirectMac;
        else
            bp.crypt = t.encrypted ? CryptVariant::Encrypted : CryptVariant::Authenticated;
    }

    const int slots = bp.dvaSlots();
    for (int d = 0; d < slots; ++d) bp.dva[d] = decodeDva(w[2 * d], w[2 * d + 1]);

    // Crypt byte strings (S07 §2.7), laid out in byte order B.
    if (bp.crypt == CryptVariant::Encrypted) {
        serialise(w[4], bp.contentOrder, bp.salt.data(), 8);
        serialise(w[5], bp.contentOrder, bp.iv.data(), 8);
        serialise(w[11] >> 32, bp.contentOrder, bp.iv.data() + 8, 4);
        bp.fill = bits(w[11], 0, 32);
    }
    if (bp.crypt != CryptVariant::None && bp.type != objtype::kObjset) {
        serialise(w[14], bp.contentOrder, bp.mac.data(), 8);
        serialise(w[15], bp.contentOrder, bp.mac.data() + 8, 8);
    }

    // A hole carries no further obligations (S07 §4.6, §4.10); the header
    // contract exempts it from the validity checks.
    if (bp.isHole()) return bp;

    // Validity checks 1–3 and 6–8 (S07 §4.10).  Check 9 needs the vdev
    // configuration and is made by the block reader.
    if (!isValidObjectType(bp.type)) return corrupt("invalid object type " + std::to_string(bp.type));
    if (bp.compression >= codec::kCompressAlgoCount)
        return corrupt("invalid compression " + std::to_string(bp.compression));
    if (bp.lsize > kMaxBlockSize) return corrupt("lsize larger than 16 MiB");
    if (bp.dva[0].asize == 0) return corrupt("DVA[0] has asize 0");
    if (bp.checksum >= codec::kChecksumAlgoCount) return corrupt("invalid checksum " + std::to_string(bp.checksum));
    if (bp.psize > kMaxBlockSize) return corrupt("psize larger than 16 MiB");
    return bp;
}

Result<std::vector<uint8_t>> embeddedPayload(const BlockPointer& bp) {
    if (!bp.embedded) return makeError(UZFS_EINVAL, "embeddedPayload: block pointer is not embedded");
    if (bp.embeddedType == kEmbeddedRedacted)
        return makeError(UZFS_EIO, "block is redacted: its contents are not present (S07 §3)");
    if (bp.embeddedType != kEmbeddedData)
        return makeError(UZFS_ECORRUPT, "embedded type " + std::to_string(bp.embeddedType) + " is unreadable");
    if (bp.psize > kEmbeddedPayloadMax) return makeError(UZFS_ECORRUPT, "embedded payload too large");

    // S07 §4.7: byte i is byte (i mod 8), least significant first, of payload
    // word floor(i / 8).  Packing is defined on the integer values, so the
    // container's byte order has already been dealt with.
    std::vector<uint8_t> payload(bp.psize);
    for (size_t i = 0; i < payload.size(); ++i)
        payload[i] = uint8_t(bp.words[kPayloadWords[i / 8]] >> (8 * (i % 8)));

    if (bp.compression == uint8_t(codec::CompressAlgo::Off)) {
        if (bp.psize != bp.lsize) return makeError(UZFS_ECORRUPT, "uncompressed embedded payload: psize != lsize");
        return payload;
    }
    std::vector<uint8_t> out(bp.lsize);
    auto r = codec::decompress(bp.compression, payload, out);
    if (!r) {
        int code = r.error().code == UZFS_ENOTSUP ? UZFS_ENOTSUP : UZFS_ECORRUPT;
        return makeError(code, "embedded payload: " + r.error().message);
    }
    return out;
}

} // namespace userzfs::format
