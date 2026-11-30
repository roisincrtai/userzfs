#include "iscsi_pdu.h"
#include <cstring>
#include <cstdio>

// ============================================================================
// Hardware-Accelerated CRC32C with Software Fallback
// ============================================================================

#if defined(__x86_64__) || defined(_M_X64)
    #include <nmmintrin.h>
    #define HAVE_HW_CRC32C_X86 1
#elif defined(__aarch64__) || defined(_M_ARM64)
    #ifdef __APPLE__
        #include <arm_acle.h>
        #define HAVE_HW_CRC32C_ARM 1
    #elif defined(__ARM_FEATURE_CRC32)
        #include <arm_acle.h>
        #define HAVE_HW_CRC32C_ARM 1
    #endif
#endif

static const uint32_t crc32c_table[256] = {
    0x00000000, 0xf26b4c1d, 0xe5d7981b, 0x17bcd406, 0xcbaf3033, 0x39c47c2e, 0x2e78a828, 0xdc13e435,
    0x975e60c7, 0x65352cda, 0x7289f8dc, 0x80e2b4c1, 0x5cf162f4, 0xae9a2ee9, 0xb926faef, 0x4b4db6f2,
    0x2ebcc18e, 0xdcd78d93, 0xcb6b5995, 0x39001588, 0xe513c3bd, 0x17788fa0, 0x00c45ba6, 0xf2af17bb,
    0xb9e29349, 0x4b89df54, 0x5c350b52, 0xae5e474f, 0x724d917a, 0x8026dd67, 0x979a0961, 0x65f1457c,
    0x5d789d1d, 0xaf13d100, 0xb8af0506, 0x4ac4491b, 0x96d79f2e, 0x64bcd333, 0x73000735, 0x816b4b28,
    0xcb26cfda, 0x394d83c7, 0x2ef157c1, 0xdc9a1bdc, 0x0089cde9, 0xf2e281f4, 0xe55e55f2, 0x173519ef,
    0x72c46e93, 0x80af228e, 0x9713f688, 0x6578ba95, 0xb96b6ca0, 0x4b0020bd, 0x5cbcf4bb, 0xaed7b8a6,
    0xe59a3c54, 0x17f17049, 0x004da44f, 0xf226e852, 0x2e353e67, 0xdc5e727a, 0xcbe2a67c, 0x3989ea61,
    0xbaf13a3a, 0x489a7627, 0x5f26a221, 0xad4dee3c, 0x715e3809, 0x83357414, 0x9489a012, 0x66e2ec0f,
    0x2daf68fd, 0xdfc424e0, 0xc878f0e6, 0x3a13bcfb, 0xe6006ace, 0x146b26d3, 0x03d7f2d5, 0xf1bcbec8,
    0x946dc9b4, 0x660685a9, 0x71ba51af, 0x83d11db2, 0x5fc2cb87, 0xada9879a, 0xba15539c, 0x487e1f81,
    0x03339b73, 0xf158d76e, 0xe6e40368, 0x148f4f75, 0xc89c9940, 0x3af7d55d, 0x2d4b015b, 0xdf204d46,
    0xe7a99527, 0x15c2d93a, 0x027e0d3c, 0xf0154121, 0x2c069714, 0xde6ddb09, 0xc9d10f0f, 0x3bba4312,
    0x70f7c7e0, 0x829c8bfd, 0x95205ffb, 0x674b13e6, 0xbb58c5d3, 0x493389ce, 0x5e8f5dc8, 0xace411d5,
    0xc91566a9, 0x3b7e2ab4, 0x2cc2feb2, 0xdea9b2af, 0x02ba649a, 0xf0d12887, 0xe76dfc81, 0x1506b09c,
    0x5e4b346e, 0xac207873, 0xbb9cac75, 0x49f7e068, 0x95e4365d, 0x678f7a40, 0x7033ae46, 0x8258e25b,
    0x75e27553, 0x8789394e, 0x9035ed48, 0x625ea155, 0xbe4d7760, 0x4c263b7d, 0x5b9aef7b, 0xa9f1a366,
    0xe2bc2794, 0x10d76b89, 0x076bbf8f, 0xf500f392, 0x291325a7, 0xdb7869ba, 0xccb4bdbc, 0x3edff1a1,
    0x5b0e86dd, 0xa965cac0, 0xbed91ec6, 0x4cb252db, 0x90a184ee, 0x62cac8f3, 0x75761cf5, 0x871d50e8,
    0xcc50d41a, 0x3e3b9807, 0x29874c01, 0xdbec001c, 0x07ffd629, 0xf5949a34, 0xe2284e32, 0x1043022f,
    0x28cada4e, 0xdaa19653, 0xcd1d4255, 0x3f760e48, 0xe365d87d, 0x110e9460, 0x06b24066, 0xf4d90c7b,
    0xbf948889, 0x4dffc494, 0x5a431092, 0xa8285c8f, 0x743b8aba, 0x8650c6a7, 0x91ec12a1, 0x63875ebc,
    0x061629c0, 0xf47d65dd, 0xe3cbb1db, 0x11a0fdc6, 0xcdd32bf3, 0x3fb867ee, 0x2804b3e8, 0xda6ffff5,
    0x91227b07, 0x6349371a, 0x74f5e31c, 0x869eaf01, 0x5a8d7934, 0xa8e63529, 0xbf5ae12f, 0x4d31ad32,
    0xc749ddd9, 0x352291c4, 0x229e45c2, 0xd0f509df, 0x0ce6dfea, 0xfe8d93f7, 0xe93147f1, 0x1b5a0bec,
    0x50178f1e, 0xa27cc303, 0xb5c01705, 0x47ab5b18, 0x9bb88d2d, 0x69d3c130, 0x7e6f1536, 0x8c04592b,
    0x9a7f76ab, 0x68143ab6, 0x7fa8eeb0, 0x8dc3a2ad, 0x51d07498, 0xa3bb3885, 0xb407ec83, 0x466ca09e,
    0x0d21246c, 0xff4a6871, 0xe8fcbc77, 0x1a97f06a, 0xc684265f, 0x34ef6a42, 0x2353be44, 0xd138f259,
    0xb4e98525, 0x4682c938, 0x513e1d3e, 0xa3555123, 0x7f468716, 0x8d2dcb0b, 0x9a911f0d, 0x68fa5310,
    0x23b7d7e2, 0xd1dc9bff, 0xc6604ff9, 0x340b03e4, 0xe818d5d1, 0x1a7399cc, 0x0dcf4dca, 0xffa401d7,
    0xd72dd9b6, 0x254695ab, 0x32fa41ad, 0xc0910db0, 0x1c82db85, 0xeee99798, 0xf955439e, 0x0b3e0f83,
    0x40738b71, 0xb218c76c, 0xa5a4136a, 0x57cf5f77, 0x8bdc8942, 0x79b7c55f, 0x6e0b1159, 0x9c605d44
};

