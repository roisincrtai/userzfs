// properties.cpp — the property catalogue, value parsing and formatting, the
// effective-value lookup and `zfs get` (S20 §4, §5, §6.1, §6.10, §6.11;
// S18 §5).  The write rules are in property_writer.cpp.

#include "properties.h"
#include "../zpl/zpl.h"

#include "pool_view.h"
#include "../codec/features.h"
#include "../zap/zap.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <set>

namespace userzfs::dsl::props {

namespace {

constexpr uint64_t kNone64 = UINT64_MAX;

std::vector<IndexName> boolNames() { return {{"off", 0}, {"on", 1}}; }

std::vector<IndexName> compressionNames() {
    std::vector<IndexName> v = {{"on", 1}, {"off", 2}, {"lzjb", 3}, {"gzip", 10}};
    for (int n = 1; n <= 9; ++n) v.push_back({n == 6 ? "gzip-6" : "", uint64_t(4 + n), n == 6});
    v.push_back({"zle", 14});
    v.push_back({"lz4", 15});
    v.push_back({"zstd", 16});
    return v;   // gzip-N, zstd-N and zstd-fast-N are handled in code (names are built)
}

std::vector<PropDef> buildTable() {
    using K = Kind;
    using C = Cls;
    using S = Store;
    const uint8_t F = kFs, V = kVol, Sn = kSnap;
    std::vector<PropDef> t;
    auto ro = [&](std::string_view n, K k, uint8_t ty, Fmt f = Fmt::Plain, bool hidden = false) {
        PropDef d{n, k, ty, C::ReadOnly, S::Computed};
        d.fmt = f;
        d.hidden = hidden;
        d.settable = false;
        t.push_back(d);
    };
    auto idx = [&](std::string_view n, uint8_t ty, C c, uint64_t def, std::vector<IndexName> names) {
        PropDef d{n, K::Index, ty, c, S::Zap, def};
        d.names = std::move(names);
        t.push_back(d);
    };
    auto num = [&](std::string_view n, uint8_t ty, C c, uint64_t def, Fmt f) {
        PropDef d{n, K::Number, ty, c, S::Zap, def};
        d.fmt = f;
        t.push_back(d);
    };
    auto str = [&](std::string_view n, uint8_t ty, C c, std::string_view def) {
        PropDef d{n, K::String, ty, c, S::Zap, 0, def};
        t.push_back(d);
    };

    // Read-only (S20 §5.3).
    ro("type", K::String, F | V | Sn);
    ro("creation", K::Number, F | V | Sn, Fmt::Time);
    ro("used", K::Number, F | V | Sn, Fmt::Size);
    ro("available", K::Number, F | V, Fmt::Size);
    ro("referenced", K::Number, F | V | Sn, Fmt::Size);
    ro("compressratio", K::Number, F | V | Sn, Fmt::Ratio);
    ro("mounted", K::Index, F);
    ro("origin", K::String, F | V);
    ro("clones", K::String, Sn);
    ro("defer_destroy", K::Index, Sn);
    ro("userrefs", K::Number, Sn);
    ro("createtxg", K::Number, F | V | Sn);
    ro("guid", K::Number, F | V | Sn);
    ro("objsetid", K::Number, F | V | Sn);
    ro("usedbysnapshots", K::Number, F | V, Fmt::Size);
    ro("usedbydataset", K::Number, F | V, Fmt::Size);
    ro("usedbychildren", K::Number, F | V, Fmt::Size);
    ro("usedbyrefreservation", K::Number, F | V, Fmt::Size);
    ro("refcompressratio", K::Number, F | V | Sn, Fmt::Ratio);
    ro("written", K::Number, F | V | Sn, Fmt::Size);
    ro("logicalused", K::Number, F | V, Fmt::Size);
    ro("logicalreferenced", K::Number, F | V | Sn, Fmt::Size);
    ro("filesystem_count", K::Number, F, Fmt::Count);
    ro("snapshot_count", K::Number, F | V, Fmt::Count);
    ro("snapshots_changed", K::Number, F | V, Fmt::Time);
    ro("name", K::String, F | V | Sn, Fmt::Plain, true);
    ro("inconsistent", K::Number, F | V | Sn, Fmt::Plain, true);
    ro("unique", K::Number, F | V | Sn, Fmt::Size, true);
    ro("prevsnap", K::String, F | V, Fmt::Plain, true);
    ro("numclones", K::Number, Sn, Fmt::Plain, true);
    // Kept in the master node (S33) or the key object (S28): reported, never
    // set here.  volblocksize is fixed at creation (S12).
    // The filesystem's master node (S33 §3.2, S20 §5.2): set at creation only.
    {
        PropDef d{"version", K::Number, F | Sn, C::Once, S::Elsewhere, 5};
        d.settable = false;
        t.push_back(d);
    }
    {
        PropDef d{"utf8only", K::Index, F | Sn, C::Once, S::Elsewhere, 0};
        d.names = boolNames();
        d.settable = false;
        t.push_back(d);
    }
    {
        PropDef d{"normalization", K::Index, F | Sn, C::Once, S::Elsewhere, 0};
        d.names = {{"none", 0}, {"formD", 16}, {"formKD", 32}, {"formC", 80}, {"formKC", 96}};
        d.settable = false;
        t.push_back(d);
    }
    {
        PropDef d{"casesensitivity", K::Index, F | Sn, C::Once, S::Elsewhere, 0};
        d.names = {{"sensitive", 0}, {"insensitive", 1}, {"mixed", 2}};
        d.settable = false;
        t.push_back(d);
    }
    {
        PropDef d{"volblocksize", K::Number, V, C::Once, S::Elsewhere, 16384};
        d.fmt = Fmt::Size;
        d.settable = false;
        t.push_back(d);
    }
    {
        PropDef d{"encryption", K::Index, F | V | Sn, C::Once, S::Elsewhere, 2};
        d.names = {{"on", 1}, {"off", 2}, {"aes-128-ccm", 3}, {"aes-192-ccm", 4}, {"aes-256-ccm", 5},
                   {"aes-128-gcm", 6}, {"aes-192-gcm", 7}, {"aes-256-gcm", 8}};
        d.settable = false;
        t.push_back(d);
    }
    {
        PropDef d{"keyformat", K::Index, F | V, C::Once, S::Elsewhere, 0};
        d.names = {{"none", 0}, {"raw", 1}, {"hex", 2}, {"passphrase", 3}};
        d.settable = false;
        t.push_back(d);
    }
    {
        PropDef d{"pbkdf2iters", K::Number, F | V, C::Once, S::Elsewhere, 0};
        d.settable = false;
        t.push_back(d);
    }
    {
        PropDef d{"volsize", K::Number, V | Sn, C::Local, S::Elsewhere, 0};
        d.fmt = Fmt::Size;
        t.push_back(d);
    }

    // Settable, stored in the properties ZAP (S20 §5.1).
    idx("aclinherit", F, C::Inherit, 4,
        {{"discard", 0}, {"noallow", 1}, {"restricted", 4}, {"passthrough", 3}, {"passthrough-x", 5}, {"secure", 4, true}});
    idx("aclmode", F, C::Inherit, 0, {{"discard", 0}, {"groupmask", 2}, {"passthrough", 3}, {"restricted", 4}});
    // Q6: the Linux default (off) is used, matching pools made on Linux.
    idx("acltype", F | Sn, C::Inherit, 0,
        {{"off", 0}, {"posix", 1}, {"nfsv4", 2}, {"disabled", 0, true}, {"noacl", 0, true}, {"posixacl", 1, true}});
    idx("atime", F, C::Inherit, 1, boolNames());
    idx("canmount", F, C::Local, 1, {{"off", 0}, {"on", 1}, {"noauto", 2}});
    idx("checksum", F | V, C::Inherit, 1,
        {{"on", 1}, {"off", 2}, {"fletcher2", 6}, {"fletcher4", 7}, {"sha256", 8}, {"noparity", 10}, {"sha512", 11},
         {"skein", 12}, {"edonr", 13}, {"blake3", 14}});
    idx("compression", F | V, C::Inherit, 1, compressionNames());
    str("context", F | V | Sn, C::Local, "none");
    str("fscontext", F | V | Sn, C::Local, "none");
    str("defcontext", F | V | Sn, C::Local, "none");
    str("rootcontext", F | V | Sn, C::Local, "none");
    idx("copies", F | V, C::Inherit, 1, {{"1", 1}, {"2", 2}, {"3", 3}});
    idx("dedup", F | V, C::Inherit, 2,
        {{"on", 1}, {"off", 2}, {"verify", 257}, {"sha256", 8}, {"sha256,verify", 264}, {"sha512", 11},
         {"sha512,verify", 267}, {"skein", 12}, {"skein,verify", 268}, {"edonr,verify", 269}, {"blake3", 14},
         {"blake3,verify", 270}});
    idx("devices", F | Sn, C::Inherit, 1, boolNames());
    idx("direct", F, C::Inherit, 1, {{"disabled", 0}, {"standard", 1}, {"always", 2}});
    idx("dnodesize", F, C::Inherit, 0,
        {{"legacy", 0}, {"auto", 1}, {"1k", 1024}, {"2k", 2048}, {"4k", 4096}, {"8k", 8192}, {"16k", 16384}});
    idx("exec", F | Sn, C::Inherit, 1, boolNames());
    num("filesystem_limit", F, C::Local, kNone64, Fmt::Count);
    str("keylocation", F | V, C::Local, "none");
    idx("logbias", F | V, C::Inherit, 0, {{"latency", 0}, {"throughput", 1}});
    idx("longname", F, C::Inherit, 0, boolNames());
    str("mlslabel", F | V | Sn, C::Inherit, "none");
    str("mountpoint", F, C::Inherit, "/");
    idx("nbmand", F | Sn, C::Inherit, 0, boolNames());
    idx("overlay", F, C::Inherit, 1, boolNames());
    idx("prefetch", F | V | Sn, C::Inherit, 2, {{"none", 0}, {"metadata", 1}, {"all", 2}});
    idx("primarycache", F | V | Sn, C::Inherit, 2, {{"none", 0}, {"metadata", 1}, {"all", 2}});
    idx("secondarycache", F | V | Sn, C::Inherit, 2, {{"none", 0}, {"metadata", 1}, {"all", 2}});
    num("quota", F, C::Local, 0, Fmt::SizeNone);
    idx("readonly", F | V, C::Inherit, 0, boolNames());
    num("recordsize", F, C::Inherit, 131072, Fmt::Size);
    idx("redundant_metadata", F | V, C::Inherit, 0, {{"all", 0}, {"most", 1}, {"some", 2}, {"none", 3}});
    num("refquota", F, C::Local, 0, Fmt::SizeNone);
    num("refreservation", F | V, C::Local, 0, Fmt::SizeNone);
    idx("relatime", F, C::Inherit, 1, boolNames());
    num("reservation", F | V, C::Local, 0, Fmt::SizeNone);
    idx("setuid", F | Sn, C::Inherit, 1, boolNames());
    str("sharenfs", F, C::Inherit, "off");
    str("sharesmb", F, C::Inherit, "off");
    idx("snapdev", F | V, C::Inherit, 0, {{"hidden", 0}, {"visible", 1}});
    idx("snapdir", F, C::Inherit, 0, {{"hidden", 0}, {"visible", 1}, {"disabled", 2}});
    num("snapshot_limit", F | V, C::Local, kNone64, Fmt::Count);
    num("special_small_blocks", F, C::Inherit, 0, Fmt::Size);
    idx("sync", F | V, C::Inherit, 0, {{"standard", 0}, {"always", 1}, {"disabled", 2}});
    idx("volmode", F | V, C::Inherit, 0, {{"default", 0}, {"full", 1}, {"geom", 1, true}, {"dev", 2}, {"none", 3}});
    idx("volthreading", V, C::Local, 1, boolNames());
    idx("vscan", F, C::Inherit, 0, boolNames());
    // 2.2 meaning: on = dir (1), shown as "on".
    idx("xattr", F | Sn, C::Inherit, 1, {{"off", 0}, {"on", 1}, {"sa", 2}, {"dir", 1, true}});
    // Q7: the Linux key `zoned` is read and written.
    idx("zoned", F, C::Inherit, 0, boolNames());
    return t;
}

struct Alias {
    std::string_view alias, name;
};
constexpr Alias kAliases[] = {
    {"compress", "compression"}, {"recsize", "recordsize"}, {"refer", "referenced"}, {"avail", "available"},
    {"ratio", "compressratio"}, {"refratio", "refcompressratio"}, {"reserv", "reservation"},
    {"refreserv", "refreservation"}, {"volblock", "volblocksize"}, {"usedsnap", "usedbysnapshots"},
    {"usedds", "usedbydataset"}, {"usedchild", "usedbychildren"}, {"usedrefreserv", "usedbyrefreservation"},
    {"lused", "logicalused"}, {"lrefer", "logicalreferenced"}, {"rdonly", "readonly"},
    {"jailed", "zoned"}, {"defer_destroy", "defer_destroy"},
};

uint64_t ratio100(uint64_t compressed, uint64_t uncompressed) {
    // S18 §3.2: 100 when nothing is compressed, else floor(u * 100 / c).
    if (compressed == 0) return 100;
    return uint64_t((static_cast<unsigned __int128>(uncompressed) * 100) / compressed);
}

std::string timeText(uint64_t t) {
    time_t tt = time_t(t);
    char buf[64];
    std::strftime(buf, sizeof buf, "%a %b %e %H:%M %Y", std::localtime(&tt));
    return buf;
}

// Compression names that are built rather than tabled.
std::optional<uint64_t> parseCompressionName(std::string_view s) {
    auto num = [](std::string_view x) -> std::optional<int> {
        if (x.empty() || x.size() > 4) return std::nullopt;
        int v = 0;
        for (char c : x) {
            if (c < '0' || c > '9') return std::nullopt;
            v = v * 10 + (c - '0');
        }
        return v;
    };
    if (s.rfind("gzip-", 0) == 0) {
        auto n = num(s.substr(5));
        if (n && *n >= 1 && *n <= 9) return uint64_t(4 + *n);
        return std::nullopt;
    }
    if (s == "zstd-fast") return uint64_t(16 + 128 * 103);
    if (s.rfind("zstd-fast-", 0) == 0) {
        auto n = num(s.substr(10));
        if (!n) return std::nullopt;
        if (*n >= 1 && *n <= 10) return uint64_t(16 + 128 * (102 + *n));
        if (*n >= 20 && *n <= 100 && *n % 10 == 0) return uint64_t(16 + 128 * (111 + *n / 10));
        if (*n == 500) return uint64_t(16 + 128 * 122);
        if (*n == 1000) return uint64_t(16 + 128 * 123);
        return std::nullopt;
    }
    if (s.rfind("zstd-", 0) == 0) {
        auto n = num(s.substr(5));
        if (n && *n >= 1 && *n <= 19) return uint64_t(16 + 128 * *n);
        return std::nullopt;
    }
    return std::nullopt;
}

std::string compressionText(uint64_t v) {
    const uint64_t algo = v & 0x7f, level = v >> 7;
    if (algo == 16 && level != 0) {
        if (level >= 1 && level <= 19) return "zstd-" + std::to_string(level);
        if (level >= 103 && level <= 112) return "zstd-fast-" + std::to_string(level - 102);
        if (level >= 113 && level <= 121) return "zstd-fast-" + std::to_string((level - 111) * 10);
        if (level == 122) return "zstd-fast-500";
        if (level == 123) return "zstd-fast-1000";
        return std::to_string(v);
    }
    if (level != 0) return std::to_string(v);
    if (algo >= 5 && algo <= 13 && algo != 10) return "gzip-" + std::to_string(algo - 4);
    switch (algo) {
    case 1: return "on";
    case 2: return "off";
    case 3: return "lzjb";
    case 10: return "gzip";
    case 14: return "zle";
    case 15: return "lz4";
    case 16: return "zstd";
    default: return std::to_string(v);
    }
}

bool knownIndexValue(const PropDef& d, uint64_t v) {
    if (d.name == "compression") return compressionText(v) != std::to_string(v);
    for (const auto& n : d.names)
        if (n.value == v) return true;
    return false;
}

// A reader that remembers what it read during one request.
class CachingReader final : public MosReader {
public:
    explicit CachingReader(MosReader& inner) : m_inner(inner) {}
    Result<DirRecord> dir(uint64_t obj) override {
        if (auto it = m_dirs.find(obj); it != m_dirs.end()) return it->second;
        auto r = m_inner.dir(obj);
        if (r) m_dirs[obj] = *r;
        return r;
    }
    Result<DatasetRecord> ds(uint64_t obj) override {
        if (auto it = m_ds.find(obj); it != m_ds.end()) return it->second;
        auto r = m_inner.ds(obj);
        if (r) m_ds[obj] = *r;
        return r;
    }
    Result<ZapMap> zap(uint64_t obj) override {
        if (auto it = m_zaps.find(obj); it != m_zaps.end()) return it->second;
        auto r = m_inner.zap(obj);
        if (r) m_zaps[obj] = *r;
        return r;
    }
    Result<uint8_t> objectType(uint64_t obj) override { return m_inner.objectType(obj); }
    Result<uint64_t> deadlistUsed(uint64_t obj) override { return m_inner.deadlistUsed(obj); }

private:
    MosReader& m_inner;
    std::map<uint64_t, DirRecord> m_dirs;
    std::map<uint64_t, DatasetRecord> m_ds;
    std::map<uint64_t, ZapMap> m_zaps;
};

ZapMap entriesToMap(zap::Zap& z, Result<void>& status) {
    ZapMap m;
    status = z.forEach([&](const zap::ZapEntry& e) {
        Value v;
        if (e.intSize == 1) {
            v.isString = true;
            v.str = e.valueString();
            while (!v.str.empty() && v.str.back() == '\0') v.str.pop_back();
        } else {
            v.num = e.values.empty() ? 0 : e.values[0];
        }
        m[e.name] = std::move(v);
        return true;
    });
    return m;
}

class ViewReader final : public MosReader {
public:
    explicit ViewReader(PoolView& v) : m_view(v) {}
    Result<DirRecord> dir(uint64_t obj) override {
        auto dn = m_view.mos().dnode(obj);
        if (!dn) return dn.error();
        return DirRecord::decode(dn->info().bonus, dn->info().order);
    }
    Result<DatasetRecord> ds(uint64_t obj) override {
        auto dn = m_view.mos().dnode(obj);
        if (!dn) return dn.error();
        return DatasetRecord::decode(dn->info().bonus, dn->info().order);
    }
    Result<ZapMap> zap(uint64_t obj) override {
        auto dn = m_view.mos().dnode(obj);
        if (!dn) return dn.error();
        auto z = zap::Zap::open(std::move(*dn));
        if (!z) return z.error();
        Result<void> st;
        ZapMap m = entriesToMap(*z, st);
        if (!st) return st.error();
        return m;
    }
    Result<uint8_t> objectType(uint64_t obj) override {
        auto dn = m_view.mos().dnode(obj);
        if (!dn) return dn.error();
        return dn->info().type;
    }
    Result<uint64_t> deadlistUsed(uint64_t obj) override {
        auto dn = m_view.mos().dnode(obj);
        if (!dn) return dn.error();
        if (dn->info().bonus.size() < 8) return makeError(UZFS_ECORRUPT, "deadlist header too short");
        return codec::load64(dn->info().bonus.data(), dn->info().order);   // S19 §3.1: used first
    }

private:
    PoolView& m_view;
};

} // namespace

// ---------------------------------------------------------------------------
// Catalogue

const std::vector<PropDef>& table() {
    static const std::vector<PropDef> t = buildTable();
    return t;
}

const PropDef* find(std::string_view name) {
    for (const auto& a : kAliases)
        if (a.alias == name) name = a.name;
    for (const auto& d : table())
        if (d.name == name) return &d;
    return nullptr;
}

const std::vector<std::string_view>& allOrder() {
    static const std::vector<std::string_view> order = {
        "type", "creation", "used", "available", "referenced", "compressratio", "mounted", "origin", "quota",
        "reservation", "recordsize", "mountpoint", "sharenfs", "volsize", "volblocksize", "checksum", "compression",
        "atime", "devices", "exec", "setuid", "readonly", "zoned", "snapdir", "aclmode", "aclinherit", "createtxg",
        "canmount", "xattr", "copies", "version", "utf8only", "normalization", "casesensitivity", "vscan", "nbmand", "sharesmb", "refquota", "refreservation", "guid",
        "primarycache", "secondarycache", "defer_destroy", "userrefs", "usedbysnapshots", "usedbydataset",
        "usedbychildren", "usedbyrefreservation", "logbias", "objsetid", "dedup", "mlslabel", "sync", "dnodesize",
        "refcompressratio", "written", "clones", "logicalused", "logicalreferenced", "volmode", "filesystem_limit",
        "snapshot_limit", "filesystem_count", "snapshot_count", "snapdev", "acltype", "context", "fscontext",
        "defcontext", "rootcontext", "relatime", "redundant_metadata", "overlay", "encryption", "keylocation",
        "keyformat", "pbkdf2iters", "special_small_blocks", "prefetch", "direct", "longname", "volthreading",
        "snapshots_changed"};
    return order;
}

bool isUserPropertyName(std::string_view n) {
    if (n.empty() || n.size() > 255 || n[0] == '-') return false;
    bool colon = false;
    for (char c : n) {
        if (c == ':') colon = true;
        else if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return false;
    }
    return colon;
}

bool isReservedQueryName(std::string_view n) {
    static const char* prefixes[] = {"userused@", "userquota@", "groupused@", "groupquota@", "userobjused@",
                                     "userobjquota@", "groupobjused@", "groupobjquota@", "projectused@",
                                     "projectquota@", "projectobjused@", "projectobjquota@", "written@", "written#"};
    for (const char* p : prefixes)
        if (n.rfind(p, 0) == 0) return true;
    return false;
}

// ---------------------------------------------------------------------------
// Values

Result<uint64_t> parseSizeText(std::string_view text, bool allowNone) {
    if (allowNone && text == "none") return kNone64;
    if (text.empty()) return makeError(UZFS_EINVAL, "empty number");
    std::string s(text);
    char* end = nullptr;
    errno = 0;
    // Plain integers exactly; fractions with a unit as the reference tool does.
    bool allDigits = std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
    if (allDigits) {
        unsigned long long v = std::strtoull(s.c_str(), &end, 10);
        if (errno == ERANGE) return makeError(UZFS_EINVAL, "number too large: " + s);
        return uint64_t(v);
    }
    double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || v < 0 || !std::isfinite(v)) return makeError(UZFS_EINVAL, "bad number '" + s + "'");
    std::string unit(end);
    for (auto& c : unit) c = char(std::toupper(static_cast<unsigned char>(c)));
    if (unit.size() == 2 && unit[1] == 'B') unit.pop_back();
    else if (unit == "B") unit.clear();
    double mul = 1;
    if (unit == "K") mul = 1024.0;
    else if (unit == "M") mul = 1048576.0;
    else if (unit == "G") mul = 1073741824.0;
    else if (unit == "T") mul = 1099511627776.0;
    else if (unit == "P") mul = 1125899906842624.0;
    else if (unit == "E") mul = 1152921504606846976.0;
    else if (!unit.empty()) return makeError(UZFS_EINVAL, "bad number '" + s + "'");
    const double r = v * mul;
    if (r >= 18446744073709551615.0) return makeError(UZFS_EINVAL, "number too large: " + s);
    if (unit.empty() && r != std::floor(r)) return makeError(UZFS_EINVAL, "bad number '" + s + "'");
    return uint64_t(r);
}

