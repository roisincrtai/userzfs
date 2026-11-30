#include "session_context.h"
#include "iscsi/iscsi_logger.h"
#include <mutex>
#include <cstdio>
#include <exception>

SessionContext::SessionContext(const std::string& peerAddr, uint16_t peerPort, const std::string& localAddr)
    : m_peerAddr(peerAddr),
      m_peerPort(peerPort),
      m_localAddr(localAddr),
      m_cmdRunning(true),
      m_stopped(false),
      m_nopRunning(true)
{
    m_session = std::make_unique<IscsiTargetSession>("");
    if (m_session) {
        // CMD thread -> I/O thread path (equivalent to Qt sendPduRequested/sendWireDataRequested).
        m_session->setSendCallback([this](const ByteArray& wireData) {
            std::lock_guard<std::mutex> guard(m_connectionMutex);
            if (m_connection && m_connection->isConnected()) {
                try {
                    m_connection->sendWireData(wireData);
                } catch (...) {
                    // Connection can race closed during teardown.
                }
            }
            if (m_sendCallback) {
                m_sendCallback(wireData);
            }
        });

        // CMD thread -> I/O thread digest state propagation.
        m_session->setDigestNegotiatedCallback([this](bool headerDigest, bool dataDigest) {
            std::lock_guard<std::mutex> guard(m_connectionMutex);
            if (m_connection) {
                m_connection->setDigests(headerDigest, dataDigest);
            }
        });

        m_session->setConnectionInfo(m_peerAddr, m_peerPort, m_localAddr);
    }

    // Dedicated command-plane thread, matching Qt's per-session CMD worker.
    m_cmdThread = std::thread(&SessionContext::commandLoop, this);

    // NOP keep-alive timer thread (matches Qt's initNopTimer on CMD thread).
    m_nopThread = std::thread(&SessionContext::nopTimerLoop, this);

    log("Session", "SessionContext created for " + peerAddr + ":" + std::to_string(peerPort));
}

SessionContext::~SessionContext() {
    m_stopped = true;
    closeConnection();

    // Stop NOP timer thread
    m_nopRunning = false;
    m_nopCv.notify_all();
    if (m_nopThread.joinable()) {
        m_nopThread.join();
    }

    // Stop CMD thread
    m_cmdRunning = false;
    m_queueCv.notify_all();
    if (m_cmdThread.joinable()) {
        m_cmdThread.join();
    }
}

IscsiTargetSession* SessionContext::session() const {
    return m_session.get();
}

uint16_t SessionContext::tsih() const {
    return m_session ? m_session->tsih() : 0;
}

ByteArray SessionContext::isid() const {
    return m_session ? m_session->isid() : ByteArray();
}

std::string SessionContext::initiatorName() const {
    return m_session ? m_session->initiatorName() : "";
}

bool SessionContext::isLoggedIn() const {
    return m_session && m_session->state() == SessionState::LoggedIn;
}

bool SessionContext::isConnectionActive() const {
    std::lock_guard<std::mutex> guard(m_connectionMutex);
    return m_connection && m_connection->isConnected();
}

void SessionContext::setSendPduCallback(SendPduCallback callback) {
    m_sendCallback = callback;
}

void SessionContext::onConnectionReady() {
    log("Session", "Connection ready");
}

void SessionContext::onSessionFinished() {
    log("Session", "Session finished");
    closeConnection();
    m_stopped = true;
}

bool SessionContext::attachConnection(SOCKET_TYPE socketFd,
                                      const std::string& peerAddr,
                                      uint16_t peerPort,
                                      const std::string& localAddr)
{
    if (m_stopped.load()) {
        return false;
    }

    try {
        std::lock_guard<std::mutex> guard(m_connectionMutex);
        m_connection = std::make_unique<IscsiTargetConnection>(socketFd, m_session.get(), peerAddr, peerPort, localAddr);
        m_connection->setPduReceivedCallback([this](const IscsiPdu& pdu) {
            enqueuePdu(pdu);
        });
        m_connection->setDisconnectedCallback([this]() {
            if (m_session) {
                m_session->onConnectionLost();
            }
        });
        if (m_session) {
            m_session->setConnectionInfo(peerAddr, peerPort, localAddr);
        }
        return true;
    } catch (const std::exception& e) {
        log("Session", std::string("Failed to attach TCP connection: ") + e.what());
        return false;
    }
}

void SessionContext::closeConnection() {
    std::unique_ptr<IscsiTargetConnection> connectionToClose;
    {
        std::lock_guard<std::mutex> guard(m_connectionMutex);
        connectionToClose = std::move(m_connection);
    }
    if (connectionToClose) {
        connectionToClose->close();
    }
}

void SessionContext::enqueuePdu(const IscsiPdu& pdu) {
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        if (!m_cmdRunning.load()) {
            return;
        }
        m_rxQueue.push_back(pdu);
    }
    m_queueCv.notify_one();
}

void SessionContext::commandLoop() {
    while (m_cmdRunning.load()) {
        IscsiPdu pdu;
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_queueCv.wait(lock, [this] {
                return !m_cmdRunning.load() || !m_rxQueue.empty();
            });
            if (!m_cmdRunning.load()) {
                break;
            }
            pdu = std::move(m_rxQueue.front());
            m_rxQueue.pop_front();
        }

        if (!m_session) {
            continue;
        }
        try {
            m_session->onPduReceived(pdu);
        } catch (const std::exception& e) {
            log("Session", std::string("CMD loop exception: ") + e.what());
        } catch (...) {
            log("Session", "CMD loop exception");
        }
        // Login reject, cold reset, protocol error: the session is done.
        if (m_session->disconnectRequested()) {
            closeConnection();
        }
    }
}

void SessionContext::nopTimerLoop() {
    while (m_nopRunning.load()) {
        int intervalMs = m_session ? m_session->nopIntervalMs() : 30000;
        if (intervalMs <= 0) intervalMs = 30000;

        {
            std::unique_lock<std::mutex> lock(m_nopMutex);
            m_nopCv.wait_for(lock, std::chrono::milliseconds(intervalMs), [this] {
                return !m_nopRunning.load();
            });
        }

        if (!m_nopRunning.load()) break;

        if (m_session) {
            try {
                m_session->onNopTimerFired();
            } catch (...) {
                // Best-effort NOP — don't crash the timer thread.
            }
        }
    }
}

void SessionContext::log(const std::string& category, const std::string& message) {
    IscsiLogger::instance()->info(category, message);
}
