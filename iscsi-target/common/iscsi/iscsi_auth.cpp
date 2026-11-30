#include "iscsi_auth.h"
#include <cstdio>
#include <cstring>

// iSCSI CHAP (RFC 3720) mandates MD5.
#include "digest.h"

// ============================================================================
// IscsiChapAuth Implementation
// ============================================================================

IscsiChapAuth::IscsiChapAuth()
    : m_targetIdentifier(0) {
}

void IscsiChapAuth::setTargetChallenge(uint8_t identifier, const ByteArray& challenge) {
    m_targetIdentifier = identifier;
    m_targetChallenge = challenge;
}

ByteArray IscsiChapAuth::computeResponse(const std::string& secret) const {
    ByteArray response = md5Hash(m_targetIdentifier, secret, m_targetChallenge);
    m_lastComputedResponse = response;
    return response;
}

ByteArray IscsiChapAuth::computeResponse(const std::string& username, const std::string& secret) const {
    // CHAP response = MD5(identifier + secret + challenge)
    ByteArray data;
    data.push_back(m_targetIdentifier);
    data.insert(data.end(), secret.begin(), secret.end());
    data.insert(data.end(), m_targetChallenge.begin(), m_targetChallenge.end());

    ByteArray response(uzfs_iscsi::kMd5DigestLength);
    uzfs_iscsi::md5(data.data(), data.size(), response.data());

    m_lastComputedResponse = response;
    return response;
}

ByteArray IscsiChapAuth::getResponse() const {
    return m_lastComputedResponse;
}

ByteArray IscsiChapAuth::generateChallenge(int length) {
    ByteArray challenge(length);
    uzfs_iscsi::secureRandomBytes(challenge.data(), static_cast<size_t>(length));
    return challenge;
}

uint8_t IscsiChapAuth::generateIdentifier() {
    return static_cast<uint8_t>(uzfs_iscsi::secureRandomUniform(256));
}

bool IscsiChapAuth::validateInitiatorResponse(const ByteArray& response) const {
    ByteArray expectedResponse = md5Hash(m_targetIdentifier, std::string(), m_targetChallenge);
    return response == expectedResponse;
}

bool IscsiChapAuth::validateTargetResponse(const ByteArray& response, const std::string& secret,
                                            uint8_t identifier, const ByteArray& challenge) const {
    ByteArray expectedResponse = md5Hash(identifier, secret, challenge);
    return response == expectedResponse;
}

ByteArray IscsiChapAuth::md5Hash(uint8_t identifier, const std::string& secret, const ByteArray& challenge) {
    ByteArray data;
    data.push_back(identifier);
    data.insert(data.end(), secret.begin(), secret.end());
    data.insert(data.end(), challenge.begin(), challenge.end());

    ByteArray hash(uzfs_iscsi::kMd5DigestLength);
    uzfs_iscsi::md5(data.data(), data.size(), hash.data());
    return hash;
}

// Binary values in iSCSI text keys (RFC 7143 §6.1): "0x" + base16 or
// "0b" + base64.  An odd number of hex digits implies a leading zero.
// Returns an empty array for malformed input.
ByteArray IscsiChapAuth::hexStringToBytes(const std::string& value) {
    ByteArray bytes;
    if (value.size() >= 2 && value[0] == '0' && (value[1] == 'b' || value[1] == 'B')) {
        static const std::string alphabet =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        uint32_t acc = 0;
        int bits = 0;
        for (size_t i = 2; i < value.size(); ++i) {
            const char c = value[i];
            if (c == '=') break;
            const size_t v = alphabet.find(c);
            if (v == std::string::npos) return ByteArray();
            acc = (acc << 6) | static_cast<uint32_t>(v);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                bytes.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
            }
        }
        return bytes;
    }
    std::string hex = value;
    if (hex.size() >= 2 && hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) {
        hex = hex.substr(2);
    }
    if (hex.size() % 2 != 0) {
        hex.insert(hex.begin(), '0');
    }
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        const int hi = nibble(hex[i]), lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) return ByteArray();
        bytes.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return bytes;
}

// Encodes a binary value for an iSCSI text key: "0x" followed by base16.
std::string IscsiChapAuth::bytesToHexString(const ByteArray& bytes) {
    std::string hex = "0x";
    char buf[3];
    for (uint8_t byte : bytes) {
        snprintf(buf, sizeof(buf), "%02x", byte);
        hex += buf;
    }
    return hex;
}

