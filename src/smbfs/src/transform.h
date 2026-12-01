// transform.h — SMB2/3 message integrity and confidentiality [MS-SMB2
// 3.1.4.1–3.1.4.3]: key derivation, signatures (HMAC-SHA256, AES-CMAC,
// AES-GMAC) and the TRANSFORM_HEADER encryption (AES-CCM/GCM, 128/256).
#pragma once

#include "crypto.h"
#include "wire.h"

namespace userzfs::smb {

struct SmbKeys {
    Bytes signing, application, encryption, decryption;  // server view: encryption = server-to-client
};

// Derives the session keys. `preauth` (64 bytes) is used for 3.1.1.
SmbKeys deriveSmbKeys(uint16_t dialect, uint16_t cipherId, const uint8_t sessionKey[16], const uint8_t* preauth);

// Signing state for one session.
struct Signer {
    uint16_t dialect = 0;
    uint16_t algorithm = 0;  // kSignHmacSha256 / kSignAesCmac / kSignAesGmac (3.1.1)
    Bytes key;
    crypto::AesCmac cmac;
    crypto::AesGcm gmac;
    void init(uint16_t dialect, uint16_t algorithm, const Bytes& key);
    // Signature over one message (header + body, padding included); the
    // signature field counts as zero.
    void sign(const uint8_t* msg, size_t len, bool fromServer, uint8_t out[16]) const;
};

// Encryption state for one direction of one session.
struct Cipher {
    uint16_t cipherId = 0;
    crypto::AesGcm gcm;
    crypto::AesCcm ccm;
    void init(uint16_t cipherId, const Bytes& key);
    size_t nonceLen() const;
    // Builds TRANSFORM_HEADER + ciphertext; `nonce` holds nonceLen() bytes.
    Bytes encrypt(const uint8_t* nonce, uint64_t sessionId, const uint8_t* plain, size_t len) const;
    // Decrypts a transform message; false when it does not authenticate.
    bool decrypt(const uint8_t* msg, size_t len, Bytes& plain) const;
};

} // namespace userzfs::smb
