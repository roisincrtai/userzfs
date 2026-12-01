// security.h — SIDs and self-relative security descriptors [MS-DTYP 2.4].
#pragma once

#include "wire.h"

#include "smbfs/vfs.h"

#include <string>

namespace userzfs::smb {

// "S-1-5-21-…" <-> binary SID. appendSid returns false for malformed text.
bool appendSid(Bytes& out, const std::string& sid);
bool parseSid(const uint8_t* p, size_t len, std::string& sid, size_t& used);

// Self-relative descriptor holding the parts selected by `which`
// (OWNER/GROUP/DACL/SACL_SECURITY_INFORMATION bits).
Bytes encodeSecurityDescriptor(const VfsSecurity& sec, uint32_t which);
// Parses a self-relative descriptor; `present` receives the parts it holds.
bool decodeSecurityDescriptor(const uint8_t* p, size_t len, VfsSecurity& sec, uint32_t& present);

} // namespace userzfs::smb
