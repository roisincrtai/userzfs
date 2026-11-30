#pragma once

#include "iscsi_types.h"
#include <cstdint>
#include <cstring>
#include <string>
#include <map>
#include <vector>
#include <algorithm>

// ============================================================================
// Basic Header Segment (BHS) - 48 bytes
// ============================================================================

struct IscsiBHS {
    uint8_t opcode;                      // Byte 0: includes immediate bit (bit 6)
    uint8_t flags;                       // Byte 1: opcode-specific flags
    uint16_t reserved_or_specific;       // Bytes 2-3: opcode-specific
    uint8_t totalAHSLength;              // Byte 4
    uint8_t dataSegmentLength[3];        // Bytes 5-7: 3-byte big-endian length
    uint8_t lun[8];                      // Bytes 8-15: LUN or reserved
    uint32_t initiatorTaskTag;           // Bytes 16-19: unique identifier
    uint8_t opcodeSpecific[28];          // Bytes 20-47: opcode-specific fields

    IscsiBHS() {
        memset(this, 0, sizeof(IscsiBHS));
    }
};

// ============================================================================
// IscsiPdu Class - PDU Builder and Parser
// ============================================================================

class IscsiPdu {
public:
    IscsiPdu();
    explicit IscsiPdu(IscsiOpcode opcode);

    // BHS Access
    IscsiOpcode opcode() const;
    void setOpcode(IscsiOpcode op);
    bool isImmediate() const;
    void setImmediate(bool imm);
    uint8_t flags() const;
    void setFlags(uint8_t f);
    uint32_t dataSegmentLength() const;
    void setDataSegmentLength(uint32_t len);
    const uint8_t* lun() const;
    void setLun(uint64_t lun);
    uint32_t initiatorTaskTag() const;
    void setInitiatorTaskTag(uint32_t tag);

    // Opcode-Specific Field Access (offsets within opcodeSpecific[28])
    uint32_t getFieldAt(int offset) const;
    void setFieldAt(int offset, uint32_t value);
    uint16_t getField16At(int offset) const;
    void setField16At(int offset, uint16_t value);
    uint8_t getField8At(int offset) const;
    void setField8At(int offset, uint8_t value);

    // Named Accessors for Common Fields
    uint32_t cmdSN() const;
    void setCmdSN(uint32_t sn);
    uint32_t expStatSN() const;
    void setExpStatSN(uint32_t sn);
    uint32_t statSN() const;
    void setStatSN(uint32_t sn);
    uint32_t expCmdSN() const;
    void setExpCmdSN(uint32_t sn);
    uint32_t maxCmdSN() const;
    void setMaxCmdSN(uint32_t sn);
    uint32_t targetTransferTag() const;
    void setTargetTransferTag(uint32_t tag);
    uint32_t dataSN() const;
    void setDataSN(uint32_t sn);
    uint32_t bufferOffset() const;
    void setBufferOffset(uint32_t offset);
    uint32_t expectedDataTransferLength() const;
    void setExpectedDataTransferLength(uint32_t len);

    // Login-specific accessors
    uint8_t versionMax() const;
    uint8_t versionMin() const;
    void setVersionMax(uint8_t v);
    void setVersionMin(uint8_t v);
    void setVersionActive(uint8_t v);
    uint8_t currentStage() const;
    uint8_t nextStage() const;
    void setCurrentStage(uint8_t stage);
    void setNextStage(uint8_t stage);
    bool transitBit() const;
    void setTransitBit(bool t);
    uint8_t statusClass() const;
    uint8_t statusDetail() const;
    void setStatusClass(uint8_t cls);
    void setStatusDetail(uint8_t detail);
    uint16_t tsih() const;
    void setTSIH(uint16_t tsih);
    void setISID(const ByteArray& isid);
    ByteArray getISID() const;
    void setCID(uint16_t cid);

