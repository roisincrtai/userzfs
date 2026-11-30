// yaml.cpp — YAML subset reader (see yaml.h).

#include "yaml.h"

#include <cctype>
#include <fstream>
#include <sstream>

namespace userzfs::yaml {

// ---------------------------------------------------------------------------
// Node

Node Node::scalar(std::string v, int line) {
    Node n;
    n.m_type = Type::Scalar;
    n.m_scalar = std::move(v);
    n.m_line = line;
    return n;
}

Node Node::map(int line) {
    Node n;
    n.m_type = Type::Map;
    n.m_line = line;
    return n;
}

Node Node::seq(int line) {
    Node n;
    n.m_type = Type::Seq;
    n.m_line = line;
    return n;
}

const std::string& Node::str() const {
    static const std::string empty;
    if (m_type == Type::Null) return empty;
    if (m_type != Type::Scalar) throw Error("expected a scalar value", m_line);
    return m_scalar;
}

bool Node::asBool() const {
    std::string v = str();
    for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (v == "true" || v == "yes" || v == "on") return true;
    if (v == "false" || v == "no" || v == "off") return false;
    throw Error("expected true or false, got '" + str() + "'", m_line);
}

long long Node::asInt() const {
    const std::string& v = str();
    try {
        size_t pos = 0;
        long long r = std::stoll(v, &pos, 0);
        if (pos == v.size()) return r;
    } catch (...) {
    }
    throw Error("expected an integer, got '" + v + "'", m_line);
}

unsigned long long Node::asSize() const {
    const std::string& v = str();
    size_t pos = 0;
    unsigned long long base = 0;
    try {
        base = std::stoull(v, &pos, 10);
    } catch (...) {
        throw Error("expected a size, got '" + v + "'", m_line);
    }
    std::string suffix = v.substr(pos);
    while (!suffix.empty() && suffix.front() == ' ') suffix.erase(0, 1);
    for (char& c : suffix) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (suffix.size() >= 2 && suffix.back() == 'B') suffix.pop_back();
    if (suffix.size() == 2 && suffix[1] == 'I') suffix.pop_back();
    int shift = 0;
    if (suffix.empty() || suffix == "B") shift = 0;
    else if (suffix == "K") shift = 10;
    else if (suffix == "M") shift = 20;
    else if (suffix == "G") shift = 30;
    else if (suffix == "T") shift = 40;
    else if (suffix == "P") shift = 50;
    else throw Error("unknown size suffix in '" + v + "'", m_line);
    if (shift && base > (~0ULL >> shift)) throw Error("size too large: '" + v + "'", m_line);
    return base << shift;
}

const Node* Node::find(const std::string& key) const {
    if (m_type != Type::Map) return nullptr;
    for (const auto& [k, v] : m_map)
        if (k == key) return &v;
    return nullptr;
}

const Node& Node::operator[](const std::string& key) const {
    static const Node null;
    const Node* n = find(key);
    return n ? *n : null;
}

void Node::add(std::string key, Node value) {
    for (const auto& [k, v] : m_map)
        if (k == key) throw Error("duplicate key '" + key + "'", value.line());
    m_map.emplace_back(std::move(key), std::move(value));
}

std::string Node::getString(const std::string& key, const std::string& def) const {
    const Node* n = find(key);
    return (n && !n->isNull()) ? n->str() : def;
}

bool Node::getBool(const std::string& key, bool def) const {
    const Node* n = find(key);
    return (n && !n->isNull()) ? n->asBool() : def;
}

long long Node::getInt(const std::string& key, long long def) const {
    const Node* n = find(key);
    return (n && !n->isNull()) ? n->asInt() : def;
}

unsigned long long Node::getSize(const std::string& key, unsigned long long def) const {
    const Node* n = find(key);
    return (n && !n->isNull()) ? n->asSize() : def;
}

// ---------------------------------------------------------------------------
// Parser

namespace {

struct Line {
    int indent;
    std::string text;  // content without indentation and comment
    int number;
};

// Removes a trailing comment (a '#' at line start or after whitespace, outside quotes).
std::string stripComment(const std::string& s) {
    char quote = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (quote) {
            if (c == '\\' && quote == '"' && i + 1 < s.size()) ++i;
            else if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '#' && (i == 0 || s[i - 1] == ' ' || s[i - 1] == '\t')) {
            return s.substr(0, i);
        }
    }
    return s;
}

std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) --e;
    return s.substr(b, e - b);
}

// Finds the ':' that separates a key from its value, outside quotes and
// brackets. Returns npos if the text is not a "key: value" pair.
size_t findKeyColon(const std::string& s) {
    char quote = 0;
    int depth = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (quote) {
            if (c == '\\' && quote == '"' && i + 1 < s.size()) ++i;
            else if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') quote = c;
        else if (c == '[' || c == '{') ++depth;
        else if (c == ']' || c == '}') --depth;
        else if (c == ':' && depth == 0 && (i + 1 == s.size() || s[i + 1] == ' ')) return i;
    }
    return std::string::npos;
}

