// golden_unpack — writes a golden pool's vdevs (src/tests/golden/pools/<pool>/
// vdevs/*.uzs, see golden/pack-golden.py) as sparse image files.
//
//   golden_unpack POOLDIR OUTDIR      -> OUTDIR/d0.img, d1.img, ...

#include <zlib.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static bool readFull(gzFile f, void* buf, size_t n) {
    auto* p = static_cast<uint8_t*>(buf);
    while (n > 0) {
        int got = gzread(f, p, unsigned(std::min<size_t>(n, 1 << 30)));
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

static int unpack(const std::string& in, const std::string& out) {
    gzFile f = gzopen(in.c_str(), "rb");
    if (!f) { std::fprintf(stderr, "golden_unpack: cannot open %s\n", in.c_str()); return 1; }
    int fd = ::open(out.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { std::perror(out.c_str()); return 1; }
    uint8_t w[8];
    if (!readFull(f, w, 8)) { std::fprintf(stderr, "golden_unpack: truncated %s\n", in.c_str()); return 1; }
    uint64_t size = le64(w);
    if (::ftruncate(fd, off_t(size)) != 0) { std::perror("ftruncate"); return 1; }
    std::vector<uint8_t> buf;
    for (;;) {
        if (!readFull(f, w, 8)) { std::fprintf(stderr, "golden_unpack: truncated %s\n", in.c_str()); return 1; }
        uint64_t off = le64(w);
        if (off == ~uint64_t(0)) break;
        if (!readFull(f, w, 8)) return 1;
        uint64_t len = le64(w);
        buf.resize(len);
        if (!readFull(f, buf.data(), len)) return 1;
        if (::pwrite(fd, buf.data(), len, off_t(off)) != ssize_t(len)) { std::perror("pwrite"); return 1; }
    }
    gzclose(f);
    ::close(fd);
    return 0;
}

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: golden_unpack POOLDIR OUTDIR\n");
        return 2;
    }
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(fs::path(argv[1]) / "vdevs"))
        if (e.path().extension() == ".uzs") files.push_back(e.path());
    std::sort(files.begin(), files.end());
    fs::create_directories(argv[2]);
    for (const auto& f : files) {
        std::string out = (fs::path(argv[2]) / f.stem()).string() + ".img";
        if (int rc = unpack(f.string(), out)) return rc;
        std::printf("%s\n", out.c_str());
    }
    return files.empty() ? 1 : 0;
}
