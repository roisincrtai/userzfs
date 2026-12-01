// checksum.cpp — checksum algorithms and embedded checksums (spec S02).

#include "checksum.h"

#include "sha2.h"

#include <cstring>

namespace userzfs::codec {

namespace {

constexpr ChecksumInfo kTable[kChecksumAlgoCount] = {
    // name           stored embedded meta  dedup  nopw   salted impl
    {"inherit",       false, false, false, false, false, false, false},
    {"on",            false, false, false, false, false, false, false},
    {"off",           true,  false, false, false, false, false, true},
    {"label",         true,  true,  true,  false, false, false, true},
    {"gang_header",   true,  true,  true,  false, false, false, true},
    {"zilog",         true,  true,  false, false, false, false, true},
    {"fletcher2",     true,  false, false, false, false, false, true},
    {"fletcher4",     true,  false, true,  false, false, false, true},
    {"sha256",        true,  false, true,  true,  true,  false, true},
    {"zilog2",        true,  true,  false, false, false, false, true},
    {"noparity",      true,  false, false, false, false, false, true},
    {"sha512",        true,  false, true,  true,  true,  false, true},
    {"skein",         true,  false, true,  true,  true,  true,  false},
    {"edonr",         true,  false, true,  false, true,  true,  false},
    {"blake3",        true,  false, true,  true,  true,  true,  false},
};

Cksum sha256Words(const uint8_t digest[32]) {
    Cksum c;
    for (int i = 0; i < 4; ++i) c.w[i] = loadBE64(digest + 8 * i);
    return c;
}

Cksum orderedWords(const uint8_t digest[32], ByteOrder order) {
    Cksum c;
    for (int i = 0; i < 4; ++i) c.w[i] = load64(digest + 8 * i, order);
    return c;
}

// Incremental context for the algorithms used by embedded checksums.
class EmbeddedHasher {
public:
    EmbeddedHasher(EmbeddedKind kind, ByteOrder order) : m_kind(kind), m_f2(order), m_f4(order) {}
    void update(std::span<const uint8_t> d) {
        switch (m_kind) {
        case EmbeddedKind::Label:
        case EmbeddedKind::GangHeader: m_sha.update(d.data(), d.size()); break;
        case EmbeddedKind::Zilog: m_f2.update(d); break;
        case EmbeddedKind::Zilog2: m_f4.update(d); break;
        }
    }
    Cksum finish() {
        switch (m_kind) {
        case EmbeddedKind::Label:
        case EmbeddedKind::GangHeader: {
            uint8_t dg[32];
            m_sha.finish(dg);
            return sha256Words(dg);
        }
        case EmbeddedKind::Zilog: return m_f2.finish();
        case EmbeddedKind::Zilog2: return m_f4.finish();
        }
        return {};
    }

private:
    EmbeddedKind m_kind;
    Sha256 m_sha;
    Fletcher2 m_f2;
    Fletcher4 m_f4;
};

// Locates the record and the covered length of an embedded-checksum block.
Result<void> layout(EmbeddedKind kind, std::span<const uint8_t> block, ByteOrder writer, size_t& recordOff,
                    size_t& covered) {
    if (kind == EmbeddedKind::Zilog2) {
        if (block.size() < kZilog2HeaderSize) return makeError(UZFS_ECKSUM, "log block shorter than its header");
        uint64_t nused = load64(block.data() + kZilog2NusedOffset, writer);
        uint64_t rounded = (nused + kZilog2Granularity - 1) / kZilog2Granularity * kZilog2Granularity;
        if (nused < kZilog2HeaderSize || rounded > block.size())
            return makeError(UZFS_ECKSUM, "log block nused out of range");
        recordOff = kZilog2RecordOffset;
        covered = size_t(rounded);
        return {};
    }
    if (block.size() < kEmbeddedRecordSize || block.size() % 8 != 0)
        return makeError(UZFS_ECKSUM, "embedded-checksum region has a bad size");
    recordOff = block.size() - kEmbeddedRecordSize;
    covered = block.size();
    return {};
}

Cksum hashWithRecord(EmbeddedKind kind, std::span<const uint8_t> block, size_t recordOff, size_t covered,
                     const uint8_t record[kEmbeddedRecordSize], ByteOrder writer) {
    EmbeddedHasher h(kind, writer);
    h.update(block.subspan(0, recordOff));
    h.update(std::span<const uint8_t>(record, kEmbeddedRecordSize));
    h.update(block.subspan(recordOff + kEmbeddedRecordSize, covered - recordOff - kEmbeddedRecordSize));
    return h.finish();
}

void buildRecord(uint8_t record[kEmbeddedRecordSize], uint64_t magicRaw, const Cksum& words, ByteOrder writer) {
    storeRaw(record, magicRaw);
    for (int i = 0; i < 4; ++i) store64(record + 8 + 8 * i, words.w[i], writer);
}

} // namespace

const ChecksumInfo* checksumInfo(uint8_t algo) { return algo < kChecksumAlgoCount ? &kTable[algo] : nullptr; }

// --- fletcher -------------------------------------------------------------

void Fletcher2::pair(const uint8_t* p) {
    m_a0 += load64(p, m_order);
    m_a1 += load64(p + 8, m_order);
    m_b0 += m_a0;
    m_b1 += m_a1;
}

void Fletcher2::update(std::span<const uint8_t> data) {
    const uint8_t* p = data.data();
    size_t n = data.size();
    if (m_pendingLen) {
        size_t take = n < 16 - m_pendingLen ? n : 16 - m_pendingLen;
        std::memcpy(m_pending + m_pendingLen, p, take);
        m_pendingLen += take;
        p += take;
        n -= take;
        if (m_pendingLen < 16) return;
        pair(m_pending);
        m_pendingLen = 0;
    }
    while (n >= 16) {
        pair(p);
        p += 16;
        n -= 16;
    }
    if (n) std::memcpy(m_pending, p, n);   // p may be null for an empty input
    m_pendingLen = n;
}

Cksum Fletcher2::finish() const { return Cksum{{m_a0, m_a1, m_b0, m_b1}}; }

void Fletcher4::update(std::span<const uint8_t> data) {
    const uint8_t* p = data.data();
    size_t n = data.size();
    auto word = [&](const uint8_t* w) {
        m_a += load32(w, m_order);
        m_b += m_a;
        m_c += m_b;
        m_d += m_c;
    };
    if (m_pendingLen) {
        size_t take = n < 4 - m_pendingLen ? n : 4 - m_pendingLen;
        std::memcpy(m_pending + m_pendingLen, p, take);
        m_pendingLen += take;
        p += take;
        n -= take;
        if (m_pendingLen < 4) return;
        word(m_pending);
        m_pendingLen = 0;
    }
    while (n >= 4) {
        word(p);
        p += 4;
        n -= 4;
    }
    if (n) std::memcpy(m_pending, p, n);   // p may be null for an empty input
    m_pendingLen = n;
}

Cksum Fletcher4::finish() const { return Cksum{{m_a, m_b, m_c, m_d}}; }

// --- whole-block ----------------------------------------------------------

Result<Cksum> computeChecksum(ChecksumAlgo algo, std::span<const uint8_t> data, ByteOrder blockOrder,
                              const ChecksumSalt* salt) {
    (void)salt;
    switch (algo) {
    case ChecksumAlgo::Off:
    case ChecksumAlgo::NoParity: return Cksum{};
    case ChecksumAlgo::Fletcher2: {
        Fletcher2 f(blockOrder);
        f.update(data);
        return f.finish();
    }
    case ChecksumAlgo::Fletcher4: {
        Fletcher4 f(blockOrder);
        f.update(data);
        return f.finish();
    }
    case ChecksumAlgo::Sha256: {
        Sha256 s;
        s.update(data.data(), data.size());
        uint8_t dg[32];
        s.finish(dg);
        return sha256Words(dg);
    }
    case ChecksumAlgo::Sha512: {
        Sha512_256 s;
        s.update(data.data(), data.size());
        uint8_t dg[32];
        s.finish(dg);
        return orderedWords(dg, blockOrder);
    }
    case ChecksumAlgo::Skein:
    case ChecksumAlgo::Edonr:
    case ChecksumAlgo::Blake3:
        return makeError(UZFS_ENOTSUP, std::string("checksum ") + std::string(kTable[uint8_t(algo)].name) +
                                           " is not implemented yet");
    default:
        return makeError(UZFS_EINVAL, "checksum value " + std::to_string(unsigned(algo)) +
                                          " is not computed over block contents");
    }
}

Cksum foldForCrypt(const Cksum& c, ChecksumAlgo algo) {
    Cksum out = c;
    const ChecksumInfo* info = checksumInfo(uint8_t(algo));
    if (!info || !info->dedupCapable) {
        out.w[0] ^= out.w[2];
        out.w[1] ^= out.w[3];
    }
    return out;
}

// --- embedded -------------------------------------------------------------

Cksum labelVerifier(uint64_t deviceOffset) { return Cksum{{deviceOffset, 0, 0, 0}}; }

Cksum gangVerifier(uint64_t vdev, uint64_t offset, uint64_t birth) { return Cksum{{vdev, offset, birth, 0}}; }

Result<void> embeddedChecksumWrite(EmbeddedKind kind, std::span<uint8_t> block, const Cksum& verifier,
                                   ByteOrder writer) {
    size_t recordOff = 0, covered = 0;
    auto lr = layout(kind, block, writer, recordOff, covered);
    if (!lr) return makeError(UZFS_EINVAL, lr.error().message);
    uint8_t record[kEmbeddedRecordSize];
    uint64_t magicRaw;
    store64(&magicRaw, kEmbeddedMagic, writer);
    buildRecord(record, magicRaw, verifier, writer);
    Cksum sum = hashWithRecord(kind, block, recordOff, covered, record, writer);
    buildRecord(record, magicRaw, sum, writer);
    std::memcpy(block.data() + recordOff, record, kEmbeddedRecordSize);
    return {};
}

Result<void> embeddedChecksumVerify(EmbeddedKind kind, std::span<const uint8_t> block, const Cksum& verifier,
                                    ByteOrder* writerOut) {
    size_t magicOff = kind == EmbeddedKind::Zilog2 ? kZilog2RecordOffset
                                                   : (block.size() >= kEmbeddedRecordSize ? block.size() - kEmbeddedRecordSize : 0);
    if (block.size() < magicOff + kEmbeddedRecordSize) return makeError(UZFS_ECKSUM, "block too small for checksum record");
    uint64_t magicLE = load64(block.data() + magicOff, ByteOrder::Little);
    ByteOrder writer;
    if (magicLE == kEmbeddedMagic) writer = ByteOrder::Little;
    else if (magicLE == bswap64(kEmbeddedMagic)) writer = ByteOrder::Big;
    else return makeError(UZFS_ECKSUM, "embedded checksum magic missing");

    size_t recordOff = 0, covered = 0;
    auto lr = layout(kind, block, writer, recordOff, covered);
    if (!lr) return lr;
    Cksum stored;
    for (int i = 0; i < 4; ++i) stored.w[i] = load64(block.data() + recordOff + 8 + 8 * i, writer);
    uint8_t record[kEmbeddedRecordSize];
    buildRecord(record, loadRaw<uint64_t>(block.data() + recordOff), verifier, writer);
    Cksum actual = hashWithRecord(kind, block, recordOff, covered, record, writer);
    if (actual != stored) return makeError(UZFS_ECKSUM, "embedded checksum mismatch");
    if (writerOut) *writerOut = writer;
    return {};
}

} // namespace userzfs::codec