Result<Value> parseValue(const PropDef& d, std::string_view text) {
    Value v;
    switch (d.kind) {
    case Kind::String:
        v.isString = true;
        v.str = std::string(text);
        return v;
    case Kind::Number: {
        const bool none = d.fmt == Fmt::SizeNone || d.fmt == Fmt::Count;
        if (none && text == "none") {
            v.num = d.fmt == Fmt::Count ? kNone64 : 0;
            return v;
        }
        auto n = parseSizeText(text, false);
        if (!n) return makeError(UZFS_EINVAL, "bad " + std::string(d.name) + " value '" + std::string(text) + "'");
        v.num = *n;
        return v;
    }
    case Kind::Index:
        for (const auto& n : d.names)
            if (!n.name.empty() && n.name == text) {
                v.num = n.value;
                return v;
            }
        if (d.name == "compression")
            if (auto c = parseCompressionName(text)) {
                v.num = *c;
                return v;
            }
        {
            std::string allowed;
            for (const auto& n : d.names)
                if (!n.alias && !n.name.empty()) allowed += (allowed.empty() ? "" : " | ") + std::string(n.name);
            if (d.name == "compression") allowed += " | gzip-[1-9] | zstd-[1-19] | zstd-fast-[1-10,20,...,100,500,1000]";
            return makeError(UZFS_EINVAL, "bad " + std::string(d.name) + " value '" + std::string(text) + "' (" + allowed + ")");
        }
    }
    return makeError(UZFS_EINVAL, "bad value");
}

