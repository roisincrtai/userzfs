// fs_check.cpp — the filesystem invariants of S33 §6, S34 §6, S35 §6, S36
// §6, S37 §7 and S38 §5, checked by walking every object reachable from the
// root, the extended-attribute directories and the delete queue.
#include "fs_internal.h"

#include "../zap/zap.h"

#include <map>
#include <set>

namespace userzfs::zpl {

Result<Filesystem::CheckReport> Filesystem::check() {
    CheckReport rep;
    auto bad = [&](uint64_t obj, const std::string& m) { rep.problems.push_back("object " + std::to_string(obj) + ": " + m); };
    std::map<uint64_t, uint64_t> namedBy;       // object -> entries naming it
    std::map<uint64_t, uint64_t> lastDir;       // object -> a directory naming it
    std::set<uint64_t> visited, queue;
    std::vector<uint64_t> charged;              // objects whose contribution is summed

    if (auto qz = openZap(m_os, m_deleteQueue)) {
        if (auto r = qz->forEach([&](const zap::ZapEntry& e) {
                if (!e.values.empty()) queue.insert(e.values[0]);
                if (e.values.empty() || e.name != hex64(e.values[0])) bad(m_deleteQueue, "delete-queue entry " + e.name + " malformed");
                return true;
            });
            !r)
            return r.error();
    } else {
        return qz.error();
    }

    // Per-object checks common to every ZPL object.
    auto checkObject = [&](uint64_t obj, const Znode& z, const Attr& a) {
        ++rep.objects;
        charged.push_back(obj);
        if (!z.legacy) {   // S34 §6: first twelve attributes in canonical order
            static const A first[] = {A::Mode, A::Size, A::Gen, A::Uid, A::Gid, A::Parent, A::Flags,
                                      A::Atime, A::Mtime, A::Ctime, A::Crtime, A::Links};
            for (size_t i = 0; i < 12; ++i)
                if (i >= z.attrs.size() || z.attrs[i].num != m_table.num(first[i]))
                    bad(obj, "SA layout does not start with the canonical twelve attributes (S34 §5.4.2)");
            if ((a.flags & zflag::kProjid) && (z.attrs.size() < 13 || z.attrs[12].num != m_table.num(A::Projid)))
                bad(obj, "PROJID is not the 13th attribute (S34 §6)");
            std::set<uint16_t> nums;
            for (const auto& it : z.attrs)
                if (!nums.insert(it.num).second) bad(obj, "attribute appears twice (S34 §6)");
        }
        if (a.gen == 0) bad(obj, "gen 0");
        // ACL flags (S36 §6).
        bool present = true;
        auto aces = aclOf(z, &present);
        if (!aces) {
            bad(obj, "ACL: " + aces.error().message);
        } else if (present) {
            if ((a.flags & pflag::kAclTrivial) && !aclTrivial(*aces)) bad(obj, "trivial flag on a non-trivial ACL");
            bool inh = false, objAce = false;
            for (const Ace& e : *aces) {
                if (e.flags & (ace::kFileInherit | ace::kDirInherit)) inh = true;
                if (e.type >= 5 && e.type <= 8) objAce = true;
            }
            if (a.isDir() && inh != bool(a.flags & pflag::kInheritAce)) bad(obj, "inheritable-ACE flag disagrees with the ACL");
            if (objAce != bool(a.flags & pflag::kAclObjAce)) bad(obj, "object-ACE flag disagrees with the ACL");
            // The mode follows the ACL after every ACL change (S36 §6); a
            // trivial ACL may lag behind the mode on filesystems with POSIX
            // ACLs (acltype=posix: the umask is applied after the ACL is
            // made), so only non-trivial ACLs are compared.
            const auto dm = modeFromAcl(*aces, a.uid, a.gid, a.mode);
            if (!(a.flags & pflag::kAclTrivial) && (dm.mode & 0777) != (a.mode & 0777))
                bad(obj, "mode " + std::to_string(a.mode & 0777) + " differs from the ACL's " + std::to_string(dm.mode & 0777));
        }
        // Extended attributes (S38 §5).
        if (!z.legacy) {
            auto sa = saXattrs(z);
            if (!sa) bad(obj, "SA xattrs: " + sa.error().message);
        }
    };

    // Directory walk.
    std::function<Result<void>(uint64_t, bool)> walkDir = [&](uint64_t dir, bool xattrDir) -> Result<void> {
        if (!visited.insert(dir).second) {
            bad(dir, "directory reached twice");
            return {};
        }
        auto dz = loadZnode(dir);
        if (!dz) return dz.error();
        auto da = attrOf(*dz);
        if (!da) return da.error();
        checkObject(dir, *dz, *da);
        ++rep.dirs;
        if (!da->isDir()) {
            bad(dir, "not a directory");
            return {};
        }
        if (auto zz = openZap(m_os, dir)) {
            if (zz->normFlags() != m_dirflags) bad(dir, "directory ZAP flags differ from dirflags (S35 §6)");
        }
        uint64_t entries = 0, subdirs = 0;
        std::vector<DirEntry> list;
        if (auto r = readdir(dir, 0, [&](const DirEntry& e) {
                list.push_back(e);
                return true;
            });
            !r)
            return r;
        for (const DirEntry& e : list) {
            ++entries;
            if (e.name == "." || e.name == ".." || e.name.find('/') != std::string::npos) bad(dir, "invalid name '" + e.name + "'");
            if (dir == m_root && e.name == ".zfs") bad(dir, "root has an entry .zfs");
            auto cz = loadZnode(e.object);
            if (!cz) {
                bad(dir, "entry '" + e.name + "' names object " + std::to_string(e.object) + ": " + cz.error().message);
                continue;
            }
            auto ca = attrOf(*cz);
            if (!ca) {
                bad(e.object, ca.error().message);
                continue;
            }
            if (queue.count(e.object)) bad(e.object, "named by a directory but on the delete queue");
            if (m_version >= 2 && e.type != entryType(ca->mode)) bad(e.object, "entry type of '" + e.name + "' disagrees with the mode");
            if (xattrDir && !ca->isReg()) bad(e.object, "extended-attribute directory holds a non-file");
            if (xattrDir && !(ca->flags & zflag::kXattr)) bad(e.object, "attribute file without the xattr flag");
            if (ca->isDir()) {
                ++subdirs;
                if (ca->parent != dir) bad(e.object, "directory's parent " + std::to_string(ca->parent) + " is not " + std::to_string(dir));
                ++namedBy[e.object];
                if (auto r = walkDir(e.object, false); !r) return r;
            } else {
                if (namedBy[e.object]++ == 0) {
                    checkObject(e.object, *cz, *ca);
                    if (ca->isReg()) ++rep.files;
                    if (ca->xattrDir) {
                        auto xa = getattr(ca->xattrDir);
                        if (!xa) bad(e.object, "xattr directory: " + xa.error().message);
                        else {
                            if (!(xa->flags & zflag::kXattr) || xa->parent != e.object) bad(ca->xattrDir, "xattr directory flag or parent wrong (S38 §5)");
                            if (auto r = walkDir(ca->xattrDir, true); !r) return r;
                        }
                    }
                }
                lastDir[e.object] = dir;
                if (ca->links == 1 && ca->parent != dir) bad(e.object, "single link but parent is not the directory (S35 §6)");
            }
            if (ca->isDir() && ca->xattrDir) {
                auto xa = getattr(ca->xattrDir);
                if (xa && (xa->flags & zflag::kXattr) && xa->parent == e.object) {
                    if (auto r = walkDir(ca->xattrDir, true); !r) return r;
                } else {
                    bad(ca->xattrDir, "xattr directory flag or parent wrong (S38 §5)");
                }
            }
        }
        if (da->size != 2 + entries) bad(dir, "size " + std::to_string(da->size) + " != 2 + " + std::to_string(entries) + " entries (S35 §5.7)");
        if (da->links != 2 + subdirs) bad(dir, "links " + std::to_string(da->links) + " != 2 + " + std::to_string(subdirs) + " subdirectories");
        return {};
    };
    if (auto r = walkDir(m_root, false); !r) return r.error();
    if (auto ra = getattr(m_root); ra) {
        if (ra->parent != m_root) bad(m_root, "root's parent is not itself (S33 §6)");
        if (ra->xattrDir)
            if (auto r = walkDir(ra->xattrDir, true); !r) return r.error();
    }
    // Link counts of non-directories.
    for (auto& [obj, n] : namedBy) {
        auto a = getattr(obj);
        if (!a || a->isDir()) continue;
        if (a->links != n) bad(obj, "links " + std::to_string(a->links) + " but named by " + std::to_string(n) + " entries");
    }
    // Queued objects: allocated, link count 0, charged.
    for (uint64_t q : queue) {
        auto z = loadZnode(q);
        if (!z) {
            bad(q, "delete-queue entry names a free object");
            continue;
        }
        auto a = attrOf(*z);
        if (a && a->links != 0) bad(q, "queued object with links " + std::to_string(a->links));
        charged.push_back(q);
        if (a && a->xattrDir) charged.push_back(a->xattrDir);
    }

    // Accounting (S37 §7) when the set keeps it.
    auto userInfo = m_os.info(dmu::kUserUsedObject);
    if (userInfo && userInfo->allocated()) {
        std::map<std::string, uint64_t> expU, expG, expP;
        for (uint64_t obj : charged) {
            auto info = m_os.info(obj);
            if (!info) continue;
            if (!(info->flags & 0x02)) {
                bad(obj, "dnode lacks the space-charged flag (S37 §7)");
                continue;
            }
            auto z = loadZnode(obj);
            if (!z) continue;
            const uint64_t space = 512 + info->usedBytes();
            const uint64_t u = zu64(m_table, *z, A::Uid), g = zu64(m_table, *z, A::Gid);
            const uint64_t fl = zu64(m_table, *z, A::Flags);
            const uint64_t p = (fl & zflag::kProjid) ? zu64(m_table, *z, A::Projid) : 0;
            expU[hex64(u)] += space;
            expG[hex64(g)] += space;
            expP[hex64(p)] += space;
            if (info->flags & 0x08) {
                expU["obj-" + hex64(u)] += 1;
                expG["obj-" + hex64(g)] += 1;
                expP["obj-" + hex64(p)] += 1;
            }
        }
        auto readUsed = [&](uint64_t obj, std::map<std::string, uint64_t>& out) -> Result<void> {
            auto info = m_os.info(obj);
            if (!info || !info->allocated()) return {};
            auto z = openZap(m_os, obj);
            if (!z) return z.error();
            return z->forEach([&](const zap::ZapEntry& e) {
                if (!e.values.empty()) out[e.name] = e.values[0];
                if (!e.values.empty() && e.values[0] == 0) bad(obj, "used entry " + e.name + " is 0");
                return true;
            });
        };
        if (auto r = readUsed(dmu::kUserUsedObject, rep.userSpace); !r) return r.error();
        if (auto r = readUsed(dmu::kGroupUsedObject, rep.groupSpace); !r) return r.error();
        if (auto r = readUsed(dmu::kProjectUsedObject, rep.projectSpace); !r) return r.error();
        auto compare = [&](const char* what, const std::map<std::string, uint64_t>& exp, const std::map<std::string, uint64_t>& got,
                           bool skipZero, bool counts) {
            std::set<std::string> keys;
            for (auto& [k, v] : exp) keys.insert(k);
            for (auto& [k, v] : got) keys.insert(k);
            for (const auto& k : keys) {
                const bool isCount = k.rfind("obj-", 0) == 0;
                if (isCount && !counts) continue;
                if (skipZero && (k == "0" || k == "obj-0")) continue;
                const uint64_t e = exp.count(k) ? exp.at(k) : 0, g = got.count(k) ? got.at(k) : 0;
                if (e != g) rep.problems.push_back(std::string(what) + "[" + k + "] = " + std::to_string(g) + ", objects sum to " + std::to_string(e));
            }
        };
        const uint64_t osFlags = 0;
        (void)osFlags;
        bool counts = true;
        for (uint64_t obj : charged)
            if (auto info = m_os.info(obj); info && !(info->flags & 0x08)) counts = false;
        compare("userused", expU, rep.userSpace, false, counts);
        compare("groupused", expG, rep.groupSpace, false, counts);
        if (auto pi = m_os.info(dmu::kProjectUsedObject); pi && pi->allocated()) compare("projectused", expP, rep.projectSpace, true, counts);
    }
    return rep;
}

} // namespace userzfs::zpl
