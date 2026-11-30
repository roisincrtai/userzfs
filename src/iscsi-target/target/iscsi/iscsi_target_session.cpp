#include "iscsi_target_session.h"
#include "../lun/lun_manager.h"
#include "iscsi/iscsi_logger.h"
#include "scsi/scsi_command.h"
#include "scsi/scsi_opcode_names.h"
#include <mutex>
#include <cstring>
#include <cstdio>
#include <algorithm>
#include <cctype>
#include <random>
#include "iscsi/digest.h"

// Helper: Parse LBA and transfer length from CDB
static void parseLbaAndLength(const ByteArray& cdb, uint64_t& lba, uint32_t& transferLength) {
    uint8_t opcode = static_cast<uint8_t>(cdb[0]);
    lba = 0;
    transferLength = 0;

    auto u = [&](int i) -> uint64_t { return static_cast<uint8_t>(cdb[i]); };

    switch (opcode) {
    case 0x08: case 0x0A: // Read6, Write6
        lba = ((u(1) & 0x1F) << 16) | (u(2) << 8) | u(3);
        transferLength = static_cast<uint32_t>(u(4));
        if (transferLength == 0) transferLength = 256;
        break;
    case 0x28: case 0x2A: case 0x2E: case 0x2F: // Read10, Write10, WriteVerify10, Verify10
        lba = (u(2) << 24) | (u(3) << 16) | (u(4) << 8) | u(5);
        transferLength = static_cast<uint32_t>((u(7) << 8) | u(8));
        break;
    case 0xA8: case 0xAA: case 0xAE: case 0xAF: // Read12, Write12, WriteVerify12, Verify12
        lba = (u(2) << 24) | (u(3) << 16) | (u(4) << 8) | u(5);
        transferLength = static_cast<uint32_t>((u(6) << 24) | (u(7) << 16) | (u(8) << 8) | u(9));
        break;
    case 0x88: case 0x8A: case 0x8E: // Read16, Write16, WriteVerify16
        lba = (u(2) << 56) | (u(3) << 48) | (u(4) << 40) | (u(5) << 32)
            | (u(6) << 24) | (u(7) << 16) | (u(8) << 8)  | u(9);
        transferLength = static_cast<uint32_t>((u(10) << 24) | (u(11) << 16) | (u(12) << 8) | u(13));
        break;
    }
}

// Constructor
IscsiTargetSession::IscsiTargetSession(const std::string& targetName, LunManager* lunManager)
    : m_lunManager(lunManager),
      m_targetName(targetName),
      m_state(static_cast<int>(SessionState::Free)),
      m_peerPort(0),
      m_connectionLost(false),
      m_tsih(0), m_cid(0),
      m_statSN(0), m_expCmdSN(0), m_maxCmdSN(0),
      m_maxRecvDataSegmentLength(MAX_RECV_DATA_SEGMENT_LENGTH),
      m_maxBurstLength(1048576), m_firstBurstLength(262144),
      m_initialR2T(false), m_immediateData(true),
      m_maxOutstandingR2T(64), m_errorRecoveryLevel(0),
      m_cfgMaxRecvDataSegmentLength(MAX_RECV_DATA_SEGMENT_LENGTH),
      m_cfgMaxBurstLength(1048576), m_cfgFirstBurstLength(262144),
      m_cfgHeaderDigest(false), m_cfgDataDigest(false),
      m_activeHeaderDigest(false), m_activeDataDigest(false),
      m_cfgMaxOutstandingR2T(64), m_cfgMaxConnPerSession(1),
      m_commandWindowSize(64),
      m_cfgDefaultTime2Wait(2), m_cfgDefaultTime2Retain(0),
      m_currentLoginStage(LoginStage::SecurityNegotiation),
      m_authCompleted(false), m_sessionType(SessionType::Normal),
      m_nopIntervalMs(30000), m_logoutHandled(false),
      m_bytesRead(0), m_bytesWritten(0), m_commandCount(0), m_outstandingCommandCount(0),
      m_portalPort(ISCSI_DEFAULT_PORT),
      m_connectedSince(std::chrono::steady_clock::now())
{
    // Generate random ISID (6 bytes)
    m_isid.resize(6);
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<> dis(0, 255);
    for (int i = 0; i < 6; ++i) {
        m_isid[i] = static_cast<uint8_t>(dis(gen));
    }

    generateTSIH();
    setState(SessionState::LoginInProgress);
    log("Session", "iSCSI target session created for " + m_targetName);
}

IscsiTargetSession::~IscsiTargetSession() {
    // Cleanup
}

// ─── Accessors ────────────────────────────────────────────────────────

SessionState IscsiTargetSession::state() const {
    return static_cast<SessionState>(m_state.load(std::memory_order_acquire));
}

std::string IscsiTargetSession::initiatorName() const {
    return m_initiatorName;
}

std::string IscsiTargetSession::targetName() const {
    return m_targetName;
}

uint16_t IscsiTargetSession::tsih() const {
    return m_tsih;
}

ByteArray IscsiTargetSession::isid() const {
    return m_isid;
}

std::string IscsiTargetSession::peerAddress() const {
    return m_peerAddress;
}

uint16_t IscsiTargetSession::peerPort() const {
    return m_peerPort;
}

SessionType IscsiTargetSession::sessionType() const {
    return m_sessionType;
}

uint64_t IscsiTargetSession::bytesRead() const {
    return m_bytesRead.load(std::memory_order_relaxed);
}

uint64_t IscsiTargetSession::bytesWritten() const {
    return m_bytesWritten.load(std::memory_order_relaxed);
}

uint32_t IscsiTargetSession::commandCount() const {
    return m_commandCount.load(std::memory_order_relaxed);
}

uint32_t IscsiTargetSession::outstandingCommandCount() const {
    return m_outstandingCommandCount.load(std::memory_order_relaxed);
}

double IscsiTargetSession::connectedSeconds() const {
    auto now = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(now - m_connectedSince).count();
}

void IscsiTargetSession::beginTrackedScsiCommand() {
    m_commandCount.fetch_add(1, std::memory_order_relaxed);
    m_outstandingCommandCount.fetch_add(1, std::memory_order_relaxed);
}

void IscsiTargetSession::completeTrackedScsiCommand() {
    uint32_t outstanding = m_outstandingCommandCount.load(std::memory_order_relaxed);
    while (outstanding != 0 &&
           !m_outstandingCommandCount.compare_exchange_weak(
               outstanding,
               outstanding - 1U,
               std::memory_order_relaxed,
               std::memory_order_relaxed)) {
    }
}

// ─── Configuration setters ────────────────────────────────────────────

void IscsiTargetSession::setAuthConfig(const TargetAuthConfig& config) {
    m_authConfig = config;
}

void IscsiTargetSession::setAuthConfigMap(const std::map<std::string, TargetAuthConfig>& map) {
    m_authConfigMap = map;
}

void IscsiTargetSession::setLunManager(LunManager* lunManager) {
    m_lunManager = lunManager;
}

void IscsiTargetSession::setLunManagerMap(const std::map<std::string, LunManager*>& map) {
    m_lunManagerMap = map;
}

void IscsiTargetSession::setAvailableTargets(const std::vector<std::string>& targetNames, uint16_t portalPort) {
    m_availableTargetNames = targetNames;
    m_portalPort = portalPort;
}

void IscsiTargetSession::setSessionParameters(uint32_t maxRecvDataSegmentLength,
                                              uint32_t maxBurstLength,
                                              uint32_t firstBurstLength,
                                              bool headerDigest,
                                              bool dataDigest,
                                              int nopIntervalSec)
{
    m_cfgMaxRecvDataSegmentLength = maxRecvDataSegmentLength;
    m_cfgMaxBurstLength = maxBurstLength;
    m_cfgFirstBurstLength = firstBurstLength;
    m_cfgHeaderDigest = headerDigest;
    m_cfgDataDigest = dataDigest;
    m_maxRecvDataSegmentLength = maxRecvDataSegmentLength;
    m_maxBurstLength = maxBurstLength;
    m_firstBurstLength = firstBurstLength;
    m_nopIntervalMs = nopIntervalSec * 1000;
}

void IscsiTargetSession::applyIscsiConfig(const IscsiConfig& cfg) {
    m_cfgMaxRecvDataSegmentLength = std::min(cfg.session.maxRecvDataSegmentLength, MAX_RECV_DATA_SEGMENT_LENGTH);
    m_cfgMaxBurstLength = std::min(cfg.session.maxBurstLength, static_cast<uint32_t>(MAX_BURST_LENGTH));
    m_cfgFirstBurstLength = cfg.session.firstBurstLength;
    m_maxRecvDataSegmentLength = m_cfgMaxRecvDataSegmentLength;
    m_maxBurstLength = m_cfgMaxBurstLength;
    m_firstBurstLength = cfg.session.firstBurstLength;
    m_initialR2T = cfg.session.initialR2T;
    m_immediateData = cfg.session.immediateData;
    m_maxOutstandingR2T = cfg.session.maxOutstandingR2T;
    m_cfgMaxOutstandingR2T = cfg.session.maxOutstandingR2T;
    m_cfgMaxConnPerSession = cfg.session.maxConnPerSession;
    m_commandWindowSize = cfg.session.commandWindowSize;
    m_cfgDefaultTime2Wait = cfg.errorRecovery.defaultTime2Wait;
    m_cfgDefaultTime2Retain = cfg.errorRecovery.defaultTime2Retain;
    m_cfgHeaderDigest = cfg.digest.headerDigest;
    m_cfgDataDigest = cfg.digest.dataDigest;
    m_nopIntervalMs = cfg.timers.nopInterval * 1000;
    m_cfgVendorId = cfg.storageDefaults.defaultVendorId;
    m_cfgProductId = cfg.storageDefaults.defaultProductId;
}

void IscsiTargetSession::setConnectionInfo(const std::string& peerAddr, uint16_t peerPort, const std::string& localAddr) {
    m_peerAddress = peerAddr;
    m_peerPort = peerPort;
    m_localAddress = localAddr;
}

void IscsiTargetSession::onConnectionLost() {
    m_connectionLost = true;
    log("Session", "Connection lost, session state preserved");
}

void IscsiTargetSession::onConnectionRestored() {
    m_connectionLost = false;
    log("Session", "Connection restored");
}

void IscsiTargetSession::requestDisconnect() {
    m_disconnectRequested = true;
}

void IscsiTargetSession::rejectPdu(const uint8_t* bhs, uint8_t reason) {
    IscsiPdu reject = IscsiPdu::createReject();
    reject.setFlags(0x80);
    reject.setResponse(reason);                 // Reason, byte 2
    reject.setInitiatorTaskTag(0xFFFFFFFF);
    reject.setStatSN(nextStatSN());
    reject.setExpCmdSN(m_expCmdSN);
    reject.setMaxCmdSN(m_maxCmdSN);
    reject.setDataSegment(ByteArray(bhs, bhs + 48));
    if (m_sendCallback) {
        m_sendCallback(serializePduForWire(reject));
    }
}

void IscsiTargetSession::onNopTimerFired() {
    if (state() == SessionState::LoggedIn && !m_connectionLost.load()) {
        // Send unsolicited NOP-In (target-originated ping)
        IscsiPdu nop = IscsiPdu::createNopIn();
        nop.setFlags(0x80); // F bit
        nop.setInitiatorTaskTag(0xFFFFFFFF);
        nop.setTargetTransferTag(0xFFFFFFFF);
        nop.setStatSN(nextStatSN());
        nop.setExpCmdSN(m_expCmdSN);
        nop.setMaxCmdSN(m_maxCmdSN);

        if (m_sendCallback) {
            ByteArray wireData = serializePduForWire(nop);
            m_sendCallback(wireData);
        }
    }
}

void IscsiTargetSession::setSendCallback(SendPduCallback callback) {
    m_sendCallback = callback;
}

void IscsiTargetSession::setDigestNegotiatedCallback(DigestNegotiatedCallback callback) {
    m_digestNegotiatedCallback = callback;
}

void IscsiTargetSession::setLogCallback(LogCallback callback) {
    m_logCallback = callback;
}

void IscsiTargetSession::log(const std::string& category, const std::string& message) {
    IscsiLogger::instance()->info(category, message);
    if (m_logCallback) {
        m_logCallback(category, message);
    }
}

// ─── Core session logic ────────────────────────────────────────────────

void IscsiTargetSession::setState(SessionState state) {
    int current = static_cast<int>(state);
    if (m_state.load() != current) {
        std::string stateStr;
        switch (state) {
        case SessionState::Free: stateStr = "Free"; break;
        case SessionState::Active: stateStr = "Active"; break;
        case SessionState::LoginInProgress: stateStr = "LoginInProgress"; break;
        case SessionState::LoggedIn: stateStr = "LoggedIn"; break;
        case SessionState::Failed: stateStr = "Failed"; break;
        case SessionState::LoggedOut: stateStr = "LoggedOut"; break;
        case SessionState::LogoutInProgress: stateStr = "LogoutInProgress"; break;
        default: stateStr = "Unknown"; break;
        }
        m_state.store(current, std::memory_order_release);
        log("Session", "State transition to: " + stateStr);
    }
}

uint32_t IscsiTargetSession::nextStatSN() {
    return m_statSN++;
}

void IscsiTargetSession::generateTSIH() {
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<> dis(1, 0xFFFF);
    m_tsih = static_cast<uint16_t>(dis(gen));
}

// ─── Main PDU receiver ─────────────────────────────────────────────────

void IscsiTargetSession::onPduReceived(const IscsiPdu& pdu) {
    if (m_connectionLost.load(std::memory_order_acquire)) return;

    IscsiOpcode opcode = static_cast<IscsiOpcode>(pdu.opcode());

    // Log non-repeated PDUs — key protocol PDUs only
    if (opcode == IscsiOpcode::LOGIN_REQ || opcode == IscsiOpcode::LOGOUT_REQ ||
        opcode == IscsiOpcode::TEXT_REQ || opcode == IscsiOpcode::TASK_MGMT) {
        char buf[512];
        snprintf(buf, sizeof(buf),
            "Opcode=0x%02x Flags=0x%02x ITT=0x%08x CmdSN=%u ExpStatSN=%u dlength=%u state=%d",
            static_cast<uint8_t>(opcode), pdu.flags(), pdu.initiatorTaskTag(),
            pdu.cmdSN(), pdu.expStatSN(), pdu.dataSegmentLength(),
            m_state.load(std::memory_order_relaxed));
        IscsiLogger::instance()->info("PDU-Recv", buf);
    }

    // Before Full Feature Phase only Login (and Logout) may arrive; anything
    // else, garbage included, ends the connection (RFC 7143 §6.3).
    if (state() != SessionState::LoggedIn && opcode != IscsiOpcode::LOGIN_REQ &&
        opcode != IscsiOpcode::LOGOUT_REQ) {
        log("Error", "PDU opcode " + std::to_string(static_cast<int>(opcode)) +
                     " before login: closing the connection");
        requestDisconnect();
        return;
    }

    // Advance command window for non-immediate PDUs
    if (state() == SessionState::LoggedIn && !pdu.isImmediate() &&
        opcode != IscsiOpcode::DATA_OUT && opcode != IscsiOpcode::LOGIN_REQ) {
        m_expCmdSN = pdu.cmdSN() + 1;
        m_maxCmdSN = m_expCmdSN + m_commandWindowSize;
    }

    switch (opcode) {
    case IscsiOpcode::LOGIN_REQ:
        handleLoginRequest(pdu);
        break;
    case IscsiOpcode::TEXT_REQ:
        handleTextRequest(pdu);
        break;
    case IscsiOpcode::SCSI_CMD:
        if (state() == SessionState::LoggedIn) {
            handleScsiCommand(pdu);
        }
        break;
    case IscsiOpcode::DATA_OUT:
        if (state() == SessionState::LoggedIn) {
            handleDataOut(pdu);
        }
        break;
    case IscsiOpcode::NOP_OUT:
        handleNopOut(pdu);
        break;
    case IscsiOpcode::LOGOUT_REQ:
        handleLogoutRequest(pdu);
        break;
    case IscsiOpcode::TASK_MGMT:
        if (state() == SessionState::LoggedIn) {
            handleTaskManagement(pdu);
        }
        break;
    default: {
        log("Error", "Unhandled iSCSI opcode: " + std::to_string(opcode));
        ByteArray raw = pdu.serialize();
        if (raw.size() >= 48) rejectPdu(raw.data(), 0x05);   // Command not supported
        break;
    }
    }
}

// ─── Login processing ─────────────────────────────────────────────────

