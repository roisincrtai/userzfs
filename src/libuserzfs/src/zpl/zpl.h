// zpl.h — the POSIX file layer of filesystem object sets (specs S33–S38):
// opening a filesystem, lookup, listing, data, attributes, extended
// attributes and ACLs, and every change a writer makes, each done in the
// caller's open txg so that one operation is one txg.
//
// A Filesystem works on an ObjectWriter: a WritableObjectSet for a dataset
// head of a writable pool, or a read-only adapter over a dmu::ObjectSet
// (snapshots, read-only imports).  It is not thread-safe: the owner
// serialises calls (the pool lock for writable pools).
#pragma once

#include "acl.h"
#include "sa.h"

#include "../codec/nvlist.h"
#include "../dmu/objset.h"
#include "../format/blkptr.h"
#include "../write/object_writer.h"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace userzfs::zpl {

using codec::NvList;

// File types (mode bits 0170000, S34 §4.2).
constexpr uint64_t kIfMt = 0170000, kIfIfo = 0010000, kIfChr = 0020000, kIfDir = 0040000, kIfBlk = 0060000,
                   kIfReg = 0100000, kIfLnk = 0120000, kIfSock = 0140000;

// ZPL_FLAGS bits beyond the ACL ones (S34 §4.4).
namespace zflag {
constexpr uint64_t kXattr = 0x1, kBonusScanstamp = 0x80;
constexpr uint64_t kReadonly = 1ull << 32, kHidden = 1ull << 33, kSystem = 1ull << 34, kArchive = 1ull << 35,
                   kImmutable = 1ull << 36, kNounlink = 1ull << 37, kAppendonly = 1ull << 38, kNodump = 1ull << 39,
                   kOpaque = 1ull << 40, kAvQuarantined = 1ull << 41, kAvModified = 1ull << 42, kReparse = 1ull << 43,
                   kOffline = 1ull << 44, kSparse = 1ull << 45, kProjinherit = 1ull << 46, kProjid = 1ull << 47;
// Bits a caller may set through setattr (the "system attributes").
constexpr uint64_t kSettable = kReadonly | kHidden | kSystem | kArchive | kImmutable | kNounlink | kAppendonly |
                               kNodump | kOpaque | kAvQuarantined | kAvModified | kReparse | kOffline | kSparse |
                               kProjinherit;
} // namespace zflag

struct Timespec {
    int64_t sec = 0;
    uint32_t nsec = 0;
    bool operator==(const Timespec&) const = default;
};

struct Attr {
    uint64_t object = 0, gen = 0, mode = 0, size = 0, links = 0, parent = 0, uid = 0, gid = 0, flags = 0, rdev = 0,
             projid = 0, xattrDir = 0;
    Timespec atime, mtime, ctime, crtime;
    uint64_t usedBytes = 0;      // dnode used (S10 §4.8)
    uint32_t blockSize = 0;      // data block size
    bool legacy = false;         // bonus type 17
    bool isDir() const { return (mode & kIfMt) == kIfDir; }
    bool isReg() const { return (mode & kIfMt) == kIfReg; }
    bool isLink() const { return (mode & kIfMt) == kIfLnk; }
};

struct DirEntry {
    std::string name;
    uint64_t object = 0;
    unsigned type = 0;      // entry type (S35 §4.2): mode file type >> 12; 0 unknown
    uint64_t cookie = 0;    // resumes after this entry
};

// Owner policy for one dataset: DSL properties and pool state (S20).
struct FsParams {
    uint64_t poolVersion = 5000;
    uint32_t recordsize = 131072;
    uint32_t dnodeSize = 512;      // dnodesize: legacy 512, auto 1024, else the size
    unsigned xattr = 2;            // 0 off, 1 dir, 2 sa
    unsigned aclmode = 0;          // S36 §3.5
    unsigned aclinherit = 4;
    bool readOnly = false;
    bool project = false;          // project accounting enabled for the object set (S37 §3.3)
    bool largeBlocks = false;      // large_blocks enabled (recordsize > 128 KiB)
    std::function<uint64_t()> txg; // the open txg (generation numbers, S33 §5.6.2)
    std::function<Timespec()> now; // current time
};

