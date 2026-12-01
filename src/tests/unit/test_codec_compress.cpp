// test_codec_compress.cpp — compression codecs and framing against spec S04.

#include "test.h"

#include "codec/byteorder.h"
#include "codec/compress.h"

#include <algorithm>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace userzfs::codec;

namespace {

std::vector<uint8_t> bytes(std::initializer_list<int> v) {
    std::vector<uint8_t> out;
    for (int b : v) out.push_back(uint8_t(b));
    return out;
}

std::vector<std::vector<uint8_t>> corpus() {
    std::vector<std::vector<uint8_t>> c;
    std::mt19937 rng(42);
    c.push_back({});
    for (size_t n : {1, 2, 3, 5, 12, 13, 17, 64, 100}) {
        std::vector<uint8_t> v(n);
        for (auto& b : v) b = uint8_t(rng() % 4);
        c.push_back(v);
    }
    c.push_back(std::vector<uint8_t>(131072, 0));
    std::vector<uint8_t> rnd(65536);
    for (auto& b : rnd) b = uint8_t(rng());
    c.push_back(rnd);
    std::string text;
    while (text.size() < 50000) text += "The quick brown fox jumps over the lazy dog. 0123456789\n";
    c.push_back(std::vector<uint8_t>(text.begin(), text.end()));
    std::vector<uint8_t> sparse(16384, 0);
    for (size_t i = 0; i < sparse.size(); i += 333) sparse[i] = uint8_t(i);
    c.push_back(sparse);
    std::vector<uint8_t> runs;
    for (int i = 0; i < 3000; ++i) runs.insert(runs.end(), size_t(1 + i % 70), uint8_t(i % 3 == 0 ? 0 : i));
    c.push_back(runs);
    return c;
}

} // namespace

// S04 §4 example.
TEST(lzjb_spec_example) {
    std::vector<uint8_t> out(12);
    CHECK(lzjbDecompress(bytes({0x08, 0x61, 0x62, 0x63, 0x18, 0x03}), out).ok());
    CHECK_EQ(std::string(out.begin(), out.end()), std::string("abcabcabcabc"));
}

// S04 §7 example.
TEST(zle_spec_example) {
    std::vector<uint8_t> out(103);
    CHECK(zleDecompress(bytes({0x01, 0x41, 0x42, 0xa3, 0x00, 0x43}), out).ok());
    CHECK_EQ(out[0], uint8_t(0x41));
    CHECK_EQ(out[1], uint8_t(0x42));
    for (size_t i = 2; i < 102; ++i) CHECK_EQ(out[i], uint8_t(0));
    CHECK_EQ(out[102], uint8_t(0x43));
}

TEST(lz4_block_hand_built) {
    std::vector<uint8_t> out(5);
    CHECK(lz4BlockDecompress(bytes({0x50, 'h', 'e', 'l', 'l', 'o'}), out).ok());
    CHECK_EQ(std::string(out.begin(), out.end()), std::string("hello"));
    // "abcd", match offset 4 length 8, then last literal "X".
    std::vector<uint8_t> out2(13);
    CHECK(lz4BlockDecompress(bytes({0x44, 'a', 'b', 'c', 'd', 0x04, 0x00, 0x10, 'X'}), out2).ok());
    CHECK_EQ(std::string(out2.begin(), out2.end()), std::string("abcdabcdabcdX"));
    // Long literal length (15 + 255 + 10 = 280).
    std::vector<uint8_t> lit = {0xf0, 255, 10};
    for (int i = 0; i < 280; ++i) lit.push_back(uint8_t('a' + i % 26));
    std::vector<uint8_t> out3(280);
    CHECK(lz4BlockDecompress(lit, out3).ok());
    CHECK_EQ(out3[279], uint8_t('a' + 279 % 26));
}

