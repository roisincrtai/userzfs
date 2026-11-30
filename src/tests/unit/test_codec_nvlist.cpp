// test_codec_nvlist.cpp — nvlist encodings against spec S01.

#include "test.h"

#include "codec/nvlist.h"

#include <cstring>

using namespace userzfs::codec;

namespace {

std::vector<uint8_t> fromHex(const char* hex) {
    std::vector<uint8_t> out;
    auto nib = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
    for (const char* p = hex; *p;) {
        if (*p == ' ' || *p == '\n') { ++p; continue; }
        out.push_back(uint8_t(nib(p[0]) << 4 | nib(p[1])));
        p += 2;
    }
    return out;
}

NvList specExample() {
    NvList inner;
    inner.addString("type", "disk");
    NvList l;
    l.addUint64("version", 5000);
    l.addString("name", "tank");
    l.addNvList("vdev_tree", inner);
    return l;
}

// One pair of every type.
NvList everyType() {
    NvList nested;
    nested.addString("k", "v");
    nested.addUint64("n", 42);
    NvList l;
    l.addBoolean("b");
    l.add({"byte", NvType::Byte, uint64_t(0xab)});
    l.add({"i8", NvType::Int8, int64_t(-5)});
    l.add({"u8", NvType::Uint8, uint64_t(250)});
    l.add({"i16", NvType::Int16, int64_t(-30000)});
    l.add({"u16", NvType::Uint16, uint64_t(65000)});
    l.addInt32("i32", -2000000000);
    l.addUint32("u32", 4000000000u);
    l.addInt64("i64", -(int64_t(1) << 62));
    l.addUint64("u64", ~0ULL);
    l.add({"hr", NvType::HrTime, int64_t(123456789)});
    l.add({"dbl", NvType::Double, 3.25});
    l.addBooleanValue("bv", true);
    l.addString("s", "hello world");
    l.addString("empty", "");
    l.addByteArray("ba", {1, 2, 3, 4, 5});
    l.add({"u8a", NvType::Uint8Array, std::vector<uint8_t>{9, 8, 7}});
    l.add({"i8a", NvType::Int8Array, std::vector<int64_t>{-1, 2}});
    l.add({"i16a", NvType::Int16Array, std::vector<int64_t>{-300, 300}});
    l.add({"u16a", NvType::Uint16Array, std::vector<uint64_t>{1, 65535}});
    l.add({"i32a", NvType::Int32Array, std::vector<int64_t>{-7}});
    l.add({"u32a", NvType::Uint32Array, std::vector<uint64_t>{7, 8, 9}});
    l.add({"i64a", NvType::Int64Array, std::vector<int64_t>{-1, 0, 1}});
    l.addUint64Array("u64a", {1ULL << 40, 2});
    l.add({"boola", NvType::BooleanArray, std::vector<int64_t>{1, 0, 1}});
    l.addStringArray("sa", {"one", "", "three"});
    l.addNvList("nl", nested);
    l.addNvListArray("nla", {nested, NvList(), nested});
    l.addUint64Array("emptyarr", {});
    return l;
}

} // namespace

// S01 §7: the 168-byte annotated example.
TEST(nvlist_xdr_matches_spec_example) {
    auto packed = nvPack(specExample(), NvEncoding::Xdr, ByteOrder::Little);
    CHECK(packed.ok());
    auto expected = fromHex(
        "01010000 00000000 00000001 00000024 00000020 00000007 76657273 696f6e00"
        "00000008 00000001 00000000 00001388 00000020 00000020 00000004 6e616d65"
        "00000009 00000001 00000004 74616e6b 00000050 00000038 00000009 76646576"
        "5f747265 65000000 00000013 00000001 00000000 00000001 00000020 00000020"
        "00000004 74797065 00000009 00000001 00000004 6469736b 00000000 00000000"
        "00000000 00000000");
    CHECK_EQ(packed->size(), size_t(168));
    CHECK(*packed == expected);
    auto back = nvUnpack(expected);
    CHECK(back.ok());
    CHECK(*back == specExample());
    CHECK_EQ(back->getNvList("vdev_tree")->getString("type").value(), std::string("disk"));
}

// S01 §5: native layout of a one-pair list.
TEST(nvlist_native_layout) {
    NvList l;
    l.addUint64("a", 1);
    auto packed = nvPack(l, NvEncoding::Native, ByteOrder::Little);
    CHECK(packed.ok());
    auto expected = fromHex(
        "00010000 00000000 01000000"                       // header, version 0, flags 1
        "20000000 0200 0000 01000000 08000000 6100 000000000000"  // size 32, name_sz 2, nelem 1, type 8, "a\\0", pad
        "0100000000000000"                                 // value
        "00000000");                                        // end marker
    CHECK(*packed == expected);
    auto be = nvPack(l, NvEncoding::Native, ByteOrder::Big);
    CHECK(be.ok());
    CHECK_EQ((*be)[1], uint8_t(0));
    CHECK_EQ((*be)[4 + 8 + 3], uint8_t(32));  // big-endian pair size
    CHECK(*nvUnpack(*be) == l);
}

