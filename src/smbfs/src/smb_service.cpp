// smb_service.cpp — service shell; the protocol engine is not implemented yet.

#include "smbfs/smb_service.h"

#include <mutex>

namespace userzfs::smb {

struct SmbService::Impl {
    LogSink sink;
    mutable std::mutex mutex;
    SmbServiceStatus status;

    void log(int level, const std::string& msg) {
        if (sink) sink(level, "smb", msg);
    }
};

SmbService::SmbService(LogSink sink) : m_impl(std::make_unique<Impl>()) {
    m_impl->sink = std::move(sink);
}

SmbService::~SmbService() { stop(); }

bool SmbService::start(const SmbServiceConfig& cfg) {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    SmbServiceStatus& s = m_impl->status;
    s = {};
    s.enabled = cfg.enabled;
    s.address = cfg.address;
    s.port = cfg.port;
    for (const ShareSpec& sh : cfg.shares) {
        ShareStatus st;
        st.name = sh.name;
        st.dataset = sh.dataset;
        st.readOnly = sh.readOnly;
        st.error = "SMB server not implemented yet";
        s.shares.push_back(st);
    }
    if (!cfg.enabled) return true;
    s.error = "SMB server not implemented yet";
    m_impl->log(3, s.error + "; " + std::to_string(cfg.shares.size()) +
                       " configured share(s) are not served");
    return false;
}

void SmbService::stop() {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->status.running = false;
}

SmbServiceStatus SmbService::status() const {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->status;
}

} // namespace userzfs::smb
