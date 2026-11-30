// platform_paths.cpp — POSIX implementation for userzfs.

#include "platform_paths.h"

#include <cstdlib>
#include <mutex>
#include <pwd.h>
#include <unistd.h>

namespace platform {

namespace {
std::mutex g_mutex;
std::string g_stateDir;
}

void setStateDirectory(const std::string& dir) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_stateDir = dir;
}

std::string getHomeDirectory() {
    if (struct passwd* pw = getpwuid(getuid()); pw && pw->pw_dir) return pw->pw_dir;
    const char* env = std::getenv("HOME");
    return env ? env : "/tmp";
}

std::string getConfigDirectory() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_stateDir.empty() ? std::string("/var/lib/userzfs") : g_stateDir;
}

std::string getConfigFilePath() {
    return getConfigDirectory() + "/iscsi_target.json";
}

std::string getDefaultDiskPath() {
    return getConfigDirectory() + "/disks";
}

} // namespace platform
