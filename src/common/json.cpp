// json.cpp — JSON value, serializer and parser (RFC 8259).

#include "json.h"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace userzfs::json {

Value::Type Value::type() const {
    switch (m_v.index()) {
    case 0: return Type::Null;
    case 1: return Type::Bool;
    case 2: return Type::Int;
    case 3: return Type::Double;
    case 4: return Type::String;
    case 5: return Type::Array;
    default: return Type::Object;
    }
}

bool Value::asBool(bool def) const {
    if (auto p = std::get_if<bool>(&m_v)) return *p;
    return def;
}

int64_t Value::asInt(int64_t def) const {
    if (auto p = std::get_if<int64_t>(&m_v)) return *p;
    if (auto p = std::get_if<double>(&m_v)) return static_cast<int64_t>(*p);
    return def;
}

double Value::asDouble(double def) const {
    if (auto p = std::get_if<double>(&m_v)) return *p;
    if (auto p = std::get_if<int64_t>(&m_v)) return static_cast<double>(*p);
    return def;
}

const std::string& Value::asString() const {
    static const std::string empty;
    if (auto p = std::get_if<std::string>(&m_v)) return *p;
    return empty;
}

const Array& Value::items() const {
    static const Array empty;
    if (auto p = std::get_if<std::shared_ptr<Array>>(&m_v)) return **p;
    return empty;
}

const Object& Value::members() const {
    static const Object empty;
    if (auto p = std::get_if<std::shared_ptr<Object>>(&m_v)) return **p;
    return empty;
}

Array& Value::mutableArray() {
    auto p = std::get_if<std::shared_ptr<Array>>(&m_v);
    if (!p) throw std::logic_error("json value is not an array");
    if (p->use_count() > 1) *p = std::make_shared<Array>(**p);  // copy on write
    return **p;
}

Object& Value::mutableObject() {
    auto p = std::get_if<std::shared_ptr<Object>>(&m_v);
    if (!p) throw std::logic_error("json value is not an object");
    if (p->use_count() > 1) *p = std::make_shared<Object>(**p);
    return **p;
}

const Value& Value::get(const std::string& key) const {
    static const Value null;
    for (const auto& [k, v] : members())
        if (k == key) return v;
    return null;
}

bool Value::has(const std::string& key) const {
    for (const auto& [k, v] : members())
        if (k == key) return true;
    return false;
}

Value& Value::set(const std::string& key, Value v) {
    Object& o = mutableObject();
    for (auto& [k, existing] : o)
        if (k == key) {
            existing = std::move(v);
            return existing;
        }
    o.emplace_back(key, std::move(v));
    return o.back().second;
}

Value& Value::push(Value v) {
    Array& a = mutableArray();
    a.push_back(std::move(v));
    return a.back();
}

// ---------------------------------------------------------------------------
// Serializer

namespace {

void escapeString(std::string& out, const std::string& s) {
    out += '"';
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out += static_cast<char>(c);
            }
        }
    }
    out += '"';
}

void newline(std::string& out, bool pretty, int indent) {
    if (!pretty) return;
    out += '\n';
    out.append(static_cast<size_t>(indent) * 2, ' ');
}

} // namespace

void Value::dumpTo(std::string& out, bool pretty, int indent) const {
    switch (type()) {
    case Type::Null: out += "null"; break;
    case Type::Bool: out += asBool() ? "true" : "false"; break;
    case Type::Int: out += std::to_string(asInt()); break;
    case Type::Double: {
        double d = asDouble();
        if (!std::isfinite(d)) {
            out += "null";
        } else {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%.17g", d);
            out += buf;
        }
        break;
    }
    case Type::String: escapeString(out, asString()); break;
    case Type::Array: {
        const Array& a = items();
        out += '[';
        for (size_t i = 0; i < a.size(); ++i) {
            if (i) out += ',';
            newline(out, pretty, indent + 1);
            a[i].dumpTo(out, pretty, indent + 1);
        }
        if (!a.empty()) newline(out, pretty, indent);
        out += ']';
        break;
    }
    case Type::Object: {
        const Object& o = members();
        out += '{';
        for (size_t i = 0; i < o.size(); ++i) {
            if (i) out += ',';
            newline(out, pretty, indent + 1);
            escapeString(out, o[i].first);
            out += pretty ? ": " : ":";
            o[i].second.dumpTo(out, pretty, indent + 1);
        }
        if (!o.empty()) newline(out, pretty, indent);
        out += '}';
        break;
    }
    }
}

std::string Value::dump(bool pretty) const {
    std::string out;
    dumpTo(out, pretty, 0);
    return out;
}

// ---------------------------------------------------------------------------
// Parser

namespace {

class Parser {
public:
    explicit Parser(const std::string& s) : m_s(s) {}

