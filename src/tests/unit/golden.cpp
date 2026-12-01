// golden.cpp — see golden.h.  The .uzs format is written by golden/pack-golden.py.

#include "golden.h"
#include "test.h"

#include "codec/sha2.h"
#include "platform/device.h"

#include <zlib.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

namespace fs = std::filesystem;

namespace uzt {

static std::string poolsDir() { return uzt::sourceDir() + "/testdata/golden/pools"; }

std::vector<std::string> goldenPools() {
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(poolsDir(), ec))
        if (e.is_directory()) out.push_back(e.path().filename().string());
    std::sort(out.begin(), out.end());
    return out;
}

static std::string readText(const std::string& path) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static bool readFull(gzFile f, void* buf, size_t n) {
    auto* p = static_cast<uint8_t*>(buf);
    while (n > 0) {
        int chunk = int(std::min<size_t>(n, 1 << 30));
        int got = gzread(f, p, unsigned(chunk));
        if (got <= 0) return false;
        p += got;
        n -= size_t(got);
    }
    return true;
}

static uint64_t le64(const uint8_t* b) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = v << 8 | b[i];
    return v;
}

static void loadDevice(const std::string& file, const std::string& ramName) {
    auto& reg = userzfs::platform::DeviceRegistry::instance();
    if (reg.findRamDisk(ramName)) return;
    gzFile f = gzopen(file.c_str(), "rb");
    if (!f) fail(__FILE__, __LINE__, "cannot open " + file);
    uint8_t w[16];
    if (!readFull(f, w, 8)) fail(__FILE__, __LINE__, "truncated " + file);
    uint64_t size = le64(w);
    auto dev = reg.createRamDisk(ramName, size, 512);
    if (!dev) fail(__FILE__, __LINE__, "ram disk " + ramName + ": " + dev.error().message);
    std::vector<uint8_t> buf;
    for (;;) {
        if (!readFull(f, w, 8)) fail(__FILE__, __LINE__, "truncated " + file);
        uint64_t off = le64(w);
        if (off == ~uint64_t(0)) break;
        if (!readFull(f, w, 8)) fail(__FILE__, __LINE__, "truncated " + file);
        uint64_t len = le64(w);
        buf.resize(len);
        if (!readFull(f, buf.data(), len)) fail(__FILE__, __LINE__, "truncated " + file);
        auto r = (*dev)->write(off, buf);
        if (!r) fail(__FILE__, __LINE__, "writing " + ramName + ": " + r.error().message);
    }
    gzclose(f);
}

// A collection's folder: <repo>/testdata/golden/<collection> (binary
// fixtures live outside src/).
static std::string collectionDir(const std::string& collection) {
    return uzt::sourceDir() + "/testdata/golden/" + collection;
}

std::vector<std::string> loadGoldenCopy(const std::string& name, const std::string& tag, const std::string& collection) {
    const std::string dir = collectionDir(collection) + "/" + name;
    std::vector<std::string> files, out;
    for (const auto& e : fs::directory_iterator(dir + "/vdevs"))
        if (e.path().extension() == ".uzs") files.push_back(e.path().string());
    std::sort(files.begin(), files.end());
    for (const auto& file : files) {
        std::string ram = "golden-copy-" + tag + "-" + fs::path(file).stem().string();
        (void)userzfs::platform::DeviceRegistry::instance().destroyRamDisk(ram);
        loadDevice(file, ram);
        out.push_back(std::string(userzfs::platform::kRamPrefix) + ram);
    }
    return out;
}

const GoldenPool& loadGolden(const std::string& name, const std::string& collection) {
    static std::mutex mu;
    static std::map<std::string, GoldenPool> cache;
    std::lock_guard<std::mutex> lock(mu);
    auto it = cache.find(collection + "/" + name);
    if (it != cache.end()) return it->second;
    GoldenPool g;
    g.name = name;
    g.dir = collectionDir(collection) + "/" + name;
    if (!fs::is_directory(g.dir)) fail(__FILE__, __LINE__, "no golden pool " + name);
    std::vector<std::string> files;
    for (const auto& e : fs::directory_iterator(g.dir + "/vdevs"))
        if (e.path().extension() == ".uzs") files.push_back(e.path().string());
    std::sort(files.begin(), files.end());
    for (const auto& file : files) {
        std::string ram = "golden-" + name + "-" + fs::path(file).stem().string();
        loadDevice(file, ram);
        g.devices.push_back(std::string(userzfs::platform::kRamPrefix) + ram);
    }
    std::istringstream vols(readText(g.dir + "/volumes.sha256"));
    for (std::string line; std::getline(vols, line);) {
        auto sp = line.find("  ");
        if (sp != std::string::npos) g.volumeSha256[line.substr(sp + 2)] = line.substr(0, sp);
    }
    std::istringstream list(readText(g.dir + "/zfs-list.tsv"));
    for (std::string line; std::getline(list, line);) {
        std::vector<std::string> row;
        std::istringstream cols(line);
        for (std::string c; std::getline(cols, c, '\t');) row.push_back(c);
        g.zfsList.push_back(row);
    }
    g.zdbConfig = readText(g.dir + "/zdb-config.txt");
    return cache.emplace(collection + "/" + name, std::move(g)).first->second;
}

std::string sha256Hex(const void* data, size_t size) {
    userzfs::codec::Sha256 h;
    h.update(data, size);
    uint8_t digest[userzfs::codec::Sha256::kDigestSize];
    h.finish(digest);
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (uint8_t b : digest) { out += hex[b >> 4]; out += hex[b & 15]; }
    return out;
}

} // namespace uzt
