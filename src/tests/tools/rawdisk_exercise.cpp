// rawdisk_exercise — drives libuserzfs's raw-disk device layer on a real
// disk: geometry, aligned and unaligned requests, patterns across the whole
// disk (first and last sectors included), flush, discard, out-of-range
// refusal, and read-back of everything written.
//
//   rawdisk_exercise --erase /dev/rdiskN        (macOS)
//   rawdisk_exercise --erase /dev/vdb           (Linux)
//
// It overwrites the disk. Run it only on a scratch disk inside a test VM
// (macvm), never on a development machine. It refuses a disk that has a
// mounted volume, and the disk that holds "/".

#include "platform/device.h"

#if defined(__APPLE__)
#include <sys/mount.h>
#include <sys/param.h>
#else
#include <mntent.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace userzfs;
using namespace userzfs::platform;

static int failures = 0;
static void check(bool ok, const std::string& what) {
    std::printf("%s - %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

// "/dev/rdisk4" -> "disk4"
static std::string diskName(const std::string& path) {
    std::string n = path.substr(path.rfind('/') + 1);
    if (n.rfind("rdisk", 0) == 0) n = n.substr(1);
    return n;
}

// True when a mounted file system lives on this disk or one of its
// partitions (macOS diskN / diskNsM; Linux vdb / vdb1, nvme0n1 / nvme0n1p1).
static bool sameDisk(const std::string& mountedDevice, const std::string& name) {
    std::string d = mountedDevice.substr(mountedDevice.rfind('/') + 1);
    if (d == name) return true;
    if (d.rfind(name, 0) != 0) return false;
    std::string rest = d.substr(name.size());
    if (rest.empty()) return true;
    if (rest[0] == 's' || rest[0] == 'p') rest = rest.substr(1);   // diskNsM, nvme0n1pM
    return !rest.empty() && rest.find_first_not_of("0123456789") == std::string::npos;
}

static bool diskInUse(const std::string& name, std::string& where) {
#if defined(__APPLE__)
    struct statfs* mounts = nullptr;
    int n = getmntinfo(&mounts, MNT_NOWAIT);
    for (int i = 0; i < n; ++i) {
        if (sameDisk(mounts[i].f_mntfromname, name)) {
            where = mounts[i].f_mntonname;
            return true;
        }
    }
    return false;
#else
    FILE* f = setmntent("/proc/self/mounts", "r");
    if (!f) return false;
    bool found = false;
    while (struct mntent* m = getmntent(f)) {
        if (sameDisk(m->mnt_fsname, name)) {
            where = m->mnt_dir;
            found = true;
            break;
        }
    }
    endmntent(f);
    return found;
#endif
}

static void fill(std::vector<uint8_t>& b, uint64_t seed) {
    std::mt19937_64 g(seed);
    for (size_t i = 0; i + 8 <= b.size(); i += 8) {
        uint64_t v = g();
        std::memcpy(&b[i], &v, 8);
    }
}

int main(int argc, char** argv) {
    if (argc != 3 || std::strcmp(argv[1], "--erase") != 0) {
        std::fprintf(stderr, "usage: rawdisk_exercise --erase /dev/rdiskN   (overwrites the disk)\n");
        return 2;
    }
    const std::string path = argv[2];
    if (path.rfind("/dev/", 0) != 0) {
        std::fprintf(stderr, "rawdisk_exercise: %s is not a device\n", path.c_str());
        return 2;
    }
    std::string where;
    if (diskInUse(diskName(path), where)) {
        std::fprintf(stderr, "rawdisk_exercise: refusing %s: a volume on it is mounted at %s\n", path.c_str(),
                     where.c_str());
        return 2;
    }

    auto opened = openDiskDevice(path);
    if (!opened) {
        std::fprintf(stderr, "rawdisk_exercise: %s: %s\n", path.c_str(), opened.error().message.c_str());
        return 1;
    }
    std::shared_ptr<Device> dev = *opened;
    const DeviceInfo& info = dev->info();
    const uint64_t ss = info.logicalSector;
    std::printf("# %s: %llu bytes, logical %u, physical %u, discard %s\n", path.c_str(),
                (unsigned long long)info.size, info.logicalSector, info.physicalSector,
                info.supportsDiscard ? "yes" : "no");
    check(info.kind == DeviceKind::Disk, "opened as a raw disk");
    check(info.size > 0 && info.size % ss == 0, "size is a whole number of sectors");
    check(ss == 512 || ss == 4096, "logical sector size is 512 or 4096");

    // Patterns at the start, the end and spread over the disk.
    const uint64_t chunk = 1 << 20;
    std::vector<uint64_t> offsets = {0, chunk, info.size - chunk - ss, info.size - ss};
    for (int i = 1; i <= 16; ++i) offsets.push_back((info.size / 17 * i) / ss * ss);
    std::sort(offsets.begin(), offsets.end());
    offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
    std::vector<std::vector<uint8_t>> written;
    bool wrote = true;
    for (size_t i = 0; i < offsets.size(); ++i) {
        // never overlap the next pattern, so each one can be checked on its own
        uint64_t next = i + 1 < offsets.size() ? offsets[i + 1] : info.size;
        uint64_t len = std::min<uint64_t>(chunk, next - offsets[i]);
        std::vector<uint8_t> b(len);
        fill(b, 0x75736572 + i);
        auto r = dev->write(offsets[i], b);
        if (!r) {
            wrote = false;
            std::printf("# write at %llu: %s\n", (unsigned long long)offsets[i], r.error().message.c_str());
        }
        written.push_back(std::move(b));
    }
    check(wrote, "patterns written at first sector, last sector and across the disk");
    check(dev->flush().ok(), "flush (F_FULLFSYNC)");

    // Re-open so the read-back cannot come from this process.
    dev.reset();
    auto again = openDiskDevice(path);
    check(again.ok(), "re-opened");
    if (!again) return 1;
    dev = *again;
    bool same = true;
    for (size_t i = 0; i < offsets.size(); ++i) {
        std::vector<uint8_t> b(written[i].size());
        auto r = dev->read(offsets[i], b);
        if (!r || b != written[i]) {
            same = false;
            std::printf("# mismatch at %llu\n", (unsigned long long)offsets[i]);
        }
    }
    check(same, "every pattern reads back identically after re-opening");

    // Large sequential I/O (throughput) in the middle of the disk.
    const uint64_t big = std::min<uint64_t>(256ull << 20, info.size / 4 / ss * ss);
    std::vector<uint8_t> buf(big), back(big);
    fill(buf, 42);
    const uint64_t mid = (info.size / 2) / ss * ss;
    auto t0 = std::chrono::steady_clock::now();
    bool ok = dev->write(mid, buf).ok() && dev->flush().ok();
    auto t1 = std::chrono::steady_clock::now();
    ok = ok && dev->read(mid, back).ok();
    auto t2 = std::chrono::steady_clock::now();
    auto mbs = [&](auto a, auto b) {
        return double(big) / 1048576.0 / std::chrono::duration<double>(b - a).count();
    };
    check(ok && back == buf, "sequential write and read of " + std::to_string(big >> 20) + " MiB");
    std::printf("# sequential: write+flush %.0f MB/s, read %.0f MB/s\n", mbs(t0, t1), mbs(t1, t2));

    // Requests the device must refuse.
    std::vector<uint8_t> one(ss);
    check(!dev->read(info.size, one).ok(), "read past the end is refused");
    check(!dev->write(info.size - ss / 2, one).ok(), "write crossing the end is refused");
    std::vector<uint8_t> odd(ss + 1);
    check(!dev->write(0, odd).ok(), "length that is not a whole number of sectors is refused");
    check(!dev->read(1, one).ok(), "unaligned offset is refused");

    // Discard (advisory): it must succeed; where supported the range reads as zeros.
    auto d = dev->discard(mid, chunk);
    check(d.ok(), "discard accepted");
    if (info.supportsDiscard) {
        std::vector<uint8_t> z(chunk);
        bool zeros = dev->read(mid, z).ok();
        size_t nz = 0;
        for (uint8_t c : z) nz += c != 0;
        std::printf("# after discard: %zu non-zero bytes in the range (%s)\n", nz, zeros ? "read ok" : "read failed");
    }

    Device::Stats st = dev->stats();
    check(st.reads > 0 && st.writes > 0 && st.flushes > 0, "device counters move");
    std::printf("# %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
