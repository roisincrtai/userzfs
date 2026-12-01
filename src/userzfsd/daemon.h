// daemon.h — userzfsd runtime: modules, control commands, lifecycle.
#pragma once

#include "config.h"
#include "control_server.h"
#include "json.h"
#include "pools.h"

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>

namespace userzfs::iscsi { class IscsiService; }
namespace userzfs::smb { class SmbService; }
namespace userzfs::nbd { class NbdService; }

namespace userzfs::daemon {

class Daemon {
public:
    // mode: "foreground", "daemon" or "subprocess"
    Daemon(Config config, std::string mode);
    ~Daemon();

    // Starts the engine and services and begins serving the control socket
    // (already bound by the caller). Returns false if the engine fails.
    bool start(int controlFd);

    // Blocks until requestStop() is called (by a signal or a command).
    void waitForStop();
    void requestStop(const std::string& reason);

    void stop();

private:
    // Advertises the running sharing services over Bonjour (bonjour.h).
    void advertise();
    json::Value handle(const json::Value& request);

    json::Value cmdVersion() const;
    json::Value cmdStatus() const;
    json::Value cmdZpool(const std::string& sub, const json::Value& args);
    json::Value cmdZfs(const std::string& sub, const json::Value& args);
    json::Value cmdIscsiStatus() const;
    json::Value cmdSmbStatus() const;
    json::Value cmdNbdStatus() const;
    json::Value cmdStats() const;
    json::Value cmdLogLevel(const json::Value& args);
    json::Value cmdRamDisk(const std::string& sub, const json::Value& args);
    json::Value cmdDevice(const std::string& sub, const json::Value& args);
    json::Value poolDevices(const PoolSection& p) const;
    // Cache (cache_cmds.cpp): tunables from the config, tunable.* and arc.*.
    bool applyTunables();
    json::Value cmdTunable(const std::string& sub, const json::Value& args);
    json::Value cmdArc(const std::string& sub);
    json::Value cacheSummary() const;

    Config m_config;
    std::string m_mode;
    std::chrono::steady_clock::time_point m_started;
    ControlServer m_control;
    std::unique_ptr<iscsi::IscsiService> m_iscsi;
    std::unique_ptr<smb::SmbService> m_smb;
    std::unique_ptr<nbd::NbdService> m_nbd;
    bool m_engineUp = false;
    std::unique_ptr<PoolManager> m_pools;

    std::mutex m_stopMutex;
    std::condition_variable m_stopCv;
    bool m_stopRequested = false;
    std::string m_stopReason;
};

} // namespace userzfs::daemon