std::string indexName(const PropDef& d, uint64_t v) {
    if (d.name == "compression") return compressionText(v);
    for (const auto& n : d.names)
        if (n.value == v && !n.alias && !n.name.empty()) return std::string(n.name);
    return std::to_string(v);
}

std::string niceNumber(uint64_t v) {
    static const char* units = "BKMGTPE";
    if (v < 1024) return std::to_string(v) + "B";
    double x = double(v);
    int u = 0;
    while (x >= 1024 && u < 6) {
        x /= 1024;
        ++u;
    }
    char buf[32];
    if (x < 10) std::snprintf(buf, sizeof buf, "%.2f%c", x, units[u]);
    else if (x < 100) std::snprintf(buf, sizeof buf, "%.1f%c", x, units[u]);
    else std::snprintf(buf, sizeof buf, "%.0f%c", x, units[u]);
    return buf;
}

std::string ratioText(uint64_t r, bool parsable) {
    char b[32];
    std::snprintf(b, sizeof b, "%llu.%02llu%s", (unsigned long long)(r / 100), (unsigned long long)(r % 100), parsable ? "" : "x");
    return b;
}

std::string formatNumber(const PropDef& d, uint64_t v, bool parsable) {
    switch (d.fmt) {
    case Fmt::Plain: return std::to_string(v);
    case Fmt::Size: return parsable ? std::to_string(v) : niceNumber(v);
    case Fmt::SizeNone: return v == 0 && !parsable ? "none" : parsable ? std::to_string(v) : niceNumber(v);
    case Fmt::Count: return v == kNone64 ? "none" : std::to_string(v);
    case Fmt::Time: return parsable ? std::to_string(v) : timeText(v);
    case Fmt::Ratio: return ratioText(v, parsable);
    }
    return std::to_string(v);
}

