// test_zap_write.cpp — the ZAP writer (spec S11; milestone M3, see
// doc/design/m3-write.md).  Runs over an in-memory ObjectWriter double and
// reads every result back with the ZAP reader, whose S11 §6 checks
// (Zap::verify) must pass on everything written.

#include "test.h"

#include "codec/byteorder.h"
#include "write/object_writer.h"
#include "zap/zap.h"
#include "zap/zap_writer.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <unordered_map>

using namespace userzfs;
using namespace userzfs::zap;
using codec::ByteOrder;

namespace {

std::string errorText(const Error& e) { return std::to_string(e.code) + " " + e.message; }

template <class T>
T must(Result<T> r, int line) {
    if (!r) uzt::fail(__FILE__, line, errorText(r.error()));
    if constexpr (!std::is_void_v<T>) return std::move(*r);
}
#define MUST(expr) must((expr), __LINE__)

// ---------------------------------------------------------------------------
// In-memory ObjectWriter: objects with data, bonus and dnode fields.

class MemObjects : public write::ObjectWriter {
public:
    explicit MemObjects(ByteOrder order) : m_order(order) {}

    struct Object {
        dmu::DnodeInfo info;
        std::vector<uint8_t> data;
    };
    std::map<uint64_t, Object> objects;
    int recreated = 0;   // destroy calls (block-size changes)

    Result<uint64_t> createObject(uint8_t type, uint32_t blockSize, uint8_t bonusType, uint16_t bonusLength,
                                  uint8_t indirectShift) override {
        uint64_t n = 1;
        while (objects.count(n)) ++n;
        if (auto r = createObjectAt(n, type, blockSize, bonusType, bonusLength, indirectShift); !r) return r.error();
        return n;
    }
    Result<void> createObjectAt(uint64_t object, uint8_t type, uint32_t blockSize, uint8_t bonusType,
                                uint16_t bonusLength, uint8_t indirectShift) override {
        if (objects.count(object)) return makeError(UZFS_EEXIST, "object exists");
        if (blockSize == 0 || blockSize % 512 != 0) return makeError(UZFS_EINVAL, "block size");
        Object& o = objects[object];
        o.info.object = object;
        o.info.type = type;
        o.info.bonusType = bonusType;
        o.info.bonusLength = bonusLength;
        o.info.indirectShift = indirectShift;
        o.info.dataBlockSize = blockSize;
        o.info.levels = 1;
        o.info.order = m_order;
        o.info.bonus.assign(bonusLength, 0);
        return {};
    }
    Result<void> destroyObject(uint64_t object) override {
        if (!objects.erase(object)) return makeError(UZFS_ENOENT, "no object");
        ++recreated;
        return {};
    }
    Result<void> read(uint64_t object, uint64_t offset, std::span<uint8_t> out) override {
        auto o = find(object);
        if (!o) return o.error();
        // As Dnode::read: bytes past the end of the last block are an error.
        const uint64_t end = (maxBlockId(**o) + 1) * (*o)->info.dataBlockSize;
        if (offset + out.size() > end) return makeError(UZFS_EINVAL, "read past the end");
        for (size_t i = 0; i < out.size(); ++i)
            out[i] = offset + i < (*o)->data.size() ? (*o)->data[offset + i] : 0;
        return {};
    }
    Result<void> write(uint64_t object, uint64_t offset, std::span<const uint8_t> data) override {
        auto o = find(object);
        if (!o) return o.error();
        auto& d = (*o)->data;
        if (d.size() < offset + data.size()) d.resize(offset + data.size(), 0);
        std::memcpy(d.data() + offset, data.data(), data.size());
        return {};
    }
    Result<void> freeRange(uint64_t object, uint64_t offset, uint64_t length) override {
        auto o = find(object);
        if (!o) return o.error();
        auto& d = (*o)->data;
        for (uint64_t i = offset; i < offset + length && i < d.size(); ++i) d[i] = 0;
        freed += length;
        return {};
    }
    Result<std::vector<uint8_t>> bonus(uint64_t object) override {
        auto o = find(object);
        if (!o) return o.error();
        return (*o)->info.bonus;
    }
    Result<void> setBonus(uint64_t object, std::span<const uint8_t> bonus) override {
        auto o = find(object);
        if (!o) return o.error();
        if (bonus.size() != (*o)->info.bonusLength) return makeError(UZFS_EINVAL, "bonus length");
        (*o)->info.bonus.assign(bonus.begin(), bonus.end());
        return {};
    }
    Result<dmu::DnodeInfo> info(uint64_t object) override {
        auto o = find(object);
        if (!o) return o.error();
        dmu::DnodeInfo i = (*o)->info;
        i.maxBlockId = maxBlockId(**o);
        return i;
    }
    ByteOrder order() const override { return m_order; }
    // S10 §4.5; when `noSetBlockSize`, the base class's ENOTSUP is kept so
    // the writer's fallback (re-creating the object) is exercised.
    Result<void> setBlockSize(uint64_t object, uint32_t size) override {
        if (noSetBlockSize) return write::ObjectWriter::setBlockSize(object, size);
        auto o = find(object);
        if (!o) return o.error();
        if (maxBlockId(**o) != 0) return makeError(UZFS_EINVAL, "several blocks");
        (*o)->info.dataBlockSize = size;
        if ((*o)->data.size() > size) (*o)->data.resize(size);
        ++resized;
        return {};
    }
    bool noSetBlockSize = false;
    int resized = 0;

