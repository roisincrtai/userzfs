// zfs_format.h — output of zpool/zfs results in the official tools' formats.
#pragma once

#include "json.h"

#include <string>
#include <vector>

namespace userzfs::cli {

// args = the command line after the group, e.g. {"list", "-H", "-o", "name,used"}.
void printZpool(const std::string& sub, const std::vector<std::string>& args, const json::Value& result);
void printZfs(const std::string& sub, const std::vector<std::string>& args, const json::Value& result);

// zfs-style size: 0B, 512B, 1.50K, 16.1M, 107G.
std::string niceNumber(unsigned long long v);

} // namespace userzfs::cli