std::unique_ptr<MosReader> readerFor(PoolView& view) { return std::make_unique<ViewReader>(view); }

// ---------------------------------------------------------------------------
// Lookup (S18 §5.3, S20 §6.1)

Result<Lookup> lookupProperty(MosReader& mos, const PoolContext& pc, const DatasetRef& d, const std::string& name,
                              bool inheritable) {
    Lookup L;
    const PropDef* def = find(name);
    auto dirName = [&](uint64_t obj) {
        auto it = pc.dirNames.find(obj);
        return it == pc.dirNames.end() ? std::to_string(obj) : it->second;
    };
    if (d.snapshot) {
        auto rec = mos.ds(d.dsObj);
        if (!rec) return rec.error();
        if (rec->snapProps) {
            auto z = mos.zap(rec->snapProps);
            if (!z) return z.error();
            if (auto it = z->find(name); it != z->end()) {
                L.found = true;
                L.value = it->second;
                L.source = "local";
                return L;
            }
            const bool skipRecvd = inheritable && z->count(name + "$inherit");
            if (!skipRecvd)
                if (auto it = z->find(name + "$recvd"); it != z->end()) {
                    L.found = true;
                    L.value = it->second;
                    L.source = "received";
                    L.fromRecvd = true;
                    return L;
                }
        }
    }
    uint64_t dirObj = d.dirObj;
    bool inheriting = d.snapshot;
    while (dirObj) {
        if (inheriting && !inheritable) break;
        auto dr = mos.dir(dirObj);
        if (!dr) return dr.error();
        if (dr->props) {
            auto z = mos.zap(dr->props);
            if (!z) return z.error();
            const Value* found = nullptr;
            bool recvd = false;
            if (auto it = z->find(name + "$iuv"); it != z->end() && def && def->kind == Kind::Index &&
                                                   !it->second.isString && knownIndexValue(*def, it->second.num))
                found = &it->second;
            else if (auto it2 = z->find(name); it2 != z->end())
                found = &it2->second;
            else if (!z->count(name + "$inherit"))
                if (auto it3 = z->find(name + "$recvd"); it3 != z->end()) {
                    found = &it3->second;
                    recvd = true;
                }
            if (found) {
                L.found = true;
                L.value = *found;
                L.atDir = dirObj;
                L.fromRecvd = recvd;
                L.source = !inheriting ? (recvd ? "received" : "local") : "inherited from " + dirName(dirObj);
                return L;
            }
        }
        dirObj = dr->parent;
        inheriting = true;
    }
    L.source = "default";
    if (def) {
        L.value.isString = def->kind == Kind::String;
        L.value.num = def->defNum;
        L.value.str = std::string(def->defStr);
    }
    return L;
}

