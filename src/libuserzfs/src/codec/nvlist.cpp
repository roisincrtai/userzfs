// nvlist.cpp — nvlist model, XDR and native encodings (spec S01).

#include "nvlist.h"

#include <cstring>

namespace userzfs::codec {

namespace {

constexpr size_t align4(size_t x) { return (x + 3) & ~size_t(3); }
constexpr size_t align8(size_t x) { return (x + 7) & ~size_t(7); }

constexpr size_t kNativePairHeader = 16;
constexpr size_t kNativeNestedHeader = 24;
constexpr size_t kMinDecodedPairSize = 24;  // align8(16 + 1)

enum class Kind { None, Signed, Unsigned, Dbl, Str, SignedArr, UnsignedArr, ByteArr, StrArr, List, ListArr, Invalid };

// Value representation and element width of each type.
struct TypeInfo {
    Kind kind;
    int width;    // bytes per element in the native form (0: not applicable)
    bool array;
};

TypeInfo typeInfo(NvType t) {
    switch (t) {
    case NvType::Boolean: return {Kind::None, 0, false};
    case NvType::Byte: return {Kind::Unsigned, 1, false};
    case NvType::Int8: return {Kind::Signed, 1, false};
    case NvType::Uint8: return {Kind::Unsigned, 1, false};
    case NvType::Int16: return {Kind::Signed, 2, false};
    case NvType::Uint16: return {Kind::Unsigned, 2, false};
    case NvType::Int32: return {Kind::Signed, 4, false};
    case NvType::Uint32: return {Kind::Unsigned, 4, false};
    case NvType::BooleanValue: return {Kind::Signed, 4, false};
    case NvType::Int64: return {Kind::Signed, 8, false};
    case NvType::Uint64: return {Kind::Unsigned, 8, false};
    case NvType::HrTime: return {Kind::Signed, 8, false};
    case NvType::Double: return {Kind::Dbl, 8, false};
    case NvType::String: return {Kind::Str, 0, false};
    case NvType::ByteArray: return {Kind::ByteArr, 1, true};
    case NvType::Uint8Array: return {Kind::ByteArr, 1, true};
    case NvType::Int8Array: return {Kind::SignedArr, 1, true};
    case NvType::Int16Array: return {Kind::SignedArr, 2, true};
    case NvType::Uint16Array: return {Kind::UnsignedArr, 2, true};
    case NvType::Int32Array: return {Kind::SignedArr, 4, true};
    case NvType::Uint32Array: return {Kind::UnsignedArr, 4, true};
    case NvType::BooleanArray: return {Kind::SignedArr, 4, true};
    case NvType::Int64Array: return {Kind::SignedArr, 8, true};
    case NvType::Uint64Array: return {Kind::UnsignedArr, 8, true};
    case NvType::StringArray: return {Kind::StrArr, 0, true};
    case NvType::NvList: return {Kind::List, 0, false};
    case NvType::NvListArray: return {Kind::ListArr, 0, true};
    default: return {Kind::Invalid, 0, false};
    }
}

size_t variantIndexFor(Kind k) {
    switch (k) {
    case Kind::None: return 0;
    case Kind::Signed: return 1;
    case Kind::Unsigned: return 2;
    case Kind::Dbl: return 3;
    case Kind::Str: return 4;
    case Kind::SignedArr: return 5;
    case Kind::UnsignedArr: return 6;
    case Kind::ByteArr: return 7;
    case Kind::StrArr: return 8;
    case Kind::List: return 9;
    case Kind::ListArr: return 10;
    default: return size_t(-1);
    }
}

uint32_t elementCount(const NvPair& p) {
    TypeInfo ti = typeInfo(p.type);
    switch (ti.kind) {
    case Kind::None: return 0;
    case Kind::SignedArr: return uint32_t(std::get<std::vector<int64_t>>(p.value).size());
    case Kind::UnsignedArr: return uint32_t(std::get<std::vector<uint64_t>>(p.value).size());
    case Kind::ByteArr: return uint32_t(std::get<std::vector<uint8_t>>(p.value).size());
    case Kind::StrArr: return uint32_t(std::get<std::vector<std::string>>(p.value).size());
    case Kind::ListArr: return uint32_t(std::get<std::vector<NvList>>(p.value).size());
    default: return 1;
    }
}

bool nelemValid(NvType t, int64_t nelem) {
    if (t == NvType::Boolean) return nelem == 0;
    TypeInfo ti = typeInfo(t);
    if (ti.kind == Kind::Invalid) return false;
    if (ti.array) return nelem >= 0;
    return nelem == 1;
}

bool validName(std::string_view n) { return !n.empty() && n.find('\0') == std::string_view::npos; }

Result<void> checkPair(const NvPair& p) {
    TypeInfo ti = typeInfo(p.type);
    if (ti.kind == Kind::Invalid) return makeError(UZFS_EINVAL, "nvlist: invalid type for '" + p.name + "'");
    if (!validName(p.name)) return makeError(UZFS_EINVAL, "nvlist: invalid pair name");
    if (p.value.index() != variantIndexFor(ti.kind))
        return makeError(UZFS_EINVAL, "nvlist: value of '" + p.name + "' does not match its type");
    if (ti.kind == Kind::Str && std::get<std::string>(p.value).find('\0') != std::string::npos)
        return makeError(UZFS_EINVAL, "nvlist: string value of '" + p.name + "' contains NUL");
    if (ti.kind == Kind::List && !std::get<std::shared_ptr<NvList>>(p.value))
        return makeError(UZFS_EINVAL, "nvlist: null nested list '" + p.name + "'");
    return {};
}

size_t nativeValueSize(const NvPair& p) {
    TypeInfo ti = typeInfo(p.type);
    switch (ti.kind) {
    case Kind::None: return 0;
    case Kind::Signed:
    case Kind::Unsigned:
    case Kind::Dbl: return size_t(ti.width);
    case Kind::Str: return std::get<std::string>(p.value).size() + 1;
    case Kind::SignedArr:
    case Kind::UnsignedArr:
    case Kind::ByteArr: return size_t(ti.width) * elementCount(p);
    case Kind::StrArr: {
        const auto& v = std::get<std::vector<std::string>>(p.value);
        size_t s = 8 * v.size();
        for (const auto& str : v) s += str.size() + 1;
        return s;
    }
    case Kind::List: return kNativeNestedHeader;
    case Kind::ListArr: return (8 + kNativeNestedHeader) * elementCount(p);
    default: return 0;
    }
}

// --------------------------------------------------------------------------
// Writers

class Writer {
public:
    explicit Writer(ByteOrder o) : m_order(o) {}
    std::vector<uint8_t>& bytes() { return m_out; }
    size_t size() const { return m_out.size(); }
    void u8(uint8_t v) { m_out.push_back(v); }
    void u16(uint16_t v) { grow(2); store16(end(2), v, m_order); }
    void u32(uint32_t v) { grow(4); store32(end(4), v, m_order); }
    void u64(uint64_t v) { grow(8); store64(end(8), v, m_order); }
    void raw(const void* p, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        m_out.insert(m_out.end(), b, b + n);
    }
    void zeros(size_t n) { m_out.insert(m_out.end(), n, 0); }
    void padTo(size_t alignment) {
        size_t rem = m_out.size() % alignment;
        if (rem) zeros(alignment - rem);
    }
    void append(const std::vector<uint8_t>& v) { raw(v.data(), v.size()); }

private:
    void grow(size_t n) { m_out.resize(m_out.size() + n); }
    uint8_t* end(size_t n) { return m_out.data() + m_out.size() - n; }
    ByteOrder m_order;
    std::vector<uint8_t> m_out;
};

// --- XDR ---

void xdrString(Writer& w, const std::string& s) {
    w.u32(uint32_t(s.size()));
    w.raw(s.data(), s.size());
    w.padTo(4);
}

Result<void> xdrBody(Writer& w, const NvList& list, int depth);

Result<void> xdrValue(Writer& w, const NvPair& p, int depth) {
    TypeInfo ti = typeInfo(p.type);
    switch (ti.kind) {
    case Kind::None: return {};
    case Kind::Signed: {
        int64_t v = std::get<int64_t>(p.value);
        if (ti.width == 8) w.u64(uint64_t(v));
        else w.u32(uint32_t(int32_t(v)));
        return {};
    }
    case Kind::Unsigned: {
        uint64_t v = std::get<uint64_t>(p.value);
        if (ti.width == 8) w.u64(v);
        else w.u32(uint32_t(v));
        return {};
    }
    case Kind::Dbl: {
        double d = std::get<double>(p.value);
        uint64_t bits;
        std::memcpy(&bits, &d, 8);
        w.u64(bits);
        return {};
    }
    case Kind::Str: xdrString(w, std::get<std::string>(p.value)); return {};
    case Kind::ByteArr: {
        const auto& v = std::get<std::vector<uint8_t>>(p.value);
        if (p.type == NvType::ByteArray) {  // fixed opaque: no count word
            w.raw(v.data(), v.size());
            w.padTo(4);
        } else {  // Uint8Array: variable array of 32-bit words
            w.u32(uint32_t(v.size()));
            for (uint8_t b : v) w.u32(b);
        }
        return {};
    }
    case Kind::SignedArr: {
        const auto& v = std::get<std::vector<int64_t>>(p.value);
        w.u32(uint32_t(v.size()));
        for (int64_t x : v) {
            if (ti.width == 8) w.u64(uint64_t(x));
            else w.u32(uint32_t(int32_t(x)));
        }
        return {};
    }
    case Kind::UnsignedArr: {
        const auto& v = std::get<std::vector<uint64_t>>(p.value);
        w.u32(uint32_t(v.size()));
        for (uint64_t x : v) {
            if (ti.width == 8) w.u64(x);
            else w.u32(uint32_t(x));
        }
        return {};
    }
    case Kind::StrArr:
        for (const auto& s : std::get<std::vector<std::string>>(p.value)) xdrString(w, s);
        return {};
    case Kind::List: return xdrBody(w, *std::get<std::shared_ptr<NvList>>(p.value), depth + 1);
    case Kind::ListArr:
        for (const auto& l : std::get<std::vector<NvList>>(p.value)) {
            auto r = xdrBody(w, l, depth + 1);
            if (!r) return r;
        }
        return {};
    default: return makeError(UZFS_EINVAL, "nvlist: invalid type");
    }
}

Result<void> xdrBody(Writer& w, const NvList& list, int depth) {
    if (depth > kNvMaxDepth) return makeError(UZFS_EINVAL, "nvlist: nesting too deep");
    w.u32(0);  // version
    w.u32(list.flags());
    for (const NvPair& p : list.pairs()) {
        auto ok = checkPair(p);
        if (!ok) return ok;
        Writer body(ByteOrder::Big);
        xdrString(body, p.name);
        body.u32(uint32_t(p.type));
        uint32_t nelem = elementCount(p);
        body.u32(nelem);
        if (nelem > 0 || p.type == NvType::Boolean) {
            auto r = xdrValue(body, p, depth);
            if (!r) return r;
        }
        size_t enc = 8 + body.size();
        if (enc > 0x7fffffff) return makeError(UZFS_EINVAL, "nvlist: pair too large");
        w.u32(uint32_t(enc));
        w.u32(uint32_t(nvNativePairSize(p)));
        w.append(body.bytes());
    }
    w.u32(0);
    w.u32(0);
    return {};
}

// --- native ---

Result<void> nativePairs(Writer& w, const NvList& list, int depth);

void nativeNestedHeader(Writer& w, const NvList& l) {
    w.u32(0);            // version
    w.u32(l.flags());
    w.u64(0);            // pointer slot
    w.u32(0);            // in-memory flags
    w.u32(0);            // pad
}

Result<void> nativePair(Writer& w, const NvPair& p, int depth) {
    auto ok = checkPair(p);
    if (!ok) return ok;
    TypeInfo ti = typeInfo(p.type);
    size_t nameSz = p.name.size() + 1;
    if (nameSz > 0x7fff) return makeError(UZFS_EINVAL, "nvlist: name too long");
    size_t valOff = align8(kNativePairHeader + nameSz);
    size_t total = nvNativePairSize(p);
    size_t start = w.size();
    w.u32(uint32_t(total));
    w.u16(uint16_t(nameSz));
    w.u16(0);
    w.u32(elementCount(p));
    w.u32(uint32_t(p.type));
    w.raw(p.name.data(), p.name.size());
    w.u8(0);
    w.zeros(start + valOff - w.size());
    switch (ti.kind) {
    case Kind::None: break;
    case Kind::Signed: {
        int64_t v = std::get<int64_t>(p.value);
        if (ti.width == 1) w.u8(uint8_t(v));
        else if (ti.width == 2) w.u16(uint16_t(v));
        else if (ti.width == 4) w.u32(uint32_t(v));
        else w.u64(uint64_t(v));
        break;
    }
    case Kind::Unsigned: {
        uint64_t v = std::get<uint64_t>(p.value);
        if (ti.width == 1) w.u8(uint8_t(v));
        else if (ti.width == 2) w.u16(uint16_t(v));
        else if (ti.width == 4) w.u32(uint32_t(v));
        else w.u64(v);
        break;
    }
    case Kind::Dbl: {
        double d = std::get<double>(p.value);
        uint64_t bits;
        std::memcpy(&bits, &d, 8);
        w.u64(bits);
        break;
    }
    case Kind::Str: {
        const auto& s = std::get<std::string>(p.value);
        w.raw(s.data(), s.size());
        w.u8(0);
        break;
    }
    case Kind::ByteArr: {
        const auto& v = std::get<std::vector<uint8_t>>(p.value);
        w.raw(v.data(), v.size());
        break;
    }
    case Kind::SignedArr:
        for (int64_t x : std::get<std::vector<int64_t>>(p.value)) {
            if (ti.width == 1) w.u8(uint8_t(x));
            else if (ti.width == 2) w.u16(uint16_t(x));
            else if (ti.width == 4) w.u32(uint32_t(x));
            else w.u64(uint64_t(x));
        }
        break;
    case Kind::UnsignedArr:
        for (uint64_t x : std::get<std::vector<uint64_t>>(p.value)) {
            if (ti.width == 2) w.u16(uint16_t(x));
            else if (ti.width == 4) w.u32(uint32_t(x));
            else w.u64(x);
        }
        break;
    case Kind::StrArr: {
        const auto& v = std::get<std::vector<std::string>>(p.value);
        w.zeros(8 * v.size());
        for (const auto& s : v) {
            w.raw(s.data(), s.size());
            w.u8(0);
        }
        break;
    }
    case Kind::List: nativeNestedHeader(w, *std::get<std::shared_ptr<NvList>>(p.value)); break;
    case Kind::ListArr: {
        const auto& v = std::get<std::vector<NvList>>(p.value);
        w.zeros(8 * v.size());
        for (const auto& l : v) nativeNestedHeader(w, l);
        break;
    }
    default: return makeError(UZFS_EINVAL, "nvlist: invalid type");
    }
    w.zeros(start + total - w.size());
    // Nested lists' pairs follow the parent pair (S01 §5.5).
    if (ti.kind == Kind::List) return nativePairs(w, *std::get<std::shared_ptr<NvList>>(p.value), depth + 1);
    if (ti.kind == Kind::ListArr) {
        for (const auto& l : std::get<std::vector<NvList>>(p.value)) {
            auto r = nativePairs(w, l, depth + 1);
            if (!r) return r;
        }
    }
    return {};
}

Result<void> nativePairs(Writer& w, const NvList& list, int depth) {
    if (depth > kNvMaxDepth) return makeError(UZFS_EINVAL, "nvlist: nesting too deep");
    for (const NvPair& p : list.pairs()) {
        auto r = nativePair(w, p, depth);
        if (!r) return r;
    }
    w.u32(0);  // end marker
    return {};
}

// --------------------------------------------------------------------------
// Readers

class Reader {
public:
    Reader(std::span<const uint8_t> d, ByteOrder o) : m_d(d), m_order(o) {}
    size_t pos() const { return m_pos; }
    size_t remaining() const { return m_d.size() - m_pos; }
    void seek(size_t p) { m_pos = p; }
    const uint8_t* at(size_t p) const { return m_d.data() + p; }
    bool need(size_t n) const { return remaining() >= n; }
    uint32_t u32() { uint32_t v = load32(at(m_pos), m_order); m_pos += 4; return v; }
    uint64_t u64() { uint64_t v = load64(at(m_pos), m_order); m_pos += 8; return v; }
    uint16_t u16At(size_t p) const { return load16(at(p), m_order); }
    uint32_t u32At(size_t p) const { return load32(at(p), m_order); }
    uint64_t u64At(size_t p) const { return load64(at(p), m_order); }
    ByteOrder order() const { return m_order; }

private:
    std::span<const uint8_t> m_d;
    ByteOrder m_order;
    size_t m_pos = 0;
};

Error corrupt(const std::string& what) { return makeError(UZFS_EINVAL, "nvlist: " + what); }

// --- XDR ---

Result<std::string> xdrReadString(Reader& r, size_t limit) {
    if (r.pos() + 4 > limit) return corrupt("truncated string length");
    uint32_t len = r.u32();
    if (len > limit - r.pos() || align4(len) > limit - r.pos()) return corrupt("string extends past its pair");
    std::string s(reinterpret_cast<const char*>(r.at(r.pos())), len);
    r.seek(r.pos() + align4(len));
    return s;
}

Result<NvList> xdrReadBody(Reader& r, size_t limit, int depth);

// S01 §4: an 8- or 16-bit value travels in a 32-bit XDR word; its value is
// the low-order bits (sign-extended for signed types), as the native form keeps.
int64_t xdrNarrowSigned(uint32_t word, int width) {
    return width == 1 ? int64_t(int8_t(word)) : width == 2 ? int64_t(int16_t(word)) : int64_t(int32_t(word));
}
uint64_t xdrNarrowUnsigned(uint32_t word, int width) {
    return width == 1 ? uint64_t(uint8_t(word)) : width == 2 ? uint64_t(uint16_t(word)) : uint64_t(word);
}

Result<void> xdrReadValue(Reader& r, size_t limit, NvPair& p, uint32_t nelem, int depth) {
    TypeInfo ti = typeInfo(p.type);
    auto need = [&](size_t n) -> bool { return r.pos() <= limit && limit - r.pos() >= n; };
    switch (ti.kind) {
    case Kind::None: p.value = std::monostate{}; return {};
    case Kind::Signed:
        if (ti.width == 8) {
            if (!need(8)) return corrupt("truncated value");
            p.value = int64_t(r.u64());
        } else {
            if (!need(4)) return corrupt("truncated value");
            int64_t v = xdrNarrowSigned(r.u32(), ti.width);
            if (p.type == NvType::BooleanValue && v != 0 && v != 1) return corrupt("invalid boolean value");
            p.value = v;
        }
        return {};
    case Kind::Unsigned:
        if (ti.width == 8) {
            if (!need(8)) return corrupt("truncated value");
            p.value = r.u64();
        } else {
            if (!need(4)) return corrupt("truncated value");
            p.value = xdrNarrowUnsigned(r.u32(), ti.width);
        }
        return {};
    case Kind::Dbl: {
        if (!need(8)) return corrupt("truncated value");
        uint64_t bits = r.u64();
        double d;
        std::memcpy(&d, &bits, 8);
        p.value = d;
        return {};
    }
    case Kind::Str: {
        auto s = xdrReadString(r, limit);
        if (!s) return s.error();
        if (s->find('\0') != std::string::npos) return corrupt("string contains NUL");
        p.value = std::move(*s);
        return {};
    }
    case Kind::ByteArr: {
        std::vector<uint8_t> v;
        if (p.type == NvType::ByteArray) {
            if (!need(align4(nelem))) return corrupt("truncated byte array");
            v.assign(r.at(r.pos()), r.at(r.pos()) + nelem);
            r.seek(r.pos() + align4(nelem));
        } else {
            if (!need(4)) return corrupt("truncated array");
            if (r.u32() != nelem) return corrupt("array count differs from nelem");
            if (!need(size_t(nelem) * 4)) return corrupt("truncated array");
            v.reserve(nelem);
            for (uint32_t i = 0; i < nelem; ++i) v.push_back(uint8_t(r.u32()));
        }
        p.value = std::move(v);
        return {};
    }
    case Kind::SignedArr:
    case Kind::UnsignedArr: {
        size_t ew = ti.width == 8 ? 8 : 4;
        if (!need(4)) return corrupt("truncated array");
        if (r.u32() != nelem) return corrupt("array count differs from nelem");
        if (!need(size_t(nelem) * ew)) return corrupt("truncated array");
        if (ti.kind == Kind::SignedArr) {
            std::vector<int64_t> v;
            v.reserve(nelem);
            for (uint32_t i = 0; i < nelem; ++i) v.push_back(ew == 8 ? int64_t(r.u64()) : xdrNarrowSigned(r.u32(), ti.width));
            p.value = std::move(v);
        } else {
            std::vector<uint64_t> v;
            v.reserve(nelem);
            for (uint32_t i = 0; i < nelem; ++i) v.push_back(ew == 8 ? r.u64() : xdrNarrowUnsigned(r.u32(), ti.width));
            p.value = std::move(v);
        }
        return {};
    }
    case Kind::StrArr: {
        std::vector<std::string> v;
        for (uint32_t i = 0; i < nelem; ++i) {
            auto s = xdrReadString(r, limit);
            if (!s) return s.error();
            if (s->find('\0') != std::string::npos) return corrupt("string contains NUL");
            v.push_back(std::move(*s));
        }
        p.value = std::move(v);
        return {};
    }
    case Kind::List: {
        auto l = xdrReadBody(r, limit, depth + 1);
        if (!l) return l.error();
        p.value = std::make_shared<NvList>(std::move(*l));
        return {};
    }
    case Kind::ListArr: {
        std::vector<NvList> v;
        for (uint32_t i = 0; i < nelem; ++i) {
            auto l = xdrReadBody(r, limit, depth + 1);
            if (!l) return l.error();
            v.push_back(std::move(*l));
        }
        p.value = std::move(v);
        return {};
    }
    default: return corrupt("invalid type");
    }
}

void setEmptyValue(NvPair& p) {
    switch (typeInfo(p.type).kind) {
    case Kind::SignedArr: p.value = std::vector<int64_t>{}; break;
    case Kind::UnsignedArr: p.value = std::vector<uint64_t>{}; break;
    case Kind::ByteArr: p.value = std::vector<uint8_t>{}; break;
    case Kind::StrArr: p.value = std::vector<std::string>{}; break;
    case Kind::ListArr: p.value = std::vector<NvList>{}; break;
    default: p.value = std::monostate{}; break;
    }
}

Result<NvList> xdrReadBody(Reader& r, size_t limit, int depth) {
    if (depth > kNvMaxDepth) return corrupt("nesting too deep");
    if (r.pos() + 8 > limit) return corrupt("truncated list header");
    int32_t version = int32_t(r.u32());
    uint32_t flags = r.u32();
    if (version != 0) return corrupt("unsupported version " + std::to_string(version));
    NvList list(flags);
    for (;;) {
        if (r.pos() + 8 > limit) return corrupt("missing list terminator");
        size_t start = r.pos();
        int32_t enc = int32_t(r.u32());
        int32_t dec = int32_t(r.u32());
        if (dec == 0) return list;  // terminator
        if (dec < int32_t(kMinDecodedPairSize)) return corrupt("decoded size too small");
        if (enc < 8 || size_t(enc) > limit - start) return corrupt("encoded size out of range");
        size_t pairEnd = start + size_t(enc);
        NvPair p;
        auto name = xdrReadString(r, pairEnd);
        if (!name) return name.error();
        if (!validName(*name)) return corrupt("invalid pair name");
        p.name = std::move(*name);
        if (r.pos() + 8 > pairEnd) return corrupt("truncated pair header");
        p.type = NvType(int32_t(r.u32()));
        int32_t nelem = int32_t(r.u32());
        if (!nelemValid(p.type, nelem)) return corrupt("invalid type or element count for '" + p.name + "'");
        if (nelem == 0 && p.type != NvType::Boolean) {
            setEmptyValue(p);
            r.seek(pairEnd);  // tolerate a count word on empty arrays (S01 Q1)
        } else {
            auto v = xdrReadValue(r, pairEnd, p, uint32_t(nelem), depth);
            if (!v) return v.error();
            if (r.pos() != pairEnd) return corrupt("pair '" + p.name + "' size mismatch");
        }
        list.add(std::move(p));
    }
}

// --- native ---

Result<void> nativeReadPairs(Reader& r, NvList& list, int depth);

Result<void> nativeReadPair(Reader& r, NvList& list, int depth, bool& end) {
    if (!r.need(4)) return corrupt("missing end marker");
    size_t start = r.pos();
    int32_t size = int32_t(r.u32At(start));
    if (size == 0) {
        r.seek(start + 4);
        end = true;
        return {};
    }
    if (size < int32_t(kMinDecodedPairSize) || size_t(size) > r.remaining() || size % 8 != 0)
        return corrupt("pair size out of range");
    int16_t nameSz = int16_t(r.u16At(start + 4));
    int32_t nelem = int32_t(r.u32At(start + 8));
    NvPair p;
    p.type = NvType(int32_t(r.u32At(start + 12)));
    if (nameSz <= 0 || kNativePairHeader + size_t(nameSz) > size_t(size)) return corrupt("bad name size");
    const char* name = reinterpret_cast<const char*>(r.at(start + kNativePairHeader));
    if (name[nameSz - 1] != '\0' || std::strlen(name) != size_t(nameSz - 1)) return corrupt("bad pair name");
    p.name.assign(name, size_t(nameSz - 1));
    if (!nelemValid(p.type, nelem)) return corrupt("invalid type or element count for '" + p.name + "'");
    TypeInfo ti = typeInfo(p.type);
    size_t valOff = start + align8(kNativePairHeader + size_t(nameSz));
    size_t pairEnd = start + size_t(size);
    if (valOff > pairEnd) return corrupt("value outside pair");
    size_t avail = pairEnd - valOff;
    auto fits = [&](size_t valueSz) { return align8(kNativePairHeader + size_t(nameSz)) + align8(valueSz) <= size_t(size); };

    std::vector<std::pair<uint32_t, size_t>> nested;  // (flags, count) for nested lists
    switch (ti.kind) {
    case Kind::None: p.value = std::monostate{}; break;
    case Kind::Signed:
    case Kind::Unsigned:
    case Kind::Dbl: {
        if (!fits(size_t(ti.width))) return corrupt("value too large for pair");
        const uint8_t* v = r.at(valOff);
        uint64_t raw = ti.width == 1 ? v[0]
                     : ti.width == 2 ? load16(v, r.order())
                     : ti.width == 4 ? load32(v, r.order())
                                     : load64(v, r.order());
        if (ti.kind == Kind::Unsigned) {
            p.value = raw;
        } else if (ti.kind == Kind::Dbl) {
            double d;
            std::memcpy(&d, &raw, 8);
            p.value = d;
        } else {
            int64_t s = ti.width == 1 ? int64_t(int8_t(raw))
                      : ti.width == 2 ? int64_t(int16_t(raw))
                      : ti.width == 4 ? int64_t(int32_t(raw))
                                      : int64_t(raw);
            if (p.type == NvType::BooleanValue && s != 0 && s != 1) return corrupt("invalid boolean value");
            p.value = s;
        }
        break;
    }
    case Kind::Str: {
        const char* s = reinterpret_cast<const char*>(r.at(valOff));
        size_t len = strnlen(s, avail);
        if (len == avail) return corrupt("unterminated string");
        if (!fits(len + 1)) return corrupt("value too large for pair");
        p.value = std::string(s, len);
        break;
    }
    case Kind::ByteArr:
    case Kind::SignedArr:
    case Kind::UnsignedArr: {
        size_t bytes = size_t(ti.width) * size_t(nelem);
        if (!fits(bytes)) return corrupt("array too large for pair");
        const uint8_t* v = r.at(valOff);
        if (ti.kind == Kind::ByteArr) {
            p.value = std::vector<uint8_t>(v, v + nelem);
        } else if (ti.kind == Kind::SignedArr) {
            std::vector<int64_t> out;
            out.reserve(size_t(nelem));
            for (int32_t i = 0; i < nelem; ++i) {
                const uint8_t* e = v + size_t(i) * size_t(ti.width);
                out.push_back(ti.width == 1 ? int64_t(int8_t(e[0]))
                            : ti.width == 2 ? int64_t(int16_t(load16(e, r.order())))
                            : ti.width == 4 ? int64_t(int32_t(load32(e, r.order())))
                                            : int64_t(load64(e, r.order())));
            }
            p.value = std::move(out);
        } else {
            std::vector<uint64_t> out;
            out.reserve(size_t(nelem));
            for (int32_t i = 0; i < nelem; ++i) {
                const uint8_t* e = v + size_t(i) * size_t(ti.width);
                out.push_back(ti.width == 2 ? load16(e, r.order())
                            : ti.width == 4 ? load32(e, r.order())
                                            : load64(e, r.order()));
            }
            p.value = std::move(out);
        }
        break;
    }
    case Kind::StrArr: {
        size_t table = 8 * size_t(nelem);
        if (table > avail) return corrupt("string array table too large");
        size_t off = valOff + table;
        std::vector<std::string> v;
        for (int32_t i = 0; i < nelem; ++i) {
            if (off >= pairEnd) return corrupt("string array truncated");
            const char* s = reinterpret_cast<const char*>(r.at(off));
            size_t len = strnlen(s, pairEnd - off);
            if (len == pairEnd - off) return corrupt("unterminated string in array");
            v.emplace_back(s, len);
            off += len + 1;
        }
        if (!fits(off - valOff)) return corrupt("string array too large for pair");
        p.value = std::move(v);
        break;
    }
    case Kind::List:
    case Kind::ListArr: {
        size_t count = ti.kind == Kind::List ? 1 : size_t(nelem);
        size_t table = ti.kind == Kind::List ? 0 : 8 * count;
        if (!fits(table + kNativeNestedHeader * count)) return corrupt("nested list headers too large for pair");
        for (size_t i = 0; i < count; ++i) {
            size_t h = valOff + table + kNativeNestedHeader * i;
            int32_t version = int32_t(r.u32At(h));
            if (version != 0) return corrupt("unsupported nested version " + std::to_string(version));
            nested.emplace_back(r.u32At(h + 4), 1);
        }
        break;
    }
    default: return corrupt("invalid type");
    }
    r.seek(pairEnd);

    if (ti.kind == Kind::List) {
        NvList child(nested[0].first);
        auto rr = nativeReadPairs(r, child, depth + 1);
        if (!rr) return rr;
        p.value = std::make_shared<NvList>(std::move(child));
    } else if (ti.kind == Kind::ListArr) {
        std::vector<NvList> children;
        for (const auto& [flags, unused] : nested) {
            (void)unused;
            NvList child(flags);
            auto rr = nativeReadPairs(r, child, depth + 1);
            if (!rr) return rr;
            children.push_back(std::move(child));
        }
        p.value = std::move(children);
    }
    list.add(std::move(p));
    return {};
}

Result<void> nativeReadPairs(Reader& r, NvList& list, int depth) {
    if (depth > kNvMaxDepth) return corrupt("nesting too deep");
    for (;;) {
        bool end = false;
        auto rr = nativeReadPair(r, list, depth, end);
        if (!rr) return rr;
        if (end) return {};
    }
}

bool valueEqual(const NvPair& a, const NvPair& b) {
    if (a.value.index() != b.value.index()) return false;
    if (auto pa = std::get_if<std::shared_ptr<NvList>>(&a.value)) {
        const auto& pb = std::get<std::shared_ptr<NvList>>(b.value);
        if (!*pa || !pb) return *pa == pb;
        return **pa == *pb;
    }
    if (auto la = std::get_if<double>(&a.value)) {
        double lb = std::get<double>(b.value);
        return std::memcmp(la, &lb, sizeof(double)) == 0;
    }
    return a.value == b.value;
}

} // namespace

// ---------------------------------------------------------------------------
// NvList

void NvList::add(NvPair pair) {
    if (m_flags & (kNvUniqueName | kNvUniqueNameType)) {
        for (auto it = m_pairs.begin(); it != m_pairs.end(); ++it) {
            if (it->name == pair.name && ((m_flags & kNvUniqueName) || it->type == pair.type)) {
                m_pairs.erase(it);
                break;
            }
        }
    }
    m_pairs.push_back(std::move(pair));
}

void NvList::addBoolean(std::string name) { add({std::move(name), NvType::Boolean, std::monostate{}}); }
void NvList::addBooleanValue(std::string name, bool v) { add({std::move(name), NvType::BooleanValue, int64_t(v ? 1 : 0)}); }
void NvList::addUint64(std::string name, uint64_t v) { add({std::move(name), NvType::Uint64, v}); }
void NvList::addInt64(std::string name, int64_t v) { add({std::move(name), NvType::Int64, v}); }
void NvList::addUint32(std::string name, uint32_t v) { add({std::move(name), NvType::Uint32, uint64_t(v)}); }
void NvList::addInt32(std::string name, int32_t v) { add({std::move(name), NvType::Int32, int64_t(v)}); }
void NvList::addString(std::string name, std::string v) { add({std::move(name), NvType::String, std::move(v)}); }
void NvList::addNvList(std::string name, NvList v) {
    add({std::move(name), NvType::NvList, std::make_shared<NvList>(std::move(v))});
}
void NvList::addNvListArray(std::string name, std::vector<NvList> v) {
    add({std::move(name), NvType::NvListArray, std::move(v)});
}
void NvList::addUint64Array(std::string name, std::vector<uint64_t> v) {
    add({std::move(name), NvType::Uint64Array, std::move(v)});
}
void NvList::addStringArray(std::string name, std::vector<std::string> v) {
    add({std::move(name), NvType::StringArray, std::move(v)});
}
void NvList::addByteArray(std::string name, std::vector<uint8_t> v) {
    add({std::move(name), NvType::ByteArray, std::move(v)});
}

bool NvList::remove(std::string_view name) {
    bool removed = false;
    for (auto it = m_pairs.begin(); it != m_pairs.end();) {
        if (it->name == name) {
            it = m_pairs.erase(it);
            removed = true;
        } else {
            ++it;
        }
    }
    return removed;
}

const NvPair* NvList::find(std::string_view name) const {
    for (const auto& p : m_pairs)
        if (p.name == name) return &p;
    return nullptr;
}

std::optional<uint64_t> NvList::getUint64(std::string_view name) const {
    const NvPair* p = find(name);
    if (p && p->type == NvType::Uint64) return std::get<uint64_t>(p->value);
    return std::nullopt;
}

std::optional<int64_t> NvList::getInt64(std::string_view name) const {
    const NvPair* p = find(name);
    if (p && p->type == NvType::Int64) return std::get<int64_t>(p->value);
    return std::nullopt;
}

std::optional<std::string> NvList::getString(std::string_view name) const {
    const NvPair* p = find(name);
    if (p && p->type == NvType::String) return std::get<std::string>(p->value);
    return std::nullopt;
}

const NvList* NvList::getNvList(std::string_view name) const {
    const NvPair* p = find(name);
    if (p && p->type == NvType::NvList) return std::get<std::shared_ptr<NvList>>(p->value).get();
    return nullptr;
}

const std::vector<NvList>* NvList::getNvListArray(std::string_view name) const {
    const NvPair* p = find(name);
    if (p && p->type == NvType::NvListArray) return &std::get<std::vector<NvList>>(p->value);
    return nullptr;
}

const std::vector<uint64_t>* NvList::getUint64Array(std::string_view name) const {
    const NvPair* p = find(name);
    if (p && p->type == NvType::Uint64Array) return &std::get<std::vector<uint64_t>>(p->value);
    return nullptr;
}

bool NvList::operator==(const NvList& other) const {
    if (m_flags != other.m_flags || m_pairs.size() != other.m_pairs.size()) return false;
    for (size_t i = 0; i < m_pairs.size(); ++i) {
        const NvPair& a = m_pairs[i];
        const NvPair& b = other.m_pairs[i];
        if (a.name != b.name || a.type != b.type || !valueEqual(a, b)) return false;
    }
    return true;
}

size_t nvNativePairSize(const NvPair& pair) {
    return align8(kNativePairHeader + pair.name.size() + 1) + align8(nativeValueSize(pair));
}

// ---------------------------------------------------------------------------
// Pack / unpack

Result<std::vector<uint8_t>> nvPack(const NvList& list, NvEncoding encoding, ByteOrder order) {
    Writer w(encoding == NvEncoding::Xdr ? ByteOrder::Big : order);
    w.u8(uint8_t(encoding));
    w.u8(order == ByteOrder::Little ? 1 : 0);
    w.u8(0);
    w.u8(0);
    if (encoding == NvEncoding::Xdr) {
        auto r = xdrBody(w, list, 0);
        if (!r) return r.error();
    } else {
        w.u32(0);  // version
        w.u32(list.flags());
        auto r = nativePairs(w, list, 0);
        if (!r) return r.error();
    }
    return std::move(w.bytes());
}

Result<NvList> nvUnpack(std::span<const uint8_t> data) {
    if (data.size() < 4) return corrupt("buffer shorter than header");
    uint8_t encoding = data[0];
    uint8_t endian = data[1];
    std::span<const uint8_t> body = data.subspan(4);
    if (encoding == uint8_t(NvEncoding::Xdr)) {
        Reader r(body, ByteOrder::Big);
        return xdrReadBody(r, body.size(), 0);
    }
    if (encoding == uint8_t(NvEncoding::Native)) {
        if (endian > 1) return corrupt("bad endian byte");
        Reader r(body, endian == 1 ? ByteOrder::Little : ByteOrder::Big);
        if (!r.need(8)) return corrupt("truncated list header");
        int32_t version = int32_t(r.u32());
        uint32_t flags = r.u32();
        if (version != 0) return corrupt("unsupported version " + std::to_string(version));
        NvList list(flags);
        auto rr = nativeReadPairs(r, list, 0);
        if (!rr) return rr.error();
        return list;
    }
    return corrupt("unknown encoding " + std::to_string(encoding));
}

} // namespace userzfs::codec
