#include "scsi_command.h"
#include <cstring>
#include <cstdio>

namespace {
    inline void writeUint16BE(ByteArray& data, int offset, uint16_t value) {
        data[offset] = (value >> 8) & 0xFF;
        data[offset + 1] = value & 0xFF;
    }
    inline void writeUint32BE(ByteArray& data, int offset, uint32_t value) {
        data[offset] = (value >> 24) & 0xFF;
        data[offset + 1] = (value >> 16) & 0xFF;
        data[offset + 2] = (value >> 8) & 0xFF;
        data[offset + 3] = value & 0xFF;
    }
    inline void writeUint64BE(ByteArray& data, int offset, uint64_t value) {
        for (int i = 0; i < 8; i++)
            data[offset + i] = (value >> (56 - 8 * i)) & 0xFF;
    }
    inline uint16_t readUint16BE(const ByteArray& data, int offset) {
        return (static_cast<uint16_t>(data[offset]) << 8) | data[offset + 1];
    }
    inline uint32_t readUint32BE(const ByteArray& data, int offset) {
        return (static_cast<uint32_t>(data[offset]) << 24) |
               (static_cast<uint32_t>(data[offset + 1]) << 16) |
               (static_cast<uint32_t>(data[offset + 2]) << 8) |
               static_cast<uint32_t>(data[offset + 3]);
    }
    inline uint64_t readUint64BE(const ByteArray& data, int offset) {
        uint64_t val = 0;
        for (int i = 0; i < 8; i++)
            val |= static_cast<uint64_t>(data[offset + i]) << (56 - 8 * i);
        return val;
    }
    std::string extractString(const ByteArray& data, int offset, int length) {
        if (offset + length > static_cast<int>(data.size())) return "";
        std::string result(reinterpret_cast<const char*>(data.data() + offset), length);
        // Trim trailing spaces
        auto end = result.find_last_not_of(' ');
        return (end == std::string::npos) ? "" : result.substr(0, end + 1);
    }
}

ByteArray ScsiCommand::testUnitReady() {
    ByteArray cdb(6, 0);
    cdb[0] = static_cast<uint8_t>(ScsiOpcode::TestUnitReady);
    return cdb;
}

ByteArray ScsiCommand::inquiry(uint16_t allocationLength) {
    ByteArray cdb(6, 0);
    cdb[0] = static_cast<uint8_t>(ScsiOpcode::Inquiry);
    writeUint16BE(cdb, 3, allocationLength);
    return cdb;
}

ByteArray ScsiCommand::readCapacity10() {
    ByteArray cdb(10, 0);
    cdb[0] = static_cast<uint8_t>(ScsiOpcode::ReadCapacity10);
    return cdb;
}

ByteArray ScsiCommand::readCapacity16(uint32_t allocationLength) {
    ByteArray cdb(16, 0);
    cdb[0] = static_cast<uint8_t>(ScsiOpcode::ReadCapacity16);
    cdb[1] = 0x10;  // Service action: READ CAPACITY(16)
    writeUint32BE(cdb, 10, allocationLength);
    return cdb;
}

ByteArray ScsiCommand::read10(uint32_t lba, uint16_t transferLength, uint32_t /*blockSize*/) {
    ByteArray cdb(10, 0);
    cdb[0] = static_cast<uint8_t>(ScsiOpcode::Read10);
    writeUint32BE(cdb, 2, lba);
    writeUint16BE(cdb, 7, transferLength);
    return cdb;
}

ByteArray ScsiCommand::read16(uint64_t lba, uint32_t transferLength, uint32_t /*blockSize*/) {
    ByteArray cdb(16, 0);
    cdb[0] = static_cast<uint8_t>(ScsiOpcode::Read16);
    writeUint64BE(cdb, 2, lba);
    writeUint32BE(cdb, 10, transferLength);
    return cdb;
}

ByteArray ScsiCommand::write10(uint32_t lba, uint16_t transferLength, uint32_t /*blockSize*/) {
    ByteArray cdb(10, 0);
    cdb[0] = static_cast<uint8_t>(ScsiOpcode::Write10);
    writeUint32BE(cdb, 2, lba);
    writeUint16BE(cdb, 7, transferLength);
    return cdb;
}

ByteArray ScsiCommand::write16(uint64_t lba, uint32_t transferLength, uint32_t /*blockSize*/) {
    ByteArray cdb(16, 0);
    cdb[0] = static_cast<uint8_t>(ScsiOpcode::Write16);
    writeUint64BE(cdb, 2, lba);
    writeUint32BE(cdb, 10, transferLength);
    return cdb;
}

ByteArray ScsiCommand::modeSense6(uint8_t pageCode, uint8_t allocationLength) {
    ByteArray cdb(6, 0);
    cdb[0] = static_cast<uint8_t>(ScsiOpcode::ModeSense6);
    cdb[2] = pageCode;
    cdb[4] = allocationLength;
    return cdb;
}

ByteArray ScsiCommand::modeSense10(uint8_t pageCode, uint16_t allocationLength) {
    ByteArray cdb(10, 0);
    cdb[0] = static_cast<uint8_t>(ScsiOpcode::ModeSense10);
    cdb[2] = pageCode;
    writeUint16BE(cdb, 7, allocationLength);
    return cdb;
}