// ---------------------------------------------------------------------------
// Available space (S20 §6.10)

Result<uint64_t> availableToDir(MosReader& mos, const PoolContext& pc, uint64_t dirObj) {
    std::vector<DirRecord> chain;
    for (uint64_t o = dirObj; o;) {
        auto r = mos.dir(o);
        if (!r) return r.error();
        chain.push_back(*r);
        o = r->parent;
    }
    uint64_t p = UINT64_MAX;   // ∞ above the root
    for (size_t i = chain.size(); i-- > 0;) {
        const DirRecord& d = chain[i];
        uint64_t q = d.quota ? d.quota : UINT64_MAX;
        if (i == chain.size() - 1) q = std::min(q, pc.adjustedPoolSize);
        const uint64_t u = d.used;
        if (d.reservation > u && p != UINT64_MAX) p += d.reservation - u;
        p = u > q ? 0 : std::min(p, q == UINT64_MAX ? UINT64_MAX : q - u);
    }
    return p;
}

namespace {
// Effective local-only number (class L): own directory, local then received.
Result<uint64_t> ownNumber(MosReader& mos, const DirRecord& dr, const std::string& n) {
    if (!dr.props) return uint64_t(0);
    auto z = mos.zap(dr.props);
    if (!z) return z.error();
    if (auto it = z->find(n); it != z->end() && !it->second.isString) return it->second.num;
    if (auto it = z->find(n + "$recvd"); it != z->end() && !it->second.isString) return it->second.num;
    return uint64_t(0);
}
} // namespace

Result<uint64_t> availableForDataset(MosReader& mos, const PoolContext& pc, const DatasetRef& d) {
    auto a = availableToDir(mos, pc, d.dirObj);
    if (!a) return a.error();
    auto dr = mos.dir(d.dirObj);
    if (!dr) return dr.error();
    auto h = mos.ds(d.dsObj);
    if (!h) return h.error();
    auto R = ownNumber(mos, *dr, "refreservation");
    if (!R) return R.error();
    auto Q = ownNumber(mos, *dr, "refquota");
    if (!Q) return Q.error();
    uint64_t v = *a;
    if (*R > h->unique && v != UINT64_MAX) v += *R - h->unique;
    if (*Q) v = h->referenced < *Q ? std::min(v, *Q - h->referenced) : 0;
    return v;
}

// ---------------------------------------------------------------------------
// auto(V, B) (S20 §6.11)

uint64_t autoRefreservation(uint64_t V, uint64_t B, const std::vector<TopLevelShape>& tops, uint64_t copies) {
    uint64_t n = B ? V / B : 0;
    const uint64_t blocks = n;
    unsigned __int128 D = 0;
    bool anyRaidz = false;
    for (const auto& t : tops) {
        if (!t.raidz) continue;
        anyRaidz = true;
        const uint64_t a = uint64_t(1) << t.ashift, c = t.children, p = t.parity;
        auto asize = [&](uint64_t s) -> uint64_t {
            const uint64_t k = (s - 1) / a + 1;
            const uint64_t kp = k + p * ((k + (c - p) - 1) / (c - p));
            const uint64_t r = (kp + p) / (p + 1) * (p + 1);
            return r * a;
        };
        const uint64_t ref = asize(131072) / 512;
        unsigned __int128 dv = ref ? (static_cast<unsigned __int128>(blocks) * asize(B) / ref) * 256 : 0;
        if (dv > UINT64_MAX) dv = UINT64_MAX;
        D = std::max(D, dv);
    }
    if (!anyRaidz) D = static_cast<unsigned __int128>(blocks) * B;
    uint64_t m = 7;
    while (n > 1) {
        n = (n + 1023) / 1024;
        m += n;
    }
    unsigned __int128 total = static_cast<unsigned __int128>(copies) * D +
                              static_cast<unsigned __int128>(std::min<uint64_t>(3, copies + 1)) * m * 131072;
    return total > UINT64_MAX ? UINT64_MAX : uint64_t(total);
}

// ---------------------------------------------------------------------------
// zfs get