void IscsiTargetSession::handleLoginRequest(const IscsiPdu& pdu) {
    uint8_t versionMax = pdu.versionMax();
    uint8_t versionMin = pdu.versionMin();

    // Detailed login request logging
    {
        char buf[512];
        ByteArray isidBytes = pdu.getISID();
        std::string isidHex;
        for (uint8_t b : isidBytes) { char h[3]; snprintf(h, sizeof(h), "%02x", b); isidHex += h; }
        snprintf(buf, sizeof(buf),
            "Login-Request recv: CSG=%u NSG=%u T=%d ver=%u/%u ISID=0x%s TSIH=%u ITT=0x%08x CmdSN=%u ExpStatSN=%u dlength=%u",
            pdu.currentStage(), pdu.nextStage(), pdu.transitBit() ? 1 : 0,
            versionMax, versionMin, isidHex.c_str(), pdu.tsih(),
            pdu.initiatorTaskTag(), pdu.cmdSN(), pdu.expStatSN(), pdu.dataSegmentLength());
        IscsiLogger::instance()->info("Login", buf);
    }

    // Log all text key=value pairs from the login request
    {
        ByteArray seg = pdu.dataSegment();
        size_t p = 0;
        while (p < seg.size()) {
            size_t n = std::find(seg.begin() + p, seg.end(), '\0') - seg.begin();
            if (n >= seg.size()) break;
            std::string kv(seg.begin() + p, seg.begin() + n);
            if (!kv.empty()) {
                IscsiLogger::instance()->info("Login", "  > " + kv);
            }
            p = n + 1;
        }
    }

    if (versionMin > 0x00) {                    // only version 0 exists (RFC 7143)
        log("Login", "Version mismatch");
        IscsiPdu response = createLoginResponse(pdu, 2, 5, pdu.currentStage(), pdu.nextStage(), false);
        if (m_sendCallback) {
            m_sendCallback(serializePduForWire(response));
        }
        return;
    }

    uint32_t initiatorCmdSN = pdu.cmdSN();
    if (m_expCmdSN == 0) {
        m_expCmdSN = initiatorCmdSN;
        m_maxCmdSN = m_expCmdSN + 1;
    }

    // Parse text parameters
    ByteArray textData = pdu.dataSegment();
    std::map<std::string, std::string> params;

    size_t pos = 0;
    while (pos < textData.size()) {
        auto nullPos = std::find(textData.begin() + pos, textData.end(), '\0');
        if (nullPos == textData.end()) break;

        std::string param(textData.begin() + pos, nullPos);
        size_t eqPos = param.find('=');
        if (eqPos != std::string::npos) {
            std::string key = param.substr(0, eqPos);
            std::string value = param.substr(eqPos + 1);
            params[key] = value;
        }
        pos = (nullPos - textData.begin()) + 1;
    }

    uint8_t initiatorCSG = pdu.currentStage();
    uint8_t initiatorNSG = pdu.nextStage();
    bool initiatorTransit = pdu.transitBit();

    {
        char buf[128];
        snprintf(buf, sizeof(buf), "Initiator CSG=%u, NSG=%u, T=%d", initiatorCSG, initiatorNSG, initiatorTransit ? 1 : 0);
        IscsiLogger::instance()->debug("Login", buf);
    }

    // First login PDU: required keys and a target we serve (RFC 7143 §11.13.5).
    if (m_currentLoginStage == LoginStage::SecurityNegotiation && m_initiatorName.empty()
        && initiatorCSG != static_cast<uint8_t>(LoginStage::FullFeaturePhase)) {
        uint8_t detail = 0;
        const bool discovery = params.count("SessionType") && params.at("SessionType") == "Discovery";
        if (!params.count("InitiatorName") || params.at("InitiatorName").empty()) {
            detail = 7;                                             // missing parameter
        } else if (!discovery) {
            auto t = params.find("TargetName");
            if (t == params.end() || t->second.empty()) {
                detail = 7;
            } else if (std::find(m_availableTargetNames.begin(), m_availableTargetNames.end(), t->second)
                       == m_availableTargetNames.end()) {
                detail = 3;                                         // target not found
            }
        }
        if (detail) {
            IscsiPdu response = createLoginResponse(pdu, 2, detail, initiatorCSG, initiatorCSG, false);
            if (m_sendCallback) {
                m_sendCallback(serializePduForWire(response));
            }
            log("Login", std::string("Login rejected: ") + (detail == 3 ? "target not found" : "missing InitiatorName or TargetName"));
            requestDisconnect();
            return;
        }
    }

    // Handle login stages
    auto rejectAuthentication = [&](uint8_t stage) {
        // Status class 2 (initiator error), detail 1: authentication failure.
        IscsiPdu response = createLoginResponse(pdu, 2, 1, stage, stage, false);
        if (m_sendCallback) {
            m_sendCallback(serializePduForWire(response));
        }
        log("Login", "Login rejected: authentication failure");
        requestDisconnect();
    };

    if (initiatorCSG == static_cast<uint8_t>(LoginStage::OperationalNegotiation) &&
        m_currentLoginStage == LoginStage::SecurityNegotiation) {
        IscsiLogger::instance()->debug("Login", "Initiator skipped security stage, syncing to operational");
        // Picks up TargetName / SessionType (and so this target's auth policy).
        processSecurityNegotiation(pdu, params);
        if (m_authConfig.chapRequired && !m_authCompleted) {
            rejectAuthentication(initiatorCSG);
            return;
        }
        m_authCompleted = true;
        m_currentLoginStage = LoginStage::OperationalNegotiation;
    }

    if (initiatorCSG == static_cast<uint8_t>(LoginStage::SecurityNegotiation)) {
        IscsiLogger::instance()->debug("Login", "Processing security negotiation stage");
        if (!processSecurityNegotiation(pdu, params)) {
            rejectAuthentication(initiatorCSG);
            return;
        }

        if (m_authCompleted && initiatorTransit) {
            IscsiLogger::instance()->debug("Login", "Auth completed, transitioning to operational negotiation");
            IscsiPdu response = createLoginResponse(pdu, 0, 0,
                static_cast<uint8_t>(LoginStage::SecurityNegotiation),
                static_cast<uint8_t>(LoginStage::OperationalNegotiation), true);
            if (m_sendCallback) {
                m_sendCallback(serializePduForWire(response));
            }
            m_currentLoginStage = LoginStage::OperationalNegotiation;
        } else {
            IscsiLogger::instance()->debug("Login", "Awaiting auth challenge response");
            IscsiPdu response = createLoginResponse(pdu, 0, 0,
                static_cast<uint8_t>(LoginStage::SecurityNegotiation),
                static_cast<uint8_t>(LoginStage::SecurityNegotiation), false);
            if (m_sendCallback) {
                m_sendCallback(serializePduForWire(response));
            }
        }
    } else if (initiatorCSG == static_cast<uint8_t>(LoginStage::OperationalNegotiation)) {
        IscsiLogger::instance()->debug("Login", "Processing operational negotiation stage");
        processOperationalNegotiation(pdu, params);

        if (initiatorTransit && initiatorNSG == static_cast<uint8_t>(LoginStage::FullFeaturePhase)) {
            m_expCmdSN = pdu.cmdSN() + 1;
            m_maxCmdSN = m_expCmdSN + m_commandWindowSize;

            IscsiPdu response = createLoginResponse(pdu, 0, 0,
                static_cast<uint8_t>(LoginStage::OperationalNegotiation),
                static_cast<uint8_t>(LoginStage::FullFeaturePhase), true);
            if (m_sendCallback) {
                m_sendCallback(serializePduForWire(response));
            }

            // Full Feature Phase from here on: switch the negotiated digests on.
            m_activeHeaderDigest = m_pendingHeaderDigest;
            m_activeDataDigest = m_pendingDataDigest;
            if (m_digestNegotiatedCallback) {
                m_digestNegotiatedCallback(m_activeHeaderDigest, m_activeDataDigest);
            }

            setState(SessionState::LoggedIn);
            m_connectedSince = std::chrono::steady_clock::now();

            // Self-assign LUN manager on login
            if (!m_lunManager && m_sessionType != SessionType::Discovery && !m_targetName.empty()) {
                auto it = m_lunManagerMap.find(m_targetName);
                if (it != m_lunManagerMap.end()) {
                    m_lunManager = it->second;
                    log("Login", "LUN manager self-assigned for target: " + m_targetName);
                }
            }

            log("Login", "iSCSI login completed for initiator: " + m_initiatorName + " (session=" +
                (m_sessionType == SessionType::Discovery ? "Discovery" : "Normal") + ")");
        } else {
            IscsiPdu response = createLoginResponse(pdu, 0, 0,
                static_cast<uint8_t>(LoginStage::OperationalNegotiation),
                static_cast<uint8_t>(LoginStage::OperationalNegotiation), false);
            if (m_sendCallback) {
                m_sendCallback(serializePduForWire(response));
            }
        }
        m_currentLoginStage = LoginStage::OperationalNegotiation;
    } else {
        IscsiLogger::instance()->warn("Login", "Unexpected CSG=" + std::to_string(initiatorCSG) + ", rejecting");
        IscsiPdu response = createLoginResponse(pdu, 2, 0, initiatorCSG, initiatorCSG, false);
        if (m_sendCallback) {
            m_sendCallback(serializePduForWire(response));
        }
    }
}

