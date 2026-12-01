// rename_promote.cpp — zfs rename of filesystems and volumes (S18 §6.18),
// of snapshots (§6.19) and zfs promote (§6.16), plus the structural checks of
// the S18 §7 revision-4/5 invariants used by checkInvariants.
//
// Every operation checks all its preconditions before it changes anything
// and then makes all its changes in the open txg (one commit).  Directory
// accounting is computed on a private copy of the records (Cache) so that
// the space checks see the state after the release of the moved space.

#include "writable_pool.h"

#include "deadlist.h"
#include "../zap/zap.h"
#include "../zap/zap_writer.h"

#include <algorithm>
#include <cctype>
#include <set>

namespace userzfs::dsl {

namespace {

constexpr uint64_t kObjectDirectory = 1;          // S08 §3.3
constexpr uint64_t kInf = UINT64_MAX;
constexpr size_t kMaxName = 255;                  // S18 §4.1
constexpr size_t kMaxNesting = 50;                // S18 §6.18.1 (reference default)
constexpr uint64_t kDsFlagNoPromote = 0x2;        // S18 §3.3 bit 1
constexpr size_t kMaxChain = size_t(1) << 22;     // guard against cycles in corrupt pools

// A ZAP read through the MOS writer (dirty state included).
Result<zap::Zap> zapOn(write::ObjectWriter& os, uint64_t obj) {
    auto info = os.info(obj);
    if (!info) return info.error();
    uint32_t bs = info->dataBlockSize;
    ByteOrder order = os.order();
    zap::BlockFetcher fetch = [&os, obj, bs, order](uint64_t blockId) -> Result<dmu::BlockData> {
        auto buf = std::make_shared<std::vector<uint8_t>>(bs);
        auto r = os.read(obj, blockId * bs, *buf);
        if (!r) return r.error();
        dmu::BlockData d;
        d.bytes = buf;
        d.order = order;
        return d;
    };
    zap::ZapOpenOptions opts;
    opts.maxMicroBlock = zap::kMosMicroMaxBlock;
    return zap::Zap::open(std::move(fetch), bs, opts);
}

// Characters of a dataset name component or snapshot name (S18 §6.18.1).
bool validChars(const std::string& n) {
    for (char c : n)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.' || c == ':' || c == ' '))
            return false;
    return true;
}

bool validComponent(const std::string& n) { return !n.empty() && n != "." && n != ".." && validChars(n); }

size_t countOf(const std::string& s, char c) { return size_t(std::count(s.begin(), s.end(), c)); }

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t start = 0;
    while (true) {
        size_t p = s.find(sep, start);
        out.push_back(s.substr(start, p == std::string::npos ? std::string::npos : p - start));
        if (p == std::string::npos) break;
        start = p + 1;
    }
    return out;
}

std::string upperAscii(std::string s) {
    for (auto& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

int64_t maxDelta(uint64_t before, int64_t delta, uint64_t floor) {
    // max(before + delta, floor) − max(before, floor), in wrapping arithmetic (S16 §5.9.6)
    uint64_t after = before + static_cast<uint64_t>(delta);
    uint64_t a = std::max(after, floor), b = std::max(before, floor);
    return static_cast<int64_t>(a - b);
}

std::string joinNames(const std::vector<std::string>& v) {
    std::string out;
    for (const auto& s : v) out += (out.empty() ? "" : ", ") + s;
    return out;
}

} // namespace

// All the work of this file, with access to the pool's private state.  The
// caller holds the pool mutex.
struct RenamePromote {
    using Dataset = WritablePool::Dataset;
    WritablePool& p;
    std::map<uint64_t, DirRecord> cache;   // directory records being changed

    explicit RenamePromote(WritablePool& pool) : p(pool) {}

    // --- directory records on the private copy -----------------------------

    Result<DirRecord*> get(uint64_t obj) {
        auto it = cache.find(obj);
        if (it != cache.end()) return &it->second;
        auto d = p.dir(obj);
        if (!d) return d.error();
        return &cache.emplace(obj, *d).first->second;
    }

    Result<void> writeCache() {
        for (const auto& [obj, rec] : cache)
            if (auto r = p.putDir(obj, rec); !r) return r;
        return {};
    }

    // S16 §5.9.6: `obj` itself has changed by (delta, comp, uncomp) and its
    // used was e0 before; the change goes up to the root.
    Result<void> propagate(uint64_t obj, uint64_t e0, int64_t delta, int64_t comp, int64_t uncomp) {
        auto d = get(obj);
        if (!d) return d.error();
        uint64_t parent = (*d)->parent, reservation = (*d)->reservation;
        size_t guard = 0;
        while (parent) {
            if (++guard > kMaxChain) return makeError(UZFS_ECORRUPT, "directory parents form a cycle");
            const int64_t d2 = maxDelta(e0, delta, reservation);
            auto f = get(parent);
            if (!f) return f.error();
            DirRecord& fr = **f;
            const uint64_t f0 = fr.used;
            fr.used += static_cast<uint64_t>(d2);
            fr.compressed += static_cast<uint64_t>(comp);
            fr.uncompressed += static_cast<uint64_t>(uncomp);
            if (fr.flags & kDirFlagUsedBreakdown) {
                fr.breakdown[kUsedByChildren] += static_cast<uint64_t>(delta);
                fr.breakdown[kUsedByChildReserv] -= static_cast<uint64_t>(delta - d2);
            }
            e0 = f0;
            delta = d2;
            reservation = fr.reservation;
            parent = fr.parent;
        }
        return {};
    }

    // Adjusted pool size of S20 §6.10 without the slop: the reference lets
    // rename and promote use the pool's reserved slop space (S18 §6.16.2,
    // §6.18.1).
    uint64_t poolSize() {
        const uint64_t dn = p.m_space->normalClassSpace();
        const auto st = p.m_space->stats();
        const uint64_t deferred = st.size ? uint64_t(double(st.deferred) * double(dn) / double(st.size)) : 0;
        return dn > deferred ? dn - deferred : 0;
    }

    // A(d) of S20 §6.10 on the private copy (kInf = no limit).
    Result<uint64_t> available(uint64_t obj, size_t depth = 0) {
        if (depth > 4096) return makeError(UZFS_ECORRUPT, "directory parents form a cycle");
        auto dr = get(obj);
        if (!dr) return dr.error();
        const DirRecord d = **dr;
        uint64_t pa = kInf;
        if (d.parent) {
            auto a = available(d.parent, depth + 1);
            if (!a) return a.error();
            pa = *a;
        }
        uint64_t q = d.quota ? d.quota : kInf;
        if (obj == p.m_rootDir) q = std::min(q, poolSize());
        const uint64_t u = d.used;
        if (d.reservation > u && pa != kInf) {
            const uint64_t extra = d.reservation - u;
            pa = pa > kInf - extra ? kInf - 1 : pa + extra;
        }
        if (u > q) return uint64_t(0);
        return std::min(pa, q - u);
    }

    // --- names --------------------------------------------------------------

    // Looks up `name` in a snapshot map with the head's comparison (S18 §4.3):
    // the stored spelling and object, or UZFS_ENOENT.
    Result<std::pair<std::string, uint64_t>> snapLookup(uint64_t snapMap, const std::string& name, bool caseInsensitive) {
        auto z = zapOn(*p.m_mos, snapMap);
        if (!z) return z.error();
        auto e = caseInsensitive ? z->lookup(name, zap::MatchMode::Normalised) : z->lookup(name);
        if (!e) return e.error();
        return std::make_pair(e->name, e->values.empty() ? uint64_t(0) : e->values[0]);
    }

    Result<std::vector<std::pair<std::string, uint64_t>>> entries(uint64_t zapObj) {
        std::vector<std::pair<std::string, uint64_t>> out;
        if (!zapObj) return out;
        if (auto r = p.zapForEach(zapObj, [&](const std::string& n, uint64_t v) { out.emplace_back(n, v); }); !r) return r.error();
        return out;
    }

    // Removes a hex key; a key already absent is not an error (the caller's
    // checks ran before; a missing key means the pool was already off).
    Result<void> removeHex(uint64_t zapObj, uint64_t value) {
        if (!zapObj) return {};
        auto r = zap::ZapWriter(*p.m_mos, zapObj).remove(hexKey(value));
        if (!r && r.error().code != UZFS_ENOENT) return r;
        return {};
    }

    // The catalog entry of the head dataset `dsObj`.
    Dataset* headEntry(uint64_t dsObj) {
        for (auto& [n, d] : p.m_datasets)
            if (!d->snapshot && d->dsObj == dsObj) return d.get();
        return nullptr;
    }

    // Renames catalog entries: `from` and everything below it or of it.
    void rekeyTree(const std::string& from, const std::string& to) {
        std::vector<decltype(p.m_datasets)::node_type> nodes;
        for (auto it = p.m_datasets.begin(); it != p.m_datasets.end();) {
            const std::string& k = it->first;
            const bool hit = k == from || (k.size() > from.size() && k.compare(0, from.size(), from) == 0 &&
                                           (k[from.size()] == '/' || k[from.size()] == '@'));
            if (hit) nodes.push_back(p.m_datasets.extract(it++));
            else ++it;
        }
        for (auto& n : nodes) {
            const std::string nk = to + n.key().substr(from.size());
            n.key() = nk;
            n.mapped()->name = nk;
            p.m_datasets.insert(std::move(n));
        }
    }

    void rekeyOne(const std::string& from, const std::string& to, uint64_t newDir) {
        auto node = p.m_datasets.extract(from);
        if (node.empty()) return;
        node.key() = to;
        node.mapped()->name = to;
        if (newDir) node.mapped()->dirObj = newDir;
        p.m_datasets.insert(std::move(node));
    }

    // --- history (S08 3.6) ---------------------------------------------------
    // The internal records of S18 §6.16.7, §6.18.3 and §6.19.3, in the open txg.
    Result<void> history(const char* op, const std::string& dsname, uint64_t dsid, const std::string& detail) {
        return p.logInternalLocked(op, detail, dsname, dsid);
    }

    // --- S18 §6.18: rename of a filesystem or volume ---------------------------

    Result<void> renameDataset(const std::string& from, const std::string& to) {
        if (from.find('#') != std::string::npos || to.find('#') != std::string::npos)
            return makeError(UZFS_ENOTSUP, "bookmarks are not supported");
        if (from.find('%') != std::string::npos || to.find('%') != std::string::npos)
            return makeError(UZFS_EINVAL, "names containing '%' (temporary datasets) cannot be renamed");
        if (to.find('@') != std::string::npos) return makeError(UZFS_EINVAL, "a filesystem or volume cannot be renamed to a snapshot name");
        Dataset* e = p.findDataset(from);
        if (!e || e->snapshot) return makeError(UZFS_ENOENT, "dataset does not exist: " + from);
        if (from == p.m_name)
            return makeError(UZFS_EINVAL, "the root dataset cannot be renamed (import the pool under another name)");
        // The new name (S18 §6.18.1 name rules).
        if (to.size() > kMaxName) return makeError(UZFS_EINVAL, "name too long: " + to);
        const auto comps = split(to, '/');
        for (const auto& c : comps)
            if (!validComponent(c)) return makeError(UZFS_EINVAL, "invalid dataset name '" + to + "'");
        if (comps[0] != p.m_name) return makeError(UZFS_EINVAL, "datasets cannot be renamed to another pool (" + to + ")");
        if (comps.size() < 2) return makeError(UZFS_EEXIST, "dataset already exists: " + to);
        const std::string parentName = to.substr(0, to.rfind('/')), leaf = comps.back();
        const std::string oldLeaf = from.substr(from.rfind('/') + 1);

        if (auto r = p.syncLocked(); !r) return r;
        Dataset* np = p.findDataset(parentName);
        if (!np || np->snapshot) return makeError(UZFS_ENOENT, "parent does not exist: " + parentName);
        if (parentName == from || parentName.rfind(from + "/", 0) == 0)
            return makeError(UZFS_EINVAL, "a dataset cannot be moved below itself (" + to + ")");
        const uint64_t eObj = e->dirObj, newParent = np->dirObj;
        auto er = p.dir(eObj);
        if (!er) return er.error();
        const uint64_t oldParent = er->parent;
        auto npr = p.dir(newParent);
        if (!npr) return npr.error();
        if (p.zapLookup(npr->childMap, leaf)) return makeError(UZFS_EEXIST, "dataset already exists: " + to);
        if (np->objsetType != dmu::kObjsetTypeZfs) return makeError(UZFS_EINVAL, "parent is not a filesystem: " + parentName);
        // Features whose structures a rename would have to maintain or check
        // and this writer does not: limit counts (§6.18.2 steps 2, 6),
        // encryption roots (§6.18.1), bookmark name lengths (Q18).
        for (const char* f : {"filesystem_limits", "encryption", "bookmarks", "bookmark_v2", "bookmark_written", "redaction_bookmarks"})
            if (p.featureActive(f)) return makeError(UZFS_ENOTSUP, std::string("zfs rename on pools with feature ") + f + " active is not supported yet");

        // Lengths of every directory and snapshot name of the subtree.
        if (to.size() > from.size() || countOf(to, '/') > countOf(from, '/')) {
            const bool deeper = countOf(to, '/') > countOf(from, '/');
            std::string problem;
            std::function<Result<void>(uint64_t, const std::string&, size_t)> walk =
                [&](uint64_t dirObj, const std::string& name, size_t depth) -> Result<void> {
                if (depth > 4096) return makeError(UZFS_ECORRUPT, "directory tree too deep");
                if (name.size() > kMaxName && problem.empty()) problem = "name too long: " + name;
                if (deeper && countOf(name, '/') >= kMaxNesting && problem.empty()) problem = "nesting too deep: " + name;
                auto d = p.dir(dirObj);
                if (!d) return d.error();
                if (d->headDataset) {
                    auto h = p.ds(d->headDataset);
                    if (!h) return h.error();
                    auto snaps = entries(h->snapMap);
                    if (!snaps) return snaps.error();
                    for (const auto& [s, obj] : *snaps)
                        if (name.size() + 1 + s.size() > kMaxName && problem.empty()) problem = "name too long: " + name + "@" + s;
                }
                auto kids = entries(d->childMap);
                if (!kids) return kids.error();
                for (const auto& [kn, ko] : *kids)
                    if (auto r = walk(ko, name + "/" + kn, depth + 1); !r) return r;
                return {};
            };
            if (auto r = walk(eObj, to, 0); !r) return r;
            if (!problem.empty()) return makeError(UZFS_EINVAL, problem);
        }

        const bool move = newParent != oldParent;
        if (move) {
            // §6.18.2 step 5 on the private copy; the space check (§6.18.1)
            // sees P' after the release from P.
            const uint64_t v = er->used, c = er->compressed, x = er->uncompressed, w = er->reservation;
            const uint64_t r = w > v ? w - v : 0;
            auto P = get(oldParent);
            if (!P) return P.error();
            {
                DirRecord& pr = **P;
                if (pr.used < v + r || pr.compressed < c || pr.uncompressed < x)
                    return makeError(UZFS_ECORRUPT, "parent of " + from + " is charged less than the dataset");
                const uint64_t e0 = pr.used;
                pr.used -= v + r;
                pr.compressed -= c;
                pr.uncompressed -= x;
                if (pr.flags & kDirFlagUsedBreakdown) {
                    pr.breakdown[kUsedByChildren] -= v;
                    pr.breakdown[kUsedByChildReserv] -= r;
                }
                if (auto rr = propagate(oldParent, e0, -int64_t(v + r), -int64_t(c), -int64_t(x)); !rr) return rr;
            }
            auto a = available(newParent);
            if (!a) return a.error();
            if (v + r > *a)
                return makeError(UZFS_ENOSPC, "out of space: moving " + from + " needs " + std::to_string(v + r) + " bytes available to " +
                                                  parentName + " (" + std::to_string(*a) + ")");
            auto Q = get(newParent);
            if (!Q) return Q.error();
            DirRecord& qr = **Q;
            const uint64_t e0 = qr.used;
            qr.used += v + r;
            qr.compressed += c;
            qr.uncompressed += x;
            if (qr.flags & kDirFlagUsedBreakdown) {
                qr.breakdown[kUsedByChildren] += v;
                qr.breakdown[kUsedByChildReserv] += r;
            }
            if (auto rr = propagate(newParent, e0, int64_t(v + r), int64_t(c), int64_t(x)); !rr) return rr;
        }

        // Changes (§6.18.2): history, names, parent, accounting.
        if (auto r = history("rename", from, e->dsObj, "-> " + to); !r) return r;
        auto opr = p.dir(oldParent);
        if (!opr) return opr.error();
        if (auto r = zap::ZapWriter(*p.m_mos, opr->childMap).remove(oldLeaf); !r) return r;
        if (auto r = zap::ZapWriter(*p.m_mos, npr->childMap).setUint64(leaf, eObj); !r) return r;
        auto E = get(eObj);
        if (!E) return E.error();
        (*E)->parent = newParent;
        if (auto r = writeCache(); !r) return r;
        rekeyTree(from, to);
        p.m_adminDirty = true;
        return p.syncLocked();
    }

    // --- S18 §6.19: rename of snapshots --------------------------------------

    Result<void> renameSnapshot(const std::string& from, const std::string& to, bool recursive) {
        const auto at1 = from.find('@'), at2 = to.find('@');
        if (at1 == std::string::npos || at2 == std::string::npos)
            return makeError(UZFS_EINVAL, "snapshot names have the form dataset@name");
        const std::string F = from.substr(0, at1), s = from.substr(at1 + 1), s2 = to.substr(at2 + 1);
        if (to.substr(0, at2) != F) return makeError(UZFS_EINVAL, "a snapshot cannot be moved to another dataset by renaming (" + to + ")");
        if (from.find('%') != std::string::npos || to.find('%') != std::string::npos)
            return makeError(UZFS_EINVAL, "names containing '%' cannot be renamed");
        if (!validComponent(s2)) return makeError(UZFS_EINVAL, "invalid snapshot name '" + s2 + "'");
        if (s.empty()) return makeError(UZFS_EINVAL, "invalid snapshot name '" + s + "'");
        Dataset* f = p.findDataset(F);
        if (!f || f->snapshot) return makeError(UZFS_ENOENT, "dataset does not exist: " + F);
        if (auto r = p.syncLocked(); !r) return r;

        // Scope (§6.19.1): F, and with -r every directory below it reached
        // through child maps, without `$` entries and their subtrees.
        std::vector<std::pair<uint64_t, std::string>> scope;
        std::function<Result<void>(uint64_t, const std::string&, size_t)> walk =
            [&](uint64_t dirObj, const std::string& name, size_t depth) -> Result<void> {
            if (depth > 4096) return makeError(UZFS_ECORRUPT, "directory tree too deep");
            scope.emplace_back(dirObj, name);
            if (!recursive) return {};
            auto d = p.dir(dirObj);
            if (!d) return d.error();
            auto kids = entries(d->childMap);
            if (!kids) return kids.error();
            for (const auto& [kn, ko] : *kids) {
                if (!kn.empty() && kn[0] == '$') continue;
                if (auto r = walk(ko, name + "/" + kn, depth + 1); !r) return r;
            }
            return {};
        };
        if (auto r = walk(f->dirObj, F, 0); !r) return r;

        struct Item { uint64_t snapMap, snapObj; std::string stored, dirName; };
        std::vector<Item> plan;
        std::vector<std::string> conflicts, tooLong;
        for (const auto& [dirObj, name] : scope) {
            auto d = p.dir(dirObj);
            if (!d) return d.error();
            if (!d->headDataset) continue;
            auto h = p.ds(d->headDataset);
            if (!h) return h.error();
            if (!h->snapMap) continue;
            const bool ci = h->flags & kDsFlagCaseInsensitive;
            auto old = snapLookup(h->snapMap, s, ci);
            if (!old) {
                if (old.error().code != UZFS_ENOENT) return old.error();
                if (dirObj == f->dirObj) return makeError(UZFS_ENOENT, "snapshot does not exist: " + from);
                continue;   // skipped silently
            }
            auto clash = snapLookup(h->snapMap, s2, ci);
            if (clash) conflicts.push_back(name + "@" + clash->first);
            else if (clash.error().code != UZFS_ENOENT) return clash.error();
            if (name.size() + 1 + s2.size() > kMaxName) tooLong.push_back(name + "@" + s2);
            plan.push_back({h->snapMap, old->second, old->first, name});
        }
        if (!conflicts.empty()) return makeError(UZFS_EEXIST, "snapshot already exists: " + joinNames(conflicts));
        if (!tooLong.empty()) return makeError(UZFS_EINVAL, "name too long: " + joinNames(tooLong));

        // Changes (§6.19.2), all in the open txg.
        // Not done: com.ixsystems:snapshots_changed (§6.19.2 step 3) — the
        // writer does not extend DSL objects yet (as for snapshot create
        // and destroy).
        for (const auto& it : plan) {
            if (auto r = history("rename", it.dirName + "@" + it.stored, it.snapObj, "-> @" + s2); !r) return r;
            zap::ZapWriter z(*p.m_mos, it.snapMap);
            if (auto r = z.remove(it.stored); !r) return r;
            if (auto r = z.setUint64(s2, it.snapObj); !r) return r;
            auto srec = p.ds(it.snapObj);
            if (!srec) return srec.error();
            if (auto r = p.touchSnapshotsChanged(srec->directory); !r) return r;
            rekeyOne(it.dirName + "@" + it.stored, it.dirName + "@" + s2, 0);
        }
        p.m_adminDirty = true;
        return p.syncLocked();
    }

    // --- S18 §6.16: promotion ---------------------------------------------------

    struct Member { uint64_t obj; DatasetRecord rec; };

    Result<void> promote(const std::string& name) {
        Dataset* k = p.findDataset(name);
        if (!k) return makeError(UZFS_ENOENT, "dataset does not exist: " + name);
        if (k->snapshot) return makeError(UZFS_EINVAL, "snapshots cannot be promoted: " + name);
        if (name.find('%') != std::string::npos) return makeError(UZFS_EINVAL, "temporary datasets cannot be promoted");
        if (auto r = p.syncLocked(); !r) return r;
        const uint64_t K = k->dsObj, E = k->dirObj;
        auto kr = p.ds(K);
        if (!kr) return kr.error();
        auto er = p.dir(E);
        if (!er) return er.error();
        if (!er->origin || er->origin == p.m_originSnap)
            return makeError(UZFS_EINVAL, name + " is not a clone (only clones can be promoted)");
        if (kr->flags & kDsFlagNoPromote) return makeError(UZFS_EPERM, name + " must not be promoted");
        const uint64_t O = er->origin;
        auto orr = p.ds(O);
        if (!orr) return orr.error();
        const DatasetRecord Orec = *orr;
        const uint64_t D = Orec.directory;
        auto dr = p.dir(D);
        if (!dr) return dr.error();
        const uint64_t H = dr->headDataset, G = dr->origin;
        if (!H || D == E) return makeError(UZFS_ECORRUPT, "origin of " + name + " is not a snapshot of another dataset");
        auto hr = p.ds(H);
        if (!hr) return hr.error();
        if ((kr->flags | hr->flags) & kDsFlagInconsistent)
            return makeError(UZFS_EBUSY, "an inconsistent dataset (unfinished receive) cannot take part in a promotion");
        Dataset* h = headEntry(H);
        if (!h) return makeError(UZFS_ENOTSUP, "the origin's dataset is hidden; promoting it is not supported");
        if (auto r = p.requireDatasetOpsSupported("zfs promote", {K, H, E, D}); !r) return r;
        // head_errlog: H's error-log entries would have to move (§6.16.7).
        for (const char* el : {"errlog_last", "errlog_scrub"})
            if (auto obj = p.zapLookup(kObjectDirectory, el); obj && *obj)
                if (p.zapLookup(*obj, hexKey(H)))
                    return makeError(UZFS_ENOTSUP, h->name + " has recorded errors; promoting its clone is not supported yet");
        DatasetRecord Grec;
        if (G) {
            auto g = p.ds(G);
            if (!g) return g.error();
            Grec = *g;
        }
        const uint64_t g = G ? Grec.creationTxg : 0, o = Orec.creationTxg;

        // M: O and the older snapshots of D, oldest first (§6.16.1).
        std::vector<Member> M;
        for (uint64_t x = O; x != G;) {
            if (!x || M.size() > kMaxChain) return makeError(UZFS_ECORRUPT, "snapshot chain of " + h->name + " does not reach its origin");
            auto rec = p.ds(x);
            if (!rec) return rec.error();
            if (rec->directory != D || rec->children == 0)
                return makeError(UZFS_ECORRUPT, "snapshot chain of " + h->name + " leaves its directory");
            M.push_back({x, *rec});
            x = rec->prevSnap;
        }
        std::reverse(M.begin(), M.end());
        // R: H and the snapshots of D newer than O.
        std::vector<Member> R;
        for (uint64_t x = H; x != O;) {
            if (!x || R.size() > kMaxChain) return makeError(UZFS_ECORRUPT, "chain of " + h->name + " does not reach " + std::to_string(O));
            auto rec = p.ds(x);
            if (!rec) return rec.error();
            if (rec->directory != D) return makeError(UZFS_ECORRUPT, "chain of " + h->name + " leaves its directory");
            R.push_back({x, *rec});
            x = rec->prevSnap;
        }
        const uint64_t N = Orec.nextSnap;
        if (R.empty() || R.back().obj != N) return makeError(UZFS_ECORRUPT, "next snapshot of the origin is not in its directory");
        // A: K and its snapshots; C1 = the oldest of them.
        std::vector<Member> A;
        uint64_t C1 = 0;
        for (uint64_t x = K;;) {
            if (!x || A.size() > kMaxChain) return makeError(UZFS_ECORRUPT, "chain of " + name + " does not reach its origin");
            auto rec = p.ds(x);
            if (!rec) return rec.error();
            if (rec->directory != E) return makeError(UZFS_ECORRUPT, "chain of " + name + " leaves its directory");
            A.push_back({x, *rec});
            if (rec->prevSnap == O) { C1 = x; break; }
            x = rec->prevSnap;
        }

        // Names of the moved snapshots, and the name preconditions.
        auto hsnaps = entries(hr->snapMap);
        if (!hsnaps) return hsnaps.error();
        std::map<uint64_t, std::string> nameOf;
        for (const auto& [s, obj] : *hsnaps) nameOf[obj] = s;
        const bool kci = kr->flags & kDsFlagCaseInsensitive;
        std::vector<std::string> conflicts, tooLong;
        std::vector<std::string> movedNames;
        for (const auto& m : M) {
            auto it = nameOf.find(m.obj);
            if (it == nameOf.end()) return makeError(UZFS_ECORRUPT, "snapshot " + std::to_string(m.obj) + " is not in " + h->name + "'s snapshot map");
            movedNames.push_back(it->second);
            if (name.size() + 1 + it->second.size() > kMaxName) tooLong.push_back(name + "@" + it->second);
            auto clash = snapLookup(kr->snapMap, it->second, kci);
            if (clash) conflicts.push_back(clash->first);
            else if (clash.error().code != UZFS_ENOENT) return clash.error();
        }
        if (!tooLong.empty()) return makeError(UZFS_EINVAL, "name too long: " + joinNames(tooLong));
        if (!conflicts.empty())
            return makeError(UZFS_EEXIST, "snapshot names of " + h->name + " already used by " + name + ": " + joinNames(conflicts) +
                                              " (rename them first)");

        // Amounts (§6.16.3).
        int64_t u = int64_t(Orec.referenced) - int64_t(G ? Grec.referenced : 0);
        int64_t kk = int64_t(Orec.compressed) - int64_t(G ? Grec.compressed : 0);
        int64_t xx = int64_t(Orec.uncompressed) - int64_t(G ? Grec.uncompressed : 0);
        for (const auto& m : M) {
            auto hd = Deadlist(*p.m_mos, m.rec.deadlist, &p.m_empty).header();
            if (!hd) return hd.error();
            u += hd->used;
            kk += hd->comp;
            xx += hd->uncomp;
        }
        auto spaceFrom = [&](const DatasetRecord& r, uint64_t lo) -> Result<int64_t> {
            auto sp = Deadlist(*p.m_mos, r.deadlist, &p.m_empty).space(lo, UINT64_MAX);
            if (!sp) return sp.error();
            return sp->used;
        };
        int64_t UE = 0, UD = 0;
        for (const auto* set : {&M, &A})
            for (const auto& m : *set) {
                auto v = spaceFrom(m.rec, g);
                if (!v) return v.error();
                UE += *v;
            }
        for (const auto& m : R) {
            auto v = spaceFrom(m.rec, o);
            if (!v) return v.error();
            UD += *v;
        }
        auto qv = spaceFrom(A.back().rec, Orec.prevSnapTxg);
        if (!qv) return qv.error();
        const uint64_t q = uint64_t(*qv);
        if (u < 0 || kk < 0 || xx < 0 || UE < 0 || UD < 0) return makeError(UZFS_ECORRUPT, "negative promotion amounts");

        // Other clones of the moved snapshots (§6.16.4 step 3, last item):
        // their heads move from D.clones to E.clones.
        std::vector<uint64_t> otherHeads;
        for (const auto& m : M) {
            auto nc = entries(m.rec.nextClones);
            if (!nc) return nc.error();
            for (const auto& [key, y] : *nc) {
                if (m.obj == O && (y == C1 || y == N)) continue;
                auto yr = p.ds(y);
                if (!yr) return yr.error();
                auto yd = p.dir(yr->directory);
                if (!yd) return yd.error();
                otherHeads.push_back(yd->headDataset);
            }
        }

        // Space (§6.16.6) on the private copy: D's release first, then the
        // check that u is available to E, then E's charge.
        {
            auto Dp = get(D);
            if (!Dp) return Dp.error();
            DirRecord& d = **Dp;
            if (d.used < uint64_t(u) || d.compressed < uint64_t(kk) || d.uncompressed < uint64_t(xx))
                return makeError(UZFS_ECORRUPT, "origin directory is charged less than the moved space");
            const uint64_t e0 = d.used;
            if (d.flags & kDirFlagUsedBreakdown) {
                const int64_t b1 = int64_t(d.breakdown[kUsedBySnapshots]);
                const int64_t b0 = int64_t(d.breakdown[kUsedByDataset]) - (u - (b1 - UD));
                if (UD > b1 || b0 < 0) return makeError(UZFS_ECORRUPT, "origin directory's used breakdown is inconsistent");
                d.breakdown[kUsedBySnapshots] = uint64_t(UD);
                d.breakdown[kUsedByDataset] = uint64_t(b0);
            }
            d.used -= uint64_t(u);
            d.compressed -= uint64_t(kk);
            d.uncompressed -= uint64_t(xx);
            if (auto r = propagate(D, e0, -u, -kk, -xx); !r) return r;
        }
        {
            auto a = available(E);
            if (!a) return a.error();
            if (uint64_t(u) > *a)
                return makeError(UZFS_ENOSPC, "out of space: promoting " + name + " needs " + std::to_string(u) + " bytes available to it (" +
                                                  std::to_string(*a) + ")");
            auto Ep = get(E);
            if (!Ep) return Ep.error();
            DirRecord& e = **Ep;
            const uint64_t e0 = e.used;
            if (e.flags & kDirFlagUsedBreakdown) {
                const int64_t b1 = int64_t(e.breakdown[kUsedBySnapshots]);
                const int64_t b0 = int64_t(e.breakdown[kUsedByDataset]) + (u - (UE - b1));
                if (UE < b1 || b0 < 0) return makeError(UZFS_ECORRUPT, "clone directory's used breakdown is inconsistent");
                e.breakdown[kUsedBySnapshots] = uint64_t(UE);
                e.breakdown[kUsedByDataset] = uint64_t(b0);
            }
            e.used += uint64_t(u);
            e.compressed += uint64_t(kk);
            e.uncompressed += uint64_t(xx);
            if (auto r = propagate(E, e0, u, kk, xx); !r) return r;
        }

        // Changes (§6.16.4), all in the open txg.
        if (auto r = history("promote", name, K, " "); !r) return r;
        // Step 2: origins.
        {
            auto Ep = get(E);
            if (!Ep) return Ep.error();
            (*Ep)->origin = G;
            auto Dp = get(D);
            if (!Dp) return Dp.error();
            (*Dp)->origin = O;
        }
        // Step 3: clones ZAPs.
        {
            auto Dp = get(D);
            if (!Dp) return Dp.error();
            const uint64_t dClones = (*Dp)->clones;
            if (auto r = removeHex(dClones, K); !r) return r;
            if (G) {
                auto Gd = get(Grec.directory);
                if (!Gd) return Gd.error();
                if (!(*Gd)->clones) {
                    auto c = zap::ZapWriter::create(*p.m_mos, kTypeDirClones);
                    if (!c) return c.error();
                    (*Gd)->clones = *c;
                }
                if (auto r = removeHex((*Gd)->clones, H); !r) return r;
                if (auto r = p.addHexKey((*Gd)->clones, K); !r) return r;
            }
            auto Ep = get(E);
            if (!Ep) return Ep.error();
            if (!(*Ep)->clones) {
                auto c = zap::ZapWriter::create(*p.m_mos, kTypeDirClones);
                if (!c) return c.error();
                (*Ep)->clones = *c;
            }
            const uint64_t eClones = (*Ep)->clones;
            if (auto r = p.addHexKey(eClones, H); !r) return r;
            for (uint64_t y : otherHeads) {
                if (auto r = removeHex(dClones, y); !r) return r;
                if (auto r = p.addHexKey(eClones, y); !r) return r;
            }
        }
        // Steps 1 and 4: the origin snapshot and the moved snapshots.
        for (size_t i = 0; i < M.size(); ++i) {
            DatasetRecord rec = M[i].rec;
            rec.directory = E;
            if (M[i].obj == O) {
                rec.nextSnap = C1;
                rec.unique = q;
                if (rec.nextClones) {
                    if (auto r = removeHex(rec.nextClones, C1); !r) return r;
                    if (auto r = p.addHexKey(rec.nextClones, N); !r) return r;
                }
            }
            if (auto r = p.putDs(M[i].obj, rec); !r) return r;
            if (auto r = zap::ZapWriter(*p.m_mos, hr->snapMap).remove(movedNames[i]); !r) return r;
            if (auto r = zap::ZapWriter(*p.m_mos, kr->snapMap).setUint64(movedNames[i], M[i].obj); !r) return r;
        }
        // §6.16.8: D's snapshots_changed (the reference leaves E's alone, Q19).
        if (!M.empty())
            if (auto r = p.touchSnapshotsChanged(D); !r) return r;
        // Step 6.  (Step 5, bookmarks, and step 7, livelists: the features
        // are refused above.  Not done: D's snapshots_changed, §6.16.8 — the
        // writer does not extend DSL objects yet.)
        if (auto r = writeCache(); !r) return r;
        for (size_t i = 0; i < M.size(); ++i) rekeyOne(h->name + "@" + movedNames[i], name + "@" + movedNames[i], E);
        p.m_adminDirty = true;
        return p.syncLocked();
    }

    // --- S18 §7 structural invariants (revisions 1, 4, 5) ------------------------

    Result<void> checkStructure(std::vector<std::string>& bad) {
        auto fail = [&](const std::string& m) { bad.push_back(m); };
        struct DirInfo { std::string name; uint64_t head = 0, origin = 0, clones = 0, oldest = 0; };
        std::map<uint64_t, DirInfo> dirs;
        std::map<uint64_t, std::string> snapName;      // snapshot object -> full name
        std::map<uint64_t, uint64_t> snapDir;          // snapshot object -> directory of its map
        std::function<Result<void>(uint64_t, uint64_t, const std::string&, size_t)> walk =
            [&](uint64_t dirObj, uint64_t parent, const std::string& name, size_t depth) -> Result<void> {
            if (depth > 4096) return makeError(UZFS_ECORRUPT, "directory tree too deep");
            if (dirs.count(dirObj)) {
                fail(name + ": directory " + std::to_string(dirObj) + " appears in two child maps");
                return {};
            }
            auto D = p.dir(dirObj);
            if (!D) return D.error();
            if (D->parent != parent) fail(name + ": parent " + std::to_string(D->parent) + " != owner of its child map " + std::to_string(parent));
            if (name.size() > kMaxName) fail(name + ": full name longer than 255 bytes");
            DirInfo info{name, D->headDataset, D->origin, D->clones, 0};
            if (D->headDataset) {
                auto H = p.ds(D->headDataset);
                if (!H) return H.error();
                if (H->directory != dirObj) fail(name + ": head dataset's directory is " + std::to_string(H->directory));
                if (H->children != 0) fail(name + ": head dataset has children " + std::to_string(H->children));
                if (H->nextSnap || H->nextClones) fail(name + ": snapshot-only fields set in the head dataset");
                // Oldest dataset of the directory.
                uint64_t oldest = D->headDataset, x = H->prevSnap;
                for (size_t n = 0; x && n < kMaxChain; ++n) {
                    auto S = p.ds(x);
                    if (!S) return S.error();
                    if (S->directory != dirObj) break;
                    oldest = x;
                    x = S->prevSnap;
                }
                info.oldest = oldest;
                std::vector<std::pair<std::string, uint64_t>> snaps;
                if (H->snapMap) {
                    auto s = entries(H->snapMap);
                    if (!s) return s.error();
                    snaps = std::move(*s);
                }
                const bool ci = H->flags & kDsFlagCaseInsensitive;
                std::set<std::string> folded;
                auto checkPrev = [&](const DatasetRecord& r, const std::string& who) -> Result<void> {
                    if (!r.prevSnap) return {};
                    auto pr = p.ds(r.prevSnap);
                    if (!pr) return pr.error();
                    if (pr->creationTxg != r.prevSnapTxg)
                        fail(who + ": previous snapshot txg " + std::to_string(r.prevSnapTxg) + " != its creation txg " + std::to_string(pr->creationTxg));
                    return {};
                };
                if (auto r = checkPrev(*H, name); !r) return r;
                for (const auto& [s, obj] : snaps) {
                    const std::string full = name + "@" + s;
                    if (snapName.count(obj)) fail(full + ": snapshot object " + std::to_string(obj) + " is in two snapshot maps");
                    snapName[obj] = full;
                    snapDir[obj] = dirObj;
                    if (full.size() > kMaxName) fail(full + ": full name longer than 255 bytes");
                    if (ci && !folded.insert(upperAscii(s)).second) fail(full + ": two snapshot names equal without case");
                    auto S = p.ds(obj);
                    if (!S) return S.error();
                    if (S->directory != dirObj) fail(full + ": snapshot's directory " + std::to_string(S->directory) + " != " + std::to_string(dirObj));
                    if (S->children < 1) fail(full + ": snapshot has children 0");
                    if (S->snapMap) fail(full + ": snapshot has a snapshot map");
                    if (auto r = checkPrev(*S, full); !r) return r;
                }
            }
            dirs[dirObj] = info;
            auto kids = entries(D->childMap);
            if (!kids) return kids.error();
            // S16 §5.9.7: breakdown[3] = Σ unused child reservations.
            if (D->flags & kDirFlagUsedBreakdown) {
                uint64_t unused = 0;
                for (const auto& [kn, ko] : *kids) {
                    auto c = p.dir(ko);
                    if (!c) return c.error();
                    if (c->reservation > c->used) unused += c->reservation - c->used;
                }
                if (D->breakdown[kUsedByChildReserv] != unused)
                    fail(name + ": breakdown[3] " + std::to_string(D->breakdown[kUsedByChildReserv]) + " != unused child reservations " +
                         std::to_string(unused));
            }
            for (const auto& [kn, ko] : *kids)
                if (auto r = walk(ko, dirObj, name + "/" + kn, depth + 1); !r) return r;
            return {};
        };
        if (auto r = walk(p.m_rootDir, 0, p.m_name, 0); !r) return r;

        // Origins, next-clones and clones ZAPs (revision 4 and 5).
        std::map<uint64_t, std::set<uint64_t>> wantNextClones;   // snapshot -> oldest datasets of its clones
        std::map<uint64_t, std::set<uint64_t>> wantClones;       // directory -> heads of clones of its snapshots
        for (const auto& [d, info] : dirs) {
            if (!info.origin) continue;
            auto O = p.ds(info.origin);
            if (!O) return O.error();
            const std::string& who = info.name;
            if (O->children < 1) { fail(who + ": origin " + std::to_string(info.origin) + " is not a snapshot"); continue; }
            if (O->directory == d) { fail(who + ": origin is a snapshot of its own directory"); continue; }
            auto N = p.ds(O->nextSnap);
            if (!N) return N.error();
            if (N->directory != O->directory) fail(who + ": origin's next snapshot is not in the origin's directory");
            if (info.oldest) wantNextClones[info.origin].insert(info.oldest);
            if (info.head) wantClones[O->directory].insert(info.head);
        }
        for (const auto& [obj, full] : snapName) {
            auto S = p.ds(obj);
            if (!S) return S.error();
            std::set<uint64_t> have;
            auto nc = entries(S->nextClones);
            if (!nc) return nc.error();
            for (const auto& [k, v] : *nc) have.insert(v);
            const auto& want = wantNextClones[obj];
            if (S->children != 1 + have.size())
                fail(full + ": children " + std::to_string(S->children) + " != 1 + next clones " + std::to_string(have.size()));
            if (have != want) fail(full + ": next-clones ZAP does not list exactly the oldest datasets of its clones");
        }
        for (const auto& [d, info] : dirs) {
            std::set<uint64_t> have;
            auto c = entries(info.clones);
            if (!c) return c.error();
            for (const auto& [k, v] : *c) have.insert(v);
            if (have != wantClones[d]) fail(info.name + ": clones ZAP does not list exactly the heads of the clones of its snapshots");
        }
        return {};
    }
};

WritablePool::Dataset* WritablePool::resolveHandle(std::string& name, uint64_t serial) {
    Dataset* d = findDataset(name);
    if (d && (serial == 0 || d->serial == serial)) return d;
    if (serial == 0) return nullptr;
    for (auto& [n, x] : m_datasets)
        if (x->serial == serial) {
            name = n;
            return x.get();
        }
    return nullptr;
}

Result<void> WritablePool::renameDataset(const std::string& from, const std::string& to) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    RenamePromote rp(*this);
    if (from.find('@') != std::string::npos) return rp.renameSnapshot(from, to, false);
    return rp.renameDataset(from, to);
}

Result<void> WritablePool::renameSnapshot(const std::string& from, const std::string& to, bool recursive) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    return RenamePromote(*this).renameSnapshot(from, to, recursive);
}

Result<void> WritablePool::promote(const std::string& clone) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_exported) return makeError(UZFS_ESTATE, "pool was exported");
    return RenamePromote(*this).promote(clone);
}

// Called by checkInvariants (lock held, state synced).
Result<void> checkStructureInvariants(WritablePool& pool, std::vector<std::string>& bad);
Result<void> checkStructureInvariants(WritablePool& pool, std::vector<std::string>& bad) {
    return RenamePromote(pool).checkStructure(bad);
}

} // namespace userzfs::dsl