Result<std::vector<PropValue>> getDatasetProperties(MosReader& inner, const PoolContext& pc, const DatasetRef& d,
                                                    const std::vector<std::string>& wanted) {
    CachingReader mos(inner);
    auto recR = mos.ds(d.dsObj);
    if (!recR) return recR.error();
    const DatasetRecord rec = *recR;
    auto drR = mos.dir(d.dirObj);
    if (!drR) return drR.error();
    const DirRecord dr = *drR;
    const uint8_t myType = d.snapshot ? kSnap : d.volume ? kVol : kFs;
    const uint8_t headType = d.volume ? kVol : kFs;
    auto applies = [&](const PropDef& p) {
        if (d.snapshot) return (p.types & kSnap) && ((p.types & headType) || p.types == kSnap);
        return (p.types & myType) != 0;
    };
    auto nameOf = [&](uint64_t dsObj) {
        auto it = pc.dsNames.find(dsObj);
        return it == pc.dsNames.end() ? std::to_string(dsObj) : it->second;
    };
    auto dirZap = [&](uint64_t dirObj) -> Result<ZapMap> {
        auto t = mos.objectType(dirObj);
        if (!t) return t.error();
        if (*t != 196) return ZapMap{};
        return mos.zap(dirObj);
    };

    std::vector<PropValue> out;
    auto emit = [&](const std::string& n, const std::string& human, const std::string& raw, const std::string& source) {
        out.push_back({n, human, raw, source, "-"});
    };
    auto emitNum = [&](const PropDef& p, uint64_t v, const std::string& source) {
        emit(std::string(p.name), formatNumber(p, v, false), formatNumber(p, v, true), source);
    };

    // One property; returns false when it is not reported for this dataset.
    std::function<Result<bool>(const PropDef&)> one = [&](const PropDef& p) -> Result<bool> {
        const std::string n(p.name);
        if (!applies(p)) return false;
        if (p.store == Store::Computed) {
            if (n == "type") emit(n, d.snapshot ? "snapshot" : d.volume ? "volume" : "filesystem",
                                  d.snapshot ? "snapshot" : d.volume ? "volume" : "filesystem", "-");
            else if (n == "creation") emitNum(p, rec.creationTime, "-");
            else if (n == "used") emitNum(p, d.snapshot ? rec.unique : dr.used, "-");
            else if (n == "available") {
                if (!pc.haveSpace) return false;
                auto a = availableForDataset(mos, pc, d);
                if (!a) return a.error();
                emitNum(p, *a, "-");
            } else if (n == "referenced") emitNum(p, rec.referenced, "-");
            else if (n == "compressratio")
                emitNum(p, d.snapshot ? ratio100(rec.compressed, rec.uncompressed) : ratio100(dr.compressed, dr.uncompressed), "-");
            else if (n == "refcompressratio") emitNum(p, ratio100(rec.compressed, rec.uncompressed), "-");
            else if (n == "mounted") emit(n, "no", "no", "-");
            else if (n == "origin") {
                if (!dr.origin || dr.origin == pc.originSnap) return false;
                emit(n, nameOf(dr.origin), nameOf(dr.origin), "-");
            } else if (n == "clones") {
                if (!rec.nextClones) return false;
                auto z = mos.zap(rec.nextClones);
                if (!z) return z.error();
                if (z->size() != rec.children - 1) return false;
                std::vector<std::string> names;
                for (const auto& [k, v] : *z) names.push_back(nameOf(v.num));
                std::sort(names.begin(), names.end());
                std::string s;
                for (const auto& x : names) s += (s.empty() ? "" : ",") + x;
                emit(n, s, s, "-");
            } else if (n == "defer_destroy") {
                const char* v = (rec.flags & kDsFlagDeferDestroy) ? "on" : "off";
                emit(n, v, v, "-");
            } else if (n == "userrefs") {
                uint64_t c = 0;
                if (rec.userHolds) {
                    auto z = mos.zap(rec.userHolds);
                    if (!z) return z.error();
                    c = z->size();
                }
                emitNum(p, c, "-");
            } else if (n == "createtxg") emitNum(p, rec.creationTxg, "-");
            else if (n == "guid") emitNum(p, rec.guid, "-");
            else if (n == "objsetid") emitNum(p, d.dsObj, "-");
            else if (n.rfind("usedby", 0) == 0) {
                if (!(dr.flags & kDirFlagUsedBreakdown)) return false;
                uint64_t v = n == "usedbydataset" ? dr.breakdown[kUsedByDataset]
                           : n == "usedbysnapshots" ? dr.breakdown[kUsedBySnapshots]
                           : n == "usedbychildren" ? dr.breakdown[kUsedByChildren] + dr.breakdown[kUsedByChildReserv]
                                                   : dr.breakdown[kUsedByRefreserv];
                emitNum(p, v, "-");
            } else if (n == "written") {
                if (!rec.prevSnap) return false;
                auto P = mos.ds(rec.prevSnap);
                if (!P) return P.error();
                uint64_t dlUsed = 0;
                if (rec.deadlist) {
                    auto u = mos.deadlistUsed(rec.deadlist);
                    if (!u) return u.error();
                    dlUsed = *u;
                }
                emitNum(p, rec.referenced - P->referenced + dlUsed, "-");
            } else if (n == "logicalused") emitNum(p, dr.uncompressed, "-");
            else if (n == "logicalreferenced") emitNum(p, rec.uncompressed, "-");
            else if (n == "filesystem_count" || n == "snapshot_count") {
                auto z = dirZap(d.dirObj);
                if (!z) return z.error();
                auto it = z->find(n == "filesystem_count" ? "com.joyent:filesystem_count" : "com.joyent:snapshot_count");
                if (it == z->end()) emit(n, "none", "none", "default");
                else emitNum(p, it->second.num, "-");
            } else if (n == "snapshots_changed") {
                auto z = dirZap(d.dirObj);
                if (!z) return z.error();
                auto it = z->find("com.ixsystems:snapshots_changed");
                if (it == z->end()) return false;
                emitNum(p, it->second.num, "-");
            } else if (n == "name") emit(n, d.name, d.name, "-");
            else if (n == "inconsistent") emitNum(p, (rec.flags & kDsFlagInconsistent) ? 1 : 0, "-");
            else if (n == "unique") emitNum(p, rec.unique, "-");
            else if (n == "numclones") emitNum(p, rec.children ? rec.children - 1 : 0, "-");
            else if (n == "prevsnap") {
                if (!rec.prevSnap || rec.prevSnap == pc.originSnap) return false;
                emit(n, nameOf(rec.prevSnap), nameOf(rec.prevSnap), "-");
            } else return false;
            return true;
        }
        if (n == "volsize") {
            emitNum(p, d.volsize, "local");
            return true;
        }
        if (n == "volblocksize") {
            if (d.snapshot) return false;
            // As the native tool: "default" when the default size, else "-".
            emitNum(p, d.volblocksize, d.volblocksize == p.defNum ? "default" : "-");
            return true;
        }
        if (n == "version" || n == "utf8only" || n == "normalization" || n == "casesensitivity") {
            std::optional<uint64_t> v;
            if (pc.zplValue) v = pc.zplValue(d.dsObj, n);
            if (!v) return false;   // not a filesystem (or its master node cannot be read)
            if (p.kind == Kind::Index) emit(n, indexName(p, *v), indexName(p, *v), "-");
            else emitNum(p, *v, "-");
            return true;
        }
        if (p.store == Store::Elsewhere) {   // encryption and key properties: not encrypted
            if (p.kind == Kind::Index) emit(n, indexName(p, p.defNum), indexName(p, p.defNum), "default");
            else emitNum(p, p.defNum, "default");
            return true;
        }
        if (n == "keylocation") {   // only encryption roots have one (S28)
            emit(n, "none", "none", "default");
            return true;
        }
        if (n == "readonly" && pc.readOnlyImport) {
            emit(n, "on", "on", "temporary");
            return true;
        }
        const bool inheritable = p.cls == Cls::Inherit || p.cls == Cls::Once;
        auto L = lookupProperty(mos, pc, d, n, inheritable);
        if (!L) return L.error();
        std::string source = L->source;
        if (p.kind == Kind::String) {
            std::string v = L->value.isString ? L->value.str : std::to_string(L->value.num);
            if (n == "mountpoint" && !v.empty() && v[0] == '/') {
                // S20 §6.1 rule 4: the value plus the part of the name below
                // the directory where it was found.
                std::string below;
                const uint64_t at = L->found ? L->atDir : pc.rootDir;
                auto it = pc.dirNames.find(at);
                const std::string base = it == pc.dirNames.end() ? pc.poolName : it->second;
                const std::string head = d.name.substr(0, d.name.find('@'));
                if (!(L->found && L->fromRecvd && at == d.dirObj) && head.size() > base.size())
                    below = head.substr(base.size() + 1);
                if (!L->found) below = head;   // default "/" at the root directory
                if (!below.empty()) v = (v == "/" ? "/" : v + "/") + below;
            }
            emit(n, v, v, source);
        } else if (p.kind == Kind::Index) {
            uint64_t v = L->value.isString ? p.defNum : L->value.num;
            emit(n, indexName(p, v), indexName(p, v), source);
        } else {
            uint64_t v = L->value.isString ? p.defNum : L->value.num;
            emitNum(p, v, source);
        }
        return true;
    };

    auto userProps = [&]() -> Result<std::vector<std::string>> {
        std::set<std::string> names;
        auto collect = [&](uint64_t zobj) -> Result<void> {
            auto z = mos.zap(zobj);
            if (!z) return z.error();
            for (const auto& [k, v] : *z) {
                std::string base = k.substr(0, k.find('$'));
                if (isUserPropertyName(base)) names.insert(base);
            }
            return {};
        };
        if (d.snapshot && rec.snapProps)
            if (auto r = collect(rec.snapProps); !r) return r.error();
        for (uint64_t o = d.dirObj; o;) {
            auto x = mos.dir(o);
            if (!x) return x.error();
            if (x->props)
                if (auto r = collect(x->props); !r) return r.error();
            o = x->parent;
        }
        return std::vector<std::string>(names.begin(), names.end());
    };
    auto oneUser = [&](const std::string& n) -> Result<bool> {
        auto L = lookupProperty(mos, pc, d, n, true);
        if (!L) return L.error();
        if (!L->found) return false;
        std::string v = L->value.isString ? L->value.str : std::to_string(L->value.num);
        emit(n, v, v, L->source);
        return true;
    };

    const bool all = wanted.empty() || (wanted.size() == 1 && wanted[0] == "all");
    if (all) {
        for (auto n : allOrder()) {
            const PropDef* p = find(n);
            if (!p) continue;
            if (auto r = one(*p); !r) return r.error();
        }
        auto u = userProps();
        if (!u) return u.error();
        for (const auto& n : *u)
            if (auto r = oneUser(n); !r) return r.error();
        return out;
    }
    for (const auto& w : wanted) {
        if (w == "all") {
            auto r = getDatasetProperties(inner, pc, d, {"all"});
            if (!r) return r.error();
            out.insert(out.end(), r->begin(), r->end());
            continue;
        }
        if (isUserPropertyName(w)) {
            auto r = oneUser(w);
            if (!r) return r.error();
            if (!*r) emit(w, "-", "-", "-");
            continue;
        }
        const PropDef* p = find(w);
        if (!p) return makeError(UZFS_EINVAL, "bad property list: invalid property '" + w + "'");
        auto r = one(*p);
        if (!r) return r.error();
        if (!*r) emit(std::string(p->name), "-", "-", "-");
    }
    return out;
}


