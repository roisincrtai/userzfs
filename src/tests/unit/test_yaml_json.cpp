// test_yaml_json.cpp — YAML subset reader and JSON value.

#include "test.h"

#include "json.h"
#include "yaml.h"

using namespace userzfs;

TEST(yaml_block_mapping_and_sequence) {
    auto n = yaml::parse(
        "# comment\n"
        "daemon:\n"
        "  socket: /run/x.sock   # trailing comment\n"
        "  level: info\n"
        "pools:\n"
        "  - name: tank\n"
        "    devices:\n"
        "      - /dev/a\n"
        "      - '/dev/b c'\n"
        "  - name: data\n"
        "    devices: [/x, \"/y\"]\n");
    CHECK(n.isMap());
    CHECK_EQ(n["daemon"].getString("socket"), std::string("/run/x.sock"));
    const auto& pools = n["pools"].items();
    CHECK_EQ(pools.size(), size_t(2));
    CHECK_EQ(pools[0].getString("name"), std::string("tank"));
    CHECK_EQ(pools[0]["devices"].items()[1].str(), std::string("/dev/b c"));
    CHECK_EQ(pools[1]["devices"].items().size(), size_t(2));
    CHECK_EQ(pools[1]["devices"].items()[1].str(), std::string("/y"));
}

TEST(yaml_sequence_at_parent_indent) {
    auto n = yaml::parse("list:\n- a\n- b\nnext: 1\n");
    CHECK_EQ(n["list"].items().size(), size_t(2));
    CHECK_EQ(n.getInt("next", 0), 1LL);
}

TEST(yaml_scalars) {
    auto n = yaml::parse(
        "a: yes\nb: off\nc: 0x10\nd: 4GiB\ne: 512\nf: ~\ng: \"tab\\there\"\nh: 'it''s'\ni: \"\"\n"
        "j: {x: 1, y: [2, 3]}\nk: []\n");
    CHECK(n["a"].asBool());
    CHECK(!n["b"].asBool());
    CHECK_EQ(n["c"].asInt(), 16LL);
    CHECK_EQ(n["d"].asSize(), 4ULL << 30);
    CHECK_EQ(n["e"].asSize(), 512ULL);
    CHECK(n["f"].isNull());
    CHECK_EQ(n["g"].str(), std::string("tab\there"));
    CHECK_EQ(n["h"].str(), std::string("it's"));
    CHECK(n["i"].isScalar());
    CHECK_EQ(n["i"].str(), std::string(""));
    CHECK_EQ(n["j"]["y"].items()[1].asInt(), 3LL);
    CHECK(n["k"].isSeq());
    CHECK(n["k"].items().empty());
}

TEST(yaml_sizes) {
    CHECK_EQ(yaml::parse("s: 10G").getSize("s", 0), 10ULL << 30);
    CHECK_EQ(yaml::parse("s: 256K").getSize("s", 0), 256ULL << 10);
    CHECK_EQ(yaml::parse("s: 1TB").getSize("s", 0), 1ULL << 40);
    CHECK_EQ(yaml::parse("s: 3MiB").getSize("s", 0), 3ULL << 20);
    CHECK_THROWS(yaml::parse("s: 3X").getSize("s", 0));
    CHECK_THROWS(yaml::parse("s: abc").getSize("s", 0));
}

TEST(yaml_errors_have_line_numbers) {
    try {
        yaml::parse("a: 1\nb:\n  c: 2\n   d: 3\n");
        CHECK(false);
    } catch (const yaml::Error& e) {
        CHECK_EQ(e.line(), 4);
    }
    CHECK_THROWS(yaml::parse("a: 1\na: 2\n"));        // duplicate key
    CHECK_THROWS(yaml::parse("a:\n\tb: 1\n"));        // tab indentation
    CHECK_THROWS(yaml::parse("a: &x 1\n"));            // anchors unsupported
    CHECK_THROWS(yaml::parse("a: \"open\n"));          // unterminated string
    CHECK_THROWS(yaml::parse("just text\n"));          // not key: value
}

TEST(json_roundtrip) {
    json::Value v = json::Value::object();
    v.set("s", "a\"b\\c\n\x01");
    v.set("i", 123456789012LL);
    v.set("d", 1.5);
    v.set("b", true);
    v.set("n", nullptr);
    json::Value arr = json::Value::array();
    arr.push(1);
    arr.push("two");
    v.set("a", arr);
    std::string text = v.dump();
    json::Value back = json::Value::parse(text);
    CHECK_EQ(back.get("s").asString(), std::string("a\"b\\c\n\x01"));
    CHECK_EQ(back.get("i").asInt(), 123456789012LL);
    CHECK_EQ(back.get("d").asDouble(), 1.5);
    CHECK(back.get("b").asBool());
    CHECK(back.get("n").isNull());
    CHECK_EQ(back.get("a").items()[1].asString(), std::string("two"));
    CHECK_EQ(back.dump(), text);
}

TEST(json_unicode_and_errors) {
    auto v = json::Value::parse("{\"k\": \"\\u00e9\\ud83d\\ude00\"}");
    CHECK_EQ(v.get("k").asString(), std::string("\xc3\xa9\xf0\x9f\x98\x80"));
    CHECK_THROWS(json::Value::parse("{\"a\": }"));
    CHECK_THROWS(json::Value::parse("[1, 2"));
    CHECK_THROWS(json::Value::parse("{\"a\": 1} x"));
    CHECK_THROWS(json::Value::parse("\"\\ud800\""));
    std::string deep(100, '[');
    CHECK_THROWS(json::Value::parse(deep));
}

TEST(json_copy_on_write) {
    json::Value a = json::Value::object();
    a.set("x", 1);
    json::Value b = a;
    b.set("x", 2);
    CHECK_EQ(a.get("x").asInt(), 1LL);
    CHECK_EQ(b.get("x").asInt(), 2LL);
}
