// yaml.h — reader for the YAML subset used by userzfs.yaml.
//
// Supported: block mappings and sequences (space indentation), "- key: value"
// items, flow sequences [a, b] and flow mappings {a: 1}, plain, single- and
// double-quoted scalars, comments, and a leading "---". Not supported:
// anchors, aliases, tags, multi-line scalars, multiple documents.
#pragma once

#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace userzfs::yaml {

class Error : public std::runtime_error {
public:
    Error(const std::string& msg, int line)
        : std::runtime_error(line > 0 ? "line " + std::to_string(line) + ": " + msg : msg),
          m_line(line) {}
    int line() const { return m_line; }

private:
    int m_line;
};

class Node {
public:
    enum class Type { Null, Scalar, Map, Seq };

    Node() = default;
    static Node scalar(std::string v, int line);
    static Node map(int line);
    static Node seq(int line);

    Type type() const { return m_type; }
    bool isNull() const { return m_type == Type::Null; }
    bool isScalar() const { return m_type == Type::Scalar; }
    bool isMap() const { return m_type == Type::Map; }
    bool isSeq() const { return m_type == Type::Seq; }
    int line() const { return m_line; }

    // Scalars.
    const std::string& str() const;
    bool asBool() const;
    long long asInt() const;
    // Accepts plain integers and suffixes K, M, G, T, P (powers of 1024; an
    // optional "i" and "B" are allowed: 4G, 4GiB, 4GB all mean 4·2^30).
    unsigned long long asSize() const;

    // Mappings (insertion order is kept).
    const std::vector<std::pair<std::string, Node>>& entries() const { return m_map; }
    const Node* find(const std::string& key) const;
    const Node& operator[](const std::string& key) const;  // Null node if absent
    void add(std::string key, Node value);

    // Sequences.
    const std::vector<Node>& items() const { return m_seq; }
    void push(Node value) { m_seq.push_back(std::move(value)); }

    // Typed lookups with defaults; throw Error on a type mismatch.
    std::string getString(const std::string& key, const std::string& def = "") const;
    bool getBool(const std::string& key, bool def) const;
    long long getInt(const std::string& key, long long def) const;
    unsigned long long getSize(const std::string& key, unsigned long long def) const;

private:
    Type m_type = Type::Null;
    int m_line = 0;
    std::string m_scalar;
    std::vector<std::pair<std::string, Node>> m_map;
    std::vector<Node> m_seq;
};

Node parse(const std::string& text);
Node parseFile(const std::string& path);

} // namespace userzfs::yaml
