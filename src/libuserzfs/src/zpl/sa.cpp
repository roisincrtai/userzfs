// sa.cpp — system attributes (S34): registry, layouts, SA buffers, legacy
// znodes and the bonus/spill split.
#include "sa.h"

#include "zapio.h"
#include "../codec/byteorder.h"
#include "../zap/zap_writer.h"

#include <cstdlib>
#include <algorithm>
#include <cstring>

namespace userzfs::zpl {
namespace {

using codec::load16;
using codec::load32;
using codec::load64;

// S34 §3.6, table order.
const AttrDef kDefs[kAttrCount] = {
    {"ZPL_ATIME", 16, 0},     {"ZPL_MTIME", 16, 0},    {"ZPL_CTIME", 16, 0},     {"ZPL_CRTIME", 16, 0},
    {"ZPL_GEN", 8, 0},        {"ZPL_MODE", 8, 0},      {"ZPL_SIZE", 8, 0},       {"ZPL_PARENT", 8, 0},
    {"ZPL_LINKS", 8, 0},      {"ZPL_XATTR", 8, 0},     {"ZPL_RDEV", 8, 0},       {"ZPL_FLAGS", 8, 0},
    {"ZPL_UID", 8, 0},        {"ZPL_GID", 8, 0},       {"ZPL_PAD", 32, 0},       {"ZPL_ZNODE_ACL", 88, 3},
    {"ZPL_DACL_COUNT", 8, 0}, {"ZPL_SYMLINK", 0, 3},   {"ZPL_SCANSTAMP", 32, 3}, {"ZPL_DACL_ACES", 0, 4},
    {"ZPL_DXATTR", 0, 3},     {"ZPL_PROJID", 8, 0},    {"ZPL_SEQ", 8, 0},
};

// Legacy znode field offsets (S34 §3.5) for attributes 0 … 15.
const size_t kZnodeOffsets[16] = {0, 16, 32, 48, 64, 72, 80, 88, 96, 104, 112, 120, 128, 136, 144, 176};

Error corrupt(const std::string& m) { return makeError(UZFS_ECORRUPT, "SA: " + m); }

size_t round8(size_t x) { return (x + 7) / 8 * 8; }
size_t round512(size_t x) { return (x + 511) / 512 * 512; }

void swapWords(std::vector<uint8_t>& b, size_t w) {
    for (size_t off = 0; off + w <= b.size(); off += w) std::reverse(b.begin() + off, b.begin() + off + w);
}

// S36 §2.5: FUID-format ACEs; the kind is read from the swapped flags, and
// owner@/group@/everyone@ entries are 8 bytes whatever their type (the
// reference's rule).  After the swap the bytes are in order `want`.
void swapAces(std::vector<uint8_t>& b, ByteOrder want) {
    size_t off = 0;
    while (off + 8 <= b.size()) {
        std::reverse(b.begin() + off, b.begin() + off + 2);
        std::reverse(b.begin() + off + 2, b.begin() + off + 4);
        std::reverse(b.begin() + off + 4, b.begin() + off + 8);
        const uint16_t type = load16(b.data() + off, want), flags = load16(b.data() + off + 2, want);
        const uint16_t kind = flags & 0x7040;
        const bool abstract = kind == 0x1000 || kind == 0x2040 || kind == 0x4000;
        size_t size = (type >= 5 && type <= 8) ? 48 : 16;
        if (abstract) size = 8;
        if (!abstract && off + 16 <= b.size()) std::reverse(b.begin() + off + 8, b.begin() + off + 16);
        off += size;
    }
}

void convert(std::vector<uint8_t>& b, uint8_t swap, ByteOrder want) {
    switch (swap) {
    case 0: swapWords(b, 8); break;
    case 1: swapWords(b, 4); break;
    case 2: swapWords(b, 2); break;
    case 4: swapAces(b, want); break;
    default: break;
    }
}

} // namespace

const AttrDef& attrDef(A a) { return kDefs[size_t(a)]; }

void SaTable::addEntry(const RegEntry& e) {
    m_entries[e.num] = e;
    for (int i = 0; i < kAttrCount; ++i)
        if (e.name == kDefs[i].name) m_byAttr[size_t(i)] = e.num;
}

const RegEntry* SaTable::entry(uint16_t num) const {
    auto it = m_entries.find(num);
    return it == m_entries.end() ? nullptr : &it->second;
}

const std::vector<uint16_t>* SaTable::layout(uint16_t number) const {
    auto it = m_layouts.find(number);
    return it == m_layouts.end() ? nullptr : &it->second;
}

std::optional<A> SaTable::attrOf(uint16_t num) const {
    for (int i = 0; i < kAttrCount; ++i)
        if (m_byAttr[size_t(i)] == num) return A(i);
    return std::nullopt;
}

Result<SaTable> SaTable::load(write::ObjectWriter& os, uint64_t saMaster) {
    SaTable t;
    t.m_saMaster = saMaster;
    if (saMaster) {
        auto reg = zapGet(os, saMaster, "REGISTRY");
        if (!reg) return reg.error();
        auto lay = zapGet(os, saMaster, "LAYOUTS");
        if (!lay) return lay.error();
        t.m_registry = reg->value_or(0);
        t.m_layoutsObj = lay->value_or(0);
    }
    if (t.m_registry) {   // S34 §5.1 step 1
        auto z = openZap(os, t.m_registry);
        if (!z) return z.error();
        std::vector<RegEntry> entries;
        if (auto r = z->forEach([&](const zap::ZapEntry& e) {
                if (e.values.empty()) return true;
                const uint64_t v = e.values[0];
                RegEntry r;
                r.name = e.name;
                r.num = uint16_t(v & 0xFFFF);
                r.swap = uint8_t((v >> 16) & 0xFF);
                r.length = uint16_t((v >> 24) & 0xFFFF);
                entries.push_back(r);
                return true;
            });
            !r)
            return r.error();
        if (entries.empty()) return corrupt("empty registry (S34 §5.1)");
        for (const auto& e : entries) {
            if (t.m_entries.count(e.num)) return corrupt("two registry entries with number " + std::to_string(e.num));
            t.addEntry(e);
        }
    }
    // Step 2: legacy numbers not in the registry.
    for (int i = 0; i < 16; ++i)
        if (!t.m_entries.count(uint16_t(i))) {
            bool named = t.m_byAttr[size_t(i)].has_value();
            if (!named) t.addEntry({kDefs[i].name, uint16_t(i), kDefs[i].swap, kDefs[i].length});
        }
    if (t.m_layoutsObj) {   // step 4
        auto z = openZap(os, t.m_layoutsObj);
        if (!z) return z.error();
        Error bad{UZFS_OK, ""};
        if (auto r = z->forEach([&](const zap::ZapEntry& e) {
                char* end = nullptr;
                const unsigned long n = std::strtoul(e.name.c_str(), &end, 10);
                if (e.name.empty() || *end || n < 2 || n > 1023) {
                    bad = corrupt("layout name '" + e.name + "'");
                    return false;
                }
                std::vector<uint16_t> list;
                for (uint64_t a : e.values) {
                    if (!t.m_entries.count(uint16_t(a))) {
                        bad = corrupt("layout " + e.name + " names unknown attribute " + std::to_string(a));
                        return false;
                    }
                    list.push_back(uint16_t(a));
                }
                t.m_layouts[uint16_t(n)] = std::move(list);
                return true;
            });
            !r)
            return r.error();
        if (bad.code != UZFS_OK) return bad;
        if (t.m_layouts.empty()) return corrupt("empty layouts object (S34 §5.1)");
    }
    bool complete = t.m_registry != 0;
    for (int i = 0; i < kAttrsRegistered; ++i)
        if (!t.m_byAttr[size_t(i)]) complete = false;
    t.m_registryComplete = complete;
    return t;
}

Result<void> SaTable::ensureRegistered(write::ObjectWriter& os) {
    if (m_registryComplete) return {};
    if (!m_saMaster) return makeError(UZFS_ENOTSUP, "filesystem has no SA master node");
    const bool fresh = m_registry == 0;
    if (fresh) {   // S34 §5.4.1
        auto r = zap::ZapWriter::create(os, 46);
        if (!r) return r.error();
        m_registry = *r;
        if (auto w = zap::ZapWriter(os, m_saMaster).setUint64("REGISTRY", m_registry); !w) return w;
    }
    zap::ZapWriter w(os, m_registry);
    uint16_t next = fresh ? 16 : uint16_t(m_entries.size());
    // Names registered in this registry so far (legacy defaults are implicit).
    std::vector<bool> stored(kAttrCount, false);
    if (!fresh) {
        auto z = openZap(os, m_registry);
        if (!z) return z.error();
        if (auto r = z->forEach([&](const zap::ZapEntry& e) {
                for (int i = 0; i < kAttrCount; ++i)
                    if (e.name == kDefs[i].name) stored[size_t(i)] = true;
                return true;
            });
            !r)
            return r.error();
        auto c = z->count();
        if (!c) return c.error();
        next = uint16_t(*c);
    }
    for (int i = 0; i < kAttrsRegistered; ++i) {
        if (stored[size_t(i)]) continue;
        uint16_t num;
        if (i < 16 && fresh) {
            num = uint16_t(i);
        } else if (m_byAttr[size_t(i)] && (i < 16)) {
            num = *m_byAttr[size_t(i)];   // a legacy name keeps its number
        } else {
            while (m_entries.count(next) && m_entries[next].name != kDefs[i].name) ++next;   // never a duplicate
            num = next++;
        }
        const uint64_t value = uint64_t(num) | (uint64_t(kDefs[i].swap) << 16) | (uint64_t(kDefs[i].length) << 24);
        if (auto r = w.setUint64(kDefs[i].name, value); !r) return r;
        addEntry({kDefs[i].name, num, kDefs[i].swap, kDefs[i].length});
    }
    m_registryComplete = true;
    return {};
}

Result<uint16_t> SaTable::layoutFor(write::ObjectWriter& os, const std::vector<uint16_t>& attrs) {
    for (const auto& [n, l] : m_layouts)
        if (l == attrs) return n;
    if (!m_saMaster) return makeError(UZFS_ENOTSUP, "filesystem has no SA master node");
    if (!m_layoutsObj) {
        auto r = zap::ZapWriter::create(os, 47);
        if (!r) return r.error();
        m_layoutsObj = *r;
        if (auto w = zap::ZapWriter(os, m_saMaster).setUint64("LAYOUTS", m_layoutsObj); !w) return w.error();
    }
    const uint16_t number = m_layouts.empty() ? 2 : uint16_t(m_layouts.rbegin()->first + 1);
    if (number > 1023) return makeError(UZFS_ENOSPC, "SA: no layout number left (S34 Q2)");
    std::vector<uint64_t> values(attrs.begin(), attrs.end());
    if (auto r = zap::ZapWriter(os, m_layoutsObj).setArray(std::to_string(number), 2, values); !r) return r.error();
    m_layouts[number] = attrs;
    return number;
}

Result<void> decodeSaBuffer(const SaTable& t, std::span<const uint8_t> buf, ByteOrder want, SaList& out, size_t* usedEnd) {
    if (usedEnd) *usedEnd = 0;
    if (buf.empty()) return {};
    if (buf.size() < 8) return corrupt("buffer shorter than its header");
    ByteOrder order = want;
    uint32_t magic = load32(buf.data(), order);
    if (magic != kSaMagic) {
        const ByteOrder other = codec::otherByteOrder(want);
        if (load32(buf.data(), other) == kSaMagic) {
            order = other;
        } else if (magic == 0 && load16(buf.data() + 4, order) == 0) {
            return {};   // the empty header (layout 1)
        } else {
            return corrupt("bad magic");
        }
    }
    const uint16_t info = load16(buf.data() + 4, order);
    const uint16_t number = info & 0x3FF;
    const size_t H = size_t(info >> 10) * 8;
    if (number == 1) {
        if (usedEnd) *usedEnd = H;
        return {};
    }
    const std::vector<uint16_t>* list = t.layout(number);
    if (!list) return corrupt("unknown layout " + std::to_string(number));
    size_t V = 0;
    for (uint16_t a : *list) {
        const RegEntry* e = t.entry(a);
        if (!e) return corrupt("layout names an unknown attribute");
        if (e->length == 0) ++V;
    }
    if (H != saHeaderSize(V) || H > buf.size()) return corrupt("header size does not match layout " + std::to_string(number));
    size_t off = H, vi = 0, end = H;
    for (uint16_t a : *list) {
        const RegEntry* e = t.entry(a);
        size_t len = e->length;
        if (len == 0) len = load16(buf.data() + 6 + 2 * vi++, order);
        if (off + len > buf.size()) return corrupt("attribute " + e->name + " ends past the buffer");
        SaItem item;
        item.num = a;
        item.bytes.assign(buf.begin() + off, buf.begin() + off + len);
        if (order != want) convert(item.bytes, e->swap, want);
        out.push_back(std::move(item));
        end = off + len;
        off = round8(off + len);
    }
    if (usedEnd) *usedEnd = end;
    return {};
}

Result<SaList> decodeZnode(const SaTable& t, std::span<const uint8_t> bonus, ByteOrder order) {
    (void)order;
    if (bonus.size() < kZnodeSize) return corrupt("legacy znode shorter than 264 bytes (S34 §5.2)");
    SaList out;
    for (int i = 0; i < 16; ++i) {
        SaItem it;
        it.num = t.num(A(i)).value_or(uint16_t(i));
        const size_t len = kDefs[i].length;
        it.bytes.assign(bonus.begin() + kZnodeOffsets[i], bonus.begin() + kZnodeOffsets[i] + len);
        out.push_back(std::move(it));
    }
    return out;
}

namespace {

struct Placement {
    std::vector<size_t> end;   // end(i) relative to the data start
    std::vector<size_t> vars;  // v(i): variable-length attributes among 0 … i
};

Result<std::vector<uint8_t>> encodeOne(write::ObjectWriter& os, SaTable& t, const SaList& attrs, size_t first, size_t count,
                                       size_t padTo) {
    std::vector<uint16_t> nums;
    size_t V = 0;
    for (size_t i = first; i < first + count; ++i) {
        nums.push_back(attrs[i].num);
        const RegEntry* e = t.entry(attrs[i].num);
        if (!e) return corrupt("attribute " + std::to_string(attrs[i].num) + " is not registered");
        if (e->length == 0) ++V;
        else if (e->length != attrs[i].bytes.size())
            return makeError(UZFS_EINVAL, "SA: attribute " + e->name + " has the wrong length");
        if (attrs[i].bytes.size() > 0xFFFF) return makeError(UZFS_EINVAL, "SA: attribute longer than 65535 bytes");
    }
    auto layout = t.layoutFor(os, nums);
    if (!layout) return layout.error();
    const size_t H = saHeaderSize(V);
    size_t off = H, end = H;
    for (size_t i = first; i < first + count; ++i) {
        end = off + attrs[i].bytes.size();
        off = round8(end);
    }
    std::vector<uint8_t> buf(std::max(end, padTo), 0);
    const ByteOrder o = os.order();
    codec::store32(buf.data(), kSaMagic, o);
    codec::store16(buf.data() + 4, uint16_t(*layout | ((H / 8) << 10)), o);
    size_t vi = 0;
    off = H;
    for (size_t i = first; i < first + count; ++i) {
        const RegEntry* e = t.entry(attrs[i].num);
        if (e->length == 0) codec::store16(buf.data() + 6 + 2 * vi++, uint16_t(attrs[i].bytes.size()), o);
        if (!attrs[i].bytes.empty()) std::memcpy(buf.data() + off, attrs[i].bytes.data(), attrs[i].bytes.size());
        off = round8(off + attrs[i].bytes.size());
    }
    return buf;
}

} // namespace

Result<SaEncoded> encodeSa(write::ObjectWriter& os, SaTable& t, const SaList& attrs, size_t dnodeBytes, unsigned nblkptr,
                           size_t curSpill) {
    if (auto r = t.ensureRegistered(os); !r) return r.error();
    const size_t n = attrs.size();
    if (n == 0) return makeError(UZFS_EINVAL, "SA: no attributes");
    const size_t F = dnodeBytes - 64 - 128 * size_t(nblkptr);   // S34 §4.1 (F = Z − 192 for nblkptr 1)
    std::vector<size_t> end(n), v(n);
    size_t start = 0, vars = 0;
    for (size_t i = 0; i < n; ++i) {
        const RegEntry* e = t.entry(attrs[i].num);
        if (!e) return corrupt("attribute " + std::to_string(attrs[i].num) + " is not registered");
        if (e->length == 0) ++vars;
        v[i] = vars;
        end[i] = start + attrs[i].bytes.size();
        start = round8(end[i]);
    }
    SaEncoded out;
    if (saHeaderSize(v[n - 1]) + end[n - 1] <= F) {   // rule 1: no spill
        auto b = encodeOne(os, t, attrs, 0, n, 0);
        if (!b) return b.error();
        out.bonus = std::move(*b);
        return out;
    }
    // Rule 2: the split index.
    size_t s = n;
    for (size_t i = 0; i < n; ++i) {
        const RegEntry* e = t.entry(attrs[i].num);
        const bool secondVar = e->length == 0 && v[i] >= 2;
        if (secondVar && 6 + 2 * v[i] + end[i] >= F) {
            s = i;
            break;
        }
        if (saHeaderSize(v[i]) + end[i] > F - 128) {
            s = i;
            break;
        }
    }
    if (s == 0 || s >= n) return makeError(UZFS_EINVAL, "SA: attributes cannot be split between bonus and spill");
    auto b = encodeOne(os, t, attrs, 0, s, F - 128);
    if (!b) return b.error();
    if (b->size() > F - 128) return makeError(UZFS_EINVAL, "SA: bonus part overlaps the spill pointer");
    auto sp = encodeOne(os, t, attrs, s, n - s, 0);
    if (!sp) return sp.error();
    const size_t want = std::max<size_t>({curSpill, round512(sp->size()), 512});
    if (round512(sp->size()) > kMaxSpill) return makeError(UZFS_ENOSPC, "SA: more than 131072 bytes of attributes (S34 §5.4.4)");
    sp->resize(std::min(want, kMaxSpill), 0);
    out.bonus = std::move(*b);
    out.spill = std::move(*sp);
    return out;
}

} // namespace userzfs::zpl
