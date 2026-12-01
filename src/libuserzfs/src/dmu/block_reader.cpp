// block_reader.cpp — the verified read path (S07 §4.2–4.9, S02, S04).
//
// Order of work for one block pointer:
//   embedded → decode the payload in place;  hole → zeros;
//   otherwise, per DVA copy and per vdev variant, read the physical bytes and
//   verify the checksum (gang copies: verify the header's embedded checksum,
//   assemble the members, verify the leader's checksum over the assembly);
//   then decompress from psize to lsize.
// The checksum is the only judge of good data: vdevs never see it.
#include "block_reader.h"

#include "../cache/arc.h"
#include "../codec/compress.h"
#include "../format/objtype.h"

#include <algorithm>
#include <limits>

namespace userzfs::dmu {
namespace {

using codec::ChecksumAlgo;
using format::BlockPointer;
using format::Dva;

// Bounds that keep a corrupt pool from sending the reader into long loops.
constexpr int kMaxVariants = 1 << 16;
constexpr int kMaxGangDepth = 16;
constexpr uint64_t kClassicGangHeader = 512;   // S07 §2.8

uint64_t roundUp(uint64_t v, uint32_t shift) {
    const uint64_t unit = uint64_t(1) << shift;
    return (v + unit - 1) / unit * unit;
}

BlockData share(std::vector<uint8_t>&& bytes, ByteOrder order) {
    return BlockData{std::make_shared<const std::vector<uint8_t>>(std::move(bytes)), order};
}

class VerifiedRead {
public:
    VerifiedRead(DvaSource& source, ReadStats& stats, ConfigTrust trust) : m_src(source), m_stats(stats), m_trust(trust) {}

    // psize verified physical bytes of a normal or gang block pointer.
    Result<std::vector<uint8_t>> physical(const BlockPointer& bp, int depth);

private:
    DvaSource& m_src;
    ReadStats& m_stats;
    ConfigTrust m_trust;

