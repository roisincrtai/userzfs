// json.h — small JSON value type for the userzfsd control protocol.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace userzfs::json {

class Value;
using Array = std::vector<Value>;
using Object = std::vector<std::pair<std::string, Value>>;  // keeps key order

class ParseError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class Value {
public:
    enum class Type { Null, Bool, Int, Double, String, Array, Object };

    Value() = default;
    Value(std::nullptr_t) {}
    Value(bool b) : m_v(b) {}
    Value(int i) : m_v(static_cast<int64_t>(i)) {}
    Value(unsigned i) : m_v(static_cast<int64_t>(i)) {}
    Value(long i) : m_v(static_cast<int64_t>(i)) {}
    Value(long long i) : m_v(static_cast<int64_t>(i)) {}
    Value(unsigned long i) : m_v(static_cast<int64_t>(i)) {}
    Value(unsigned long long i) : m_v(static_cast<int64_t>(i)) {}
    Value(double d) : m_v(d) {}
    Value(const char* s) : m_v(std::string(s)) {}
    Value(std::string s) : m_v(std::move(s)) {}
    Value(Array a) : m_v(std::make_shared<Array>(std::move(a))) {}
    Value(Object o) : m_v(std::make_shared<Object>(std::move(o))) {}

    static Value array() { return Value(Array{}); }
    static Value object() { return Value(Object{}); }

    Type type() const;
    bool isNull() const { return type() == Type::Null; }
    bool isBool() const { return type() == Type::Bool; }
    bool isNumber() const { return type() == Type::Int || type() == Type::Double; }
    bool isString() const { return type() == Type::String; }
    bool isArray() const { return type() == Type::Array; }
    bool isObject() const { return type() == Type::Object; }

    bool asBool(bool def = false) const;
    int64_t asInt(int64_t def = 0) const;
    double asDouble(double def = 0) const;
    const std::string& asString() const;  // "" if not a string

    const Array& items() const;      // empty if not an array
    const Object& members() const;   // empty if not an object

    // Object access. get() returns a Null value if the key is absent.
    const Value& get(const std::string& key) const;
    bool has(const std::string& key) const;
    Value& set(const std::string& key, Value v);  // object only; replaces or appends
    Value& push(Value v);                         // array only

    std::string dump(bool pretty = false) const;
    static Value parse(const std::string& text);

private:
    std::variant<std::monostate, bool, int64_t, double, std::string, std::shared_ptr<Array>,
                 std::shared_ptr<Object>>
        m_v;

    Array& mutableArray();
    Object& mutableObject();
    void dumpTo(std::string& out, bool pretty, int indent) const;
};

} // namespace userzfs::json
