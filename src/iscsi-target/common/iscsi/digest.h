// digest.h — MD5 (RFC 1321, for iSCSI CHAP), SHA-256 (FIPS 180-4, for
// device identifiers) and a secure random source.
#pragma once

#include <cstddef>
#include <cstdint>

namespace uzfs_iscsi {

constexpr size_t kMd5DigestLength = 16;

// Computes the MD5 digest of `len` bytes at `data` into `out` (16 bytes).
void md5(const void* data, size_t len, uint8_t out[kMd5DigestLength]);

constexpr size_t kSha256DigestLength = 32;

// Computes the SHA-256 digest of `len` bytes at `data` into `out` (32 bytes).
void sha256(const void* data, size_t len, uint8_t out[kSha256DigestLength]);

// Fills `buf` with `len` cryptographically secure random bytes.
void secureRandomBytes(void* buf, size_t len);

// Returns a uniformly distributed random value in [0, upperBound).
uint32_t secureRandomUniform(uint32_t upperBound);

} // namespace uzfs_iscsi