    // SCSI command accessors
    void setCommandData(const ByteArray& cdb);
    ByteArray getCommandData() const;
    void setReadBit(bool read);
    void setWriteBit(bool write);
    bool getReadBit() const;
    bool getWriteBit() const;
    void setFinalBit(bool f);
    bool getFinalBit() const;
    bool getStatusBit() const;
    uint8_t getScsiStatus() const;
    void setScsiStatus(uint8_t status);
    uint8_t getResponse() const;
    void setResponse(uint8_t resp);
    bool hasSenseData() const;
    ByteArray getSenseData() const;
    void setSenseData(const ByteArray& sense);
    uint32_t getTaskTag() const;
    void setTaskTag(uint32_t tag);

    // Task management accessors
    void setTaskManagementFunction(uint8_t func);
    uint8_t getTaskManagementFunction() const;
    void setReferencedTaskTag(uint32_t tag);
    uint32_t getReferencedTaskTag() const;

    // NOP/Logout
    uint8_t getReason() const;
    void setReason(uint8_t reason);

    // Async
    uint8_t getAsyncEvent() const;

    // Data Segment Access
    ByteArray dataSegment() const;
    void setDataSegment(const ByteArray& data);

    /*
     * RULE 1 zero-copy data-segment source.
     *
     * Replaces setDataSegment for outgoing PDUs whose payload lives
     * in the framework-provided IOMD mapping (Data-Out, immediate
     * data on SCSI Command).  The PDU stores a non-owning pointer +
     * length; the connection's sendPdu pulls bytes directly from
     * sourcePtr when serialising the wire frame instead of from
     * an internal ByteArray.
     *
     * Caller MUST ensure sourcePtr stays valid for the duration of
     * the send.  In practice the pointer is the bridge's
     * slotReadPtr(taskTag) — stable from postTask emplace through
     * completeTaskFromApp erase, which spans the entire WRITE
     * lifecycle.
     *
     * setDataSegmentSource also updates the BHS data-segment-length
     * field so the wire framing is correct.
     */
    void setDataSegmentSource(const uint8_t* sourcePtr, uint32_t sourceLen);
    const uint8_t* dataSegmentSourcePtr() const { return m_dataSegmentSourcePtr; }
    uint32_t dataSegmentSourceLen() const { return m_dataSegmentSourceLen; }
    bool hasZeroCopyDataSegment() const { return m_dataSegmentSourcePtr != nullptr; }

    // Additional Header Segment (AHS) access.
    //
    // RFC 7143 § 11.2.2 allows a PDU to carry zero or more AHSes immediately
    // after the BHS and before the data segment.  TotalAHSLength (BHS byte 4)
    // is the number of 4-byte words that make up the combined AHS region.
    //
    // This initiator never emits AHSes (we only use the 48-byte BHS), but we
    // MUST be able to parse frames that carry them on the wire — otherwise a
    // compliant target that optionally tacks on an AHS (e.g. Extended CDB or
    // Expected Bidirectional Read Data Length on bidi commands) would desync
    // our read loop and all subsequent PDUs would be mis-framed.
    //
    // ahsData() returns the raw AHS region as it appeared on the wire
    // (4*totalAHSLength bytes).  Higher layers are free to ignore it; the
    // important thing is that the bytes are consumed from the stream so the
    // data-segment boundary is correct.
    const ByteArray& ahsData() const { return m_ahsData; }
    void setAhsData(const ByteArray& ahs) { m_ahsData = ahs; }
    uint8_t totalAHSLength() const { return m_bhs.totalAHSLength; }

    // Text Parameters (for login/text PDUs)
    std::map<std::string, std::string> textParameters() const;
    void setTextParameters(const std::map<std::string, std::string>& params);
    std::string getTextParameter(const std::string& key) const;
    void setTextParameter(const std::string& key, const std::string& value);