static uint32_t crc32c_sw(uint32_t crc, const uint8_t *buf, size_t len) {
    while (len--) {
        crc = crc32c_table[(crc ^ *buf++) & 0xFF] ^ (crc >> 8);
    }
    return crc;
}

static uint32_t crc32c_hw(uint32_t crc, const uint8_t *buf, size_t len) {
#if defined(HAVE_HW_CRC32C_X86)
    while (len >= 8) {
        uint64_t val;
        memcpy(&val, buf, 8);
        crc = static_cast<uint32_t>(_mm_crc32_u64(crc, val));
        buf += 8; len -= 8;
    }
    while (len > 0) { crc = _mm_crc32_u8(crc, *buf++); len--; }
    return crc;
#elif defined(HAVE_HW_CRC32C_ARM)
    while (len >= 8) {
        uint64_t val; memcpy(&val, buf, 8);
        crc = __crc32cd(crc, val); buf += 8; len -= 8;
    }
    if (len >= 4) { uint32_t val; memcpy(&val, buf, 4); crc = __crc32cw(crc, val); buf += 4; len -= 4; }
    if (len >= 2) { uint16_t val; memcpy(&val, buf, 2); crc = __crc32ch(crc, val); buf += 2; len -= 2; }
    if (len >= 1) { crc = __crc32cb(crc, *buf); }
    return crc;
#else
    return crc32c_sw(crc, buf, len);
#endif
}

static uint32_t crc32c_compute(uint32_t crc, const uint8_t *buf, size_t len) {
#if defined(HAVE_HW_CRC32C_X86) || defined(HAVE_HW_CRC32C_ARM)
    return crc32c_hw(crc, buf, len);
#else
    return crc32c_sw(crc, buf, len);
#endif
}

// ============================================================================
// Big-Endian Helpers (replaces qToBigEndian/qFromBigEndian)
// ============================================================================

uint16_t IscsiPdu::readBigEndian16(const uint8_t* data) {
    return (static_cast<uint16_t>(data[0]) << 8) | data[1];
}

void IscsiPdu::writeBigEndian16(uint8_t* data, uint16_t value) {
    data[0] = (value >> 8) & 0xFF;
    data[1] = value & 0xFF;
}