// ---------------------------------------------------------------------------
// zpool get

Result<std::vector<PropValue>> getPoolProperties(const PoolPropInput& in, const std::vector<std::string>& names) {
    std::vector<PropValue> out;
    auto emit = [&](const std::string& n, const std::string& human, const std::string& raw, const std::string& src) {
        out.push_back({n, human, raw, src, "-"});
    };
    auto size = [&](const std::string& n, uint64_t v, bool known, const std::string& src = "-") {
        if (!known) emit(n, "-", "-", src);
        else emit(n, niceNumber(v), std::to_string(v), src);
    };
    auto stored = [&](const PoolPropDef& d) -> std::optional<Value> {
        auto it = in.poolProps.find(std::string(d.name));
        if (it == in.poolProps.end()) return std::nullopt;
        return it->second;
    };
    auto numSource = [&](const PoolPropDef& d, uint64_t& v) {
        auto s = stored(d);
        v = s && !s->isString ? s->num : d.defNum;
        // S08 §3.5: an entry equal to the default reports "default".
        return !s || v == d.defNum ? std::string("default") : std::string("local");
    };
    std::function<Result<bool>(const std::string&)> one = [&](const std::string& n) -> Result<bool> {
        if (n.rfind("feature@", 0) == 0) {
            const auto* f = codec::featureByName(n.substr(8));
            if (!f) return makeError(UZFS_EINVAL, "invalid property '" + n + "'");
            auto it = in.features.find(std::string(f->guid));
            const char* st = it == in.features.end() ? "disabled" : it->second ? "active" : "enabled";
            emit(n, st, st, "local");
            return true;
        }
        if (n.find(':') != std::string::npos) {
            auto it = in.poolProps.find(n);
            if (it == in.poolProps.end() || !it->second.isString) emit(n, "-", "-", "-");
            else emit(n, it->second.str, it->second.str, "local");
            return true;
        }
        const PoolPropDef* d = findPool(n);
        if (!d) return makeError(UZFS_EINVAL, "invalid property '" + n + "'");
        const std::string name(d->name);
        if (name == "size") size(name, in.size, in.haveSize);
        else if (name == "capacity") {
            if (!in.haveSize || !in.haveAllocated) emit(name, "-", "-", "-");
            else {
                const uint64_t c = in.size ? uint64_t((static_cast<unsigned __int128>(in.allocated) * 100) / in.size) : 0;
                emit(name, std::to_string(c) + "%", std::to_string(c), "-");
            }
        } else if (name == "altroot") emit(name, "-", "-", "default");
        else if (name == "health") emit(name, in.health.empty() ? "-" : in.health, in.health.empty() ? "-" : in.health, "-");
        else if (name == "guid") emit(name, std::to_string(in.guid), std::to_string(in.guid), "-");
        else if (name == "load_guid") {
            if (!in.loadGuid) emit(name, "-", "-", "-");
            else emit(name, std::to_string(in.loadGuid), std::to_string(in.loadGuid), "-");
        } else if (name == "version") {
            if (in.version == 5000) emit(name, "-", "-", "default");
            else emit(name, std::to_string(in.version), std::to_string(in.version), "local");
        } else if (name == "bootfs") {
            auto s = stored(*d);
            if (!s || s->num == 0) emit(name, "-", "-", "default");
            else {
                auto it = in.dsNames.find(s->num);
                std::string v = it == in.dsNames.end() ? std::to_string(s->num) : it->second;
                emit(name, v, v, "local");
            }
        } else if (name == "cachefile") {
            if (in.cachefile.empty()) emit(name, "-", "-", "default");
            else emit(name, in.cachefile, in.cachefile, "local");
        } else if (name == "dedupratio" || name == "bcloneratio") emit(name, "1.00x", "1.00", "-");
        else if (name == "free") size(name, in.size > in.allocated ? in.size - in.allocated : 0, in.haveSize && in.haveAllocated);
        else if (name == "allocated") size(name, in.allocated, in.haveAllocated);
        else if (name == "readonly") emit(name, in.readOnly ? "on" : "off", in.readOnly ? "on" : "off", "-");
        else if (name == "comment") {
            if (!in.comment) emit(name, "-", "-", "default");
            else emit(name, *in.comment, *in.comment, "local");
        } else if (name == "compatibility") {
            if (!in.compatibility || in.compatibility->empty()) emit(name, "off", "off", "default");
            else emit(name, *in.compatibility, *in.compatibility, "local");
        } else if (name == "expandsize" || name == "checkpoint" || name == "fragmentation") emit(name, "-", "-", "-");
        else if (name == "freeing") size(name, in.freeing, true);
        else if (name == "leaked") size(name, in.leaked, true);
        else if (name == "bcloneused" || name == "bclonesaved") size(name, 0, true);
        else if (name == "maxblocksize") {
            const auto* f = codec::featureByName("large_blocks");
            const uint64_t v = in.features.count(std::string(f->guid)) ? 16777216 : 131072;
            emit(name, std::to_string(v), std::to_string(v), "default");
        } else if (name == "maxdnodesize") {
            const auto* f = codec::featureByName("large_dnode");
            const uint64_t v = in.features.count(std::string(f->guid)) ? 16384 : 512;
            emit(name, std::to_string(v), std::to_string(v), "default");
        } else if (name == "dedup_table_quota") {
            uint64_t v = 0;
            std::string src = numSource(*d, v);
            if (v == UINT64_MAX) emit(name, "auto", "auto", src);
            else if (v == 0) emit(name, "none", "none", src);
            else emit(name, niceNumber(v), std::to_string(v), src);
        } else if (d->kind == Kind::Index) {
            uint64_t v = 0;
            std::string src = numSource(*d, v);
            std::string t = std::to_string(v);
            for (const auto& nm : d->names)
                if (nm.value == v && !nm.alias) t = std::string(nm.name);
            emit(name, t, t, src);
        } else {   // ashift
            uint64_t v = 0;
            std::string src = numSource(*d, v);
            emit(name, std::to_string(v), std::to_string(v), src);
        }
        return true;
    };
    const bool all = names.empty() || (names.size() == 1 && names[0] == "all");
    if (all) {
        for (const auto& d : poolTable()) {
            if (d.name == "maxblocksize" || d.name == "maxdnodesize") continue;   // hidden
            if (auto r = one(std::string(d.name)); !r) return r.error();
        }
        for (const auto& f : codec::featureTable())
            if (auto r = one("feature@" + std::string(f.name)); !r) return r.error();
        for (const auto& [guid, ref] : in.features)
            if (!codec::featureByGuid(guid)) {
                const char* st = ref ? "readonly" : "inactive";
                emit("unsupported@" + guid, st, st, "local");
            }
        for (const auto& [k, v] : in.poolProps)
            if (k.find(':') != std::string::npos && v.isString) emit(k, v.str, v.str, "local");
        return out;
    }
    for (const auto& n : names)
        if (auto r = one(n); !r) return r.error();
    return out;
}

