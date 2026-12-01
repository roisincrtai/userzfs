// l2arc.cpp — cache devices in the S27 persistent format: geometry, header,
// rotary writing with log blocks, rebuild, verified reads.

#include "l2arc.h"

#include "../codec/byteorder.h"
#include "../codec/checksum.h"
#include "../codec/compress.h"

#include <algorithm>
#include <cstring>

namespace userzfs::cache {

namespace {

using codec::load64;
using codec::store64;
constexpr ByteOrder kNative = codec::hostByteOrder();
constexpr uint8_t kOff = uint8_t(codec::CompressAlgo::Off);
constexpr uint8_t kLz4 = uint8_t(codec::CompressAlgo::Lz4);
constexpr uint8_t kFletcher4 = 7;

uint64_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

void putPointer(uint8_t* p, const LogPointer& lp) {
    store64(p + 0, lp.address, kNative);
    store64(p + 8, lp.payloadSize, kNative);
    store64(p + 16, lp.payloadStart, kNative);
    store64(p + 24, lp.props, kNative);
    for (int i = 0; i < 4; ++i) store64(p + 32 + 8 * i, lp.cksum.w[i], kNative);
}

LogPointer getPointer(const uint8_t* p, ByteOrder o) {
    LogPointer lp;
    lp.address = load64(p + 0, o);
    lp.payloadSize = load64(p + 8, o);
    lp.payloadStart = load64(p + 16, o);
    lp.props = load64(p + 24, o);
    for (int i = 0; i < 4; ++i) lp.cksum.w[i] = load64(p + 32 + 8 * i, o);
    return lp;
}

// Fletcher-4 in native order (S27 §5.4 step 3, §5.5.3 step 3).
Cksum fletcher4Native(std::span<const uint8_t> data) {
    auto s = codec::computeChecksum(codec::ChecksumAlgo::Fletcher4, data, kNative);
    return s ? *s : Cksum{};
}

// The block pointer's own checksum over stored bytes (S27 §5.4 R2).
bool verifiesAgainst(const format::BlockPointer& bp, std::span<const uint8_t> stored) {
    if (bp.crypt != format::CryptVariant::None) return false;
    auto s = codec::computeChecksum(codec::ChecksumAlgo(bp.checksum), stored, bp.contentOrder);
    return s && *s == bp.cksum;
}

} // namespace

size_t L2KeyHash::operator()(const L2Key& k) const { return size_t(mix(k.w0 ^ mix(k.w1))); }

L2Key l2KeyOf(const format::BlockPointer& bp) { return L2Key{bp.words[0], bp.words[1]}; }

bool rotaryOverlap(uint64_t b, uint64_t t, uint64_t x) {
    if (b < t) return b <= x && x <= t;
    if (b > t) return x <= t || x >= b;
    return x == t;
}

// --- open, header, rebuild ----------------------------------------------------

Result<std::shared_ptr<L2Device>> L2Device::open(std::shared_ptr<platform::Device> dev, const std::string& path,
                                                 const Params& p) {
    const auto& di = dev->info();
    if (p.writable && di.readOnly) return makeError(UZFS_EROFS, path + " is read-only");
    std::shared_ptr<L2Device> d(new L2Device());
    d->m_dev = std::move(dev);
    d->m_path = path;
    d->m_p = p;
    d->m_unit = uint64_t(1) << std::max<uint32_t>(9, p.ashift);
    d->m_headerSize = std::max<uint64_t>(512, d->m_unit);
    const uint64_t a = di.size / (256 << 10) * (256 << 10);   // A (S05 §2.1)
    if (a < kL2HeaderOffset + d->m_headerSize + kL2BackLabels + 4 * (1ull << 20))
        return makeError(UZFS_EINVAL, path + " is too small for a cache device");
    d->m_start = kL2HeaderOffset + d->m_headerSize;              // S
    d->m_end = a - kL2BackLabels;                                // E
    // N_e (S27 §5.3 step 4).
    d->m_ne = d->m_end < kL2MinSizeForLogs ? 0 : std::min<uint64_t>((d->m_end - d->m_start) >> 24, kL2MaxEntries);
    d->freshState();
    const bool acceptable = d->readHeader();
    if (acceptable && d->m_ne > 0) {
        if (p.rebuild) d->rebuild();
        else d->m_rebuildResult = "disabled";
        if (d->m_rebuilt == 0 && d->m_rebuildResult != "disabled" && p.writable) {
            d->freshState();   // no valid log blocks: start over (§5.4 after the loop)
            d->m_dirty = true;
        }
    } else {
        d->freshState();
        d->m_dirty = true;     // §5.3 step 6 / §5.5.1
        if (acceptable) d->m_rebuildResult = "no log blocks (N_e = 0)";
    }
    if (p.writable && d->m_dirty) {
        if (auto r = d->writeHeader(); !r) return r.error();
    }
    return d;
}

void L2Device::freshState() {
    m_hand = m_start;
    m_evict = m_start;
    m_first = true;
    m_newest = m_second = LogPointer{};
    m_logBytes = m_logCount = 0;
    m_logBlocks.clear();
    m_open.clear();
    m_openStart = m_openPayload = 0;
    m_index.clear();
    m_byOffset.clear();
    m_allocated = 0;
}

Result<void> L2Device::writeHeader() {
    std::vector<uint8_t> h(m_headerSize, 0);
    uint8_t* p = h.data();
    store64(p + 0, kL2HeaderMagic, kNative);
    store64(p + 8, kL2Version, kNative);
    store64(p + 16, m_p.poolGuid, kNative);
    store64(p + 24, m_p.deviceGuid, kNative);
    store64(p + 32, m_ne, kNative);
    store64(p + 40, m_evict, kNative);
    store64(p + 48, m_first ? 1 : 0, kNative);
    store64(p + 56, m_start, kNative);
    store64(p + 64, m_end, kNative);
    putPointer(p + 72, m_newest);
    putPointer(p + 136, m_second);
    store64(p + 200, m_logBytes, kNative);
    store64(p + 208, m_logCount, kNative);
    // trim time and state (216, 224): no whole-device trim recorded (0, none)
    if (auto r = codec::embeddedChecksumWrite(codec::EmbeddedKind::Label, h, codec::labelVerifier(kL2HeaderOffset));
        !r)
        return r;
    if (auto r = m_dev->write(kL2HeaderOffset, h); !r) {
        m_ioErrors.fetch_add(1);
        return r;
    }
    m_dirty = false;
    return {};
}

bool L2Device::readHeader() {
    std::vector<uint8_t> h(m_headerSize);
    if (!m_dev->read(kL2HeaderOffset, h)) return false;
    if (!codec::embeddedChecksumVerify(codec::EmbeddedKind::Label, h, codec::labelVerifier(kL2HeaderOffset))) return false;
    ByteOrder o;
    if (load64(h.data(), kNative) == kL2HeaderMagic) o = kNative;
    else if (load64(h.data(), kNative) == codec::bswap64(kL2HeaderMagic))
        o = kNative == ByteOrder::Little ? ByteOrder::Big : ByteOrder::Little;
    else return false;
    const uint8_t* p = h.data();
    if (load64(p + 8, o) != kL2Version || load64(p + 16, o) != m_p.poolGuid || load64(p + 24, o) != m_p.deviceGuid ||
        load64(p + 32, o) != m_ne || load64(p + 64, o) != m_end)
        return false;
    const uint64_t evict = load64(p + 40, o);
    if (!rotaryOverlap(m_start, m_end, evict)) return false;
    // §5.4 state: evict, hand, first; the pointers.
    m_evict = std::max(evict, m_start);
    m_first = (load64(p + 48, o) & 1) != 0;
    m_newest = getPointer(p + 72, o);
    m_second = getPointer(p + 136, o);
    m_hand = m_newest.zero() ? m_start : std::max(m_newest.address + m_newest.storedSize(), m_start);
    m_logBytes = load64(p + 200, o);
    m_logCount = load64(p + 208, o);
    return true;
}

bool L2Device::pointerValid(const LogPointer& p) const {
    if (p.zero()) return false;
    const uint64_t s = p.storedSize();
    const uint64_t last = p.address + s - 1;
    const uint64_t ps = p.payloadStart;
    if (s == 0 || s > kL2LogBlockSize || ps < m_start || last > m_end || p.address < m_start) return false;
    if (m_first) return last < m_hand;
    return !(rotaryOverlap(ps, last, m_hand) || rotaryOverlap(ps, last, m_evict) || rotaryOverlap(m_hand, m_evict, ps) ||
             rotaryOverlap(m_hand, m_evict, last));
}

void L2Device::rebuild() {
    LogPointer p0 = m_newest, p1 = m_second;
    m_logBlocks.clear();
    uint64_t blocks = 0;
    bool error = false;
    std::vector<uint8_t> block(kL2LogBlockSize);
    for (uint64_t guard = 0; guard < (m_end - m_start) / 512 + 1; ++guard) {
        if (!pointerValid(p0)) break;                                       // step 1
        const uint64_t s = p0.storedSize();
        std::vector<uint8_t> stored(s);
        if (!m_dev->read(p0.address, stored)) { error = true; break; }     // step 2
        if (fletcher4Native(stored) != p0.cksum) { error = true; break; }   // step 3
        if (p0.compression() == kOff) {                                     // step 4
            if (s != kL2LogBlockSize) { error = true; break; }
            block = stored;
        } else if (p0.compression() == kLz4) {
            if (!codec::decompress(kLz4, stored, block)) { error = true; break; }
        } else {
            error = true;
            break;
        }
        ByteOrder o;                                                        // step 5
        if (load64(block.data(), kNative) == kL2LogMagic) o = kNative;
        else if (load64(block.data(), kNative) == codec::bswap64(kL2LogMagic))
            o = kNative == ByteOrder::Little ? ByteOrder::Big : ByteOrder::Little;
        else { error = true; break; }
        // step 6: entries N_e − 1 down to 0
        for (uint64_t i = m_ne; i-- > 0;) {
            const uint8_t* e = block.data() + 128 + i * 64;
            const uint64_t props = load64(e + 24, o);
            if ((props >> 56) & 1) continue;                                // protected (S28): not handled
            const L2Key k{load64(e + 0, o), load64(e + 8, o)};
            if (m_index.count(k)) continue;
            Entry en;
            en.address = load64(e + 32, o);
            en.birth = load64(e + 16, o);
            en.lsize = ((props & 0xffff) + 1) * 512;
            en.psize = (((props >> 16) & 0xffff) + 1) * 512;
            en.compression = uint8_t((props >> 32) & 0x7f);
            en.metadata = ((props >> 48) & 0xff) == 2;
            en.asize = uint32_t(roundA(en.psize));
            if (en.address < m_start || en.address + en.asize > m_end) continue;
            if (m_byOffset.count(en.address)) continue;   // a newer buffer took its place
            m_index[k] = en;
            m_byOffset[en.address] = k;
            m_allocated += en.asize;
            ++m_rebuilt;
        }
        m_logBlocks[p0.address] = s;
        ++blocks;
        if (!m_first && rotaryOverlap(p1.payloadStart, p0.payloadStart, m_evict)) break;   // step 7
        const LogPointer prev = getPointer(block.data() + 8, o);                          // step 8
        p0 = p1;
        p1 = prev;
    }
    // The index may hold entries the map no longer points to (superseded): recount.
    m_allocated = 0;
    for (auto it = m_index.begin(); it != m_index.end();) {
        auto bo = m_byOffset.find(it->second.address);
        if (bo == m_byOffset.end() || !(bo->second == it->first)) {
            it = m_index.erase(it);
            continue;
        }
        m_allocated += it->second.asize;
        ++it;
    }
    m_rebuilt = m_index.size();
    m_rebuildResult = error ? "aborted, restored " + std::to_string(m_rebuilt) + " blocks"
                      : blocks == 0 ? "no valid log blocks"
                                    : "successful, restored " + std::to_string(m_rebuilt) + " blocks";
}

std::string L2Device::rebuildResult() const {
    std::shared_lock<std::shared_mutex> lock(m_mu);
    return m_rebuildResult;
}

bool L2Device::wrapped() const {
    std::shared_lock<std::shared_mutex> lock(m_mu);
    return !m_first;
}

// --- writing ------------------------------------------------------------------

void L2Device::eraseEntry(std::unordered_map<L2Key, Entry, L2KeyHash>::iterator it) {
    m_allocated -= it->second.asize;
    auto bo = m_byOffset.find(it->second.address);
    if (bo != m_byOffset.end() && bo->second == it->first) m_byOffset.erase(bo);
    m_index.erase(it);
}

void L2Device::evictRange(uint64_t from, uint64_t to) {
    if (to <= from) return;
    auto it = m_byOffset.lower_bound(from);
    if (it != m_byOffset.begin()) {
        auto prev = std::prev(it);
        auto e = m_index.find(prev->second);
        if (e != m_index.end() && e->second.address + e->second.asize > from) eraseEntry(e);
    }
    it = m_byOffset.lower_bound(from);
    while (it != m_byOffset.end() && it->first < to) {
        auto e = m_index.find(it->second);
        ++it;
        if (e != m_index.end()) eraseEntry(e);
    }
    // Log blocks in the range are gone too (log bytes/count are informative).
    auto lb = m_logBlocks.lower_bound(from);
    if (lb != m_logBlocks.begin() && std::prev(lb)->first + std::prev(lb)->second > from) --lb;
    while (lb != m_logBlocks.end() && lb->first < to) {
        m_logBytes -= std::min(m_logBytes, lb->second);
        m_logCount -= m_logCount ? 1 : 0;
        lb = m_logBlocks.erase(lb);
    }
}

void L2Device::plan(uint64_t w) {
    if (m_hand + w > m_end) {   // wrap (§5.5.2)
        evictRange(m_hand, m_end);
        m_hand = m_start;
        m_evict = m_start;
        m_first = false;
        m_dirty = true;
    }
    if (!m_first) {
        const uint64_t to = m_hand + w;
        if (to > m_evict) {
            m_evict = to;
            m_dirty = true;
        }
        evictRange(m_hand, to);
    }
}

Result<uint64_t> L2Device::write(const L2Candidate& c) {
    if (!m_p.writable || !c.stored || c.stored->size() != c.psize || c.psize == 0) return uint64_t(0);
    if (c.psize % 512 || c.lsize % 512 || c.lsize > (uint64_t(1) << 25) || c.psize > (uint64_t(1) << 25)) return uint64_t(0);
    const uint64_t asize = roundA(c.psize);
    std::unique_lock<std::shared_mutex> lock(m_mu);
    const bool commitAfter = m_ne > 0 && m_open.size() + 1 == m_ne;
    const uint64_t w = asize + (commitAfter ? kL2LogBlockSize : 0);
    if (w > (m_end - m_start) / 4) return uint64_t(0);   // §5.5.2 batch bound
    const L2Key k{c.w0, c.w1};
    if (auto it = m_index.find(k); it != m_index.end()) {
        if (it->second.birth == c.birth && it->second.psize == c.psize) return uint64_t(0);
        eraseEntry(it);
    }
    plan(w);
    std::vector<uint8_t> padded;
    std::span<const uint8_t> out(*c.stored);
    if (asize != c.psize) {
        padded.assign(size_t(asize), 0);
        std::memcpy(padded.data(), c.stored->data(), size_t(c.psize));
        out = padded;
    }
    const uint64_t at = m_hand;
    if (auto r = m_dev->write(at, out); !r) {
        m_ioErrors.fetch_add(1);
        return r.error();
    }
    m_hand += asize;
    m_dirty = true;
    Entry en;
    en.address = at;
    en.asize = uint32_t(asize);
    en.birth = c.birth;
    en.lsize = c.lsize;
    en.psize = c.psize;
    en.compression = c.compression;
    en.metadata = c.metadata;
    m_byOffset[at] = k;
    m_index[k] = en;
    m_allocated += asize;
    m_writes.fetch_add(1);
    m_bytesWritten.fetch_add(asize);
    if (m_ne > 0) {   // log entry (§3.7)
        std::array<uint8_t, 64> e{};
        store64(e.data() + 0, c.w0, kNative);
        store64(e.data() + 8, c.w1, kNative);
        store64(e.data() + 16, c.birth, kNative);
        const uint64_t props = (c.lsize / 512 - 1) | ((c.psize / 512 - 1) << 16) | (uint64_t(c.compression & 0x7f) << 32) |
                               (uint64_t(c.prefetch ? 1 : 0) << 39) | (uint64_t(c.metadata ? 2 : 1) << 48) |
                               (uint64_t(c.mfu ? 3 : 1) << 57);
        store64(e.data() + 24, props, kNative);
        store64(e.data() + 32, at, kNative);
        if (m_open.empty()) {
            m_openStart = at;
            m_openPayload = 0;
        }
        m_open.push_back(e);
        m_openPayload += asize;
        if (m_open.size() == m_ne)
            if (auto r = commitLogBlock(); !r) return r.error();
    }
    return asize;
}

Result<void> L2Device::commitLogBlock() {
    std::vector<uint8_t> block(kL2LogBlockSize, 0);
    store64(block.data(), kL2LogMagic, kNative);
    putPointer(block.data() + 8, m_second);   // two commits earlier (§5.5.3 step 1)
    for (size_t i = 0; i < m_open.size(); ++i) std::memcpy(block.data() + 128 + i * 64, m_open[i].data(), 64);
    // lz4 when it saves at least one sector (step 2).
    std::vector<uint8_t> stored;
    uint8_t comp = kOff;
    std::vector<uint8_t> dst(kL2LogBlockSize - m_unit);
    auto n = codec::compress(kLz4, block, dst);
    if (n && *n > 0) {
        dst.resize(size_t(roundA(*n)));
        std::fill(dst.begin() + std::ptrdiff_t(*n), dst.end(), 0);
        stored = std::move(dst);
        comp = kLz4;
    } else {
        stored = std::move(block);
    }
    const uint64_t s = stored.size();
    LogPointer lp;
    lp.address = m_hand;
    lp.payloadSize = m_openPayload;
    lp.payloadStart = m_openStart;
    lp.props = (kL2LogBlockSize / 512 - 1) | ((s / 512 - 1) << 16) | (uint64_t(comp) << 32) | (uint64_t(kFletcher4) << 40);
    lp.cksum = fletcher4Native(stored);                                        // step 3
    m_open.clear();
    if (m_hand + s > m_end) return {};   // cannot happen: plan() reserved the room
    if (auto r = m_dev->write(m_hand, stored); !r) {                           // step 5
        m_ioErrors.fetch_add(1);
        return {};   // the header keeps naming the last good blocks (§5.5.4)
    }
    m_second = m_newest;                                                       // step 4
    m_newest = lp;
    m_logBlocks[m_hand] = s;
    m_hand += s;
    m_logBytes += s;
    ++m_logCount;
    m_dirty = true;
    return {};
}

Result<void> L2Device::finishBatch() {
    std::unique_lock<std::shared_mutex> lock(m_mu);
    if (!m_p.writable || !m_dirty) return {};
    if (auto r = m_dev->flush(); !r) m_ioErrors.fetch_add(1);   // recommended before the header (§5.5.4)
    return writeHeader();
}

// --- reading --------------------------------------------------------------------

Result<std::pair<Bytes, uint8_t>> L2Device::read(const format::BlockPointer& bp) {
    std::shared_lock<std::shared_mutex> lock(m_mu);
    auto it = m_index.find(l2KeyOf(bp));
    if (it == m_index.end() || it->second.birth != bp.effectivePhysicalBirth() || it->second.psize != bp.psize ||
        it->second.lsize != bp.lsize || it->second.compression != bp.compression) {
        m_misses.fetch_add(1);
        return makeError(UZFS_ENOENT, "not cached");
    }
    const Entry e = it->second;
    std::vector<uint8_t> buf(e.asize);
    auto r = m_dev->read(e.address, buf);
    lock.unlock();
    if (!r) {
        m_ioErrors.fetch_add(1);
        drop(bp);
        return makeError(UZFS_EIO, r.error().message);
    }
    buf.resize(size_t(e.psize));
    if (!verifiesAgainst(bp, buf)) {
        m_cksumErrors.fetch_add(1);
        drop(bp);
        return makeError(UZFS_ECKSUM, "cache device returned other bytes");
    }
    m_hits.fetch_add(1);
    m_bytesRead.fetch_add(e.asize);
    return std::make_pair(Bytes(std::make_shared<const std::vector<uint8_t>>(std::move(buf))), e.compression);
}

bool L2Device::contains(const format::BlockPointer& bp) const {
    std::shared_lock<std::shared_mutex> lock(m_mu);
    auto it = m_index.find(l2KeyOf(bp));
    return it != m_index.end() && it->second.birth == bp.effectivePhysicalBirth() && it->second.psize == bp.psize;
}

void L2Device::drop(const format::BlockPointer& bp) {
    std::unique_lock<std::shared_mutex> lock(m_mu);
    auto it = m_index.find(l2KeyOf(bp));
    if (it != m_index.end()) eraseEntry(it);
}

void L2Device::clear() {
    std::unique_lock<std::shared_mutex> lock(m_mu);
    m_index.clear();
    m_byOffset.clear();
    m_allocated = 0;
}

CacheDeviceInfo L2Device::info() const {
    std::shared_lock<std::shared_mutex> lock(m_mu);
    CacheDeviceInfo i;
    i.path = m_path;
    i.guid = m_p.deviceGuid;
    i.size = m_end - m_start;
    i.allocated = m_allocated;
    i.entries = m_index.size();
    i.hits = m_hits.load();
    i.misses = m_misses.load();
    i.writes = m_writes.load();
    i.bytesWritten = m_bytesWritten.load();
    i.bytesRead = m_bytesRead.load();
    i.checksumErrors = m_cksumErrors.load();
    i.ioErrors = m_ioErrors.load();
    i.wrapped = !m_first;
    i.logEntries = m_ne;
    i.logBlocks = m_logCount;
    i.rebuilt = m_rebuilt;
    i.rebuild = m_rebuildResult;
    return i;
}

} // namespace userzfs::cache
