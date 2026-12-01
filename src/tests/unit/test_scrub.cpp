// test_scrub.cpp — scrub (S22) and trim (S23) of writable pools on RAM disks
// and files: damaged mirror children, raidz columns and DVA copies are found
// and repaired, a second scrub is clean, contents stay intact; pause, resume,
// cancel, resume after import; trim deallocates free space only.  All test
// names start with "scrub_" or "trim_".

#include "test.h"

#include "dsl/history.h"
#include "dsl/writable_pool.h"
#include "platform/device.h"
#include "pool/pool_reader.h"
#include "pool/pool_writer.h"
#include "scan/scrub.h"
#include "scan/trim.h"
#include "scan/verify.h"
#include "space/space_manager.h"
#include "vdev/label.h"
#include "write/object_writer.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <random>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

using namespace userzfs;

namespace {

platform::DeviceRegistry& registry() { return platform::DeviceRegistry::instance(); }

std::vector<std::string> ramDisks(const std::string& tag, size_t count, uint64_t size = 128ULL << 20) {
    std::vector<std::string> specs;
    for (size_t i = 0; i < count; ++i) {
        const std::string name = "sc-" + tag + "-" + std::to_string(i);
        (void)registry().destroyRamDisk(name);
        CHECK(registry().createRamDisk(name, size, 512).ok());
        specs.push_back("ram:" + name);
    }
    return specs;
}

void dropRamDisks(const std::vector<std::string>& specs) {
    for (const auto& s : specs)
        if (s.rfind("ram:", 0) == 0) (void)registry().destroyRamDisk(s.substr(4));
}

std::vector<uint8_t> randomBytes(size_t n, uint32_t seed) {
    std::mt19937_64 rng(seed);
    std::vector<uint8_t> d(n);
    for (size_t i = 0; i < n; i += 8) {
        uint64_t v = rng();
        std::memcpy(d.data() + i, &v, std::min<size_t>(8, n - i));
    }
    return d;
}

// Overwrites [4 MiB + from, 4 MiB + from + len) of a RAM disk with garbage.
void scribble(const std::string& spec, uint64_t from, uint64_t len, uint32_t seed) {
    auto dev = registry().findRamDisk(spec.substr(4));
    CHECK(dev != nullptr);
    if (!dev) return;
    auto junk = randomBytes(size_t(len), seed);
    CHECK(dev->write(vdev::kDataAreaStart + from, junk).ok());
}

std::unique_ptr<dsl::WritablePool> makePool(const std::string& name, const std::vector<pool::TopLevelSpec>& tops) {
    dsl::CreateOptions o;
    o.name = name;
    o.tops = tops;
    auto p = dsl::WritablePool::create(o);
    if (!p) {
        uzt::fail(__FILE__, __LINE__, "create " + name + ": " + p.error().message);
        return nullptr;
    }
    return std::move(*p);
}

std::unique_ptr<dsl::WritablePool> reopen(const std::vector<std::string>& specs) {
    auto pools = pool::findPools(pool::readLabels(specs));
    if (pools.size() != 1) {
        uzt::fail(__FILE__, __LINE__, "expected one pool, found " + std::to_string(pools.size()));
        return nullptr;
    }
    auto p = dsl::WritablePool::open(pools[0]);
    if (!p) {
        uzt::fail(__FILE__, __LINE__, "open: " + p.error().message);
        return nullptr;
    }
    return std::move(*p);
}

void writeVolume(dsl::WritablePool& p, const std::string& name, const std::vector<uint8_t>& img, uint32_t vbs = 16384) {
    CHECK(p.createVolume(name, img.size(), vbs).ok());
    auto v = p.openVolume(name, false);
    CHECK(v.ok());
    if (!v) return;
    CHECK((*v)->write(0, img).ok());
    CHECK((*v)->flush().ok());
}

bool volumeEquals(dsl::WritablePool& p, const std::string& name, const std::vector<uint8_t>& img) {
    auto v = p.openVolume(name, true);
    if (!v) return false;
    std::vector<uint8_t> got(img.size());
    if (!(*v)->read(0, got)) return false;
    return got == img;
}

scan::ScanStatus scrubAndWait(dsl::WritablePool& p) {
    auto r = p.scanEngine().start();
    if (!r) uzt::fail(__FILE__, __LINE__, "scrub start: " + r.error().message);
    CHECK(p.scanEngine().wait(120000));
    return p.scanEngine().status();
}

uint64_t cksumErrors(dsl::WritablePool& p) {
    uint64_t n = 0;
    for (const auto& [g, c] : p.scanEngine().counters()) n += c.cksum + c.read;
    return n;
}

bool historyHas(dsl::WritablePool& p, const std::string& internal, const std::string& detailPrefix = "") {
    auto h = p.history();
    if (!h) return false;
    for (const auto& r : *h)
        if (r.getString(dsl::history::kInternalName) == internal &&
            r.getString(dsl::history::kInternalStr).value_or("").rfind(detailPrefix, 0) == 0)
            return true;
    return false;
}

// The redundant layouts: damage, scrub, repair, clean second scrub.
void repairScenario(const std::string& tag, const std::string& type, size_t n, const std::vector<size_t>& damaged) {
    auto disks = ramDisks(tag, n);
    {
        auto p = makePool("sc" + tag, {{type, disks}});
        if (!p) { dropRamDisks(disks); return; }
        const auto img = randomBytes(8 << 20, 7);
        writeVolume(*p, "sc" + tag + "/vol", img);
        CHECK(p->sync().ok());

        // A clean scrub first: nothing to repair.
        auto s0 = scrubAndWait(*p);
        CHECK_EQ(s0.phys.state(), uint64_t(scan::kStateFinished));
        CHECK_EQ(s0.phys.repaired(), uint64_t(0));
        CHECK_EQ(s0.phys.errors(), uint64_t(0));
        CHECK(s0.phys.examined() > 0);

        for (size_t i = 0; i < damaged.size(); ++i) scribble(disks[damaged[i]], 0, 24 << 20, uint32_t(100 + i));
        auto s1 = scrubAndWait(*p);
        CHECK_EQ(s1.phys.state(), uint64_t(scan::kStateFinished));
        CHECK(s1.phys.repaired() > 0);
        CHECK_EQ(s1.phys.errors(), uint64_t(0));
        CHECK_EQ(s1.errlogEntries, uint64_t(0));
        CHECK(cksumErrors(*p) > 0);
        CHECK(volumeEquals(*p, "sc" + tag + "/vol", img));

        p->scanEngine().clearCounters(0);
        CHECK_EQ(cksumErrors(*p), uint64_t(0));
        auto s2 = scrubAndWait(*p);
        CHECK_EQ(s2.phys.repaired(), uint64_t(0));
        CHECK_EQ(s2.phys.errors(), uint64_t(0));
        CHECK_EQ(cksumErrors(*p), uint64_t(0));
        CHECK(historyHas(*p, "scan setup", "func=1 mintxg=0"));
        CHECK(historyHas(*p, "scan done", "errors=0"));
        auto inv = p->checkInvariants();
        CHECK(inv.ok() && inv->empty());
        CHECK(p->exportPool().ok());
    }
    // The finished record survives export and import (S22 §5.1).
    auto q = reopen(disks);
    if (q) {
        auto st = q->scanEngine().status();
        CHECK(st.present);
        CHECK_EQ(st.phys.function(), uint64_t(scan::kFuncScrub));
        CHECK_EQ(st.phys.state(), uint64_t(scan::kStateFinished));
        CHECK(st.lastScrubbedTxg > 0);
        CHECK_EQ(st.lastScrubbedTxg, st.phys.upper());
        CHECK(!q->scanEngine().running());
        CHECK(q->exportPool().ok());
    }
    dropRamDisks(disks);
}

// Finds the 512-byte-aligned device offset holding `needle` (first 512 bytes).
int64_t findOnDevice(platform::Device& dev, const std::vector<uint8_t>& needle) {
    const uint64_t chunk = 1 << 20;
    std::vector<uint8_t> buf(chunk);
    for (uint64_t off = 0; off + chunk <= dev.info().size; off += chunk) {
        if (!dev.read(off, buf)) return -1;
        for (uint64_t i = 0; i + 512 <= chunk; i += 512)
            if (std::memcmp(buf.data() + i, needle.data(), 512) == 0) return int64_t(off + i);
    }
    return -1;
}

} // namespace

