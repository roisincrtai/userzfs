// paths.cpp

#include "paths.h"

#include <climits>
#include <cstdint>
#include <filesystem>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace fs = std::filesystem;

namespace userzfs::paths {

std::string executableDir() {
    std::error_code ec;
#if defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::vector<char> buf(size + 1, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) != 0) return {};
    fs::path exe = fs::weakly_canonical(fs::path(buf.data()), ec);
#elif defined(__linux__)
    fs::path exe = fs::read_symlink("/proc/self/exe", ec);
#else
    fs::path exe;
#endif
    if (ec || exe.empty()) return {};
    return exe.parent_path().string();
}

std::string defaultConfigPath(const std::string& compiledDefault) {
    std::error_code ec;
    if (fs::exists(compiledDefault, ec)) return compiledDefault;
    std::string dir = executableDir();
    if (!dir.empty()) {
        fs::path candidate = fs::path(dir) / ".." / "etc" / "userzfs.yaml";
        if (fs::exists(candidate, ec)) return fs::weakly_canonical(candidate, ec).string();
    }
    return compiledDefault;
}

} // namespace userzfs::paths