    Value parseDocument() {
        Value v = parseValue(0);
        skipWs();
        if (m_pos != m_s.size()) fail("trailing characters");
        return v;
    }

private:
    const std::string& m_s;
    size_t m_pos = 0;
    static constexpr int kMaxDepth = 64;

    [[noreturn]] void fail(const std::string& msg) {
        throw ParseError("json: " + msg + " at offset " + std::to_string(m_pos));
    }

    void skipWs() {
        while (m_pos < m_s.size() &&
               (m_s[m_pos] == ' ' || m_s[m_pos] == '\t' || m_s[m_pos] == '\n' || m_s[m_pos] == '\r'))
            ++m_pos;
    }

    bool consume(const char* lit) {
        size_t n = std::char_traits<char>::length(lit);
        if (m_s.compare(m_pos, n, lit) == 0) {
            m_pos += n;
            return true;
        }
        return false;
    }

    Value parseValue(int depth) {
        if (depth > kMaxDepth) fail("nesting too deep");
        skipWs();
        if (m_pos >= m_s.size()) fail("unexpected end");
        char c = m_s[m_pos];
        if (c == '{') return parseObject(depth);
        if (c == '[') return parseArray(depth);
        if (c == '"') return Value(parseString());
        if (consume("true")) return Value(true);
        if (consume("false")) return Value(false);
        if (consume("null")) return Value();
        if (c == '-' || (c >= '0' && c <= '9')) return parseNumber();
        fail("unexpected character");
    }

    Value parseNumber() {
        size_t start = m_pos;
        bool isDouble = false;
        if (m_s[m_pos] == '-') ++m_pos;
        while (m_pos < m_s.size()) {
            char c = m_s[m_pos];
            if (c >= '0' && c <= '9') {
                ++m_pos;
            } else if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') {
                isDouble = true;
                ++m_pos;
            } else {
                break;
            }
        }
        std::string text = m_s.substr(start, m_pos - start);
        char* end = nullptr;
        if (!isDouble) {
            errno = 0;
            long long v = std::strtoll(text.c_str(), &end, 10);
            if (*end == '\0' && errno == 0) return Value(v);
        }
        double d = std::strtod(text.c_str(), &end);
        if (*end != '\0') fail("bad number");
        return Value(d);
    }

    static void appendUtf8(std::string& out, uint32_t cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    uint32_t parseHex4() {
        if (m_pos + 4 > m_s.size()) fail("short \\u escape");
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = m_s[m_pos++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= c - '0';
            else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
            else fail("bad \\u escape");
        }
        return v;
    }

    std::string parseString() {
        ++m_pos;  // opening quote
        std::string out;
        for (;;) {
            if (m_pos >= m_s.size()) fail("unterminated string");
            char c = m_s[m_pos++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20) fail("control character in string");
            if (c != '\\') {
                out += c;
                continue;
            }
            if (m_pos >= m_s.size()) fail("unterminated escape");
            char e = m_s[m_pos++];
            switch (e) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                uint32_t cp = parseHex4();
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    if (!consume("\\u")) fail("unpaired surrogate");
                    uint32_t lo = parseHex4();
                    if (lo < 0xDC00 || lo > 0xDFFF) fail("bad surrogate pair");
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                appendUtf8(out, cp);
                break;
            }
            default: fail("unknown escape");
            }
        }
    }

    Value parseArray(int depth) {
        ++m_pos;
        Array a;
        skipWs();
        if (m_pos < m_s.size() && m_s[m_pos] == ']') {
            ++m_pos;
            return Value(std::move(a));
        }
        for (;;) {
            a.push_back(parseValue(depth + 1));
            skipWs();
            if (m_pos >= m_s.size()) fail("unterminated array");
            if (m_s[m_pos] == ',') { ++m_pos; continue; }
            if (m_s[m_pos] == ']') { ++m_pos; return Value(std::move(a)); }
            fail("expected ',' or ']'");
        }
    }

    Value parseObject(int depth) {
        ++m_pos;
        Object o;
        skipWs();
        if (m_pos < m_s.size() && m_s[m_pos] == '}') {
            ++m_pos;
            return Value(std::move(o));
        }
        for (;;) {
            skipWs();
            if (m_pos >= m_s.size() || m_s[m_pos] != '"') fail("expected key");
            std::string key = parseString();
            skipWs();
            if (m_pos >= m_s.size() || m_s[m_pos] != ':') fail("expected ':'");
            ++m_pos;
            o.emplace_back(std::move(key), parseValue(depth + 1));
            skipWs();
            if (m_pos >= m_s.size()) fail("unterminated object");
            if (m_s[m_pos] == ',') { ++m_pos; continue; }
            if (m_s[m_pos] == '}') { ++m_pos; return Value(std::move(o)); }
            fail("expected ',' or '}'");
        }
    }
};

} // namespace

Value Value::parse(const std::string& text) { return Parser(text).parseDocument(); }

} // namespace userzfs::json
