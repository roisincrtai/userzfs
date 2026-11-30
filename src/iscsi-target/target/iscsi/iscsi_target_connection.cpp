#include "iscsi_target_connection.h"
#include "iscsi_target_session.h"
#include <mutex>
#include <stdexcept>
#include <algorithm>
#include <cstring>
#include <array>

// ============================================================================
// Constructor / Destructor
// ============================================================================

IscsiTargetConnection::IscsiTargetConnection(SOCKET_TYPE socketFd,
                                             IscsiTargetSession* session,
                                             const std::string& peerAddr,
                                             uint16_t peerPort,
                                             const std::string& localAddr)
    : m_tcpConnection(std::make_unique<TcpConnection>(socketFd)),
      m_session(session),
      m_peerAddr(peerAddr),
      m_peerPort(peerPort),
      m_localAddr(localAddr),
      m_running(true),
      m_headerDigestEnabled(false),
      m_dataDigestEnabled(false) {
    try {
        m_tcpConnection->setTcpNoDelay(true);
        m_tcpConnection->setSocketBufferSize(2097152, 2097152); // 2 MB send/recv buffers
    } catch (...) {
        // Best-effort tuning; connection still usable if it fails.
    }
    // Start the read thread
    m_readThread = std::make_unique<std::thread>(&IscsiTargetConnection::readLoop, this);
}

IscsiTargetConnection::~IscsiTargetConnection() {
    close();
}

// ============================================================================
// PDU Send
// ============================================================================

void IscsiTargetConnection::sendPdu(const IscsiPdu& pdu) {
    if (!m_tcpConnection || !m_tcpConnection->isConnected()) {
        throw std::runtime_error("IscsiTargetConnection::sendPdu: not connected");
    }

    std::lock_guard<std::mutex> lock(m_sendMutex);

    // Serialize PDU with optional digest insertion
    ByteArray wireData = serializePduWithDigests(pdu);
    m_tcpConnection->send(wireData.data(), wireData.size());
}

void IscsiTargetConnection::sendWireData(const ByteArray& wireData) {
    if (!m_tcpConnection || !m_tcpConnection->isConnected()) {
        throw std::runtime_error("IscsiTargetConnection::sendWireData: not connected");
    }

    std::lock_guard<std::mutex> lock(m_sendMutex);
    m_tcpConnection->send(wireData.data(), wireData.size());
}

// ============================================================================
// Connection Management
// ============================================================================

void IscsiTargetConnection::close() {
    m_running = false;

    // Close the socket to interrupt any blocked recv() in read thread
    if (m_tcpConnection) {
        m_tcpConnection->close();
    }

    // Wait for read thread to finish
    if (m_readThread && m_readThread->joinable()) {
        m_readThread->join();
    }
}

// Note: setDigests(bool, bool) is inline in the header file for performance

// ============================================================================
// Read Loop
// ============================================================================

void IscsiTargetConnection::readLoop() {
    try {
        while (m_running) {
            if (!readPdu()) {
                // Connection closed or error
                break;
            }
        }
    } catch (const std::exception&) {
        // Connection closed or error occurred
    }

    m_running = false;
    if (m_tcpConnection) {
        // Ensure isConnected() flips false immediately so session queries
        // drop terminated connections from UI on the next refresh.
        m_tcpConnection->close();
    }
    if (m_disconnectedCallback) {
        m_disconnectedCallback();
    }
}

