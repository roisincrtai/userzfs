// zap.cpp — Zap: a ZAP object read through its dnode (spec S11).
#include "zap.h"
#include "zap_core.h"

namespace userzfs::zap {

std::string ZapEntry::valueString() const {
    std::string out;
    out.reserve(values.size() * intSize);
    for (uint64_t v : values)
        for (int i = intSize - 1; i >= 0; --i) out.push_back(char(uint8_t(v >> (8 * i))));
    return out;
}

Zap::Zap(std::shared_ptr<ZapCore> core)
    : m_core(std::move(core)),
      m_micro(m_core->micro()),
      m_salt(m_core->salt()),
      m_normFlags(m_core->normFlags()),
      m_flags(m_core->flags()),
      m_blockSize(m_core->blockSize()) {}

Result<Zap> Zap::open(BlockFetcher fetch, uint32_t blockSize) { return open(std::move(fetch), blockSize, ZapOpenOptions{}); }

Result<Zap> Zap::open(BlockFetcher fetch, uint32_t blockSize, const ZapOpenOptions& options) {
    auto core = ZapCore::open(std::move(fetch), blockSize, options);
    if (!core) return core.error();
    return Zap(std::move(*core));
}

Result<Zap> Zap::open(dmu::Dnode dnode) { return open(std::move(dnode), ZapOpenOptions{}); }

Result<Zap> Zap::open(dmu::Dnode dnode, const ZapOpenOptions& options) {
    // The ZAP's blocks are the object's level-0 data blocks (S11 §2.1).
    auto dn = std::make_shared<dmu::Dnode>(std::move(dnode));
    const uint32_t blockSize = dn->info().dataBlockSize;
    return open([dn](uint64_t blockId) { return dn->block(0, blockId); }, blockSize, options);
}

Result<ZapEntry> Zap::lookup(const std::string& name) { return lookup(name, MatchMode::Exact); }

Result<ZapEntry> Zap::lookup(const std::string& name, MatchMode mode) {
    ZapQuery q;
    q.name = name;
    q.mode = mode;
    return m_core->lookup(q);
}

Result<ZapEntry> Zap::lookupKey(std::span<const uint64_t> key) {
    ZapQuery q;
    q.binary = true;
    q.words = key;
    return m_core->lookup(q);
}

Result<uint64_t> Zap::lookupUint64(const std::string& name) {
    auto e = lookup(name);
    if (!e) return e.error();
    // S11 §5.4.3: any integer size widens to 64 bits; the count must be 1.
    if (e->values.size() != 1)
        return makeError(UZFS_EINVAL, "ZAP: '" + name + "' holds " + std::to_string(e->values.size()) + " integers, not 1");
    return e->values[0];
}

Result<void> Zap::forEach(const std::function<bool(const ZapEntry&)>& fn) { return m_core->forEach(fn); }

Result<uint64_t> Zap::count() { return m_core->count(); }

Result<void> Zap::verify() { return m_core->verify(); }

} // namespace userzfs::zap
