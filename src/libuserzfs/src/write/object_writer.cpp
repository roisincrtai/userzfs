// object_writer.cpp — milestone M3 (W2).  Not implemented yet.
#include "object_writer.h"

namespace userzfs::write {
Result<format::BlockPointer> BlockWriter::write(std::span<const uint8_t>, const Params&, uint64_t) {
    return makeError(UZFS_ENOTSUP, "block writer not implemented yet");
}
void BlockWriter::free(const format::BlockPointer&, uint64_t) {}
Result<std::unique_ptr<WritableObjectSet>> WritableObjectSet::create(uint64_t, dmu::BlockReader&) {
    return makeError(UZFS_ENOTSUP, "writable object sets not implemented yet");
}
Result<std::unique_ptr<WritableObjectSet>> WritableObjectSet::open(const format::BlockPointer&, dmu::BlockReader&) {
    return makeError(UZFS_ENOTSUP, "writable object sets not implemented yet");
}
} // namespace userzfs::write
