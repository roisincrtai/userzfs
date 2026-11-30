#pragma once

#include <cstdint>
#include <memory>
#include <thread>
#include <atomic>
#include <functional>
#include <mutex>

#include "net/tcp_connection.h"
#include "iscsi/iscsi_types.h"
#include "iscsi/iscsi_pdu.h"

// Forward declarations
class IscsiTargetSession;

// ============================================================================
// IscsiTargetConnection — C++17 iSCSI connection (replaces Swift layer)
// ============================================================================
//
// Architecture:
//   - Wraps a TcpConnection for a single iSCSI session
//   - Runs a dedicated read thread that:
//     * Reads 48-byte PDU Basic Header Segment (BHS)
//     * Extracts data segment length from bytes 5-7
//     * Reads data segment + padding
//     * Optionally reads header/data digests
//     * Constructs IscsiPdu and calls session's onPduReceived()
//   - Sends via sendPdu() (with digest insertion) or sendWireData() (pre-serialized)
//   - Thread-safe: uses mutex for send operations
//
// Callback model:
//   onPduReceived(const IscsiPdu& pdu) called by read thread
//
// Lifecycle:
//   - Created after TCP connection accepted
//   - Destroyed when session ends (read thread exits, socket closes)

class IscsiTargetConnection {
public:
    // Callback type: invoked when a complete PDU is received
    using PduReceivedCallback = std::function<void(const IscsiPdu& pdu)>;
    using DisconnectedCallback = std::function<void()>;

    // Constructor: create from raw socket and optional session
    explicit IscsiTargetConnection(SOCKET_TYPE socketFd,
                                   IscsiTargetSession* session = nullptr,
                                   const std::string& peerAddr = "unknown",
                                   uint16_t peerPort = 0,
                                   const std::string& localAddr = "unknown");

    // Destructor: stops read thread and closes socket
    ~IscsiTargetConnection();

    // Delete copy, allow move
    IscsiTargetConnection(const IscsiTargetConnection&) = delete;
    IscsiTargetConnection& operator=(const IscsiTargetConnection&) = delete;
    IscsiTargetConnection(IscsiTargetConnection&&) = delete;
    IscsiTargetConnection& operator=(IscsiTargetConnection&&) = delete;

    // ─── PDU Send ──────────────────────────────────────────────────

    // Send a PDU with optional header/data digest insertion
    // Thread-safe (can be called from any thread)
    void sendPdu(const IscsiPdu& pdu);

    // Send pre-serialized wire data (digests already included)
    // Used for bulk DATA_IN transfers to avoid per-PDU serialization
    // Thread-safe
    void sendWireData(const ByteArray& wireData);

    // ─── Connection Management ────────────────────────────────────────

    // Close the connection (stop read thread and close socket)
    void close();

    // Check if still connected
    bool isConnected() const { return m_tcpConnection && m_tcpConnection->isConnected(); }

    // ─── Socket Info ────────────────────────────────────────────────

    std::string peerAddress() const { return m_peerAddr; }
    uint16_t peerPort() const { return m_peerPort; }
    std::string localAddress() const { return m_localAddr; }

    // ─── Digest Configuration ────────────────────────────────────────

    // Enable/disable header and data digest support
    void setHeaderDigest(bool enable) { m_headerDigestEnabled = enable; }
    void setDataDigest(bool enable) { m_dataDigestEnabled = enable; }

    // Set both header and data digest in one call
    void setDigests(bool headerDigest, bool dataDigest) {
        m_headerDigestEnabled = headerDigest;
        m_dataDigestEnabled = dataDigest;
    }

    // Query current digest state
    bool headerDigestEnabled() const { return m_headerDigestEnabled; }
    bool dataDigestEnabled() const { return m_dataDigestEnabled; }

    // ─── Callback ────────────────────────────────────────────────

    // Set the PDU received callback
    void setPduReceivedCallback(PduReceivedCallback callback) {
        m_pduReceivedCallback = callback;
    }

    void setDisconnectedCallback(DisconnectedCallback callback) {
        m_disconnectedCallback = callback;
    }

    // Get raw TCP connection (for advanced use)
    TcpConnection* tcpConnection() { return m_tcpConnection.get(); }

private:
    std::unique_ptr<TcpConnection> m_tcpConnection;
    IscsiTargetSession* m_session;
    PduReceivedCallback m_pduReceivedCallback;
    DisconnectedCallback m_disconnectedCallback;

    std::string m_peerAddr;
    uint16_t m_peerPort;
    std::string m_localAddr;

    // Read thread
    std::unique_ptr<std::thread> m_readThread;
    std::atomic<bool> m_running;

    // Digest support
    std::atomic<bool> m_headerDigestEnabled;
    std::atomic<bool> m_dataDigestEnabled;

    // Send mutex (protects sendPdu/sendWireData)
    mutable std::mutex m_sendMutex;

    // Read loop (runs in dedicated thread)
    void readLoop();

    // Helper to read a complete PDU
    // Returns true if PDU was successfully read, false if connection closed
    bool readPdu();

    // Helper to serialize a PDU with optional digests
    ByteArray serializePduWithDigests(const IscsiPdu& pdu);
};