bool IscsiTargetSession::processSecurityNegotiation(const IscsiPdu& /*pdu*/,
                                                    const std::map<std::string, std::string>& params)
{
    auto it = params.find("InitiatorName");
    if (it != params.end()) {
        m_initiatorName = it->second;
        log("Login", "Initiator name: " + m_initiatorName);
    }

    it = params.find("TargetName");
    if (it != params.end()) {
        m_targetName = it->second;
        auto authIt = m_authConfigMap.find(m_targetName);
        if (authIt != m_authConfigMap.end()) {
            m_authConfig = authIt->second;
        }
        log("Login", "Target name: " + m_targetName);
    }

    it = params.find("SessionType");
    if (it != params.end()) {
        if (it->second == "Discovery") {
            m_sessionType = SessionType::Discovery;
            IscsiLogger::instance()->debug("Login", "Discovery session type");
        } else {
            m_sessionType = SessionType::Normal;
            IscsiLogger::instance()->debug("Login", "Normal session type");
        }
    }

    m_securityKeys.clear();
    auto listContains = [](const std::string& list, const std::string& item) {
        size_t start = 0;
        while (start <= list.size()) {
            size_t comma = list.find(',', start);
            std::string v = list.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            if (v == item) return true;
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
        return false;
    };
    const bool haveChapCredentials = !m_authConfig.chapUsername.empty() && !m_authConfig.chapSecret.empty();

    // 1. AuthMethod (first security PDU).
    auto am = params.find("AuthMethod");
    if (am != params.end() && m_chapPhase == ChapPhase::None && !m_authCompleted) {
        if (m_authConfig.chapRequired) {
            if (!listContains(am->second, "CHAP") || !haveChapCredentials) {
                log("Login", "CHAP required but not offered (AuthMethod=" + am->second + ")");
                return false;
            }
            m_securityKeys.push_back("AuthMethod=CHAP");
            m_chapPhase = ChapPhase::WaitAlgorithm;
        } else if (listContains(am->second, "None")) {
            m_securityKeys.push_back("AuthMethod=None");
            m_authCompleted = true;
            log("Login", "CHAP not required");
        } else if (listContains(am->second, "CHAP") && haveChapCredentials) {
            m_securityKeys.push_back("AuthMethod=CHAP");
            m_chapPhase = ChapPhase::WaitAlgorithm;
        } else {
            m_securityKeys.push_back("AuthMethod=Reject");
            log("Login", "No acceptable AuthMethod in " + am->second);
            return false;
        }
    } else if (am == params.end() && m_chapPhase == ChapPhase::None && !m_authCompleted
               && !m_authConfig.chapRequired) {
        m_authCompleted = true;     // no authentication offered or needed
    }

    // 2. CHAP_A: agree on MD5 and send the challenge.  Some initiators send
    //    it in the same PDU as AuthMethod.
    auto ca = params.find("CHAP_A");
    if (m_chapPhase == ChapPhase::WaitAlgorithm && ca != params.end()) {
        if (!listContains(ca->second, "5")) {
            log("Login", "CHAP_A " + ca->second + " does not include MD5 (5)");
            return false;
        }
        m_chapIdentifier = m_chapAuth.generateIdentifier();
        m_chapChallenge = m_chapAuth.generateChallenge(16);
        m_securityKeys.push_back("CHAP_A=5");
        m_securityKeys.push_back("CHAP_I=" + std::to_string(m_chapIdentifier));
        m_securityKeys.push_back("CHAP_C=" + IscsiChapAuth::bytesToHexString(m_chapChallenge));
        m_chapPhase = ChapPhase::WaitResponse;
        log("Login", "Sending CHAP challenge");
        return true;
    }

    // 3. CHAP_N / CHAP_R: verify the initiator, then answer its challenge
    //    when it asks for mutual authentication.
    if (m_chapPhase == ChapPhase::WaitResponse) {
        auto cn = params.find("CHAP_N");
        auto cr = params.find("CHAP_R");
        if (cn == params.end() || cr == params.end()) {
            log("Login", "CHAP response missing CHAP_N or CHAP_R");
            return false;
        }
        const ByteArray expected = IscsiChapAuth::md5Hash(m_chapIdentifier, m_authConfig.chapSecret, m_chapChallenge);
        const ByteArray response = IscsiChapAuth::hexStringToBytes(cr->second);
        if (cn->second != m_authConfig.chapUsername || response != expected) {
            log("Login", "CHAP authentication failed for user " + cn->second);
            return false;
        }
        log("Login", "CHAP authentication successful");

        auto ci = params.find("CHAP_I");
        auto cc = params.find("CHAP_C");
        if (ci != params.end() || cc != params.end()) {
            if (ci == params.end() || cc == params.end()
                || m_authConfig.mutualChapUsername.empty() || m_authConfig.mutualChapSecret.empty()) {
                log("Login", "Initiator asked for mutual CHAP, which is not configured for this target");
                return false;
            }
            const ByteArray initiatorChallenge = IscsiChapAuth::hexStringToBytes(cc->second);
            int initiatorId = -1;
            try { initiatorId = std::stoi(ci->second, nullptr, 0); } catch (...) {}
            // Refuse a reflected challenge (RFC 7143 §12.1.3) and nonsense.
            if (initiatorId < 0 || initiatorId > 255 || initiatorChallenge.empty()
                || initiatorChallenge == m_chapChallenge) {
                log("Login", "Mutual CHAP challenge rejected");
                return false;
            }
            const ByteArray answer = IscsiChapAuth::md5Hash(static_cast<uint8_t>(initiatorId),
                                                            m_authConfig.mutualChapSecret, initiatorChallenge);
            m_securityKeys.push_back("CHAP_N=" + m_authConfig.mutualChapUsername);
            m_securityKeys.push_back("CHAP_R=" + IscsiChapAuth::bytesToHexString(answer));
            log("Login", "Mutual CHAP: answered the initiator's challenge");
        }
        m_authCompleted = true;
        m_chapPhase = ChapPhase::None;
    }
    return true;
}

void IscsiTargetSession::processOperationalNegotiation(const IscsiPdu& /*pdu*/,
                                                       const std::map<std::string, std::string>& params)
{
    m_negotiatedOpParams.clear();

    auto parseUInt32 = [](const std::string& value, uint32_t& out) -> bool {
        try {
            size_t pos = 0;
            unsigned long parsed = std::stoul(value, &pos);
            if (pos != value.size()) {
                return false;
            }
            out = static_cast<uint32_t>(parsed);
            return true;
        } catch (...) {
            return false;
        }
    };

    auto parseInt = [](const std::string& value, int& out) -> bool {
        try {
            size_t pos = 0;
            int parsed = std::stoi(value, &pos);
            if (pos != value.size()) {
                return false;
            }
            out = parsed;
            return true;
        } catch (...) {
            return false;
        }
    };

    auto splitCsv = [](const std::string& value) -> std::vector<std::string> {
        std::vector<std::string> result;
        size_t start = 0;
        while (start <= value.size()) {
            size_t comma = value.find(',', start);
            std::string token = (comma == std::string::npos)
                ? value.substr(start)
                : value.substr(start, comma - start);

            size_t left = 0;
            while (left < token.size() && std::isspace(static_cast<unsigned char>(token[left])) != 0) {
                ++left;
            }
            size_t right = token.size();
            while (right > left && std::isspace(static_cast<unsigned char>(token[right - 1])) != 0) {
                --right;
            }
            token = token.substr(left, right - left);
            if (!token.empty()) {
                result.push_back(token);
            }

            if (comma == std::string::npos) {
                break;
            }
            start = comma + 1;
        }
        return result;
    };

    auto containsToken = [](const std::vector<std::string>& tokens, const std::string& value) -> bool {
        return std::find(tokens.begin(), tokens.end(), value) != tokens.end();
    };

    auto it = params.find("MaxRecvDataSegmentLength");
    if (it != params.end()) {
        uint32_t initiatorMaxRecv = 0;
        if (parseUInt32(it->second, initiatorMaxRecv)) {
            m_maxRecvDataSegmentLength = initiatorMaxRecv;
        }
        m_negotiatedOpParams["MaxRecvDataSegmentLength"] = std::to_string(m_cfgMaxRecvDataSegmentLength);
        IscsiLogger::instance()->debug("Login", "MaxRecvDataSegmentLength: initiator=" + it->second + ", target=" + std::to_string(m_cfgMaxRecvDataSegmentLength));
    }

    it = params.find("MaxBurstLength");
    if (it != params.end()) {
        uint32_t v = 0;
        if (parseUInt32(it->second, v)) {
            m_maxBurstLength = std::min(v, m_cfgMaxBurstLength);
        }
        m_negotiatedOpParams["MaxBurstLength"] = std::to_string(m_maxBurstLength);
        IscsiLogger::instance()->debug("Login", "MaxBurstLength = " + std::to_string(m_maxBurstLength));
    }

    it = params.find("FirstBurstLength");
    if (it != params.end()) {
        uint32_t v = 0;
        if (parseUInt32(it->second, v)) {
            m_firstBurstLength = std::min(v, m_cfgFirstBurstLength);
        }
        m_negotiatedOpParams["FirstBurstLength"] = std::to_string(m_firstBurstLength);
        IscsiLogger::instance()->debug("Login", "FirstBurstLength = " + std::to_string(m_firstBurstLength));
    }

    it = params.find("InitialR2T");
    if (it != params.end()) {
        m_initialR2T = m_initialR2T || (it->second == "Yes");
        m_negotiatedOpParams["InitialR2T"] = m_initialR2T ? "Yes" : "No";
        IscsiLogger::instance()->debug("Login", "InitialR2T = " + m_negotiatedOpParams["InitialR2T"]);
    }

    it = params.find("ImmediateData");
    if (it != params.end()) {
        m_immediateData = m_immediateData && (it->second == "Yes");
        m_negotiatedOpParams["ImmediateData"] = m_immediateData ? "Yes" : "No";
        IscsiLogger::instance()->debug("Login", "ImmediateData = " + m_negotiatedOpParams["ImmediateData"]);
    }

    it = params.find("ErrorRecoveryLevel");
    if (it != params.end()) {
        m_errorRecoveryLevel = 0;
        m_negotiatedOpParams["ErrorRecoveryLevel"] = "0";
        IscsiLogger::instance()->debug("Login", "ErrorRecoveryLevel = 0");
    }

    bool headerDigestEnabled = false;
    bool dataDigestEnabled = false;

    it = params.find("HeaderDigest");
    if (it != params.end()) {
        const std::string offer = it->second;
        const std::vector<std::string> values = splitCsv(offer);
        std::string chosen;
        if (m_cfgHeaderDigest && containsToken(values, "CRC32C")) {
            chosen = "CRC32C";
            headerDigestEnabled = true;
        } else if (containsToken(values, "None")) {
            chosen = "None";
            headerDigestEnabled = false;
        } else if (containsToken(values, "CRC32C")) {
            chosen = "CRC32C";
            headerDigestEnabled = true;
        } else {
            chosen = "None";
            headerDigestEnabled = false;
        }
        m_negotiatedOpParams["HeaderDigest"] = chosen;
        IscsiLogger::instance()->debug("Login", "HeaderDigest = " + chosen + " (offered: " + offer + ")");
    }

    it = params.find("DataDigest");
    if (it != params.end()) {
        const std::string offer = it->second;
        const std::vector<std::string> values = splitCsv(offer);
        std::string chosen;
        if (m_cfgDataDigest && containsToken(values, "CRC32C")) {
            chosen = "CRC32C";
            dataDigestEnabled = true;
        } else if (containsToken(values, "None")) {
            chosen = "None";
            dataDigestEnabled = false;
        } else if (containsToken(values, "CRC32C")) {
            chosen = "CRC32C";
            dataDigestEnabled = true;
        } else {
            chosen = "None";
            dataDigestEnabled = false;
        }
        m_negotiatedOpParams["DataDigest"] = chosen;
        IscsiLogger::instance()->debug("Login", "DataDigest = " + chosen + " (offered: " + offer + ")");
    }

    // Digests take effect once login completes (RFC 7143 §13.1): the Login
    // Responses themselves carry none.  Applied after the final response.
    if (params.find("HeaderDigest") != params.end()) {
        m_pendingHeaderDigest = headerDigestEnabled;
    }
    if (params.find("DataDigest") != params.end()) {
        m_pendingDataDigest = dataDigestEnabled;
    }

    it = params.find("DefaultTime2Wait");
    if (it != params.end()) {
        int val = 0;
        int result = parseInt(it->second, val) ? std::max(val, m_cfgDefaultTime2Wait) : m_cfgDefaultTime2Wait;
        m_negotiatedOpParams["DefaultTime2Wait"] = std::to_string(result);
        IscsiLogger::instance()->debug("Login", "DefaultTime2Wait = " + std::to_string(result));
    }

    it = params.find("DefaultTime2Retain");
    if (it != params.end()) {
        int val = 0;
        int result = parseInt(it->second, val) ? std::min(val, m_cfgDefaultTime2Retain) : m_cfgDefaultTime2Retain;
        m_negotiatedOpParams["DefaultTime2Retain"] = std::to_string(result);
        IscsiLogger::instance()->debug("Login", "DefaultTime2Retain = " + std::to_string(result));
    }

    if (params.find("IFMarker") != params.end()) {
        m_negotiatedOpParams["IFMarker"] = "No";
    }
    if (params.find("OFMarker") != params.end()) {
        m_negotiatedOpParams["OFMarker"] = "No";
    }

    it = params.find("MaxConnections");
    if (it != params.end()) {
        int v = 0;
        int negotiated = (parseInt(it->second, v) && v > 0) ? std::min(v, m_cfgMaxConnPerSession) : m_cfgMaxConnPerSession;
        m_negotiatedOpParams["MaxConnections"] = std::to_string(negotiated);
        IscsiLogger::instance()->debug("Login", "MaxConnections = " + std::to_string(negotiated));
    }

    if (params.find("DataPDUInOrder") != params.end()) {
        m_negotiatedOpParams["DataPDUInOrder"] = "Yes";
    }
    if (params.find("DataSequenceInOrder") != params.end()) {
        m_negotiatedOpParams["DataSequenceInOrder"] = "Yes";
    }

    it = params.find("MaxOutstandingR2T");
    if (it != params.end()) {
        int v = 0;
        int negotiated = (parseInt(it->second, v) && v > 0) ? std::min(v, m_cfgMaxOutstandingR2T) : m_cfgMaxOutstandingR2T;
        m_maxOutstandingR2T = negotiated;
        m_negotiatedOpParams["MaxOutstandingR2T"] = std::to_string(negotiated);
        IscsiLogger::instance()->debug("Login", "MaxOutstandingR2T = " + std::to_string(negotiated));
    }
}

IscsiPdu IscsiTargetSession::createLoginResponse(const IscsiPdu& request, uint8_t statusClass,
                                                 uint8_t statusDetail, uint8_t currentStage,
                                                 uint8_t nextStage, bool transit)
{
    IscsiPdu response = IscsiPdu::createLoginResponse();

    uint8_t flags = 0x00;
    if (transit) flags |= 0x80;
    response.setFlags(flags);

    response.setVersionMax(0);
    response.setVersionActive(0);
    response.setCurrentStage(currentStage);
    response.setNextStage(nextStage);
    response.setStatusClass(statusClass);
    response.setStatusDetail(statusDetail);
    response.setISID(request.getISID());
    response.setTSIH(m_tsih);
    response.setInitiatorTaskTag(request.initiatorTaskTag());
    response.setStatSN(nextStatSN());
    response.setExpCmdSN(m_expCmdSN);
    response.setMaxCmdSN(m_maxCmdSN);

    // Build text parameters
    ByteArray textData;
    std::string tpgt = "TargetPortalGroupTag=1";
    textData.insert(textData.end(), tpgt.begin(), tpgt.end());
    textData.push_back('\0');

    if (currentStage == static_cast<uint8_t>(LoginStage::SecurityNegotiation)) {
        for (const std::string& kv : m_securityKeys) {
            textData.insert(textData.end(), kv.begin(), kv.end());
            textData.push_back('\0');
        }
        m_securityKeys.clear();
    } else if (currentStage == static_cast<uint8_t>(LoginStage::OperationalNegotiation)) {
        for (const auto& [key, value] : m_negotiatedOpParams) {
            std::string paramStr = key + "=" + value;
            textData.insert(textData.end(), paramStr.begin(), paramStr.end());
            textData.push_back('\0');
        }
    }

    response.setDataSegment(textData);

    // Detailed login response logging
    {
        char buf[512];
        ByteArray isidBytes = request.getISID();
        std::string isidHex;
        for (uint8_t b : isidBytes) { char h[3]; snprintf(h, sizeof(h), "%02x", b); isidHex += h; }
        snprintf(buf, sizeof(buf),
            "Login-Response send: CSG=%u NSG=%u T=%d Status=%u/%u ISID=0x%s TSIH=%u StatSN=%u ExpCmdSN=%u MaxCmdSN=%u dlength=%u",
            currentStage, nextStage, transit ? 1 : 0,
            statusClass, statusDetail, isidHex.c_str(), m_tsih,
            response.statSN(), m_expCmdSN, m_maxCmdSN, static_cast<uint32_t>(textData.size()));
        IscsiLogger::instance()->info("Login", buf);
    }

    // Log response text key=value pairs
    {
        size_t p = 0;
        while (p < textData.size()) {
            size_t n = std::find(textData.begin() + p, textData.end(), '\0') - textData.begin();
            if (n >= textData.size()) break;
            std::string kv(textData.begin() + p, textData.begin() + n);
            if (!kv.empty()) {
                IscsiLogger::instance()->info("Login", "  < " + kv);
            }
            p = n + 1;
        }
    }

    return response;
}

// ─── SCSI command processing ──────────────────────────────────────────

void IscsiTargetSession::handleScsiCommand(const IscsiPdu& pdu) {
    if (!m_lunManager) {
        IscsiLogger::instance()->error("SCSI", "No LUN manager assigned to session");
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }

    beginTrackedScsiCommand();
    {
        CommandTransfer ct;
        ct.edtl = pdu.expectedDataTransferLength();
        ct.read = (pdu.flags() & 0x40) != 0;
        ct.write = (pdu.flags() & 0x20) != 0;
        std::lock_guard<std::mutex> lock(m_commandTransfersMutex);
        m_commandTransfers[pdu.initiatorTaskTag()] = ct;
    }

    // Commands other than block writes (WRITE AND VERIFY goes through the
    // block-write path) read their parameter data from the
    // command's data segment; collect the whole Data-Out buffer first
    // (unsolicited Data-Out and/or R2T) when only part of it came along.
    const uint32_t edtl = pdu.expectedDataTransferLength();
    const uint8_t op = static_cast<uint8_t>(pdu.getField8At(12));
    const bool needsBuffer =
        op == static_cast<uint8_t>(ScsiOpcode::ModeSelect6) ||
        op == static_cast<uint8_t>(ScsiOpcode::ModeSelect10) ||
        op == static_cast<uint8_t>(ScsiOpcode::WriteSame10) ||
        op == static_cast<uint8_t>(ScsiOpcode::WriteSame16) ||
        op == static_cast<uint8_t>(ScsiOpcode::Unmap);
    if (needsBuffer && (pdu.flags() & 0x20) && pdu.dataSegment().size() < edtl) {
        const uint8_t* lb = pdu.lun();
        PendingWrite pw;
        pw.lun = (static_cast<uint64_t>(lb[0]) << 8) | static_cast<uint64_t>(lb[1]);
        pw.expectedLength = edtl;
        pw.initiatorTaskTag = pdu.initiatorTaskTag();
        pw.r2tSN = 0;
        pw.outstandingR2Ts = 0;
        pw.nextR2TOffset = 0;
        pw.deferredCommand = std::make_shared<IscsiPdu>(pdu);
        startDataOutCollection(std::move(pw), pdu);
        return;
    }
    dispatchScsiCommand(pdu);
}

void IscsiTargetSession::dispatchScsiCommand(const IscsiPdu& pdu) {
    // Extract CDB from BHS
    ByteArray cdb(16, 0);
    for (int i = 0; i < 16; ++i) {
        cdb[i] = static_cast<uint8_t>(pdu.getField8At(12 + i));
    }

    const uint8_t* lunBytes = pdu.lun();
    uint64_t lun = (static_cast<uint64_t>(lunBytes[0]) << 8) | static_cast<uint64_t>(lunBytes[1]);
    uint8_t scsiOpcode = static_cast<uint8_t>(cdb[0]);

    // Dispatch to SCSI handlers with logging
    switch (scsiOpcode) {
    case static_cast<uint8_t>(ScsiOpcode::Inquiry): {
        bool evpd = (cdb[1] & 0x01) != 0;
        uint8_t pgCode = cdb[2];
        uint16_t allocLen = (static_cast<uint16_t>(cdb[3]) << 8) | cdb[4];
        if (evpd) {
            char buf[128]; snprintf(buf, sizeof(buf), "INQUIRY EVPD=1 page=0x%02x allocLen=%u LUN=%llu", pgCode, allocLen, (unsigned long long)lun);
            IscsiLogger::instance()->info("SCSI", buf);
        } else {
            char buf[128]; snprintf(buf, sizeof(buf), "INQUIRY (standard) allocLen=%u LUN=%llu", allocLen, (unsigned long long)lun);
            IscsiLogger::instance()->info("SCSI", buf);
        }
        processScsiInquiry(pdu, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::ReadCapacity10): {
        uint8_t pmi = static_cast<uint8_t>(cdb[8]) & 0x01;
        char buf[128]; snprintf(buf, sizeof(buf), "READ CAPACITY(10) PMI=%u LUN=%llu", pmi, (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiReadCapacity(pdu, cdb, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::ReadCapacity16): {
        uint8_t sa = static_cast<uint8_t>(cdb[1]) & 0x1F;
        uint32_t allocLen16 = (static_cast<uint32_t>(static_cast<uint8_t>(cdb[10])) << 24) |
                              (static_cast<uint32_t>(static_cast<uint8_t>(cdb[11])) << 16) |
                              (static_cast<uint32_t>(static_cast<uint8_t>(cdb[12])) << 8) |
                               static_cast<uint32_t>(static_cast<uint8_t>(cdb[13]));
        char buf[128]; snprintf(buf, sizeof(buf), "READ CAPACITY(16) SA=0x%02x allocLen=%u LUN=%llu", sa, allocLen16, (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiReadCapacity(pdu, cdb, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::Read6):
    case static_cast<uint8_t>(ScsiOpcode::Read10):
    case static_cast<uint8_t>(ScsiOpcode::Read16):
        // Logging inside processScsiRead
        processScsiRead(pdu, cdb, lun);
        break;
    case static_cast<uint8_t>(ScsiOpcode::Write6):
    case static_cast<uint8_t>(ScsiOpcode::Write10):
    case static_cast<uint8_t>(ScsiOpcode::Write16):
        // Logging inside processScsiWrite
        processScsiWrite(pdu, cdb, lun);
        break;
    case static_cast<uint8_t>(ScsiOpcode::TestUnitReady): {
        // Suppress verbose TEST UNIT READY logging (very frequent, not useful)
        processScsiTestUnitReady(pdu, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::RequestSense): {
        uint8_t desc = static_cast<uint8_t>(cdb[1]) & 0x01;
        uint8_t allocLenRS = static_cast<uint8_t>(cdb[4]);
        char buf[128]; snprintf(buf, sizeof(buf), "REQUEST SENSE DESC=%u allocLen=%u LUN=%llu", desc, allocLenRS, (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiRequestSense(pdu, cdb, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::ModeSense6): {
        uint8_t dbd = (static_cast<uint8_t>(cdb[1]) >> 3) & 0x01;
        uint8_t pc = (static_cast<uint8_t>(cdb[2]) >> 6) & 0x03;
        uint8_t pageCode6 = static_cast<uint8_t>(cdb[2]) & 0x3F;
        uint8_t subPage6 = static_cast<uint8_t>(cdb[3]);
        uint8_t allocLen6 = static_cast<uint8_t>(cdb[4]);
        char buf[128]; snprintf(buf, sizeof(buf), "MODE SENSE(6) DBD=%u PC=%u page=0x%02x subpage=0x%02x allocLen=%u LUN=%llu", dbd, pc, pageCode6, subPage6, allocLen6, (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiModeSense(pdu, cdb, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::ModeSense10): {
        uint8_t dbd10 = (static_cast<uint8_t>(cdb[1]) >> 3) & 0x01;
        uint8_t pc10 = (static_cast<uint8_t>(cdb[2]) >> 6) & 0x03;
        uint8_t pageCode10 = static_cast<uint8_t>(cdb[2]) & 0x3F;
        uint8_t subPage10 = static_cast<uint8_t>(cdb[3]);
        uint16_t allocLen10 = (static_cast<uint16_t>(static_cast<uint8_t>(cdb[7])) << 8) |
                               static_cast<uint16_t>(static_cast<uint8_t>(cdb[8]));
        char buf[128]; snprintf(buf, sizeof(buf), "MODE SENSE(10) DBD=%u PC=%u page=0x%02x subpage=0x%02x allocLen=%u LUN=%llu", dbd10, pc10, pageCode10, subPage10, allocLen10, (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiModeSense(pdu, cdb, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::ModeSelect6): {
        uint8_t pf = (static_cast<uint8_t>(cdb[1]) >> 4) & 0x01;
        uint8_t sp = static_cast<uint8_t>(cdb[1]) & 0x01;
        uint8_t paramLen = static_cast<uint8_t>(cdb[4]);
        char buf[128]; snprintf(buf, sizeof(buf), "MODE SELECT(6) PF=%u SP=%u paramLen=%u LUN=%llu", pf, sp, paramLen, (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiModeSelect(pdu, cdb, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::ModeSelect10): {
        uint8_t pf10 = (static_cast<uint8_t>(cdb[1]) >> 4) & 0x01;
        uint8_t sp10 = static_cast<uint8_t>(cdb[1]) & 0x01;
        uint16_t paramLen10 = (static_cast<uint16_t>(static_cast<uint8_t>(cdb[7])) << 8) |
                               static_cast<uint16_t>(static_cast<uint8_t>(cdb[8]));
        char buf[128]; snprintf(buf, sizeof(buf), "MODE SELECT(10) PF=%u SP=%u paramLen=%u LUN=%llu", pf10, sp10, paramLen10, (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiModeSelect(pdu, cdb, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::ReportLuns): {
        uint8_t selectReport = static_cast<uint8_t>(cdb[2]);
        uint32_t allocLenRL = (static_cast<uint32_t>(static_cast<uint8_t>(cdb[6])) << 24) |
                              (static_cast<uint32_t>(static_cast<uint8_t>(cdb[7])) << 16) |
                              (static_cast<uint32_t>(static_cast<uint8_t>(cdb[8])) << 8) |
                               static_cast<uint32_t>(static_cast<uint8_t>(cdb[9]));
        char buf[128]; snprintf(buf, sizeof(buf), "REPORT LUNS selectReport=0x%02x allocLen=%u", selectReport, allocLenRL);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiReportLuns(pdu);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::Synchronize10): {
        uint8_t immmed = (static_cast<uint8_t>(cdb[1]) >> 1) & 0x01;
        uint32_t lba_sc = (static_cast<uint32_t>(static_cast<uint8_t>(cdb[2])) << 24) |
                          (static_cast<uint32_t>(static_cast<uint8_t>(cdb[3])) << 16) |
                          (static_cast<uint32_t>(static_cast<uint8_t>(cdb[4])) << 8) |
                           static_cast<uint32_t>(static_cast<uint8_t>(cdb[5]));
        uint16_t numBlks = (static_cast<uint16_t>(static_cast<uint8_t>(cdb[7])) << 8) |
                            static_cast<uint16_t>(static_cast<uint8_t>(cdb[8]));
        char buf[128]; snprintf(buf, sizeof(buf), "SYNCHRONIZE CACHE(10) IMMED=%u LBA=%u numBlocks=%u LUN=%llu", immmed, lba_sc, numBlks, (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiSyncCache(pdu, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::SynchronizeCache16): {
        uint8_t immmed16 = (static_cast<uint8_t>(cdb[1]) >> 1) & 0x01;
        uint64_t lba_sc16 = (static_cast<uint64_t>(static_cast<uint8_t>(cdb[2])) << 56) |
                            (static_cast<uint64_t>(static_cast<uint8_t>(cdb[3])) << 48) |
                            (static_cast<uint64_t>(static_cast<uint8_t>(cdb[4])) << 40) |
                            (static_cast<uint64_t>(static_cast<uint8_t>(cdb[5])) << 32) |
                            (static_cast<uint64_t>(static_cast<uint8_t>(cdb[6])) << 24) |
                            (static_cast<uint64_t>(static_cast<uint8_t>(cdb[7])) << 16) |
                            (static_cast<uint64_t>(static_cast<uint8_t>(cdb[8])) << 8) |
                             static_cast<uint64_t>(static_cast<uint8_t>(cdb[9]));
        uint32_t numBlks16 = (static_cast<uint32_t>(static_cast<uint8_t>(cdb[10])) << 24) |
                             (static_cast<uint32_t>(static_cast<uint8_t>(cdb[11])) << 16) |
                             (static_cast<uint32_t>(static_cast<uint8_t>(cdb[12])) << 8) |
                              static_cast<uint32_t>(static_cast<uint8_t>(cdb[13]));
        char buf[128]; snprintf(buf, sizeof(buf), "SYNCHRONIZE CACHE(16) IMMED=%u LBA=%llu numBlocks=%u LUN=%llu", immmed16, (unsigned long long)lba_sc16, numBlks16, (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiSyncCache16(pdu, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::StartStopUnit): {
        // START STOP UNIT (disk) / LOAD/UNLOAD (tape) — dispatch based on device type
        if (m_lunManager->lunExists(lun) && m_lunManager->lunDiskType(lun) == DiskType_Tape) {
            char buf[128]; snprintf(buf, sizeof(buf), "LOAD/UNLOAD LUN=%llu", (unsigned long long)lun);
            IscsiLogger::instance()->info("SCSI", buf);
            processScsiLoadUnload(pdu, cdb, lun);
        } else {
            uint8_t pc = static_cast<uint8_t>(cdb[4]) >> 4;
            uint8_t start = static_cast<uint8_t>(cdb[4]) & 0x01;
            uint8_t loej = (static_cast<uint8_t>(cdb[4]) >> 1) & 0x01;
            char buf[128]; snprintf(buf, sizeof(buf), "START STOP UNIT PC=%u START=%u LOEJ=%u LUN=%llu", pc, start, loej, (unsigned long long)lun);
            IscsiLogger::instance()->info("SCSI", buf);
            processScsiStartStopUnit(pdu, cdb, lun);
        }
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::MaintenanceIn): {
        // 0xA3 MAINTENANCE IN — service action in CDB byte 1 bits 4-0
        uint8_t serviceAction = static_cast<uint8_t>(cdb[1]) & 0x1F;
        char buf[128]; snprintf(buf, sizeof(buf), "MAINTENANCE IN SA=0x%02x LUN=%llu", serviceAction, (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        if (serviceAction == 0x0C) {
            // REPORT SUPPORTED OPERATION CODES (SPC-4)
            uint8_t reportingOpts = (static_cast<uint8_t>(cdb[2]) >> 5) & 0x07;
            if (reportingOpts == 0x00) {
                // Return all supported opcodes — minimal: header with length 0
                ByteArray response(4, 0);
                sendDataIn(pdu.initiatorTaskTag(), response, true,
                           static_cast<uint8_t>(ScsiStatus::Good));
            } else if (reportingOpts == 0x01 || reportingOpts == 0x02) {
                // Return info for one specific opcode
                uint8_t reqOpcode = static_cast<uint8_t>(cdb[3]);
                ByteArray response(4, 0);
                uint8_t support = 1; // not supported by default
                switch (reqOpcode) {
                case 0x00: case 0x03: case 0x04: case 0x08: case 0x0A:
                case 0x12: case 0x15: case 0x16: case 0x17:
                case 0x1A: case 0x1B: case 0x1E: case 0x25:
                case 0x28: case 0x2A: case 0x2E: case 0x2F:
                case 0x34: case 0x35: case 0x37: case 0x41: case 0x42:
                case 0x55: case 0x56: case 0x57: case 0x5A:
                case 0x88: case 0x8A: case 0x8E: case 0x8F:
                case 0x90: case 0x91: case 0x93:
                case 0x9E: case 0xA0: case 0xA3:
                case 0xA8: case 0xAA: case 0xAE: case 0xAF:
                    support = 3; // supported
                    break;
                }
                response[1] = support & 0x07;
                sendDataIn(pdu.initiatorTaskTag(), response, true,
                           static_cast<uint8_t>(ScsiStatus::Good));
            } else {
                sendScsiResponse(pdu.initiatorTaskTag(),
                    static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                    buildSenseData(0x05, 0x24, 0x00));
            }
        } else {
            // Unsupported service action
            sendScsiResponse(pdu.initiatorTaskTag(),
                static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                buildSenseData(0x05, 0x20, 0x00));
        }
        break;
    }
    case 0x43: // READ TOC
    {
        char buf[128]; snprintf(buf, sizeof(buf), "READ TOC LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiReadToc(pdu, cdb, lun);
        break;
    }
    case 0x46: // GET CONFIGURATION
    {
        char buf[128]; snprintf(buf, sizeof(buf), "GET CONFIGURATION LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiGetConfiguration(pdu, cdb, lun);
        break;
    }
    case 0x4A: // GET EVENT STATUS NOTIFICATION
    {
        char buf[128]; snprintf(buf, sizeof(buf), "GET EVENT STATUS NOTIFICATION LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiGetEventStatusNotification(pdu, cdb, lun);
        break;
    }
    case 0x51: // READ DISC INFORMATION
    {
        char buf[128]; snprintf(buf, sizeof(buf), "READ DISC INFORMATION LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiReadDiscInformation(pdu, cdb, lun);
        break;
    }
    case 0x52: // READ TRACK INFORMATION
    {
        char buf[128]; snprintf(buf, sizeof(buf), "READ TRACK INFORMATION LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiReadTrackInformation(pdu, cdb, lun);
        break;
    }
    case 0x1E: // PREVENT ALLOW MEDIUM REMOVAL
    {
        uint8_t prevent = static_cast<uint8_t>(cdb[4]) & 0x01;
        char buf[128]; snprintf(buf, sizeof(buf), "PREVENT ALLOW MEDIUM REMOVAL prevent=%u LUN=%llu", prevent, (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiPreventAllowMediumRemoval(pdu, cdb, lun);
        break;
    }
    case 0x01: // REWIND
    {
        char buf[128]; snprintf(buf, sizeof(buf), "REWIND LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiRewind(pdu, lun);
        break;
    }
    case 0x05: // READ BLOCK LIMITS
    {
        char buf[128]; snprintf(buf, sizeof(buf), "READ BLOCK LIMITS LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiReadBlockLimits(pdu, lun);
        break;
    }
    case 0x10: // WRITE FILEMARKS
    {
        char buf[128]; snprintf(buf, sizeof(buf), "WRITE FILEMARKS LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiWriteFilemarks(pdu, cdb, lun);
        break;
    }
    case 0x11: // SPACE
    {
        char buf[128]; snprintf(buf, sizeof(buf), "SPACE LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiSpace(pdu, cdb, lun);
        break;
    }
    case 0x19: // ERASE
    {
        char buf[128]; snprintf(buf, sizeof(buf), "ERASE LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiErase(pdu, lun);
        break;
    }
    case 0x2B: // LOCATE(10)
    {
        char buf[128]; snprintf(buf, sizeof(buf), "LOCATE(10) LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiLocate(pdu, cdb, lun);
        break;
    }
    case 0x34: // PREFETCH(10) for disk / READ POSITION for tape
    {
        if (m_lunManager->lunExists(lun) && m_lunManager->lunDiskType(lun) == DiskType_Tape) {
            char buf[128]; snprintf(buf, sizeof(buf), "READ POSITION LUN=%llu", (unsigned long long)lun);
            IscsiLogger::instance()->info("SCSI", buf);
            processScsiReadPosition(pdu, cdb, lun);
        } else {
            char buf[128]; snprintf(buf, sizeof(buf), "PREFETCH(10) LUN=%llu", (unsigned long long)lun);
            IscsiLogger::instance()->info("SCSI", buf);
            processScsiPrefetch(pdu, lun);
        }
        break;
    }
    case 0x44: // REPORT DENSITY SUPPORT
    {
        char buf[128]; snprintf(buf, sizeof(buf), "REPORT DENSITY SUPPORT LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiReportDensitySupport(pdu, cdb, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::Verify10):
    {
        char buf[128]; snprintf(buf, sizeof(buf), "VERIFY(10) LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiVerify(pdu, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::Verify16):
    {
        char buf[128]; snprintf(buf, sizeof(buf), "VERIFY(16) LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiVerify(pdu, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::WriteVerify10):
    {
        char buf[128]; snprintf(buf, sizeof(buf), "WRITE AND VERIFY(10) LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiWriteVerify(pdu, cdb, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::Reserve):
    {
        char buf[128]; snprintf(buf, sizeof(buf), "RESERVE LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiReserve(pdu, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::Release):
    {
        char buf[128]; snprintf(buf, sizeof(buf), "RELEASE LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiRelease(pdu, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::WriteSame10): {
        char buf[128]; snprintf(buf, sizeof(buf), "WRITE SAME(10) LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiWriteSame(pdu, cdb, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::WriteSame16): {
        char buf[128]; snprintf(buf, sizeof(buf), "WRITE SAME(16) LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiWriteSame(pdu, cdb, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::Unmap): {
        char buf[128]; snprintf(buf, sizeof(buf), "UNMAP LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiUnmap(pdu, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::Prefetch16): {
        char buf[128]; snprintf(buf, sizeof(buf), "PREFETCH(16) LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiPrefetch(pdu, lun);
        break;
    }
    // ─── 12-byte SBC variants ─────────────────────────────────────────
    case static_cast<uint8_t>(ScsiOpcode::Read12):
    {
        // READ(12) — route to same handler as READ(10/16)
        processScsiRead(pdu, cdb, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::Write12):
    {
        // WRITE(12) — route to same handler as WRITE(10/16)
        processScsiWrite(pdu, cdb, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::WriteVerify12):
    {
        char buf[128]; snprintf(buf, sizeof(buf), "WRITE AND VERIFY(12) LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiWriteVerify(pdu, cdb, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::WriteVerify16):
    {
        char buf[128]; snprintf(buf, sizeof(buf), "WRITE AND VERIFY(16) LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiWriteVerify(pdu, cdb, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::Verify12):
    {
        char buf[128]; snprintf(buf, sizeof(buf), "VERIFY(12) LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiVerify(pdu, lun);
        break;
    }
    // ─── FORMAT_UNIT — accept as no-op for virtual disk ──────────────
    case static_cast<uint8_t>(ScsiOpcode::FormatUnit):
    {
        char buf[128]; snprintf(buf, sizeof(buf), "FORMAT UNIT LUN=%llu (no-op for virtual disk)", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        if (!m_lunManager || !m_lunManager->lunExists(lun)) {
            sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                            buildSenseData(0x02, 0x3A, 0x00));
        } else {
            sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::Good), 0);
        }
        break;
    }
    // ─── READ DEFECT DATA — return empty defect list ─────────────────
    case static_cast<uint8_t>(ScsiOpcode::ReadDefectData10):
    {
        char buf[128]; snprintf(buf, sizeof(buf), "READ DEFECT DATA(10) LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        // Return empty defect list: 4-byte header with 0 defect list length
        ByteArray response(4, 0);
        response[1] = cdb[2] & 0x18; // echo back requested list format bits
        sendDataIn(pdu.initiatorTaskTag(), response, true, static_cast<uint8_t>(ScsiStatus::Good));
        break;
    }
    // ─── RESERVE(10) / RELEASE(10) — accept as no-op ─────────────────
    case static_cast<uint8_t>(ScsiOpcode::Reserve10):
    {
        char buf[128]; snprintf(buf, sizeof(buf), "RESERVE(10) LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiReserve(pdu, lun);
        break;
    }
    case static_cast<uint8_t>(ScsiOpcode::Release10):
    {
        char buf[128]; snprintf(buf, sizeof(buf), "RELEASE(10) LUN=%llu", (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        processScsiRelease(pdu, lun);
        break;
    }
    // ─── Explicitly unsupported but recognized opcodes ────────────────
    // These are logged as UNSUPPORTED and return CHECK CONDITION per spec
    case static_cast<uint8_t>(ScsiOpcode::LogSense):
    case static_cast<uint8_t>(ScsiOpcode::LogSelect):
    case static_cast<uint8_t>(ScsiOpcode::PersistentReserveIn):
    case static_cast<uint8_t>(ScsiOpcode::PersistentReserveOut):
    case static_cast<uint8_t>(ScsiOpcode::ExtendedCopy):
    case static_cast<uint8_t>(ScsiOpcode::CompareAndWrite):
    case static_cast<uint8_t>(ScsiOpcode::SendDiagnostic):
    case static_cast<uint8_t>(ScsiOpcode::ReceiveDiagnostic):
    case static_cast<uint8_t>(ScsiOpcode::MaintenanceOut):
    case 0x85: // ATA PASS-THROUGH(16)
    case 0xA1: // ATA PASS-THROUGH(12)
    {
        char buf[256]; snprintf(buf, sizeof(buf), "UNSUPPORTED SCSI COMMAND: %s (0x%02x) LUN=%llu — returning INVALID OPERATION CODE",
            scsiOpcodeName(scsiOpcode), scsiOpcode, (unsigned long long)lun);
        IscsiLogger::instance()->warn("SCSI", buf);
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x20, 0x00));
        break;
    }
    default: {
        char buf[256];
        std::string cdbHex;
        for (int i = 0; i < std::min((int)cdb.size(), 16); ++i) {
            char h[4]; snprintf(h, sizeof(h), "%02x ", cdb[i]); cdbHex += h;
        }
        snprintf(buf, sizeof(buf), "UNSUPPORTED SCSI COMMAND: %s (0x%02x) CDB=[%s] LUN=%llu",
            scsiOpcodeName(scsiOpcode), scsiOpcode, cdbHex.c_str(), (unsigned long long)lun);
        IscsiLogger::instance()->warn("SCSI", buf);
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x20, 0x00));
        break;
    }
    }
}

void IscsiTargetSession::processScsiRead(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    // UNIT ATTENTION check (highest priority per SPC-4)
    detectLunChanges(lun);
    if (checkAndConsumeUnitAttention(pdu, lun)) return;

    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        log("SCSI", "Read from non-existent LUN " + std::to_string(lun));
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x02, 0x3A, 0x00));  // NOT READY, MEDIUM NOT PRESENT
        return;
    }

    uint64_t lba = 0;
    uint32_t transferLength = 0;
    parseLbaAndLength(cdb, lba, transferLength);
    uint32_t itt = pdu.initiatorTaskTag();

    const uint64_t blocks = m_lunManager->blockCount(lun);
    if (lba > blocks || transferLength > blocks - lba) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x21, 0x00));  // LOGICAL BLOCK ADDRESS OUT OF RANGE
        return;
    }
    if (transferLength == 0) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::Good), 0, ByteArray());
        return;
    }

    ByteArray data = m_lunManager->readBlocks(lun, lba, transferLength);

    if (data.empty() && transferLength > 0) {
        log("SCSI", "Read failed LUN=" + std::to_string(lun) + " LBA=" + std::to_string(lba));
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x03, 0x11, 0x00));
    } else {
        m_bytesRead.fetch_add(data.size(), std::memory_order_relaxed);
        sendDataIn(itt, data, true, static_cast<uint8_t>(ScsiStatus::Good));
    }
}

void IscsiTargetSession::processScsiWrite(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    // UNIT ATTENTION check (highest priority per SPC-4)
    detectLunChanges(lun);
    if (checkAndConsumeUnitAttention(pdu, lun)) return;

    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        log("SCSI", "Write to non-existent LUN " + std::to_string(lun));
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x02, 0x3A, 0x00));  // NOT READY, MEDIUM NOT PRESENT
        return;
    }

    if (m_lunManager->lunIsReadOnly(lun)) {
        log("SCSI", "Write rejected: LUN " + std::to_string(lun) + " is read-only");
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x07, 0x27, 0x00));
        return;
    }

    uint32_t blockSize = m_lunManager->blockSize(lun);
    uint64_t lba = 0;
    uint32_t transferLength = 0;
    parseLbaAndLength(cdb, lba, transferLength);
    uint32_t totalBytes = transferLength * blockSize;

    ByteArray immediateData = pdu.dataSegment();
    uint32_t itt = pdu.initiatorTaskTag();

    const uint64_t blocks = m_lunManager->blockCount(lun);
    if (lba > blocks || transferLength > blocks - lba) {
        // Unsolicited Data-Out that may follow has no pending write and is dropped.
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x21, 0x00));  // LOGICAL BLOCK ADDRESS OUT OF RANGE
        return;
    }
    if (totalBytes == 0) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::Good), 0, ByteArray());
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_commandTransfersMutex);
        auto it = m_commandTransfers.find(itt);
        if (it != m_commandTransfers.end()) {
            it->second.transferred = std::min(totalBytes, it->second.edtl);
        }
    }

    if (!immediateData.empty() && static_cast<uint32_t>(immediateData.size()) >= totalBytes) {
        // All data arrived as immediate data — truncate to exact transfer length (matching Qt .left())
        ByteArray writeData(immediateData.begin(), immediateData.begin() + totalBytes);
        asyncWriteBlocks(itt, lun, lba, writeData, totalBytes);
        return;
    }

    PendingWrite pending;
    pending.cdb = cdb;
    pending.lun = lun;
    pending.expectedLength = totalBytes;
    pending.initiatorTaskTag = itt;
    pending.r2tSN = 0;
    pending.outstandingR2Ts = 0;
    pending.nextR2TOffset = 0;
    startDataOutCollection(std::move(pending), pdu);
}

// RFC 7143 §4.2.5.2 / §13.10 / §13.11: with InitialR2T=No the initiator may
// send unsolicited data (immediate + Data-Out with TTT 0xFFFFFFFF) up to
// FirstBurstLength; the command's F bit says no unsolicited Data-Out follows.
// Everything after the unsolicited burst is solicited with R2Ts.
void IscsiTargetSession::startDataOutCollection(PendingWrite&& pw, const IscsiPdu& cmd) {
    const ByteArray& immediate = cmd.dataSegment();
    const uint32_t imm = std::min(static_cast<uint32_t>(immediate.size()), pw.expectedLength);
    pw.data.assign(pw.expectedLength, 0);
    std::copy(immediate.begin(), immediate.begin() + imm, pw.data.begin());
    pw.received = imm;
    pw.unsolicitedLimit = m_initialR2T
        ? imm
        : std::max(imm, std::min(m_firstBurstLength, pw.expectedLength));
    pw.unsolicitedDone = m_initialR2T || (cmd.flags() & 0x80) != 0 ||
                         pw.received >= pw.unsolicitedLimit;
    const uint32_t itt = pw.initiatorTaskTag;
    PendingWrite& p = (m_pendingWrites[itt] = std::move(pw));
    if (p.received >= p.expectedLength) {
        finishPendingWrite(itt);
        return;
    }
    if (p.unsolicitedDone) {
        p.nextR2TOffset = p.received;
        issueR2Ts(p);
    }
}

void IscsiTargetSession::issueR2Ts(PendingWrite& pw) {
    while (pw.outstandingR2Ts < m_maxOutstandingR2T && pw.nextR2TOffset < pw.expectedLength) {
        const uint32_t len = std::min(m_maxBurstLength, pw.expectedLength - pw.nextR2TOffset);
        sendR2T(pw.initiatorTaskTag, pw.initiatorTaskTag, pw.r2tSN++, pw.nextR2TOffset, len);
        pw.nextR2TOffset += len;
        pw.outstandingR2Ts++;
    }
}

void IscsiTargetSession::finishPendingWrite(uint32_t itt) {
    auto it = m_pendingWrites.find(itt);
    if (it == m_pendingWrites.end()) return;
    PendingWrite p = std::move(it->second);
    m_pendingWrites.erase(it);
    if (p.deferredCommand) {
        IscsiPdu cmd = *p.deferredCommand;
        cmd.setDataSegment(p.data);
        dispatchScsiCommand(cmd);
        return;
    }
    uint64_t lba = 0;
    uint32_t transferLength = 0;
    parseLbaAndLength(p.cdb, lba, transferLength);
    asyncWriteBlocks(itt, p.lun, lba, p.data, p.expectedLength);
}

void IscsiTargetSession::processScsiInquiry(const IscsiPdu& pdu, uint64_t lun) {
    // Extract CDB fields for INQUIRY
    uint8_t cdb1 = pdu.getField8At(12 + 1);
    uint8_t evpd = cdb1 & 0x01;
    uint8_t pageCode = pdu.getField8At(12 + 2);
    uint16_t allocLen = (static_cast<uint16_t>(pdu.getField8At(12 + 3)) << 8) |
                        static_cast<uint16_t>(pdu.getField8At(12 + 4));

    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        // SPC-4 §6.4.2: for non-existent LUNs, all INQUIRY responses (standard
        // AND VPD) must return PERIPHERAL QUALIFIER=011b ("not capable of
        // supporting a peripheral device") + PERIPHERAL DEVICE TYPE=1Fh.
        //
        // Returning CHECK_CONDITION 05/25/00 for
        // VPD INQUIRY here causes macOS to retry the same probe 4-5
        // times before falling back to standard INQUIRY (because macOS treats
        // a CHECK_CONDITION on enumeration as potentially transient).  We
        // return a minimal but valid VPD-page header with PQ=3 PDT=0x1F so
        // macOS sees "no LU here" definitively on the first try.
        // Linux tgt and FreeBSD iscsid both behave this way.
        if (evpd) {
            ByteArray response(4, 0);
            response[0] = 0x7F;       // PQ=011b | PDT=1Fh
            response[1] = pageCode;   // echo requested page code
            response[2] = 0x00;       // page length MSB
            response[3] = 0x00;       // page length LSB = 0 (no payload)
            if (allocLen > 0 && allocLen < static_cast<uint16_t>(response.size()))
                response.erase(response.begin() + allocLen, response.end());
            sendDataIn(pdu.initiatorTaskTag(), response, true,
                       static_cast<uint8_t>(ScsiStatus::Good));
            return;
        }
        // Standard INQUIRY: PQ=3 (011b = not supported), PDT=0x1F (unknown)
        ByteArray response(36, 0);
        response[0] = 0x7F; // PQ=011b | PDT=11111b = 0x7F
        response[2] = 0x05; // SPC-3
        response[3] = 0x02; // Response data format 2
        response[4] = 31;   // Additional length (36 - 5)
        log("SCSI", "INQUIRY LUN " + std::to_string(lun) + ": not supported (PQ=3 PDT=0x1F)");
        if (allocLen > 0 && allocLen < 36) {
            response.erase(response.begin() + allocLen, response.end());
        }
        sendDataIn(pdu.initiatorTaskTag(), response, true, static_cast<uint8_t>(ScsiStatus::Good));
        return;
    }

    // Determine SCSI device type and properties from LUN's disk type
    DiskType dt = m_lunManager->lunDiskType(lun);
    uint8_t scsiDeviceType = 0x00;  // Default: direct access block device
    uint8_t rmb = 0x00;             // Not removable
    std::string vendor = m_cfgVendorId.empty() ? "CETUS" : m_cfgVendorId;
    std::string product = m_cfgProductId.empty() ? "iSCSI Device" : m_cfgProductId;

    switch (dt) {
    case DiskType_CDROM:
        scsiDeviceType = 0x05;      // CD-ROM device
        rmb = 0x80;                 // Removable
        product = "CDROM";
        break;
    case DiskType_PhysicalDisk:
        scsiDeviceType = 0x00;      // Direct access
        rmb = 0x80;                 // Removable
        product = "PhysicalDisk";
        break;
    case DiskType_Tape:
        scsiDeviceType = 0x01;      // Sequential access (SSC)
        rmb = 0x80;                 // Removable
        product = "VirtualTape";
        break;
    case DiskType_RamDisk:
        product = "RamDisk";
        break;
    case DiskType_VirtualDisk:
    default:
        break;
    }

    // Override with per-LUN vendor info if available from the disk store
    VirtualDiskStore* store = m_lunManager->diskStore(lun);
    if (store) {
        if (!store->vendorId().empty()) {
            vendor = store->vendorId();
            vendor.resize(8, ' ');
            vendor = vendor.substr(0, 8);
        }
        if (!store->productId().empty()) {
            product = store->productId();
            product.resize(16, ' ');
            product = product.substr(0, 16);
        }
    }

    if (evpd) {
        // ================================================================
        // VPD (Vital Product Data) page request
        // ================================================================
        switch (pageCode) {
        case 0x00: {
            // Supported VPD Pages — directory.
            // macOS and Linux both probe these on attach;
            // omitting any of them prompts CHECK_CONDITION → re-probe loops
            // and noisy logs.
            ByteArray response(11, 0);
            response[0] = scsiDeviceType;  // Peripheral qualifier + device type
            response[1] = 0x00;            // Page code
            response[2] = 0x00;            // Page length MSB
            response[3] = 0x07;            // Page length LSB (7 supported pages)
            response[4] = 0x00;            // Supported VPD Pages
            response[5] = 0x80;            // Unit Serial Number
            response[6] = 0x83;            // Device Identification
            response[7] = 0x86;            // Extended INQUIRY Data
            response[8] = 0xB0;            // Block Limits
            response[9] = 0xB1;            // Block Device Characteristics
            response[10] = 0xB2;           // Logical Block Provisioning
            if (allocLen > 0 && allocLen < static_cast<uint16_t>(response.size()))
                response.erase(response.begin() + allocLen, response.end());
            sendDataIn(pdu.initiatorTaskTag(), response, true, static_cast<uint8_t>(ScsiStatus::Good));
            break;
        }
        case 0x80: {
            // Unit Serial Number — unique per storage device
            std::string serial;
            if (store && !store->serialNumber().empty()) {
                serial = store->serialNumber();
            } else {
                // Fallback: derive from target + LUN
                serial = m_targetName + "_LUN" + std::to_string(lun);
            }
            if (serial.size() > 64) serial.resize(64);
            ByteArray response(4 + serial.size(), 0);
            response[0] = scsiDeviceType;
            response[1] = 0x80; // Page code
            response[2] = 0x00; // Page length MSB
            response[3] = static_cast<uint8_t>(serial.size()); // Page length LSB
            std::memcpy(response.data() + 4, serial.data(), serial.size());
            if (allocLen > 0 && allocLen < static_cast<uint16_t>(response.size()))
                response.erase(response.begin() + allocLen, response.end());
            sendDataIn(pdu.initiatorTaskTag(), response, true, static_cast<uint8_t>(ScsiStatus::Good));
            break;
        }
        case 0x83: {
            // Device Identification (SPC-4 §7.8.3) — critical for Linux /dev/sd* creation.
            // Linux uses these descriptors (in priority order) to uniquely identify LUs:
            //   1. NAA identifier (type=3) — primary, unique per LU
            //   2. T10 vendor ID (type=1) — fallback, unique per LU
            //   3. SCSI name string (type=8) — identifies the target port (shared by all LUs)

            // --- Descriptor 1: NAA Registered Extended (type=3, association=LU) ---
            std::string naaInput = m_targetName + "_LUN" + std::to_string(lun);
            uint8_t naaHash[32];
            uzfs_iscsi::sha256(naaInput.data(), naaInput.size(), naaHash);
            uint8_t naaId[8];
            naaId[0] = 0x60 | (naaHash[0] & 0x0F); // NAA=6 in top nibble
            for (int i = 1; i < 8; ++i)
                naaId[i] = naaHash[i];
            int desc1DataLen = 8;
            int desc1Len = 4 + desc1DataLen;

            // --- Descriptor 2: iSCSI SCSI Name String (type=8, association=target port) ---
            std::string iqnPort = m_targetName + ",t,0x0001";
            // Pad to 4-byte boundary
            while (iqnPort.size() % 4 != 0)
                iqnPort.push_back('\0');
            int desc2Len = 4 + static_cast<int>(iqnPort.size());

            // --- Descriptor 3: T10 Vendor ID (type=1, association=LU) ---
            std::string vendorPad = vendor;
            vendorPad.resize(8, ' ');
            vendorPad = vendorPad.substr(0, 8);
            std::string productPad = product;
            productPad.resize(16, ' ');
            productPad = productPad.substr(0, 16);
            std::string t10Id = vendorPad + productPad + "_LUN" + std::to_string(lun);
            while (t10Id.size() % 4 != 0)
                t10Id.push_back('\0');
            int desc3Len = 4 + static_cast<int>(t10Id.size());

            int pageLen = desc1Len + desc2Len + desc3Len;
            ByteArray response(4 + pageLen, 0);
            response[0] = scsiDeviceType;
            response[1] = 0x83;
            response[2] = static_cast<uint8_t>((pageLen >> 8) & 0xFF);
            response[3] = static_cast<uint8_t>(pageLen & 0xFF);

            // Descriptor 1: NAA-6 (code_set=1/binary, PIV=0, association=0/LU, type=3/NAA)
            int off = 4;
            response[off + 0] = 0x01;  // code_set = binary
            response[off + 1] = 0x03;  // PIV=0, association=LU(00), type=NAA(3)
            response[off + 2] = 0x00;
            response[off + 3] = static_cast<uint8_t>(desc1DataLen);
            std::memcpy(response.data() + off + 4, naaId, desc1DataLen);

            // Descriptor 2: iSCSI SCSI Name String (code_set=3/UTF-8, PIV=1,
            //                protocol=5/iSCSI, association=01/target port, type=8)
            off = 4 + desc1Len;
            response[off + 0] = 0x53; // (0x05 << 4) | 0x03
            response[off + 1] = 0x98; // (1 << 7) | (0x01 << 4) | 0x08
            response[off + 2] = 0x00;
            response[off + 3] = static_cast<uint8_t>(iqnPort.size());
            std::memcpy(response.data() + off + 4, iqnPort.data(), iqnPort.size());

            // Descriptor 3: T10 Vendor ID (code_set=2/ASCII, association=0/LU, type=1)
            off = 4 + desc1Len + desc2Len;
            response[off + 0] = 0x02;
            response[off + 1] = 0x01;  // PIV=0, association=LU(00), type=T10 vendor(1)
            response[off + 2] = 0x00;
            response[off + 3] = static_cast<uint8_t>(t10Id.size());
            std::memcpy(response.data() + off + 4, t10Id.data(), t10Id.size());

            if (allocLen > 0 && allocLen < static_cast<uint16_t>(response.size()))
                response.erase(response.begin() + allocLen, response.end());
            sendDataIn(pdu.initiatorTaskTag(), response, true, static_cast<uint8_t>(ScsiStatus::Good));
            break;
        }
        case 0x86: {
            // Extended INQUIRY Data (SPC-4 §7.8.6).  Total page size = 64,
            // page length field = 60.
            //
            // Capability bits we explicitly advertise:
            //   - HEADSUP (0x10), ORDSUP (0x08), SIMPSUP (0x04) — we honour
            //     all three task attribute classes (HEAD-OF-QUEUE, ORDERED,
            //     SIMPLE).  Required for SAM-5 conformance.
            // Everything else (protection, group support, downloadable
            // microcode, extended self-test, etc.) is unsupported and
            // reports as zero.
            ByteArray response(64, 0);
            response[0] = scsiDeviceType;
            response[1] = 0x86;
            response[2] = 0x00;
            response[3] = 0x3C;          // Page length = 60
            response[4] = 0x00;          // SPT/GRD_CHK/APP_CHK/REF_CHK = 0
            response[5] = 0x10           // HEADSUP
                        | 0x08           // ORDSUP
                        | 0x04;          // SIMPSUP
            // bytes 6..63 = 0
            if (allocLen > 0 && allocLen < static_cast<uint16_t>(response.size()))
                response.erase(response.begin() + allocLen, response.end());
            sendDataIn(pdu.initiatorTaskTag(), response, true, static_cast<uint8_t>(ScsiStatus::Good));
            break;
        }
        case 0xB0: {
            // Block Limits (SBC-3)
            ByteArray response(64, 0);
            response[0] = scsiDeviceType;
            response[1] = 0xB0;  // Page code
            response[2] = 0x00;  // Page length MSB
            response[3] = 0x3C;  // Page length LSB = 60
            // Optimal transfer length granularity (bytes 6-7) = 1 block
            response[6] = 0x00;
            response[7] = 0x01;
            // Maximum transfer length (bytes 8-11) = 0xFFFF blocks
            response[8] = 0x00;
            response[9] = 0x00;
            response[10] = 0xFF;
            response[11] = 0xFF;
            // Optimal transfer length (bytes 12-15) = 128 blocks (64KB default)
            response[12] = 0x00;
            response[13] = 0x00;
            response[14] = 0x00;
            response[15] = 0x80;
            if (allocLen > 0 && allocLen < static_cast<uint16_t>(response.size()))
                response.erase(response.begin() + allocLen, response.end());
            sendDataIn(pdu.initiatorTaskTag(), response, true, static_cast<uint8_t>(ScsiStatus::Good));
            break;
        }
        case 0xB1: {
            // Block Device Characteristics (SBC-3 §6.4.2).  Total page
            // size = 64, page length field = 60.
            //
            // Medium Rotation Rate (bytes 4-5):
            //   0x0000 = not reported / spinning rate unknown
            //   0x0001 = non-rotating (SSD or RAM-backed)
            //   N      = rotational, N RPM
            //
            // RamDisk and VirtualDisk are not rotating media → report 0x0001
            // so macOS/Linux schedulers treat them as solid-state and don't
            // apply spinning-disk read-ahead heuristics.  CDROM and Tape
            // are rotating / sequential and report 0x0000 (unspecified).
            ByteArray response(64, 0);
            response[0] = scsiDeviceType;
            response[1] = 0xB1;
            response[2] = 0x00;
            response[3] = 0x3C;          // Page length = 60
            uint16_t rotationRate = 0x0000;
            if (dt == DiskType_RamDisk || dt == DiskType_VirtualDisk) {
                rotationRate = 0x0001;   // non-rotating
            }
            response[4] = static_cast<uint8_t>((rotationRate >> 8) & 0xFF);
            response[5] = static_cast<uint8_t>(rotationRate & 0xFF);
            // byte 6: Product Type = 0 (not specified)
            // byte 7: WACEREQ/WABEREQ/FUAB/VBULS = 0
            // byte 8: Nominal Form Factor = 0 (not reported), ZONED = 0
            // bytes 9..63 = 0
            if (allocLen > 0 && allocLen < static_cast<uint16_t>(response.size()))
                response.erase(response.begin() + allocLen, response.end());
            sendDataIn(pdu.initiatorTaskTag(), response, true, static_cast<uint8_t>(ScsiStatus::Good));
            break;
        }
        case 0xB2: {
            // Logical Block Provisioning (SBC-3 §6.4.5).  Minimal page
            // size = 8 (page length = 4).
            //
            // Provisioning Type (byte 6):
            //   0x00 = not provisioned (full allocation, our case)
            //   0x01 = resource-provisioned
            //   0x02 = thin-provisioned
            //
            // We don't support UNMAP / WRITE SAME unmap / anchored, so all
            // capability bits in byte 5 are 0 and provisioning type is 0.
            // The page exists primarily so macOS's enumeration succeeds
            // without a CHECK_CONDITION on probe.
            ByteArray response(8, 0);
            response[0] = scsiDeviceType;
            response[1] = 0xB2;
            response[2] = 0x00;
            response[3] = 0x04;          // Page length = 4
            response[4] = 0x00;          // Threshold Exponent = 0
            response[5] = 0x00;          // LBPU/LBPWS/LBPWS10/LBPRZ/ANC_SUP/DP all = 0
            response[6] = 0x00;          // Provisioning Type = 0 (full)
            response[7] = 0x00;          // reserved
            if (allocLen > 0 && allocLen < static_cast<uint16_t>(response.size()))
                response.erase(response.begin() + allocLen, response.end());
            sendDataIn(pdu.initiatorTaskTag(), response, true, static_cast<uint8_t>(ScsiStatus::Good));
            break;
        }
        default:
            // Unsupported VPD page
            log("SCSI", "Unsupported VPD page 0x" + std::to_string(pageCode) + " for LUN " + std::to_string(lun));
            sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                            buildSenseData(0x05, 0x24, 0x00)); // Invalid field in CDB
            break;
        }
        return;
    }

    // ================================================================
    // Standard INQUIRY (EVPD=0)
    // ================================================================
    if (pageCode != 0) {
        // Standard INQUIRY with non-zero page code and EVPD=0 is invalid
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x24, 0x00));
        return;
    }

    ByteArray response(36, 0);
    response[0] = scsiDeviceType;   // Device type
    response[1] = rmb;              // RMB (removable media bit)
    response[2] = 0x05;             // Version: SPC-3
    response[3] = 0x02;             // Response data format
    response[4] = 31;               // Additional length

    // Vendor ID (8 bytes)
    std::string vendorPadded = vendor;
    vendorPadded.resize(8, ' ');
    vendorPadded = vendorPadded.substr(0, 8);
    std::memcpy(response.data() + 8, vendorPadded.data(), 8);

    // Product ID (16 bytes)
    std::string productPadded = product;
    productPadded.resize(16, ' ');
    productPadded = productPadded.substr(0, 16);
    std::memcpy(response.data() + 16, productPadded.data(), 16);

    // Product revision level (4 bytes)
    std::string revision = "1.0 ";
    if (store && !store->productRevision().empty()) {
        revision = store->productRevision();
        revision.resize(4, ' ');
        revision = revision.substr(0, 4);
    }
    std::memcpy(response.data() + 32, revision.data(), 4);

    if (allocLen > 0 && allocLen < static_cast<uint16_t>(response.size()))
        response.erase(response.begin() + allocLen, response.end());
    sendDataIn(pdu.initiatorTaskTag(), response, true, static_cast<uint8_t>(ScsiStatus::Good));
}

void IscsiTargetSession::processScsiReadCapacity(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    // UNIT ATTENTION check (highest priority per SPC-4)
    detectLunChanges(lun);
    if (checkAndConsumeUnitAttention(pdu, lun)) return;

    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x02, 0x3A, 0x00));  // NOT READY, MEDIUM NOT PRESENT
        return;
    }

    uint32_t blockSize = m_lunManager->blockSize(lun);
    uint64_t blockCount = m_lunManager->blockCount(lun);

    if (cdb[0] == static_cast<uint8_t>(ScsiOpcode::ReadCapacity10)) {
        ByteArray response(8, 0);
        uint64_t lastLBA64 = blockCount - 1;
        uint32_t lastLBA = (lastLBA64 > 0xFFFFFFFF) ? 0xFFFFFFFF : static_cast<uint32_t>(lastLBA64);

        response[0] = (lastLBA >> 24) & 0xFF;
        response[1] = (lastLBA >> 16) & 0xFF;
        response[2] = (lastLBA >> 8) & 0xFF;
        response[3] = lastLBA & 0xFF;
        response[4] = (blockSize >> 24) & 0xFF;
        response[5] = (blockSize >> 16) & 0xFF;
        response[6] = (blockSize >> 8) & 0xFF;
        response[7] = blockSize & 0xFF;

        sendDataIn(pdu.initiatorTaskTag(), response, true, static_cast<uint8_t>(ScsiStatus::Good));
    } else {
        ByteArray response(32, 0);
        uint64_t lastLBA = blockCount - 1;
        response[0] = (lastLBA >> 56) & 0xFF;
        response[1] = (lastLBA >> 48) & 0xFF;
        response[2] = (lastLBA >> 40) & 0xFF;
        response[3] = (lastLBA >> 32) & 0xFF;
        response[4] = (lastLBA >> 24) & 0xFF;
        response[5] = (lastLBA >> 16) & 0xFF;
        response[6] = (lastLBA >> 8) & 0xFF;
        response[7] = lastLBA & 0xFF;
        response[8]  = (blockSize >> 24) & 0xFF;
        response[9]  = (blockSize >> 16) & 0xFF;
        response[10] = (blockSize >> 8) & 0xFF;
        response[11] = blockSize & 0xFF;

        sendDataIn(pdu.initiatorTaskTag(), response, true, static_cast<uint8_t>(ScsiStatus::Good));
    }
}

void IscsiTargetSession::detectLunChanges(uint64_t lun) {
    if (!m_lunManager) return;

    // If this LUN was previously known but no longer exists, flag UNIT ATTENTION
    if (m_knownLuns.count(lun) && !m_lunManager->lunExists(lun)) {
        if (!m_unitAttentionLuns.count(lun)) {
            m_unitAttentionLuns.insert(lun);
        }
    }

    // If this LUN exists and we haven't seen it before, track it
    if (m_lunManager->lunExists(lun)) {
        m_knownLuns.insert(lun);
        // Clear any stale unit attention if LUN came back
        m_unitAttentionLuns.erase(lun);
    }
}

bool IscsiTargetSession::checkAndConsumeUnitAttention(const IscsiPdu& pdu, uint64_t lun) {
    if (m_unitAttentionLuns.count(lun)) {
        m_unitAttentionLuns.erase(lun);
        // UNIT ATTENTION: MEDIUM NOT PRESENT (SPC-4 §4.7)
        // Use ASC/ASCQ 0x3A/0x00 so macOS disk arbitration recognizes the
        // media removal and unmounts the volume, rather than 0x3F/0x0E
        // (REPORTED LUNS DATA HAS CHANGED) which is for topology changes.
        char buf[128]; snprintf(buf, sizeof(buf),
            "UNIT ATTENTION for LUN %llu: MEDIUM NOT PRESENT (media removed)",
            (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
        sendScsiResponse(pdu.initiatorTaskTag(),
            static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
            buildSenseData(0x06, 0x3A, 0x00));  // SK=UNIT ATTENTION, ASC/ASCQ=MEDIUM NOT PRESENT
        return true;
    }
    return false;
}

void IscsiTargetSession::processScsiTestUnitReady(const IscsiPdu& pdu, uint64_t lun) {
    detectLunChanges(lun);

    // 1. Check for pending UNIT ATTENTION (one-shot, highest priority per SPC-4)
    if (checkAndConsumeUnitAttention(pdu, lun)) {
        return;
    }

    // 2. LUN does not exist → NOT READY, MEDIUM NOT PRESENT
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(pdu.initiatorTaskTag(),
            static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
            buildSenseData(0x02, 0x3A, 0x00));  // SK=NOT READY, ASC/ASCQ=MEDIUM NOT PRESENT
        return;
    }

    // 3. LUN exists and is ready
    m_knownLuns.insert(lun);
    sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::Good), 0);
}

void IscsiTargetSession::processScsiModeSense(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    // UNIT ATTENTION check (highest priority per SPC-4)
    detectLunChanges(lun);
    if (checkAndConsumeUnitAttention(pdu, lun)) return;

    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x02, 0x3A, 0x00));  // NOT READY, MEDIUM NOT PRESENT
        return;
    }

    uint8_t scsiOpcode = static_cast<uint8_t>(cdb[0]);
    uint8_t pc = (static_cast<uint8_t>(cdb[2]) >> 6) & 0x03;
    uint8_t pageCode = static_cast<uint8_t>(cdb[2]) & 0x3F;
    uint8_t dbd = (static_cast<uint8_t>(cdb[1]) >> 3) & 0x01;

    // Changeable parameter mode pages are unsupported (matches Qt reference)
    if (pc == 0x01) {
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x24, 0x00)); // Invalid Field in CDB
        return;
    }

    uint8_t deviceSpecific = 0;
    if (m_lunManager->lunIsReadOnly(lun)) {
        deviceSpecific |= 0x80;  // Write protected
    }

    uint64_t blockCount = m_lunManager->blockCount(lun);
    uint32_t blockSize = m_lunManager->blockSize(lun);

    // Build block descriptor (MODE_SENSE(6) only, when DBD=0)
    ByteArray blockDescriptor;
    if (!dbd && scsiOpcode == static_cast<uint8_t>(ScsiOpcode::ModeSense6)) {
        blockDescriptor.resize(8, 0);
        uint32_t blkCnt32 = (blockCount > 0xFFFFFFFFULL) ? 0xFFFFFFFF : static_cast<uint32_t>(blockCount);
        blockDescriptor[0] = static_cast<uint8_t>((blkCnt32 >> 24) & 0xFF);
        blockDescriptor[1] = static_cast<uint8_t>((blkCnt32 >> 16) & 0xFF);
        blockDescriptor[2] = static_cast<uint8_t>((blkCnt32 >> 8) & 0xFF);
        blockDescriptor[3] = static_cast<uint8_t>(blkCnt32 & 0xFF);
        blockDescriptor[4] = static_cast<uint8_t>((blockSize >> 24) & 0xFF);
        blockDescriptor[5] = static_cast<uint8_t>((blockSize >> 16) & 0xFF);
        blockDescriptor[6] = static_cast<uint8_t>((blockSize >> 8) & 0xFF);
        blockDescriptor[7] = static_cast<uint8_t>(blockSize & 0xFF);
    }

    // Page 0x02: Disconnect-Reconnect (16 bytes)
    auto buildPage02 = []() -> ByteArray {
        ByteArray pg = {0x02, 0x0e, 0x80, 0x80, 0x00, 0x0a, 0x00, 0x00,
                        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        return pg;
    };

    // Page 0x03: Format Device (24 bytes)
    auto buildPage03 = [blockSize]() -> ByteArray {
        ByteArray pg = {0x03, 0x16, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                        0x00, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00,
                        0x00, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00};
        pg[12] = static_cast<uint8_t>((blockSize >> 8) & 0xFF);
        pg[13] = static_cast<uint8_t>(blockSize & 0xFF);
        return pg;
    };

    // Page 0x04: Rigid Disk Geometry (24 bytes)
    auto buildPage04 = [blockCount]() -> ByteArray {
        ByteArray pg = {0x04, 0x16, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00,
                        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                        0x00, 0x00, 0x00, 0x00, 0x3a, 0x98, 0x00, 0x00};
        uint32_t ncyl = static_cast<uint32_t>(blockCount >> 14);
        pg[2] = static_cast<uint8_t>((ncyl >> 16) & 0xFF);
        pg[3] = static_cast<uint8_t>((ncyl >> 8) & 0xFF);
        pg[4] = static_cast<uint8_t>(ncyl & 0xFF);
        return pg;
    };

    // Page 0x08: Caching (20 bytes)
    auto buildPage08 = []() -> ByteArray {
        ByteArray pg = {0x08, 0x12, 0x14, 0x00, 0xff, 0xff, 0x00, 0x00,
                        0xff, 0xff, 0xff, 0xff, 0x80, 0x14, 0x00, 0x00,
                        0x00, 0x00, 0x00, 0x00};
        return pg;
    };

    // Page 0x0A: Control (12 bytes)
    auto buildPage0A = []() -> ByteArray {
        ByteArray pg = {0x0a, 0x0a, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
                        0x00, 0x00, 0x02, 0x4b};
        return pg;
    };

    // Page 0x1C: Informational Exceptions Control (12 bytes)
    auto buildPage1C = []() -> ByteArray {
        ByteArray pg = {0x1c, 0x0a, 0x08, 0x00, 0x00, 0x00, 0x00,
                        0x00, 0x00, 0x00, 0x00, 0x00};
        return pg;
    };

    ByteArray pageData;
    bool validPage = true;

    switch (pageCode) {
    case 0x00:
        // Vendor specific — header only, no page data
        break;
    case 0x02:
        pageData = buildPage02();
        break;
    case 0x03:
        pageData = buildPage03();
        break;
    case 0x04:
        pageData = buildPage04();
        break;
    case 0x08:
        pageData = buildPage08();
        break;
    case 0x0A:
        pageData = buildPage0A();
        break;
    case 0x1C:
        pageData = buildPage1C();
        break;
    case 0x3F: {
        // All pages
        ByteArray p02 = buildPage02(), p03 = buildPage03(), p04 = buildPage04();
        ByteArray p08 = buildPage08(), p0A = buildPage0A(), p1C = buildPage1C();
        pageData.reserve(p02.size() + p03.size() + p04.size() + p08.size() + p0A.size() + p1C.size());
        pageData.insert(pageData.end(), p02.begin(), p02.end());
        pageData.insert(pageData.end(), p03.begin(), p03.end());
        pageData.insert(pageData.end(), p04.begin(), p04.end());
        pageData.insert(pageData.end(), p08.begin(), p08.end());
        pageData.insert(pageData.end(), p0A.begin(), p0A.end());
        pageData.insert(pageData.end(), p1C.begin(), p1C.end());
        break;
    }
    default:
        validPage = false;
        break;
    }

    if (!validPage) {
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x24, 0x00)); // Invalid Field in CDB
        return;
    }

    uint16_t allocLen;
    if (scsiOpcode == static_cast<uint8_t>(ScsiOpcode::ModeSense10)) {
        allocLen = (static_cast<uint16_t>(static_cast<uint8_t>(cdb[7])) << 8) |
                    static_cast<uint16_t>(static_cast<uint8_t>(cdb[8]));

        // Build block descriptor for MODE_SENSE(10) if DBD=0
        ByteArray bd10;
        if (!dbd) {
            bd10.resize(8, 0);
            uint32_t blkCnt32 = (blockCount > 0xFFFFFFFFULL) ? 0xFFFFFFFF : static_cast<uint32_t>(blockCount);
            bd10[0] = static_cast<uint8_t>((blkCnt32 >> 24) & 0xFF);
            bd10[1] = static_cast<uint8_t>((blkCnt32 >> 16) & 0xFF);
            bd10[2] = static_cast<uint8_t>((blkCnt32 >> 8) & 0xFF);
            bd10[3] = static_cast<uint8_t>(blkCnt32 & 0xFF);
            bd10[4] = static_cast<uint8_t>((blockSize >> 24) & 0xFF);
            bd10[5] = static_cast<uint8_t>((blockSize >> 16) & 0xFF);
            bd10[6] = static_cast<uint8_t>((blockSize >> 8) & 0xFF);
            bd10[7] = static_cast<uint8_t>(blockSize & 0xFF);
        }

        uint16_t bdLen10 = static_cast<uint16_t>(bd10.size());
        int totalLen = 8 + bdLen10 + static_cast<int>(pageData.size());
        ByteArray response(totalLen, 0);
        uint16_t modeDataLen = static_cast<uint16_t>(totalLen - 2);
        response[0] = static_cast<uint8_t>((modeDataLen >> 8) & 0xFF);
        response[1] = static_cast<uint8_t>(modeDataLen & 0xFF);
        response[2] = 0; // Medium type
        response[3] = deviceSpecific;
        response[4] = 0; // Long LBA = 0
        response[5] = 0; // Reserved
        response[6] = static_cast<uint8_t>((bdLen10 >> 8) & 0xFF);
        response[7] = static_cast<uint8_t>(bdLen10 & 0xFF);
        if (bdLen10 > 0)
            std::memcpy(response.data() + 8, bd10.data(), bdLen10);
        std::memcpy(response.data() + 8 + bdLen10, pageData.data(), pageData.size());

        if (static_cast<int>(response.size()) > allocLen)
            response.erase(response.begin() + allocLen, response.end());
        sendDataIn(pdu.initiatorTaskTag(), response, true, static_cast<uint8_t>(ScsiStatus::Good));
    } else {
        // MODE_SENSE(6): 4-byte header + block descriptor + page data
        allocLen = static_cast<uint8_t>(cdb[4]);
        int bdLen = static_cast<int>(blockDescriptor.size());
        int totalLen = 4 + bdLen + static_cast<int>(pageData.size());
        ByteArray response(totalLen, 0);
        response[0] = static_cast<uint8_t>(totalLen - 1); // Mode data length (total - 1)
        response[1] = 0; // Medium type
        response[2] = deviceSpecific;
        response[3] = static_cast<uint8_t>(bdLen); // Block descriptor length
        if (bdLen > 0)
            std::memcpy(response.data() + 4, blockDescriptor.data(), bdLen);
        std::memcpy(response.data() + 4 + bdLen, pageData.data(), pageData.size());
        if (static_cast<int>(response.size()) > allocLen && allocLen > 0)
            response.erase(response.begin() + allocLen, response.end());
        sendDataIn(pdu.initiatorTaskTag(), response, true, static_cast<uint8_t>(ScsiStatus::Good));
    }
}

void IscsiTargetSession::processScsiModeSelect(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    // UNIT ATTENTION check (highest priority per SPC-4)
    detectLunChanges(lun);
    if (checkAndConsumeUnitAttention(pdu, lun)) return;

    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x02, 0x3A, 0x00));  // NOT READY, MEDIUM NOT PRESENT
        return;
    }

    uint8_t scsiOpcode = static_cast<uint8_t>(cdb[0]);
    uint8_t pf = (static_cast<uint8_t>(cdb[1]) >> 4) & 0x01;  // Page Format
    // uint8_t sp = static_cast<uint8_t>(cdb[1]) & 0x01;       // Save Pages (ignored)

    ByteArray paramData = pdu.dataSegment();

    // Determine header size and extract block descriptor length
    int headerSize = 0;
    int blockDescLen = 0;
    if (scsiOpcode == 0x15) {
        // MODE SELECT(6): 4-byte header
        headerSize = 4;
        if (static_cast<int>(paramData.size()) < headerSize) {
            // No parameter data or too short — accept silently (per SPC-4)
            sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::Good), 0);
            return;
        }
        blockDescLen = static_cast<uint8_t>(paramData[3]);
    } else {
        // MODE SELECT(10): 8-byte header
        headerSize = 8;
        if (static_cast<int>(paramData.size()) < headerSize) {
            sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::Good), 0);
            return;
        }
        blockDescLen = (static_cast<int>(static_cast<uint8_t>(paramData[6])) << 8) |
                        static_cast<int>(static_cast<uint8_t>(paramData[7]));
    }

    int pageOffset = headerSize + blockDescLen;
    int remaining = static_cast<int>(paramData.size()) - pageOffset;

    // Parse mode pages if PF=1 (page format)
    if (pf && remaining > 0) {
        while (remaining >= 2) {
            uint8_t pageCode = static_cast<uint8_t>(paramData[pageOffset]) & 0x3F;
            uint8_t pageLen = static_cast<uint8_t>(paramData[pageOffset + 1]);

            if (pageLen + 2 > remaining) break;  // Truncated page

            if (pageCode == 0x08 && pageLen >= 0x12) {
                // Caching mode page — log WCE and RCD bits (accept silently)
                uint8_t flags = static_cast<uint8_t>(paramData[pageOffset + 2]);
                bool wce = (flags >> 2) & 0x01;
                bool rcd = flags & 0x01;
                char buf[128]; snprintf(buf, sizeof(buf),
                    "MODE SELECT: Caching page — WCE=%u RCD=%u (accepted, no runtime change)",
                    wce, rcd);
                IscsiLogger::instance()->info("SCSI", buf);
            } else {
                char buf[128]; snprintf(buf, sizeof(buf),
                    "MODE SELECT: page 0x%02x len=%u (accepted, ignored)", pageCode, pageLen);
                IscsiLogger::instance()->info("SCSI", buf);
            }

            pageOffset += 2 + pageLen;
            remaining -= 2 + pageLen;
        }
    }

    sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::Good), 0);
}

void IscsiTargetSession::processScsiReportLuns(const IscsiPdu& pdu) {
    if (!m_lunManager) {
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }

    std::vector<uint64_t> luns = m_lunManager->allLuns();
    ByteArray response;
    response.resize(8 + luns.size() * 8, 0);

    uint32_t lun_list_length = static_cast<uint32_t>(luns.size()) * 8;
    response[0] = (lun_list_length >> 24) & 0xFF;
    response[1] = (lun_list_length >> 16) & 0xFF;
    response[2] = (lun_list_length >> 8) & 0xFF;
    response[3] = lun_list_length & 0xFF;

    for (size_t i = 0; i < luns.size(); ++i) {
        uint64_t lun = luns[i];
        int offset = 8 + static_cast<int>(i) * 8;

        if (lun < 256) {
            response[offset] = 0x00;
            response[offset + 1] = static_cast<uint8_t>(lun & 0xFF);
        } else {
            response[offset] = static_cast<uint8_t>(0x40 | ((lun >> 8) & 0x3F));
            response[offset + 1] = static_cast<uint8_t>(lun & 0xFF);
        }
    }

    {
        std::string lunIdStrs;
        for (auto l : luns) {
            if (!lunIdStrs.empty()) lunIdStrs += ", ";
            lunIdStrs += std::to_string(l);
        }
        IscsiLogger::instance()->info("SCSI", "REPORT LUNS: " + std::to_string(luns.size()) + " LUN(s) [" + lunIdStrs + "]");
    }

    sendDataIn(pdu.initiatorTaskTag(), response, true, static_cast<uint8_t>(ScsiStatus::Good));
}

void IscsiTargetSession::processScsiSyncCache(const IscsiPdu& pdu, uint64_t lun) {
    // UNIT ATTENTION check (highest priority per SPC-4)
    detectLunChanges(lun);
    if (checkAndConsumeUnitAttention(pdu, lun)) return;

    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x02, 0x3A, 0x00));  // NOT READY, MEDIUM NOT PRESENT
        return;
    }

    uint32_t itt = pdu.initiatorTaskTag();
    bool ok = m_lunManager->syncLun(lun);
    if (ok) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::Good), 0);
    } else {
        log("SCSI", "Sync cache failed LUN=" + std::to_string(lun));
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x03, 0x11, 0x00));
    }
}

void IscsiTargetSession::processScsiSyncCache16(const IscsiPdu& pdu, uint64_t lun) {
    // UNIT ATTENTION check (highest priority per SPC-4)
    detectLunChanges(lun);
    if (checkAndConsumeUnitAttention(pdu, lun)) return;

    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x02, 0x3A, 0x00));  // NOT READY, MEDIUM NOT PRESENT
        return;
    }

    uint32_t itt = pdu.initiatorTaskTag();
    bool ok = m_lunManager->syncLun(lun);
    if (ok) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::Good), 0);
    } else {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x03, 0x11, 0x00));
    }
}

void IscsiTargetSession::processScsiStartStopUnit(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    uint8_t loej = (static_cast<uint8_t>(cdb[4]) >> 1) & 0x01;
    uint8_t start = static_cast<uint8_t>(cdb[4]) & 0x01;
    uint32_t itt = pdu.initiatorTaskTag();

    IscsiLogger::instance()->info("SCSI", "START STOP UNIT: LOEJ=" + std::to_string(loej) +
        " START=" + std::to_string(start) + " LUN=" + std::to_string(lun));

    // Check UNIT ATTENTION first (highest priority per SPC-4)
    detectLunChanges(lun);
    if (checkAndConsumeUnitAttention(pdu, lun)) return;

    // LUN must exist
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x02, 0x3A, 0x00));  // NOT READY, MEDIUM NOT PRESENT
        return;
    }

    // LOEJ=1, START=0 → eject request
    if (loej && !start) {
        // Check if medium removal is prevented for this LUN
        auto it = m_mediumRemovalPrevented.find(lun);
        if (it != m_mediumRemovalPrevented.end() && it->second) {
            IscsiLogger::instance()->info("SCSI", "START STOP UNIT: eject DENIED — medium removal prevented for LUN=" + std::to_string(lun));
            // ILLEGAL REQUEST, MEDIUM REMOVAL PREVENTED (sense key 0x05, ASC 0x53, ASCQ 0x02)
            sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                            buildSenseData(0x05, 0x53, 0x02));
            return;
        }
        IscsiLogger::instance()->info("SCSI", "START STOP UNIT: eject allowed for LUN=" + std::to_string(lun) + " (no-op for virtual disk)");
    }

    // LOEJ=0, START=1 → spin up / start (sync cache)
    // LOEJ=1, START=1 → load medium
    if (start) {
        m_lunManager->syncLun(lun);
    }

    sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::Good), 0);
}

