// test_codec_checksum.cpp — checksums and embedded checksums against spec S02.

#include "test.h"

#include "codec/checksum.h"
#include "codec/sha2.h"

#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace userzfs::codec;

namespace {

std::vector<uint8_t> specInput() {  // S02 §8: X[i] = i mod 256, 4096 bytes
    std::vector<uint8_t> x(4096);
    for (size_t i = 0; i < x.size(); ++i) x[i] = uint8_t(i);
    return x;
}

Cksum ck(uint64_t a, uint64_t b, uint64_t c, uint64_t d) { return Cksum{{a, b, c, d}}; }

std::string hex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        s += d[p[i] >> 4];
        s += d[p[i] & 15];
    }
    return s;
}

template <class H>
std::string digestHex(const std::string& msg) {
    H h;
    h.update(msg.data(), msg.size());
    uint8_t out[32];
    h.finish(out);
    return hex(out, 32);
}

Cksum compute(ChecksumAlgo a, const std::vector<uint8_t>& d, ByteOrder o) {
    auto r = computeChecksum(a, d, o);
    if (!r.ok()) uzt::fail(__FILE__, __LINE__, r.error().message);
    return *r;
}

} // namespace

TEST(checksum_spec_vectors) {
    auto x = specInput();
    CHECK(compute(ChecksumAlgo::Fletcher4, x, ByteOrder::Little) ==
          ck(0x0000020601fdf800, 0x0003f79d9385a800, 0x053e7f19ab335400, 0x3422b083068a4c00));
    CHECK(compute(ChecksumAlgo::Fletcher4, x, ByteOrder::Big) ==
          ck(0x000001f9fe020400, 0x0003df8f999fae00, 0x051e5c6dd1f75800, 0x13e7eaa8e7a14f00));
    CHECK(compute(ChecksumAlgo::Fletcher2, x, ByteOrder::Little) ==
          ck(0x7e7d7c7b7a797800, 0x8685848382818000, 0xa8a7a6a5a4a36800, 0xb0afaeadacab6c00));
    CHECK(compute(ChecksumAlgo::Fletcher2, x, ByteOrder::Big) ==
          ck(0x797a7b7c7d7e7f00, 0x8182838485868700, 0xa4a5a6a7a8a96b80, 0xacadaeafb0b16f80));
    Cksum sha = ck(0xc8f5d0341d54d951, 0xa71b136e6e2afcb1, 0x4d11ed8489a7ae12, 0x6a8fee0df6ecf193);
    CHECK(compute(ChecksumAlgo::Sha256, x, ByteOrder::Little) == sha);
    CHECK(compute(ChecksumAlgo::Sha256, x, ByteOrder::Big) == sha);  // always big-endian words
    CHECK(compute(ChecksumAlgo::Sha512, x, ByteOrder::Little) ==
          ck(0xbcd59d0dfbbe88c5, 0xf2916d30d172f099, 0x5778128f1717b099, 0x5c1a86c361e410c3));
    CHECK(compute(ChecksumAlgo::Sha512, x, ByteOrder::Big) ==
          ck(0xc588befb0d9dd5bc, 0x99f072d1306d91f2, 0x99b017178f127857, 0xc310e461c3861a5c));
    std::vector<uint8_t> empty;
    CHECK(compute(ChecksumAlgo::Fletcher4, empty, ByteOrder::Little) == Cksum{});
    CHECK(compute(ChecksumAlgo::Fletcher2, empty, ByteOrder::Big) == Cksum{});
    CHECK(compute(ChecksumAlgo::Off, x, ByteOrder::Little) == Cksum{});
}

