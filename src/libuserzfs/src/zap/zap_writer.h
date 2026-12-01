// zap_writer.h — creating and updating ZAP objects (spec S11).
#pragma once

#include "../write/object_writer.h"
#include "zap.h"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace userzfs::zap {

class ZapWriter {
public:
    // Creates a new ZAP object (a micro ZAP; S11 object type `type`, e.g. 1
    // object directory, 13 child map, 21 pool props...).  Returns its number.
    static Result<uint64_t> create(write::ObjectWriter& os, uint8_t type, uint64_t normFlags = 0);
    // Makes object `object` (already created with `type`) an empty micro ZAP.
    static Result<void> createAt(write::ObjectWriter& os, uint64_t object, uint8_t type, uint64_t normFlags = 0);

    ZapWriter(write::ObjectWriter& os, uint64_t object) : m_os(os), m_object(object) {}

    // Adds or replaces an entry.  uint64 values with a name that fits a micro
    // ZAP stay micro; anything else converts the object to a fat ZAP (S11).
    Result<void> setUint64(const std::string& name, uint64_t value);
    Result<void> setArray(const std::string& name, uint8_t intSize, std::span<const uint64_t> values);
    Result<void> setString(const std::string& name, const std::string& value);   // intSize 1, NUL included
    Result<void> remove(const std::string& name);   // UZFS_ENOENT if absent

private:
    write::ObjectWriter& m_os;
    uint64_t m_object;
};

} // namespace userzfs::zap