void IscsiTargetSession::processScsiRequestSense(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    uint32_t itt = pdu.initiatorTaskTag();
    uint8_t allocLen = static_cast<uint8_t>(cdb[4]);
    uint8_t desc = static_cast<uint8_t>(cdb[1]) & 0x01;

    // Build sense data: "NO SENSE" (no pending sense condition).
    ByteArray senseData;
    if (desc) {
        // Descriptor format (response code 0x72)
        senseData.resize(8, 0);
        senseData[0] = 0x72; // descriptor format, current
        senseData[1] = 0x00; // sense key: NO SENSE
        senseData[2] = 0x00; // ASC
        senseData[3] = 0x00; // ASCQ
        senseData[7] = 0x00; // additional sense length
    } else {
        // Fixed format (response code 0xf0) — matches Qt reference
        senseData.resize(18, 0);
        senseData[0] = 0xf0; // fixed format, current (0xf0 per reference)
        senseData[1] = 0x00;
        senseData[2] = 0x00; // sense key: NO SENSE
        senseData[7] = 10;   // additional sense length (18 - 8 = 10)
    }

    if (allocLen > 0 && senseData.size() > allocLen) {
        senseData.erase(senseData.begin() + allocLen, senseData.end());
    }

    sendDataIn(itt, senseData, true, static_cast<uint8_t>(ScsiStatus::Good));
}

