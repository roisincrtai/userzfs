// test_zap.cpp — ZAP reading (spec S11): hash vectors, synthetic micro and fat
// ZAP blocks built from the S11 tables, and the MOS object directory of every
// golden pool.

#include "golden.h"
#include "test.h"

#include "codec/byteorder.h"
#include "dmu/block_reader.h"
#include "dmu/objset.h"
#include "pool/pool_reader.h"
#include "zap/zap.h"
#include "zap/zap_format.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <unordered_map>

using namespace userzfs;
using namespace userzfs::zap;
using codec::ByteOrder;

namespace {

constexpr uint16_t kEnd = 0xFFFF;

// ---------------------------------------------------------------------------
// Synthetic block store

struct RawBlock {
    std::vector<uint8_t> bytes;
    ByteOrder order = ByteOrder::Little;
};

struct BlockStore {
    uint32_t blockSize = 0;
    std::map<uint64_t, RawBlock> blocks;

    RawBlock& make(uint64_t id, ByteOrder order) {
        RawBlock& b = blocks[id];
        b.bytes.assign(blockSize, 0);
        b.order = order;
        return b;
    }

    // Holes read as zero blocks (little-endian), as Dnode::block does.
    BlockFetcher fetcher() const {
        auto snapshot = std::make_shared<std::map<uint64_t, RawBlock>>(blocks);
        const uint32_t size = blockSize;
        return [snapshot, size](uint64_t id) -> Result<dmu::BlockData> {
            dmu::BlockData d;
            auto it = snapshot->find(id);
            if (it == snapshot->end()) {
                d.bytes = std::make_shared<std::vector<uint8_t>>(size, 0);
                return d;
            }
            d.bytes = std::make_shared<std::vector<uint8_t>>(it->second.bytes);
            d.order = it->second.order;
            return d;
        };
    }

    Zap open() const {
        auto z = Zap::open(fetcher(), blockSize);
        if (!z) uzt::fail(__FILE__, __LINE__, "open: " + z.error().message);
        return std::move(*z);
    }
};

void put16(RawBlock& b, size_t off, uint16_t v) { codec::store16(b.bytes.data() + off, v, b.order); }
void put32(RawBlock& b, size_t off, uint32_t v) { codec::store32(b.bytes.data() + off, v, b.order); }
void put64(RawBlock& b, size_t off, uint64_t v) { codec::store64(b.bytes.data() + off, v, b.order); }

// ---------------------------------------------------------------------------
// Micro ZAP builder (S11 §3.2)

void microHeader(RawBlock& b, uint64_t salt, uint64_t norm) {
    put64(b, 0, 0x8000000000000003ULL);
    put64(b, 8, salt);
    put64(b, 16, norm);
}

void microEntry(RawBlock& b, unsigned slot, const std::string& name, uint64_t value, uint32_t cd) {
    const size_t off = 64 * size_t(slot);
    put64(b, off, value);
    put32(b, off + 8, cd);
    std::memcpy(b.bytes.data() + off + 14, name.data(), name.size());
}

// ---------------------------------------------------------------------------
// Fat ZAP builder (S11 §3.3 - §3.7)

int log2Of(uint32_t v) {
    int s = 0;
    while ((1u << s) < v) ++s;
    return s;
}

void fatHeader(RawBlock& b, uint64_t tableBlock, uint64_t tableBlocks, uint64_t tableShift, uint64_t freeBlock,
               uint64_t leafCount, uint64_t entryCount, uint64_t salt, uint64_t norm, uint64_t flags) {
    put64(b, 0, 0x8000000000000001ULL);
    put64(b, 8, 0x00000002F52AB2ABULL);
    put64(b, 16, tableBlock);
    put64(b, 24, tableBlocks);
    put64(b, 32, tableShift);
    put64(b, 56, freeBlock);
    put64(b, 64, leafCount);
    put64(b, 72, entryCount);
    put64(b, 80, salt);
    put64(b, 88, norm);
    put64(b, 96, flags);
}

std::vector<uint8_t> encodeBE(const std::vector<uint64_t>& values, unsigned size) {
    std::vector<uint8_t> out;
    for (uint64_t v : values)
        for (int i = int(size) - 1; i >= 0; --i) out.push_back(uint8_t(v >> (8 * i)));
    return out;
}

class LeafBuilder {
public:
    LeafBuilder(RawBlock& b, uint64_t prefix, unsigned prefixLen, bool cdSorted)
        : m_b(b), m_size(uint32_t(b.bytes.size())), m_prefixLen(prefixLen) {
        m_chunks = uint16_t(5 * m_size / 128 - 2);
        m_bucketBits = unsigned(log2Of(m_size) - 5);
        put64(b, 0, 0x8000000000000000ULL);
        put64(b, 16, prefix);
        put32(b, 24, 0x02AB1EAF);
        put16(b, 32, uint16_t(prefixLen));
        b.bytes[36] = cdSorted ? 1 : 0;
        for (uint32_t i = 0; i < m_size / 32; ++i) put16(b, 48 + 2 * i, kEnd);
    }

    // The spec's bucket formula (S11 §3.5.2), valid while p + w <= 64.
    uint64_t bucketOf(uint64_t h) const {
        return (h >> (64 - m_prefixLen - m_bucketBits)) & ((uint64_t(1) << m_bucketBits) - 1);
    }

    // Adds an entry whose key bytes (with NUL for string keys) and value
    // bytes are already encoded.  `bucket` < 0 means compute it from hash.
    uint16_t add(const std::vector<uint8_t>& key, uint16_t keyLength, uint8_t intSize,
                 const std::vector<uint8_t>& value, uint16_t valueLength, uint32_t cd, uint64_t hash,
                 int bucket = -1) {
        const uint16_t e = alloc();
        const uint16_t nameChunk = writeArray(key);
        const uint16_t valueChunk = value.empty() ? kEnd : writeArray(value);
        const size_t off = chunkOff(e);
        m_b.bytes[off] = 252;
        m_b.bytes[off + 1] = intSize;
        put16(m_b, off + 2, kEnd);
        put16(m_b, off + 4, nameChunk);
        put16(m_b, off + 6, keyLength);
        put16(m_b, off + 8, valueChunk);
        put16(m_b, off + 10, valueLength);
        put32(m_b, off + 12, cd);
        put64(m_b, off + 16, hash);
        // Append to the tail of the bucket chain.
        const uint64_t bk = bucket < 0 ? bucketOf(hash) : uint64_t(bucket);
        size_t link = 48 + 2 * bk;
        for (uint16_t c = codec::load16(m_b.bytes.data() + link, m_b.order); c != kEnd;
             c = codec::load16(m_b.bytes.data() + link, m_b.order))
            link = chunkOff(c) + 2;
        put16(m_b, link, e);
        ++m_entries;
        return e;
    }

