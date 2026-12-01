// golden.h — loads a golden reference pool (testdata/golden/pools/<pool>/,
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
// `collection` names a folder of fixtures: <repo>/testdata/golden/<collection>
// ("pools": make-golden.sh; "fs-pools": the filesystem pools of
// make-native-fs.sh).
const GoldenPool& loadGolden(const std::string& name, const std::string& collection = "pools");
// Fresh RAM disks with a golden pool's images, named after `tag`, for tests
// that write (the shared copies of loadGolden stay untouched).
std::vector<std::string> loadGoldenCopy(const std::string& name, const std::string& tag, const std::string& collection = "pools");
// SHA-256 of bytes, lower-case hex.
std::string sha256Hex(const void* data, size_t size);

} // namespace uzt
