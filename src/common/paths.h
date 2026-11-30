// paths.h — locating files relative to the running executable.
#pragma once

#include <string>

namespace userzfs::paths {

// Directory containing the running executable, or "" if unknown.
std::string executableDir();

// The configuration file to use when none is given on the command line:
// `compiledDefault` if it exists, else <executable dir>/../etc/userzfs.yaml
// if that exists (a build tree or relocated install), else `compiledDefault`.
std::string defaultConfigPath(const std::string& compiledDefault);

} // namespace userzfs::paths