// ---------------------------------------------------------------------------
// Read-only pools

namespace {
Result<uint64_t> originSnapOf(MosReader& mos) {
    auto od = mos.zap(1);
    if (!od) return od.error();
    auto it = od->find("root_dataset");
    if (it == od->end()) return makeError(UZFS_ECORRUPT, "object directory has no root_dataset");
    auto root = mos.dir(it->second.num);
    if (!root) return root.error();
    auto kids = mos.zap(root->childMap);
    if (!kids) return kids.error();
    auto o = kids->find("$ORIGIN");
    if (o == kids->end()) return uint64_t(0);
    auto odir = mos.dir(o->second.num);
    if (!odir) return odir.error();
    if (!odir->headDataset) return uint64_t(0);
    auto h = mos.ds(odir->headDataset);
    if (!h) return h.error();
    return h->prevSnap;
}
} // namespace

Result<PoolContext> contextFor(PoolView& view, MosReader& mos) {
    PoolContext pc;
    pc.poolName = view.name();
    pc.readOnlyImport = true;
    auto list = view.datasets();
    if (!list) return list.error();
    for (const auto& d : *list) {
        pc.dsNames[d.object] = d.name;
        if (d.kind != DatasetKind::Snapshot) pc.dirNames[d.directory] = d.name;
        if (d.name == view.name()) pc.rootDir = d.directory;
    }
    auto o = originSnapOf(mos);
    if (!o) return o.error();
    pc.originSnap = *o;
    PoolView* v = &view;
    pc.zplValue = [v](uint64_t dsObj, const std::string& prop) -> std::optional<uint64_t> {
        auto dn = v->mos().dnode(dsObj);
        if (!dn) return std::nullopt;
        auto rec = DatasetRecord::decode(dn->info().bonus, dn->info().order);
        if (!rec || rec->rootBp.isHole()) return std::nullopt;
        auto os = dmu::ObjectSet::open(v->blocks(), rec->rootBp);
        if (!os || (*os)->type() != 2) return std::nullopt;
        auto objs = zpl::readOnlyObjects(**os);
        zpl::FsParams p;
        p.readOnly = true;
        p.poolVersion = v->version();
        auto fs = zpl::Filesystem::open(*objs, p);
        if (!fs) return std::nullopt;
        return zpl::masterNodeProperty(**fs, prop);
    };
    return pc;
}

Result<PoolPropInput> poolInputFor(PoolView& view, MosReader& mos) {
    PoolPropInput in;
    in.name = view.name();
    in.guid = view.guid();
    in.readOnly = true;
    in.version = view.version();
    in.comment = view.config().getString("comment");
    in.compatibility = view.config().getString("compatibility");
    auto od = mos.zap(1);
    if (!od) return od.error();
    if (auto it = od->find("pool_props"); it != od->end() && it->second.num) {
        auto z = mos.zap(it->second.num);
        if (!z) return z.error();
        in.poolProps = *z;
    }
    for (const auto& [k, ref] : view.features()) {
        const auto* f = codec::featureByName(k);
        in.features[f ? std::string(f->guid) : k] = ref;
    }
    auto list = view.datasets();
    if (!list) return list.error();
    for (const auto& d : *list) in.dsNames[d.object] = d.name;
    return in;
}

// ---------------------------------------------------------------------------
// Pool properties (S20 §6.14)

const std::vector<PoolPropDef>& poolTable() {
    static const std::vector<PoolPropDef> t = {
        {"size", Kind::Number, false, false, 0, "", {}},
        {"capacity", Kind::Number, false, false, 0, "", {}},
        {"altroot", Kind::String, false, false, 0, "-", {}},
        {"health", Kind::String, false, false, 0, "", {}},
        {"guid", Kind::Number, false, false, 0, "", {}},
        {"version", Kind::Number, true, false, 0, "-", {}},
        {"bootfs", Kind::String, true, true, 0, "-", {}},
        {"delegation", Kind::Index, true, true, 1, "", boolNames()},
        {"autoreplace", Kind::Index, true, true, 0, "", boolNames()},
        {"cachefile", Kind::String, true, false, 0, "-", {}},
        {"failmode", Kind::Index, true, true, 0, "", {{"wait", 0}, {"continue", 1}, {"panic", 2}}},
        {"listsnapshots", Kind::Index, true, true, 0, "", boolNames()},
        {"autoexpand", Kind::Index, true, true, 0, "", boolNames()},
        {"dedupratio", Kind::Number, false, false, 0, "", {}},
        {"free", Kind::Number, false, false, 0, "", {}},
        {"allocated", Kind::Number, false, false, 0, "", {}},
        {"readonly", Kind::Index, false, false, 0, "", boolNames()},
        {"ashift", Kind::Number, true, true, 0, "", {}},
        {"comment", Kind::String, true, false, 0, "-", {}},
        {"expandsize", Kind::Number, false, false, 0, "", {}},
        {"freeing", Kind::Number, false, false, 0, "", {}},
        {"fragmentation", Kind::Number, false, false, 0, "", {}},
        {"leaked", Kind::Number, false, false, 0, "", {}},
        {"multihost", Kind::Index, true, true, 0, "", boolNames()},
        {"checkpoint", Kind::Number, false, false, 0, "", {}},
        {"load_guid", Kind::Number, false, false, 0, "", {}},
        {"autotrim", Kind::Index, true, true, 0, "", boolNames()},
        {"compatibility", Kind::String, true, false, 0, "off", {}},
        {"bcloneused", Kind::Number, false, false, 0, "", {}},
        {"bclonesaved", Kind::Number, false, false, 0, "", {}},
        {"bcloneratio", Kind::Number, false, false, 0, "", {}},
        {"dedup_table_quota", Kind::Number, true, true, UINT64_MAX, "", {}},
        {"maxblocksize", Kind::Number, false, false, 0, "", {}},
        {"maxdnodesize", Kind::Number, false, false, 0, "", {}},
    };
    return t;
}

const PoolPropDef* findPool(std::string_view name) {
    if (name == "cap") name = "capacity";
    if (name == "alloc") name = "allocated";
    if (name == "frag") name = "fragmentation";
    if (name == "expandsz") name = "expandsize";
    for (const auto& p : poolTable())
        if (p.name == name) return &p;
    return nullptr;
}

} // namespace userzfs::dsl::props
