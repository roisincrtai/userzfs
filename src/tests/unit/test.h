// test.h — minimal test harness for the userzfs unit tests.
#pragma once

#include <cstdlib>
#include <string>

namespace uzt {
// Project source root: $USERZFS_SOURCE_DIR when set (tests run from a staged
// copy on another machine), else the tree the tests were built from.
inline std::string sourceDir() {
    const char* e = std::getenv("USERZFS_SOURCE_DIR");
    return e && *e ? std::string(e) : std::string(USERZFS_SOURCE_DIR);
}
} // namespace uzt

#include <cstdio>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace uzt {

struct TestCase {
    const char* name;
    std::function<void()> fn;
};

std::vector<TestCase>& registry();
void fail(const char* file, int line, const std::string& msg);

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) { registry().push_back({name, std::move(fn)}); }
};

template <class A, class B>
std::string describeMismatch(const A& a, const B& b) {
    std::ostringstream os;
    os << "expected [" << b << "] got [" << a << "]";
    return os.str();
}

} // namespace uzt

#define UZT_CAT2(a, b) a##b
#define UZT_CAT(a, b) UZT_CAT2(a, b)
#define TEST(name)                                                                  \
    static void UZT_CAT(test_, name)();                                             \
    static uzt::Registrar UZT_CAT(reg_, name)(#name, UZT_CAT(test_, name));         \
    static void UZT_CAT(test_, name)()

#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) uzt::fail(__FILE__, __LINE__, "CHECK(" #cond ") failed");      \
    } while (0)

#define CHECK_EQ(actual, expected)                                                  \
    do {                                                                            \
        const auto _a = (actual);                                                   \
        const auto _b = (expected);                                                 \
        if (!(_a == _b)) uzt::fail(__FILE__, __LINE__, #actual ": " + uzt::describeMismatch(_a, _b)); \
    } while (0)

#define CHECK_THROWS(expr)                                                          \
    do {                                                                            \
        bool _threw = false;                                                        \
        try { (void)(expr); } catch (...) { _threw = true; }                        \
        if (!_threw) uzt::fail(__FILE__, __LINE__, "expected exception from " #expr); \
    } while (0)
