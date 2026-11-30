#include "iscsi_target.h"
#include "iscsi_target_session.h"
#include "iscsi_portal.h"
#include "session_context.h"
#include "../lun/lun_manager.h"
#include "../config/target_config_manager.h"
#include "iscsi/iscsi_logger.h"
#include <mutex>
#include <cstdio>
#include <shared_mutex>

namespace {

template <typename Collector>
void collect_active_sessions(const std::vector<SessionContext*>& contexts, Collector&& collector) {
    for (auto* ctx : contexts) {
        if (!ctx || !ctx->isLoggedIn() || !ctx->isConnectionActive()) {
            continue;
        }
        if (auto* session = ctx->session()) {
            collector(session);
        }
    }
}

} // namespace

IscsiTarget::IscsiTarget(DiskManager* diskManager, TargetConfigManager* configManager)
    : m_diskManager(diskManager),
      m_configManager(configManager),
      m_portal(nullptr)
{
    log("Target", "IscsiTarget initialized");
    m_portal = new IscsiPortal(this);
    m_portal->setNewConnectionCallback(
        [this](SOCKET_TYPE socketFd, const std::string& peerAddr, uint16_t peerPort, const std::string& localAddr) {
            this->onNewConnection(socketFd, peerAddr, peerPort, localAddr);
        }
    );
}

IscsiTarget::~IscsiTarget() {
    // Clean up portal
    if (m_portal) {
        delete m_portal;
        m_portal = nullptr;
    }

    std::unique_lock guard(m_stateLock);

    // Clean up all sessions
    for (auto ctx : m_sessionContexts) {
        delete ctx;
    }
    m_sessionContexts.clear();

    for (auto ctx : m_pendingContexts) {
        delete ctx;
    }
    m_pendingContexts.clear();

    // Clean up LUN managers
    for (auto& [name, lunMgr] : m_lunManagers) {
        delete lunMgr;
    }
    m_lunManagers.clear();
}

bool IscsiTarget::addTarget(const TargetConfig& config) {
    std::unique_lock guard(m_stateLock);
    if (m_targets.count(config.targetName)) {
        log("Target", "Target already exists: " + config.targetName);
        return false;
    }

    m_targets[config.targetName] = config;

    // Create LUN manager for this target
    LunManager* lunManager = new LunManager(m_diskManager);
    m_lunManagers[config.targetName] = lunManager;

    log("Target", "iSCSI target added: " + config.targetName);
    return true;
}

bool IscsiTarget::reloadIscsiConfig() {
    // Sessions read the config under m_stateLock when they are created.
    std::unique_lock guard(m_stateLock);
    return m_configManager && m_configManager->reloadIscsiSection();
}

void IscsiTarget::removeTarget(const std::string& targetName) {
    std::unique_lock guard(m_stateLock);
    if (!m_targets.count(targetName)) {
        return;
    }

    m_targets.erase(targetName);

    auto lunIt = m_lunManagers.find(targetName);
    if (lunIt != m_lunManagers.end()) {
        delete lunIt->second;
        m_lunManagers.erase(lunIt);
    }

    log("Target", "iSCSI target removed: " + targetName);
}

void IscsiTarget::updateTarget(const TargetConfig& config) {
    std::unique_lock guard(m_stateLock);
    if (!m_targets.count(config.targetName)) {
        return;
    }

    m_targets[config.targetName] = config;
    log("Target", "iSCSI target updated: " + config.targetName);
}

std::vector<TargetConfig> IscsiTarget::targets() const {
    std::shared_lock guard(m_stateLock);
    std::vector<TargetConfig> result;
    for (const auto& [name, config] : m_targets) {
        result.push_back(config);
    }
    return result;
}

TargetConfig IscsiTarget::targetConfig(const std::string& targetName) const {
    std::shared_lock guard(m_stateLock);
    auto it = m_targets.find(targetName);
    if (it != m_targets.end()) {
        return it->second;
    }
    return TargetConfig();
}

bool IscsiTarget::hasTarget(const std::string& targetName) const {
    std::shared_lock guard(m_stateLock);
    return m_targets.count(targetName) > 0;
}

