// zap_core.h — ZAP decoding over plain blocks (spec S11).  Knows nothing of
// dnodes: blocks come from a BlockFetcher.
#pragma once

#include "zap.h"

#include <memory>
#include <span>
#include <string_view>

namespace userzfs::zap {

// Decoded fat ZAP header (S11 §3.3).
struct FatHeader {
    uint64_t tableBlock = 0, tableBlocks = 0, tableShift = 0;
    uint64_t nextTableBlock = 0, blocksCopied = 0;
    uint64_t freeBlock = 0, leafCount = 0, entryCount = 0;
};

// What a lookup searches for: a string name or a binary key.
struct ZapQuery {
    bool binary = false;
    std::string_view name;                // string keys, without NUL
    std::span<const uint64_t> words;      // binary keys
    MatchMode mode = MatchMode::Exact;
};

class LeafView;
class PointerTable;

class ZapCore {
public:
    static Result<std::shared_ptr<ZapCore>> open(BlockFetcher fetch, uint32_t blockSize,
                                                 const ZapOpenOptions& options = {});

    bool micro() const { return m_micro; }
    uint64_t salt() const { return m_salt; }
    uint64_t normFlags() const { return m_normFlags; }
    uint64_t flags() const { return m_flags; }
    uint32_t blockSize() const { return m_blockSize; }
    int hashBits() const { return zapHashBits(m_micro, m_flags); }
    const FatHeader& header() const { return m_header; }

    Result<ZapEntry> lookup(const ZapQuery& query);
    Result<void> forEach(const std::function<bool(const ZapEntry&)>& fn);
    Result<uint64_t> count();
    Result<void> verify();   // S11 §6 (zap_verify.cpp)

private:
    ZapCore(BlockFetcher fetch, uint32_t blockSize) : m_fetch(std::move(fetch)), m_blockSize(blockSize) {}

    Result<void> openMicro();
    Result<void> openFat();
    Result<dmu::BlockData> fetch(uint64_t blockId);

    Result<ZapEntry> microLookup(const ZapQuery& query);
    Result<void> microForEach(const std::function<bool(const ZapEntry&)>& fn);
    Result<ZapEntry> fatLookup(const ZapQuery& query);
    Result<void> fatForEach(const std::function<bool(const ZapEntry&)>& fn);
    Result<void> verifyMicro();
    Result<void> verifyFat();

    // Truncated hash of a query (S11 §5.1).
    Result<uint64_t> queryHash(const ZapQuery& query) const;
    // Normalisation flags used for comparing names in `mode` (S11 §5.4).
    uint64_t matchFlags(MatchMode mode) const;
    Result<bool> namesMatch(std::string_view stored, const ZapQuery& query) const;

    BlockFetcher m_fetch;
    uint32_t m_blockSize = 0;
    ZapOpenOptions m_options;
    int m_blockShift = 0;          // bs = log2(B), fat ZAPs only
    dmu::BlockData m_block0;
    bool m_micro = false;
    uint64_t m_salt = 0, m_normFlags = 0, m_flags = 0;
    FatHeader m_header;

    friend class PointerTable;
};

} // namespace userzfs::zap