TEST(decoders_reject_malformed_streams) {
    std::vector<uint8_t> out(16);
    CHECK(!lzjbDecompress(bytes({0x01, 0x00, 0x00}), out).ok());            // offset 0
    CHECK(!lzjbDecompress(bytes({0x02, 'a', 0x00, 0x05}), out).ok());       // offset beyond output
    CHECK(!lzjbDecompress(bytes({0x00, 'a'}), out).ok());                    // input ends early
    CHECK(!zleDecompress(bytes({0x20, 1, 2}), out).ok());                    // literal past input
    CHECK(!zleDecompress(bytes({0xff}), out).ok());                          // 192 zeros past output
    CHECK(!zleDecompress(bytes({0x00, 1}), out).ok());                       // output too short
    CHECK(!lz4BlockDecompress(bytes({0x10, 'a', 0x00, 0x00}), out).ok());   // offset 0
    CHECK(!lz4BlockDecompress(bytes({0x14, 'a', 0x05, 0x00}), out).ok());   // offset beyond output
    CHECK(!lz4BlockDecompress(bytes({0xf0, 255}), out).ok());               // truncated length
    CHECK(!lz4BlockDecompress(bytes({0x50, 'a'}), out).ok());               // literals past input
    std::vector<uint8_t> small(3);
    CHECK(!lz4BlockDecompress(bytes({0x50, 'h', 'e', 'l', 'l', 'o'}), small).ok());  // past output
}

TEST(codec_roundtrips) {
    for (uint8_t algo : {uint8_t(CompressAlgo::Lzjb), uint8_t(CompressAlgo::Zle), uint8_t(CompressAlgo::Lz4),
                         uint8_t(5), uint8_t(10), uint8_t(13), uint8_t(CompressAlgo::Off)}) {
        for (const auto& input : corpus()) {
            if (input.empty()) continue;
            std::vector<uint8_t> comp(input.size() + 64);
            auto r = compress(algo, input, comp);
            CHECK(r.ok());
            if (*r == 0) continue;  // incompressible within the limit
            // Pad to an allocation boundary with zeros, as a writer would.
            size_t psize = (*r + 511) / 512 * 512;
            comp.resize(std::max(comp.size(), psize), 0);
            std::fill(comp.begin() + long(*r), comp.end(), 0);
            std::vector<uint8_t> back(input.size());
            auto d = decompress(algo, std::span<const uint8_t>(comp.data(), psize), back);
            if (!d.ok()) uzt::fail(__FILE__, __LINE__, "algo " + std::to_string(algo) + ": " + d.error().message);
            CHECK(back == input);
        }
    }
}

TEST(compressors_respect_the_size_limit) {
    std::mt19937 rng(1);
    std::vector<uint8_t> rnd(4096);
    for (auto& b : rnd) b = uint8_t(rng());
    for (uint8_t algo : {uint8_t(CompressAlgo::Lzjb), uint8_t(CompressAlgo::Zle), uint8_t(CompressAlgo::Lz4), uint8_t(9)}) {
        std::vector<uint8_t> dst(rnd.size() - rnd.size() / 8);  // demand 12.5% savings
        auto r = compress(algo, rnd, dst);
        CHECK(r.ok());
        CHECK_EQ(*r, size_t(0));
    }
    std::vector<uint8_t> zeros(131072, 0);
    std::vector<uint8_t> dst(8192);  // lzjb's best case is about 3% of the input
    for (uint8_t algo : {uint8_t(CompressAlgo::Lzjb), uint8_t(CompressAlgo::Zle), uint8_t(CompressAlgo::Lz4), uint8_t(5)}) {
        auto r = compress(algo, zeros, dst);
        CHECK(r.ok());
        CHECK(*r > 0 && *r <= dst.size());
    }
}

TEST(lz4_framing) {
    std::string s(1000, 'q');
    std::vector<uint8_t> in(s.begin(), s.end());
    std::vector<uint8_t> comp(1024, 0);
    size_t n = *compress(uint8_t(CompressAlgo::Lz4), in, comp);
    CHECK(n > 4);
    CHECK_EQ(size_t(loadBE32(comp.data())), n - 4);  // big-endian length prefix
    auto bad = comp;
    storeBE32(bad.data(), 2000);  // length past the block
    std::vector<uint8_t> out(1000);
    CHECK(!decompress(uint8_t(CompressAlgo::Lz4), bad, out).ok());
}

