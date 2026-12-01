// bonjour.cpp — see bonjour.h.
#include "bonjour.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>

#if defined(USERZFS_HAVE_DNSSD)
#include <dns_sd.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/select.h>
#include <unistd.h>
#endif

namespace userzfs::bonjour {

std::string encodeTxt(const std::map<std::string, std::string>& txt) {
    std::string out;
    for (const auto& [k, v] : txt) {
        std::string item = v.empty() ? k : k + "=" + v;
        if (item.size() > 255) item.resize(255);
        out.push_back(static_cast<char>(item.size()));
        out += item;
    }
    if (out.empty()) out.push_back('\0');   // an empty TXT record is one empty string
    return out;
}

bool isLoopback(const std::string& a) {
    return a.rfind("127.", 0) == 0 || a == "::1" || a == "localhost";
}

Advertiser& shared() {
    static Advertiser a;
    return a;
}

#if defined(USERZFS_HAVE_DNSSD)

struct Advertiser::Impl {
    struct Entry {
        Registration reg;
        DNSServiceRef ref = nullptr;
    };
    mutable std::mutex mutex;
    std::map<std::string, Entry> entries;
    std::thread thread;
    std::atomic<bool> stop{false};
    int wake[2]{-1, -1};

    Impl() {
        if (pipe(wake) == 0) {
            fcntl(wake[0], F_SETFL, O_NONBLOCK);
            fcntl(wake[1], F_SETFL, O_NONBLOCK);
        }
        thread = std::thread([this] { loop(); });
    }
    ~Impl() {
        {
            std::lock_guard<std::mutex> l(mutex);
            for (auto& [id, e] : entries) if (e.ref) DNSServiceRefDeallocate(e.ref);
            entries.clear();
        }
        stop = true;
        kick();
        if (thread.joinable()) thread.join();
        if (wake[0] >= 0) close(wake[0]);
        if (wake[1] >= 0) close(wake[1]);
    }
    void kick() {
        if (wake[1] >= 0) { char c = 1; (void)!write(wake[1], &c, 1); }
    }

    // Called with the mutex held.
    void registerEntry(Entry& e) {
        if (e.ref) { DNSServiceRefDeallocate(e.ref); e.ref = nullptr; }
        const std::string txt = encodeTxt(e.reg.service.txt);
        const std::string name = e.reg.service.name.size() > 63 ? e.reg.service.name.substr(0, 63) : e.reg.service.name;
        DNSServiceRef ref = nullptr;
        DNSServiceErrorType rc = DNSServiceRegister(
            &ref, 0, e.reg.service.localOnly ? kDNSServiceInterfaceIndexLocalOnly : kDNSServiceInterfaceIndexAny, name.empty() ? nullptr : name.c_str(),
            e.reg.service.type.c_str(), nullptr, nullptr, htons(e.reg.service.port),
            static_cast<uint16_t>(txt.size()), txt.data(), &Impl::registered, this);
        if (rc != kDNSServiceErr_NoError) {
            e.reg.registered = false;
            e.reg.error = "DNSServiceRegister failed (" + std::to_string(rc) + ")";
            return;
        }
        e.ref = ref;
        e.reg.error.clear();
    }

    static void registered(DNSServiceRef ref, DNSServiceFlags, DNSServiceErrorType err, const char* name,
                           const char*, const char*, void* ctx) {
        auto* self = static_cast<Impl*>(ctx);
        // Called from loop() with the mutex held.
        for (auto& [id, e] : self->entries) {
            if (e.ref != ref) continue;
            if (err == kDNSServiceErr_NoError) {
                e.reg.registered = true;
                e.reg.error.clear();
                if (name) e.reg.service.name = name;   // the responder may rename on conflict
            } else {
                e.reg.registered = false;
                e.reg.error = "registration failed (" + std::to_string(err) + ")";
            }
        }
    }