    // The ZAP reader over this object's current data.
    Zap open(uint64_t object) {
        Object& o = objects.at(object);
        auto data = std::make_shared<std::vector<uint8_t>>(o.data);
        const uint32_t B = o.info.dataBlockSize;
        const ByteOrder order = m_order;
        auto z = Zap::open(
            [data, B, order](uint64_t id) -> Result<dmu::BlockData> {
                dmu::BlockData d;
                auto bytes = std::make_shared<std::vector<uint8_t>>(B, 0);
                for (uint64_t i = 0; i < B && id * B + i < data->size(); ++i) (*bytes)[i] = (*data)[id * B + i];
                d.bytes = std::move(bytes);
                d.order = order;
                return d;
            },
            B);
        if (!z) uzt::fail(__FILE__, __LINE__, "open: " + errorText(z.error()));
        return std::move(*z);
    }
    uint64_t word(uint64_t object, uint64_t offset) { return codec::load64(objects.at(object).data.data() + offset, m_order); }

    uint64_t freed = 0;

private:
    Result<Object*> find(uint64_t object) {
        auto it = objects.find(object);
        if (it == objects.end()) return makeError(UZFS_ENOENT, "no object");
        return &it->second;
    }
    static uint64_t maxBlockId(const Object& o) {
        return o.data.empty() ? 0 : (o.data.size() - 1) / o.info.dataBlockSize;
    }
    ByteOrder m_order;
};

uint64_t H28(const std::string& name, uint64_t salt, uint64_t norm = 0) {
    return zapTruncateHash(zapHash(name, salt, norm), 28);
}

std::vector<ZapEntry> all(Zap& z) {
    std::vector<ZapEntry> out;
    MUST(z.forEach([&](const ZapEntry& e) {
        out.push_back(e);
        return true;
    }));
    return out;
}

// Reads the ZAP back: S11 §6 checks, count, the (H, cd) iteration order of
// S11 §5.6, and every expected entry by lookup.
void checkZap(MemObjects& os, uint64_t object, const std::map<std::string, std::vector<uint64_t>>& expected,
              uint8_t intSizeOfAll = 0) {
    Zap z = os.open(object);
    MUST(z.verify());
    CHECK_EQ(MUST(z.count()), uint64_t(expected.size()));
    auto entries = all(z);
    CHECK_EQ(entries.size(), expected.size());
    for (size_t i = 1; i < entries.size(); ++i) {
        const auto& a = entries[i - 1];
        const auto& b = entries[i];
        CHECK(a.hash < b.hash || (a.hash == b.hash && a.cd < b.cd));
    }
    for (const auto& [name, values] : expected) {
        auto e = z.lookup(name);
        if (!e) uzt::fail(__FILE__, __LINE__, "lookup " + name + ": " + errorText(e.error()));
        if (e->values != values) uzt::fail(__FILE__, __LINE__, "value of " + name);
        if (intSizeOfAll) CHECK_EQ(unsigned(e->intSize), unsigned(intSizeOfAll));
    }
}

} // namespace

// ---------------------------------------------------------------------------