// S04 §9.2 reader rule, one row per layout.
TEST(zstd_header_layouts) {
    auto parse = [](std::initializer_list<int> vl) {
        std::vector<uint8_t> b = {0, 0, 0, 0};
        for (int x : vl) b.push_back(uint8_t(x));
        return *parseZstdHeader(b);
    };
    ZstdHeader canonical = parse({0x03, 0x00, 0x28, 0xa5});
    CHECK_EQ(canonical.level, uint8_t(3));
    CHECK_EQ(canonical.version, 10405u);
    ZstdHeader legacy = parse({0x00, 0x28, 0xa5, 0x03});
    CHECK_EQ(legacy.level, uint8_t(3));
    CHECK_EQ(legacy.version, 10405u);
    ZstdHeader swapped = parse({0x03, 0xa5, 0x28, 0x00});
    CHECK_EQ(swapped.level, uint8_t(3));
    CHECK_EQ(swapped.version, 10405u);
    ZstdHeader swappedLegacy = parse({0xa5, 0x28, 0x00, 0x03});
    CHECK_EQ(swappedLegacy.level, uint8_t(3));
    CHECK_EQ(swappedLegacy.version, 10405u);
    ZstdHeader none = parse({0x01, 0x02, 0x03, 0x04});
    CHECK_EQ(none.level, uint8_t(0));
    CHECK_EQ(none.version, 0u);

    std::vector<uint8_t> hdr(16, 0);
    writeZstdHeader(std::span<uint8_t, kZstdHeaderSize>(hdr.data(), kZstdHeaderSize), 8, 105, 10506);
    CHECK_EQ(hdr[4], uint8_t(105));
    ZstdHeader back = *parseZstdHeader(hdr);
    CHECK_EQ(back.compressedLength, 8u);
    CHECK_EQ(back.level, uint8_t(105));
    CHECK_EQ(back.version, 10506u);
    storeBE32(hdr.data(), 9);  // 8 + 9 > 16
    CHECK(!parseZstdHeader(hdr).ok());
    std::vector<uint8_t> out(64);
    storeBE32(hdr.data(), 8);
    // Built with libzstd: the 8 zero payload bytes are not a zstd frame.
    // Without it: zstd is refused as unsupported.
    auto r = decompress(uint8_t(CompressAlgo::Zstd), hdr, out);
    CHECK(!r.ok());
    if (!compressInfo(uint8_t(CompressAlgo::Zstd))->canDecompress) CHECK_EQ(r.error().code, int(UZFS_ENOTSUP));
}

TEST(zstd_level_codes) {
    CHECK_EQ(zstdLibraryLevel(3).value(), 3);
    CHECK_EQ(zstdLibraryLevel(19).value(), 19);
    CHECK_EQ(zstdLibraryLevel(103).value(), -1);
    CHECK_EQ(zstdLibraryLevel(112).value(), -10);
    CHECK_EQ(zstdLibraryLevel(113).value(), -20);
    CHECK_EQ(zstdLibraryLevel(121).value(), -100);
    CHECK_EQ(zstdLibraryLevel(122).value(), -500);
    CHECK_EQ(zstdLibraryLevel(123).value(), -1000);
    CHECK(!zstdLibraryLevel(0));
    CHECK(!zstdLibraryLevel(101));
    CHECK(!zstdLibraryLevel(102));
    CHECK(!zstdLibraryLevel(251));
}

TEST(compression_table) {
    CHECK(resolveCompressOn(true) == CompressAlgo::Lz4);
    CHECK(resolveCompressOn(false) == CompressAlgo::Lzjb);
    std::vector<uint8_t> in(8), out(8);
    CHECK_EQ(decompress(uint8_t(CompressAlgo::On), in, out).error().code, int(UZFS_EINVAL));
    CHECK_EQ(decompress(uint8_t(CompressAlgo::Empty), in, out).error().code, int(UZFS_EINVAL));
    CHECK_EQ(decompress(uint8_t(17), in, out).error().code, int(UZFS_EINVAL));
    CHECK_EQ(compressInfo(9)->name, std::string_view("gzip-5"));
}