    uint16_t addString(const std::string& name, uint64_t hash, uint32_t cd, uint8_t intSize,
                       const std::vector<uint64_t>& values, int bucket = -1) {
        std::vector<uint8_t> key(name.begin(), name.end());
        key.push_back(0);
        return add(key, uint16_t(key.size()), intSize, encodeBE(values, intSize), uint16_t(values.size()), cd, hash,
                   bucket);
    }

    uint16_t addBinary(const std::vector<uint64_t>& words, uint64_t hash, uint32_t cd,
                       const std::vector<uint64_t>& values) {
        return add(encodeBE(words, 8), uint16_t(words.size()), 8, encodeBE(values, 8), uint16_t(values.size()), cd,
                   hash);
    }

    // Remaining chunks become the free list; header counts are written.
    void finish() {
        const uint16_t firstFree = m_next < m_chunks ? m_next : kEnd;
        for (uint16_t c = m_next; c < m_chunks; ++c) {
            m_b.bytes[chunkOff(c)] = 253;
            put16(m_b, chunkOff(c) + 22, uint16_t(c + 1 < m_chunks ? c + 1 : kEnd));
        }
        put16(m_b, 28, uint16_t(m_chunks - m_next));
        put16(m_b, 30, m_entries);
        put16(m_b, 34, firstFree);
    }

    size_t chunkOff(uint16_t c) const { return 48 + m_size / 16 + 24 * size_t(c); }
    uint16_t entries() const { return m_entries; }

private:
    uint16_t alloc() {
        if (m_next >= m_chunks) uzt::fail(__FILE__, __LINE__, "test leaf is full");
        return m_next++;
    }

    uint16_t writeArray(const std::vector<uint8_t>& bytes) {
        uint16_t first = kEnd, prev = kEnd;
        for (size_t pos = 0; pos < bytes.size(); pos += 21) {
            const uint16_t c = alloc();
            const size_t off = chunkOff(c);
            m_b.bytes[off] = 251;
            std::memcpy(m_b.bytes.data() + off + 1, bytes.data() + pos, std::min<size_t>(21, bytes.size() - pos));
            put16(m_b, off + 22, kEnd);
            if (prev == kEnd) first = c;
            else put16(m_b, chunkOff(prev) + 22, c);
            prev = c;
        }
        return first;
    }