TEST(scrub_mirror_repairs_child) { repairScenario("mir", "mirror", 2, {0}); }
TEST(scrub_mirror3_repairs_two_children) { repairScenario("mir3", "mirror", 3, {0, 2}); }
TEST(scrub_raidz1_repairs_column) { repairScenario("rz1", "raidz1", 3, {1}); }
TEST(scrub_raidz2_repairs_one_column) { repairScenario("rz2a", "raidz2", 4, {2}); }
TEST(scrub_raidz2_repairs_two_columns) { repairScenario("rz2b", "raidz2", 5, {0, 3}); }

TEST(scrub_unrecoverable_block_is_logged) {
    auto disks = ramDisks("bad", 1);
    auto p = makePool("scbad", {{"disk", disks}});
    if (!p) { dropRamDisks(disks); return; }
    auto img = randomBytes(4 << 20, 9);
    writeVolume(*p, "scbad/vol", img);
    CHECK(p->sync().ok());
    // Damage one data block of the volume (found by its contents).
    std::vector<uint8_t> needle(img.begin() + (1 << 20), img.begin() + (1 << 20) + 512);
    auto dev = registry().findRamDisk(disks[0].substr(4));
    const int64_t at = findOnDevice(*dev, needle);
    CHECK(at > 0);
    if (at > 0) {
        auto junk = randomBytes(512, 3);
        CHECK(dev->write(uint64_t(at), junk).ok());
    }
    auto s = scrubAndWait(*p);
    CHECK_EQ(s.phys.state(), uint64_t(scan::kStateFinished));
    CHECK_EQ(s.phys.errors(), uint64_t(1));
    CHECK_EQ(s.phys.repaired(), uint64_t(0));
    CHECK_EQ(s.errlogEntries, uint64_t(1));
    CHECK(!s.errlog.empty() && s.errlog[0] == "scbad/vol:<0x1>");
    CHECK(historyHas(*p, "scan done", "errors=1"));
    // The block stays unreadable; a second scrub finds it again; the error
    // log keeps it (rotation: the scrub log became the last log).
    auto s2 = scrubAndWait(*p);
    CHECK_EQ(s2.phys.errors(), uint64_t(1));
    CHECK_EQ(s2.errlogEntries, uint64_t(1));
    CHECK(p->exportPool().ok());
    auto q = reopen(disks);
    if (q) {
        CHECK_EQ(q->scanEngine().status().errlogEntries, uint64_t(1));
        CHECK(q->exportPool().ok());
    }
    dropRamDisks(disks);
}