uint32_t IscsiPdu::readBigEndian32(const uint8_t* data) {
    return (static_cast<uint32_t>(data[0]) << 24) |
           (static_cast<uint32_t>(data[1]) << 16) |
           (static_cast<uint32_t>(data[2]) << 8) |
           static_cast<uint32_t>(data[3]);
}

void IscsiPdu::writeBigEndian32(uint8_t* data, uint32_t value) {
    data[0] = (value >> 24) & 0xFF;
    data[1] = (value >> 16) & 0xFF;
    data[2] = (value >> 8) & 0xFF;
    data[3] = value & 0xFF;
}

uint64_t IscsiPdu::readBigEndian64(const uint8_t* data) {
    return (static_cast<uint64_t>(data[0]) << 56) | (static_cast<uint64_t>(data[1]) << 48) |
           (static_cast<uint64_t>(data[2]) << 40) | (static_cast<uint64_t>(data[3]) << 32) |
           (static_cast<uint64_t>(data[4]) << 24) | (static_cast<uint64_t>(data[5]) << 16) |
           (static_cast<uint64_t>(data[6]) << 8)  | static_cast<uint64_t>(data[7]);
}

void IscsiPdu::writeBigEndian64(uint8_t* data, uint64_t value) {
    data[0] = (value >> 56) & 0xFF; data[1] = (value >> 48) & 0xFF;
    data[2] = (value >> 40) & 0xFF; data[3] = (value >> 32) & 0xFF;
    data[4] = (value >> 24) & 0xFF; data[5] = (value >> 16) & 0xFF;
    data[6] = (value >> 8) & 0xFF;  data[7] = value & 0xFF;
}

uint32_t IscsiPdu::read3ByteBE(const uint8_t* data) {
    return (static_cast<uint32_t>(data[0]) << 16) |
           (static_cast<uint32_t>(data[1]) << 8) |
           static_cast<uint32_t>(data[2]);
}

void IscsiPdu::write3ByteBE(uint8_t* data, uint32_t value) {
    data[0] = (value >> 16) & 0xFF;
    data[1] = (value >> 8) & 0xFF;
    data[2] = value & 0xFF;
}

// ============================================================================
// IscsiPdu Implementation
// ============================================================================

IscsiPdu::IscsiPdu() { initBHS(); }
IscsiPdu::IscsiPdu(IscsiOpcode opcode) { initBHS(); setOpcode(opcode); }
void IscsiPdu::initBHS() { memset(&m_bhs, 0, sizeof(IscsiBHS)); }

// ============================================================================
// BHS Access Methods
// ============================================================================

IscsiOpcode IscsiPdu::opcode() const { return static_cast<IscsiOpcode>(m_bhs.opcode & 0x3F); }
void IscsiPdu::setOpcode(IscsiOpcode op) { m_bhs.opcode = (m_bhs.opcode & 0xC0) | (static_cast<uint8_t>(op) & 0x3F); }
bool IscsiPdu::isImmediate() const { return (m_bhs.opcode & ISCSI_FLAG_IMMEDIATE) != 0; }
void IscsiPdu::setImmediate(bool imm) { if (imm) m_bhs.opcode |= ISCSI_FLAG_IMMEDIATE; else m_bhs.opcode &= ~ISCSI_FLAG_IMMEDIATE; }
uint8_t IscsiPdu::flags() const { return m_bhs.flags; }
void IscsiPdu::setFlags(uint8_t f) { m_bhs.flags = f; }
uint32_t IscsiPdu::dataSegmentLength() const { return read3ByteBE(m_bhs.dataSegmentLength); }
void IscsiPdu::setDataSegmentLength(uint32_t len) { write3ByteBE(m_bhs.dataSegmentLength, len); }
const uint8_t* IscsiPdu::lun() const { return m_bhs.lun; }

void IscsiPdu::setLun(uint64_t lun) {
    writeBigEndian64(m_bhs.lun, lun);
}

uint32_t IscsiPdu::initiatorTaskTag() const {
    return readBigEndian32(reinterpret_cast<const uint8_t*>(&m_bhs.initiatorTaskTag));
}

void IscsiPdu::setInitiatorTaskTag(uint32_t tag) {
    writeBigEndian32(reinterpret_cast<uint8_t*>(&m_bhs.initiatorTaskTag), tag);
}

// ============================================================================
// Opcode-Specific Field Access
// ============================================================================

