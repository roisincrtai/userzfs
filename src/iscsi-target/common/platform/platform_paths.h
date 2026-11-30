// platform_paths.h — path helpers for the iSCSI target core inside userzfs.
//
// The daemon sets a state directory at startup; the target core derives its
// config and default disk paths from it. Nothing is created on disk here.

#ifndef PLATFORM_PATHS_H
#define PLATFORM_PATHS_H

#include <string>

namespace platform {

/// Sets the directory the target core uses for its state.
void setStateDirectory(const std::string& dir);

/// Returns the user's home directory.
std::string getHomeDirectory();

/// Returns the target core's config directory (the state directory).
std::string getConfigDirectory();

/// Returns the path of the target core's own config file (unused by userzfsd,
/// which configures the target from userzfs.yaml).
std::string getConfigFilePath();

/// Returns the default directory for file-backed disks.
std::string getDefaultDiskPath();

} // namespace platform

#endif // PLATFORM_PATHS_H