TEST(zapw_create_empty_micro) {
    for (ByteOrder order : {ByteOrder::Little, ByteOrder::Big}) {
        MemObjects os(order);
        const uint64_t obj = MUST(ZapWriter::create(os, 1, 0));
        CHECK_EQ(os.objects.at(obj).info.dataBlockSize, uint32_t(512));   // S18: initial 512
        Zap z = os.open(obj);
        CHECK(z.isMicro());
        CHECK(z.salt() != 0);
        CHECK_EQ(z.salt() & 1, uint64_t(1));   // S11 §3.2.1
        CHECK_EQ(z.normFlags(), uint64_t(0));
        CHECK_EQ(MUST(z.count()), uint64_t(0));
        MUST(z.verify());

        // Snapshot maps use 0x02 (S11 §4.5); salts differ between ZAPs.
        const uint64_t snaps = MUST(ZapWriter::create(os, 14, 0x02));
        Zap zs = os.open(snaps);
        CHECK_EQ(zs.normFlags(), uint64_t(0x02));
        CHECK(zs.salt() != z.salt());

        CHECK_EQ(ZapWriter::create(os, 10, 0).error().code, UZFS_EINVAL);      // dnode type, not a ZAP
        CHECK_EQ(ZapWriter::create(os, 1, 0x06).error().code, UZFS_EINVAL);    // 0x02 with 0x04 (S11 §4.5)

        // createAt keeps a usable micro block size and checks the type.
        MUST(os.createObjectAt(40, 21, 16384, 0, 0, 17));
        MUST(ZapWriter::createAt(os, 40, 21, 0));
        CHECK(os.open(40).isMicro());
        CHECK_EQ(os.open(40).blockSize(), uint32_t(16384));
        CHECK_EQ(ZapWriter::createAt(os, 40, 22, 0).error().code, UZFS_EINVAL);
        MUST(os.createObjectAt(41, 24, 262144, 0, 0, 17));
        MUST(ZapWriter::createAt(os, 41, 24, 0));
        CHECK_EQ(os.open(41).blockSize(), uint32_t(512));
    }
}

TEST(zapw_many_entries_micro_growth_and_conversion) {
    for (ByteOrder order : {ByteOrder::Little, ByteOrder::Big}) {
        MemObjects os(order);
        os.noSetBlockSize = order == ByteOrder::Big;   // both block-size paths
        // A bonus buffer must survive the block-size changes.
        const uint64_t obj = MUST(os.createObject(21, 512, 44, 8, 17));
        const std::vector<uint8_t> bonus = {1, 2, 3, 4, 5, 6, 7, 8};
        MUST(os.setBonus(obj, bonus));
        MUST(ZapWriter::createAt(os, obj, 21, 0));
        ZapWriter w(os, obj);
        std::map<std::string, std::vector<uint64_t>> expected;
        const std::set<int> checkpoints = {7, 8, 100, 2046, 2047, 2048, 2600};
        for (int i = 1; i <= 2600; ++i) {
            const std::string name = "entry-" + std::to_string(i);
            MUST(w.setUint64(name, uint64_t(i) * 7 + 1));
            expected[name] = {uint64_t(i) * 7 + 1};
            if (!checkpoints.count(i)) continue;
            Zap z = os.open(obj);
            // 7 entries fill 512 bytes; growth is 512 bytes at a time up to
            // 128 KiB = 2047 entries (S11 §3.2, §5.7); the next converts to
            // a 16384-byte fat ZAP (S11 §5.7.1).
            if (i <= 2047) {
                CHECK(z.isMicro());
                CHECK_EQ(z.blockSize(), uint32_t(512 * ((i + 1 + 7) / 8)));
            } else {
                CHECK(!z.isMicro());
                CHECK_EQ(z.blockSize(), uint32_t(16384));
                CHECK_EQ(z.flags(), uint64_t(0));
            }
            checkZap(os, obj, expected, 8);
        }
        CHECK(os.noSetBlockSize ? os.recreated > 0 && os.resized == 0 : os.recreated == 0 && os.resized > 0);
        CHECK(os.objects.at(obj).info.bonus == bonus);
        CHECK_EQ(os.objects.at(obj).info.bonusType, uint8_t(44));
        CHECK_EQ(os.objects.at(obj).info.type, uint8_t(21));

        // Replacing values keeps the count.
        for (int i = 1; i <= 2600; i += 13) {
            const std::string name = "entry-" + std::to_string(i);
            MUST(w.setUint64(name, ~uint64_t(i)));
            expected[name] = {~uint64_t(i)};
        }
        checkZap(os, obj, expected, 8);
    }
}