    Result<void> verify(const BlockPointer& bp, std::span<const uint8_t> data);
    Result<void> checkDva(const Dva& dva);
    Result<void> checkDvas(const BlockPointer& bp, std::array<bool, 3>& usable);
    Result<std::vector<uint8_t>> normalCopy(const BlockPointer& bp, const Dva& dva);
    Result<std::vector<uint8_t>> gangCopy(const BlockPointer& bp, const Dva& dva, int depth);
    Result<std::vector<uint8_t>> assembleGang(const BlockPointer& bp, std::span<const uint8_t> header, int depth);
};

// Checksum of a block's physical bytes against its block pointer (S02 §5, §7).
Result<void> VerifiedRead::verify(const BlockPointer& bp, std::span<const uint8_t> data) {
    const auto algo = ChecksumAlgo(bp.checksum);
    switch (algo) {
    case ChecksumAlgo::Off:
    case ChecksumAlgo::NoParity:
        return {};   // S02 §3: no checksum, never verified
    case ChecksumAlgo::Label:
    case ChecksumAlgo::GangHeader:
    case ChecksumAlgo::Zilog:
    case ChecksumAlgo::Zilog2:
        // Embedded-checksum kinds live inside the block (intent-log blocks,
        // S17); they never protect ordinary block contents.
        return makeError(UZFS_ENOTSUP, "checksum " + std::to_string(bp.checksum) +
                                           " is an embedded kind; not readable through a block pointer here");
    default:
        break;
    }
    auto sum = codec::computeChecksum(algo, data, bp.contentOrder);
    if (!sum) return sum.error();
    bool equal;
    if (bp.crypt != format::CryptVariant::None && bp.type != format::objtype::kObjset)
        // S02 §7, §7.1: the truncated (folded) words w[0..1] over the stored
        // bytes are the complete integrity check of authenticated and
        // indirect-MAC blocks; the MAC (authenticity) is S28's business.
        equal = codec::cryptChecksumEqual(codec::foldForCrypt(*sum, algo), bp.cksum);
    else
        equal = (*sum == bp.cksum);
    if (!equal) return makeError(UZFS_ECKSUM, "checksum mismatch");
    return {};
}

// Validity check 9 of S07 §4.10 for one DVA: it names a real, non-hole
// top-level vdev and lies inside its allocatable space.
Result<void> VerifiedRead::checkDva(const Dva& dva) {
    const TopLevelInfo tl = m_src.topLevel(dva.vdev);
    if (!tl.exists) return makeError(UZFS_ECKSUM, "DVA names vdev " + std::to_string(dva.vdev) + ", which does not exist");
    if (tl.hole) return makeError(UZFS_ECKSUM, "DVA names hole vdev " + std::to_string(dva.vdev));
    if (!tl.sizeKnown) return {};   // a missing vdev cannot be checked
    // A gang DVA's asize covers the whole gang tree; the check uses the
    // allocated size of a 512-byte block instead (S07 §4.10 rev. 2): one
    // sector on a leaf or mirror, p + 1 sectors on raidz with parity p.
    const uint64_t size = dva.gang ? (uint64_t(tl.nparity) + 1) << tl.ashift : dva.asize;
    if (dva.offset > tl.asize || size > tl.asize - dva.offset)
        return makeError(UZFS_ECKSUM, "DVA lies beyond the end of vdev " + std::to_string(dva.vdev));
    return {};
}

// Check 9 over the block pointer (S07 §4.10, "scope of a check-9 failure"):
// with the trusted configuration any failing DVA invalidates the whole
// pointer; with the untrusted one, failing DVAs are only skipped.
Result<void> VerifiedRead::checkDvas(const BlockPointer& bp, std::array<bool, 3>& usable) {
    int left = 0;
    Error firstFailure;
    for (int d = 0; d < bp.dvaSlots(); ++d) {
        usable[size_t(d)] = false;
        const Dva& dva = bp.dva[size_t(d)];
        if (dva.asize == 0) continue;
        auto c = checkDva(dva);
        if (!c) {
            if (m_trust == ConfigTrust::Trusted) return c.error();
            if (left == 0) firstFailure = c.error();
            continue;
        }
        usable[size_t(d)] = true;
        ++left;
    }
    if (left == 0 && m_trust == ConfigTrust::Untrusted && !firstFailure.message.empty()) return firstFailure;
    return {};
}

Result<std::vector<uint8_t>> VerifiedRead::normalCopy(const BlockPointer& bp, const Dva& dva) {
    const TopLevelInfo tl = m_src.topLevel(dva.vdev);
    // S07 §4.2: read psize bytes rounded up to the vdev's sector size.
    std::vector<uint8_t> buf(roundUp(bp.psize, tl.ashift));
    Error last = makeError(UZFS_EIO, "no variant of the copy could be read");
    for (int variant = 0; variant < kMaxVariants; ++variant) {
        auto r = m_src.readDva(dva, buf, variant);
        if (!r) {
            if (r.error().code == UZFS_ENOENT) break;   // no more ways to produce this copy
            last = r.error();
            if (r.error().code == UZFS_EIO) {           // this way needs a missing or failing device
                ++m_stats.ioErrors;
                continue;
            }
            break;
        }
        auto v = verify(bp, std::span<const uint8_t>(buf.data(), bp.psize));
        if (v) {
            buf.resize(bp.psize);
            return buf;
        }
        if (v.error().code != UZFS_ECKSUM) return v.error();   // e.g. algorithm not implemented
        ++m_stats.checksumErrors;
        last = v.error();
    }
    return last;
}

// Decodes a verified gang header and concatenates its members (S07 §4.8 3–6).
Result<std::vector<uint8_t>> VerifiedRead::assembleGang(const BlockPointer& bp, std::span<const uint8_t> header,
                                                        int depth) {
    const size_t members = (header.size() - codec::kEmbeddedRecordSize) / format::kBlockPointerSize;
    std::vector<uint8_t> out;
    out.reserve(bp.psize);
    for (size_t i = 0; i < members; ++i) {
        std::span<const uint8_t, format::kBlockPointerSize> raw(header.data() + i * format::kBlockPointerSize,
                                                                format::kBlockPointerSize);
        auto member = format::decodeBlockPointer(raw, bp.contentOrder);   // header words are in the leader's B
        if (!member) return makeError(UZFS_ECKSUM, "gang member " + std::to_string(i) + ": " + member.error().message);
        if (member->isHole()) continue;
        if (member->embedded) return makeError(UZFS_ECKSUM, "gang member is embedded");
        auto bytes = physical(*member, depth + 1);
        if (!bytes) return bytes.error();
        if (out.size() + bytes->size() > bp.psize) return makeError(UZFS_ECKSUM, "gang members exceed the leader's psize");
        out.insert(out.end(), bytes->begin(), bytes->end());
    }
    if (out.size() != bp.psize) return makeError(UZFS_ECKSUM, "gang members do not add up to the leader's psize");
    auto v = verify(bp, out);   // the leader's checksum covers the data, not the header
    if (!v) {
        if (v.error().code == UZFS_ECKSUM) ++m_stats.checksumErrors;
        return v.error();
    }
    return out;
}

Result<std::vector<uint8_t>> VerifiedRead::gangCopy(const BlockPointer& bp, const Dva& dva, int depth) {
    if (bp.crypt != format::CryptVariant::None)
        return makeError(UZFS_ENOTSUP, "gang blocks with crypt parameters are not specified yet (S07 Q4)");

    // Header size (S07 §4.8): the dynamic size is the smallest minimum
    // allocation size among the leader's vdevs; a header that fails at that
    // size is retried as a classic 512-byte header.  Trying both covers
    // pools with and without `dynamic_gang_header` without consulting features.
    uint64_t dynamic = std::numeric_limits<uint64_t>::max();
    for (int d = 0; d < bp.dvaSlots(); ++d) {
        if (bp.dva[d].asize == 0) continue;
        const TopLevelInfo tl = m_src.topLevel(bp.dva[d].vdev);
        if (tl.exists && !tl.hole) dynamic = std::min<uint64_t>(dynamic, uint64_t(1) << tl.ashift);
    }
    std::vector<uint64_t> sizes;
    if (dynamic != std::numeric_limits<uint64_t>::max() && dynamic > kClassicGangHeader) sizes.push_back(dynamic);
    sizes.push_back(kClassicGangHeader);

    // S02 §6.4: the verifier uses DVA[0] whichever copy is read.
    const codec::Cksum verifier = codec::gangVerifier(bp.dva[0].vdev, bp.dva[0].offset, bp.effectivePhysicalBirth());
    const TopLevelInfo tl = m_src.topLevel(dva.vdev);
    std::vector<uint8_t> buf(roundUp(sizes.front(), tl.ashift));
    Dva headerDva = dva;
    headerDva.gang = false;   // the vdev reads it like any other allocation

    Error last = makeError(UZFS_EIO, "no variant of the gang header could be read");
    for (int variant = 0; variant < kMaxVariants; ++variant) {
        auto r = m_src.readDva(headerDva, buf, variant);
        if (!r) {
            if (r.error().code == UZFS_ENOENT) break;
            last = r.error();
            if (r.error().code == UZFS_EIO) {
                ++m_stats.ioErrors;
                continue;
            }
            break;
        }
        for (uint64_t s : sizes) {
            std::span<const uint8_t> header(buf.data(), s);
            if (!codec::embeddedChecksumVerify(codec::EmbeddedKind::GangHeader, header, verifier)) continue;
            ++m_stats.gangBlocks;
            return assembleGang(bp, header, depth);
        }
        ++m_stats.checksumErrors;
        last = makeError(UZFS_ECKSUM, "gang header checksum mismatch");
    }
    return last;
}

Result<std::vector<uint8_t>> VerifiedRead::physical(const BlockPointer& bp, int depth) {
    if (depth > kMaxGangDepth) return makeError(UZFS_ECORRUPT, "gang blocks nested too deeply");
    std::array<bool, 3> usable{};
    if (auto c = checkDvas(bp, usable); !c) {
        ++m_stats.checksumErrors;
        return c.error();
    }
    const uint64_t errorsBefore = m_stats.checksumErrors;
    Error last = makeError(UZFS_ECKSUM, "block pointer has no DVA");
    for (int d = 0; d < bp.dvaSlots(); ++d) {
        const Dva& dva = bp.dva[size_t(d)];
        if (!usable[size_t(d)]) continue;
        auto r = dva.gang ? gangCopy(bp, dva, depth) : normalCopy(bp, dva);
        if (r) {
            if (m_stats.checksumErrors != errorsBefore) ++m_stats.repairsNeeded;
            return r;
        }
        if (r.error().code == UZFS_ENOTSUP) return r.error();
        last = r.error();
    }
    // No copy verified.  A pool where every copy failed only on I/O stays EIO.
    if (last.code == UZFS_EIO && m_stats.checksumErrors == errorsBefore) return last;
    return makeError(UZFS_ECKSUM, "no copy verifies: " + last.message + " [" + bp.describe() + "]");
}

} // namespace

Result<BlockData> readVerifiedBlock(DvaSource& source, const BlockPointer& bp, ReadStats& stats, ConfigTrust trust,
                                    std::vector<uint8_t>* physical) {
    if (bp.embedded) {
        if (bp.encrypted) return makeError(UZFS_ENOTSUP, "embedded block pointer with the crypt bit set");
        auto payload = format::embeddedPayload(bp);
        if (!payload) return payload.error();
        ++stats.embedded;
        ++stats.blocks;
        stats.bytes += payload->size();
        return share(std::move(*payload), bp.contentOrder);
    }
    if (bp.isHole()) return share(std::vector<uint8_t>(bp.lsize, 0), bp.contentOrder);   // S07 §4.6
    if (bp.crypt == format::CryptVariant::Encrypted)
        return makeError(UZFS_ENOTSUP, "encrypted blocks are not readable yet (M13)");

    VerifiedRead reader(source, stats, trust);
    auto phys = reader.physical(bp, 0);
    if (!phys) return phys.error();

    std::vector<uint8_t> logical;
    if (bp.compression == uint8_t(codec::CompressAlgo::Off)) {
        if (bp.psize != bp.lsize) return makeError(UZFS_ECORRUPT, "uncompressed block with psize != lsize");
        logical = std::move(*phys);   // no copy
    } else {
        if (physical) *physical = *phys;
        logical.resize(bp.lsize);
        auto r = codec::decompress(bp.compression, *phys, logical);
        if (!r) {
            int code = r.error().code == UZFS_ENOTSUP ? UZFS_ENOTSUP : UZFS_ECORRUPT;
            return makeError(code, "decompress: " + r.error().message + " [" + bp.describe() + "]");
        }
    }
    ++stats.blocks;
    stats.bytes += logical.size();
    return share(std::move(logical), bp.contentOrder);
}

namespace {

// The pool's top-level vdevs as a DvaSource.
class PoolDvaSource final : public DvaSource {
public:
    explicit PoolDvaSource(pool::PoolReader& pool) : m_pool(pool) {}