TEST(scrub_dva_copy_repaired) {
    // Two single-device top-level vdevs; one block with two copies (S22
    // §5.6 rule 4): the damaged copy is rewritten from the good one.
    auto disks = ramDisks("dva", 2, 96ULL << 20);
    auto tree = pool::buildNewTree({{"disk", {disks[0]}}, {"disk", {disks[1]}}}, 9, true);
    CHECK(tree.ok());
    if (!tree) { dropRamDisks(disks); return; }
    auto space = space::SpaceManager::forNewPool(*tree->root);
    CHECK(space.ok());
    write::BlockWriter writer(*tree->root, **space);
    write::BlockWriter::Params prm;
    prm.type = 1;          // object directory contents: metadata
    prm.copies = 2;
    auto data = randomBytes(8192, 21);
    auto bp = writer.write(data, prm, 4);
    CHECK(bp.ok());
    if (!bp) { dropRamDisks(disks); return; }
    CHECK_EQ(bp->copies(), 2);
    const format::Dva d0 = bp->dva[0];
    auto leaf0 = tree->root->children()[d0.vdev]->device();
    auto junk = randomBytes(4096, 5);
    CHECK(leaf0->write(vdev::kDataAreaStart + d0.offset, junk).ok());

    scan::VerifyContext ctx;
    ctx.root = tree->root.get();
    uint64_t repairedBytes = 0, counted = 0;
    ctx.countError = [&](uint64_t, const std::string&, scan::ErrorKind, uint64_t, uint64_t) { ++counted; };
    ctx.applyRepairs = [&](std::vector<scan::RepairWrite>& ws) {
        for (auto& w : ws) {
            auto r = w.viaDva ? w.target->writeDva(w.dva, w.data) : w.target->writeLeaf(w.offset, w.data);
            CHECK(r.ok());
            repairedBytes += w.bytes;
        }
        return true;
    };
    auto out = scan::verifyBlock(ctx, *bp, true);
    CHECK(out.good);
    CHECK(out.logical == data);
    CHECK(repairedBytes >= 8192);
    CHECK(counted >= 1);
    std::vector<uint8_t> back(8192);
    CHECK(leaf0->read(vdev::kDataAreaStart + d0.offset, back).ok());
    CHECK(back == data);
    // A second verification finds nothing to repair.
    repairedBytes = counted = 0;
    auto again = scan::verifyBlock(ctx, *bp, false);
    CHECK(again.good);
    CHECK_EQ(repairedBytes, uint64_t(0));
    CHECK_EQ(counted, uint64_t(0));
    dropRamDisks(disks);
}