std::string unquote(const std::string& raw, int line) {
    std::string s = trim(raw);
    if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
        std::string out;
        for (size_t i = 1; i + 1 < s.size(); ++i) {
            if (s[i] == '\'' && i + 2 < s.size() && s[i + 1] == '\'') ++i;  // '' → '
            out += s[i];
        }
        return out;
    }
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        std::string out;
        for (size_t i = 1; i + 1 < s.size(); ++i) {
            char c = s[i];
            if (c != '\\') {
                out += c;
                continue;
            }
            if (++i + 1 > s.size() - 1) throw Error("dangling escape in string", line);
            switch (s[i]) {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': out += '\r'; break;
            case '0': out += '\0'; break;
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            default: throw Error(std::string("unknown escape \\") + s[i], line);
            }
        }
        return out;
    }
    if (!s.empty() && (s.front() == '"' || s.front() == '\''))
        throw Error("unterminated quoted string", line);
    return s;
}

Node scalarOrNull(const std::string& raw, int line) {
    std::string t = trim(raw);
    if (t.empty() || t == "~" || t == "null" || t == "Null" || t == "NULL") return Node();
    if (std::string("&*!|>@`").find(t[0]) != std::string::npos)
        throw Error("anchors, aliases, tags and block scalars are not supported", line);
    return Node::scalar(unquote(t, line), line);
}

// --- flow collections: [a, b] and {k: v} on one line ---

class FlowParser {
public:
    FlowParser(const std::string& s, int line) : m_s(s), m_line(line) {}

    Node parseValue() {
        skipWs();
        if (m_pos >= m_s.size()) throw Error("unexpected end of flow collection", m_line);
        char c = m_s[m_pos];
        if (c == '[') return parseSeq();
        if (c == '{') return parseMap();
        return scalarOrNull(readScalar(), m_line);
    }

    void expectEnd() {
        skipWs();
        if (m_pos != m_s.size()) throw Error("unexpected text after flow collection", m_line);
    }

private:
    const std::string& m_s;
    int m_line;
    size_t m_pos = 0;

    void skipWs() {
        while (m_pos < m_s.size() && (m_s[m_pos] == ' ' || m_s[m_pos] == '\t')) ++m_pos;
    }

    std::string readScalar() {
        skipWs();
        size_t start = m_pos;
        if (m_pos < m_s.size() && (m_s[m_pos] == '"' || m_s[m_pos] == '\'')) {
            char q = m_s[m_pos++];
            while (m_pos < m_s.size() && m_s[m_pos] != q) {
                if (m_s[m_pos] == '\\' && q == '"') ++m_pos;
                ++m_pos;
            }
            if (m_pos >= m_s.size()) throw Error("unterminated quoted string", m_line);
            ++m_pos;
            return m_s.substr(start, m_pos - start);
        }
        while (m_pos < m_s.size() && m_s[m_pos] != ',' && m_s[m_pos] != ']' &&
               m_s[m_pos] != '}' && !(m_s[m_pos] == ':' && m_pos + 1 < m_s.size() &&
                                      m_s[m_pos + 1] == ' '))
            ++m_pos;
        return m_s.substr(start, m_pos - start);
    }

    Node parseSeq() {
        Node n = Node::seq(m_line);
        ++m_pos;  // [
        skipWs();
        if (m_pos < m_s.size() && m_s[m_pos] == ']') {
            ++m_pos;
            return n;
        }
        for (;;) {
            n.push(parseValue());
            skipWs();
            if (m_pos >= m_s.size()) throw Error("missing ']'", m_line);
            if (m_s[m_pos] == ',') { ++m_pos; continue; }
            if (m_s[m_pos] == ']') { ++m_pos; return n; }
            throw Error("expected ',' or ']'", m_line);
        }
    }

    Node parseMap() {
        Node n = Node::map(m_line);
        ++m_pos;  // {
        skipWs();
        if (m_pos < m_s.size() && m_s[m_pos] == '}') {
            ++m_pos;
            return n;
        }
        for (;;) {
            std::string key = unquote(readScalar(), m_line);
            skipWs();
            if (m_pos >= m_s.size() || m_s[m_pos] != ':') throw Error("expected ':' in flow mapping", m_line);
            ++m_pos;
            n.add(key, parseValue());
            skipWs();
            if (m_pos >= m_s.size()) throw Error("missing '}'", m_line);
            if (m_s[m_pos] == ',') { ++m_pos; continue; }
            if (m_s[m_pos] == '}') { ++m_pos; return n; }
            throw Error("expected ',' or '}'", m_line);
        }
    }
};