    void loop() {
        while (!stop) {
            fd_set fds;
            FD_ZERO(&fds);
            int maxfd = wake[0];
            if (wake[0] >= 0) FD_SET(wake[0], &fds);
            {
                std::lock_guard<std::mutex> l(mutex);
                for (auto& [id, e] : entries) {
                    if (!e.ref) continue;
                    int fd = DNSServiceRefSockFD(e.ref);
                    if (fd < 0) continue;
                    FD_SET(fd, &fds);
                    maxfd = std::max(maxfd, fd);
                }
            }
            timeval tv{1, 0};
            int n = select(maxfd + 1, &fds, nullptr, nullptr, &tv);
            if (n <= 0) continue;
            if (wake[0] >= 0 && FD_ISSET(wake[0], &fds)) {
                char buf[64];
                while (read(wake[0], buf, sizeof buf) > 0) {}
            }
            std::lock_guard<std::mutex> l(mutex);
            for (auto& [id, e] : entries) {
                if (!e.ref) continue;
                int fd = DNSServiceRefSockFD(e.ref);
                if (fd >= 0 && FD_ISSET(fd, &fds)) {
                    if (DNSServiceProcessResult(e.ref) != kDNSServiceErr_NoError) {
                        DNSServiceRefDeallocate(e.ref);
                        e.ref = nullptr;
                        e.reg.registered = false;
                        e.reg.error = "lost connection to the mDNS responder";
                    }
                }
            }
        }
    }
};

Advertiser::Advertiser() : m_impl(std::make_unique<Impl>()) {}
Advertiser::~Advertiser() = default;
bool Advertiser::available() { return true; }

void Advertiser::publish(const std::string& id, const Service& service) {
    std::lock_guard<std::mutex> l(m_impl->mutex);
    auto& e = m_impl->entries[id];
    e.reg.id = id;
    e.reg.service = service;
    e.reg.registered = false;
    m_impl->registerEntry(e);
    m_impl->kick();
}

void Advertiser::withdraw(const std::string& id) {
    std::lock_guard<std::mutex> l(m_impl->mutex);
    auto it = m_impl->entries.find(id);
    if (it == m_impl->entries.end()) return;
    if (it->second.ref) DNSServiceRefDeallocate(it->second.ref);
    m_impl->entries.erase(it);
    m_impl->kick();
}

void Advertiser::withdrawPrefix(const std::string& prefix) {
    std::lock_guard<std::mutex> l(m_impl->mutex);
    for (auto it = m_impl->entries.begin(); it != m_impl->entries.end();) {
        if (it->first.compare(0, prefix.size(), prefix) == 0) {
            if (it->second.ref) DNSServiceRefDeallocate(it->second.ref);
            it = m_impl->entries.erase(it);
        } else {
            ++it;
        }
    }
    m_impl->kick();
}

void Advertiser::withdrawAll() { withdrawPrefix(""); }

std::vector<Registration> Advertiser::registrations() const {
    std::lock_guard<std::mutex> l(m_impl->mutex);
    std::vector<Registration> out;
    for (const auto& [id, e] : m_impl->entries) out.push_back(e.reg);
    return out;
}

#else  // no dns_sd

struct Advertiser::Impl {
    mutable std::mutex mutex;
    std::map<std::string, Registration> entries;
};

Advertiser::Advertiser() : m_impl(std::make_unique<Impl>()) {}
Advertiser::~Advertiser() = default;
bool Advertiser::available() { return false; }

void Advertiser::publish(const std::string& id, const Service& service) {
    std::lock_guard<std::mutex> l(m_impl->mutex);
    auto& r = m_impl->entries[id];
    r.id = id;
    r.service = service;
    r.registered = false;
    r.error = "Bonjour not available in this build (no dns_sd library)";
}
void Advertiser::withdraw(const std::string& id) {
    std::lock_guard<std::mutex> l(m_impl->mutex);
    m_impl->entries.erase(id);
}
void Advertiser::withdrawPrefix(const std::string& prefix) {
    std::lock_guard<std::mutex> l(m_impl->mutex);
    for (auto it = m_impl->entries.begin(); it != m_impl->entries.end();)
        it = it->first.compare(0, prefix.size(), prefix) == 0 ? m_impl->entries.erase(it) : std::next(it);
}
void Advertiser::withdrawAll() { withdrawPrefix(""); }
std::vector<Registration> Advertiser::registrations() const {
    std::lock_guard<std::mutex> l(m_impl->mutex);
    std::vector<Registration> out;
    for (const auto& [id, r] : m_impl->entries) out.push_back(r);
    return out;
}

#endif

} // namespace userzfs::bonjour