bool IscsiTargetConnection::readPdu() {
    if (!m_tcpConnection || !m_tcpConnection->isConnected()) {
        return false;
    }

    try {
        auto readLE32 = [](const uint8_t* p) -> uint32_t {
            return static_cast<uint32_t>(p[0]) |
                   (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) |
                   (static_cast<uint32_t>(p[3]) << 24);
        };

        // Step 1: Read 48-byte BHS (+ any AHS, which the digest covers too).
        uint8_t bhsBuffer[ISCSI_BHS_SIZE];
        m_tcpConnection->readExact(bhsBuffer, ISCSI_BHS_SIZE);
        ByteArray header(bhsBuffer, bhsBuffer + ISCSI_BHS_SIZE);
        const uint32_t ahsLen = static_cast<uint32_t>(bhsBuffer[4]) * 4;
        if (ahsLen > 0) {
            header.resize(ISCSI_BHS_SIZE + ahsLen);
            m_tcpConnection->readExact(header.data() + ISCSI_BHS_SIZE, ahsLen);
        }

        // Step 2: Optional header digest on the wire immediately follows BHS.
        if (m_headerDigestEnabled) {
            std::array<uint8_t, 4> digestBytes{};
            m_tcpConnection->readExact(digestBytes.data(), digestBytes.size());
            const uint32_t received = readLE32(digestBytes.data());
            const uint32_t computed = IscsiPdu::computeCRC32C(header.data(), header.size());
            if (received != computed) {
                // The lengths in this header cannot be trusted, so the stream
                // is lost: drop the connection (RFC 7143 §7.8, ERL 0).
                IscsiLogger::instance()->warn("Connection", "Header digest error: closing the connection");
                return false;
            }
        }

        // (PDUs other than Login before Full Feature Phase are refused by the
        // session, which sees them in order with the login exchange.)

        // Step 3: Parse data segment length from bytes 5-7 (big-endian 3-byte value)
        uint32_t dataLen = (static_cast<uint32_t>(bhsBuffer[5]) << 16) |
                          (static_cast<uint32_t>(bhsBuffer[6]) << 8) |
                          static_cast<uint32_t>(bhsBuffer[7]);

        // A data segment longer than this side ever accepts is a protocol
        // error, not a reason to allocate up to 16 MiB per connection.
        const uint32_t limit = std::max<uint32_t>(
            m_session ? m_session->maxRecvDataSegmentLength() : 0, 262144) + 65536;
        if (dataLen > limit) {
            IscsiLogger::instance()->warn("Connection", "Data segment of " + std::to_string(dataLen) +
                                          " bytes exceeds " + std::to_string(limit) + ": closing the connection");
            return false;
        }

        // Step 4: Calculate padding
        uint32_t padding = (4 - (dataLen % 4)) % 4;
        uint32_t totalDataAndPadding = dataLen + padding;

        // Step 5: Read data segment + padding
        ByteArray dataSegment(totalDataAndPadding, 0);
        if (totalDataAndPadding > 0) {
            m_tcpConnection->readExact(dataSegment.data(), totalDataAndPadding);
        }

        // Step 6: Optional data digest after padded data.
        if (m_dataDigestEnabled && totalDataAndPadding > 0) {
            std::array<uint8_t, 4> digestBytes{};
            m_tcpConnection->readExact(digestBytes.data(), digestBytes.size());
            const uint32_t received = readLE32(digestBytes.data());
            const uint32_t computed = IscsiPdu::computeCRC32C(dataSegment.data(), totalDataAndPadding);
            if (received != computed) {
                // Discard the PDU and say so (RFC 7143 §7.8): Reject with
                // reason Data (payload) Digest Error; the initiator retries.
                IscsiLogger::instance()->warn("Connection", "Data digest error: PDU rejected");
                if (m_session) m_session->rejectPdu(bhsBuffer, 0x02);
                return true;
            }
        }

        // Step 7: Construct IscsiPdu and call callback
        dataSegment.resize(dataLen);
        IscsiPdu pdu = IscsiPdu::deserializeFromRaw(bhsBuffer, dataSegment.data(), dataLen);

        if (m_pduReceivedCallback) {
            m_pduReceivedCallback(pdu);
        } else if (m_session) {
            m_session->onPduReceived(pdu);
        }

        // The session asked to close (login reject, cold reset, ...).
        return !(m_session && m_session->disconnectRequested());

    } catch (const std::runtime_error& e) {
        // Connection closed or I/O error
        return false;
    }
}

// ============================================================================
// Serialize PDU with Digest
// ============================================================================

ByteArray IscsiTargetConnection::serializePduWithDigests(const IscsiPdu& pdu) {
    auto appendLE32 = [](ByteArray& out, uint32_t value) {
        out.push_back(static_cast<uint8_t>(value & 0xFF));
        out.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>((value >> 16) & 0xFF));
        out.push_back(static_cast<uint8_t>((value >> 24) & 0xFF));
    };

    ByteArray baseData = pdu.serialize();
    if (baseData.size() < ISCSI_BHS_SIZE) {
        throw std::runtime_error("IscsiTargetConnection::serializePduWithDigests: invalid PDU");
    }

    const bool headerDigestEnabled = m_headerDigestEnabled.load(std::memory_order_acquire);
    const bool dataDigestEnabled = m_dataDigestEnabled.load(std::memory_order_acquire);
    if (!headerDigestEnabled && !dataDigestEnabled) {
        return baseData;
    }

    const size_t dataAndPadLen = baseData.size() - ISCSI_BHS_SIZE;
    const size_t headerDigestLen = headerDigestEnabled ? 4 : 0;
    const size_t dataDigestLen = (dataDigestEnabled && dataAndPadLen > 0) ? 4 : 0;

    ByteArray wireData;
    wireData.reserve(ISCSI_BHS_SIZE + headerDigestLen + dataAndPadLen + dataDigestLen);

    const uint8_t* bhsPtr = baseData.data();
    wireData.insert(wireData.end(), bhsPtr, bhsPtr + ISCSI_BHS_SIZE);

    if (headerDigestEnabled) {
        appendLE32(wireData, IscsiPdu::computeCRC32C(bhsPtr, ISCSI_BHS_SIZE));
    }

    if (dataAndPadLen > 0) {
        const uint8_t* dataPtr = baseData.data() + ISCSI_BHS_SIZE;
        wireData.insert(wireData.end(), dataPtr, dataPtr + dataAndPadLen);
        if (dataDigestEnabled) {
            appendLE32(wireData, IscsiPdu::computeCRC32C(dataPtr, dataAndPadLen));
        }
    }

    return wireData;
}