// FIPS 180-4 example values.
TEST(sha2_fips_vectors) {
    CHECK_EQ(digestHex<Sha256>("abc"), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK_EQ(digestHex<Sha256>(""), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK_EQ(digestHex<Sha512_256>("abc"), std::string("53048e2681941ef99b2e29b76b4c7dabe4c2d0c634fc6d46e0e2f13107e7af23"));
    CHECK_EQ(digestHex<Sha512_256>(""), std::string("c672b8d1ef56ed28ab87c3622c5114069bdd3ad7b8f9737498d0c01ecef0967a"));
    CHECK_EQ(digestHex<Sha512_256>("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu"),
             std::string("3928e184fb8690f840da3988121d31be65cb9d3ef83ee6146feac861e19b563a"));
}

TEST(checksum_incremental_matches_one_shot) {
    std::mt19937 rng(7);
    std::vector<uint8_t> data(8192);
    for (auto& b : data) b = uint8_t(rng());
    for (auto order : {ByteOrder::Little, ByteOrder::Big}) {
        Fletcher2 f2(order);
        Fletcher4 f4(order);
        size_t pos = 0;
        while (pos < data.size()) {
            size_t n = std::min<size_t>(data.size() - pos, 1 + rng() % 37);
            f2.update(std::span<const uint8_t>(data.data() + pos, n));
            f4.update(std::span<const uint8_t>(data.data() + pos, n));
            pos += n;
        }
        CHECK(f2.finish() == compute(ChecksumAlgo::Fletcher2, data, order));
        CHECK(f4.finish() == compute(ChecksumAlgo::Fletcher4, data, order));
    }
    Sha256 s;
    for (size_t i = 0; i < data.size(); i += 100) s.update(data.data() + i, std::min<size_t>(100, data.size() - i));
    uint8_t dg[32];
    s.finish(dg);
    Cksum inc;
    for (int i = 0; i < 4; ++i) inc.w[i] = loadBE64(dg + 8 * i);
    CHECK(inc == compute(ChecksumAlgo::Sha256, data, ByteOrder::Little));
}

TEST(checksum_table_and_unsupported) {
    CHECK(checksumInfo(7)->metadataCapable);
    CHECK(!checksumInfo(6)->metadataCapable);
    CHECK(checksumInfo(8)->dedupCapable);
    CHECK(!checksumInfo(13)->dedupCapable);
    CHECK(checksumInfo(12)->salted);
    CHECK(checksumInfo(15) == nullptr);
    std::vector<uint8_t> d(512);
    CHECK_EQ(computeChecksum(ChecksumAlgo::Skein, d, ByteOrder::Little).error().code, int(UZFS_ENOTSUP));
    CHECK_EQ(computeChecksum(ChecksumAlgo::Label, d, ByteOrder::Little).error().code, int(UZFS_EINVAL));
    CHECK_EQ(computeChecksum(ChecksumAlgo::Inherit, d, ByteOrder::Little).error().code, int(UZFS_EINVAL));
}

TEST(checksum_crypt_fold) {
    Cksum c = ck(1, 2, 4, 8);
    Cksum f = foldForCrypt(c, ChecksumAlgo::Fletcher4);
    CHECK_EQ(f.w[0], 5ULL);
    CHECK_EQ(f.w[1], 10ULL);
    CHECK(foldForCrypt(c, ChecksumAlgo::Sha256) == c);
    CHECK(foldForCrypt(c, ChecksumAlgo::Edonr).w[0] == 5ULL);  // not dedup-capable
    CHECK(cryptChecksumEqual(ck(1, 2, 3, 4), ck(1, 2, 9, 9)));
}

// The label checksum equals SHA-256 over the region with magic + verifier in
// the record (S02 §6.2–6.3), computed independently here.
TEST(embedded_label_checksum_definition) {
    std::vector<uint8_t> block(8192);
    for (size_t i = 0; i < block.size(); ++i) block[i] = uint8_t(i * 7);
    uint64_t offset = 0x20000 + 1024;
    CHECK(embeddedChecksumWrite(EmbeddedKind::Label, block, labelVerifier(offset), ByteOrder::Little).ok());
    std::vector<uint8_t> copy = block;
    size_t rec = copy.size() - 40;
    CHECK_EQ(load64(copy.data() + rec, ByteOrder::Little), kEmbeddedMagic);
    store64(copy.data() + rec + 8, offset, ByteOrder::Little);
    for (int i = 1; i < 4; ++i) store64(copy.data() + rec + 8 + 8 * i, 0, ByteOrder::Little);
    Cksum expect = compute(ChecksumAlgo::Sha256, copy, ByteOrder::Little);
    for (int i = 0; i < 4; ++i) CHECK_EQ(load64(block.data() + rec + 8 + 8 * i, ByteOrder::Little), expect.w[i]);
}

TEST(embedded_checksum_roundtrip_and_tamper) {
    for (auto writer : {ByteOrder::Little, ByteOrder::Big}) {
        for (auto kind : {EmbeddedKind::Label, EmbeddedKind::GangHeader, EmbeddedKind::Zilog}) {
            std::vector<uint8_t> block(4096);
            for (size_t i = 0; i < block.size(); ++i) block[i] = uint8_t(i ^ 0x5a);
            Cksum v = kind == EmbeddedKind::Label ? labelVerifier(16384)
                    : kind == EmbeddedKind::GangHeader ? gangVerifier(1, 0x400000, 77)
                                                       : ck(11, 22, 33, 44);
            CHECK(embeddedChecksumWrite(kind, block, v, writer).ok());
            ByteOrder seen;
            CHECK(embeddedChecksumVerify(kind, block, v, &seen).ok());
            CHECK(seen == writer);
            Cksum wrong = v;
            wrong.w[0] ^= 1;
            CHECK_EQ(embeddedChecksumVerify(kind, block, wrong).error().code, int(UZFS_ECKSUM));
            auto t = block;
            t[100] ^= 1;
            CHECK(!embeddedChecksumVerify(kind, t, v).ok());
            auto m = block;
            m[m.size() - 40] ^= 0xff;  // magic destroyed
            CHECK(!embeddedChecksumVerify(kind, m, v).ok());
        }
    }
}

TEST(embedded_zilog2_covers_nused_rounded) {
    for (auto writer : {ByteOrder::Little, ByteOrder::Big}) {
        std::vector<uint8_t> block(3 * 4096);
        for (size_t i = 0; i < block.size(); ++i) block[i] = uint8_t(i * 13);
        store64(block.data() + kZilog2NusedOffset, 5000, writer);  // covers 8192 bytes
        Cksum v = ck(0xabc, 1, 2, 3);
        CHECK(embeddedChecksumWrite(EmbeddedKind::Zilog2, block, v, writer).ok());
        CHECK(embeddedChecksumVerify(EmbeddedKind::Zilog2, block, v).ok());
        auto outside = block;
        outside[9000] ^= 1;  // beyond the covered 8192 bytes
        CHECK(embeddedChecksumVerify(EmbeddedKind::Zilog2, outside, v).ok());
        auto inside = block;
        inside[8000] ^= 1;
        CHECK(!embeddedChecksumVerify(EmbeddedKind::Zilog2, inside, v).ok());
        auto big = block;
        store64(big.data() + kZilog2NusedOffset, 4 * 4096, writer);  // past the block
        CHECK(!embeddedChecksumVerify(EmbeddedKind::Zilog2, big, v).ok());
    }
}