void IscsiTargetSession::processScsiVerify(const IscsiPdu& pdu, uint64_t lun) {
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }
    sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::Good), 0);
}

void IscsiTargetSession::processScsiWriteVerify(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    processScsiWrite(pdu, cdb, lun);
}

void IscsiTargetSession::processScsiReserve(const IscsiPdu& pdu, uint64_t lun) {
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }
    sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::Good), 0);
}

void IscsiTargetSession::processScsiRelease(const IscsiPdu& pdu, uint64_t lun) {
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }
    sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::Good), 0);
}

void IscsiTargetSession::processScsiWriteSame(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }

    uint8_t opcode = static_cast<uint8_t>(cdb[0]);
    uint8_t flags = static_cast<uint8_t>(cdb[1]);
    bool unmap = (flags >> 3) & 0x01;  // UNMAP bit
    bool ndob = (flags >> 0) & 0x01;   // No Data-Out Buffer (WRITE SAME 16 only)

    uint64_t writeLba = 0;
    uint32_t numBlocks = 0;

    auto u = [&](int i) -> uint64_t { return static_cast<uint8_t>(cdb[i]); };

    if (opcode == 0x41) {
        // WRITE_SAME(10)
        writeLba = (u(2) << 24) | (u(3) << 16) | (u(4) << 8) | u(5);
        numBlocks = static_cast<uint32_t>((u(7) << 8) | u(8));
    } else {
        // WRITE_SAME(16)
        writeLba = (u(2) << 56) | (u(3) << 48) | (u(4) << 40) | (u(5) << 32)
                 | (u(6) << 24) | (u(7) << 16) | (u(8) << 8)  | u(9);
        numBlocks = static_cast<uint32_t>((u(10) << 24) | (u(11) << 16) | (u(12) << 8) | u(13));
    }

    {
        char buf[160]; snprintf(buf, sizeof(buf),
            "WRITE SAME: LBA=%llu numBlocks=%u UNMAP=%u NDOB=%u LUN=%llu",
            (unsigned long long)writeLba, numBlocks, unmap, ndob, (unsigned long long)lun);
        IscsiLogger::instance()->info("SCSI", buf);
    }

    if (unmap) {
        // UNMAP variant — thin provisioning deallocate (no-op for file-backed storage)
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::Good), 0);
        return;
    }

    // For actual write-same (fill blocks with pattern): accept the single block
    // of data from the immediate data segment and write it to all specified blocks.
    // For simplicity and safety, handle the zero-fill case (NDOB=1 or data is all-zero).
    uint32_t blockSize = m_lunManager->blockSize(lun);
    ByteArray patternBlock;

    if (ndob) {
        // No data-out buffer: fill with zeros
        patternBlock.resize(blockSize, 0);
    } else {
        ByteArray immediateData = pdu.dataSegment();
        if (immediateData.size() >= blockSize) {
            patternBlock.assign(immediateData.begin(), immediateData.begin() + blockSize);
        } else {
            // Insufficient data — fill remaining with zeros
            patternBlock = immediateData;
            patternBlock.resize(blockSize, 0);
        }
    }

    // Limit the number of blocks to write to prevent excessive I/O
    uint64_t blockCount = m_lunManager->blockCount(lun);
    if (numBlocks == 0) {
        // numBlocks=0 means write from LBA to end of disk
        if (writeLba >= blockCount) {
            sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                            buildSenseData(0x05, 0x21, 0x00)); // LBA out of range
            return;
        }
        numBlocks = static_cast<uint32_t>(blockCount - writeLba);
    }

    // Write the pattern block to each LBA
    bool ok = true;
    for (uint32_t i = 0; i < numBlocks && ok; ++i) {
        ok = m_lunManager->writeBlocks(lun, writeLba + i, patternBlock);
    }

    if (ok) {
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::Good), 0);
    } else {
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x03, 0x0C, 0x00)); // WRITE ERROR
    }
}

