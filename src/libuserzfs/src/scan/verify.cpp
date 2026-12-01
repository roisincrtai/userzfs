// verify.cpp — see verify.h (S22 §5.5, §5.6; raidz layout and parity S21;
// gang blocks S07 §4.8, S02 §6.4).

#include "verify.h"

#include "../codec/checksum.h"
#include "../codec/compress.h"
#include "../format/objtype.h"
#include "../vdev/raidz.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace userzfs::scan {

using format::BlockPointer;
using format::Dva;

namespace {

using Checker = std::function<bool(std::span<const uint8_t>)>;

constexpr uint64_t kClassicGangHeader = 512;   // S07 §2.8
constexpr int kMaxGangDepth = 16;

uint64_t roundUp(uint64_t v, uint32_t shift) {
    const uint64_t unit = uint64_t(1) << shift;
    return (v + unit - 1) / unit * unit;
}

struct CopyResult {
    bool good = false;
    std::vector<uint8_t> data;         // the copy's sectors (psize rounded up)
    std::vector<RepairWrite> repairs;  // writes that fix children of this copy
};

void leavesUnder(vdev::Vdev& v, std::vector<vdev::Vdev*>& out) {
    if (v.isLeaf()) {
        out.push_back(&v);
        return;
    }
    if (v.kind() == vdev::VdevKind::Mirror)
        for (const auto& c : v.children()) leavesUnder(*c, out);
}

uint64_t openLeaves(vdev::Vdev& v) {
    std::vector<vdev::Vdev*> leaves;
    leavesUnder(v, leaves);
    return uint64_t(std::count_if(leaves.begin(), leaves.end(), [](vdev::Vdev* l) { return l->state().open; }));
}

void count(VerifyContext& ctx, vdev::Vdev& v, ErrorKind k, uint64_t offset, uint64_t size) {
    if (ctx.countError) ctx.countError(v.guid(), v.state().path, k, offset, size);
}

// A leaf, or a mirror-like vertex (mirror, replacing, spare): every child
// holds the whole copy (S22 §5.5.3).
CopyResult verifyMirrorish(VerifyContext& ctx, vdev::Vdev& v, uint64_t offset, uint64_t size, const Checker& ok) {
    CopyResult out;
    if (v.isLeaf()) {
        if (!v.state().open) return out;   // not opened: skipped (S22 §5.5.3)
        out.data.resize(size);
        if (auto r = v.readLeaf(offset, out.data); !r) {
            count(ctx, v, ErrorKind::Read, offset, size);
            return out;
        }
        if (!ok(out.data)) {
            count(ctx, v, ErrorKind::Checksum, offset, size);
            return out;
        }
        out.good = true;
        return out;
    }
    if (v.kind() != vdev::VdevKind::Mirror) return out;
    std::vector<CopyResult> kids;
    int good = -1;
    for (size_t i = 0; i < v.children().size(); ++i) {
        kids.push_back(verifyMirrorish(ctx, *v.children()[i], offset, size, ok));
        if (kids.back().good && good < 0) good = int(i);
    }
    if (good < 0) return out;
    out.good = true;
    out.data = kids[size_t(good)].data;
    for (size_t i = 0; i < kids.size(); ++i) {
        vdev::Vdev& child = *v.children()[i];
        if (kids[i].good) {
            for (auto& w : kids[i].repairs) out.repairs.push_back(std::move(w));
            continue;
        }
        const uint64_t leaves = openLeaves(child);
        if (leaves == 0) continue;   // cannot be written (rule 2)
        RepairWrite w;
        w.target = &child;
        w.offset = offset;
        w.data = out.data;
        w.bytes = size * leaves;
        w.guid = child.guid();
        out.repairs.push_back(std::move(w));
    }
    return out;
}

// k-element subsets of [0, n) in lexicographic order; stops when fn returns true.
bool forEachSubset(uint32_t n, uint32_t k, const std::function<bool(const std::vector<uint32_t>&)>& fn) {
    if (k == 0 || k > n) return false;
    std::vector<uint32_t> s(k);
    for (uint32_t i = 0; i < k; ++i) s[i] = i;
    for (;;) {
        if (fn(s)) return true;
        int i = int(k) - 1;
        while (i >= 0 && s[size_t(i)] == n - k + uint32_t(i)) --i;
        if (i < 0) return false;
        ++s[size_t(i)];
        for (uint32_t j = uint32_t(i) + 1; j < k; ++j) s[j] = s[j - 1] + 1;
    }
}

// raidz (S22 §5.5.4): every column with non-zero size, data and parity, from
// every source; reconstruction when needed; parity regenerated and compared.
CopyResult verifyRaidz(VerifyContext& ctx, vdev::Vdev& v, uint64_t offset, uint64_t size, const Checker& ok) {
    CopyResult out;
    auto mapped = vdev::raidzMapBlock(uint32_t(v.children().size()), v.nparity(), v.ashift(), offset, size);
    if (!mapped) return out;
    const vdev::RaidzMap& map = *mapped;
    const uint32_t p = map.parity;
    const uint32_t acols = uint32_t(map.columns.size());

    struct Source {
        vdev::Vdev* leaf = nullptr;
        bool ok = false;
        std::vector<uint8_t> bytes;
    };
    std::vector<std::vector<Source>> sources(acols);
    std::vector<std::vector<uint8_t>> cols(acols);
    std::vector<bool> readOk(acols, false);
    for (uint32_t c = 0; c < acols; ++c) {
        const vdev::RaidzColumn& col = map.columns[c];
        std::vector<vdev::Vdev*> leaves;
        leavesUnder(*v.children()[col.child], leaves);
        for (vdev::Vdev* leaf : leaves) {
            Source s;
            s.leaf = leaf;
            if (leaf->state().open) {
                s.bytes.resize(col.size);
                s.ok = bool(leaf->readLeaf(col.offset, s.bytes));
                if (s.ok && !readOk[c]) {
                    cols[c] = s.bytes;
                    readOk[c] = true;
                }
            }
            sources[c].push_back(std::move(s));
        }
        if (!readOk[c]) cols[c].assign(col.size, 0);
    }

    auto dataOf = [&](const std::vector<std::vector<uint8_t>>& cs) {
        std::vector<uint8_t> d;
        d.reserve(map.dataBytes());
        for (uint32_t c = p; c < acols; ++c) d.insert(d.end(), cs[c].begin(), cs[c].end());
        d.resize(size, 0);
        return d;
    };

    std::vector<uint32_t> forced;
    for (uint32_t c = 0; c < acols; ++c)
        if (!readOk[c]) forced.push_back(c);
    const bool dataReadable = std::none_of(forced.begin(), forced.end(), [&](uint32_t c) { return c >= p; });

    std::vector<std::vector<uint8_t>> fixed;
    bool good = false;
    if (dataReadable && ok(dataOf(cols))) {
        good = true;
        fixed = cols;
    } else if (forced.size() <= p) {
        // S21 §7.7: sets of up to p columns treated as damaged, smallest first.
        for (uint32_t k = std::max<uint32_t>(1, uint32_t(forced.size())); k <= p && !good; ++k) {
            forEachSubset(acols, k, [&](const std::vector<uint32_t>& set) {
                if (!std::includes(set.begin(), set.end(), forced.begin(), forced.end())) return false;
                std::vector<uint32_t> rebuild;
                for (uint32_t c : set)
                    if (c >= p) rebuild.push_back(c);
                if (rebuild.empty()) return false;
                std::vector<bool> usable(acols, true);
                for (uint32_t c : set) usable[c] = false;
                auto work = cols;
                if (!vdev::raidzRebuild(p, work, usable, rebuild)) return false;
                if (!ok(dataOf(work))) return false;
                fixed = std::move(work);
                good = true;
                return true;
            });
        }
    }
    if (!good) {
        for (uint32_t c = 0; c < acols; ++c)
            for (auto& s : sources[c])
                if (s.leaf->state().open && !s.ok) count(ctx, *s.leaf, ErrorKind::Read, map.columns[c].offset, map.columns[c].size);
        return out;
    }

    // Step 4: parity regenerated from the verified data; every column that
    // differs from its correct contents (or could not be read) is damaged.
    auto expected = fixed;
    vdev::raidzComputeParity(p, expected, map.columns[0].size);
    for (uint32_t c = 0; c < acols; ++c) {
        const vdev::RaidzColumn& col = map.columns[c];
        expected[c].resize(col.size, 0);
        for (auto& s : sources[c]) {
            if (!s.leaf->state().open) continue;
            if (s.ok && s.bytes == expected[c]) continue;
            count(ctx, *s.leaf, s.ok ? ErrorKind::Checksum : ErrorKind::Read, col.offset, col.size);
            RepairWrite w;
            w.target = s.leaf;
            w.offset = col.offset;
            w.data = expected[c];
            w.bytes = col.size;
            w.guid = s.leaf->guid();
            out.repairs.push_back(std::move(w));
        }
    }
    out.good = true;
    out.data = dataOf(fixed);
    return out;
}

// One DVA's copy on its top-level vdev.
CopyResult verifyCopy(VerifyContext& ctx, vdev::Vdev& top, const Dva& dva, uint64_t psize, const Checker& ok) {
    const uint64_t size = roundUp(psize, top.ashift());
    // S05 §2.3 rule 1: the copy lies inside the vdev's DVA space.
    if (top.asize() && (dva.offset > top.asize() || top.allocatedSize(size) > top.asize() - dva.offset)) return {};
    if (top.kind() == vdev::VdevKind::Raidz) return verifyRaidz(ctx, top, dva.offset, size, ok);
    return verifyMirrorish(ctx, top, dva.offset, size, ok);
}

vdev::Vdev* topOf(VerifyContext& ctx, uint32_t id) {
    const auto& c = ctx.root->children();
    if (id >= c.size() || !c[id]->isConcrete()) return nullptr;
    return c[id].get();
}

uint64_t copyBytes(vdev::Vdev& top, uint64_t psize) {
    if (top.kind() == vdev::VdevKind::Raidz) return top.allocatedSize(psize);
    return roundUp(psize, top.ashift()) * std::max<uint64_t>(1, openLeaves(top));
}

// Rule 4: a failed DVA copy rewritten from the good contents.
void addCopyRepair(std::vector<RepairWrite>& repairs, vdev::Vdev& top, const Dva& dva, std::span<const uint8_t> good,
                   uint64_t psize) {
    if (openLeaves(top) == 0 && top.kind() != vdev::VdevKind::Raidz) return;
    RepairWrite w;
    w.target = &top;
    w.viaDva = true;
    w.dva = dva;
    w.data.assign(good.begin(), good.end());
    w.bytes = copyBytes(top, psize);
    w.guid = top.guid();
    repairs.push_back(std::move(w));
}

BlockOutcome verifyGang(VerifyContext& ctx, const BlockPointer& bp, bool wantLogical, int depth);

BlockOutcome verifyAt(VerifyContext& ctx, const BlockPointer& bp, bool wantLogical, int depth) {
    BlockOutcome out;
    if (bp.isHole() || bp.embedded) {
        out.good = true;
        if (wantLogical && ctx.reader)
            if (auto r = ctx.reader->read(bp)) out.logical = *r->bytes;
        return out;
    }
    if (bp.isGang()) return verifyGang(ctx, bp, wantLogical, depth);
    const uint64_t psize = bp.psize;
    Checker ok = [&](std::span<const uint8_t> d) { return d.size() >= psize && checksumMatches(bp, d.subspan(0, psize)); };
    std::vector<RepairWrite> repairs;
    std::vector<std::pair<vdev::Vdev*, Dva>> bad;
    std::vector<uint8_t> good;
    bool anyGood = false;
    for (int d = 0; d < bp.dvaSlots(); ++d) {
        const Dva& dva = bp.dva[size_t(d)];
        if (dva.asize == 0) continue;
        vdev::Vdev* top = topOf(ctx, dva.vdev);
        if (!top) continue;   // a vdev that cannot be opened (S22 §5.5.1)
        CopyResult cr = verifyCopy(ctx, *top, dva, psize, ok);
        if (cr.good) {
            for (auto& w : cr.repairs) repairs.push_back(std::move(w));
            if (!anyGood) {
                good.assign(cr.data.begin(), cr.data.begin() + std::ptrdiff_t(psize));
                anyGood = true;
            }
        } else {
            bad.emplace_back(top, dva);
            count(ctx, *top, ErrorKind::Checksum, dva.offset, psize);
        }
    }
    if (!anyGood) return out;   // unrecoverable: nothing is written (S22 §5.6)
    for (const auto& [top, dva] : bad) addCopyRepair(repairs, *top, dva, good, psize);
    if (ctx.repair && !repairs.empty() && ctx.applyRepairs && !ctx.applyRepairs(repairs)) ctx.holdLost = true;
    out.good = true;
    if (wantLogical) {
        if (bp.compression == uint8_t(codec::CompressAlgo::Off)) {
            out.logical = std::move(good);
            if (out.logical.size() != bp.lsize) out.good = false;
        } else {
            out.logical.resize(bp.lsize);
            if (!codec::decompress(bp.compression, good, out.logical)) out.good = false;
        }
    }
    return out;
}

// S22 §5.5.5: the header at every DVA, every member as a block, then the
// reassembled data against the leader's checksum.
BlockOutcome verifyGang(VerifyContext& ctx, const BlockPointer& bp, bool wantLogical, int depth) {
    BlockOutcome out;
    if (depth > kMaxGangDepth || bp.crypt != format::CryptVariant::None) return out;
    uint64_t dynamic = std::numeric_limits<uint64_t>::max();
    for (int d = 0; d < bp.dvaSlots(); ++d) {
        if (bp.dva[size_t(d)].asize == 0) continue;
        if (vdev::Vdev* top = topOf(ctx, bp.dva[size_t(d)].vdev)) dynamic = std::min<uint64_t>(dynamic, uint64_t(1) << top->ashift());
    }
    std::vector<uint64_t> sizes;
    if (dynamic != std::numeric_limits<uint64_t>::max() && dynamic > kClassicGangHeader) sizes.push_back(dynamic);
    sizes.push_back(kClassicGangHeader);
    const codec::Cksum verifier = codec::gangVerifier(bp.dva[0].vdev, bp.dva[0].offset, bp.effectivePhysicalBirth());
    size_t chosen = 0;
    Checker ok = [&](std::span<const uint8_t> d) {
        for (uint64_t s : sizes)
            if (s <= d.size() && codec::embeddedChecksumVerify(codec::EmbeddedKind::GangHeader, d.subspan(0, s), verifier)) {
                chosen = size_t(s);
                return true;
            }
        return false;
    };
    std::vector<RepairWrite> repairs;
    std::vector<std::pair<vdev::Vdev*, Dva>> bad;
    std::vector<uint8_t> header;
    size_t headerSize = 0;
    for (int d = 0; d < bp.dvaSlots(); ++d) {
        Dva hdva = bp.dva[size_t(d)];
        if (hdva.asize == 0) continue;
        hdva.gang = false;   // the header is read like any other allocation
        vdev::Vdev* top = topOf(ctx, hdva.vdev);
        if (!top) continue;
        CopyResult cr = verifyCopy(ctx, *top, hdva, sizes.front(), ok);
        if (cr.good) {
            for (auto& w : cr.repairs) repairs.push_back(std::move(w));
            if (header.empty()) {
                header = cr.data;
                headerSize = chosen;
            }
        } else {
            bad.emplace_back(top, hdva);
            count(ctx, *top, ErrorKind::Checksum, hdva.offset, sizes.front());
        }
    }
    if (header.empty()) return out;
    // Rule 5: all header copies are byte-identical.
    for (const auto& [top, dva] : bad) addCopyRepair(repairs, *top, dva, header, sizes.front());
    if (ctx.repair && !repairs.empty() && ctx.applyRepairs && !ctx.applyRepairs(repairs)) ctx.holdLost = true;

    bool allGood = true;
    const size_t members = (headerSize - codec::kEmbeddedRecordSize) / format::kBlockPointerSize;
    for (size_t i = 0; i < members; ++i) {
        auto m = format::decodeBlockPointer(std::span<const uint8_t, format::kBlockPointerSize>(
                                                header.data() + i * format::kBlockPointerSize, format::kBlockPointerSize),
                                            bp.contentOrder);
        if (!m || m->embedded) {
            allGood = false;
            continue;
        }
        if (m->isHole()) continue;
        if (!verifyAt(ctx, *m, false, depth + 1).good) allGood = false;
    }
    if (!allGood || !ctx.reader) return out;
    auto assembled = ctx.reader->read(bp);
    if (!assembled) return out;
    out.good = true;
    if (wantLogical) out.logical = *assembled->bytes;
    return out;
}

} // namespace

bool checksumMatches(const BlockPointer& bp, std::span<const uint8_t> data) {
    const auto algo = codec::ChecksumAlgo(bp.checksum);
    switch (algo) {
    case codec::ChecksumAlgo::Off:
    case codec::ChecksumAlgo::NoParity:
    case codec::ChecksumAlgo::Label:
    case codec::ChecksumAlgo::GangHeader:
    case codec::ChecksumAlgo::Zilog:
    case codec::ChecksumAlgo::Zilog2:
        return true;   // nothing to compare against here (S02 §3)
    default:
        break;
    }
    auto sum = codec::computeChecksum(algo, data, bp.contentOrder);
    if (!sum) return true;   // an algorithm not computed here: cannot be judged
    if (bp.crypt != format::CryptVariant::None && bp.type != format::objtype::kObjset)
        return codec::cryptChecksumEqual(codec::foldForCrypt(*sum, algo), bp.cksum);
    return *sum == bp.cksum;
}

BlockOutcome verifyBlock(VerifyContext& ctx, const BlockPointer& bp, bool wantLogical) {
    return verifyAt(ctx, bp, wantLogical, 0);
}

} // namespace userzfs::scan
