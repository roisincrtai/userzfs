// zap_writer.cpp — milestone M3 (W3).  Not implemented yet.
#include "zap_writer.h"

namespace userzfs::zap {
Result<uint64_t> ZapWriter::create(write::ObjectWriter&, uint8_t, uint64_t) { return makeError(UZFS_ENOTSUP, "not implemented yet"); }
Result<void> ZapWriter::createAt(write::ObjectWriter&, uint64_t, uint8_t, uint64_t) { return makeError(UZFS_ENOTSUP, "not implemented yet"); }
Result<void> ZapWriter::setUint64(const std::string&, uint64_t) { return makeError(UZFS_ENOTSUP, "not implemented yet"); }
Result<void> ZapWriter::setArray(const std::string&, uint8_t, std::span<const uint64_t>) { return makeError(UZFS_ENOTSUP, "not implemented yet"); }
Result<void> ZapWriter::setString(const std::string&, const std::string&) { return makeError(UZFS_ENOTSUP, "not implemented yet"); }
Result<void> ZapWriter::remove(const std::string&) { return makeError(UZFS_ENOTSUP, "not implemented yet"); }
} // namespace userzfs::zap
