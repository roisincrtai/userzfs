// test_main.cpp — runs every registered test; optional argument filters by name.

#include "test.h"

#include <cstring>
#include <stdexcept>

namespace uzt {

std::vector<TestCase>& registry() {
    static std::vector<TestCase> r;
    return r;
}

struct Failure : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void fail(const char* file, int line, const std::string& msg) {
    throw Failure(std::string(file) + ":" + std::to_string(line) + ": " + msg);
}

} // namespace uzt

int main(int argc, char** argv) {
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int passed = 0, failed = 0;
    for (const auto& t : uzt::registry()) {
        if (filter && !std::strstr(t.name, filter)) continue;
        try {
            t.fn();
            ++passed;
            std::printf("PASS  %s\n", t.name);
        } catch (const std::exception& e) {
            ++failed;
            std::printf("FAIL  %s\n      %s\n", t.name, e.what());
        }
    }
    std::printf("\n%d passed, %d failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