// zfs create: the filesystem contents of S33 §5.2.
struct MkfsOptions {
    uint64_t version = 5;          // ZPL version (S33 §4.1)
    uint64_t normalization = 0, utf8only = 0, casesensitivity = 0;
    bool storeDefaultQuotas = true;   // release 2.4 writers store the six default…quota entries
    uint32_t uid = 0, gid = 0;
    uint32_t dnodeSize = 512;
    bool project = false;
    uint64_t txg = 0;
    Timespec now;
};
Result<void> mkfs(write::ObjectWriter& os, const MkfsOptions& o);

// Request kinds of S35 §4.3.
enum class NameMatch { Ordinary, CaseInsensitive, ExactCase };

struct CreateArgs {
    uint64_t mode = kIfReg | 0644;   // file type and permissions
    uint64_t uid = 0, gid = 0;       // POSIX ids or FUIDs (S36 §5.1)
    uint64_t rdev = 0;               // devices
    std::string target;              // symbolic links
    const std::vector<Ace>* acl = nullptr;   // supplied ACL (SMB security descriptor)
    uint64_t aclWideFlags = 0;       // protected/defaulted/auto-inherit of a supplied ACL
    uint64_t dosFlags = 0;           // initial zflag::kSettable bits
    std::optional<Timespec> crtime, mtime, atime, ctime;
    NameMatch match = NameMatch::Ordinary;   // duplicate check (S35 §5.4 step 2)
    // Intent-log replay (S17 §5.5.1): object number, dnode slots and
    // generation recorded in the log.
    uint64_t forceObject = 0;
    uint8_t forceSlots = 0;
    uint64_t forceGen = 0;
};

struct SetAttr {
    std::optional<uint64_t> mode, uid, gid, size, projid;
    std::optional<uint64_t> flags;   // new values of the zflag::kSettable bits
    std::optional<Timespec> atime, mtime, ctime, crtime;
};

struct AclInfo {
    std::vector<Ace> aces;
    uint64_t flags = 0;   // the object's ACL-related flags (S36 §3.4)
    bool present = true;  // false: the object has no ACL attributes (S36 Q1)
};


// Quota kinds (S37 §2.4) in master-node order.
enum class QuotaKind { User, Group, Project, UserObj, GroupObj, ProjectObj };
const char* quotaEntryName(QuotaKind k);   // "userquota@", ...

// Rename flags.
constexpr unsigned kRenameNoReplace = 1, kRenameExchange = 2;

class Filesystem {
public:
    static Result<std::unique_ptr<Filesystem>> open(write::ObjectWriter& os, const FsParams& params);

    write::ObjectWriter& objects() { return m_os; }
    const FsParams& params() const { return m_params; }
    void setParams(const FsParams& p) { m_params = p; }
    uint64_t root() const { return m_root; }
    uint64_t version() const { return m_version; }
    uint64_t casesensitivity() const { return m_cs; }
    uint64_t normalization() const { return m_norm; }
    uint64_t utf8only() const { return m_utf8; }
    uint64_t dirflags() const { return m_dirflags; }
    bool usesSa() const { return m_sa; }
    uint64_t deleteQueue() const { return m_deleteQueue; }
    uint64_t sharesDir() const { return m_shares; }
    // Writes need the open txg; readers may pass a writer-less ObjectWriter.
    bool writable() const { return !m_params.readOnly; }

    // --- reading -------------------------------------------------------
    Result<Attr> getattr(uint64_t obj);
    // Lookup of one name (S35 §5.3); "." and ".." included.  `stored`
    // receives the name as stored.  ".zfs" is not handled here.
    Result<uint64_t> lookup(uint64_t dir, const std::string& name, NameMatch match = NameMatch::Ordinary,
                            std::string* stored = nullptr);
    // Entries after `cookie` (0 = from the start), in ZAP order; stops when
    // fn returns false.  "." and ".." are not listed.
    Result<void> readdir(uint64_t dir, uint64_t cookie, const std::function<bool(const DirEntry&)>& fn);
    Result<uint64_t> entryCount(uint64_t dir);
    // Data of a regular file; returns the bytes read (short at end of file).
    Result<size_t> read(uint64_t obj, uint64_t offset, std::span<uint8_t> out);
    Result<std::string> readlink(uint64_t obj);
    // Allocated (non-hole) ranges of a file within [offset, offset+len).
    Result<std::vector<std::pair<uint64_t, uint64_t>>> allocatedRanges(uint64_t obj, uint64_t offset, uint64_t len);
    // Extended attributes (S38 §4.1): names as stored, SA first.
    Result<std::vector<std::string>> listXattrs(uint64_t obj);
    Result<std::vector<uint8_t>> getXattr(uint64_t obj, const std::string& name);
    Result<AclInfo> getAcl(uint64_t obj);
    // FUID table (S36 §5.2): the domain of an index ("" when unknown).
    Result<std::string> fuidDomain(uint32_t index);
    // Quotas and usage (S37 §2.2, §2.4): the limit set for an identity
    // (nullopt: none; the default limit then applies), the default limit
    // (0 = none), and the used value as last synced.
    Result<std::optional<uint64_t>> quota(QuotaKind k, uint64_t id);
    uint64_t defaultQuota(QuotaKind k) const { return m_defaultQuota[size_t(k)]; }
    Result<uint64_t> used(QuotaKind k, uint64_t id);