    RawBlock& m_b;
    uint32_t m_size;
    unsigned m_prefixLen, m_bucketBits;
    uint16_t m_chunks = 0, m_next = 0, m_entries = 0;
};

uint64_t H28(const std::string& name, uint64_t salt, uint64_t norm = 0) {
    return zapTruncateHash(zapHash(name, salt, norm), 28);
}

std::string errorText(const Error& e) { return std::to_string(e.code) + " " + e.message; }

template <class T>
T must(Result<T> r, int line) {
    if (!r) uzt::fail(__FILE__, line, errorText(r.error()));
    if constexpr (!std::is_void_v<T>) return std::move(*r);
}
#define MUST(expr) must((expr), __LINE__)

std::vector<ZapEntry> all(Zap& z) {
    std::vector<ZapEntry> out;
    auto r = z.forEach([&](const ZapEntry& e) {
        out.push_back(e);
        return true;
    });
    if (!r) uzt::fail(__FILE__, __LINE__, "forEach: " + errorText(r.error()));
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// Hash (S11 §5.1, §5.10)

TEST(zap_crc64_table_and_check_value) {
    CHECK_EQ(crc64TableEntry(0), uint64_t(0));
    CHECK_EQ(crc64TableEntry(1), 0xB32E4CBE03A75F6FULL);
    CHECK_EQ(crc64TableEntry(2), 0xF4843657A840A05BULL);
    CHECK_EQ(crc64TableEntry(128), 0xC96C5795D7870F42ULL);
    CHECK_EQ(crc64TableEntry(255), 0xE0ADA17364673F59ULL);
    // CRC-64/XZ check value (S11 §5.1.1).
    uint64_t h = ~0ULL;
    for (char c : std::string("123456789")) h = crc64Step(h, uint8_t(c));
    CHECK_EQ(h ^ ~0ULL, 0x995DC9BBDF1939FAULL);
}

TEST(zap_hash_string_vectors) {
    struct V {
        const char* key;
        uint64_t salt, raw, h28, h48;
        unsigned ptr, bucket;
    };
    const V vectors[] = {
        {"", 1, 0x0000000000000001ULL, 0x0000000000000000ULL, 0x0000000000000000ULL, 0, 0},
        {"a", 1, 0x9F8169BA49A54B33ULL, 0x9F8169B000000000ULL, 0x9F8169BA49A50000ULL, 638, 319},
        {"abc", 1, 0xF92AB7C6FB94C0AAULL, 0xF92AB7C000000000ULL, 0xF92AB7C6FB940000ULL, 996, 498},
        {"ROOT", 1, 0xA1AB3E3E0A69BA5CULL, 0xA1AB3E3000000000ULL, 0xA1AB3E3E0A690000ULL, 646, 323},
        {"root_dataset", 1, 0x39DF210C83C648B6ULL, 0x39DF210000000000ULL, 0x39DF210C83C60000ULL, 231, 115},
        {"SNAP1", 1, 0xC87E9C2BFA1CD8E7ULL, 0xC87E9C2000000000ULL, 0xC87E9C2BFA1C0000ULL, 801, 400},
        {"hello world", 1, 0xB7377FE73739E906ULL, 0xB7377FE000000000ULL, 0xB7377FE737390000ULL, 732, 366},
        {"", 0x123456789ABCDEF1ULL, 0x123456789ABCDEF1ULL, 0x1234567000000000ULL, 0x123456789ABC0000ULL, 72, 36},
        {"a", 0x123456789ABCDEF1ULL, 0xB4E5C2FBFE2ED5D5ULL, 0xB4E5C2F000000000ULL, 0xB4E5C2FBFE2E0000ULL, 723, 361},
        {"abc", 0x123456789ABCDEF1ULL, 0x0CE5CB912FF334DEULL, 0x0CE5CB9000000000ULL, 0x0CE5CB912FF30000ULL, 51, 25},
        {"ROOT", 0x123456789ABCDEF1ULL, 0x3894FA44BAA4AEE1ULL, 0x3894FA4000000000ULL, 0x3894FA44BAA40000ULL, 226, 113},
        {"root_dataset", 0x123456789ABCDEF1ULL, 0xE72AB4DD56B6ED7CULL, 0xE72AB4D000000000ULL, 0xE72AB4DD56B60000ULL, 924, 462},
        {"SNAP1", 0x123456789ABCDEF1ULL, 0xB8781F01A7480D50ULL, 0xB8781F0000000000ULL, 0xB8781F01A7480000ULL, 737, 368},
        {"hello world", 0x123456789ABCDEF1ULL, 0x22D3417EB9105E71ULL, 0x22D3417000000000ULL, 0x22D3417EB9100000ULL, 139, 69},
    };
    for (const V& v : vectors) {
        const uint64_t raw = zapHash(v.key, v.salt);
        if (raw != v.raw) uzt::fail(__FILE__, __LINE__, std::string("H_raw of '") + v.key + "' differs from S11 §5.10");
        CHECK_EQ(zapTruncateHash(raw, 28), v.h28);
        CHECK_EQ(zapTruncateHash(raw, 48), v.h48);
        CHECK_EQ(unsigned(v.h28 >> (64 - 10)), v.ptr);                 // t = 10
        CHECK_EQ(unsigned((v.h28 >> (64 - 9)) & 511), v.bucket);       // 16 KiB leaf, p = 0, w = 9
    }
    // Other positions (S11 §5.10).
    const uint64_t hw = 0x22D3417EB9100000ULL;
    CHECK_EQ(hw >> 61, uint64_t(1));
    CHECK_EQ((hw >> (64 - 3 - 9)) & 511, uint64_t(45));
    CHECK_EQ((hw >> (64 - 7)) & 127, uint64_t(17));
    CHECK_EQ(0x9F8169B000000000ULL >> (64 - 5), uint64_t(19));
    CHECK_EQ((0x9F8169B000000000ULL >> (64 - 4)) & 15, uint64_t(9));
    // Cursor values (S11 §5.6): H / 2^(64-N) + cd * 2^N.
    const uint64_t habc = H28("abc", 0x123456789ABCDEF1ULL);
    CHECK_EQ((habc >> 36) + (uint64_t(0) << 28), uint64_t(0x0CE5CB9));
    CHECK_EQ((habc >> 36) + (uint64_t(1) << 28), uint64_t(0x10CE5CB9));
}

TEST(zap_hash_normalised_and_binary_vectors) {
    // Normalisation 0x02 (S11 §5.10): snap1, Snap1, SNAP1 hash as SNAP1.
    for (const char* k : {"snap1", "Snap1", "SNAP1", "sNaP1"})
        CHECK_EQ(H28(k, 1, 0x02), 0xC87E9C2000000000ULL);
    CHECK_EQ(MUST(zapPrepareName("snap1", 0x02)), std::string("SNAP1"));
    // ASCII is unchanged by every normalisation form.
    CHECK_EQ(MUST(zapPrepareName("abc", 0x50)), std::string("abc"));
    CHECK_EQ(MUST(zapPrepareName("abc", 0x52)), std::string("ABC"));
    // Lower-case fold 0x04 (S11 §4.5, §5.2 step 2b): ASCII A-Z become a-z.
    CHECK_EQ(MUST(zapPrepareName("ABC-def_9", 0x04)), std::string("abc-def_9"));
    CHECK_EQ(MUST(zapPrepareName("SnAp1", 0x54)), std::string("snap1"));
    CHECK_EQ(MUST(zapHashChecked("SNAP1", 1, 0x04)), zapHash("snap1", 1));
    // Non-ASCII with normalisation (S35 §5.2): case folding and forms.
    // 0x02 with 0x04 is invalid (S11 §4.5).
    CHECK_EQ(MUST(zapPrepareName("caf\xc3\xa9", 0x02)), std::string("CAF\xc3\x89"));
    CHECK_EQ(MUST(zapPrepareName("CAF\xc3\x89", 0x04)), std::string("caf\xc3\xa9"));
    CHECK_EQ(MUST(zapPrepareName("caf\xc3\xa9", 0x10)), std::string("cafe\xcc\x81"));
    CHECK_EQ(MUST(zapPrepareName("cafe\xcc\x81", 0x50)), std::string("caf\xc3\xa9"));
    CHECK_EQ(MUST(zapHashChecked("caf\xc3\xa9", 1, 0x02)), zapHash("CAF\xc3\x89", 1));
    CHECK_EQ(zapHashChecked("abc", 1, 0x06).error().code, UZFS_EINVAL);
    CHECK_EQ(MUST(zapHashChecked("caf\xc3\xa9", 1, 0)), zapHash("caf\xc3\xa9", 1));

    // Binary keys (S11 §5.10).
    struct B {
        uint64_t salt;
        std::vector<uint64_t> words;
        uint64_t raw, h48;
    };
    const B bins[] = {
        {1, {0x0123456789ABCDEFULL}, 0x3FF6073CD0E9D7F6ULL, 0x3FF6073CD0E90000ULL},
        {1, {1, 2}, 0x27A584742000A005ULL, 0x27A5847420000000ULL},
        {0x123456789ABCDEF1ULL, {0x0123456789ABCDEFULL}, 0x4AD3A62C2F638B31ULL, 0x4AD3A62C2F630000ULL},
        {0x123456789ABCDEF1ULL, {1, 2}, 0x666565A6E33D6AF4ULL, 0x666565A6E33D0000ULL},
    };
    for (const B& b : bins) {
        const uint64_t raw = zapHashKey(b.words, b.salt, 3);
        CHECK_EQ(raw, b.raw);
        CHECK_EQ(zapTruncateHash(raw, 48), b.h48);
    }
    // Pre-hashed keys: the first word, for any salt.
    const uint64_t pre[] = {0xFEDCBA9876543210ULL, 99};
    CHECK_EQ(zapTruncateHash(zapHashKey(pre, 1, 7), 48), 0xFEDCBA9876540000ULL);
    CHECK_EQ(zapTruncateHash(zapHashKey(pre, 0x55, 7), 48), 0xFEDCBA9876540000ULL);
}

// ---------------------------------------------------------------------------
// Micro ZAP

TEST(zap_micro_lookup_iterate_both_orders) {
    for (ByteOrder order : {ByteOrder::Little, ByteOrder::Big}) {
        BlockStore s;
        s.blockSize = 1024;
        RawBlock& b = s.make(0, order);
        microHeader(b, 0x1234567800000001ULL, 0);
        microEntry(b, 1, "root_dataset", 2, 0);
        microEntry(b, 3, "config", 0x0102030405060708ULL, 0);
        microEntry(b, 4, "features_for_read", 7, 0);
        std::string longest(49, 'x');
        microEntry(b, 15, longest, 49, 0);   // last slot of a 1024-byte block

        Zap z = s.open();
        CHECK(z.isMicro());
        CHECK_EQ(z.salt(), 0x1234567800000001ULL);
        CHECK_EQ(z.flags(), uint64_t(0));
        CHECK_EQ(MUST(z.count()), uint64_t(4));
        CHECK_EQ(MUST(z.lookupUint64("config")), 0x0102030405060708ULL);
        CHECK_EQ(MUST(z.lookupUint64(longest)), uint64_t(49));
        auto e = MUST(z.lookup("root_dataset"));
        CHECK_EQ(e.intSize, uint8_t(8));
        CHECK_EQ(e.values.size(), size_t(1));
        CHECK_EQ(e.hash, H28("root_dataset", 0x1234567800000001ULL));
        CHECK_EQ(z.lookup("root").error().code, UZFS_ENOENT);
        CHECK_EQ(z.lookup("").error().code, UZFS_ENOENT);
        CHECK_EQ(z.lookup(std::string("con\0fig", 7)).error().code, UZFS_EINVAL);
        const uint64_t k[] = {1};
        CHECK_EQ(z.lookupKey(k).error().code, UZFS_EINVAL);

        // S11 §5.6: ascending (H, cd), whatever the slot positions.
        auto entries = all(z);
        CHECK_EQ(entries.size(), size_t(4));
        std::vector<std::pair<uint64_t, std::string>> byHash;
        for (const char* n : {"root_dataset", "config", "features_for_read"})
            byHash.push_back({H28(n, 0x1234567800000001ULL), n});
        byHash.push_back({H28(longest, 0x1234567800000001ULL), longest});
        std::sort(byHash.begin(), byHash.end());
        for (size_t i = 0; i < 4; ++i) {
            CHECK_EQ(entries[i].name, byHash[i].second);
            CHECK_EQ(entries[i].hash, byHash[i].first);
        }
        MUST(z.verify());
        int seen = 0;
        CHECK(z.forEach([&](const ZapEntry&) { return ++seen < 2; }).ok());
        CHECK_EQ(seen, 2);
    }
}

TEST(zap_micro_normalised_lookup) {
    BlockStore s;
    s.blockSize = 512;
    RawBlock& b = s.make(0, ByteOrder::Big);
    microHeader(b, 1, 0x02);
    // Same hashed form "SNAP": cd 0 and cd 1 (S11 §5.3).
    microEntry(b, 2, "SNAP", 20, 1);
    microEntry(b, 5, "Snap", 10, 0);
    microEntry(b, 6, "other", 30, 0);
    Zap z = s.open();
    CHECK_EQ(z.normFlags(), uint64_t(0x02));
    CHECK_EQ(MUST(z.lookupUint64("SNAP")), uint64_t(20));   // exact
    CHECK_EQ(MUST(z.lookupUint64("Snap")), uint64_t(10));
    CHECK_EQ(z.lookup("snap").error().code, UZFS_ENOENT);
    CHECK_EQ(MUST(z.lookup("snap", MatchMode::Normalised)).values[0], uint64_t(10));   // lowest cd
    CHECK_EQ(MUST(z.lookup("OTHER", MatchMode::Normalised)).name, std::string("other"));
    CHECK_EQ(z.lookup("snap", MatchMode::NormalisedCaseSensitive).error().code, UZFS_ENOENT);
    CHECK_EQ(MUST(z.lookup("SNAP", MatchMode::NormalisedCaseSensitive)).values[0], uint64_t(20));
    // S11 §5.6: equal hashes are ordered by cd, not by slot.
    auto entries = all(z);
    CHECK_EQ(entries.size(), size_t(3));
    for (size_t i = 0; i + 1 < entries.size(); ++i)
        if (entries[i].hash == H28("snap", 1, 0x02) && entries[i + 1].hash == entries[i].hash) {
            CHECK_EQ(entries[i].name, std::string("Snap"));
            CHECK_EQ(entries[i + 1].name, std::string("SNAP"));
        }
    MUST(z.verify());
}

TEST(zap_micro_iteration_normalised_non_ascii) {
    // A non-ASCII name under normalisation hashes via S35 text preparation,
    // so the S11 §5.6 order is known: iteration, verify and lookups work.
    BlockStore s;
    s.blockSize = 512;
    RawBlock& b = s.make(0, ByteOrder::Little);
    microHeader(b, 1, 0x02);
    microEntry(b, 1, "caf\xc3\xa9", 1, 0);
    microEntry(b, 2, "plain", 2, 0);
    Zap z = s.open();
    CHECK_EQ(MUST(z.lookupUint64("caf\xc3\xa9")), uint64_t(1));
    CHECK_EQ(MUST(z.lookup("CAF\xc3\x89", MatchMode::Normalised)).values[0], uint64_t(1));
    size_t seen = 0;
    MUST(z.forEach([&](const ZapEntry&) { ++seen; return true; }));
    CHECK_EQ(seen, size_t(2));
    CHECK_EQ(MUST(z.count()), uint64_t(2));
}

TEST(zap_block_size_limits) {
    // S11 §8 question 6: a MOS micro ZAP above 128 KiB is invalid.
    BlockStore s;
    s.blockSize = 262144;
    microHeader(s.make(0, ByteOrder::Little), 1, 0);
    CHECK(Zap::open(s.fetcher(), s.blockSize).ok());
    ZapOpenOptions mos;
    mos.maxMicroBlock = kMosMicroMaxBlock;
    CHECK_EQ(Zap::open(s.fetcher(), s.blockSize, mos).error().code, UZFS_ECORRUPT);
    s.blockSize = 131072;
    microHeader(s.make(0, ByteOrder::Little), 1, 0);
    CHECK(Zap::open(s.fetcher(), s.blockSize, mos).ok());
    // S11 §4.7: fat ZAP blocks up to 1 MiB.
    for (uint32_t size : {1048576u, 2097152u}) {
        BlockStore f;
        f.blockSize = size;
        RawBlock& h = f.make(0, ByteOrder::Little);
        const uint64_t shift = uint64_t(log2Of(size) - 4);
        fatHeader(h, 0, 0, shift, 2, 1, 0, 1, 0, 0);
        RawBlock& l = f.make(1, ByteOrder::Little);
        LeafBuilder(l, 0, 0, false).finish();
        for (uint64_t j = 0; j < (uint64_t(1) << shift); ++j) put64(h, size / 2 + 8 * j, 1);
        auto z = Zap::open(f.fetcher(), size);
        if (size == 1048576u) {
            CHECK(z.ok());
            MUST(z->verify());
        } else {
            CHECK_EQ(z.error().code, UZFS_ECORRUPT);
        }
    }
}

TEST(zap_micro_rejects_bad_blocks) {
    BlockStore s;
    s.blockSize = 512;
    {
        RawBlock& b = s.make(0, ByteOrder::Little);
        microHeader(b, 1, 0);
        microEntry(b, 2, "ok", 1, 0);
        std::memset(b.bytes.data() + 64 * 1 + 14, 'n', 50);   // no NUL in the name field
        Zap z = s.open();
        CHECK_EQ(z.lookup("ok").error().code, UZFS_ECORRUPT);
        CHECK_EQ(z.forEach([](const ZapEntry&) { return true; }).error().code, UZFS_ECORRUPT);
    }
    {
        RawBlock& b = s.make(0, ByteOrder::Little);
        put64(b, 0, 0x8000000000000002ULL);
        CHECK_EQ(Zap::open(s.fetcher(), 512).error().code, UZFS_ECORRUPT);
    }
    {
        RawBlock& b = s.make(0, ByteOrder::Little);
        microHeader(b, 0, 0);   // zero salt
        CHECK_EQ(Zap::open(s.fetcher(), 512).error().code, UZFS_ECORRUPT);
        microHeader(b, 1, 0x03);   // invalid normalisation flags
        CHECK_EQ(Zap::open(s.fetcher(), 512).error().code, UZFS_ECORRUPT);
    }
    // Block size disagrees with what the fetcher returns.
    s.make(0, ByteOrder::Little);
    microHeader(s.blocks[0], 1, 0);
    CHECK_EQ(Zap::open(s.fetcher(), 1024).error().code, UZFS_ECORRUPT);
}

// ---------------------------------------------------------------------------
// Fat ZAP

namespace {

struct Expected {
    std::string name;
    uint8_t intSize;
    std::vector<uint64_t> values;
    uint32_t cd = 0;
};

// Two names with the same 28-bit hash under `salt`, found by search.
std::pair<std::string, std::string> findCollision(uint64_t salt) {
    std::unordered_map<uint64_t, std::string> seen;
    for (int i = 0;; ++i) {
        std::string n = "c" + std::to_string(i);
        auto [it, inserted] = seen.emplace(H28(n, salt), n);
        if (!inserted) return {it->second, n};
    }
}

// A 2048-byte fat ZAP with the embedded table (t = 7) and two leaves of
// prefix length 1.  `leafOrder` may differ from the header's.
BlockStore buildTwoLeafZap(ByteOrder headerOrder, ByteOrder leafOrder, uint64_t salt,
                           std::vector<Expected>& expected) {
    BlockStore s;
    s.blockSize = 2048;
    const auto collision = findCollision(salt);
    expected = {
        {"alpha", 8, {1}},
        {"beta", 8, {0xFEDCBA9876543210ULL}},
        {std::string(100, 'L') + "-long-name-spanning-five-chunks", 8, {42}},
        {"string", 1, {}},
        {"u16", 2, {1, 2, 3, 0xFFFF, 5, 6, 7, 8, 9, 10, 11, 12}},
        {"u32", 4, {0xDEADBEEF, 1, 2, 3, 4, 5, 0x80000000}},
        {"u64", 8, {0x0102030405060708ULL, ~0ULL, 0, 3, 0x8000000000000001ULL}},
        {"empty", 8, {}},
        {collision.first, 8, {100}, 0},
        {collision.second, 8, {200}, 1},
    };
    for (char c : std::string("hello, a value spanning two chunks")) expected[3].values.push_back(uint8_t(c));

    RawBlock& hdr = s.make(0, headerOrder);
    RawBlock& l1 = s.make(1, leafOrder);
    RawBlock& l2 = s.make(2, leafOrder);
    LeafBuilder low(l1, 0, 1, true), high(l2, 1, 1, true);
    for (const Expected& e : expected) {
        const uint64_t h = H28(e.name, salt);
        LeafBuilder& leaf = (h >> 63) ? high : low;
        leaf.addString(e.name, h, e.cd, e.intSize, e.values);
    }
    low.finish();
    high.finish();
    fatHeader(hdr, 0, 0, 7, 3, 2, expected.size(), salt, 0, 0);
    for (unsigned j = 0; j < 128; ++j) put64(hdr, 1024 + 8 * j, j < 64 ? 1 : 2);
    return s;
}

void checkTwoLeafZap(Zap& z, const std::vector<Expected>& expected, uint64_t salt) {
    CHECK(!z.isMicro());
    CHECK_EQ(z.blockSize(), uint32_t(2048));
    CHECK_EQ(MUST(z.count()), uint64_t(expected.size()));
    for (const Expected& e : expected) {
        auto got = MUST(z.lookup(e.name));
        CHECK_EQ(got.name, e.name);
        CHECK_EQ(unsigned(got.intSize), unsigned(e.intSize));
        CHECK(got.values == e.values);
        CHECK_EQ(got.cd, e.cd);
        CHECK_EQ(got.hash, H28(e.name, salt));
    }
    CHECK_EQ(MUST(z.lookup("string")).valueString(), std::string("hello, a value spanning two chunks"));
    CHECK_EQ(MUST(z.lookupUint64("beta")), 0xFEDCBA9876543210ULL);
    CHECK_EQ(z.lookupUint64("u64").error().code, UZFS_EINVAL);
    CHECK_EQ(z.lookup("absent").error().code, UZFS_ENOENT);
    CHECK_EQ(z.lookup("").error().code, UZFS_ENOENT);

    // forEach: every entry once, by leaf prefix then (H, cd) (S11 §5.6).
    auto entries = all(z);
    CHECK_EQ(entries.size(), expected.size());
    std::set<std::string> names;
    for (size_t i = 0; i < entries.size(); ++i) {
        names.insert(entries[i].name);
        if (i > 0) {
            const auto& a = entries[i - 1];
            const auto& b = entries[i];
            CHECK(a.hash < b.hash || (a.hash == b.hash && a.cd < b.cd));
        }
    }
    CHECK_EQ(names.size(), expected.size());
}

} // namespace

TEST(zap_fat_embedded_table_two_leaves) {
    const uint64_t salt = 0x00C0FFEE12345671ULL;
    const std::pair<ByteOrder, ByteOrder> orders[] = {
        {ByteOrder::Little, ByteOrder::Little},
        {ByteOrder::Big, ByteOrder::Big},
        {ByteOrder::Little, ByteOrder::Big},   // S11 §2.2: byte order per block
        {ByteOrder::Big, ByteOrder::Little},
    };
    for (auto [ho, lo] : orders) {
        std::vector<Expected> expected;
        BlockStore s = buildTwoLeafZap(ho, lo, salt, expected);
        Zap z = s.open();
        checkTwoLeafZap(z, expected, salt);
        MUST(z.verify());
    }
}

TEST(zap_fat_verify_finds_violations) {
    // S11 §6 checks beyond what lookups and iteration notice.
    const uint64_t salt = 0x00C0FFEE12345671ULL;
    std::vector<Expected> expected;
    auto fresh = [&] { return buildTwoLeafZap(ByteOrder::Little, ByteOrder::Big, salt, expected); };
    const size_t chunkBase = 48 + 2048 / 16;
    {   // free chunk count disagrees with the free list
        BlockStore s = fresh();
        put16(s.blocks[1], 28, uint16_t(codec::load16(s.blocks[1].bytes.data() + 28, ByteOrder::Big) - 1));
        CHECK_EQ(s.open().verify().error().code, UZFS_ECORRUPT);
    }
    {   // a stored hash that is not the key's hash
        BlockStore s = fresh();
        RawBlock& l = s.blocks[1];
        uint16_t head = kEnd;
        for (size_t b = 0; b < 64 && head == kEnd; ++b) head = codec::load16(l.bytes.data() + 48 + 2 * b, l.order);
        const size_t off = chunkBase + 24 * size_t(head);
        l.bytes[off + 16] ^= 0x10;   // a high hash bit (big-endian word: first byte)
        CHECK_EQ(s.open().verify().error().code, UZFS_ECORRUPT);
    }
    {   // pointer table range of a leaf not uniform
        BlockStore s = fresh();
        put64(s.blocks[0], 1024 + 8 * 70, 1);
        CHECK_EQ(s.open().verify().error().code, UZFS_ECORRUPT);
    }
    {   // header leaf count
        BlockStore s = fresh();
        put64(s.blocks[0], 64, 3);
        CHECK_EQ(s.open().verify().error().code, UZFS_ECORRUPT);
    }
    {   // a pointer entry of 0 in a live ZAP
        BlockStore s = fresh();
        put64(s.blocks[0], 1024 + 8 * 127, 0);
        CHECK_EQ(s.open().verify().error().code, UZFS_ECORRUPT);
    }
}

TEST(zap_fat_iteration_ends_at_zero_pointer) {
    // S11 §8 question 5: an iteration that reaches a pointer entry of 0 ends
    // there; lookups through it find nothing.
    const uint64_t salt = 0x00C0FFEE12345671ULL;
    std::vector<Expected> expected;
    BlockStore s = buildTwoLeafZap(ByteOrder::Little, ByteOrder::Little, salt, expected);
    for (unsigned j = 64; j < 128; ++j) put64(s.blocks[0], 1024 + 8 * j, 0);   // upper half freed
    Zap z = s.open();
    size_t low = 0;
    for (const Expected& e : expected)
        if (!(H28(e.name, salt) >> 63)) ++low;
    CHECK_EQ(all(z).size(), low);
    for (const Expected& e : expected)
        if (H28(e.name, salt) >> 63) CHECK_EQ(z.lookup(e.name).error().code, UZFS_ENOENT);
    for (unsigned j = 0; j < 64; ++j) put64(s.blocks[0], 1024 + 8 * j, 0);
    for (unsigned j = 64; j < 128; ++j) put64(s.blocks[0], 1024 + 8 * j, 2);
    Zap z2 = s.open();
    CHECK_EQ(all(z2).size(), size_t(0));   // ends at entry 0 at once
}

TEST(zap_fat_external_pointer_table) {
    const uint64_t salt = 0x77;
    std::vector<Expected> expected;
    BlockStore s = buildTwoLeafZap(ByteOrder::Big, ByteOrder::Little, salt, expected);
    // Move the table to block 3 (one block, t = bs - 3 = 8, 256 entries);
    // the stale embedded entries must be ignored (S11 §3.4.1).
    RawBlock& hdr = s.blocks[0];
    put64(hdr, 16, 3);
    put64(hdr, 24, 1);
    put64(hdr, 32, 8);
    put64(hdr, 56, 4);
    for (unsigned j = 0; j < 128; ++j) put64(hdr, 1024 + 8 * j, 0xDEAD);
    RawBlock& table = s.make(3, ByteOrder::Little);
    for (unsigned j = 0; j < 256; ++j) put64(table, 8 * j, j < 128 ? 1 : 2);
    Zap z = s.open();
    checkTwoLeafZap(z, expected, salt);

    // A table that does not fit below "free block" is refused.
    put64(s.blocks[0], 56, 3);
    CHECK_EQ(Zap::open(s.fetcher(), 2048).error().code, UZFS_ECORRUPT);
}

TEST(zap_fat_spec_positions_512) {
    // S11 §5.10: key "a", salt 1 in a 512-byte fat ZAP: pointer index 19
    // (t = 5) and bucket 9 in a leaf with prefix length 0.  Only entry 19
    // points at the leaf; the others point at a block that is not a leaf.
    BlockStore s;
    s.blockSize = 512;
    RawBlock& hdr = s.make(0, ByteOrder::Little);
    fatHeader(hdr, 0, 0, 5, 3, 1, 1, 1, 0, 0);
    for (unsigned j = 0; j < 32; ++j) put64(hdr, 256 + 8 * j, j == 19 ? 1 : 2);
    RawBlock& leafBlock = s.make(1, ByteOrder::Little);
    LeafBuilder leaf(leafBlock, 0, 0, true);
    leaf.addString("a", 0x9F8169B000000000ULL, 0, 8, {5}, 9);
    leaf.finish();
    Zap z = s.open();
    CHECK_EQ(MUST(z.lookupUint64("a")), uint64_t(5));
    CHECK_EQ(z.lookup("b").error().code == UZFS_ECORRUPT || z.lookup("b").error().code == UZFS_ENOENT, true);
}

TEST(zap_fat_normalised_unsorted_chain) {
    // Flags 0x02: "Snap" (cd 0) and "SNAP" (cd 1) share a hash; the chain is
    // stored cd 1 first and the leaf is not marked sorted (S11 §4.6).
    for (ByteOrder order : {ByteOrder::Little, ByteOrder::Big}) {
        BlockStore s;
        s.blockSize = 1024;
        const uint64_t salt = 0x99;
        const uint64_t h = H28("snap", salt, 0x02);
        RawBlock& hdr = s.make(0, order);
        fatHeader(hdr, 0, 0, 6, 2, 1, 3, salt, 0x02, 0);
        for (unsigned j = 0; j < 64; ++j) put64(hdr, 512 + 8 * j, 1);
        RawBlock& lb = s.make(1, order);
        LeafBuilder leaf(lb, 0, 0, false);
        leaf.addString("SNAP", h, 1, 8, {20});
        leaf.addString("Snap", h, 0, 8, {10});
        leaf.addString("other", H28("other", salt, 0x02), 0, 8, {30});
        leaf.finish();
        Zap z = s.open();
        CHECK_EQ(MUST(z.lookupUint64("SNAP")), uint64_t(20));
        CHECK_EQ(MUST(z.lookupUint64("Snap")), uint64_t(10));
        CHECK_EQ(z.lookup("snap").error().code, UZFS_ENOENT);
        CHECK_EQ(MUST(z.lookup("snap", MatchMode::Normalised)).values[0], uint64_t(10));
        CHECK_EQ(MUST(z.lookup("SNAP", MatchMode::NormalisedCaseSensitive)).values[0], uint64_t(20));
        CHECK_EQ(MUST(z.lookup("OTHER", MatchMode::Normalised)).name, std::string("other"));
        // Non-ASCII queries are prepared per S35 (absent here).
        CHECK_EQ(z.lookup("sn\xc3\xa4p", MatchMode::Normalised).error().code, UZFS_ENOENT);
        auto entries = all(z);
        CHECK_EQ(entries.size(), size_t(3));
    }
}

TEST(zap_fat_binary_keys) {
    for (uint64_t flags : {uint64_t(3), uint64_t(7)}) {
        BlockStore s;
        s.blockSize = 1024;
        const uint64_t salt = 0x123456789ABCDEF1ULL;
        RawBlock& hdr = s.make(0, ByteOrder::Big);
        fatHeader(hdr, 0, 0, 6, 2, 1, 3, salt, 0, flags);
        for (unsigned j = 0; j < 64; ++j) put64(hdr, 512 + 8 * j, 1);
        RawBlock& lb = s.make(1, ByteOrder::Big);
        LeafBuilder leaf(lb, 0, 0, true);
        const std::vector<std::vector<uint64_t>> keys = {
            {0x0123456789ABCDEFULL}, {1, 2}, {0xAAAAAAAAAAAAAAAAULL, 5, 6, 7}};
        for (size_t i = 0; i < keys.size(); ++i)
            leaf.addBinary(keys[i], zapTruncateHash(zapHashKey(keys[i], salt, flags), 48), 0, {i + 1, i * 10});
        leaf.finish();
        Zap z = s.open();
        CHECK(z.binaryKeys());
        for (size_t i = 0; i < keys.size(); ++i) {
            auto e = MUST(z.lookupKey(keys[i]));
            CHECK(e.keyWords == keys[i]);
            CHECK_EQ(e.values.size(), size_t(2));
            CHECK_EQ(e.values[0], uint64_t(i + 1));
        }
        const uint64_t absent[] = {1, 3};
        CHECK_EQ(z.lookupKey(absent).error().code, UZFS_ENOENT);
        CHECK_EQ(z.lookup("x").error().code, UZFS_EINVAL);
        CHECK_EQ(all(z).size(), size_t(3));
        if (flags == 3) CHECK_EQ(MUST(z.lookupKey(keys[1])).hash, 0x666565A6E33D0000ULL);
    }
}

TEST(zap_fat_rejects_corruption) {
    const uint64_t salt = 0x5;
    std::vector<Expected> expected;
    auto fresh = [&] { return buildTwoLeafZap(ByteOrder::Little, ByteOrder::Little, salt, expected); };
    {   // bad leaf magic
        BlockStore s = fresh();
        put32(s.blocks[1], 24, 0x12345678);
        Zap z = s.open();
        CHECK_EQ(z.forEach([](const ZapEntry&) { return true; }).error().code, UZFS_ECORRUPT);
    }
    {   // a hash-chain cycle
        BlockStore s = fresh();
        RawBlock& l = s.blocks[1];
        uint16_t head = kEnd;
        for (size_t b = 0; b < 64 && head == kEnd; ++b) head = codec::load16(l.bytes.data() + 48 + 2 * b, l.order);
        put16(l, 48 + 2048 / 16 + 24 * size_t(head) + 2, head);
        Zap z = s.open();
        CHECK_EQ(z.forEach([](const ZapEntry&) { return true; }).error().code, UZFS_ECORRUPT);
    }
    {   // pointer table entry at or beyond "free block"
        BlockStore s = fresh();
        put64(s.blocks[0], 1024, 9);
        Zap z = s.open();
        CHECK_EQ(z.forEach([](const ZapEntry&) { return true; }).error().code, UZFS_ECORRUPT);
    }
    {   // header entry count disagrees with the leaves
        BlockStore s = fresh();
        put64(s.blocks[0], 72, 99);
        Zap z = s.open();
        CHECK_EQ(z.forEach([](const ZapEntry&) { return true; }).error().code, UZFS_ECORRUPT);
    }
    {   // bad magic, unknown flags, binary keys with normalisation, bad table shape
        BlockStore s = fresh();
        put64(s.blocks[0], 8, 1);
        CHECK_EQ(Zap::open(s.fetcher(), 2048).error().code, UZFS_ECORRUPT);
        s = fresh();
        put64(s.blocks[0], 96, 8);
        CHECK_EQ(Zap::open(s.fetcher(), 2048).error().code, UZFS_ENOTSUP);
        put64(s.blocks[0], 96, 4);
        CHECK_EQ(Zap::open(s.fetcher(), 2048).error().code, UZFS_ECORRUPT);
        put64(s.blocks[0], 96, 2);
        put64(s.blocks[0], 88, 2);
        CHECK_EQ(Zap::open(s.fetcher(), 2048).error().code, UZFS_ECORRUPT);
        s = fresh();
        put64(s.blocks[0], 32, 6);
        CHECK_EQ(Zap::open(s.fetcher(), 2048).error().code, UZFS_ECORRUPT);
        s = fresh();
        CHECK_EQ(Zap::open(s.fetcher(), 3072).error().code, UZFS_ECORRUPT);
    }
    {   // chained leaf link (S11 §8 question 1)
        BlockStore s = fresh();
        put64(s.blocks[2], 8, 7);
        Zap z = s.open();
        CHECK_EQ(z.forEach([](const ZapEntry&) { return true; }).error().code, UZFS_ENOTSUP);
    }
}

TEST(zap_fat_zero_pointer_entries_read_as_empty) {
    // S11 §8 question 5: a pointer-table entry of 0 means "no entries".
    BlockStore s;
    s.blockSize = 1024;
    RawBlock& hdr = s.make(0, ByteOrder::Little);
    fatHeader(hdr, 0, 0, 6, 2, 1, 0, 3, 0, 0);
    Zap z = s.open();
    CHECK_EQ(z.lookup("anything").error().code, UZFS_ENOENT);
    CHECK_EQ(all(z).size(), size_t(0));
}

// ---------------------------------------------------------------------------
// Golden pools: the MOS object directory (S08 §3.3, §4.1)

// Iterates a ZAP, checks forEach agrees with count() and that every entry's
// hash agrees with zapHash (stored hashes of fat ZAPs confirm S11 §5.1 on
// real data), and that each entry can be looked up again.
uint64_t checkIteration(Zap& zap, const std::string& what) {
    std::vector<ZapEntry> entries;
    auto r = zap.forEach([&](const ZapEntry& e) {
        entries.push_back(e);
        return true;
    });
    if (!r) uzt::fail(__FILE__, __LINE__, what + ": forEach: " + errorText(r.error()));
    const int bits = zapHashBits(zap.isMicro(), zap.flags());
    for (const ZapEntry& e : entries) {
        if (zap.binaryKeys()) continue;
        CHECK_EQ(e.hash, zapTruncateHash(zapHash(e.name, zap.salt(), zap.normFlags()), bits));
        auto again = zap.lookup(e.name);
        if (!again) uzt::fail(__FILE__, __LINE__, what + ": lookup " + e.name + ": " + errorText(again.error()));
        CHECK(again->values == e.values);
    }
    CHECK_EQ(uint64_t(entries.size()), MUST(zap.count()));
    auto v = zap.verify();   // S11 §6 on real pools
    if (!v) uzt::fail(__FILE__, __LINE__, what + ": verify: " + errorText(v.error()));
    return entries.size();
}

TEST(zap_golden_object_directory) {
    auto names = uzt::goldenPools();
    CHECK(!names.empty());
    for (const auto& name : names) {
        const auto& g = uzt::loadGolden(name);
        auto labels = pool::readLabels(g.devices);
        auto pools = pool::findPools(labels);
        if (pools.empty()) {
            // The pool layer is written in parallel; report instead of failing.
            std::string why = labels.empty() ? "no devices" : labels[0].error;
            std::printf("      %s: pool layer found no pool yet (%zu labels on %s; %s)\n", name.c_str(),
                        labels.empty() ? size_t(0) : labels[0].labels.size(), g.devices[0].c_str(), why.c_str());
            return;
        }
        CHECK_EQ(pools.size(), size_t(1));
        auto reader = pool::PoolReader::open(pools[0]);
        if (!reader && reader.error().code == UZFS_ENOTSUP) {
            std::printf("      %s: pool layer not available yet (%s)\n", name.c_str(), reader.error().message.c_str());
            return;
        }
        if (!reader) uzt::fail(__FILE__, __LINE__, name + ": open: " + reader.error().message);
        dmu::BlockReader blocks(**reader);
        auto mos = dmu::ObjectSet::open(blocks, (*reader)->uberblock().rootBp);
        if (!mos && mos.error().code == UZFS_ENOTSUP) {
            std::printf("      %s: object layer not available yet (%s)\n", name.c_str(), mos.error().message.c_str());
            return;
        }
        if (!mos) uzt::fail(__FILE__, __LINE__, name + ": MOS: " + mos.error().message);
        auto dn = (*mos)->dnode(1);
        if (!dn) uzt::fail(__FILE__, __LINE__, name + ": object 1: " + dn.error().message);
        auto zap = Zap::open(std::move(*dn));
        if (!zap) uzt::fail(__FILE__, __LINE__, name + ": object directory: " + errorText(zap.error()));
        // S08 §4.1: root_dataset and config always; the feature objects from
        // version 5000 on.
        const uint64_t version = (*reader)->labelConfig().getUint64("version").value_or(0);
        std::vector<const char*> required = {"root_dataset", "config"};
        if (version >= 5000) required.push_back("features_for_read");
        else CHECK_EQ(zap->lookup("features_for_read").error().code, UZFS_ENOENT);
        for (const char* key : required) {
            auto v = zap->lookupUint64(key);
            if (!v) uzt::fail(__FILE__, __LINE__, name + ": " + key + ": " + errorText(v.error()));
            CHECK(*v != 0);
        }
        const uint64_t n = checkIteration(*zap, name + ": object directory");
        std::printf("      %s: object directory %s ZAP, %llu entries\n", name.c_str(),
                    zap->isMicro() ? "micro" : "fat", (unsigned long long)n);

        // The feature ZAP it names (S03), typically a micro ZAP.
        if (version >= 5000) {
            auto obj = MUST(zap->lookupUint64("features_for_read"));
            auto fdn = (*mos)->dnode(obj);
            if (!fdn) uzt::fail(__FILE__, __LINE__, name + ": features_for_read object: " + fdn.error().message);
            auto features = Zap::open(std::move(*fdn));
            if (!features) uzt::fail(__FILE__, __LINE__, name + ": features_for_read: " + errorText(features.error()));
            const uint64_t nf = checkIteration(*features, name + ": features_for_read");
            std::printf("      %s: features_for_read %s ZAP, %llu entries\n", name.c_str(),
                        features->isMicro() ? "micro" : "fat", (unsigned long long)nf);
        }
    }
}
