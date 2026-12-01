// bonjour.h — DNS-SD (Bonjour / mDNS) service advertisement for the
// sharing services (iSCSI _iscsi._tcp, SMB _smb._tcp, NBD _nbd._tcp).
//
// macOS: the system dns_sd API (mDNSResponder); no privileges needed, the
// sandboxed app needs com.apple.security.network.server.  Linux: the dns_sd
// compatibility library of Avahi when it was found at build time; without it
// advertising reports itself unavailable and the services run unannounced.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace userzfs::bonjour {

struct Service {
    std::string type;                          // "_smb._tcp"
    std::string name;                          // instance name (≤ 63 bytes; empty: host name)
    uint16_t port = 0;
    std::map<std::string, std::string> txt;    // TXT record keys and values
    bool localOnly = false;                    // listener on loopback only: announce on this host only
};

// True for loopback listen addresses (127.0.0.0/8, ::1, localhost).
bool isLoopback(const std::string& address);

struct Registration {
    std::string id;
    Service service;
    bool registered = false;     // confirmed by the responder
    std::string error;           // last error, if any
};

class Advertiser {
public:
    Advertiser();
    ~Advertiser();
    Advertiser(const Advertiser&) = delete;
    Advertiser& operator=(const Advertiser&) = delete;

    // Whether this build can advertise at all.
    static bool available();

    // Adds or replaces the registration `id` (unique per caller, e.g.
    // "smb" or "iscsi:<iqn>").
    void publish(const std::string& id, const Service& service);
    void withdraw(const std::string& id);
    // Withdraws every registration whose id starts with `prefix`.
    void withdrawPrefix(const std::string& prefix);
    void withdrawAll();

    std::vector<Registration> registrations() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

// TXT record wire form (RFC 6763 §6): length-prefixed "key=value" strings.
std::string encodeTxt(const std::map<std::string, std::string>& txt);

// The shared advertiser of the process.
Advertiser& shared();

} // namespace userzfs::bonjour