    // --- writing (each call is one operation in the open txg) ----------
    Result<uint64_t> create(uint64_t dir, const std::string& name, const CreateArgs& args);
    Result<void> unlink(uint64_t dir, const std::string& name, NameMatch match = NameMatch::Ordinary);
    Result<void> rmdir(uint64_t dir, const std::string& name, NameMatch match = NameMatch::Ordinary);
    Result<void> rename(uint64_t sdir, const std::string& sname, uint64_t tdir, const std::string& tname, unsigned flags = 0,
                        NameMatch match = NameMatch::Ordinary);
    Result<void> link(uint64_t dir, const std::string& name, uint64_t obj);
    Result<size_t> write(uint64_t obj, uint64_t offset, std::span<const uint8_t> data);
    Result<void> truncate(uint64_t obj, uint64_t size);
    // Punches a hole (zeros) without changing the size.
    Result<void> punchHole(uint64_t obj, uint64_t offset, uint64_t len);
    Result<void> setattr(uint64_t obj, const SetAttr& s);
    // flags: 0 any, 1 create only, 2 replace only.
    Result<void> setXattr(uint64_t obj, const std::string& name, std::span<const uint8_t> value, int flags = 0);
    Result<void> removeXattr(uint64_t obj, const std::string& name);
    Result<void> setAcl(uint64_t obj, const std::vector<Ace>& aces, std::optional<uint64_t> aclWideFlags);
    // Sets (limit > 0) or removes (0) a quota (S37 §2.4).
    Result<void> setQuota(QuotaKind k, uint64_t id, uint64_t limit);
    // The FUID table index of a domain, adding it when `create` (S36 §5.2).
    Result<uint32_t> fuidIndex(const std::string& domain, bool create);
    // TX_MKXATTR replay: the xattr directory of `file` as object `obj`.
    Result<void> replayMkxattr(uint64_t file, uint64_t obj, uint8_t slots, uint64_t gen, uint64_t mode, uint64_t uid,
                               uint64_t gid, const Timespec& crtime);
    // Frees queued objects (S33 §5.4); returns how many were freed.
    Result<size_t> drainDeleteQueue(size_t max);

    // --- checks (tests, fsck) --------------------------------------------
    struct CheckReport {
        std::vector<std::string> problems;
        uint64_t objects = 0, files = 0, dirs = 0;
        std::map<std::string, uint64_t> userSpace, groupSpace, projectSpace, userObjs, groupObjs, projectObjs;
    };
    // Walks every object: link counts, directory sizes, parents, entry
    // types, the delete-queue invariant, ACL flags, SA layout rules, and
    // (when the set keeps accounting) the used objects against the sums.
    Result<CheckReport> check();

    // Internal (fs_*.cpp).
    struct Znode;

private:
    Filesystem(write::ObjectWriter& os, FsParams p) : m_os(os), m_params(std::move(p)) {}
    Result<void> load();

    // znodes
    Result<Znode> loadZnode(uint64_t obj);
    Result<void> storeZnode(Znode& z);
    Result<Attr> attrOf(const Znode& z);
    Result<std::vector<Ace>> aclOf(const Znode& z, bool* present = nullptr);
    Result<void> putAcl(Znode& z, const std::vector<Ace>& aces);
    Result<void> convertLegacy(Znode& z);