    TopLevelInfo topLevel(uint32_t id) override {
        TopLevelInfo info;
        vdev::Vdev* v = m_pool.topLevel(id);
        if (!v) return info;
        info.exists = true;
        info.hole = v->kind() == vdev::VdevKind::Hole;
        info.sizeKnown = v->kind() != vdev::VdevKind::Missing && v->asize() > 0;
        info.ashift = v->ashift();
        info.asize = v->asize();
        info.nparity = v->kind() == vdev::VdevKind::Raidz ? v->nparity() : 0;
        return info;
    }

    Result<void> readDva(const Dva& dva, std::span<uint8_t> out, int variant) override {
        vdev::Vdev* v = m_pool.topLevel(dva.vdev);
        if (!v) return makeError(UZFS_ENOENT, "no such top-level vdev");
        return v->readDva(dva, out, variant);
    }

private:
    pool::PoolReader& m_pool;
};

} // namespace

std::unique_ptr<DvaSource> makePoolDvaSource(pool::PoolReader& pool) { return std::make_unique<PoolDvaSource>(pool); }

BlockReader::BlockReader(pool::PoolReader& pool)
    : m_pool(&pool), m_ownSource(makePoolDvaSource(pool)), m_source(m_ownSource.get()) {}

BlockReader::BlockReader(DvaSource& source) : m_source(&source) {}
BlockReader::~BlockReader() = default;

void BlockReader::enableCache(uint64_t poolGuid, const std::string& poolName) {
    if (!m_cache) m_cache = std::make_unique<cache::Domain>(*m_source, poolGuid, poolName);
}

void BlockReader::noteRead(uint64_t objset, uint64_t object, uint64_t first, uint64_t n, uint64_t blockSize,
                           uint64_t maxBlockId, bool metadataObject, const cache::CacheHints& hints,
                           const std::function<Result<format::BlockPointer>(uint64_t)>& bpOf) {
    if (m_cache) m_cache->noteRead(objset, object, first, n, blockSize, maxBlockId, metadataObject, hints, bpOf);
}

Result<BlockData> BlockReader::read(const format::BlockPointer& bp, const cache::CacheHints& hints) {
    if (!m_cache) return readDisk(bp, nullptr);
    return m_cache->read(bp, hints, false, [&](std::vector<uint8_t>* physical) { return readDisk(bp, physical); });
}

Result<BlockData> BlockReader::readDisk(const format::BlockPointer& bp, std::vector<uint8_t>* physical) {
    if (!m_damage) return readVerifiedBlock(*m_source, bp, m_stats, m_trust, physical);
    const uint64_t checksumErrors = m_stats.checksumErrors, ioErrors = m_stats.ioErrors;
    auto r = readVerifiedBlock(*m_source, bp, m_stats, m_trust, physical);
    const bool checksumSeen = m_stats.checksumErrors != checksumErrors;
    if (checksumSeen || m_stats.ioErrors != ioErrors ||
        (!r && (r.error().code == UZFS_ECKSUM || r.error().code == UZFS_EIO)))
        m_damage(bp, r.ok(), checksumSeen);
    return r;
}

} // namespace userzfs::dmu
