// objtype.h — object-type values and their properties (spec S10 §3).
//
// A type byte is either a legacy value (0 … 53, properties from a table) or a
// "new-style" value with bit 7 set that encodes its properties directly.
#pragma once

#include <cstdint>
#include <string>

namespace userzfs::format {

// Byteswap classes (S10 §3.2): how a level-0 block's integers are laid out.
enum class ByteswapClass : uint8_t {
    Uint8 = 0, Uint16 = 1, Uint32 = 2, Uint64 = 3, Zap = 4,
    Dnode = 5, Objset = 6, Znode = 7, OldAcl = 8, Acl = 9,
};

// Legacy type values used by the engine itself (S10 §3.4).
namespace objtype {
constexpr uint8_t kNone = 0;
constexpr uint8_t kObjectDirectory = 1;
constexpr uint8_t kDnode = 10;
constexpr uint8_t kObjset = 11;
} // namespace objtype

struct ObjectTypeInfo {
    bool valid = false;
    ByteswapClass byteswap = ByteswapClass::Uint8;
    bool metadata = false;
    bool encrypted = false;     // level-0 blocks are encrypted in encrypted datasets
    const char* name = "invalid";   // the name zdb prints
};

// Properties of a type byte (S10 §4.6).  `valid` is false for 54 … 127 and
// for new-style values whose class is ≥ 10.
ObjectTypeInfo objectTypeInfo(uint8_t type);

inline bool isValidObjectType(uint8_t type) { return objectTypeInfo(type).valid; }

// Name for diagnostics; unknown values print as "type <n>".
std::string objectTypeName(uint8_t type);

} // namespace userzfs::format