TEST(zapw_micro_replace_remove_and_salt_kept) {
    MemObjects os(ByteOrder::Little);
    const uint64_t obj = MUST(ZapWriter::create(os, 1, 0));
    ZapWriter w(os, obj);
    const uint64_t salt = os.open(obj).salt();
    MUST(w.setUint64("root_dataset", 2));
    MUST(w.setUint64("config", 3));
    MUST(w.setArray("one-word", 8, std::vector<uint64_t>{9}));   // one 8-byte integer stays micro
    MUST(w.setUint64(std::string(49, 'n'), 49));                   // longest micro name
    MUST(w.setUint64("config", 30));
    CHECK(os.open(obj).isMicro());
    CHECK_EQ(MUST(os.open(obj).lookupUint64("config")), uint64_t(30));
    MUST(w.remove("root_dataset"));
    CHECK_EQ(w.remove("root_dataset").error().code, UZFS_ENOENT);
    CHECK_EQ(w.remove("").error().code, UZFS_ENOENT);
    std::map<std::string, std::vector<uint64_t>> expected = {
        {"config", {30}}, {"one-word", {9}}, {std::string(49, 'n'), {49}}};
    checkZap(os, obj, expected);
    // The removed slot is all zero (S11 §3.2.2) and is reused.
    const auto& d = os.objects.at(obj).data;
    CHECK(std::all_of(d.begin() + 64, d.begin() + 128, [](uint8_t b) { return b == 0; }));
    MUST(w.setUint64("again", 1));
    CHECK_EQ(std::string(reinterpret_cast<const char*>(d.data() + 64 + 14)), std::string("again"));
    // Conversion keeps the salt (S11 §5.7.1).
    MUST(w.setUint64(std::string(50, 'L'), 50));
    Zap z = os.open(obj);
    CHECK(!z.isMicro());
    CHECK_EQ(z.salt(), salt);
    expected["again"] = {1};
    expected[std::string(50, 'L')] = {50};
    checkZap(os, obj, expected);
}

TEST(zapw_hash_collisions_and_cds) {
    MemObjects os(ByteOrder::Big);
    const uint64_t obj = MUST(ZapWriter::create(os, 1, 0));
    ZapWriter w(os, obj);
    const uint64_t salt = os.open(obj).salt();
    // Two names with equal 28-bit hashes under this ZAP's salt, by search.
    std::unordered_map<uint64_t, std::string> seen;
    std::string a, b;
    for (int i = 0; a.empty(); ++i) {
        std::string n = "k" + std::to_string(i);
        auto [it, inserted] = seen.emplace(H28(n, salt), n);
        if (!inserted) a = it->second, b = n;
    }
    // S11 §5.3: the lowest cd not used by the same hash.
    MUST(w.setUint64(a, 1));
    MUST(w.setUint64(b, 2));
    CHECK_EQ(MUST(os.open(obj).lookup(a)).cd, uint32_t(0));
    CHECK_EQ(MUST(os.open(obj).lookup(b)).cd, uint32_t(1));
    MUST(w.remove(a));
    MUST(w.setUint64("other", 3));
    MUST(w.setUint64(a, 4));
    CHECK_EQ(MUST(os.open(obj).lookup(a)).cd, uint32_t(0));
    MUST(os.open(obj).verify());
    // Conversion keeps every cd (S11 §5.3, §5.7.1).
    MUST(w.setString("a-string-value", "forces the fat form"));
    Zap z = os.open(obj);
    CHECK(!z.isMicro());
    CHECK_EQ(MUST(z.lookup(a)).cd, uint32_t(0));
    CHECK_EQ(MUST(z.lookup(b)).cd, uint32_t(1));
    CHECK_EQ(MUST(z.lookup(a)).hash, MUST(z.lookup(b)).hash);
    // The same rule in a fat ZAP.
    MUST(w.remove(b));
    MUST(w.remove(a));
    MUST(w.setUint64(b, 5));
    CHECK_EQ(MUST(os.open(obj).lookup(b)).cd, uint32_t(0));
    MUST(w.setUint64(a, 6));
    CHECK_EQ(MUST(os.open(obj).lookup(a)).cd, uint32_t(1));
    std::vector<uint64_t> str;
    for (char c : std::string("forces the fat form")) str.push_back(uint8_t(c));
    str.push_back(0);
    checkZap(os, obj, {{a, {6}}, {b, {5}}, {"other", {3}}, {"a-string-value", str}});
}