uint32_t IscsiPdu::getFieldAt(int offset) const {
    if (offset + 4 > static_cast<int>(sizeof(m_bhs.opcodeSpecific))) return 0;
    return readBigEndian32(m_bhs.opcodeSpecific + offset);
}

void IscsiPdu::setFieldAt(int offset, uint32_t value) {
    if (offset + 4 > static_cast<int>(sizeof(m_bhs.opcodeSpecific))) return;
    writeBigEndian32(m_bhs.opcodeSpecific + offset, value);
}

uint16_t IscsiPdu::getField16At(int offset) const {
    if (offset + 2 > static_cast<int>(sizeof(m_bhs.opcodeSpecific))) return 0;
    return readBigEndian16(m_bhs.opcodeSpecific + offset);
}

void IscsiPdu::setField16At(int offset, uint16_t value) {
    if (offset + 2 > static_cast<int>(sizeof(m_bhs.opcodeSpecific))) return;
    writeBigEndian16(m_bhs.opcodeSpecific + offset, value);
}

uint8_t IscsiPdu::getField8At(int offset) const {
    if (offset >= static_cast<int>(sizeof(m_bhs.opcodeSpecific))) return 0;
    return m_bhs.opcodeSpecific[offset];
}

void IscsiPdu::setField8At(int offset, uint8_t value) {
    if (offset >= static_cast<int>(sizeof(m_bhs.opcodeSpecific))) return;
    m_bhs.opcodeSpecific[offset] = value;
}

// ============================================================================
// Named Accessors
// ============================================================================

uint32_t IscsiPdu::cmdSN() const { return getFieldAt(4); }
void IscsiPdu::setCmdSN(uint32_t sn) { setFieldAt(4, sn); }
uint32_t IscsiPdu::expStatSN() const { return getFieldAt(8); }
void IscsiPdu::setExpStatSN(uint32_t sn) { setFieldAt(8, sn); }
uint32_t IscsiPdu::statSN() const { return getFieldAt(4); }
void IscsiPdu::setStatSN(uint32_t sn) { setFieldAt(4, sn); }
uint32_t IscsiPdu::expCmdSN() const { return getFieldAt(8); }
void IscsiPdu::setExpCmdSN(uint32_t sn) { setFieldAt(8, sn); }
uint32_t IscsiPdu::maxCmdSN() const { return getFieldAt(12); }
void IscsiPdu::setMaxCmdSN(uint32_t sn) { setFieldAt(12, sn); }
uint32_t IscsiPdu::targetTransferTag() const { return getFieldAt(0); }
void IscsiPdu::setTargetTransferTag(uint32_t tag) { setFieldAt(0, tag); }
uint32_t IscsiPdu::dataSN() const { return getFieldAt(16); }
void IscsiPdu::setDataSN(uint32_t sn) { setFieldAt(16, sn); }
uint32_t IscsiPdu::bufferOffset() const { return getFieldAt(20); }
void IscsiPdu::setBufferOffset(uint32_t offset) { setFieldAt(20, offset); }
uint32_t IscsiPdu::expectedDataTransferLength() const { return getFieldAt(0); }
void IscsiPdu::setExpectedDataTransferLength(uint32_t len) { setFieldAt(0, len); }

// ============================================================================
// Login-specific accessors
// ============================================================================

uint8_t IscsiPdu::versionMax() const { return reinterpret_cast<const uint8_t*>(&m_bhs.reserved_or_specific)[0]; }
uint8_t IscsiPdu::versionMin() const { return reinterpret_cast<const uint8_t*>(&m_bhs.reserved_or_specific)[1]; }
void IscsiPdu::setVersionMax(uint8_t v) { reinterpret_cast<uint8_t*>(&m_bhs.reserved_or_specific)[0] = v; }
void IscsiPdu::setVersionMin(uint8_t v) { reinterpret_cast<uint8_t*>(&m_bhs.reserved_or_specific)[1] = v; }
void IscsiPdu::setVersionActive(uint8_t v) { setVersionMin(v); }
uint8_t IscsiPdu::currentStage() const { return (m_bhs.flags >> 2) & 0x03; }
uint8_t IscsiPdu::nextStage() const { return m_bhs.flags & 0x03; }
void IscsiPdu::setCurrentStage(uint8_t stage) { m_bhs.flags = (m_bhs.flags & 0xF3) | ((stage & 0x03) << 2); }
void IscsiPdu::setNextStage(uint8_t stage) { m_bhs.flags = (m_bhs.flags & 0xFC) | (stage & 0x03); }
bool IscsiPdu::transitBit() const { return (m_bhs.flags & 0x80) != 0; }
void IscsiPdu::setTransitBit(bool t) { if (t) m_bhs.flags |= 0x80; else m_bhs.flags &= ~0x80; }
uint8_t IscsiPdu::statusClass() const { return m_bhs.opcodeSpecific[16]; }
uint8_t IscsiPdu::statusDetail() const { return m_bhs.opcodeSpecific[17]; }
void IscsiPdu::setStatusClass(uint8_t cls) { m_bhs.opcodeSpecific[16] = cls; }
void IscsiPdu::setStatusDetail(uint8_t detail) { m_bhs.opcodeSpecific[17] = detail; }

