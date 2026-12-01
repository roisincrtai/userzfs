// cache_cli.h — userzfs_cli tunable and arcstat (cache_cli.cpp).
#pragma once

#include <string>
#include <vector>

namespace userzfs::cli {

// `group` is "tunable" or "arcstat"; `args` are the words after it.
// Returns the exit status.
int runCacheCommand(const std::string& socketPath, const std::string& group, const std::vector<std::string>& args,
                    bool jsonOut);

} // namespace userzfs::cli