void IscsiTargetSession::processScsiUnmap(const IscsiPdu& pdu, uint64_t lun) {
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }

    // UNMAP: thin provisioning deallocate — no-op for file-backed storage.
    // We accept the command and return GOOD to avoid CHECK CONDITION errors
    // that would cause macOS filesystem operations to fail.
    IscsiLogger::instance()->info("SCSI", "UNMAP: accepted (no-op for file-backed storage) LUN=" + std::to_string(lun));
    sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::Good), 0);
}

void IscsiTargetSession::processScsiPrefetch(const IscsiPdu& pdu, uint64_t lun) {
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }

    // PREFETCH: hint to read-ahead data — no-op for our implementation.
    sendScsiResponse(pdu.initiatorTaskTag(), static_cast<uint8_t>(ScsiStatus::Good), 0);
}

void IscsiTargetSession::handleDataOut(const IscsiPdu& pdu) {
    uint32_t itt = pdu.initiatorTaskTag();

    auto it = m_pendingWrites.find(itt);
    if (it == m_pendingWrites.end()) {
        char buf[128]; snprintf(buf, sizeof(buf), "DataOut for unknown ITT=0x%08x (ignored)", itt);
        IscsiLogger::instance()->warn("SCSI", buf);
        return;
    }

    PendingWrite& pending = it->second;
    const ByteArray& dataOut = pdu.dataSegment();
    const uint32_t offset = pdu.bufferOffset();
    const bool isFinal = (pdu.flags() & 0x80) != 0;
    const bool unsolicited = pdu.targetTransferTag() == 0xFFFFFFFF;

    // Place the data at its buffer offset (Data-Out PDUs of different
    // bursts may arrive in any order relative to each other).
    if (offset < pending.expectedLength && !dataOut.empty()) {
        const uint32_t n = std::min(static_cast<uint32_t>(dataOut.size()),
                                    pending.expectedLength - offset);
        std::copy(dataOut.begin(), dataOut.begin() + n, pending.data.begin() + offset);
        pending.received += n;
    }

    if (pending.received >= pending.expectedLength) {
        finishPendingWrite(itt);
        return;
    }

    if (unsolicited) {
        // End of the unsolicited burst: solicit the rest.
        if (!pending.unsolicitedDone && (isFinal || pending.received >= pending.unsolicitedLimit)) {
            pending.unsolicitedDone = true;
            pending.nextR2TOffset = pending.received;
            issueR2Ts(pending);
        }
    } else if (isFinal) {
        // End of an R2T-solicited burst: keep the R2T window full.
        if (pending.outstandingR2Ts > 0) pending.outstandingR2Ts--;
        issueR2Ts(pending);
    }
}

