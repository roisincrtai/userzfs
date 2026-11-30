#pragma once

#include "../iscsi/iscsi_types.h"
#include <cstdint>
#include <string>
#include <vector>

// SCSI status codes
enum class ScsiStatus : uint8_t {
    Good = 0x00,
    CheckCondition = 0x02,
    ConditionMet = 0x04,
    Busy = 0x08,
    ReservationConflict = 0x18,
    TaskSetFull = 0x28,
    ACAActive = 0x30,
    TaskAborted = 0x40
};

// SCSI operation codes
enum class ScsiOpcode : uint8_t {
    TestUnitReady = 0x00,
    Inquiry = 0x12,
    ReadCapacity10 = 0x25,
    ReadCapacity16 = 0x9E,
    Read6 = 0x08,
    Read10 = 0x28,
    Read16 = 0x88,
    Write6 = 0x0A,
    Write10 = 0x2A,
    Write16 = 0x8A,
    ModeSense6 = 0x1A,
    ModeSense10 = 0x5A,
    ReportLuns = 0xA0,
    Synchronize10 = 0x35,
    SynchronizeCache16 = 0x91,
    RequestSense = 0x03,
    StartStopUnit = 0x1B,
    Reserve = 0x16,
    Release = 0x17,
    Verify10 = 0x2F,
    Verify16 = 0x8F,
    WriteVerify10 = 0x2E,
    MaintenanceIn = 0xA3,
    ModeSelect6 = 0x15,
    ModeSelect10 = 0x55,
    WriteSame10 = 0x41,
    WriteSame16 = 0x93,
    Unmap = 0x42,
    Prefetch10 = 0x34,
    Prefetch16 = 0x90,
    // 12-byte variants
    Read12 = 0xA8,
    Write12 = 0xAA,
    Verify12 = 0xAF,
    WriteVerify12 = 0xAE,
    WriteVerify16 = 0x8E,
    // Additional SPC/SBC
    FormatUnit = 0x04,
    ReadDefectData10 = 0x37,
    LogSelect = 0x4C,
    LogSense = 0x4D,
    PersistentReserveIn = 0x5E,
    PersistentReserveOut = 0x5F,
    ExtendedCopy = 0x83,
    CompareAndWrite = 0x89,
    MaintenanceOut = 0xA4,
    Reserve10 = 0x56,
    Release10 = 0x57,
    SendDiagnostic = 0x1D,
    ReceiveDiagnostic = 0x1C
};

struct InquiryData {
    uint8_t peripheralDeviceType;
    uint8_t peripheralQualifier;
    bool removable;
    uint8_t version;
    std::string vendorIdentification;
    std::string productIdentification;
    std::string productRevision;
    std::string serialNumber;
};

struct CapacityData {
    uint64_t totalBlocks;
    uint32_t blockSize;
    uint64_t totalBytes() const { return totalBlocks * blockSize; }
    double totalGB() const { return totalBytes() / (1024.0 * 1024.0 * 1024.0); }
};

class ScsiCommand {
public:
    // CDB builders
    static ByteArray testUnitReady();
    static ByteArray inquiry(uint16_t allocationLength = 96);
    static ByteArray readCapacity10();
    static ByteArray readCapacity16(uint32_t allocationLength = 32);
    static ByteArray read10(uint32_t lba, uint16_t transferLength, uint32_t blockSize = 512);
    static ByteArray read16(uint64_t lba, uint32_t transferLength, uint32_t blockSize = 512);
    static ByteArray write10(uint32_t lba, uint16_t transferLength, uint32_t blockSize = 512);
    static ByteArray write16(uint64_t lba, uint32_t transferLength, uint32_t blockSize = 512);
    static ByteArray modeSense6(uint8_t pageCode, uint8_t allocationLength = 252);
    static ByteArray modeSense10(uint8_t pageCode, uint16_t allocationLength = 512);
    static ByteArray reportLuns(uint32_t allocationLength = 256);
    static ByteArray synchronizeCache10(uint32_t lba = 0, uint16_t numberOfBlocks = 0);
    static ByteArray requestSense(uint8_t allocationLength = 252);

    // Response parsers
    static InquiryData parseInquiryData(const ByteArray& data);
    static CapacityData parseReadCapacity10(const ByteArray& data);
    static CapacityData parseReadCapacity16(const ByteArray& data);
    static std::vector<uint64_t> parseReportLuns(const ByteArray& data);
    static std::string parseSenseData(const ByteArray& senseData);
};