TEST(zapw_normalised_names_share_a_hash) {
    // Flags 0x02: every case variant of a name has the same hash (S11 §5.2),
    // the realistic source of many entries per hash.
    MemObjects os(ByteOrder::Little);
    const uint64_t obj = MUST(ZapWriter::create(os, 14, 0x02));
    ZapWriter w(os, obj);
    const std::string base = "abcdefgh";
    auto variant = [&](unsigned bits) {
        std::string s = base;
        for (unsigned k = 0; k < 8; ++k)
            if (bits & (1u << k)) s[k] = char(s[k] - 'a' + 'A');
        return s;
    };
    std::map<std::string, std::vector<uint64_t>> expected;
    // S11 §5.7 writer rule: at most 159 entries of one hash in a micro ZAP.
    for (unsigned i = 0; i < 159; ++i) {
        MUST(w.setUint64(variant(i), i));
        expected[variant(i)] = {i};
    }
    {
        Zap z = os.open(obj);
        CHECK(z.isMicro());
        for (unsigned i = 0; i < 159; ++i) CHECK_EQ(MUST(z.lookup(variant(i))).cd, uint32_t(i));
        checkZap(os, obj, expected);
    }
    MUST(w.setUint64(variant(159), 159));
    expected[variant(159)] = {159};
    {
        Zap z = os.open(obj);
        CHECK(!z.isMicro());
        CHECK_EQ(z.normFlags(), uint64_t(0x02));
        CHECK_EQ(MUST(z.lookup(variant(159))).cd, uint32_t(159));
        // Normalised lookup finds the lowest cd (S11 §5.4).
        CHECK_EQ(MUST(z.lookup("ABCDEFGH", MatchMode::Normalised)).name, variant(0));
        checkZap(os, obj, expected);
    }
    // One 16 KiB leaf holds 212 such entries (3 chunks each of 638); the
    // next cannot be placed by any split (S11 §5.8) and nothing changes.
    for (unsigned i = 160; i < 212; ++i) {
        MUST(w.setUint64(variant(i), i));
        expected[variant(i)] = {i};
    }
    CHECK_EQ(w.setUint64(variant(212), 212).error().code, UZFS_ENOSPC);
    checkZap(os, obj, expected);
    // Removing frees chunks for the next one.
    MUST(w.remove(variant(5)));
    expected.erase(variant(5));
    MUST(w.setUint64(variant(212), 212));
    expected[variant(212)] = {212};
    CHECK_EQ(MUST(os.open(obj).lookup(variant(212))).cd, uint32_t(5));
    checkZap(os, obj, expected);
}

TEST(zapw_fat_values_names_and_limits) {
    for (ByteOrder order : {ByteOrder::Little, ByteOrder::Big}) {
        MemObjects os(order);
        const uint64_t obj = MUST(ZapWriter::create(os, 15, 0));
        ZapWriter w(os, obj);
        std::map<std::string, std::vector<uint64_t>> expected;
        auto setArr = [&](const std::string& n, uint8_t s, std::vector<uint64_t> v) {
            MUST(w.setArray(n, s, v));
            expected[n] = v;
        };
        MUST(w.setUint64("small", 1));
        expected["small"] = {1};
        MUST(w.setString("mountpoint", "/pool/a/value/longer/than/one/chunk"));
        {
            Zap z = os.open(obj);
            CHECK(!z.isMicro());
            auto e = MUST(z.lookup("mountpoint"));
            CHECK_EQ(unsigned(e.intSize), 1u);
            CHECK_EQ(e.valueString(), std::string("/pool/a/value/longer/than/one/chunk") + '\0');
        }
        std::vector<uint64_t> mp;
        for (char c : std::string("/pool/a/value/longer/than/one/chunk")) mp.push_back(uint8_t(c));
        mp.push_back(0);
        expected["mountpoint"] = mp;
        setArr("u8", 1, {0, 1, 0xFF});
        setArr("u16", 2, {0xFFFF, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12});
        setArr("u32", 4, {0xDEADBEEF, 0, 0x80000000});
        setArr("u64", 8, {~uint64_t(0), 0, 0x0102030405060708ULL});
        setArr("empty", 8, {});
        std::vector<uint64_t> big(1024);
        for (size_t i = 0; i < big.size(); ++i) big[i] = i * 0x0101010101ULL;
        setArr("largest-value", 8, big);   // 8192 bytes (S11 §3.1)
        for (size_t len : {50, 64, 100, 200, 255}) {
            std::string n(len, 'x');
            n[0] = char('A' + len % 26);
            setArr(n, 8, {len});
        }
        checkZap(os, obj, expected);
        // Replacing with a different size and type; removal.
        setArr("u8", 8, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10});
        setArr("largest-value", 2, {7});
        MUST(w.setUint64("small", 99));
        expected["small"] = {99};
        MUST(w.remove("u32"));
        expected.erase("u32");
        CHECK_EQ(w.remove("u32").error().code, UZFS_ENOENT);
        checkZap(os, obj, expected);

        // Limits (S11 §3.1).
        CHECK_EQ(w.setUint64(std::string(256, 'y'), 1).error().code, UZFS_EINVAL);
        CHECK_EQ(w.setUint64("", 1).error().code, UZFS_EINVAL);
        CHECK_EQ(w.setUint64(std::string("a\0b", 3), 1).error().code, UZFS_EINVAL);
        CHECK_EQ(w.setArray("v", 3, std::vector<uint64_t>{1}).error().code, UZFS_EINVAL);
        CHECK_EQ(w.setArray("v", 1, std::vector<uint64_t>{256}).error().code, UZFS_EINVAL);
        CHECK_EQ(w.setArray("v", 8, std::vector<uint64_t>(1025)).error().code, UZFS_EINVAL);
        CHECK_EQ(w.setArray("v", 1, std::vector<uint64_t>(8193)).error().code, UZFS_EINVAL);
        checkZap(os, obj, expected);
    }
}