uint16_t IscsiPdu::tsih() const { return readBigEndian16(m_bhs.lun + 6); }
void IscsiPdu::setTSIH(uint16_t tsih) { writeBigEndian16(m_bhs.lun + 6, tsih); }

void IscsiPdu::setISID(const ByteArray& isid) {
    if (isid.size() >= 6) {
        memcpy(m_bhs.lun, isid.data(), 6);
    } else if (!isid.empty()) {
        memset(m_bhs.lun, 0, 6);
        memcpy(m_bhs.lun, isid.data(), isid.size());
    }
}

ByteArray IscsiPdu::getISID() const {
    return ByteArray(m_bhs.lun, m_bhs.lun + 6);
}

void IscsiPdu::setCID(uint16_t cid) { setField16At(0, cid); }

// ============================================================================
// SCSI command accessors
// ============================================================================

void IscsiPdu::setCommandData(const ByteArray& cdb) {
    int copyLen = std::min(static_cast<int>(cdb.size()), 16);
    memcpy(m_bhs.opcodeSpecific + 12, cdb.data(), copyLen);
}

ByteArray IscsiPdu::getCommandData() const {
    return ByteArray(m_bhs.opcodeSpecific + 12, m_bhs.opcodeSpecific + 28);
}

void IscsiPdu::setReadBit(bool read) { if (read) m_bhs.flags |= 0x40; else m_bhs.flags &= ~0x40; }
void IscsiPdu::setWriteBit(bool write) { if (write) m_bhs.flags |= 0x20; else m_bhs.flags &= ~0x20; }
bool IscsiPdu::getReadBit() const { return (m_bhs.flags & 0x40) != 0; }
bool IscsiPdu::getWriteBit() const { return (m_bhs.flags & 0x20) != 0; }
void IscsiPdu::setFinalBit(bool f) { if (f) m_bhs.flags |= 0x80; else m_bhs.flags &= ~0x80; }
bool IscsiPdu::getFinalBit() const { return (m_bhs.flags & 0x80) != 0; }
bool IscsiPdu::getStatusBit() const { return (m_bhs.flags & 0x01) != 0; }

uint8_t IscsiPdu::getScsiStatus() const {
    return reinterpret_cast<const uint8_t*>(&m_bhs.reserved_or_specific)[1];
}

void IscsiPdu::setScsiStatus(uint8_t status) {
    reinterpret_cast<uint8_t*>(&m_bhs.reserved_or_specific)[1] = status;
}

uint8_t IscsiPdu::getResponse() const {
    return reinterpret_cast<const uint8_t*>(&m_bhs.reserved_or_specific)[0];
}

void IscsiPdu::setResponse(uint8_t resp) {
    reinterpret_cast<uint8_t*>(&m_bhs.reserved_or_specific)[0] = resp;
}

bool IscsiPdu::hasSenseData() const { return !m_dataSegment.empty(); }
ByteArray IscsiPdu::getSenseData() const { return m_dataSegment; }
void IscsiPdu::setSenseData(const ByteArray& sense) { setDataSegment(sense); }
uint32_t IscsiPdu::getTaskTag() const { return initiatorTaskTag(); }
void IscsiPdu::setTaskTag(uint32_t tag) { setInitiatorTaskTag(tag); }

// ============================================================================
// Task Management Accessors
// ============================================================================

void IscsiPdu::setTaskManagementFunction(uint8_t func) { m_bhs.flags = (m_bhs.flags & 0x80) | (func & 0x7F); }
uint8_t IscsiPdu::getTaskManagementFunction() const { return m_bhs.flags & 0x7F; }
void IscsiPdu::setReferencedTaskTag(uint32_t tag) { setFieldAt(0, tag); }
uint32_t IscsiPdu::getReferencedTaskTag() const { return getFieldAt(0); }

uint8_t IscsiPdu::getReason() const { return getField8At(0); }
void IscsiPdu::setReason(uint8_t reason) { setField8At(0, reason); }
uint8_t IscsiPdu::getAsyncEvent() const { return getField8At(12); }

