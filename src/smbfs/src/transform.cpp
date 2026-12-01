// transform.cpp — SMB2/3 key derivation, signing and encryption.

#include "transform.h"

#include "smb2.h"

#include <cstring>

namespace userzfs::smb {

using namespace crypto;

namespace {
bool cipher256(uint16_t c) { return c == kCipherAes256Ccm || c == kCipherAes256Gcm; }
bool cipherGcm(uint16_t c) { return c == kCipherAes128Gcm || c == kCipherAes256Gcm; }
} // namespace

SmbKeys deriveSmbKeys(uint16_t dialect, uint16_t cipherId, const uint8_t key[16], const uint8_t* preauth) {
    SmbKeys k;
    if (dialect < kDialect300) {
        k.signing.assign(key, key + 16);
        return k;
    }
    uint32_t encBits = cipher256(cipherId) ? 256 : 128;
    if (dialect == kDialect311) {
        k.signing = kdfCounterSha256(key, 16, "SMBSigningKey", 14, preauth, 64, 128);
        k.application = kdfCounterSha256(key, 16, "SMBAppKey", 10, preauth, 64, 128);
        k.encryption = kdfCounterSha256(key, 16, "SMBS2CCipherKey", 16, preauth, 64, encBits);
        k.decryption = kdfCounterSha256(key, 16, "SMBC2SCipherKey", 16, preauth, 64, encBits);
    } else {
        k.signing = kdfCounterSha256(key, 16, "SMB2AESCMAC", 12, "SmbSign", 8, 128);
        k.application = kdfCounterSha256(key, 16, "SMB2APP", 8, "SmbRpc", 7, 128);
        k.encryption = kdfCounterSha256(key, 16, "SMB2AESCCM", 11, "ServerOut", 10, 128);
        k.decryption = kdfCounterSha256(key, 16, "SMB2AESCCM", 11, "ServerIn ", 10, 128);
    }
    return k;
}

void Signer::init(uint16_t d, uint16_t alg, const Bytes& k) {
    dialect = d;
    algorithm = d == kDialect311 ? alg : (d >= kDialect300 ? kSignAesCmac : kSignHmacSha256);
    key = k;
    if (algorithm == kSignAesCmac) cmac.setKey(key.data(), key.size());
    if (algorithm == kSignAesGmac) gmac.setKey(key.data(), key.size());
}

void Signer::sign(const uint8_t* msg, size_t len, bool fromServer, uint8_t out[16]) const {
    static const uint8_t zero16[16] = {};
    const void* parts[3] = {msg, zero16, msg + 64};
    size_t lens[3] = {48, 16, len - 64};
    if (algorithm == kSignHmacSha256) {
        HmacSha256 h(key.data(), key.size());
        for (int i = 0; i < 3; ++i) h.update(parts[i], lens[i]);
        uint8_t d[32];
        h.final(d);
        std::memcpy(out, d, 16);
        return;
    }
    if (algorithm == kSignAesGmac) {
        uint8_t nonce[12];
        std::memcpy(nonce, msg + 24, 8);
        bool cancel = rd16(msg + 12) == kCancel && !(rd32(msg + 16) & kFlagServerToRedir);
        wr32(nonce + 8, (fromServer ? 1u : 0u) | (cancel ? 2u : 0u));
        Bytes copy(msg, msg + len);
        std::memset(copy.data() + 48, 0, 16);
        gmac.encrypt(nonce, 12, copy.data(), copy.size(), nullptr, 0, out);
        return;
    }
    cmac.mac(parts, lens, 3, out);
}

void Cipher::init(uint16_t c, const Bytes& key) {
    cipherId = c;
    if (cipherGcm(c)) gcm.setKey(key.data(), key.size());
    else ccm.setKey(key.data(), key.size());
}

size_t Cipher::nonceLen() const { return cipherGcm(cipherId) ? 12 : 11; }

Bytes Cipher::encrypt(const uint8_t* nonce, uint64_t sessionId, const uint8_t* plain, size_t len) const {
    Bytes out(52 + len);
    uint8_t* t = out.data();
    wr32(t, kTransformMagic);
    std::memcpy(t + 20, nonce, nonceLen());
    wr32(t + 36, uint32_t(len));
    wr16(t + 42, 1);  // Flags = encrypted (3.0: EncryptionAlgorithm = AES-128-CCM)
    wr64(t + 44, sessionId);
    std::memcpy(t + 52, plain, len);
    if (cipherGcm(cipherId)) gcm.encrypt(t + 20, 12, t + 20, 32, t + 52, len, t + 4);
    else ccm.encrypt(t + 20, 11, t + 20, 32, t + 52, len, t + 4);
    return out;
}

bool Cipher::decrypt(const uint8_t* msg, size_t len, Bytes& plain) const {
    if (len < 52 || rd32(msg) != kTransformMagic || rd16(msg + 42) != 1) return false;
    uint32_t orig = rd32(msg + 36);
    if (orig > len - 52) return false;
    plain.assign(msg + 52, msg + 52 + orig);
    return cipherGcm(cipherId) ? gcm.decrypt(msg + 20, 12, msg + 20, 32, plain.data(), plain.size(), msg + 4)
                               : ccm.decrypt(msg + 20, 11, msg + 20, 32, plain.data(), plain.size(), msg + 4);
}

} // namespace userzfs::smb