TEST(scrub_pause_resume_cancel) {
    auto disks = ramDisks("pause", 2);
    {
        auto p = makePool("scpause", {{"mirror", disks}});
        if (!p) { dropRamDisks(disks); return; }
        const auto img = randomBytes(8 << 20, 11);
        writeVolume(*p, "scpause/vol", img, 4096);
        CHECK(p->sync().ok());
        auto& eng = p->scanEngine();
        eng.setBlockDelayForTesting(2000);
        CHECK(eng.start().ok());
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(eng.running());
        CHECK(!eng.start().ok());          // already scrubbing
        CHECK(eng.pause().ok());
        CHECK(!eng.running());
        auto st = eng.status();
        CHECK(st.active && st.paused);
        CHECK(st.pausedSince > 0);
        CHECK(!eng.pause().ok());          // already paused
        CHECK(eng.wait(1));                // a paused scrub does not count as running
        // Resume, then cancel.
        CHECK(eng.start().ok());
        CHECK(eng.running());
        CHECK(!eng.status().paused);
        CHECK(eng.cancel().ok());
        st = eng.status();
        CHECK_EQ(st.phys.state(), uint64_t(scan::kStateCanceled));
        CHECK(st.phys.endTime() > 0);
        CHECK_EQ(st.phys.queue(), uint64_t(0));
        CHECK(historyHas(*p, "scan cancelled"));
        CHECK(!eng.cancel().ok());         // nothing to cancel
        CHECK(!eng.pause().ok());

        // Paused across export and import: still paused, not running.
        CHECK(eng.start().ok());
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        CHECK(eng.pause().ok());
        CHECK(p->exportPool().ok());
    }
    {
        auto q = reopen(disks);
        if (!q) { dropRamDisks(disks); return; }
        auto st = q->scanEngine().status();
        CHECK(st.active && st.paused);
        CHECK(!q->scanEngine().running());
        // Resumed: runs to the end.
        auto fin = scrubAndWait(*q);
        CHECK_EQ(fin.phys.state(), uint64_t(scan::kStateFinished));
        CHECK_EQ(fin.phys.flags() & scan::kFlagPaused, uint64_t(0));
        // A running scrub across export: resumed automatically at import.
        q->scanEngine().setBlockDelayForTesting(2000);
        CHECK(q->scanEngine().start().ok());
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        CHECK(q->exportPool().ok());
    }
    {
        auto r = reopen(disks);
        if (!r) { dropRamDisks(disks); return; }
        CHECK(r->scanEngine().running() || r->scanEngine().status().phys.state() == scan::kStateFinished);
        CHECK(r->scanEngine().wait(120000));
        auto st = r->scanEngine().status();
        CHECK_EQ(st.phys.state(), uint64_t(scan::kStateFinished));
        CHECK_EQ(st.phys.errors(), uint64_t(0));
        CHECK(r->exportPool().ok());
    }
    dropRamDisks(disks);
}