// ============================================================================
// Data Segment
// ============================================================================

ByteArray IscsiPdu::dataSegment() const { return m_dataSegment; }

void IscsiPdu::setDataSegment(const ByteArray& data) {
    m_dataSegment = data;
    setDataSegmentLength(static_cast<uint32_t>(data.size()));
    /* Owning data wins — clear any prior zero-copy source. */
    m_dataSegmentSourcePtr = nullptr;
    m_dataSegmentSourceLen = 0;
}

void IscsiPdu::setDataSegmentSource(const uint8_t* sourcePtr, uint32_t sourceLen) {
    /* Zero-copy mode for outgoing data segments — no allocation,
     * no copy.  Caller guarantees sourcePtr stays alive across the
     * send (in practice, the framework IOMD mapping retained by
     * the cmd struct from postTask through completeTaskFromApp). */
    m_dataSegmentSourcePtr = sourcePtr;
    m_dataSegmentSourceLen = sourceLen;
    m_dataSegment.clear();   // ensure no stale owning bytes
    setDataSegmentLength(sourceLen);
}

// ============================================================================
// Text Parameters
// ============================================================================

std::map<std::string, std::string> IscsiPdu::textParameters() const {
    std::map<std::string, std::string> params;
    if (m_dataSegment.empty()) return params;

    size_t pos = 0;
    while (pos < m_dataSegment.size()) {
        // Find null terminator
        size_t end = pos;
        while (end < m_dataSegment.size() && m_dataSegment[end] != 0) end++;

        std::string pair(reinterpret_cast<const char*>(m_dataSegment.data() + pos), end - pos);
        auto eqPos = pair.find('=');
        if (eqPos != std::string::npos && eqPos > 0) {
            params[pair.substr(0, eqPos)] = pair.substr(eqPos + 1);
        }
        pos = end + 1;
    }
    return params;
}

void IscsiPdu::setTextParameters(const std::map<std::string, std::string>& params) {
    ByteArray data;
    for (const auto& [key, value] : params) {
        std::string pair = key + "=" + value;
        data.insert(data.end(), pair.begin(), pair.end());
        data.push_back(0);
    }
    setDataSegment(data);
}

std::string IscsiPdu::getTextParameter(const std::string& key) const {
    auto params = textParameters();
    auto it = params.find(key);
    return (it != params.end()) ? it->second : std::string();
}

void IscsiPdu::setTextParameter(const std::string& key, const std::string& value) {
    auto params = textParameters();
    params[key] = value;
    setTextParameters(params);
}

// ============================================================================
// Serialization
// ============================================================================

ByteArray IscsiPdu::serialize() const {
    // We never emit AHSes ourselves, but if one was round-tripped through
    // this PDU object (e.g. deserialized and re-sent for some reason), honour
    // it on the wire so framing stays consistent.  AHS region is always a
    // whole number of 4-byte words, so no internal padding is needed between
    // BHS+AHS and the data segment.
    const uint32_t ahsLen = static_cast<uint32_t>(m_ahsData.size());
    const uint32_t dataLen = static_cast<uint32_t>(m_dataSegment.size());
    const int padding = (4 - (dataLen % 4)) % 4;
    const size_t totalSize = ISCSI_BHS_SIZE + ahsLen + dataLen + padding;

    ByteArray data;
    data.reserve(totalSize);

    // 48-byte BHS
    const uint8_t* bhsPtr = reinterpret_cast<const uint8_t*>(&m_bhs);
    data.insert(data.end(), bhsPtr, bhsPtr + ISCSI_BHS_SIZE);

    // Optional AHS region (4 * totalAHSLength bytes)
    if (ahsLen > 0) {
        data.insert(data.end(), m_ahsData.begin(), m_ahsData.end());
    }

    // Data segment
    data.insert(data.end(), m_dataSegment.begin(), m_dataSegment.end());

    // Pad the data segment to a 4-byte boundary
    for (int i = 0; i < padding; i++) data.push_back(0);

    return data;
}

