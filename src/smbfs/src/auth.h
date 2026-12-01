// auth.h — server side of NTLMSSP [MS-NLMP] wrapped in SPNEGO [RFC 4178,
// MS-SPNG], as SMB2 SESSION_SETUP carries it.
#pragma once

#include "wire.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace userzfs::smb {

// Returns true and the account's NT hash (MD4 of the UTF-16LE password) when
// `user` exists. Names compare case-insensitively.
using NtHashLookup = std::function<bool(const std::string& user, uint8_t ntHash[16])>;

struct AuthConfig {
    std::string netbiosName = "USERZFS";   // server NetBIOS name
    std::string domain = "WORKGROUP";      // NetBIOS domain/workgroup
    std::string dnsName;                   // DNS computer name (defaults to lower-case NetBIOS name)
    bool guestOk = false;                  // unknown users and anonymous log on as guest/anonymous
    NtHashLookup lookup;
};

enum class AuthResult { Continue, User, Guest, Anonymous, Failed };

// NTLM flags [MS-NLMP 2.2.2.5].
namespace ntlmflag {
constexpr uint32_t kUnicode = 0x00000001, kOem = 0x00000002, kRequestTarget = 0x00000004, kSign = 0x00000010,
                   kSeal = 0x00000020, kLmKey = 0x00000080, kNtlm = 0x00000200, kAnonymous = 0x00000800,
                   kAlwaysSign = 0x00008000, kTargetTypeDomain = 0x00010000, kTargetTypeServer = 0x00020000,
                   kExtendedSessionSecurity = 0x00080000, kIdentify = 0x00100000, kTargetInfo = 0x00800000,
                   kVersion = 0x02000000, k128 = 0x20000000, kKeyExch = 0x40000000, k56 = 0x80000000;
}

class NtlmServer {
public:
    explicit NtlmServer(AuthConfig cfg);

    // Builds the CHALLENGE message answering a NEGOTIATE message.
    bool negotiate(const uint8_t* msg, size_t len, Bytes& challenge);
    // Verifies the AUTHENTICATE message.
    AuthResult authenticate(const uint8_t* msg, size_t len);

    const std::string& user() const { return m_user; }
    const std::string& domain() const { return m_domain; }
    const std::string& workstation() const { return m_workstation; }
    // ExportedSessionKey (16 bytes) after User authentication.
    const uint8_t* sessionKey() const { return m_exportedKey; }
    bool hasSessionKey() const { return m_haveKey; }

    // GSS-API integrity (MS-NLMP 3.4.4 with extended session security), as
    // SPNEGO's mechListMIC uses it.
    Bytes makeMic(const uint8_t* data, size_t len);            // server -> client
    bool checkMic(const uint8_t* data, size_t len, const uint8_t* sig, size_t sigLen);  // client -> server

    // Fixed server challenge for tests.
    void setChallengeForTest(const uint8_t c[8]);
    void setTimeForTest(uint64_t t) { m_fixedTime = t; }

private:
    void deriveSessionSecurity();

    AuthConfig m_cfg;
    uint8_t m_challenge[8] = {};
    bool m_fixedChallenge = false;
    uint64_t m_fixedTime = 0;
    uint32_t m_flags = 0;
    Bytes m_negotiateMsg, m_challengeMsg;
    std::string m_user, m_domain, m_workstation;
    uint8_t m_exportedKey[16] = {};
    bool m_haveKey = false;
    uint8_t m_clientSign[16] = {}, m_serverSign[16] = {};
    struct Rc4State;
    std::shared_ptr<Rc4State> m_clientSeal, m_serverSeal;
    uint32_t m_clientSeq = 0, m_serverSeq = 0;
};

// SPNEGO acceptor offering only NTLMSSP. Also accepts raw NTLMSSP tokens.
class SpnegoServer {
public:
    explicit SpnegoServer(AuthConfig cfg) : m_ntlm(std::move(cfg)) {}

    // The NegTokenInit2 the server puts in its NEGOTIATE response.
    static Bytes initialToken();

    // Processes one client token; `out` receives the reply token.
    AuthResult step(const uint8_t* in, size_t len, Bytes& out);
    NtlmServer& ntlm() { return m_ntlm; }

private:
    NtlmServer m_ntlm;
    bool m_raw = false;          // client speaks raw NTLMSSP
    bool m_gotNegotiate = false;
    bool m_micRequired = false;  // NTLM was not the client's first choice
    Bytes m_mechTypes;           // DER of the client's MechTypeList
};

// NT hash of a password.
void ntHash(const std::string& password, uint8_t out[16]);

} // namespace userzfs::smb