void IscsiTargetSession::handleNopOut(const IscsiPdu& pdu) {
    IscsiLogger::instance()->trace("Session", "NOP-Out received, sending NOP-In response");

    uint32_t itt = pdu.initiatorTaskTag();

    if (itt != 0xFFFFFFFF) {
        IscsiPdu response = IscsiPdu::createNopIn();
        response.setFlags(0x80);
        response.setInitiatorTaskTag(itt);
        {
            const uint8_t* l = pdu.lun();
            uint64_t v = 0;
            for (int i = 0; i < 8; i++) v = (v << 8) | l[i];
            response.setLun(v);
        }
        // A ping's data comes back unchanged (RFC 7143 §11.19.4).
        if (pdu.dataSegmentLength() > 0) {
            response.setDataSegment(pdu.dataSegment());
        }
        response.setTargetTransferTag(0xFFFFFFFF);
        response.setStatSN(nextStatSN());
        response.setExpCmdSN(m_expCmdSN);
        response.setMaxCmdSN(m_maxCmdSN);

        if (m_sendCallback) {
            m_sendCallback(serializePduForWire(response));
        }
    }
}

void IscsiTargetSession::handleLogoutRequest(const IscsiPdu& pdu) {
    if (m_logoutHandled) return;
    m_logoutHandled = true;

    log("Session", "Logout request received");

    IscsiPdu response = IscsiPdu::createLogoutResponse();
    response.setFlags(0x80);
    response.setInitiatorTaskTag(pdu.initiatorTaskTag());
    response.setStatSN(nextStatSN());
    response.setExpCmdSN(m_expCmdSN);
    response.setMaxCmdSN(m_maxCmdSN);
    response.setStatusClass(0);
    response.setStatusDetail(0);

    if (m_sendCallback) {
        m_sendCallback(serializePduForWire(response));
    }

    m_pendingWrites.clear();
    setState(SessionState::LoggedOut);
}

// RFC 7143 §11.5 / §11.6.  SCSI commands run to completion when they
// arrive, so the only tasks a function can still affect are writes waiting
// for Data-Out.  Terminated tasks get no SCSI Response.
void IscsiTargetSession::handleTaskManagement(const IscsiPdu& pdu) {
    enum : uint8_t {
        kFunctionComplete = 0, kTaskDoesNotExist = 1, kLunDoesNotExist = 2,
        kReassignNotSupported = 4, kFunctionNotSupported = 5,
    };
    const uint8_t function = pdu.flags() & 0x7F;
    const uint8_t* lb = pdu.lun();
    const uint64_t lun = (static_cast<uint64_t>(lb[0]) << 8) | static_cast<uint64_t>(lb[1]);
    const uint32_t refTaskTag = pdu.getFieldAt(0);   // BHS 20
    const uint32_t refCmdSN = pdu.getFieldAt(12);    // BHS 32

    auto terminate = [this](uint32_t itt) {
        m_pendingWrites.erase(itt);
        {
            std::lock_guard<std::mutex> lock(m_commandTransfersMutex);
            m_commandTransfers.erase(itt);
        }
        completeTrackedScsiCommand();
    };
    auto terminateWhere = [&](auto match) {
        std::vector<uint32_t> victims;
        for (const auto& [itt, pw] : m_pendingWrites)
            if (match(pw)) victims.push_back(itt);
        for (uint32_t itt : victims) terminate(itt);
        return victims.size();
    };
    const bool lunExists = m_lunManager && m_lunManager->lunExists(lun);

    uint8_t result = kFunctionComplete;
    const char* name = "?";
    bool dropConnection = false;
    switch (function) {
    case 1:  // ABORT TASK
        name = "ABORT TASK";
        if (m_pendingWrites.count(refTaskTag)) {
            terminate(refTaskTag);
        } else if (static_cast<int32_t>(refCmdSN - pdu.cmdSN()) >= 0) {
            // Not received yet and not older than this request.
            result = kTaskDoesNotExist;
        }
        // Otherwise the task already completed: FUNCTION COMPLETE.
        break;
    case 2:  // ABORT TASK SET
    case 3:  // CLEAR TASK SET
    case 5:  // LOGICAL UNIT RESET
        name = function == 2 ? "ABORT TASK SET" : function == 3 ? "CLEAR TASK SET" : "LOGICAL UNIT RESET";
        if (!lunExists) { result = kLunDoesNotExist; break; }
        terminateWhere([lun](const PendingWrite& pw) { return pw.lun == lun; });
        break;
    case 4:  // CLEAR ACA (no ACA is ever established)
        name = "CLEAR ACA";
        if (!lunExists) result = kLunDoesNotExist;
        break;
    case 6:  // TARGET WARM RESET
    case 7:  // TARGET COLD RESET
        name = function == 6 ? "TARGET WARM RESET" : "TARGET COLD RESET";
        terminateWhere([](const PendingWrite&) { return true; });
        dropConnection = function == 7;
        break;
    case 8:  // TASK REASSIGN (needs ErrorRecoveryLevel 2)
        name = "TASK REASSIGN";
        result = kReassignNotSupported;
        break;
    default:
        result = kFunctionNotSupported;
        break;
    }
    {
        char buf[160];
        snprintf(buf, sizeof(buf), "Task management %s (%u) LUN=%llu RTT=0x%08x -> response %u",
                 name, function, (unsigned long long)lun, refTaskTag, result);
        log("TMF", buf);
    }

    IscsiPdu response = IscsiPdu::createTaskManagementResponse();
    response.setFlags(0x80);
    response.setResponse(result);
    response.setInitiatorTaskTag(pdu.initiatorTaskTag());
    response.setStatSN(nextStatSN());
    response.setExpCmdSN(m_expCmdSN);
    response.setMaxCmdSN(m_maxCmdSN);

    if (m_sendCallback) {
        m_sendCallback(serializePduForWire(response));
    }
    // A cold reset ends every connection (RFC 7143 §11.5.1).
    if (dropConnection) requestDisconnect();
}

void IscsiTargetSession::handleTextRequest(const IscsiPdu& pdu) {
    // Log text request header (matching Qt)
    {
        char buf[256];
        snprintf(buf, sizeof(buf),
            "Text-Request recv: F=%d ITT=0x%08x TTT=0x%08x CmdSN=%u dlength=%u",
            (pdu.flags() & 0x80) ? 1 : 0,
            pdu.initiatorTaskTag(), pdu.targetTransferTag(),
            pdu.cmdSN(), pdu.dataSegmentLength());
        IscsiLogger::instance()->info("Text", buf);
    }

    ByteArray responseData;

    ByteArray reqData = pdu.dataSegment();
    std::map<std::string, std::string> reqParams;

    size_t pos = 0;
    while (pos < reqData.size()) {
        auto nullPos = std::find(reqData.begin() + pos, reqData.end(), '\0');
        if (nullPos == reqData.end()) break;

        std::string param(reqData.begin() + pos, nullPos);
        size_t eqPos = param.find('=');
        if (eqPos != std::string::npos) {
            std::string key = param.substr(0, eqPos);
            std::string value = param.substr(eqPos + 1);
            reqParams[key] = value;
            IscsiLogger::instance()->info("Text", "  > " + param);
        }
        pos = (nullPos - reqData.begin()) + 1;
    }

    if (reqParams.find("SendTargets") != reqParams.end()) {
        IscsiLogger::instance()->info("Text", "SendTargets=" + reqParams["SendTargets"] + " — building target list");
        for (const auto& name : m_availableTargetNames) {
            std::string entry = "TargetName=" + name;
            responseData.insert(responseData.end(), entry.begin(), entry.end());
            responseData.push_back('\0');

            std::string listenAddr = m_localAddress.empty() || m_localAddress == "0.0.0.0" ?
                                    m_peerAddress : m_localAddress;
            std::string addrEntry = "TargetAddress=" + listenAddr + ":" + std::to_string(m_portalPort) + ",1";
            responseData.insert(responseData.end(), addrEntry.begin(), addrEntry.end());
            responseData.push_back('\0');
        }
    } else {
        responseData = reqData;
    }

    IscsiPdu response = IscsiPdu::createTextResponse();
    response.setFlags(0x80);
    response.setInitiatorTaskTag(pdu.initiatorTaskTag());
    response.setTargetTransferTag(0xFFFFFFFF);
    response.setStatSN(nextStatSN());
    response.setExpCmdSN(m_expCmdSN);
    response.setMaxCmdSN(m_maxCmdSN);
    response.setDataSegment(responseData);

    // Log text response (matching Qt)
    {
        char buf[256];
        snprintf(buf, sizeof(buf),
            "Text-Response send: F=1 ITT=0x%08x TTT=0xffffffff StatSN=%u dlength=%u",
            pdu.initiatorTaskTag(), response.statSN(), static_cast<uint32_t>(responseData.size()));
        IscsiLogger::instance()->info("Text", buf);
        // Log response key=value pairs
        size_t p = 0;
        while (p < responseData.size()) {
            size_t n = std::find(responseData.begin() + p, responseData.end(), '\0') - responseData.begin();
            if (n >= responseData.size()) break;
            std::string kv(responseData.begin() + p, responseData.begin() + n);
            if (!kv.empty()) {
                IscsiLogger::instance()->info("Text", "  < " + kv);
            }
            p = n + 1;
        }
    }

    if (m_sendCallback) {
        m_sendCallback(serializePduForWire(response));
    }
}

void IscsiTargetSession::asyncWriteBlocks(uint32_t itt, uint64_t lun, uint64_t lba, ByteArray data, uint32_t totalBytes) {
    if (!m_lunManager) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x03, 0x11, 0x00));
        return;
    }

    bool ok = m_lunManager->writeBlocks(lun, lba, data);
    if (ok) {
        m_bytesWritten.fetch_add(totalBytes, std::memory_order_relaxed);
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::Good), 0);
    } else {
        log("SCSI", "Write failed LUN=" + std::to_string(lun) + " LBA=" + std::to_string(lba));
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x03, 0x11, 0x00));
    }
}

