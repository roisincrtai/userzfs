#pragma once
/*
 * scsi_opcode_names.h — SCSI opcode-to-name mapping for debug/trace logging.
 *
 * Covers all common SBC (disk), MMC (CD-ROM), SSC (tape), and SPC opcodes.
 * Used by the initiator's DextBridge task handler and session pipeline.
 */

#include <stdint.h>

static inline const char* scsiOpcodeName(uint8_t opcode)
{
    switch (opcode) {
    /* SPC (common) */
    case 0x00: return "TEST_UNIT_READY";
    case 0x03: return "REQUEST_SENSE";
    case 0x12: return "INQUIRY";
    case 0x15: return "MODE_SELECT(6)";
    case 0x16: return "RESERVE(6)";
    case 0x17: return "RELEASE(6)";
    case 0x1A: return "MODE_SENSE(6)";
    case 0x1B: return "START_STOP_UNIT";
    case 0x1C: return "RECEIVE_DIAGNOSTIC_RESULTS";
    case 0x1D: return "SEND_DIAGNOSTIC";
    case 0x1E: return "PREVENT_ALLOW_MEDIUM_REMOVAL";
    case 0x25: return "READ_CAPACITY(10)";
    case 0x35: return "SYNCHRONIZE_CACHE(10)";
    case 0x37: return "READ_DEFECT_DATA(10)";
    case 0x4C: return "LOG_SELECT";
    case 0x4D: return "LOG_SENSE";
    case 0x55: return "MODE_SELECT(10)";
    case 0x56: return "RESERVE(10)";
    case 0x57: return "RELEASE(10)";
    case 0x5A: return "MODE_SENSE(10)";
    case 0x5E: return "PERSISTENT_RESERVE_IN";
    case 0x5F: return "PERSISTENT_RESERVE_OUT";
    case 0x83: return "EXTENDED_COPY";
    case 0x85: return "ATA_PASS_THROUGH(16)";
    case 0x89: return "COMPARE_AND_WRITE";
    case 0xA0: return "REPORT_LUNS";
    case 0xA1: return "ATA_PASS_THROUGH(12)";
    case 0xA3: return "MAINTENANCE_IN";
    case 0xA4: return "MAINTENANCE_OUT";
    case 0xB7: return "READ_DEFECT_DATA(12)";

    /* SBC (disk) */
    case 0x04: return "FORMAT_UNIT";
    case 0x07: return "REASSIGN_BLOCKS";
    case 0x08: return "READ(6)";
    case 0x0A: return "WRITE(6)";
    case 0x0B: return "SEEK(6)";
    case 0x28: return "READ(10)";
    case 0x2A: return "WRITE(10)";
    case 0x2B: return "SEEK(10)/LOCATE(10)";
    case 0x2E: return "WRITE_AND_VERIFY(10)";
    case 0x2F: return "VERIFY(10)";
    case 0x88: return "READ(16)";
    case 0x8A: return "WRITE(16)";
    case 0x8E: return "WRITE_AND_VERIFY(16)";
    case 0x8F: return "VERIFY(16)";
    case 0x91: return "SYNCHRONIZE_CACHE(16)";
    case 0x9E: return "SERVICE_ACTION_IN(16)/READ_CAPACITY(16)";
    case 0xA8: return "READ(12)";
    case 0xAA: return "WRITE(12)";
    case 0xAE: return "WRITE_AND_VERIFY(12)";
    case 0xAF: return "VERIFY(12)";
    case 0x41: return "WRITE_SAME(10)";
    case 0x93: return "WRITE_SAME(16)";
    case 0x42: return "UNMAP";

    /* MMC (CD-ROM) */
    case 0x43: return "READ_TOC";
    case 0x46: return "GET_CONFIGURATION";
    case 0x4A: return "GET_EVENT_STATUS_NOTIFICATION";
    case 0x51: return "READ_DISC_INFORMATION";
    case 0x52: return "READ_TRACK_INFORMATION";
    case 0xBE: return "READ_CD";
    case 0xB9: return "READ_CD_MSF";
    case 0xBB: return "SET_CD_SPEED";

    /* SSC (tape) */
    case 0x01: return "REWIND";
    case 0x05: return "READ_BLOCK_LIMITS";
    case 0x10: return "WRITE_FILEMARKS";
    case 0x11: return "SPACE";
    case 0x13: return "VERIFY(SSC)";
    case 0x19: return "ERASE";
    case 0x34: return "PREFETCH(10)/READ_POSITION";
    case 0x90: return "PREFETCH(16)";
    case 0x44: return "REPORT_DENSITY_SUPPORT";

    default: return "UNKNOWN";
    }
}