    // directories
    Result<void> checkDirWritable(const Znode& dir);
    Result<std::optional<std::pair<std::string, uint64_t>>> dirFind(uint64_t dir, const std::string& name, NameMatch m);
    Result<void> dirAdd(uint64_t dir, const std::string& name, uint64_t obj, uint64_t mode);
    Result<void> dirRemove(uint64_t dir, const std::string& storedName);
    Result<void> validateName(uint64_t dir, const std::string& name);
    Result<void> touchDir(Znode& dir, int64_t sizeDelta, int64_t linkDelta, const Timespec& now);

    // object life cycle
    Result<uint64_t> allocZnode(const Znode& parent, uint64_t mode, uint64_t uid, uint64_t gid, uint64_t rdev,
                                const std::string& target, const std::vector<Ace>* acl, uint64_t aclWide,
                                uint64_t dosFlags, bool xattrDir, uint64_t parentForAttr,
                                const std::optional<Timespec>& crtime, const std::optional<Timespec>& mtime,
                                const std::optional<Timespec>& atime);
    Result<void> dropLink(Znode& z, bool isDir, const Timespec& now);
    Result<void> freeObject(uint64_t obj);
    Result<void> queueAdd(uint64_t obj);
    Result<void> queueRemove(uint64_t obj);

    // xattrs
    Result<std::optional<NvList>> saXattrs(const Znode& z);
    Result<uint64_t> xattrDir(Znode& z, bool create);

    Timespec now() const;
    uint64_t txg() const;
    bool fuids() const { return m_version >= 3 && m_params.poolVersion >= 9; }
    uint32_t newDnodeSlots() const;
    Result<void> requireWritable() const;

    write::ObjectWriter& m_os;
    FsParams m_params;
    uint64_t m_version = 5, m_root = 0, m_deleteQueue = 0, m_saMaster = 0, m_shares = 0, m_fuidObj = 0;
    uint64_t m_norm = 0, m_utf8 = 0, m_cs = 0, m_dirflags = 0;
    bool m_sa = true;
    SaTable m_table;
    std::vector<std::string> m_fuidDomains;   // index − 1 -> domain
    bool m_fuidLoaded = false;
    std::array<uint64_t, 6> m_quotaObj{}, m_defaultQuota{};
    // EDQUOT when an identity's used value has reached its limit (S37 §4.4).
    Result<void> checkQuota(uint64_t uid, uint64_t gid, uint64_t projid, bool objects);
public:
    // Intent-log replay: no quota checks (S37 §4.4).
    void setReplaying(bool on) { m_replaying = on; }
private:
    bool m_replaying = false;
    Result<void> loadFuids();
    Result<void> storeFuids();
    struct Force {   // replay overrides for the next allocZnode
        uint64_t object = 0, gen = 0;
        uint8_t slots = 0;
        std::optional<Timespec> ctime;
    } m_force;
};

// version, normalization, utf8only or casesensitivity of a filesystem.
inline std::optional<uint64_t> masterNodeProperty(const Filesystem& fs, const std::string& prop) {
    if (prop == "version") return fs.version();
    if (prop == "normalization") return fs.normalization();
    if (prop == "utf8only") return fs.utf8only();
    if (prop == "casesensitivity") return fs.casesensitivity();
    return std::nullopt;
}

// A read-only ObjectWriter over a dmu::ObjectSet (snapshots, read-only
// imports): reads, bonus, info and spill; every change is UZFS_EROFS.
std::unique_ptr<write::ObjectWriter> readOnlyObjects(dmu::ObjectSet& os);

// The intent-log state of a filesystem head (S17 §2.3, §4): whether it
// holds records that were never replayed.  A writer without replay must not
// modify such a dataset (S17 §5.5, §5.7).
struct IntentLogState {
    bool empty = true;          // header all zero
    bool claimed = false;       // claim txg ≠ 0
    bool replayNeeded = false;  // flag 0x1
    uint64_t records = 0;       // valid records found on the chain (unclaimed logs)
    uint64_t blocks = 0;
    std::string detail;
};
// readRaw returns the lsize bytes at the pointer's DVA without checksum
// verification (log blocks carry embedded checksums, S02 §6.5).
Result<IntentLogState> inspectIntentLog(const std::function<Result<std::vector<uint8_t>>(const format::BlockPointer&)>& readRaw,
                                        std::span<const uint8_t> header, ByteOrder order, uint64_t lastSyncedTxg);

} // namespace userzfs::zpl