void IscsiTargetSession::sendScsiResponse(uint32_t initiatorTaskTag, uint8_t status, uint8_t response,
                                         const ByteArray& senseData)
{
    IscsiPdu responsePdu = IscsiPdu::createScsiResponse();
    responsePdu.setFlags(0x80);
    responsePdu.setInitiatorTaskTag(initiatorTaskTag);
    responsePdu.setStatSN(nextStatSN());
    responsePdu.setExpCmdSN(m_expCmdSN);
    responsePdu.setMaxCmdSN(m_maxCmdSN);
    responsePdu.setScsiStatus(status);
    responsePdu.setResponse(response);

    // Residual: what the initiator expected minus what moved.  Reads that
    // end here moved no data; a write moved what it took.
    {
        CommandTransfer ct;
        bool known = false;
        {
            std::lock_guard<std::mutex> lock(m_commandTransfersMutex);
            auto it = m_commandTransfers.find(initiatorTaskTag);
            if (it != m_commandTransfers.end()) {
                ct = it->second;
                known = true;
                m_commandTransfers.erase(it);
            }
        }
        if (known && ct.edtl > ct.transferred) {
            responsePdu.setFlags(0x80 | 0x02);              // F | U (underflow)
            responsePdu.setFieldAt(24, ct.edtl - ct.transferred);
        }
    }

    ByteArray responseData;
    if (!senseData.empty()) {
        uint16_t senseLen = static_cast<uint16_t>(senseData.size());
        responseData.resize(2 + senseData.size());
        responseData[0] = static_cast<uint8_t>((senseLen >> 8) & 0xFF);
        responseData[1] = static_cast<uint8_t>(senseLen & 0xFF);
        std::memcpy(responseData.data() + 2, senseData.data(), senseData.size());
    }

    responsePdu.setDataSegment(responseData);

    if (m_sendCallback) {
        m_sendCallback(serializePduForWire(responsePdu));
    }
    completeTrackedScsiCommand();
}

void IscsiTargetSession::sendDataIn(uint32_t initiatorTaskTag, const ByteArray& data,
                                    bool statusFlag, uint8_t status)
{
    if (m_connectionLost.load()) {
        if (statusFlag) {
            completeTrackedScsiCommand();
        }
        return;
    }

    // Never send more than the initiator expects; report the difference.
    uint32_t residual = 0;
    uint8_t residualFlag = 0;
    uint32_t totalData = static_cast<uint32_t>(data.size());
    if (statusFlag) {
        CommandTransfer ct;
        bool known = false;
        {
            std::lock_guard<std::mutex> lock(m_commandTransfersMutex);
            auto it = m_commandTransfers.find(initiatorTaskTag);
            if (it != m_commandTransfers.end()) {
                ct = it->second;
                known = true;
            }
        }
        if (known) {
            if (totalData > ct.edtl) {
                residual = totalData - ct.edtl;
                residualFlag = 0x04;                        // O (overflow)
                totalData = ct.edtl;
            } else if (totalData < ct.edtl) {
                residual = ct.edtl - totalData;
                residualFlag = 0x02;                        // U (underflow)
            }
        }
        if (totalData == 0) {
            // No Data-In to carry the status: send it in a SCSI Response.
            sendScsiResponse(initiatorTaskTag, status, 0, ByteArray());
            return;
        }
        std::lock_guard<std::mutex> lock(m_commandTransfersMutex);
        m_commandTransfers.erase(initiatorTaskTag);
    }
    const bool hdrDigest = m_activeHeaderDigest;
    const bool dataDigest = m_activeDataDigest;
    const uint32_t hdrDigestLen = hdrDigest ? 4 : 0;

    auto writeBE32 = [](uint8_t* dst, uint32_t value) {
        dst[0] = static_cast<uint8_t>((value >> 24) & 0xFF);
        dst[1] = static_cast<uint8_t>((value >> 16) & 0xFF);
        dst[2] = static_cast<uint8_t>((value >> 8) & 0xFF);
        dst[3] = static_cast<uint8_t>(value & 0xFF);
    };

    auto appendLE32 = [](ByteArray& buffer, uint32_t value) {
        buffer.push_back(static_cast<uint8_t>(value & 0xFF));
        buffer.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
        buffer.push_back(static_cast<uint8_t>((value >> 16) & 0xFF));
        buffer.push_back(static_cast<uint8_t>((value >> 24) & 0xFF));
    };

    uint32_t wireSize = 0;
    {
        uint32_t remaining = totalData;
        while (remaining > 0) {
            const uint32_t chunk = std::min(m_maxRecvDataSegmentLength, remaining);
            const uint32_t paddedChunk = (chunk + 3U) & ~3U;
            const uint32_t dataDigestLen = (dataDigest && paddedChunk > 0) ? 4U : 0U;
            wireSize += ISCSI_BHS_SIZE + hdrDigestLen + paddedChunk + dataDigestLen;
            remaining -= chunk;
        }
    }

    ByteArray wireData;
    wireData.reserve(wireSize);

    uint32_t offset = 0;
    uint32_t dataSN = 0;

    while (offset < totalData && !m_connectionLost.load()) {
        const uint32_t chunkSize = std::min(m_maxRecvDataSegmentLength, totalData - offset);
        const bool isFinal = (offset + chunkSize >= totalData);
        const uint32_t paddedChunkSize = (chunkSize + 3U) & ~3U;

        IscsiBHS bhs;
        std::memset(&bhs, 0, sizeof(bhs));
        bhs.opcode = static_cast<uint8_t>(IscsiOpcode::DATA_IN);

        uint8_t flags = 0;
        if (isFinal) {
            flags |= 0x80; // F bit
            if (statusFlag) {
                flags |= 0x01 | residualFlag; // S bit, O/U
            }
        }
        bhs.flags = flags;

        bhs.dataSegmentLength[0] = static_cast<uint8_t>((chunkSize >> 16) & 0xFF);
        bhs.dataSegmentLength[1] = static_cast<uint8_t>((chunkSize >> 8) & 0xFF);
        bhs.dataSegmentLength[2] = static_cast<uint8_t>(chunkSize & 0xFF);

        writeBE32(reinterpret_cast<uint8_t*>(&bhs.initiatorTaskTag), initiatorTaskTag);
        writeBE32(bhs.opcodeSpecific + 0, 0xFFFFFFFFU); // TTT
        writeBE32(bhs.opcodeSpecific + 4, isFinal ? nextStatSN() : m_statSN);
        writeBE32(bhs.opcodeSpecific + 8, m_expCmdSN);
        writeBE32(bhs.opcodeSpecific + 12, m_maxCmdSN);
        writeBE32(bhs.opcodeSpecific + 16, dataSN++);
        writeBE32(bhs.opcodeSpecific + 20, offset);
        if (isFinal && statusFlag && residualFlag) {
            writeBE32(bhs.opcodeSpecific + 24, residual);   // Residual Count
        }

        if (isFinal && statusFlag) {
            reinterpret_cast<uint8_t*>(&bhs.reserved_or_specific)[1] = status;
        }

        const uint8_t* bhsPtr = reinterpret_cast<const uint8_t*>(&bhs);
        wireData.insert(wireData.end(), bhsPtr, bhsPtr + ISCSI_BHS_SIZE);

        if (hdrDigest) {
            const uint32_t crc = IscsiPdu::computeCRC32C(bhsPtr, ISCSI_BHS_SIZE);
            appendLE32(wireData, crc);
        }

        wireData.insert(wireData.end(), data.begin() + offset, data.begin() + offset + chunkSize);
        const uint32_t padding = paddedChunkSize - chunkSize;
        for (uint32_t i = 0; i < padding; ++i) {
            wireData.push_back(0);
        }

        if (dataDigest && paddedChunkSize > 0) {
            const uint8_t* paddedDataPtr = wireData.data() + (wireData.size() - paddedChunkSize);
            const uint32_t dataCrc = IscsiPdu::computeCRC32C(paddedDataPtr, paddedChunkSize);
            appendLE32(wireData, dataCrc);
        }

        offset += chunkSize;
    }

    if (!wireData.empty() && m_sendCallback) {
        m_sendCallback(wireData);
    }
    if (statusFlag) {
        completeTrackedScsiCommand();
    }
}

void IscsiTargetSession::sendR2T(uint32_t initiatorTaskTag, uint32_t targetTransferTag,
                               uint32_t r2tSN, uint32_t bufferOffset, uint32_t desiredLength)
{
    IscsiPdu pdu = IscsiPdu::createR2T();
    pdu.setFlags(0x80);
    pdu.setInitiatorTaskTag(initiatorTaskTag);
    pdu.setTargetTransferTag(targetTransferTag);
    pdu.setStatSN(m_statSN);
    pdu.setExpCmdSN(m_expCmdSN);
    pdu.setMaxCmdSN(m_maxCmdSN);
    pdu.setDataSN(r2tSN);
    pdu.setBufferOffset(bufferOffset);
    pdu.setFieldAt(24, desiredLength);

    if (m_sendCallback) {
        m_sendCallback(serializePduForWire(pdu));
    }
}

ByteArray IscsiTargetSession::buildSenseData(uint8_t senseKey, uint8_t asc, uint8_t ascq) {
    ByteArray senseData(18, 0);
    senseData[0] = 0x70; // Fixed format
    senseData[2] = senseKey;
    senseData[7] = 10;   // Additional sense length
    senseData[12] = asc;
    senseData[13] = ascq;
    return senseData;
}

ByteArray IscsiTargetSession::serializePduForWire(const IscsiPdu& pdu) const {
    ByteArray serialized = pdu.serialize();
    if (!m_activeHeaderDigest && !m_activeDataDigest) {
        return serialized;
    }
    if (serialized.size() < ISCSI_BHS_SIZE) {
        return serialized;
    }

    const bool headerDigestEnabled = m_activeHeaderDigest;
    const bool dataDigestEnabled = m_activeDataDigest;
    const size_t dataAndPadLen = serialized.size() - ISCSI_BHS_SIZE;
    const size_t headerDigestLen = headerDigestEnabled ? 4 : 0;
    const size_t dataDigestLen = (dataDigestEnabled && dataAndPadLen > 0) ? 4 : 0;

    ByteArray wireData;
    wireData.reserve(ISCSI_BHS_SIZE + headerDigestLen + dataAndPadLen + dataDigestLen);

    const uint8_t* bhsPtr = serialized.data();
    wireData.insert(wireData.end(), bhsPtr, bhsPtr + ISCSI_BHS_SIZE);

    if (headerDigestEnabled) {
        const uint32_t hdrCrc = IscsiPdu::computeCRC32C(bhsPtr, ISCSI_BHS_SIZE);
        wireData.push_back(static_cast<uint8_t>(hdrCrc & 0xFF));
        wireData.push_back(static_cast<uint8_t>((hdrCrc >> 8) & 0xFF));
        wireData.push_back(static_cast<uint8_t>((hdrCrc >> 16) & 0xFF));
        wireData.push_back(static_cast<uint8_t>((hdrCrc >> 24) & 0xFF));
    }

    if (dataAndPadLen > 0) {
        const uint8_t* dataPtr = serialized.data() + ISCSI_BHS_SIZE;
        wireData.insert(wireData.end(), dataPtr, dataPtr + dataAndPadLen);
        if (dataDigestEnabled) {
            const uint32_t dataCrc = IscsiPdu::computeCRC32C(dataPtr, dataAndPadLen);
            wireData.push_back(static_cast<uint8_t>(dataCrc & 0xFF));
            wireData.push_back(static_cast<uint8_t>((dataCrc >> 8) & 0xFF));
            wireData.push_back(static_cast<uint8_t>((dataCrc >> 16) & 0xFF));
            wireData.push_back(static_cast<uint8_t>((dataCrc >> 24) & 0xFF));
        }
    }

    return wireData;
}

// ─── MMC CD-ROM commands ──────────────────────────────────────────────

void IscsiTargetSession::processScsiReadToc(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    uint32_t itt = pdu.initiatorTaskTag();

    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }

    ByteArray response(20, 0);
    response[0] = 0x00;
    response[1] = 0x12;
    response[2] = 0x01;
    response[3] = 0x01;
    response[4] = 0x00;
    response[5] = 0x14;
    response[6] = 0x01;
    response[7] = 0x00;
    response[8] = 0x00;
    response[9] = 0x00;
    response[10] = 0x00;
    response[11] = 0x00;
    response[12] = 0x00;
    response[13] = 0x14;
    response[14] = 0xAA;

    uint64_t totalBlocks = m_lunManager->blockCount(lun);
    uint32_t lastSector = static_cast<uint32_t>(totalBlocks > 0 ? totalBlocks - 1 : 0);
    response[16] = static_cast<uint8_t>((lastSector + 1) >> 24);
    response[17] = static_cast<uint8_t>((lastSector + 1) >> 16);
    response[18] = static_cast<uint8_t>((lastSector + 1) >> 8);
    response[19] = static_cast<uint8_t>((lastSector + 1) & 0xFF);

    sendDataIn(itt, response, true, static_cast<uint8_t>(ScsiStatus::Good));
}

void IscsiTargetSession::processScsiGetConfiguration(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    uint32_t itt = pdu.initiatorTaskTag();
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }

    ByteArray response(28, 0);
    response[6] = 0x00;
    response[7] = 0x08;

    sendDataIn(itt, response, true, static_cast<uint8_t>(ScsiStatus::Good));
}

void IscsiTargetSession::processScsiGetEventStatusNotification(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    uint32_t itt = pdu.initiatorTaskTag();
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }

    ByteArray response(4, 0);
    response[0] = 0x00;
    response[1] = 0x02;
    response[2] = 0x80; // NEA=1

    sendDataIn(itt, response, true, static_cast<uint8_t>(ScsiStatus::Good));
}

void IscsiTargetSession::processScsiReadDiscInformation(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    uint32_t itt = pdu.initiatorTaskTag();
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }

    ByteArray response(34, 0);
    response[0] = 0x00;
    response[1] = 0x20;
    response[2] = 0x0E;
    response[3] = 0x01;
    response[4] = 0x01;
    response[5] = 0x01;
    response[6] = 0x01;

    sendDataIn(itt, response, true, static_cast<uint8_t>(ScsiStatus::Good));
}

void IscsiTargetSession::processScsiPreventAllowMediumRemoval(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    uint8_t prevent = static_cast<uint8_t>(cdb[4]) & 0x03;  // bits 1:0 per SPC-4
    uint32_t itt = pdu.initiatorTaskTag();

    IscsiLogger::instance()->info("SCSI", "PREVENT ALLOW MEDIUM REMOVAL prevent=" + std::to_string(prevent) + " LUN=" + std::to_string(lun));

    // Check UNIT ATTENTION first (highest priority per SPC-4)
    detectLunChanges(lun);
    if (checkAndConsumeUnitAttention(pdu, lun)) return;

    // LUN must exist
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x02, 0x3A, 0x00));  // NOT READY, MEDIUM NOT PRESENT
        return;
    }

    // Per SPC-4: prevent=0 → allow removal, prevent=1 → prevent removal
    // prevent=2/3 are for persistent prevent (we treat same as 1)
    if (prevent == 0) {
        m_mediumRemovalPrevented[lun] = false;
        IscsiLogger::instance()->info("SCSI", "Medium removal ALLOWED for LUN=" + std::to_string(lun));
    } else {
        m_mediumRemovalPrevented[lun] = true;
        IscsiLogger::instance()->info("SCSI", "Medium removal PREVENTED for LUN=" + std::to_string(lun));
    }

    sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::Good), 0);
}

void IscsiTargetSession::processScsiReadTrackInformation(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    uint32_t itt = pdu.initiatorTaskTag();
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }

    uint64_t totalBlocks = m_lunManager->blockCount(lun);
    ByteArray response(36, 0);
    response[0] = 0x00;
    response[1] = 0x22;
    response[2] = 0x01;
    response[3] = 0x01;
    response[5] = 0x04;
    response[6] = 0x01;

    response[24] = static_cast<uint8_t>((totalBlocks >> 24) & 0xFF);
    response[25] = static_cast<uint8_t>((totalBlocks >> 16) & 0xFF);
    response[26] = static_cast<uint8_t>((totalBlocks >> 8) & 0xFF);
    response[27] = static_cast<uint8_t>(totalBlocks & 0xFF);

    uint32_t lastLBA = (totalBlocks > 0) ? static_cast<uint32_t>(totalBlocks - 1) : 0;
    response[28] = static_cast<uint8_t>((lastLBA >> 24) & 0xFF);
    response[29] = static_cast<uint8_t>((lastLBA >> 16) & 0xFF);
    response[30] = static_cast<uint8_t>((lastLBA >> 8) & 0xFF);
    response[31] = static_cast<uint8_t>(lastLBA & 0xFF);

    sendDataIn(itt, response, true, static_cast<uint8_t>(ScsiStatus::Good));
}

// ─── SSC Tape commands ────────────────────────────────────────────────

void IscsiTargetSession::processScsiRewind(const IscsiPdu& pdu, uint64_t lun) {
    uint32_t itt = pdu.initiatorTaskTag();
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }
    sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::Good), 0);
}

void IscsiTargetSession::processScsiReadBlockLimits(const IscsiPdu& pdu, uint64_t lun) {
    uint32_t itt = pdu.initiatorTaskTag();
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }

    uint32_t blkSize = m_lunManager->blockSize(lun);
    ByteArray response(6, 0);
    response[0] = 0x00;
    response[1] = static_cast<uint8_t>((blkSize >> 16) & 0xFF);
    response[2] = static_cast<uint8_t>((blkSize >> 8) & 0xFF);
    response[3] = static_cast<uint8_t>(blkSize & 0xFF);
    response[4] = static_cast<uint8_t>((blkSize >> 8) & 0xFF);
    response[5] = static_cast<uint8_t>(blkSize & 0xFF);

    sendDataIn(itt, response, true, static_cast<uint8_t>(ScsiStatus::Good));
}

void IscsiTargetSession::processScsiWriteFilemarks(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    uint32_t itt = pdu.initiatorTaskTag();
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }
    sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::Good), 0);
}

void IscsiTargetSession::processScsiSpace(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    uint32_t itt = pdu.initiatorTaskTag();
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }
    sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::Good), 0);
}

void IscsiTargetSession::processScsiErase(const IscsiPdu& pdu, uint64_t lun) {
    uint32_t itt = pdu.initiatorTaskTag();
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }
    sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::Good), 0);
}

void IscsiTargetSession::processScsiLoadUnload(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    uint32_t itt = pdu.initiatorTaskTag();
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }
    sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::Good), 0);
}

void IscsiTargetSession::processScsiLocate(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    uint32_t itt = pdu.initiatorTaskTag();
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }
    sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::Good), 0);
}

void IscsiTargetSession::processScsiReadPosition(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    uint32_t itt = pdu.initiatorTaskTag();
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }

    ByteArray response(20, 0);
    response[0] = 0x80; // BOP
    sendDataIn(itt, response, true, static_cast<uint8_t>(ScsiStatus::Good));
}

void IscsiTargetSession::processScsiReportDensitySupport(const IscsiPdu& pdu, const ByteArray& cdb, uint64_t lun) {
    uint32_t itt = pdu.initiatorTaskTag();
    if (!m_lunManager || !m_lunManager->lunExists(lun)) {
        sendScsiResponse(itt, static_cast<uint8_t>(ScsiStatus::CheckCondition), 0,
                        buildSenseData(0x05, 0x25, 0x00));
        return;
    }

    ByteArray response(56, 0);
    response[0] = 0x00;
    response[1] = 0x34; // 52 bytes

    sendDataIn(itt, response, true, static_cast<uint8_t>(ScsiStatus::Good));
}
