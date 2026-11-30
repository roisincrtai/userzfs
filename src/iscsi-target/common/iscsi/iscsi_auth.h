#pragma once

#include "iscsi_types.h"
#include <cstdint>
#include <string>
#include <vector>

// ============================================================================
// IscsiChapAuth - CHAP Authentication per RFC 1994
// ============================================================================

class IscsiChapAuth {
public:
    IscsiChapAuth();

    // Initiator-side: respond to target challenge
    void setTargetChallenge(uint8_t identifier, const ByteArray& challenge);
    ByteArray computeResponse(const std::string& secret) const;
    ByteArray computeResponse(const std::string& username, const std::string& secret) const;
    ByteArray getResponse() const;

    // For mutual authentication: generate challenge for target
    ByteArray generateChallenge(int length = 16);
    uint8_t generateIdentifier();

    // Validate initiator's CHAP response
    bool validateInitiatorResponse(const ByteArray& response) const;

    // Validate target's response to our challenge
    bool validateTargetResponse(const ByteArray& response, const std::string& secret,
                                 uint8_t identifier, const ByteArray& challenge) const;

    // Helper functions
    static ByteArray md5Hash(uint8_t identifier, const std::string& secret, const ByteArray& challenge);
    static ByteArray hexStringToBytes(const std::string& hex);
    static std::string bytesToHexString(const ByteArray& bytes);

private:
    uint8_t m_targetIdentifier;
    ByteArray m_targetChallenge;
    mutable ByteArray m_lastComputedResponse;
};
