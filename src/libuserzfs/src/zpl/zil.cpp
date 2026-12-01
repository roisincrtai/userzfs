// zil.cpp — intent logs (S17): header, chain walk (§4), inspection, and the
// replay of filesystem records (§5.5.1).
#include "zil.h"

#include "fs_internal.h"

#include "../codec/byteorder.h"
#include "../codec/checksum.h"

#include <algorithm>
#include <cstring>

namespace userzfs::zpl {

using codec::load16;
using codec::load32;
using codec::load64;

// --- header -------------------------------------------------------------------

Result<ZilHeader> ZilHeader::decode(std::span<const uint8_t> raw, ByteOrder order) {
    if (raw.size() < 192) return makeError(UZFS_EINVAL, "intent-log header shorter than 192 bytes");
    ZilHeader h;
    h.allZero = std::all_of(raw.begin(), raw.begin() + 192, [](uint8_t b) { return b == 0; });
    h.claimTxg = load64(raw.data(), order);
    h.replaySeq = load64(raw.data() + 8, order);
    auto bp = format::decodeBlockPointer(std::span<const uint8_t, format::kBlockPointerSize>(raw.data() + 16, format::kBlockPointerSize), order);
    if (!bp) return bp.error();
    h.log = *bp;
    h.claimBlockSeq = load64(raw.data() + 144, order);
    h.flags = load64(raw.data() + 152, order);
    h.claimRecordSeq = load64(raw.data() + 160, order);
    return h;
}

Result<std::vector<uint8_t>> ZilHeader::encode(ByteOrder order) const {
    std::vector<uint8_t> out(192, 0);
    codec::store64(out.data(), claimTxg, order);
    codec::store64(out.data() + 8, replaySeq, order);
    if (!log.isHole() || log.logicalBirth || log.cksum.w[0] || log.cksum.w[3]) {
        auto raw = format::encodeBlockPointer(log, order);
        if (!raw) return raw.error();
        std::memcpy(out.data() + 16, raw->data(), format::kBlockPointerSize);
    }
    codec::store64(out.data() + 144, claimBlockSeq, order);
    codec::store64(out.data() + 152, flags, order);
    codec::store64(out.data() + 160, claimRecordSeq, order);
    return out;
}

bool tx::outOfOrder(uint64_t t) {
    return t == kWrite || t == kTruncate || t == kSetattr || t == kAclV0 || t == kAcl || t == kWrite2 || t == kSetSaXattr ||
           t == kCloneRange;
}

uint64_t ZilRecord::u64(size_t off) const { return off + 8 <= bytes.size() ? load64(bytes.data() + off, order) : 0; }

// --- the walk (§4) ----------------------------------------------------------------

Result<WalkResult> walkIntentLog(const RawBlockReader& read, const ZilHeader& h, bool bounded,
                                 const std::function<bool(const format::BlockPointer&, uint64_t)>& visitBlock,
                                 const std::function<bool(const ZilRecord&)>& visitRecord) {
    WalkResult w;
    const bool claimed = bounded && h.claimTxg != 0;
    const uint64_t B = claimed ? h.claimBlockSeq : ~uint64_t(0);
    const uint64_t R = claimed && (h.flags & ZilHeader::kClaimRecordSeqValid) ? h.claimRecordSeq : ~uint64_t(0);
    format::BlockPointer bp = h.log;
    for (int guard = 0; guard < 1000000 && !bp.isHole(); ++guard) {
        const uint64_t s = bp.cksum.w[3];
        if (s > B) break;
        ++w.blocksVisited;
        if (!visitBlock(bp, s)) break;
        w.lastBlockSeq = s;
        if (w.lastRecordSeq == R && w.lastBlockSeq == B) break;
        // §4.2 validation.
        const uint8_t algo = uint8_t(bp.checksum);
        if ((algo != 9 && algo != 5) || bp.lsize < 4096 || bp.lsize % 4096) break;
        auto raw = read(bp);
        if (!raw || raw->size() != bp.lsize) break;
        ByteOrder bo = ByteOrder::Little;
        const auto kind = algo == 9 ? codec::EmbeddedKind::Zilog2 : codec::EmbeddedKind::Zilog;
        if (!codec::embeddedChecksumVerify(kind, *raw, bp.cksum, &bo)) break;
        const size_t L = raw->size();
        size_t start, end, nextOff;
        if (algo == 9) {
            const uint64_t nused = load64(raw->data() + 136, bo);
            if (nused < 184 || nused > L) break;
            start = 184, end = size_t(nused), nextOff = 8;
        } else {
            const uint64_t nused = load64(raw->data() + L - 48, bo);
            if (nused > L - 184) break;
            start = 0, end = size_t(nused), nextOff = L - 176;
        }
        auto next = format::decodeBlockPointer(std::span<const uint8_t, format::kBlockPointerSize>(raw->data() + nextOff, format::kBlockPointerSize), bo);
        if (!next) break;
        const auto& v = bp.cksum;
        if (next->cksum.w[0] != v.w[0] || next->cksum.w[1] != v.w[1] || next->cksum.w[2] != v.w[2] || next->cksum.w[3] != v.w[3] + 1)
            break;
        // §4.3 record walk.
        bool stop = false;
        for (size_t p = start; p < end;) {
            if (end - p < 32) {
                w.recordError = true;
                stop = true;
                break;
            }
            const uint64_t reclen = load64(raw->data() + p + 8, bo);
            if (reclen < 32 || reclen > end - p) {
                w.recordError = true;
                stop = true;
                break;
            }
            ZilRecord r;
            const uint64_t tt = load64(raw->data() + p, bo);
            r.type = tt & ~tx::kCaseInsensitive;
            r.caseInsensitive = (tt & tx::kCaseInsensitive) != 0;
            r.txg = load64(raw->data() + p + 16, bo);
            r.seq = load64(raw->data() + p + 24, bo);
            r.bytes = std::span<const uint8_t>(raw->data() + p, size_t(reclen));
            r.order = bo;
            if (r.seq > R) {
                stop = true;
                break;
            }
            ++w.recordsVisited;
            if (!visitRecord(r)) {
                stop = true;
                break;
            }
            w.lastRecordSeq = r.seq;
            p += size_t(reclen);
        }
        if (stop) break;
        bp = *next;
    }
    return w;
}

Result<IntentLogState> inspectIntentLog(const RawBlockReader& readRaw, std::span<const uint8_t> header, ByteOrder order,
                                        uint64_t lastSyncedTxg) {
    IntentLogState st;
    auto h = ZilHeader::decode(header, order);
    if (!h) return h.error();
    if (h->allZero) return st;
    st.empty = false;
    st.claimed = h->claimTxg != 0;
    st.replayNeeded = (h->flags & ZilHeader::kReplayNeeded) != 0;
    if (!h->hasChain()) return st;
    auto w = walkIntentLog(readRaw, *h, true, [](const format::BlockPointer&, uint64_t) { return true; },
                           [&](const ZilRecord& r) {
                               if (st.claimed ? r.txg >= h->claimTxg : r.txg > lastSyncedTxg) ++st.records;
                               return true;
                           });
    if (!w) return w.error();
    st.blocks = w->blocksVisited;
    if (st.records) st.detail = std::to_string(st.records) + " uncommitted record(s) in " + std::to_string(st.blocks) + " log block(s)";
    return st;
}

// --- replay of filesystem records (§5.5.1) ------------------------------------------

namespace {

constexpr size_t kXattrSectionSize = 72;   // §2.13 with m = 3

std::string cstr(std::span<const uint8_t> b, size_t& off) {
    size_t e = off;
    while (e < b.size() && b[e] != 0) ++e;
    std::string s(reinterpret_cast<const char*>(b.data() + off), e - off);
    off = e < b.size() ? e + 1 : e;
    return s;
}

Timespec timeAt(const ZilRecord& r, size_t off) { return {int64_t(r.u64(off)), uint32_t(r.u64(off + 8))}; }

struct Masks {
    uint64_t mode, uid, gid, size, atime, mtime, ctime, xvattr;
};
Masks masksFor(SetattrConvention c) {   // §3.3
    if (c == SetattrConvention::Bsd) return {0x2, 0x4, 0x8, 0x80, 0x100, 0x200, 0x400, 0x10000};
    return {0x1, 0x2, 0x4, 0x8, 0x10, 0x20, 0x40, 0x80000000};
}

// The xattr section (§2.13): ZPL flag changes, creation time, project id.
struct XattrSection {
    uint64_t setMask = 0, values = 0;   // ZPL_FLAGS bits requested, and their new values
    std::optional<Timespec> crtime;
    std::optional<uint64_t> projid;
};
Result<XattrSection> parseXattrSection(const ZilRecord& r, size_t off) {
    if (off + kXattrSectionSize > r.bytes.size()) return makeError(UZFS_ECORRUPT, "intent log: xattr section past the record");
    if (load32(r.bytes.data() + off, r.order) != 3) return makeError(UZFS_ENOTSUP, "intent log: xattr section map size other than 3");
    const uint32_t req = load32(r.bytes.data() + off + 4, r.order);
    uint64_t vals = r.u64(off + 16);
    XattrSection x;
    struct Bit { uint32_t log; uint64_t zpl; };
    static const Bit bits[] = {{0x2, zflag::kArchive}, {0x4, zflag::kSystem}, {0x8, zflag::kReadonly}, {0x10, zflag::kHidden},
                               {0x20, zflag::kNounlink}, {0x40, zflag::kImmutable}, {0x80, zflag::kAppendonly},
                               {0x100, zflag::kNodump}, {0x200, zflag::kOpaque}, {0x400, zflag::kAvQuarantined},
                               {0x800, zflag::kAvModified}, {0x2000, zflag::kReparse}, {0x8000, zflag::kOffline},
                               {0x10000, zflag::kSparse}, {0x20000, zflag::kProjinherit}};
    for (const Bit& b : bits) {
        if (!(req & b.log)) continue;
        x.setMask |= b.zpl;
        // Writer quirk (§2.13): the opaque value is recorded in the append-only bit.
        const uint64_t src = b.log == 0x200 ? 0x80 : b.log;
        if (vals & src) x.values |= b.zpl;
    }
    if (req & 0x1) x.crtime = Timespec{int64_t(r.u64(off + 24)), uint32_t(r.u64(off + 32))};
    if (req & 0x40000) x.projid = load64(r.bytes.data() + off + 40, ByteOrder::Little) ;
    if ((req & 0x40000) && r.order != ByteOrder::Little) x.projid = load64(r.bytes.data() + off + 40, r.order);
    return x;
}

Result<void> applyXattrSection(Filesystem& fs, uint64_t obj, const XattrSection& x) {
    if (!x.setMask && !x.crtime && !x.projid) return {};
    auto a = fs.getattr(obj);
    if (!a) return a.error();
    SetAttr s;
    if (x.setMask) s.flags = ((a->flags & zflag::kSettable) & ~x.setMask) | (x.values & x.setMask);
    if (x.crtime) s.crtime = *x.crtime;
    if (x.projid) s.projid = *x.projid;
    return fs.setattr(obj, s);
}

// Log FUIDs (§2.12): index i of the record's domain list, mapped to the
// filesystem's FUID table.
Result<uint64_t> mapId(Filesystem& fs, uint64_t id, const std::vector<std::string>& domains) {
    const uint64_t idx = id >> 32;
    if (idx == 0) return id;
    if (idx > domains.size()) return makeError(UZFS_ECORRUPT, "intent log: log FUID without its domain string");
    auto t = fs.fuidIndex(domains[idx - 1], true);
    if (!t) return t.error();
    return (uint64_t(*t) << 32) | (id & 0xFFFFFFFF);
}

size_t domainCount(uint64_t uid, uint64_t gid) {   // §2.12
    const uint64_t iu = uid >> 32, ig = gid >> 32;
    return (iu ? 1 : 0) + (ig && ig != iu ? 1 : 0);
}

std::vector<std::string> readDomains(std::span<const uint8_t> b, size_t& off, size_t n) {
    std::vector<std::string> d;
    for (size_t i = 0; i < n; ++i) d.push_back(cstr(b, off));
    return d;
}

// Interface-format ACEs (S36 §2.2: 12 bytes, 44 for object ACEs).
Result<std::vector<Ace>> parseInterfaceAces(Filesystem& fs, const ZilRecord& r, size_t off, uint64_t count, uint64_t bytes,
                                            size_t fuidOff, uint64_t fuidCount, const std::vector<std::string>& domains) {
    std::vector<Ace> out;
    size_t p = off, fi = 0;
    for (uint64_t i = 0; i < count; ++i) {
        if (p + 12 > off + bytes || p + 12 > r.bytes.size()) return makeError(UZFS_ECORRUPT, "intent log: ACE past the ACL");
        Ace a;
        a.who = load32(r.bytes.data() + p, r.order);
        a.mask = load32(r.bytes.data() + p + 4, r.order);
        a.flags = load16(r.bytes.data() + p + 8, r.order);
        a.type = load16(r.bytes.data() + p + 10, r.order);
        size_t sz = 12;
        if (a.type >= 5 && a.type <= 8) {
            if (p + 44 > r.bytes.size()) return makeError(UZFS_ECORRUPT, "intent log: object ACE past the record");
            std::memcpy(a.objectType.data(), r.bytes.data() + p + 12, 16);
            std::memcpy(a.inheritedObjectType.data(), r.bytes.data() + p + 28, 16);
            sz = 44;
        }
        if (a.abstractKind()) a.who = 0;
        else if (a.who > 2147483647ull) {   // ephemeral: replaced in order by the log FUIDs
            if (fi >= fuidCount) return makeError(UZFS_ECORRUPT, "intent log: fewer log FUIDs than ephemeral ACEs");
            auto m = mapId(fs, r.u64(fuidOff + 8 * fi++), domains);
            if (!m) return m.error();
            a.who = *m;
        }
        out.push_back(a);
        p += sz;
    }
    return out;
}

bool exists(Filesystem& fs, uint64_t obj) { return bool(fs.getattr(obj)); }

} // namespace

Result<void> FsReplayer::supported(const ZilRecord& r, SetattrConvention conv) {
    if (r.type == 0 || r.type >= 25) return makeError(UZFS_ECORRUPT, "intent log: invalid record type " + std::to_string(r.type));
    if (r.type == tx::kRenameExchange || r.type == tx::kRenameWhiteout)
        return makeError(UZFS_ENOTSUP, "intent log: rename exchange/whiteout records are replayed only by Linux (S17 §5.5.1)");
    if (r.type == tx::kCloneRange) return makeError(UZFS_ENOTSUP, "intent log: clone-range records need block cloning (S26)");
    if (r.type == tx::kSetattr && conv == SetattrConvention::Unknown)
        return makeError(UZFS_ENOTSUP, "intent log: setattr record from a writer of unknown platform (S17 Q3)");
    return {};
}

Result<void> FsReplayer::applyWrite(uint64_t object, uint64_t offset, std::span<const uint8_t> data) {
    if (!exists(m_fs, object)) return {};   // out of order: the object is gone
    auto w = m_fs.write(object, offset, data);
    if (!w) return w.error();
    return {};
}

Result<void> FsReplayer::finish() {
    m_pending.reset();
    return {};
}

Result<void> FsReplayer::apply(const ZilRecord& r) {
    if (auto s = supported(r, m_conv); !s) return s;
    const auto& b = r.bytes;
    const NameMatch nm = r.caseInsensitive ? NameMatch::CaseInsensitive : NameMatch::Ordinary;
    if (tx::outOfOrder(r.type) && r.type != tx::kWrite) {
        if (!exists(m_fs, r.u64(32) & kMaxObjectMask)) return {};
    }
    if (r.type != tx::kWrite && m_pending) m_pending.reset();   // a split write left incomplete
    switch (r.type) {
    case tx::kCreate: case tx::kMkdir: case tx::kSymlink: case tx::kCreateAttr: case tx::kMkdirAttr:
    case tx::kCreateAcl: case tx::kMkdirAcl: case tx::kCreateAclAttr: case tx::kMkdirAclAttr: case tx::kMkxattr: {
        if (b.size() < 104) return makeError(UZFS_ECORRUPT, "intent log: short create record");
        const uint64_t dir = r.u64(32), objWord = r.u64(40);
        const uint64_t obj = objWord & kMaxObjectMask;
        const uint8_t slots = uint8_t((objWord >> 56) + 1);
        uint64_t mode = r.u64(48), uid = r.u64(56), gid = r.u64(64);
        const uint64_t gen = r.u64(72), rdev = r.u64(96);
        const Timespec crtime = timeAt(r, 80);
        size_t off = 104;
        std::optional<XattrSection> xs;
        std::vector<Ace> aces;
        uint64_t aclFlags = 0;
        bool haveAcl = false;
        std::vector<std::string> domains;
        std::string name, target;
        const bool aclType = r.type == tx::kCreateAcl || r.type == tx::kMkdirAcl || r.type == tx::kCreateAclAttr || r.type == tx::kMkdirAclAttr;
        if (aclType) {
            if (b.size() < 144) return makeError(UZFS_ECORRUPT, "intent log: short create-with-ACL record");
            const uint64_t aceCount = r.u64(104), domCount = r.u64(112), fuidCount = r.u64(120), aclBytes = r.u64(128);
            aclFlags = r.u64(136);
            off = 144;
            if (r.type == tx::kCreateAclAttr || r.type == tx::kMkdirAclAttr) {
                auto x = parseXattrSection(r, off);
                if (!x) return x.error();
                xs = *x;
                off += kXattrSectionSize;
            }
            const size_t aceOff = off;
            off += size_t((aclBytes + 7) / 8 * 8);
            const size_t fuidOff = off;
            off += size_t(8 * fuidCount);
            domains = readDomains(b, off, size_t(domCount));
            auto a = parseInterfaceAces(m_fs, r, aceOff, aceCount, aclBytes, fuidOff, fuidCount, domains);
            if (!a) return a.error();
            aces = std::move(*a);
            haveAcl = !aces.empty();
            name = cstr(b, off);
        } else {
            if (r.type == tx::kCreateAttr || r.type == tx::kMkdirAttr) {
                auto x = parseXattrSection(r, off);
                if (!x) return x.error();
                xs = *x;
                off += kXattrSectionSize;
            }
            if (r.type != tx::kSymlink) domains = readDomains(b, off, domainCount(uid, gid));
            name = cstr(b, off);
            if (r.type == tx::kSymlink) target = cstr(b, off);
        }
        auto u = mapId(m_fs, uid, domains);
        if (!u) return u.error();
        auto g = mapId(m_fs, gid, domains);
        if (!g) return g.error();
        uid = *u, gid = *g;
        if (r.type == tx::kMkxattr)
            return m_fs.replayMkxattr(dir, obj, slots, gen, mode, uid, gid, crtime);
        CreateArgs a;
        a.mode = mode;
        a.uid = uint32_t(uid);
        a.gid = uint32_t(gid);
        a.rdev = rdev;
        a.target = target;
        a.crtime = a.mtime = a.atime = a.ctime = crtime;
        a.forceObject = obj;
        a.forceSlots = slots;
        a.forceGen = gen;
        a.match = nm;
        if (haveAcl) {
            a.acl = &aces;
            a.aclWideFlags = ((aclFlags & 0x1) ? pflag::kAclAutoInherit : 0) | ((aclFlags & 0x2) ? pflag::kAclProtected : 0) |
                             ((aclFlags & 0x4) ? pflag::kAclDefaulted : 0);
        }
        auto c = m_fs.create(dir, name, a);
        if (!c) return c.error();
        if (xs) return applyXattrSection(m_fs, *c, *xs);
        return {};
    }
    case tx::kRemove: case tx::kRmdir: {
        size_t off = 40;
        const std::string name = cstr(b, off);
        return r.type == tx::kRemove ? m_fs.unlink(r.u64(32), name, nm) : m_fs.rmdir(r.u64(32), name, nm);
    }
    case tx::kLink: {
        size_t off = 48;
        return m_fs.link(r.u64(32), cstr(b, off), r.u64(40) & kMaxObjectMask);
    }
    case tx::kRename: {
        size_t off = 48;
        const std::string sn = cstr(b, off), tn = cstr(b, off);
        return m_fs.rename(r.u64(32), sn, r.u64(40), tn, 0, nm);
    }
    case tx::kWrite: {
        if (b.size() < 192) return makeError(UZFS_ECORRUPT, "intent log: short write record");
        const uint64_t obj = r.u64(32), offset = r.u64(40), length = r.u64(48), flags = r.u64(56);
        const bool more = (flags >> 63) & 1, continued = (flags >> 62) & 1;
        std::vector<uint8_t> data;
        if (b.size() == 192) {   // indirect (§5.2.6)
            auto bp = format::decodeBlockPointer(std::span<const uint8_t, format::kBlockPointerSize>(b.data() + 64, format::kBlockPointerSize), r.order);
            if (!bp) return bp.error();
            const uint64_t lsize = bp->isHole() ? 0 : bp->lsize;
            std::vector<uint8_t> block;
            if (!bp->isHole()) {
                auto blk = m_read(*bp);
                if (!blk) return blk.error();
                block.assign(blk->data(), blk->data() + blk->size());
            }
            if (!exists(m_fs, obj)) return {};
            if (m_wholeBlock && lsize) {
                auto a = m_fs.getattr(obj);
                if (!a) return a.error();
                const uint64_t start = offset / lsize * lsize;
                if (auto w = m_fs.write(obj, start, block); !w) return w.error();
                const uint64_t limit = std::max(a->size, offset + length);
                auto a2 = m_fs.getattr(obj);
                if (a2 && a2->size > limit) return m_fs.truncate(obj, limit);
                return {};
            }
            const uint64_t within = lsize ? offset % lsize : 0;
            if (lsize && within + length > lsize) return makeError(UZFS_ECORRUPT, "intent log: indirect write past its block");
            data.assign(length, 0);
            if (!block.empty()) std::memcpy(data.data(), block.data() + within, size_t(length));
            return applyWrite(obj, offset, data);
        }
        if (length > b.size() - 192) return makeError(UZFS_ECORRUPT, "intent log: embedded write longer than its record");
        data.assign(b.begin() + 192, b.begin() + 192 + length);
        // Split writes (§5.2.5, §5.5 step 3.4).
        if (continued) {
            const bool fits = m_pending && r.seq == m_pending->lastSeq + 1 && r.txg == m_pending->txg && obj == m_pending->object &&
                              offset == m_pending->offset + m_pending->data.size();
            if (!fits) {
                m_pending.reset();
                return {};   // the piece is dropped with the pending write
            }
            m_pending->data.insert(m_pending->data.end(), data.begin(), data.end());
            m_pending->lastSeq = r.seq;
            if (more) return {};
            Pending p = std::move(*m_pending);
            m_pending.reset();
            return applyWrite(p.object, p.offset, p.data);
        }
        m_pending.reset();
        if (more) {
            m_pending = Pending{r.txg, obj, offset, r.seq, std::move(data)};
            return {};
        }
        return applyWrite(obj, offset, data);
    }
    case tx::kTruncate: {
        const uint64_t obj = r.u64(32), offset = r.u64(40), length = r.u64(48);
        auto a = m_fs.getattr(obj);
        if (!a) return a.error();
        if (offset > a->size) return m_fs.truncate(obj, offset + length);
        if (length == 0) return m_fs.truncate(obj, offset);
        if (auto p = m_fs.punchHole(obj, offset, length); !p) return p;
        if (offset + length > a->size) return m_fs.truncate(obj, offset + length);
        return {};
    }
    case tx::kSetattr: {
        if (b.size() < 112) return makeError(UZFS_ECORRUPT, "intent log: short setattr record");
        const Masks m = masksFor(m_conv);
        const uint64_t obj = r.u64(32), mask = r.u64(40);
        size_t off = 112;
        std::optional<XattrSection> xs;
        if (mask & m.xvattr) {
            auto x = parseXattrSection(r, off);
            if (!x) return x.error();
            xs = *x;
            off += kXattrSectionSize;
        }
        const uint64_t uid = r.u64(56), gid = r.u64(64);
        auto domains = readDomains(b, off, domainCount((mask & m.uid) ? uid : 0, (mask & m.gid) ? gid : 0));
        SetAttr s;
        if (mask & m.mode) s.mode = r.u64(48) & 07777;
        if (mask & m.uid) {
            auto u = mapId(m_fs, uid, domains);
            if (!u) return u.error();
            s.uid = *u;
        }
        if (mask & m.gid) {
            auto g = mapId(m_fs, gid, domains);
            if (!g) return g.error();
            s.gid = *g;
        }
        if (mask & m.size) s.size = r.u64(72);
        if (mask & m.atime) s.atime = timeAt(r, 80);
        if (mask & m.mtime) s.mtime = timeAt(r, 96);
        if (auto q = m_fs.setattr(obj, s); !q) return q;
        if (xs) return applyXattrSection(m_fs, obj, *xs);
        return {};
    }
    case tx::kAclV0: {
        const uint64_t obj = r.u64(32), n = r.u64(40);
        if (48 + 12 * n > b.size()) return makeError(UZFS_ECORRUPT, "intent log: ACL past the record");
        auto aces = parseV0Aces(b.subspan(48, size_t(12 * n)), n, r.order);
        return m_fs.setAcl(obj, aces, uint64_t(0));
    }
    case tx::kAcl: {
        const uint64_t obj = r.u64(32), aceCount = r.u64(40), domCount = r.u64(48), fuidCount = r.u64(56), aclBytes = r.u64(64);
        const uint64_t aclFlags = r.u64(72);
        size_t off = 80 + size_t((aclBytes + 7) / 8 * 8);
        const size_t fuidOff = off;
        off += size_t(8 * fuidCount);
        auto domains = readDomains(b, off, size_t(domCount));
        auto aces = parseInterfaceAces(m_fs, r, 80, aceCount, aclBytes, fuidOff, fuidCount, domains);
        if (!aces) return aces.error();
        const uint64_t wide = ((aclFlags & 0x1) ? pflag::kAclAutoInherit : 0) | ((aclFlags & 0x2) ? pflag::kAclProtected : 0) |
                              ((aclFlags & 0x4) ? pflag::kAclDefaulted : 0);
        return m_fs.setAcl(obj, *aces, wide);
    }
    case tx::kWrite2: {
        const uint64_t obj = r.u64(32), offset = r.u64(40), length = r.u64(48);
        auto a = m_fs.getattr(obj);
        if (!a) return a.error();
        if (offset + length > a->size) return m_fs.truncate(obj, offset + length);
        return {};
    }
    case tx::kSetSaXattr: {
        const uint64_t obj = r.u64(32), size = r.u64(40);
        size_t off = 48;
        const std::string name = cstr(b, off);
        if (size == 0) {
            auto q = m_fs.removeXattr(obj, name);
            if (!q && q.error().code == UZFS_ENOENT) return {};
            return q;
        }
        if (off + size > b.size()) return makeError(UZFS_ECORRUPT, "intent log: SA xattr value past the record");
        return m_fs.setXattr(obj, name, b.subspan(off, size_t(size)));
    }
    default:
        return makeError(UZFS_ENOTSUP, "intent log: record type " + std::to_string(r.type) + " not replayed");
    }
}

} // namespace userzfs::zpl