TEST(scrub_while_writing) {
    // The pool keeps writing (and freeing) during the scrub: no false errors,
    // and every repair lands only on the frozen blocks (S22 §5.6 rule 6).
    auto disks = ramDisks("busy", 2);
    auto p = makePool("scbusy", {{"mirror", disks}});
    if (!p) { dropRamDisks(disks); return; }
    auto img = randomBytes(8 << 20, 13);
    writeVolume(*p, "scbusy/vol", img, 4096);
    CHECK(p->sync().ok());
    scribble(disks[1], 0, 16 << 20, 77);
    p->scanEngine().setBlockDelayForTesting(200);
    CHECK(p->scanEngine().start().ok());
    {
        auto v = p->openVolume("scbusy/vol", false);
        CHECK(v.ok());
        std::mt19937_64 rng(5);
        for (int i = 0; i < 40 && v; ++i) {
            const uint64_t len = 4096 * (1 + rng() % 8), off = (rng() % ((img.size() - len) / 4096)) * 4096;
            auto d = randomBytes(size_t(len), uint32_t(rng()));
            CHECK((*v)->write(off, d).ok());
            std::memcpy(img.data() + off, d.data(), len);
            if (i % 5 == 0) CHECK((*v)->flush().ok());
        }
        if (v) CHECK((*v)->flush().ok());
    }
    p->scanEngine().setBlockDelayForTesting(0);
    CHECK(p->scanEngine().wait(120000));
    auto st = p->scanEngine().status();
    CHECK_EQ(st.phys.state(), uint64_t(scan::kStateFinished));
    CHECK_EQ(st.phys.errors(), uint64_t(0));
    CHECK(volumeEquals(*p, "scbusy/vol", img));
    p->scanEngine().clearCounters(0);
    auto s2 = scrubAndWait(*p);
    CHECK_EQ(s2.phys.errors(), uint64_t(0));
    CHECK_EQ(s2.phys.repaired(), uint64_t(0));
    CHECK(volumeEquals(*p, "scbusy/vol", img));
    auto inv = p->checkInvariants();
    CHECK(inv.ok() && inv->empty());
    CHECK(p->exportPool().ok());
    dropRamDisks(disks);
}

TEST(trim_file_vdev_releases_space) {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("uzfs-trim-" + std::to_string(::getpid()));
    fs::create_directories(dir);
    const std::string file = (dir / "d0.img").string();
    std::error_code ec;
    fs::remove(file, ec);
    CHECK(platform::createFileDevice(file, 128ULL << 20).ok());
    auto blocks = [&] {
        struct stat st {};
        ::stat(file.c_str(), &st);
        return uint64_t(st.st_blocks) * 512;
    };
    const auto keep = randomBytes(2 << 20, 31);
    {
        auto p = makePool("trimf", {{"disk", {file}}});
        if (!p) { fs::remove_all(dir, ec); return; }
        writeVolume(*p, "trimf/big", randomBytes(32 << 20, 30), 131072);
        writeVolume(*p, "trimf/keep", keep);
        CHECK(p->sync().ok());
        CHECK(p->destroyVolume("trimf/big").ok());
        // Let the freed space leave the deferred window (S16 §5.5.2).
        for (int i = 0; i < 4; ++i) {
            auto v = p->openVolume("trimf/keep", false);
            CHECK(v.ok());
            if (v) {
                std::vector<uint8_t> same(keep.begin(), keep.begin() + 4096);
                CHECK((*v)->write(0, same).ok());
                CHECK((*v)->flush().ok());
            }
        }
        const uint64_t before = blocks();
        CHECK(before > (30ull << 20));
        CHECK(p->trimEngine().start({}, {}).ok());
        CHECK(p->trimEngine().wait(120000));
        const uint64_t after = blocks();
        CHECK(after + (24ull << 20) < before);
        auto st = p->trimEngine().status();
        CHECK_EQ(st.size(), size_t(1));
        if (!st.empty()) {
            CHECK_EQ(st[0].state, uint64_t(scan::kTrimComplete));
            CHECK(st[0].actionTime > 0);
            CHECK(st[0].nextOffset > vdev::kDataAreaStart);
            CHECK(st[0].bytesDone >= (24ull << 20));
        }
        CHECK(volumeEquals(*p, "trimf/keep", keep));
        CHECK(historyHas(*p, "trim", "vdev=" + file + " activated"));
        CHECK(historyHas(*p, "trim", "vdev=" + file + " complete"));
        auto s = scrubAndWait(*p);   // nothing allocated was touched
        CHECK_EQ(s.phys.errors(), uint64_t(0));
        CHECK_EQ(s.phys.repaired(), uint64_t(0));
        CHECK(p->exportPool().ok());
    }
    {
        auto q = reopen({file});
        if (q) {
            auto st = q->trimEngine().status();
            CHECK(!st.empty() && st[0].state == scan::kTrimComplete);
            CHECK(volumeEquals(*q, "trimf/keep", keep));
            CHECK(q->exportPool().ok());
        }
    }
    fs::remove_all(dir, ec);
}

