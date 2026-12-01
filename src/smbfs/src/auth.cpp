// auth.cpp — NTLMSSP server [MS-NLMP] and SPNEGO acceptor [RFC 4178, MS-SPNG].

#include "auth.h"

#include "crypto.h"

#include <cstring>

namespace userzfs::smb {

using namespace crypto;
using namespace ntlmflag;

namespace {

const uint8_t kNtlmSig[8] = {'N', 'T', 'L', 'M', 'S', 'S', 'P', 0};
// OIDs (DER contents only).
const uint8_t kOidSpnego[] = {0x2b, 0x06, 0x01, 0x05, 0x05, 0x02};                                // 1.3.6.1.5.5.2
const uint8_t kOidNtlm[] = {0x2b, 0x06, 0x01, 0x04, 0x01, 0x82, 0x37, 0x02, 0x02, 0x0a};          // 1.3.6.1.4.1.311.2.2.10

// --- minimal DER ---

void derLen(Bytes& b, size_t n) {
    if (n < 0x80) {
        b.push_back(uint8_t(n));
    } else if (n < 0x100) {
        b.push_back(0x81);
        b.push_back(uint8_t(n));
    } else if (n < 0x10000) {
        b.push_back(0x82);
        b.push_back(uint8_t(n >> 8));
        b.push_back(uint8_t(n));
    } else {
        b.push_back(0x83);
        b.push_back(uint8_t(n >> 16));
        b.push_back(uint8_t(n >> 8));
        b.push_back(uint8_t(n));
    }
}

Bytes tlv(uint8_t tag, const Bytes& content) {
    Bytes b;
    b.push_back(tag);
    derLen(b, content.size());
    b.insert(b.end(), content.begin(), content.end());
    return b;
}

Bytes tlv(uint8_t tag, const uint8_t* p, size_t n) { return tlv(tag, Bytes(p, p + n)); }

Bytes cat(std::initializer_list<Bytes> parts) {
    Bytes b;
    for (const Bytes& p : parts) b.insert(b.end(), p.begin(), p.end());
    return b;
}

struct Der {
    uint8_t tag = 0;
    const uint8_t* p = nullptr;    // contents
    size_t len = 0;
    const uint8_t* raw = nullptr;  // whole TLV
    size_t rawLen = 0;
};

// Reads one TLV from [p, end); advances p.
bool derRead(const uint8_t*& p, const uint8_t* end, Der& out) {
    if (end - p < 2) return false;
    out.raw = p;
    out.tag = *p++;
    size_t n = *p++;
    if (n & 0x80) {
        int k = int(n & 0x7f);
        if (k == 0 || k > 4 || end - p < k) return false;
        n = 0;
        for (int i = 0; i < k; ++i) n = (n << 8) | *p++;
    }
    if (size_t(end - p) < n) return false;
    out.p = p;
    out.len = n;
    p += n;
    out.rawLen = size_t(p - out.raw);
    return true;
}

// Fields of NegTokenInit / NegTokenResp we use.
struct NegToken {
    bool init = false;
    bool haveMechTypes = false;
    Bytes mechTypes;            // raw MechTypeList TLV
    bool ntlmFirst = false;
    bool ntlmOffered = false;
    Bytes mechToken;
    bool haveMic = false;
    Bytes mic;
    int negState = -1;
};

bool parseNegTokenInit(const uint8_t* p, size_t len, NegToken& t) {
    const uint8_t* end = p + len;
    Der seq;
    if (!derRead(p, end, seq) || seq.tag != 0x30) return false;
    const uint8_t* q = seq.p;
    const uint8_t* qe = seq.p + seq.len;
    while (q < qe) {
        Der f;
        if (!derRead(q, qe, f)) return false;
        const uint8_t* r = f.p;
        Der inner;
        if (!derRead(r, f.p + f.len, inner)) return false;
        switch (f.tag) {
        case 0xa0: {  // mechTypes
            if (inner.tag != 0x30) return false;
            t.haveMechTypes = true;
            t.mechTypes.assign(inner.raw, inner.raw + inner.rawLen);
            const uint8_t* m = inner.p;
            bool first = true;
            while (m < inner.p + inner.len) {
                Der oid;
                if (!derRead(m, inner.p + inner.len, oid) || oid.tag != 0x06) return false;
                bool isNtlm = oid.len == sizeof(kOidNtlm) && std::memcmp(oid.p, kOidNtlm, oid.len) == 0;
                if (isNtlm) {
                    t.ntlmOffered = true;
                    if (first) t.ntlmFirst = true;
                }
                first = false;
            }
            break;
        }
        case 0xa2:  // mechToken
            if (inner.tag != 0x04) return false;
            t.mechToken.assign(inner.p, inner.p + inner.len);
            break;
        case 0xa3:  // mechListMIC (RFC 4178); in NegTokenInit2 this is negHints
            if (inner.tag == 0x04) {
                t.haveMic = true;
                t.mic.assign(inner.p, inner.p + inner.len);
            }
            break;
        case 0xa4:  // mechListMIC in NegTokenInit2
            if (inner.tag == 0x04) {
                t.haveMic = true;
                t.mic.assign(inner.p, inner.p + inner.len);
            }
            break;
        default:
            break;
        }
    }
    return true;
}

bool parseNegTokenResp(const uint8_t* p, size_t len, NegToken& t) {
    const uint8_t* end = p + len;
    Der seq;
    if (!derRead(p, end, seq) || seq.tag != 0x30) return false;
    const uint8_t* q = seq.p;
    const uint8_t* qe = seq.p + seq.len;
    while (q < qe) {
        Der f;
        if (!derRead(q, qe, f)) return false;
        const uint8_t* r = f.p;
        Der inner;
        if (!derRead(r, f.p + f.len, inner)) return false;
        switch (f.tag) {
        case 0xa0:
            if (inner.tag == 0x0a && inner.len == 1) t.negState = inner.p[0];
            break;
        case 0xa2:
            if (inner.tag != 0x04) return false;
            t.mechToken.assign(inner.p, inner.p + inner.len);
            break;
        case 0xa3:
            if (inner.tag != 0x04) return false;
            t.haveMic = true;
            t.mic.assign(inner.p, inner.p + inner.len);
            break;
        default:
            break;
        }
    }
    return true;
}

// Parses any client SPNEGO token: [APPLICATION 0] initial token, [0]
// negTokenInit or [1] negTokenResp.
bool parseClientToken(const uint8_t* p, size_t len, NegToken& t) {
    const uint8_t* end = p + len;
    Der outer;
    if (!derRead(p, end, outer)) return false;
    if (outer.tag == 0x60) {
        const uint8_t* q = outer.p;
        const uint8_t* qe = outer.p + outer.len;
        Der oid;
        if (!derRead(q, qe, oid) || oid.tag != 0x06) return false;
        if (oid.len != sizeof(kOidSpnego) || std::memcmp(oid.p, kOidSpnego, oid.len) != 0) return false;
        Der tok;
        if (!derRead(q, qe, tok) || tok.tag != 0xa0) return false;
        t.init = true;
        return parseNegTokenInit(tok.p, tok.len, t);
    }
    if (outer.tag == 0xa0) {
        t.init = true;
        return parseNegTokenInit(outer.p, outer.len, t);
    }
    if (outer.tag == 0xa1) return parseNegTokenResp(outer.p, outer.len, t);
    return false;
}

Bytes negTokenResp(int negState, bool withMech, const Bytes* token, const Bytes* mic) {
    Bytes seq;
    if (negState >= 0) {
        Bytes e = {0x0a, 0x01, uint8_t(negState)};
        Bytes f = tlv(0xa0, e);
        seq.insert(seq.end(), f.begin(), f.end());
    }
    if (withMech) {
        Bytes f = tlv(0xa1, tlv(0x06, kOidNtlm, sizeof(kOidNtlm)));
        seq.insert(seq.end(), f.begin(), f.end());
    }
    if (token) {
        Bytes f = tlv(0xa2, tlv(0x04, *token));
        seq.insert(seq.end(), f.begin(), f.end());
    }
    if (mic) {
        Bytes f = tlv(0xa3, tlv(0x04, *mic));
        seq.insert(seq.end(), f.begin(), f.end());
    }
    return tlv(0xa1, tlv(0x30, seq));
}

// NTLM payload field (Len, MaxLen, Offset).
bool field(const uint8_t* msg, size_t len, size_t at, const uint8_t*& p, size_t& n) {
    if (at + 8 > len) return false;
    n = rd16(msg + at);
    uint32_t off = rd32(msg + at + 4);
    if (n == 0) {
        p = msg;
        return true;
    }
    if (off > len || n > len - off) return false;
    p = msg + off;
    return true;
}

std::string fieldString(const uint8_t* p, size_t n, bool unicode) {
    if (unicode) return utf16ToUtf8(p, n);
    return std::string(reinterpret_cast<const char*>(p), n);
}

void avPair(Bytes& b, uint16_t id, const Bytes& v) {
    Writer w(b);
    w.u16(id);
    w.u16(uint16_t(v.size()));
    w.bytes(v);
}

const char kC2SSign[] = "session key to client-to-server signing key magic constant";
const char kS2CSign[] = "session key to server-to-client signing key magic constant";
const char kC2SSeal[] = "session key to client-to-server sealing key magic constant";
const char kS2CSeal[] = "session key to server-to-client sealing key magic constant";

void keyFromMagic(const uint8_t* key, size_t keyLen, const char* magic, uint8_t out[16]) {
    Md5 h;
    h.update(key, keyLen);
    h.update(magic, std::strlen(magic) + 1);
    h.final(out);
}

} // namespace

struct NtlmServer::Rc4State {
    Rc4 rc4;
    Rc4State(const uint8_t* k, size_t n) : rc4(k, n) {}
};

void ntHash(const std::string& password, uint8_t out[16]) {
    Bytes u = toUtf16(password);
    md4(u.data(), u.size(), out);
}

NtlmServer::NtlmServer(AuthConfig cfg) : m_cfg(std::move(cfg)) {
    if (m_cfg.dnsName.empty()) m_cfg.dnsName = asciiLower(m_cfg.netbiosName);
}

void NtlmServer::setChallengeForTest(const uint8_t c[8]) {
    std::memcpy(m_challenge, c, 8);
    m_fixedChallenge = true;
}

bool NtlmServer::negotiate(const uint8_t* msg, size_t len, Bytes& out) {
    if (len < 16 || std::memcmp(msg, kNtlmSig, 8) != 0 || rd32(msg + 8) != 1) return false;
    uint32_t cf = rd32(msg + 12);
    m_negotiateMsg.assign(msg, msg + len);
    uint32_t f = kNtlm | kTargetInfo | kTargetTypeServer;
    f |= (cf & kUnicode) ? kUnicode : kOem;
    if (cf & kRequestTarget) f |= kRequestTarget;
    for (uint32_t bit : {kSign, kSeal, kAlwaysSign, kExtendedSessionSecurity, kVersion, k128, k56, kKeyExch})
        if (cf & bit) f |= bit;
    if (!(cf & kUnicode) && !(cf & kOem)) f |= kUnicode;
    m_flags = f;
    if (!m_fixedChallenge) randomBytes(m_challenge, 8);

    bool uni = (f & kUnicode) != 0;
    Bytes targetName = uni ? toUtf16(m_cfg.netbiosName) : Bytes(m_cfg.netbiosName.begin(), m_cfg.netbiosName.end());
    Bytes info;
    avPair(info, 2, toUtf16(m_cfg.domain));          // MsvAvNbDomainName
    avPair(info, 1, toUtf16(m_cfg.netbiosName));     // MsvAvNbComputerName
    avPair(info, 4, toUtf16(asciiLower(m_cfg.domain)));  // MsvAvDnsDomainName
    avPair(info, 3, toUtf16(m_cfg.dnsName));         // MsvAvDnsComputerName
    Bytes ts(8);
    wr64(ts.data(), m_fixedTime ? m_fixedTime : ntTimeNow());
    avPair(info, 7, ts);                             // MsvAvTimestamp
    avPair(info, 0, {});                             // MsvAvEOL

    out.clear();
    Writer w(out);
    w.bytes(kNtlmSig, 8);
    w.u32(2);
    const uint32_t hdr = 56;
    w.u16(uint16_t(targetName.size()));
    w.u16(uint16_t(targetName.size()));
    w.u32(hdr);
    w.u32(f);
    w.bytes(m_challenge, 8);
    w.zeros(8);
    w.u16(uint16_t(info.size()));
    w.u16(uint16_t(info.size()));
    w.u32(hdr + uint32_t(targetName.size()));
    // Version: 10.0 build 20348, NTLM revision 15.
    w.u8(10);
    w.u8(0);
    w.u16(20348);
    w.zeros(3);
    w.u8(15);
    w.bytes(targetName);
    w.bytes(info);
    m_challengeMsg = out;
    return true;
}

AuthResult NtlmServer::authenticate(const uint8_t* msg, size_t len) {
    if (len < 64 || std::memcmp(msg, kNtlmSig, 8) != 0 || rd32(msg + 8) != 3) return AuthResult::Failed;
    const uint8_t *lm, *nt, *dom, *usr, *ws, *ekey;
    size_t lmN, ntN, domN, usrN, wsN, ekeyN;
    if (!field(msg, len, 12, lm, lmN) || !field(msg, len, 20, nt, ntN) || !field(msg, len, 28, dom, domN) ||
        !field(msg, len, 36, usr, usrN) || !field(msg, len, 44, ws, wsN) || !field(msg, len, 52, ekey, ekeyN))
        return AuthResult::Failed;
    uint32_t af = rd32(msg + 60);
    bool uni = (af & kUnicode) != 0 || (m_flags & kUnicode);
    m_user = fieldString(usr, usrN, uni);
    m_domain = fieldString(dom, domN, uni);
    m_workstation = fieldString(ws, wsN, uni);

    // Anonymous: empty user and no NT response (MS-NLMP 3.2.5.1.2, 3.3.1).
    if (m_user.empty() && ntN == 0 && (lmN == 0 || (lmN == 1 && lm[0] == 0)))
        return m_cfg.guestOk ? AuthResult::Anonymous : AuthResult::Failed;

    uint8_t hash[16];
    bool known = m_cfg.lookup && m_cfg.lookup(m_user, hash);
    if (!known) {
        if (m_cfg.guestOk) return AuthResult::Guest;
        return AuthResult::Failed;
    }
    if (ntN <= 24) return AuthResult::Failed;  // NTLMv1 is not accepted

    // NTOWFv2 = HMAC_MD5(NT hash, UNICODE(Upper(User) + UserDom)).
    Bytes ud = toUtf16(asciiUpper(m_user));
    appendUtf16(ud, m_domain);
    uint8_t ntowf[16];
    hmacMd5(hash, 16, ud.data(), ud.size(), ntowf);
    // NTProofStr = HMAC_MD5(NTOWFv2, ServerChallenge + temp).
    const uint8_t* temp = nt + 16;
    size_t tempN = ntN - 16;
    HmacMd5 h(ntowf, 16);
    h.update(m_challenge, 8);
    h.update(temp, tempN);
    uint8_t proof[16];
    h.final(proof);
    if (!constantTimeEqual(proof, nt, 16)) return AuthResult::Failed;
    uint8_t baseKey[16];
    hmacMd5(ntowf, 16, proof, 16, baseKey);
    // KeyExchangeKey for NTLMv2 is the session base key.
    if ((af & kKeyExch) && ekeyN == 16) {
        std::memcpy(m_exportedKey, ekey, 16);
        Rc4(baseKey, 16).process(m_exportedKey, 16);
    } else {
        std::memcpy(m_exportedKey, baseKey, 16);
    }
    m_haveKey = true;
    m_flags = (m_flags & ~(kKeyExch | kSign | kSeal | k128 | k56)) | (af & (kKeyExch | kSign | kSeal | k128 | k56));

    // MIC: present when the client's AV pairs carry MsvAvFlags bit 0x2.
    if (tempN >= 28) {
        const uint8_t* av = temp + 28;
        const uint8_t* avEnd = temp + tempN;
        bool micPresent = false;
        while (avEnd - av >= 4) {
            uint16_t id = rd16(av), n = rd16(av + 2);
            if (id == 0 || size_t(avEnd - av - 4) < n) break;
            if (id == 6 && n >= 4 && (rd32(av + 4) & 0x2)) micPresent = true;
            av += 4 + n;
        }
        if (micPresent) {
            if (len < 88) return AuthResult::Failed;
            Bytes copy(msg, msg + len);
            std::memset(copy.data() + 72, 0, 16);
            HmacMd5 m(m_exportedKey, 16);
            m.update(m_negotiateMsg.data(), m_negotiateMsg.size());
            m.update(m_challengeMsg.data(), m_challengeMsg.size());
            m.update(copy.data(), copy.size());
            uint8_t mic[16];
            m.final(mic);
            if (!constantTimeEqual(mic, msg + 72, 16)) return AuthResult::Failed;
        }
    }
    deriveSessionSecurity();
    return AuthResult::User;
}

void NtlmServer::deriveSessionSecurity() {
    keyFromMagic(m_exportedKey, 16, kC2SSign, m_clientSign);
    keyFromMagic(m_exportedKey, 16, kS2CSign, m_serverSign);
    size_t sealLen = (m_flags & k128) ? 16 : (m_flags & k56) ? 7 : 5;
    uint8_t cs[16], ss[16];
    keyFromMagic(m_exportedKey, sealLen, kC2SSeal, cs);
    keyFromMagic(m_exportedKey, sealLen, kS2CSeal, ss);
    m_clientSeal = std::make_shared<Rc4State>(cs, 16);
    m_serverSeal = std::make_shared<Rc4State>(ss, 16);
    m_clientSeq = m_serverSeq = 0;
}

Bytes NtlmServer::makeMic(const uint8_t* data, size_t len) {
    Bytes sig(16);
    if (!m_haveKey || !m_serverSeal) return sig;
    uint8_t seq[4];
    wr32(seq, m_serverSeq);
    HmacMd5 h(m_serverSign, 16);
    h.update(seq, 4);
    h.update(data, len);
    uint8_t mac[16];
    h.final(mac);
    if (m_flags & kKeyExch) m_serverSeal->rc4.process(mac, 8);
    wr32(sig.data(), 1);
    std::memcpy(sig.data() + 4, mac, 8);
    wr32(sig.data() + 12, m_serverSeq);
    ++m_serverSeq;
    return sig;
}

bool NtlmServer::checkMic(const uint8_t* data, size_t len, const uint8_t* sig, size_t sigLen) {
    if (!m_haveKey || !m_clientSeal || sigLen != 16) return false;
    uint8_t seq[4];
    wr32(seq, m_clientSeq);
    HmacMd5 h(m_clientSign, 16);
    h.update(seq, 4);
    h.update(data, len);
    uint8_t mac[16];
    h.final(mac);
    if (m_flags & kKeyExch) m_clientSeal->rc4.process(mac, 8);
    ++m_clientSeq;
    return rd32(sig) == 1 && constantTimeEqual(mac, sig + 4, 8) && rd32(sig + 12) == m_clientSeq - 1;
}

// ---------------------------------------------------------------------------
// SPNEGO

Bytes SpnegoServer::initialToken() {
    Bytes mechTypes = tlv(0x30, tlv(0x06, kOidNtlm, sizeof(kOidNtlm)));
    const char hint[] = "not_defined_in_RFC4178@please_ignore";
    Bytes negHints = tlv(0x30, tlv(0xa0, tlv(0x1b, reinterpret_cast<const uint8_t*>(hint), sizeof(hint) - 1)));
    Bytes init = tlv(0x30, cat({tlv(0xa0, mechTypes), tlv(0xa3, negHints)}));
    return tlv(0x60, cat({tlv(0x06, kOidSpnego, sizeof(kOidSpnego)), tlv(0xa0, init)}));
}

AuthResult SpnegoServer::step(const uint8_t* in, size_t len, Bytes& out) {
    out.clear();
    // Raw NTLMSSP without SPNEGO.
    if (m_raw || (len >= 8 && std::memcmp(in, kNtlmSig, 8) == 0)) {
        m_raw = true;
        if (len < 12) return AuthResult::Failed;
        uint32_t type = rd32(in + 8);
        if (type == 1) {
            if (!m_ntlm.negotiate(in, len, out)) return AuthResult::Failed;
            m_gotNegotiate = true;
            return AuthResult::Continue;
        }
        if (type == 3 && m_gotNegotiate) return m_ntlm.authenticate(in, len);
        return AuthResult::Failed;
    }

    NegToken t;
    if (!parseClientToken(in, len, t)) return AuthResult::Failed;
    if (t.init) {
        if (!t.ntlmOffered) {
            out = negTokenResp(2, false, nullptr, nullptr);
            return AuthResult::Failed;
        }
        m_mechTypes = t.mechTypes;
        m_micRequired = !t.ntlmFirst;
        if (t.ntlmFirst && t.mechToken.size() >= 12 && std::memcmp(t.mechToken.data(), kNtlmSig, 8) == 0) {
            Bytes challenge;
            if (!m_ntlm.negotiate(t.mechToken.data(), t.mechToken.size(), challenge)) return AuthResult::Failed;
            m_gotNegotiate = true;
            out = negTokenResp(1, true, &challenge, nullptr);
            return AuthResult::Continue;
        }
        // The client's optimistic token is for another mechanism: select NTLM
        // and wait for its NEGOTIATE message.
        out = negTokenResp(1, true, nullptr, nullptr);
        return AuthResult::Continue;
    }

    // negTokenResp
    if (!m_gotNegotiate) {
        if (t.mechToken.size() < 12 || std::memcmp(t.mechToken.data(), kNtlmSig, 8) != 0) return AuthResult::Failed;
        Bytes challenge;
        if (!m_ntlm.negotiate(t.mechToken.data(), t.mechToken.size(), challenge)) return AuthResult::Failed;
        m_gotNegotiate = true;
        out = negTokenResp(1, false, &challenge, nullptr);
        return AuthResult::Continue;
    }
    if (t.mechToken.empty()) return AuthResult::Failed;
    AuthResult r = m_ntlm.authenticate(t.mechToken.data(), t.mechToken.size());
    if (r == AuthResult::Failed) {
        out = negTokenResp(2, false, nullptr, nullptr);
        return r;
    }
    if (r == AuthResult::User && !m_mechTypes.empty()) {
        if (t.haveMic) {
            if (!m_ntlm.checkMic(m_mechTypes.data(), m_mechTypes.size(), t.mic.data(), t.mic.size())) {
                out = negTokenResp(2, false, nullptr, nullptr);
                return AuthResult::Failed;
            }
        } else if (m_micRequired) {
            out = negTokenResp(2, false, nullptr, nullptr);
            return AuthResult::Failed;
        }
        if (t.haveMic || m_micRequired) {
            Bytes mic = m_ntlm.makeMic(m_mechTypes.data(), m_mechTypes.size());
            out = negTokenResp(0, false, nullptr, &mic);
            return r;
        }
    }
    out = negTokenResp(0, false, nullptr, nullptr);
    return r;
}

} // namespace userzfs::smb
