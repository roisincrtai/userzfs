// test_history.cpp — the pool history object (S08 §3.6): creation with the
// pool, command and internal records, the preserved creation region, the
// ring wrapping, read-only reading.  All test names start with "history_".

#include "test.h"

#include "dmu/objset.h"
#include "dsl/history.h"
#include "dsl/pool_view.h"
#include "dsl/writable_pool.h"
#include "platform/device.h"
#include "pool/pool_reader.h"
#include "zap/zap.h"

using namespace userzfs;

namespace {

platform::DeviceRegistry& registry() { return platform::DeviceRegistry::instance(); }

std::string disk(const std::string& name) {
    (void)registry().destroyRamDisk(name);
    CHECK(registry().createRamDisk(name, 128ULL << 20, 512).ok());
    return "ram:" + name;
}

std::string text(const codec::NvList& r) {
    if (auto c = r.getString(dsl::history::kCommand)) return "cmd:" + *c;
    if (auto n = r.getString(dsl::history::kInternalName)) return "int:" + *n + ":" + r.getString(dsl::history::kInternalStr).value_or("");
    return "?";
}

} // namespace

TEST(history_created_with_pool) {
    const std::string d = disk("hi-a");
    dsl::CreateOptions o;
    o.name = "hista";
    o.tops = {{"disk", {d}}};
    auto p = dsl::WritablePool::create(o);
    CHECK(p.ok());
    if (!p) return;
    auto h = (*p)->history();
    CHECK(h.ok());
    if (!h) return;
    CHECK_EQ(h->size(), size_t(1));
    if (!h->empty()) {
        const auto& r = (*h)[0];
        CHECK(r.getString(dsl::history::kInternalName) == std::optional<std::string>("create"));
        CHECK_EQ(r.getUint64(dsl::history::kTxg).value_or(0), uint64_t(4));
        CHECK(r.getString(dsl::history::kInternalStr).value_or("").rfind("pool version 5000", 0) == 0);
        CHECK(r.getUint64(dsl::history::kTime).value_or(0) > 0);
        CHECK(r.has(dsl::history::kHost));
    }
    CHECK((*p)->logCommand("zpool create hista " + d).ok());
    CHECK((*p)->logInternal("set", "comment=x").ok());
    CHECK((*p)->logInternal("snapshot", " ", "hista/v@s", 77).ok());
    CHECK((*p)->logCommand("zfs snapshot hista/v@s").ok());
    h = (*p)->history();
    CHECK(h.ok() && h->size() == 5);
    if (h && h->size() == 5) {
        CHECK_EQ(text((*h)[1]), std::string("cmd:zpool create hista ") + d);
        CHECK_EQ(text((*h)[2]), std::string("int:set:comment=x"));
        CHECK((*h)[3].getString(dsl::history::kDsName) == std::optional<std::string>("hista/v@s"));
        CHECK_EQ((*h)[3].getUint64(dsl::history::kDsId).value_or(0), uint64_t(77));
        CHECK((*h)[1].has(dsl::history::kWho));
    }
    CHECK((*p)->exportPool().ok());

    // Read back after import, writable and read-only.
    auto cands = pool::findPools(pool::readLabels({d}));
    CHECK_EQ(cands.size(), size_t(1));
    if (cands.size() != 1) return;
    {
        auto q = dsl::WritablePool::open(cands[0]);
        CHECK(q.ok());
        if (q) {
            auto h2 = (*q)->history();
            CHECK(h2.ok() && h2->size() == 5);
            if (h2 && h && h2->size() == h->size())
                for (size_t i = 0; i < h->size(); ++i) CHECK_EQ(text((*h2)[i]), text((*h)[i]));
            CHECK((*q)->exportPool().ok());
        }
    }
    {
        cands = pool::findPools(pool::readLabels({d}));
        auto reader = pool::PoolReader::open(cands[0]);
        CHECK(reader.ok());
        if (!reader) return;
        auto view = dsl::PoolView::open(std::move(*reader));
        CHECK(view.ok());
        if (!view) return;
        auto od = (*view)->mos().dnode(1);
        CHECK(od.ok());
        auto z = zap::Zap::open(*od);
        CHECK(z.ok());
        auto obj = z->lookupUint64("history");
        CHECK(obj.ok());
        auto h3 = dsl::history::read((*view)->mos(), *obj);
        CHECK(h3.ok() && h3->size() == 5);
        if (h3 && h3->size() == 5) CHECK_EQ(text((*h3)[4]), std::string("cmd:zfs snapshot hista/v@s"));
    }
    (void)registry().destroyRamDisk("hi-a");
}

TEST(history_ring_wraps_and_keeps_creation) {
    const std::string d = disk("hi-b");
    dsl::CreateOptions o;
    o.name = "histb";
    o.tops = {{"disk", {d}}};
    auto p = dsl::WritablePool::create(o);
    CHECK(p.ok());
    if (!p) return;
    CHECK((*p)->logCommand("zpool create histb").ok());
    // The ring of a small pool is 128 KiB (S08 §3.6): 3000 records of about
    // 150 bytes wrap it more than twice.
    const std::string pad(60, 'x');
    for (int i = 0; i < 3000; ++i) {
        CHECK((*p)->logCommand("zfs set comment=" + pad + " n" + std::to_string(i)).ok());
        if (i % 500 == 0) CHECK((*p)->sync().ok());
    }
    auto h = (*p)->history();
    CHECK(h.ok());
    if (!h) return;
    CHECK(h->size() > 100);
    CHECK(h->size() < 3002);
    // The creation region survives, the newest record is last, records are in order.
    CHECK_EQ(text((*h)[0]).rfind("int:create:", 0), size_t(0));
    CHECK_EQ(text((*h)[1]), std::string("cmd:zpool create histb"));
    CHECK_EQ(text(h->back()), "cmd:zfs set comment=" + pad + " n2999");
    int last = -1;
    bool ordered = true;
    for (size_t i = 2; i < h->size(); ++i) {
        const std::string t = text((*h)[i]);
        const int n = std::atoi(t.substr(t.rfind(" n") + 2).c_str());
        if (n != last + 1 && last != -1) ordered = false;
        last = n;
    }
    CHECK(ordered);
    CHECK((*p)->exportPool().ok());
    auto cands = pool::findPools(pool::readLabels({d}));
    if (cands.size() == 1) {
        auto q = dsl::WritablePool::open(cands[0]);
        CHECK(q.ok());
        if (q) {
            auto h2 = (*q)->history();
            CHECK(h2.ok() && h2->size() == h->size());
            CHECK((*q)->exportPool().ok());
        }
    }
    (void)registry().destroyRamDisk("hi-b");
}