TEST(trim_ram_raidz_suspend_cancel) {
    auto disks = ramDisks("trz", 3);
    auto p = makePool("trimr", {{"raidz1", disks}});
    if (!p) { dropRamDisks(disks); return; }
    const auto img = randomBytes(4 << 20, 41);
    writeVolume(*p, "trimr/vol", img);
    CHECK(p->sync().ok());
    auto& t = p->trimEngine();
    // A slow trim (rate limit) can be suspended, resumed and cancelled.
    scan::TrimOptions slow;
    slow.rate = 16 << 20;
    CHECK(t.start({}, slow).ok());
    CHECK(!t.start({}, slow).ok());          // already trimming
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(t.suspend({}).ok());
    for (const auto& s : t.status()) {
        CHECK_EQ(s.state, uint64_t(scan::kTrimSuspended));
        CHECK_EQ(s.rate, uint64_t(16 << 20));
    }
    CHECK(t.cancel({disks[0]}).ok());
    CHECK(!t.suspend({disks[0]}).ok());      // not active
    CHECK(t.start({disks[1]}, {}).ok());     // resume one leaf, unlimited
    CHECK(t.wait(120000));
    std::map<std::string, uint64_t> states;
    for (const auto& s : t.status()) states[s.path] = s.state;
    CHECK_EQ(states[disks[0]], uint64_t(scan::kTrimCanceled));
    CHECK_EQ(states[disks[1]], uint64_t(scan::kTrimComplete));
    CHECK_EQ(states[disks[2]], uint64_t(scan::kTrimSuspended));
    CHECK(t.start({}, {}).ok());             // disks[2] resumes, the others start again
    CHECK(t.wait(120000));
    for (const auto& s : t.status()) CHECK_EQ(s.state, uint64_t(scan::kTrimComplete));
    auto dev = registry().findRamDisk(disks[1].substr(4));
    CHECK(dev && dev->stats().discards > 0);
    CHECK(volumeEquals(*p, "trimr/vol", img));
    auto s = scrubAndWait(*p);
    CHECK_EQ(s.phys.errors(), uint64_t(0));
    CHECK_EQ(s.phys.repaired(), uint64_t(0));
    CHECK(!t.start({"no-such-device"}, {}).ok());
    CHECK(p->exportPool().ok());
    dropRamDisks(disks);
}

TEST(trim_autotrim_discards_freed_space) {
    auto disks = ramDisks("auto", 1);
    auto p = makePool("trima", {{"disk", disks}});
    if (!p) { dropRamDisks(disks); return; }
    const auto keep = randomBytes(1 << 20, 51);
    writeVolume(*p, "trima/big", randomBytes(16 << 20, 50), 131072);
    writeVolume(*p, "trima/keep", keep);
    CHECK(p->sync().ok());
    auto set = p->setPoolProperties({{"autotrim", "on"}});
    if (!set) uzt::fail(__FILE__, __LINE__, "zpool set autotrim=on: " + set.error().message);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));   // the watcher notices the property
    auto dev = registry().findRamDisk(disks[0].substr(4));
    const uint64_t before = dev->stats().discards;
    CHECK(p->destroyVolume("trima/big").ok());
    for (int i = 0; i < 4; ++i) {   // past the deferred window (S23 §5.7)
        auto v = p->openVolume("trima/keep", false);
        if (v) {
            std::vector<uint8_t> same(keep.begin(), keep.begin() + 4096);
            CHECK((*v)->write(0, same).ok());
            CHECK((*v)->flush().ok());
        }
    }
    bool discarded = false;
    for (int i = 0; i < 40 && !discarded; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        discarded = dev->stats().discards > before;
    }
    CHECK(discarded);
    CHECK(volumeEquals(*p, "trima/keep", keep));
    auto s = scrubAndWait(*p);
    CHECK_EQ(s.phys.errors(), uint64_t(0));
    for (const auto& t : p->trimEngine().status()) CHECK_EQ(t.state, uint64_t(scan::kTrimNone));   // nothing recorded
    CHECK(p->exportPool().ok());
    dropRamDisks(disks);
}
