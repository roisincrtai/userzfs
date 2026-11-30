// test_platform_device.cpp — memory and file devices, the RAM disk registry.

#include "test.h"

#include "platform/device.h"

#include <algorithm>
#include <filesystem>
#include <unistd.h>
#include <vector>

using namespace userzfs::platform;
namespace fs = std::filesystem;

namespace {

fs::path tmpdir() {
    fs::path p = fs::temp_directory_path() / ("uzdev-" + std::to_string(::getpid()));
    fs::create_directories(p);
    return p;
}

std::vector<uint8_t> pattern(size_t n, uint8_t seed) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = uint8_t(i * 7 + seed);
    return v;
}

void exercise(Device& d) {
    const auto& i = d.info();
    auto a = pattern(8192, 1);
    CHECK(d.write(0, a).ok());
    CHECK(d.write(i.size - 4096, std::span<const uint8_t>(a.data(), 4096)).ok());
    std::vector<uint8_t> back(8192);
    CHECK(d.read(0, back).ok());
    CHECK(back == a);
    std::vector<uint8_t> tail(4096);
    CHECK(d.read(i.size - 4096, tail).ok());
    CHECK(std::equal(tail.begin(), tail.end(), a.begin()));
    CHECK(d.flush().ok());
    // Unaligned and out-of-range I/O is rejected.
    std::vector<uint8_t> odd(100);
    CHECK_EQ(d.read(0, odd).error().code, int(UZFS_EINVAL));
    CHECK_EQ(d.read(1, back).error().code, int(UZFS_EINVAL));
    CHECK_EQ(d.read(i.size, std::span<uint8_t>(back.data(), 512)).error().code, int(UZFS_EINVAL));
    auto st = d.stats();
    CHECK(st.writes >= 2 && st.bytesWritten >= 12288 && st.flushes >= 1);
}

} // namespace

TEST(memory_device_io_and_discard) {
    auto d = makeMemoryDevice("m0", 64ULL << 20, 512);
    CHECK(d->info().kind == DeviceKind::Memory);
    exercise(*d);
    // Fresh space reads as zeros; discard turns data back into zeros.
    std::vector<uint8_t> z(4096, 0xff);
    CHECK(d->read(32 << 20, z).ok());
    CHECK(std::all_of(z.begin(), z.end(), [](uint8_t b) { return b == 0; }));
    CHECK(d->discard(0, 1 << 20).ok());
    std::vector<uint8_t> r(8192, 0xff);
    CHECK(d->read(0, r).ok());
    CHECK(std::all_of(r.begin(), r.end(), [](uint8_t b) { return b == 0; }));
}

TEST(file_device_create_open_io) {
    fs::path p = tmpdir() / "vdev0.img";
    fs::remove(p);
    CHECK(!openFileDevice(p.string()).ok());                    // missing, no create size
    CHECK_EQ(createFileDevice(p.string(), 1000).error().code, int(UZFS_EINVAL));  // not a multiple of 512
    CHECK(createFileDevice(p.string(), 64ULL << 20).ok());
    CHECK_EQ(createFileDevice(p.string(), 64ULL << 20).error().code, int(UZFS_EIO));  // exists
    CHECK_EQ(fs::file_size(p), uintmax_t(64ULL << 20));
    auto d = openFileDevice(p.string());
    CHECK(d.ok());
    CHECK((*d)->info().kind == DeviceKind::File);
    exercise(**d);
    CHECK((*d)->discard(0, 1 << 20).ok());
    auto ro = openFileDevice(p.string(), 0, true);
    CHECK(ro.ok());
    std::vector<uint8_t> b(512);
    CHECK_EQ((*ro)->write(0, b).error().code, int(UZFS_EROFS));
    fs::remove_all(p.parent_path());
}

TEST(file_device_created_on_open) {
    fs::path p = tmpdir() / "sub" / "vdev1.img";
    auto d = openFileDevice(p.string(), 128ULL << 20);
    CHECK(d.ok());
    CHECK_EQ((*d)->info().size, 128ULL << 20);
    fs::remove_all(p.parent_path().parent_path());
}

TEST(ramdisk_registry) {
    auto& reg = DeviceRegistry::instance();
    reg.clear();
    CHECK(reg.createRamDisk("r0", 64ULL << 20).ok());
    CHECK(reg.createRamDisk("r1", 128ULL << 20, 4096).ok());
    CHECK_EQ(reg.createRamDisk("r0", 64ULL << 20).error().code, int(UZFS_EEXIST));
    CHECK_EQ(reg.createRamDisk("bad name", 64ULL << 20).error().code, int(UZFS_EINVAL));
    CHECK_EQ(reg.createRamDisk("tiny", 1 << 20).error().code, int(UZFS_EINVAL));
    CHECK_EQ(reg.createRamDisk("odd", 64ULL << 20, 1024).error().code, int(UZFS_EINVAL));
    CHECK_EQ(reg.ramDisks().size(), size_t(2));
    auto d = reg.open("ram:r1");
    CHECK(d.ok());
    CHECK_EQ((*d)->info().logicalSector, 4096u);
    CHECK_EQ(reg.destroyRamDisk("r1").error().code, int(UZFS_EBUSY));  // still open
    d = userzfs::Result<std::shared_ptr<Device>>(userzfs::makeError(UZFS_ENOENT, ""));
    CHECK(reg.destroyRamDisk("r1").ok());
    CHECK_EQ(reg.open("ram:r1").error().code, int(UZFS_ENOENT));
    CHECK_EQ(reg.destroyRamDisk("nope").error().code, int(UZFS_ENOENT));
    reg.clear();
    CHECK(reg.ramDisks().empty());
}