TEST(nvlist_roundtrip_every_type_all_encodings) {
    NvList l = everyType();
    for (auto enc : {NvEncoding::Xdr, NvEncoding::Native}) {
        for (auto order : {ByteOrder::Little, ByteOrder::Big}) {
            auto packed = nvPack(l, enc, order);
            CHECK(packed.ok());
            auto back = nvUnpack(*packed);
            if (!back.ok()) uzt::fail(__FILE__, __LINE__, back.error().message);
            CHECK(*back == l);
        }
    }
}

TEST(nvlist_native_pair_sizes) {
    // name "ab" (3 with NUL) → align8(19) = 24; string "xyz" → 4 → 8.
    CHECK_EQ(nvNativePairSize({"ab", NvType::String, std::string("xyz")}), size_t(32));
    CHECK_EQ(nvNativePairSize({"a", NvType::Boolean, std::monostate{}}), size_t(24));
    CHECK_EQ(nvNativePairSize({"a", NvType::StringArray, std::vector<std::string>{"x", "yy"}}), size_t(24 + 24));
    CHECK_EQ(nvNativePairSize({"a", NvType::NvListArray, std::vector<NvList>(2)}), size_t(24 + 64));
}

TEST(nvlist_unique_names_replace) {
    NvList l;
    l.addUint64("x", 1);
    l.addString("x", "two");
    CHECK_EQ(l.size(), size_t(1));
    CHECK(!l.getUint64("x"));
    CHECK_EQ(l.getString("x").value(), std::string("two"));
    NvList multi(0);
    multi.addUint64("x", 1);
    multi.addUint64("x", 2);
    CHECK_EQ(multi.size(), size_t(2));
}

TEST(nvlist_rejects_malformed_input) {
    auto good = *nvPack(specExample(), NvEncoding::Xdr);
    auto expectBad = [](std::vector<uint8_t> b) { CHECK(!nvUnpack(b).ok()); };
    expectBad({});
    expectBad({1, 1, 0});
    { auto b = good; b[0] = 7; expectBad(b); }                       // unknown encoding
    { auto b = good; b[7] = 1; expectBad(b); }                       // version 1
    for (size_t n = 4; n < good.size(); n += 3) expectBad(std::vector<uint8_t>(good.begin(), good.begin() + n));
    { auto b = good; b[0x13] = 0x10; expectBad(b); }                 // decoded size 16 < 24
    { auto b = good; b[0x17] = 0x40; expectBad(b); }                 // name length past its pair
    { auto b = good; b[0x27] = 2; expectBad(b); }                    // nelem 2 for a scalar
    { auto b = good; b[0x23] = 99; expectBad(b); }                   // unknown type
    { auto b = good; b[0x1d] = 0; expectBad(b); }                    // NUL inside name "version"
    // Boolean value other than 0/1.
    NvList bv;
    bv.addBooleanValue("f", true);
    auto pb = *nvPack(bv, NvEncoding::Xdr);
    pb[pb.size() - 9] = 2;
    expectBad(pb);
    // Native: pair size not a multiple of 8, string without NUL.
    NvList s;
    s.addString("s", "abcdefg");
    auto pn = *nvPack(s, NvEncoding::Native, ByteOrder::Little);
    { auto b = pn; b[12] = 33; expectBad(b); }
    { auto b = pn; for (size_t i = 12 + 24; i < 12 + 32; ++i) b[i] = 'z'; expectBad(b); }
}

TEST(nvlist_depth_limit) {
    NvList l;
    l.addUint64("leaf", 1);
    for (int i = 0; i < kNvMaxDepth + 2; ++i) {
        NvList outer;
        outer.addNvList("n", l);
        l = outer;
    }
    CHECK(!nvPack(l, NvEncoding::Xdr).ok());
    CHECK(!nvPack(l, NvEncoding::Native).ok());
}

TEST(nvlist_rejects_invalid_pairs_on_pack) {
    NvList l;
    l.add({"x", NvType::Uint64, std::string("wrong kind")});
    CHECK(!nvPack(l, NvEncoding::Xdr).ok());
    NvList n;
    n.add({std::string("a\0b", 3), NvType::Boolean, std::monostate{}});
    CHECK(!nvPack(n, NvEncoding::Native).ok());
}

TEST(nvlist_trailing_padding_ignored) {
    auto packed = *nvPack(specExample(), NvEncoding::Xdr);
    packed.resize(packed.size() + 4096, 0);  // label areas are zero-padded
    CHECK(*nvUnpack(packed) == specExample());
}
