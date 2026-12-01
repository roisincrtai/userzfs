// zil.h — intent logs (spec S17): the header, the chain walk of §4, the
// record layouts of §2.11 and the replay of filesystem records (§5.5.1).
#pragma once

#include "zpl.h"

#include "../format/blkptr.h"

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace userzfs::zpl {

// The 192-byte header (S17 §2.1).
struct ZilHeader {
    uint64_t claimTxg = 0, replaySeq = 0;
    format::BlockPointer log = format::holeBlockPointer();
    uint64_t claimBlockSeq = 0, flags = 0, claimRecordSeq = 0;
    bool allZero = true;
    static constexpr uint64_t kReplayNeeded = 0x1, kClaimRecordSeqValid = 0x2;
    static Result<ZilHeader> decode(std::span<const uint8_t> raw, ByteOrder order);
    Result<std::vector<uint8_t>> encode(ByteOrder order) const;
    bool hasChain() const { return !log.isHole(); }
};

// Record types (S17 §3.1).
namespace tx {
constexpr uint64_t kCreate = 1, kMkdir = 2, kMkxattr = 3, kSymlink = 4, kRemove = 5, kRmdir = 6, kLink = 7, kRename = 8,
                   kWrite = 9, kTruncate = 10, kSetattr = 11, kAclV0 = 12, kAcl = 13, kCreateAcl = 14, kCreateAttr = 15,
                   kCreateAclAttr = 16, kMkdirAcl = 17, kMkdirAttr = 18, kMkdirAclAttr = 19, kWrite2 = 20,
                   kSetSaXattr = 21, kRenameExchange = 22, kRenameWhiteout = 23, kCloneRange = 24;
constexpr uint64_t kCaseInsensitive = uint64_t(1) << 63;
bool outOfOrder(uint64_t type);
} // namespace tx

struct ZilRecord {
    uint64_t type = 0;          // without bit 63
    bool caseInsensitive = false;
    uint64_t txg = 0, seq = 0;
    std::span<const uint8_t> bytes;   // the whole record, reclen bytes
    ByteOrder order = ByteOrder::Little;
    uint64_t u64(size_t off) const;
};

// Raw lsize bytes at a log block pointer's DVA (no checksum verification).
using RawBlockReader = std::function<Result<std::vector<uint8_t>>(const format::BlockPointer&)>;

struct WalkResult {
    uint64_t lastBlockSeq = 0, lastRecordSeq = 0;
    uint64_t blocksVisited = 0, recordsVisited = 0;
    bool recordError = false;   // a block's record area was corrupt (§4.3)
};
// The walk of S17 §4.1.  bounded: the claim bounds of the header apply.
// visitBlock(bp, seq) runs before the block is read; returning false stops
// the walk (the block's records are not visited).  visitRecord likewise.
Result<WalkResult> walkIntentLog(const RawBlockReader& read, const ZilHeader& h, bool bounded,
                                 const std::function<bool(const format::BlockPointer&, uint64_t)>& visitBlock,
                                 const std::function<bool(const ZilRecord&)>& visitRecord);

// How a writer's TX_SETATTR masks are encoded (S17 §3.3, Q3).
enum class SetattrConvention { Linux, Bsd, Unknown };

// Replay of filesystem records (S17 §5.5.1) into `fs` (one txg; no access
// checks, nothing logged).
class FsReplayer {
public:
    // readBlock: a verified read of an indirect write's data block.
    FsReplayer(Filesystem& fs, SetattrConvention conv, bool wholeBlock,
               std::function<Result<dmu::BlockData>(const format::BlockPointer&)> readBlock)
        : m_fs(fs), m_conv(conv), m_wholeBlock(wholeBlock), m_read(std::move(readBlock)) {
        m_fs.setReplaying(true);
    }
    ~FsReplayer() { m_fs.setReplaying(false); }
    // Whether a record can be replayed here (checked for every record
    // before anything is applied).
    static Result<void> supported(const ZilRecord& r, SetattrConvention conv);
    Result<void> apply(const ZilRecord& r);
    Result<void> finish();   // drops an incomplete split write (§5.5 step 3.4)

private:
    Result<void> applyWrite(uint64_t object, uint64_t offset, std::span<const uint8_t> data);
    Filesystem& m_fs;
    SetattrConvention m_conv;
    bool m_wholeBlock;
    std::function<Result<dmu::BlockData>(const format::BlockPointer&)> m_read;
    struct Pending {
        uint64_t txg = 0, object = 0, offset = 0, lastSeq = 0;
        std::vector<uint8_t> data;
    };
    std::optional<Pending> m_pending;
};

} // namespace userzfs::zpl