    // Serialization
    ByteArray serialize() const;
    static IscsiPdu deserialize(const ByteArray& data);
    static IscsiPdu deserializeBHS(const ByteArray& bhsData);
    // Parse a PDU from the raw wire stream.  Accepts an optional AHS region
    // (ahsPtr / ahsLen bytes, which MUST equal 4 * bhs.totalAHSLength).  The
    // AHS region is stored verbatim in m_ahsData; higher layers may inspect
    // it but are not required to.  Pass nullptr/0 when no AHS is present.
    static IscsiPdu deserializeFromRaw(const uint8_t* bhsPtr,
                                        const uint8_t* ahsPtr, uint32_t ahsLen,
                                        const uint8_t* dataPtr, uint32_t dataLen);
    // Legacy overload (no AHS).  Retained for callers that don't yet know
    // how to read the AHS region; equivalent to the 5-arg form with
    // ahsPtr=nullptr / ahsLen=0.
    static IscsiPdu deserializeFromRaw(const uint8_t* bhsPtr, const uint8_t* dataPtr, uint32_t dataLen);

    // Parameterized Factory Methods
    static IscsiPdu createLoginRequest(uint8_t currentStage, uint8_t nextStage,
                                        uint8_t versionMax, uint8_t versionMin,
                                        const ByteArray& isid, uint16_t tsih,
                                        uint16_t cid);
    static IscsiPdu createScsiCommand(const uint8_t* cdb, uint32_t cdbLength,
                                       uint32_t expectedDataLen, bool read, bool write,
                                       uint64_t lun);
    static IscsiPdu createDataOut(uint32_t targetTransferTag, uint32_t dataSN,
                                   uint32_t bufferOffset, const ByteArray& data,
                                   bool finalFlag);
    static IscsiPdu createLogoutRequest(uint8_t reasonCode);
    static IscsiPdu createNopOut(uint32_t targetTransferTag);
    static IscsiPdu createTaskManagementRequest(TaskManagementFunction func,
                                                 uint32_t referencedTaskTag,
                                                 uint64_t lun);

    // Zero-parameter factory methods
    static IscsiPdu createLoginRequest();
    static IscsiPdu createLoginResponse();
    static IscsiPdu createScsiCommand();
    static IscsiPdu createScsiResponse();
    static IscsiPdu createDataIn();
    static IscsiPdu createDataOut();
    static IscsiPdu createR2T();
    static IscsiPdu createNopOut();
    static IscsiPdu createNopIn();
    static IscsiPdu createLogoutRequest();
    static IscsiPdu createLogoutResponse();
    static IscsiPdu createTextRequest();
    static IscsiPdu createTextResponse();
    static IscsiPdu createTaskManagementRequest();
    static IscsiPdu createTaskManagementResponse();
    static IscsiPdu createReject();

    // CRC32C
    static uint32_t computeCRC32C(const ByteArray& data);
    static uint32_t computeCRC32C(const uint8_t* data, size_t len);
    // CRC32C of `data` followed by `tail` (e.g. a data segment held in a
    // caller's buffer plus its padding), as one contiguous run.
    static uint32_t computeCRC32C(const uint8_t* data, size_t len,
                                  const uint8_t* tail, size_t tailLen);
    static bool validateCRC32C(const ByteArray& data, uint32_t crc);

    // Direct BHS access (for bridge layer)
    const IscsiBHS& bhs() const { return m_bhs; }
    IscsiBHS& bhs() { return m_bhs; }

private:
    IscsiBHS m_bhs;
    ByteArray m_dataSegment;
    ByteArray m_ahsData;

    /* Non-owning data-segment source for outgoing zero-copy PDUs.
     * When non-null, serialise pulls bytes from here instead of
     * m_dataSegment.  See setDataSegmentSource above. */
    const uint8_t* m_dataSegmentSourcePtr = nullptr;
    uint32_t       m_dataSegmentSourceLen = 0;

    void initBHS();
    static uint32_t read3ByteBE(const uint8_t* data);
    static void write3ByteBE(uint8_t* data, uint32_t value);
    static uint32_t readBigEndian32(const uint8_t* data);
    static void writeBigEndian32(uint8_t* data, uint32_t value);
    static uint16_t readBigEndian16(const uint8_t* data);
    static void writeBigEndian16(uint8_t* data, uint16_t value);
    static uint64_t readBigEndian64(const uint8_t* data);
    static void writeBigEndian64(uint8_t* data, uint64_t value);
};
