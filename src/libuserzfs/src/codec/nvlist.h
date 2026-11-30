// nvlist.h — name/value lists and their packed encodings (spec S01).
#pragma once

#include "byteorder.h"
#include "../util/result.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace userzfs::codec {

// Type codes (S01 §2).
enum class NvType : int32_t {
    Unknown = 0,
    Boolean = 1,
    Byte = 2,
    Int16 = 3,
    Uint16 = 4,
    Int32 = 5,
    Uint32 = 6,
    Int64 = 7,
    Uint64 = 8,
    String = 9,
    ByteArray = 10,
    Int16Array = 11,
    Uint16Array = 12,
    Int32Array = 13,
    Uint32Array = 14,
    Int64Array = 15,
    Uint64Array = 16,
    StringArray = 17,
    HrTime = 18,
    NvList = 19,
    NvListArray = 20,
    BooleanValue = 21,
    Int8 = 22,
    Uint8 = 23,
    BooleanArray = 24,
    Int8Array = 25,
    Uint8Array = 26,
    Double = 27,
};

enum class NvEncoding : uint8_t { Native = 0, Xdr = 1 };

constexpr uint32_t kNvUniqueName = 0x1;
constexpr uint32_t kNvUniqueNameType = 0x2;
constexpr int kNvMaxDepth = 32;

class NvList;

// A value. Integer scalars are kept widened (signed in `int64_t`, unsigned in
// `uint64_t`); the pair's NvType records the encoded width.
using NvValue = std::variant<std::monostate,             // Boolean
                             int64_t,                    // signed scalars, BooleanValue, HrTime
                             uint64_t,                   // unsigned scalars, Byte
                             double,                     // Double
                             std::string,                // String
                             std::vector<int64_t>,       // signed arrays, BooleanArray
                             std::vector<uint64_t>,      // unsigned arrays (not bytes)
                             std::vector<uint8_t>,       // ByteArray, Uint8Array
                             std::vector<std::string>,   // StringArray
                             std::shared_ptr<NvList>,    // NvList
                             std::vector<NvList>>;       // NvListArray

struct NvPair {
    std::string name;
    NvType type = NvType::Unknown;
    NvValue value;
};

class NvList {
public:
    explicit NvList(uint32_t flags = kNvUniqueName) : m_flags(flags) {}

    uint32_t flags() const { return m_flags; }
    void setFlags(uint32_t f) { m_flags = f; }
    const std::vector<NvPair>& pairs() const { return m_pairs; }
    bool empty() const { return m_pairs.empty(); }
    size_t size() const { return m_pairs.size(); }

    // Adding a pair. With kNvUniqueName an existing pair of the same name is
    // replaced; with kNvUniqueNameType one of the same name and type.
    void add(NvPair pair);
    void addBoolean(std::string name);
    void addBooleanValue(std::string name, bool v);
    void addUint64(std::string name, uint64_t v);
    void addInt64(std::string name, int64_t v);
    void addUint32(std::string name, uint32_t v);
    void addInt32(std::string name, int32_t v);
    void addString(std::string name, std::string v);
    void addNvList(std::string name, NvList v);
    void addNvListArray(std::string name, std::vector<NvList> v);
    void addUint64Array(std::string name, std::vector<uint64_t> v);
    void addStringArray(std::string name, std::vector<std::string> v);
    void addByteArray(std::string name, std::vector<uint8_t> v);
    bool remove(std::string_view name);

    // Lookups return nothing when the name is absent or has another type.
    const NvPair* find(std::string_view name) const;
    bool has(std::string_view name) const { return find(name) != nullptr; }
    std::optional<uint64_t> getUint64(std::string_view name) const;
    std::optional<int64_t> getInt64(std::string_view name) const;
    std::optional<std::string> getString(std::string_view name) const;
    const NvList* getNvList(std::string_view name) const;
    const std::vector<NvList>* getNvListArray(std::string_view name) const;
    const std::vector<uint64_t>* getUint64Array(std::string_view name) const;

    bool operator==(const NvList& other) const;

private:
    uint32_t m_flags;
    std::vector<NvPair> m_pairs;
};

// Packs `list` with the given encoding. Native encoding uses `order`; XDR is
// always big-endian and records `order` in the header's endian byte.
Result<std::vector<uint8_t>> nvPack(const NvList& list, NvEncoding encoding,
                                   ByteOrder order = hostByteOrder());

// Unpacks a packed nvlist (either encoding, either byte order). Trailing
// bytes after the list's end marker are ignored (packed areas are padded).
Result<NvList> nvUnpack(std::span<const uint8_t> data);

// Native in-memory size of a pair (S01 §5.3); also the XDR "decoded size".
size_t nvNativePairSize(const NvPair& pair);

} // namespace userzfs::codec