LunManager* IscsiTarget::lunManager(const std::string& targetName) {
    std::shared_lock guard(m_stateLock);
    auto it = m_lunManagers.find(targetName);
    if (it != m_lunManagers.end()) {
        return it->second;
    }
    return nullptr;
}

std::vector<IscsiTargetSession*> IscsiTarget::activeSessions() const {
    std::shared_lock guard(m_stateLock);
    std::vector<IscsiTargetSession*> result;
    collect_active_sessions(m_sessionContexts, [&result](IscsiTargetSession* session) {
        result.push_back(session);
    });
    collect_active_sessions(m_pendingContexts, [&result](IscsiTargetSession* session) {
        result.push_back(session);
    });
    return result;
}

std::vector<IscsiTargetSession*> IscsiTarget::sessionsForTarget(const std::string& targetName) const {
    std::shared_lock guard(m_stateLock);
    std::vector<IscsiTargetSession*> result;
    collect_active_sessions(m_sessionContexts, [&result, &targetName](IscsiTargetSession* session) {
        if (session->targetName() == targetName) {
            result.push_back(session);
        }
    });
    collect_active_sessions(m_pendingContexts, [&result, &targetName](IscsiTargetSession* session) {
        if (session->targetName() == targetName) {
            result.push_back(session);
        }
    });
    return result;
}

int IscsiTarget::sessionCount() const {
    std::shared_lock guard(m_stateLock);
    return static_cast<int>(m_sessionContexts.size() + m_pendingContexts.size());
}

int IscsiTarget::sessionCountForTarget(const std::string& targetName) const {
    std::shared_lock guard(m_stateLock);
    int count = 0;
    auto countSessions = [&count, &targetName](IscsiTargetSession* session) {
        if (session->targetName() == targetName) {
            ++count;
        }
    };
    collect_active_sessions(m_sessionContexts, countSessions);
    collect_active_sessions(m_pendingContexts, countSessions);
    return count;
}

std::vector<TargetSessionSnapshot> IscsiTarget::sessionSnapshotsForTarget(const std::string& targetName) const {
    std::shared_lock guard(m_stateLock);
    std::vector<TargetSessionSnapshot> result;
    auto appendSnapshot = [&result, &targetName](IscsiTargetSession* session) {
        if (session->targetName() != targetName) {
            return;
        }

        TargetSessionSnapshot snapshot;
        snapshot.initiatorName = session->initiatorName();
        snapshot.initiatorAddress = session->peerAddress();
        snapshot.initiatorPort = session->peerPort();
        snapshot.bytesRead = session->bytesRead();
        snapshot.bytesWritten = session->bytesWritten();
        snapshot.commandCount = session->commandCount();
        snapshot.outstandingCommandCount = session->outstandingCommandCount();

        // ISID as hex string
        ByteArray isid = session->isid();
        char hexBuf[16];
        std::string isidHex;
        for (size_t i = 0; i < isid.size(); ++i) {
            snprintf(hexBuf, sizeof(hexBuf), "%02X", static_cast<uint8_t>(isid[i]));
            isidHex += hexBuf;
        }
        snapshot.isidHex = isidHex;
        snapshot.tsih = session->tsih();
        snapshot.sessionState = static_cast<uint8_t>(session->state());

        // Sequence numbers
        snapshot.statSN = session->statSN();
        snapshot.expCmdSN = session->expCmdSN();
        snapshot.maxCmdSN = session->maxCmdSN();

        // Negotiated parameters
        snapshot.maxRecvDataSegmentLength = session->maxRecvDataSegmentLength();
        snapshot.maxBurstLength = session->maxBurstLength();
        snapshot.firstBurstLength = session->firstBurstLength();
        snapshot.initialR2T = session->initialR2T();
        snapshot.immediateData = session->immediateData();
        snapshot.maxOutstandingR2T = session->maxOutstandingR2T();
        snapshot.errorRecoveryLevel = session->errorRecoveryLevel();
        snapshot.headerDigest = session->activeHeaderDigest();
        snapshot.dataDigest = session->activeDataDigest();
        snapshot.commandWindowSize = session->commandWindowSize();
        snapshot.defaultTime2Wait = session->defaultTime2Wait();
        snapshot.defaultTime2Retain = session->defaultTime2Retain();
        snapshot.maxConnPerSession = session->maxConnPerSession();

        snapshot.connectedSeconds = session->connectedSeconds();

        result.push_back(std::move(snapshot));
    };
    collect_active_sessions(m_sessionContexts, appendSnapshot);
    collect_active_sessions(m_pendingContexts, appendSnapshot);
    return result;
}