IscsiPdu IscsiPdu::deserialize(const ByteArray& data) {
    if (data.size() < static_cast<size_t>(ISCSI_BHS_SIZE)) return IscsiPdu();

    IscsiPdu pdu;
    memcpy(&pdu.m_bhs, data.data(), ISCSI_BHS_SIZE);

    // Parse the AHS region, if any, from the bytes immediately after the
    // BHS.  totalAHSLength is in units of 4-byte words.
    const uint32_t ahsBytes = static_cast<uint32_t>(pdu.m_bhs.totalAHSLength) * 4U;
    size_t cursor = ISCSI_BHS_SIZE;
    if (ahsBytes > 0) {
        if (data.size() < cursor + ahsBytes) {
            // Truncated AHS region → return an empty PDU rather than risk
            // reading past the end of the buffer.
            return IscsiPdu();
        }
        pdu.m_ahsData.assign(data.data() + cursor,
                             data.data() + cursor + ahsBytes);
        cursor += ahsBytes;
    }

    uint32_t dataLen = pdu.dataSegmentLength();
    if (dataLen > MAX_RECV_DATA_SEGMENT_LENGTH) return IscsiPdu();
    if (dataLen > 0 && data.size() >= cursor + dataLen) {
        pdu.m_dataSegment.assign(data.data() + cursor,
                                  data.data() + cursor + dataLen);
    }
    return pdu;
}

IscsiPdu IscsiPdu::deserializeFromRaw(const uint8_t* bhsPtr,
                                      const uint8_t* ahsPtr, uint32_t ahsLen,
                                      const uint8_t* dataPtr, uint32_t dataLen) {
    IscsiPdu pdu;
    memcpy(&pdu.m_bhs, bhsPtr, ISCSI_BHS_SIZE);

    // Caller is expected to have read exactly (4 * totalAHSLength) bytes
    // into [ahsPtr, ahsPtr+ahsLen).  If the supplied length disagrees with
    // the BHS we trust the BHS and truncate/zero-fill the AHS — a malformed
    // AHS shouldn't silently corrupt downstream parsing.
    const uint32_t expectedAhsBytes = static_cast<uint32_t>(pdu.m_bhs.totalAHSLength) * 4U;
    if (expectedAhsBytes > 0 && ahsPtr != nullptr && ahsLen == expectedAhsBytes) {
        pdu.m_ahsData.assign(ahsPtr, ahsPtr + ahsLen);
    }

    if (dataLen > MAX_RECV_DATA_SEGMENT_LENGTH) return IscsiPdu();
    if (dataLen > 0 && dataPtr) {
        pdu.m_dataSegment.assign(dataPtr, dataPtr + dataLen);
    }
    return pdu;
}

IscsiPdu IscsiPdu::deserializeFromRaw(const uint8_t* bhsPtr, const uint8_t* dataPtr, uint32_t dataLen) {
    return deserializeFromRaw(bhsPtr, nullptr, 0, dataPtr, dataLen);
}

IscsiPdu IscsiPdu::deserializeBHS(const ByteArray& bhsData) {
    IscsiPdu pdu;
    if (bhsData.size() >= static_cast<size_t>(ISCSI_BHS_SIZE)) {
        memcpy(&pdu.m_bhs, bhsData.data(), ISCSI_BHS_SIZE);
    }
    return pdu;
}

// ============================================================================
// Parameterized Factory Methods
// ============================================================================

IscsiPdu IscsiPdu::createLoginRequest(uint8_t currentStage, uint8_t nextStage,
                                       uint8_t versionMax, uint8_t versionMin,
                                       const ByteArray& isid, uint16_t tsih, uint16_t cid) {
    IscsiPdu pdu(IscsiOpcode::LOGIN_REQ);
    pdu.setImmediate(true);
    pdu.setFlags((currentStage << 2) | nextStage);
    pdu.setVersionMax(versionMax);
    pdu.setVersionMin(versionMin);
    if (isid.size() >= 6) memcpy(pdu.m_bhs.lun, isid.data(), 6);
    pdu.setTSIH(tsih);
    pdu.setField16At(0, cid);
    return pdu;
}

IscsiPdu IscsiPdu::createScsiCommand(const uint8_t* cdb, uint32_t cdbLength,
                                      uint32_t expectedDataLen, bool read, bool write, uint64_t lun) {
    IscsiPdu pdu(IscsiOpcode::SCSI_CMD);
    uint8_t flags = ISCSI_FLAG_FINAL;
    if (read) flags |= 0x40;
    if (write) flags |= 0x20;
    pdu.setFlags(flags);
    pdu.setLun(lun);
    pdu.setExpectedDataTransferLength(expectedDataLen);
    if (cdb && cdbLength <= 16) memcpy(pdu.m_bhs.opcodeSpecific + 12, cdb, cdbLength);
    return pdu;
}