TEST(zapw_leaf_splits_and_pointer_table_growth) {
    MemObjects os(ByteOrder::Little);
    const uint64_t obj = MUST(ZapWriter::create(os, 1, 0));
    ZapWriter w(os, obj);
    const uint64_t salt = os.open(obj).salt();
    std::map<std::string, std::vector<uint64_t>> expected;
    // Names whose hashes share their top 12 bits force leaves with prefix
    // length 13 and more, so the embedded table (t = 10) is replaced by
    // external tables of 1, 2, 4, ... blocks (S11 §3.4, §5.8).
    const uint64_t target = H28("anchor", salt) >> 52;
    for (int i = 0; expected.size() < 420; ++i) {
        std::string n = "s" + std::to_string(i);
        if ((H28(n, salt) >> 52) == target) expected[n] = {uint64_t(i)};
    }
    for (int i = 0; i < 1500; ++i) expected["spread-" + std::to_string(i)] = {uint64_t(i) << 20};
    MUST(w.setArray("fat-from-the-start", 4, std::vector<uint64_t>{1, 2}));   // S11 §5.7 rule 1
    for (const auto& [name, v] : expected) MUST(w.setUint64(name, v[0]));
    expected["fat-from-the-start"] = {1, 2};
    Zap z = os.open(obj);
    CHECK(!z.isMicro());
    checkZap(os, obj, expected);
    const uint64_t tableBlock = os.word(obj, 16), tableBlocks = os.word(obj, 24), shift = os.word(obj, 32);
    CHECK(tableBlocks >= 4);
    CHECK_EQ(uint64_t(1) << shift, tableBlocks * (16384 / 8));
    CHECK(tableBlock != 0);
    CHECK(os.word(obj, 64) > 10);   // leaf count

    // Remove everything: counts and checks hold all the way (S11 §6).
    int n = 0;
    for (auto it = expected.begin(); it != expected.end();) {
        MUST(w.remove(it->first));
        it = expected.erase(it);
        if (++n % 400 == 0) checkZap(os, obj, expected);
    }
    checkZap(os, obj, expected);
    CHECK_EQ(MUST(os.open(obj).count()), uint64_t(0));
    CHECK_EQ(os.open(obj).lookup("s1").error().code, UZFS_ENOENT);
    // And it can be filled again.
    MUST(w.setUint64("anchor", 1));
    checkZap(os, obj, {{"anchor", {1}}});
}

TEST(zapw_refuses_foreign_byte_order_and_corruption) {
    MemObjects os(ByteOrder::Little);
    const uint64_t obj = MUST(ZapWriter::create(os, 1, 0));
    ZapWriter w(os, obj);
    MUST(w.setUint64("x", 1));
    auto& d = os.objects.at(obj).data;
    // Block 0 in the other byte order (S11 §2.2).
    std::reverse(d.begin(), d.begin() + 8);
    CHECK_EQ(w.setUint64("y", 2).error().code, UZFS_ENOTSUP);
    std::reverse(d.begin(), d.begin() + 8);
    d[1] = 0x77;   // not a ZAP block type
    CHECK_EQ(w.setUint64("y", 2).error().code, UZFS_ECORRUPT);
    CHECK_EQ(w.remove("x").error().code, UZFS_ECORRUPT);
}