std::vector<std::string> IscsiTarget::targetNames() const {
    std::shared_lock guard(m_stateLock);
    std::vector<std::string> result;
    for (const auto& [name, config] : m_targets) {
        result.push_back(name);
    }
    return result;
}

DiskManager* IscsiTarget::diskManager() const {
    return m_diskManager;
}

IscsiPortal* IscsiTarget::portal() const {
    return m_portal;
}

bool IscsiTarget::startPortal(const std::string& address, uint16_t port) {
    if (!m_portal) {
        log("Target", "Portal not initialized");
        return false;
    }
    try {
        m_portal->start(address, port);
        log("Target", "Portal started on " + address + ":" + std::to_string(port));
        return true;
    } catch (const std::exception& e) {
        log("Target", std::string("Failed to start portal: ") + e.what());
        return false;
    }
}

void IscsiTarget::stopPortal() {
    if (!m_portal) {
        return;
    }
    m_portal->stop();

    std::unique_lock guard(m_stateLock);
    for (auto* ctx : m_sessionContexts) {
        delete ctx;
    }
    m_sessionContexts.clear();

    for (auto* ctx : m_pendingContexts) {
        delete ctx;
    }
    m_pendingContexts.clear();

    log("Target", "Portal stopped");
}

bool IscsiTarget::isPortalRunning() const {
    if (!m_portal) {
        return false;
    }
    return m_portal->isListening();
}

void IscsiTarget::setErrorCallback(ErrorCallback callback) {
    m_errorCallback = callback;
}

IscsiTargetSession* IscsiTarget::onNewConnection(SOCKET_TYPE socketFd,
                                                const std::string& peerAddr,
                                                uint16_t peerPort,
                                                const std::string& localAddr)
{
    auto cleanup = [](std::vector<SessionContext*>& contexts) {
        auto it = contexts.begin();
        while (it != contexts.end()) {
            SessionContext* ctx = *it;
            const bool drop =
                (ctx == nullptr) ||
                (!ctx->isConnectionActive()) ||
                (ctx->session() &&
                 (ctx->session()->state() == SessionState::LoggedOut ||
                  ctx->session()->state() == SessionState::Failed));
            if (drop) {
                delete ctx;
                it = contexts.erase(it);
            } else {
                ++it;
            }
        }
    };
    log("Target", "New connection from " + peerAddr + ":" + std::to_string(peerPort));

    // Create session context
    SessionContext* ctx = new SessionContext(peerAddr, peerPort, localAddr);

    // Create session object
    IscsiTargetSession* session = ctx->session();
    if (!session) {
        log("Target", "Failed to create session");
        delete ctx;
        return nullptr;
    }

    {
        std::unique_lock guard(m_stateLock);
        cleanup(m_sessionContexts);
        cleanup(m_pendingContexts);

        const uint16_t portalPort = m_portal ? m_portal->port() : 3260;
        std::vector<std::string> availableTargets;
        availableTargets.reserve(m_targets.size());
        std::map<std::string, TargetAuthConfig> authCfgMap;
        for (const auto& [name, cfg] : m_targets) {
            availableTargets.push_back(name);
            authCfgMap[name] = cfg.authConfig;
        }

        session->setAvailableTargets(availableTargets, portalPort);
        session->setLunManagerMap(m_lunManagers);
        session->setAuthConfigMap(authCfgMap);
        if (m_configManager) {
            session->applyIscsiConfig(m_configManager->iscsiConfig());
        }

        if (!ctx->attachConnection(socketFd, peerAddr, peerPort, localAddr)) {
            log("Target", "Failed to attach TCP connection to session");
            delete ctx;
            return nullptr;
        }

        // Track session after the connection is fully wired up.
        m_pendingContexts.push_back(ctx);
    }

    log("Target", "Session created for initiator");
    return session;
}

void IscsiTarget::log(const std::string& category, const std::string& message) {
    IscsiLogger::instance()->info(category, message);
}