ByteArray ScsiCommand::reportLuns(uint32_t allocationLength) {
    ByteArray cdb(12, 0);
    cdb[0] = static_cast<uint8_t>(ScsiOpcode::ReportLuns);
    writeUint32BE(cdb, 6, allocationLength);
    return cdb;
}

ByteArray ScsiCommand::synchronizeCache10(uint32_t lba, uint16_t numberOfBlocks) {
    ByteArray cdb(10, 0);
    cdb[0] = static_cast<uint8_t>(ScsiOpcode::Synchronize10);
    writeUint32BE(cdb, 2, lba);
    writeUint16BE(cdb, 7, numberOfBlocks);
    return cdb;
}

ByteArray ScsiCommand::requestSense(uint8_t allocationLength) {
    ByteArray cdb(6, 0);
    cdb[0] = static_cast<uint8_t>(ScsiOpcode::RequestSense);
    cdb[4] = allocationLength;
    return cdb;
}

// ============================================================================
// Response Parsers
// ============================================================================

InquiryData ScsiCommand::parseInquiryData(const ByteArray& data) {
    InquiryData result = {};
    if (data.size() < 36) return result;

    result.peripheralDeviceType = data[0] & 0x1F;
    result.peripheralQualifier = (data[0] >> 5) & 0x07;
    result.removable = (data[1] & 0x80) != 0;
    result.version = data[2];
    result.vendorIdentification = extractString(data, 8, 8);
    result.productIdentification = extractString(data, 16, 16);
    result.productRevision = extractString(data, 32, 4);
    if (data.size() >= 96) {
        result.serialNumber = extractString(data, 36, 20);
    }
    return result;
}

CapacityData ScsiCommand::parseReadCapacity10(const ByteArray& data) {
    CapacityData result = {};
    if (data.size() < 8) return result;
    result.totalBlocks = readUint32BE(data, 0) + 1;
    result.blockSize = readUint32BE(data, 4);
    return result;
}

CapacityData ScsiCommand::parseReadCapacity16(const ByteArray& data) {
    CapacityData result = {};
    if (data.size() < 32) return result;
    result.totalBlocks = readUint64BE(data, 0) + 1;
    result.blockSize = readUint32BE(data, 8);
    return result;
}

std::vector<uint64_t> ScsiCommand::parseReportLuns(const ByteArray& data) {
    std::vector<uint64_t> luns;
    if (data.size() < 8) return luns;

    uint32_t listLength = readUint32BE(data, 0);
    int numLuns = listLength / 8;

    for (int i = 0; i < numLuns && (8 + i * 8 + 8) <= static_cast<int>(data.size()); ++i) {
        int offset = 8 + i * 8;
        uint8_t byte0 = data[offset];
        uint8_t byte1 = data[offset + 1];
        uint8_t addressMethod = (byte0 >> 6) & 0x03;

        uint64_t lun = 0;
        if (addressMethod == 0x00) {
            lun = byte1;
        } else if (addressMethod == 0x01) {
            lun = ((byte0 & 0x3F) << 8) | byte1;
        } else {
            lun = (byte0 << 8) | byte1;
        }
        luns.push_back(lun);
    }
    return luns;
}

std::string ScsiCommand::parseSenseData(const ByteArray& senseData) {
    if (senseData.size() < 3) {
        return senseData.empty() ? "No sense data" : "Invalid sense data (too short)";
    }

    uint8_t responseCode = senseData[0] & 0x7F;
    uint8_t senseKey = senseData[2] & 0x0F;

    const char* senseKeyStr;
    switch (senseKey) {
    case 0x0: senseKeyStr = "No Sense"; break;
    case 0x1: senseKeyStr = "Recovered Error"; break;
    case 0x2: senseKeyStr = "Not Ready"; break;
    case 0x3: senseKeyStr = "Medium Error"; break;
    case 0x4: senseKeyStr = "Hardware Error"; break;
    case 0x5: senseKeyStr = "Illegal Request"; break;
    case 0x6: senseKeyStr = "Unit Attention"; break;
    case 0x7: senseKeyStr = "Data Protect"; break;
    case 0x8: senseKeyStr = "Blank Check"; break;
    case 0x9: senseKeyStr = "Vendor Specific"; break;
    case 0xA: senseKeyStr = "Copy Aborted"; break;
    case 0xB: senseKeyStr = "Aborted Command"; break;
    case 0xC: senseKeyStr = "Equal"; break;
    case 0xD: senseKeyStr = "Volume Overflow"; break;
    case 0xE: senseKeyStr = "Miscompare"; break;
    case 0xF: senseKeyStr = "Reserved"; break;
    default:  senseKeyStr = "Unknown";
    }

    uint8_t asc = 0, ascq = 0;
    if (senseData.size() >= 14) {
        asc = senseData[12];
        ascq = senseData[13];
    }

    char buf[128];
    snprintf(buf, sizeof(buf), "Sense Key: %s (RC: 0x%02x, ASC: 0x%02x, ASCQ: 0x%02x)",
             senseKeyStr, responseCode, asc, ascq);
    return buf;
}
