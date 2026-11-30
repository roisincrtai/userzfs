// protocol.h — NBD wire protocol constants (the NBD protocol document,
// fixed newstyle negotiation, simple/structured/extended replies).
#pragma once

#include <cstdint>

namespace userzfs::nbd {

// Handshake.
constexpr uint64_t kNbdMagic = 0x4e42444d41474943ULL;      // "NBDMAGIC"
constexpr uint64_t kOptMagic = 0x49484156454f5054ULL;      // "IHAVEOPT"
constexpr uint64_t kOptReplyMagic = 0x0003e889045565a9ULL;

constexpr uint16_t kFlagFixedNewstyle = 1u << 0;
constexpr uint16_t kFlagNoZeroes = 1u << 1;
constexpr uint32_t kClientFlagFixedNewstyle = 1u << 0;
constexpr uint32_t kClientFlagNoZeroes = 1u << 1;

// Options.
enum : uint32_t {
    kOptExportName = 1,
    kOptAbort = 2,
    kOptList = 3,
    kOptPeekExport = 4,
    kOptStartTls = 5,
    kOptInfo = 6,
    kOptGo = 7,
    kOptStructuredReply = 8,
    kOptListMetaContext = 9,
    kOptSetMetaContext = 10,
    kOptExtendedHeaders = 11,
};

// Option replies.
constexpr uint32_t kRepErrBit = 1u << 31;
enum : uint32_t {
    kRepAck = 1,
    kRepServer = 2,
    kRepInfo = 3,
    kRepMetaContext = 4,
    kRepErrUnsup = kRepErrBit | 1,
    kRepErrPolicy = kRepErrBit | 2,
    kRepErrInvalid = kRepErrBit | 3,
    kRepErrPlatform = kRepErrBit | 4,
    kRepErrTlsReqd = kRepErrBit | 5,
    kRepErrUnknown = kRepErrBit | 6,
    kRepErrShutdown = kRepErrBit | 7,
    kRepErrBlockSizeReqd = kRepErrBit | 8,
    kRepErrTooBig = kRepErrBit | 9,
    kRepErrExtHeaderReqd = kRepErrBit | 10,
};

// Info types (NBD_OPT_INFO / NBD_OPT_GO).
enum : uint16_t { kInfoExport = 0, kInfoName = 1, kInfoDescription = 2, kInfoBlockSize = 3 };

// Transmission flags.
enum : uint16_t {
    kTxHasFlags = 1u << 0,
    kTxReadOnly = 1u << 1,
    kTxSendFlush = 1u << 2,
    kTxSendFua = 1u << 3,
    kTxRotational = 1u << 4,
    kTxSendTrim = 1u << 5,
    kTxSendWriteZeroes = 1u << 6,
    kTxSendDf = 1u << 7,
    kTxCanMultiConn = 1u << 8,
    kTxSendResize = 1u << 9,
    kTxSendCache = 1u << 10,
    kTxSendFastZero = 1u << 11,
    kTxBlockStatusPayload = 1u << 12,
};

// Requests.
constexpr uint32_t kRequestMagic = 0x25609513;
constexpr uint32_t kExtendedRequestMagic = 0x21e41c71;
enum : uint16_t {
    kCmdRead = 0,
    kCmdWrite = 1,
    kCmdDisc = 2,
    kCmdFlush = 3,
    kCmdTrim = 4,
    kCmdCache = 5,
    kCmdWriteZeroes = 6,
    kCmdBlockStatus = 7,
    kCmdResize = 8,
};
enum : uint16_t {
    kCmdFlagFua = 1u << 0,
    kCmdFlagNoHole = 1u << 1,
    kCmdFlagDf = 1u << 2,
    kCmdFlagReqOne = 1u << 3,
    kCmdFlagFastZero = 1u << 4,
    kCmdFlagPayloadLen = 1u << 5,
};

// Replies.
constexpr uint32_t kSimpleReplyMagic = 0x67446698;
constexpr uint32_t kStructuredReplyMagic = 0x668e33ef;
constexpr uint32_t kExtendedReplyMagic = 0x6e8a278c;
constexpr uint16_t kReplyFlagDone = 1u << 0;
enum : uint16_t {
    kReplyNone = 0,
    kReplyOffsetData = 1,
    kReplyOffsetHole = 2,
    kReplyBlockStatus = 5,
    kReplyBlockStatusExt = 6,
    kReplyError = (1u << 15) | 1,
    kReplyErrorOffset = (1u << 15) | 2,
};

// Error values carried on the wire.
enum : uint32_t {
    kErrPerm = 1,
    kErrIo = 5,
    kErrNoMem = 12,
    kErrInval = 22,
    kErrNoSpc = 28,
    kErrOverflow = 75,
    kErrNotSup = 95,
    kErrShutdown = 108,
};

// base:allocation metadata context.
constexpr const char* kMetaBaseAllocation = "base:allocation";
constexpr uint32_t kStateHole = 1u << 0;
constexpr uint32_t kStateZero = 1u << 1;

constexpr uint32_t kMaxOptionLength = 64 * 1024;
constexpr uint32_t kMaxPayload = 32u * 1024 * 1024;  // largest READ/WRITE accepted
constexpr uint16_t kDefaultPort = 10809;

} // namespace userzfs::nbd