Node parseInlineValue(const std::string& raw, int line) {
    std::string t = trim(raw);
    if (!t.empty() && (t.front() == '[' || t.front() == '{')) {
        FlowParser fp(t, line);
        Node n = fp.parseValue();
        fp.expectEnd();
        return n;
    }
    return scalarOrNull(t, line);
}

// --- block structure ---

class BlockParser {
public:
    explicit BlockParser(std::vector<Line> lines) : m_lines(std::move(lines)) {}

    Node parseDocument() {
        if (m_lines.empty()) return Node();
        Node n = parseBlock(m_lines[0].indent);
        if (m_pos < m_lines.size())
            throw Error("unexpected indentation", m_lines[m_pos].number);
        return n;
    }

private:
    std::vector<Line> m_lines;
    size_t m_pos = 0;

    static bool isSeqItem(const std::string& t) {
        return t == "-" || (t.size() >= 2 && t[0] == '-' && t[1] == ' ');
    }

    Node parseBlock(int indent) {
        const Line& first = m_lines[m_pos];
        if (first.indent != indent) throw Error("bad indentation", first.number);
        return isSeqItem(first.text) ? parseSeq(indent) : parseMap(indent);
    }

    // Value after "key:" or "-": inline text, or a nested block on the next lines.
    Node parseValueAfter(const std::string& rest, int parentIndent, int line) {
        if (!trim(rest).empty()) return parseInlineValue(rest, line);
        if (m_pos < m_lines.size() && m_lines[m_pos].indent > parentIndent)
            return parseBlock(m_lines[m_pos].indent);
        // A sequence may sit at the same indentation as its parent key.
        if (m_pos < m_lines.size() && m_lines[m_pos].indent == parentIndent &&
            isSeqItem(m_lines[m_pos].text))
            return parseSeq(parentIndent);
        return Node();
    }

    Node parseMap(int indent) {
        Node n = Node::map(m_lines[m_pos].number);
        while (m_pos < m_lines.size() && m_lines[m_pos].indent == indent &&
               !isSeqItem(m_lines[m_pos].text)) {
            Line l = m_lines[m_pos++];
            size_t colon = findKeyColon(l.text);
            if (colon == std::string::npos) throw Error("expected 'key: value'", l.number);
            std::string key = unquote(l.text.substr(0, colon), l.number);
            if (key.empty()) throw Error("empty key", l.number);
            Node value = parseValueAfter(l.text.substr(colon + 1), indent, l.number);
            n.add(key, std::move(value));
        }
        if (m_pos < m_lines.size() && m_lines[m_pos].indent > indent)
            throw Error("unexpected indentation", m_lines[m_pos].number);
        return n;
    }

    Node parseSeq(int indent) {
        Node n = Node::seq(m_lines[m_pos].number);
        while (m_pos < m_lines.size() && m_lines[m_pos].indent == indent &&
               isSeqItem(m_lines[m_pos].text)) {
            Line l = m_lines[m_pos];
            std::string rest = l.text.size() > 1 ? l.text.substr(2) : std::string();
            std::string trimmed = trim(rest);
            if (!trimmed.empty() && trimmed.front() != '[' && trimmed.front() != '{' &&
                findKeyColon(trimmed) != std::string::npos) {
                // "- key: value": the item is a mapping whose keys are indented
                // to the column after "- ".
                int itemIndent = indent + 2 + static_cast<int>(rest.find(trimmed));
                m_lines[m_pos] = Line{itemIndent, trimmed, l.number};
                n.push(parseMap(itemIndent));
            } else {
                ++m_pos;
                n.push(parseValueAfter(rest, indent, l.number));
            }
        }
        return n;
    }
};

} // namespace

Node parse(const std::string& text) {
    std::vector<Line> lines;
    std::istringstream in(text);
    std::string raw;
    int number = 0;
    while (std::getline(in, raw)) {
        ++number;
        std::string s = stripComment(raw);
        size_t indent = 0;
        while (indent < s.size() && s[indent] == ' ') ++indent;
        if (indent < s.size() && s[indent] == '\t') throw Error("tab used for indentation", number);
        std::string content = trim(s.substr(indent));
        if (content.empty()) continue;
        if (content == "---" && lines.empty()) continue;
        if (content == "---" || content == "...") throw Error("multiple documents are not supported", number);
        if (content[0] == '&' || content[0] == '*' || content[0] == '!' || content[0] == '|' ||
            content[0] == '>')
            throw Error("anchors, aliases, tags and block scalars are not supported", number);
        lines.push_back(Line{static_cast<int>(indent), content, number});
    }
    return BlockParser(std::move(lines)).parseDocument();
}

Node parseFile(const std::string& path) {
    std::ifstream f(path);
    if (!f) throw Error("cannot open " + path, 0);
    std::stringstream ss;
    ss << f.rdbuf();
    return parse(ss.str());
}

} // namespace userzfs::yaml
