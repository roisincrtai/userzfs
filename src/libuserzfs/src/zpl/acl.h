// acl.h — NFSv4-style ACLs of filesystem objects (spec S36): ACE formats,
// the ACL built from a mode, the mode derived from an ACL, inheritance at
// creation, chmod, and the ACL-wide object flags.
#pragma once

#include "../codec/byteorder.h"
#include "../util/result.h"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace userzfs::zpl {

using codec::ByteOrder;

// ACE types, flags and masks (S36 §3).
namespace ace {
constexpr uint16_t kAllow = 0, kDeny = 1;
constexpr uint16_t kFileInherit = 0x1, kDirInherit = 0x2, kNoPropagate = 0x4, kInheritOnly = 0x8,
                   kSuccessful = 0x10, kFailed = 0x20, kIdentifierGroup = 0x40, kInherited = 0x80,
                   kOwner = 0x1000, kGroup = 0x2000, kEveryone = 0x4000;
constexpr uint16_t kKindMask = 0x7040;
constexpr uint16_t kKindOwner = 0x1000, kKindGroup = 0x2040, kKindEveryone = 0x4000, kKindUser = 0, kKindNamedGroup = 0x40;
constexpr uint16_t kInheritBits = kFileInherit | kDirInherit | kNoPropagate | kInheritOnly;
constexpr uint32_t kReadData = 0x1, kWriteData = 0x2, kAppendData = 0x4, kReadNamedAttrs = 0x8,
                   kWriteNamedAttrs = 0x10, kExecute = 0x20, kDeleteChild = 0x40, kReadAttributes = 0x80,
                   kWriteAttributes = 0x100, kDelete = 0x10000, kReadAcl = 0x20000, kWriteAcl = 0x40000,
                   kWriteOwner = 0x80000, kSynchronize = 0x100000;
constexpr uint32_t kAllDefined = 0x001F01FF;
} // namespace ace

// ACL-related object flags in ZPL_FLAGS (S36 §3.4).
namespace pflag {
constexpr uint64_t kXattr = 0x1, kInheritAce = 0x2, kAclTrivial = 0x4, kAclObjAce = 0x8, kAclProtected = 0x10,
                   kAclDefaulted = 0x20, kAclAutoInherit = 0x40, kNoExecsDenied = 0x100;
constexpr uint64_t kAclWide = kInheritAce | kAclTrivial | kAclObjAce | kAclProtected | kAclDefaulted | kAclAutoInherit;
} // namespace pflag

struct Ace {
    uint16_t type = 0;
    uint16_t flags = 0;
    uint32_t mask = 0;
    uint64_t who = 0;   // FUID (S36 §5.1); unused for owner@/group@/everyone@
    std::array<uint8_t, 16> objectType{}, inheritedObjectType{};   // object ACEs (types 5–8)
    uint16_t kind() const { return flags & ace::kKindMask; }
    bool abstractKind() const {
        const uint16_t k = kind();
        return k == ace::kKindOwner || k == ace::kKindGroup || k == ace::kKindEveryone;
    }
    bool operator==(const Ace&) const = default;
};

// S36 §4.1, §4.2.
size_t aceSize(const Ace& a);
bool aceValid(const Ace& a);

// FUID-format ACEs (S36 §2.1), packed.  Parsing stops at the stored length.
std::vector<Ace> parseFuidAces(std::span<const uint8_t> bytes, uint64_t count, ByteOrder order);
std::vector<uint8_t> encodeFuidAces(const std::vector<Ace>& aces, ByteOrder order);
// Old-format ACEs (S36 §2.2), converted to the FUID form (who = POSIX id).
std::vector<Ace> parseV0Aces(std::span<const uint8_t> bytes, uint64_t count, ByteOrder order);

// The mode ACL of S36 §4.3, with `preserved` entries in position 4.
std::vector<Ace> modeAcl(uint64_t mode, bool isDir, const std::vector<Ace>& preserved = {});
uint32_t modeAclGroupMask(uint64_t mode, bool isDir);   // the `group` closing mask (trim)
bool aclTrivial(const std::vector<Ace>& aces);

// The mode derived from an ACL (S36 §4.4) and the no-execs-denied hint.
struct DerivedMode {
    uint64_t mode = 0;
    bool noExecsDenied = false;
};
DerivedMode modeFromAcl(const std::vector<Ace>& aces, uint64_t owner, uint64_t group, uint64_t mode);

// Object kinds for inheritance.
enum class ObjKind { Regular, Directory, Symlink, Other };

// The ACL of a new object (S36 §4.6).
struct NewAcl {
    std::vector<Ace> aces;
    uint64_t mode = 0;      // permission bits after derivation (with the type bits of the requested mode)
    uint64_t flags = 0;     // ACL-wide bits and no_execs_denied
};
NewAcl inheritAcl(const std::vector<Ace>& parentAces, uint64_t parentFlags, bool parentIsXattrDir, ObjKind kind,
                  uint64_t mode, unsigned aclinherit, unsigned aclmode, uint64_t owner, uint64_t group);
// An ACL supplied by the creator (SMB security descriptor), S36 §4.6 first case.
NewAcl suppliedAcl(const std::vector<Ace>& aces, uint64_t aclWideFlags, bool isDir, uint64_t mode, uint64_t owner,
                   uint64_t group);

// chmod (S36 §4.7): the new ACL for mode m.  UZFS_EPERM for aclmode
// restricted on a non-trivial ACL.
Result<std::vector<Ace>> chmodAcl(const std::vector<Ace>& aces, uint64_t trivialFlag, uint64_t mode, bool isDir,
                                  unsigned aclmode);

// The ACL-wide flags after an ACL is replaced (S36 §4.8 step 3) plus
// no_execs_denied; `keep` holds the protected/defaulted/auto-inherit bits.
uint64_t aclFlags(const std::vector<Ace>& aces, bool isDir, uint64_t keep, bool noExecsDenied);

// Validation of an ACL set through the interface (S36 §4.2).
Result<void> validateAcl(const std::vector<Ace>& aces);

} // namespace userzfs::zpl
