// objtype.cpp — the object-type table of S10 §3.4 and the new-style encoding
// of S10 §3.5.
#include "objtype.h"

#include <array>

namespace userzfs::format {
namespace {

using B = ByteswapClass;

struct Row {
    const char* name;
    ByteswapClass byteswap;
    bool metadata;
    bool encrypted;
};

// S10 §3.4, indexed by type value.  M = metadata, E = encrypted.
constexpr std::array<Row, 54> kLegacy = {{
    {"unallocated", B::Uint8, true, false},
    {"object directory", B::Zap, true, false},
    {"object array", B::Uint64, true, false},
    {"packed nvlist", B::Uint8, true, false},
    {"packed nvlist size", B::Uint64, true, false},
    {"bpobj", B::Uint64, true, false},
    {"bpobj header", B::Uint64, true, false},
    {"SPA space map header", B::Uint64, true, false},
    {"SPA space map", B::Uint64, true, false},
    {"ZIL intent log", B::Uint64, true, true},
    {"DMU dnode", B::Dnode, true, true},                       // 10
    {"DMU objset", B::Objset, true, false},
    {"DSL directory", B::Uint64, true, false},
    {"DSL directory child map", B::Zap, true, false},
    {"DSL dataset snap map", B::Zap, true, false},
    {"DSL props", B::Zap, true, false},
    {"DSL dataset", B::Uint64, true, false},
    {"ZFS znode", B::Znode, true, false},
    {"ZFS V0 ACL", B::OldAcl, true, true},
    {"ZFS plain file", B::Uint8, false, true},
    {"ZFS directory", B::Zap, true, true},                     // 20
    {"ZFS master node", B::Zap, true, false},
    {"ZFS delete queue", B::Zap, true, true},
    {"zvol object", B::Uint8, false, true},
    {"zvol prop", B::Zap, true, false},
    {"other uint8[]", B::Uint8, false, true},
    {"other uint64[]", B::Uint64, false, true},
    {"other ZAP", B::Zap, true, false},
    {"persistent error log", B::Zap, true, false},
    {"SPA history", B::Uint8, true, false},
    {"SPA history offsets", B::Uint64, true, false},           // 30
    {"Pool properties", B::Zap, true, false},
    {"DSL permissions", B::Zap, true, false},
    {"ZFS ACL", B::Acl, true, true},
    {"ZFS SYSACL", B::Uint8, true, true},
    {"FUID table", B::Uint8, true, true},
    {"FUID table size", B::Uint64, true, false},
    {"DSL dataset next clones", B::Zap, true, false},
    {"scan work queue", B::Zap, true, false},
    {"ZFS user/group/project used", B::Zap, true, true},
    {"ZFS user/group/project quota", B::Zap, true, true},      // 40
    {"snapshot refcount tags", B::Zap, true, false},
    {"DDT ZAP algorithm", B::Zap, true, false},
    {"DDT statistics", B::Zap, true, false},
    {"System attributes", B::Uint8, true, true},
    {"SA master node", B::Zap, true, true},
    {"SA attr registration", B::Zap, true, true},
    {"SA attr layouts", B::Zap, true, true},
    {"scan translations", B::Zap, true, false},
    {"deduplicated block", B::Uint8, false, true},
    {"DSL deadlist map", B::Zap, true, false},                 // 50
    {"DSL deadlist map hdr", B::Uint64, true, false},
    {"DSL dir clones", B::Zap, true, false},
    {"bpobj subobj", B::Uint64, true, false},
}};

// zdb prints a new-style type by its byteswap class name (S10 §3.2).
constexpr std::array<const char*, 10> kClassNames = {
    "uint8", "uint16", "uint32", "uint64", "zap", "dnode", "objset", "znode", "oldacl", "acl"};

} // namespace

ObjectTypeInfo objectTypeInfo(uint8_t type) {
    ObjectTypeInfo info;
    if (type < kLegacy.size()) {
        const Row& r = kLegacy[type];
        info = {true, r.byteswap, r.metadata, r.encrypted, r.name};
    } else if ((type & 0x80) && (type & 0x1f) < 10) {
        // New style (S10 §3.5): bit 6 metadata, bit 5 encrypted, bits 0–4 class.
        unsigned cls = type & 0x1f;
        info = {true, ByteswapClass(cls), (type & 0x40) != 0, (type & 0x20) != 0, kClassNames[cls]};
    }
    return info;
}

std::string objectTypeName(uint8_t type) {
    ObjectTypeInfo info = objectTypeInfo(type);
    return info.valid ? std::string(info.name) : "type " + std::to_string(type);
}

} // namespace userzfs::format