IscsiPdu IscsiPdu::createDataOut(uint32_t targetTransferTag, uint32_t dataSN,
                                  uint32_t bufferOffset, const ByteArray& data, bool finalFlag) {
    IscsiPdu pdu(IscsiOpcode::DATA_OUT);
    if (finalFlag) pdu.setFlags(ISCSI_FLAG_FINAL);
    pdu.setTargetTransferTag(targetTransferTag);
    pdu.setDataSN(dataSN);
    pdu.setBufferOffset(bufferOffset);
    pdu.setDataSegment(data);
    return pdu;
}

IscsiPdu IscsiPdu::createLogoutRequest(uint8_t reasonCode) {
    IscsiPdu pdu(IscsiOpcode::LOGOUT_REQ);
    pdu.setImmediate(true);
    pdu.setFlags(ISCSI_FLAG_FINAL);
    pdu.setField8At(0, reasonCode);
    return pdu;
}

IscsiPdu IscsiPdu::createNopOut(uint32_t targetTransferTag) {
    IscsiPdu pdu(IscsiOpcode::NOP_OUT);
    pdu.setImmediate(true);
    pdu.setFlags(ISCSI_FLAG_FINAL);
    pdu.setTargetTransferTag(targetTransferTag);
    return pdu;
}

IscsiPdu IscsiPdu::createTaskManagementRequest(TaskManagementFunction func,
                                                uint32_t referencedTaskTag, uint64_t lun) {
    IscsiPdu pdu(IscsiOpcode::TASK_MGMT);
    pdu.setImmediate(true);
    pdu.setFlags(ISCSI_FLAG_FINAL);
    pdu.setField8At(0, static_cast<uint8_t>(func));
    pdu.setLun(lun);
    pdu.setFieldAt(4, referencedTaskTag);
    return pdu;
}

// ============================================================================
// Zero-parameter Factory Methods
// ============================================================================

IscsiPdu IscsiPdu::createLoginRequest() { IscsiPdu p(LOGIN_REQ); p.setImmediate(true); return p; }
IscsiPdu IscsiPdu::createLoginResponse() { return IscsiPdu(LOGIN_RESP); }
IscsiPdu IscsiPdu::createScsiCommand() { return IscsiPdu(SCSI_CMD); }
IscsiPdu IscsiPdu::createScsiResponse() { return IscsiPdu(SCSI_RESP); }
IscsiPdu IscsiPdu::createDataIn() { return IscsiPdu(DATA_IN); }
IscsiPdu IscsiPdu::createDataOut() { return IscsiPdu(DATA_OUT); }
IscsiPdu IscsiPdu::createR2T() { return IscsiPdu(R2T); }
IscsiPdu IscsiPdu::createNopOut() { IscsiPdu p(NOP_OUT); p.setImmediate(true); return p; }
IscsiPdu IscsiPdu::createNopIn() { return IscsiPdu(NOP_IN); }
IscsiPdu IscsiPdu::createLogoutRequest() { IscsiPdu p(LOGOUT_REQ); p.setImmediate(true); return p; }
IscsiPdu IscsiPdu::createLogoutResponse() { return IscsiPdu(LOGOUT_RESP); }
IscsiPdu IscsiPdu::createTextRequest() { IscsiPdu p(TEXT_REQ); p.setImmediate(true); p.setFlags(ISCSI_FLAG_FINAL); return p; }
IscsiPdu IscsiPdu::createTextResponse() { return IscsiPdu(TEXT_RESP); }
IscsiPdu IscsiPdu::createTaskManagementRequest() { IscsiPdu p(TASK_MGMT); p.setImmediate(true); return p; }
IscsiPdu IscsiPdu::createTaskManagementResponse() { return IscsiPdu(TASK_MGMT_RESP); }
IscsiPdu IscsiPdu::createReject() { return IscsiPdu(REJECT); }

// ============================================================================
// CRC32C
// ============================================================================

uint32_t IscsiPdu::computeCRC32C(const ByteArray& data) {
    return computeCRC32C(data.data(), data.size());
}

uint32_t IscsiPdu::computeCRC32C(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFU;
    crc = crc32c_compute(crc, data, len);
    return crc ^ 0xFFFFFFFFU;
}

uint32_t IscsiPdu::computeCRC32C(const uint8_t* data, size_t len,
                                 const uint8_t* tail, size_t tailLen) {
    uint32_t crc = 0xFFFFFFFFU;
    crc = crc32c_compute(crc, data, len);
    if (tailLen > 0) {
        crc = crc32c_compute(crc, tail, tailLen);
    }
    return crc ^ 0xFFFFFFFFU;
}

bool IscsiPdu::validateCRC32C(const ByteArray& data, uint32_t crc) {
    return computeCRC32C(data) == crc;
}
