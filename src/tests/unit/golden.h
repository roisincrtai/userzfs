// golden.h — loads a golden reference pool (src/tests/golden/pools/<pool>/,
// made by stock ZFS, see golden/make-golden.sh) into sparse RAM disks.
#pragma once

#include <map>
#include <string>
#include <vector>

namespace uzt {

struct GoldenPool {
    std::string name;
    std::string dir;                          // .../golden/pools/<name>
    std::vector<std::string> devices;         // "ram:golden-<name>-d0", ...
    std::map<std::string, std::string> volumeSha256;   // "pool/vol" -> hex
    std::vector<std::vector<std::string>> zfsList;     // rows of zfs-list.tsv
    std::string zdbConfig;                    // zdb -C output
};

// Every golden pool name present in the source tree.
std::vector<std::string> goldenPools();
// Loads one (RAM disks are created once and reused). Fails the test on error.
const GoldenPool& loadGolden(const std::string& name);
// SHA-256 of bytes, lower-case hex.
std::string sha256Hex(const void* data, size_t size);

} // namespace uzt
