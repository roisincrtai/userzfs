// trim.cpp — see trim.h (spec S23).
//
// Lock order as in scrub.cpp: the pool lock, then m_mu; threads are joined
// with neither held.

#include "trim.h"

#include "events.h"
#include "../dsl/writable_pool.h"
#include "../platform/device.h"
#include "../vdev/label.h"
#include "../vdev/vdev.h"
#include "../zap/zap.h"
#include "../zap/zap_writer.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <functional>

namespace userzfs::scan {

namespace {

constexpr uint64_t kObjDir = 1;
constexpr uint8_t kTypeVdevZap = 0xC4;               // S23 §3.1
constexpr uint64_t kMinExtent = 32768;               // S23 §4.4 (policy)
constexpr uint64_t kMinExtentSecure = 512;
constexpr uint64_t kMaxRequest = 128ull << 20;
constexpr uint64_t kFront = vdev::kDataAreaStart;    // leaf offset = data-area offset + 4 MiB

const char* const kState = "org.zfsonlinux:vdev_trim_state";
const char* const kActionTime = "org.zfsonlinux:vdev_trim_action_time";
const char* const kNextOffset = "org.zfsonlinux:next_offset_to_trim";
const char* const kRate = "org.zfsonlinux:vdev_trim_rate";
const char* const kPartial = "org.zfsonlinux:vdev_trim_partial";
const char* const kSecure = "org.zfsonlinux:vdev_trim_secure";
const char* const kLeafZap = "com.delphix:vdev_zap_leaf";
const char* const kTopZap = "com.delphix:vdev_zap_top";
const char* const kZapMap = "com.delphix:vdev_zap_map";
const char* const kHasZaps = "com.delphix:has_per_vdev_zaps";

uint64_t now() { return static_cast<uint64_t>(std::time(nullptr)); }

Result<zap::Zap> zapOn(write::ObjectWriter& os, uint64_t obj) {
    auto info = os.info(obj);
    if (!info) return info.error();
    const uint32_t bs = info->dataBlockSize;
    const ByteOrder order = info->order;
    zap::BlockFetcher fetch = [&os, obj, bs, order](uint64_t blockId) -> Result<dmu::BlockData> {
        auto buf = std::make_shared<std::vector<uint8_t>>(bs);
        if (auto r = os.read(obj, blockId * bs, *buf); !r) return r.error();
        dmu::BlockData d;
        d.bytes = buf;
        d.order = order;
        return d;
    };
    zap::ZapOpenOptions opts;
    opts.maxMicroBlock = zap::kMosMicroMaxBlock;
    return zap::Zap::open(std::move(fetch), bs, opts);
}

uint64_t lookupOr0(write::ObjectWriter& os, uint64_t obj, const std::string& name) {
    auto z = zapOn(os, obj);
    if (!z) return 0;
    auto v = z->lookupUint64(name);
    return v ? *v : 0;
}

bool isLeafType(const codec::NvList& v) {
    auto t = v.getString("type");
    return t && (*t == "disk" || *t == "file");
}

// Every leaf nvlist of a vdev tree (depth first).
void forEachLeafNv(const codec::NvList& v, const std::function<void(const codec::NvList&)>& fn) {
    if (isLeafType(v)) fn(v);
    if (const auto* ch = v.getNvListArray("children"))
        for (const auto& c : *ch) forEachLeafNv(c, fn);
}

// A leaf of a top-level vdev and how DVA ranges map onto it (S23 §5.3.1).
struct LeafPlace {
    vdev::Vdev* leaf = nullptr;
    int column = -1;               // raidz child index, -1 = the whole range
};

void leavesUnder(vdev::Vdev& v, int column, std::vector<LeafPlace>& out) {
    if (v.isLeaf()) {
        out.push_back({&v, column});
        return;
    }
    if (v.kind() == vdev::VdevKind::Mirror)
        for (const auto& c : v.children()) leavesUnder(*c, column, out);
}

std::vector<LeafPlace> placesOf(vdev::Vdev& top) {
    std::vector<LeafPlace> out;
    if (top.kind() == vdev::VdevKind::Raidz) {
        for (size_t c = 0; c < top.children().size(); ++c) leavesUnder(*top.children()[c], int(c), out);
    } else {
        leavesUnder(top, -1, out);
    }
    return out;
}

// DVA range [s, e) -> data-area range on the leaf.
std::pair<uint64_t, uint64_t> mapRange(const vdev::Vdev& top, const LeafPlace& p, uint64_t s, uint64_t e) {
    if (p.column < 0) return {s, e};
    const uint64_t n = top.children().size(), a = top.ashift(), c = uint64_t(p.column);
    const uint64_t bs = s >> a, be = e >> a;
    const uint64_t rs = bs > c ? (bs - c + n - 1) / n : 0;
    const uint64_t re = be > c ? (be - c + n - 1) / n : 0;
    return {rs << a, re << a};
}

uint64_t dataEndOf(const vdev::Vdev& leaf) {
    auto dev = leaf.device();
    if (!dev) return 0;
    return vdev::dataAreaEnd(vdev::alignedDeviceSize(dev->info().size)) - kFront;   // in data-area offsets
}

const char* stateEvent(const char* word) {
    std::string w = word ? word : "";
    if (w == "activated") return "sysevent.fs.zfs.trim_start";
    if (w == "complete") return "sysevent.fs.zfs.trim_finish";
    if (w == "suspended") return "sysevent.fs.zfs.trim_suspend";
    if (w == "canceled") return "sysevent.fs.zfs.trim_cancel";
    return nullptr;
}

} // namespace

TrimEngine::TrimEngine(dsl::WritablePool& pool) : m_pool(pool) {}

TrimEngine::~TrimEngine() {
    stopWorker();
    m_stopAuto = true;
    m_autoCv.notify_all();
    if (m_auto.joinable()) m_auto.join();
}

Result<void> TrimEngine::loadLocked() {
    write::ObjectWriter& mos = *m_pool.m_mos;
    std::map<uint64_t, LeafTrimStatus> found;
    forEachLeafNv(m_pool.m_vdevTree, [&](const codec::NvList& nv) {
        LeafTrimStatus st;
        st.guid = nv.getUint64("guid").value_or(0);
        st.path = nv.getString("path").value_or("");
        if (auto z = nv.getUint64(kLeafZap); z && *z && m_pool.m_config.has(kHasZaps)) {
            st.state = lookupOr0(mos, *z, kState);
            st.actionTime = lookupOr0(mos, *z, kActionTime);
            st.nextOffset = lookupOr0(mos, *z, kNextOffset);
            st.rate = lookupOr0(mos, *z, kRate);
            st.partial = lookupOr0(mos, *z, kPartial) != 0;
            st.secure = lookupOr0(mos, *z, kSecure) != 0;
        }
        found[st.guid] = st;
    });
    std::lock_guard<std::mutex> l(m_mu);
    if (m_loaded) {
        // Keep the in-memory statistics of known leaves.
        for (auto& [g, st] : found) {
            auto it = m_leaves.find(g);
            if (it == m_leaves.end()) continue;
            st = it->second;
        }
    }
    m_leaves = std::move(found);
    m_loaded = true;
    return {};
}

Result<uint64_t> TrimEngine::leafZapLocked(uint64_t guid) {
    // S23 §5.1: create the missing ZAPs (top and leaf), index them and keep
    // the sentinel, all in this txg.
    write::ObjectWriter& mos = *m_pool.m_mos;
    bool haveIndex = m_pool.m_config.has(kHasZaps);
    uint64_t index = lookupOr0(mos, kObjDir, kZapMap);
    if (index && !haveIndex) return makeError(UZFS_ECORRUPT, "per-vdev ZAPs are orphaned (no has_per_vdev_zaps)");
    uint64_t result = 0;
    bool changed = false;
    std::function<Result<void>(codec::NvList&, bool)> fix = [&](codec::NvList& v, bool top) -> Result<void> {
        const auto type = v.getString("type").value_or("");
        const bool concreteTop = top && type != "hole" && type != "missing" && type != "indirect";
        auto make = [&](const char* key) -> Result<uint64_t> {
            if (auto z = v.getUint64(key); z && *z) return *z;
            if (!index) {
                auto ix = zap::ZapWriter::create(mos, kTypeVdevZap);
                if (!ix) return ix.error();
                index = *ix;
                if (auto r = zap::ZapWriter(mos, kObjDir).setUint64(kZapMap, index); !r) return r.error();
            }
            auto z = zap::ZapWriter::create(mos, kTypeVdevZap);
            if (!z) return z.error();
            if (auto r = zap::ZapWriter(mos, index).setUint64(dsl::hexKey(*z), *z); !r) return r.error();
            v.addUint64(key, *z);
            changed = true;
            return *z;
        };
        if (concreteTop)
            if (auto r = make(kTopZap); !r) return r.error();
        if (isLeafType(v)) {
            auto r = make(kLeafZap);
            if (!r) return r.error();
            if (v.getUint64("guid").value_or(0) == guid) result = *r;
        }
        if (const auto* ch = v.getNvListArray("children")) {
            std::vector<codec::NvList> kids = *ch;
            for (auto& k : kids)
                if (auto r = fix(k, false); !r) return r;
            v.addNvListArray("children", std::move(kids));
        }
        return {};
    };
    codec::NvList tree = m_pool.m_vdevTree;
    if (const auto* ch = tree.getNvListArray("children")) {
        std::vector<codec::NvList> tops = *ch;
        for (auto& t : tops)
            if (auto r = fix(t, true); !r) return r.error();
        tree.addNvListArray("children", std::move(tops));
    }
    if (changed || !haveIndex) {
        m_pool.m_vdevTree = std::move(tree);
        m_pool.m_config.addBoolean(kHasZaps);
        m_pool.m_configDirty = true;
    }
    if (!result) return makeError(UZFS_ENOENT, "no leaf vdev with guid " + std::to_string(guid));
    return result;
}

Result<void> TrimEngine::persistLocked(const std::vector<uint64_t>& guids, const char* historyWord) {
    write::ObjectWriter& mos = *m_pool.m_mos;
    for (uint64_t g : guids) {
        LeafTrimStatus st;
        {
            std::lock_guard<std::mutex> l(m_mu);
            st = m_leaves[g];
        }
        auto zobj = leafZapLocked(g);
        if (!zobj) return zobj.error();
        zap::ZapWriter z(mos, *zobj);
        // S23 §5.2: a writer may always write all six entries.
        if (auto r = z.setUint64(kState, st.state); !r) return r;
        if (auto r = z.setUint64(kActionTime, st.actionTime); !r) return r;
        if (auto r = z.setUint64(kNextOffset, st.nextOffset); !r) return r;
        if (auto r = z.setUint64(kRate, st.rate); !r) return r;
        if (auto r = z.setUint64(kPartial, st.partial ? 1 : 0); !r) return r;
        if (auto r = z.setUint64(kSecure, st.secure ? 1 : 0); !r) return r;
        if (historyWord) {
            if (auto r = m_pool.logInternalLocked("trim", "vdev=" + st.path + " " + historyWord); !r) return r;
            if (const char* ev = stateEvent(historyWord))
                events::post(m_pool.name(), ev, {{"vdev_guid", std::to_string(g)}, {"vdev_path", st.path}});
        }
    }
    return {};
}

Result<std::vector<uint64_t>> TrimEngine::selectLocked(const std::vector<std::string>& devices, bool forStart) {
    std::vector<uint64_t> out;
    std::map<uint64_t, vdev::Vdev*> leaves;
    std::function<void(vdev::Vdev&)> walk = [&](vdev::Vdev& v) {
        if (v.isLeaf()) leaves[v.guid()] = &v;
        for (const auto& c : v.children()) walk(*c);
    };
    walk(m_pool.root());
    auto check = [&](vdev::Vdev& v) -> Result<void> {
        if (!forStart) return {};
        auto dev = v.device();
        const std::string& p = v.state().path;
        if (!v.state().open || !dev) return makeError(UZFS_EIO, "cannot trim '" + p + "': device is not available");
        if (!dev->info().supportsDiscard)
            return makeError(UZFS_ENOTSUP, "cannot trim '" + p + "': trim operations are not supported by this device");
        return {};
    };
    if (devices.empty()) {
        for (auto& [g, v] : leaves) {
            if (auto r = check(*v); !r) return r.error();
            out.push_back(g);
        }
        return out;
    }
    for (const auto& d : devices) {
        vdev::Vdev* hit = nullptr;
        for (auto& [g, v] : leaves) {
            const std::string& p = v->state().path;
            const std::string base = p.substr(p.find_last_of('/') == std::string::npos ? 0 : p.find_last_of('/') + 1);
            if (p == d || base == d || std::to_string(g) == d) hit = v;
        }
        if (!hit) return makeError(UZFS_ENOENT, "cannot trim '" + d + "': no such device in pool");
        if (auto r = check(*hit); !r) return r.error();
        if (std::find(out.begin(), out.end(), hit->guid()) == out.end()) out.push_back(hit->guid());
    }
    return out;
}

Result<void> TrimEngine::start(const std::vector<std::string>& devices, const TrimOptions& o) {
    {
        std::lock_guard<std::mutex> lock(m_pool.m_mutex);
        if (m_pool.m_exported) return makeError(UZFS_ESTATE, "pool was exported");
        if (auto r = loadLocked(); !r) return r;
        auto guids = selectLocked(devices, true);
        if (!guids) return guids.error();
        {
            std::lock_guard<std::mutex> l(m_mu);
            for (uint64_t g : *guids) {
                LeafTrimStatus& st = m_leaves[g];
                if (st.state == kTrimActive)
                    return makeError(UZFS_EBUSY, "cannot trim '" + st.path + "': currently trimming");
                if (o.secure) {
                    vdev::Vdev* leaf = nullptr;
                    std::function<void(vdev::Vdev&)> f = [&](vdev::Vdev& v) {
                        if (v.guid() == g && v.isLeaf()) leaf = &v;
                        for (const auto& c : v.children()) f(*c);
                    };
                    f(m_pool.root());
                    if (!leaf || !leaf->device() || leaf->device()->info().kind != platform::DeviceKind::Memory)
                        return makeError(UZFS_ENOTSUP, "cannot trim '" + st.path + "': secure trim is not supported by this device");
                }
            }
            for (uint64_t g : *guids) {
                LeafTrimStatus& st = m_leaves[g];
                if (st.state == kTrimSuspended) {
                    // Resume (S23 §5.2): time and offset kept, new non-zero values replace.
                    st.state = kTrimActive;
                    if (o.rate) st.rate = o.rate;
                    if (o.partial) st.partial = true;
                    if (o.secure) st.secure = true;
                } else {
                    st.state = kTrimActive;
                    st.actionTime = now();
                    st.nextOffset = 0;
                    st.rate = o.rate;
                    st.partial = o.partial;
                    st.secure = o.secure;
                    st.bytesDone = 0;
                }
                st.unsupported = false;
            }
        }
        if (auto r = persistLocked(*guids, "activated"); !r) return r;
        if (auto r = m_pool.syncLocked(); !r) return r;
    }
    stopWorker();
    startWorker();
    return {};
}

Result<void> TrimEngine::suspend(const std::vector<std::string>& devices) {
    std::vector<uint64_t> chosen;
    {
        std::lock_guard<std::mutex> lock(m_pool.m_mutex);
        if (auto r = loadLocked(); !r) return r;
        auto guids = selectLocked(devices, false);
        if (!guids) return guids.error();
        std::lock_guard<std::mutex> l(m_mu);
        for (uint64_t g : *guids)
            if (m_leaves[g].state == kTrimActive) chosen.push_back(g);
            else if (!devices.empty()) return makeError(UZFS_ESTATE, "cannot suspend '" + m_leaves[g].path + "': there is no active trim");
        if (chosen.empty()) return makeError(UZFS_ESTATE, "there is no active trim");
    }
    stopWorker();
    {
        std::lock_guard<std::mutex> lock(m_pool.m_mutex);
        {
            std::lock_guard<std::mutex> l(m_mu);
            for (uint64_t g : chosen) {
                m_leaves[g].state = kTrimSuspended;
                m_leaves[g].actionTime = now();
            }
        }
        if (auto r = persistLocked(chosen, "suspended"); !r) return r;
        if (auto r = m_pool.syncLocked(); !r) return r;
    }
    startWorker();   // other leaves may still be active
    return {};
}

Result<void> TrimEngine::cancel(const std::vector<std::string>& devices) {
    std::vector<uint64_t> chosen;
    {
        std::lock_guard<std::mutex> lock(m_pool.m_mutex);
        if (auto r = loadLocked(); !r) return r;
        auto guids = selectLocked(devices, false);
        if (!guids) return guids.error();
        std::lock_guard<std::mutex> l(m_mu);
        for (uint64_t g : *guids) {
            const uint64_t s = m_leaves[g].state;
            if (s == kTrimActive || s == kTrimSuspended) chosen.push_back(g);
            else if (!devices.empty()) return makeError(UZFS_ESTATE, "cannot cancel '" + m_leaves[g].path + "': there is no active trim");
        }
        if (chosen.empty()) return makeError(UZFS_ESTATE, "there is no active trim");
    }
    stopWorker();
    {
        std::lock_guard<std::mutex> lock(m_pool.m_mutex);
        {
            std::lock_guard<std::mutex> l(m_mu);
            for (uint64_t g : chosen) {
                LeafTrimStatus& st = m_leaves[g];
                if (st.state == kTrimActive) st.actionTime = now();   // kept when cancelled from suspended
                st.state = kTrimCanceled;
            }
        }
        if (auto r = persistLocked(chosen, "canceled"); !r) return r;
        if (auto r = m_pool.syncLocked(); !r) return r;
    }
    startWorker();
    return {};
}

void TrimEngine::startWorker() {
    {
        std::lock_guard<std::mutex> l(m_mu);
        bool any = false;
        for (const auto& [g, st] : m_leaves)
            if (st.state == kTrimActive && !st.unsupported) any = true;
        if (!any || m_workerRunning) return;
        m_workerRunning = true;
    }
    if (m_worker.joinable()) m_worker.join();
    m_stopWorker = false;
    m_worker = std::thread([this] { workerMain(); });
}

void TrimEngine::stopWorker() {
    m_stopWorker = true;
    if (m_worker.joinable()) m_worker.join();
    std::lock_guard<std::mutex> l(m_mu);
    m_workerRunning = false;
    m_cv.notify_all();
}

Result<void> TrimEngine::trimTop(vdev::Vdev& top, std::vector<uint64_t> guids) {
    const uint32_t id = uint32_t(top.id());
    auto& space = *m_pool.m_space;
    const auto extents = space.metaslabExtents(id);
    const auto places = placesOf(top);
    struct Work {
        LeafPlace place;
        uint64_t guid = 0;
        uint64_t rate = 0;
        bool partial = false, secure = false;
        uint64_t next = 0;
        uint64_t dataEnd = 0;
        std::chrono::steady_clock::time_point t0;
        uint64_t bytes = 0;
        bool failed = false;
    };
    std::vector<Work> work;
    {
        std::lock_guard<std::mutex> l(m_mu);
        for (const auto& p : places) {
            if (std::find(guids.begin(), guids.end(), p.leaf->guid()) == guids.end()) continue;
            const LeafTrimStatus& st = m_leaves[p.leaf->guid()];
            Work w;
            w.place = p;
            w.guid = p.leaf->guid();
            w.rate = st.rate;
            w.partial = st.partial;
            w.secure = st.secure;
            w.next = st.nextOffset;
            w.dataEnd = dataEndOf(*p.leaf);
            w.t0 = std::chrono::steady_clock::now();
            work.push_back(w);
        }
        // S23 §5.5 estimate: free space of the metaslabs, divided among the data columns.
        for (auto& w : work) {
            uint64_t est = 0;
            for (const auto& e : extents) {
                if (w.partial && !e.hasSpaceMap) continue;
                est += w.place.column < 0 ? e.freeBytes : e.freeBytes / std::max<uint64_t>(1, top.children().size());
            }
            LeafTrimStatus& st = m_leaves[w.guid];
            st.bytesEstimated = st.bytesDone + est;
        }
    }
    for (size_t k = 0; k < extents.size() && !m_stopWorker; ++k) {
        const auto& ext = extents[k];
        std::vector<Work*> need;
        for (auto& w : work) {
            if (w.failed || (w.partial && !ext.hasSpaceMap)) continue;
            const auto img = mapRange(top, w.place, ext.start, ext.start + ext.size);
            if (kFront + img.second > w.next) need.push_back(&w);
        }
        if (need.empty()) continue;
        const auto ranges = space.takeFreeRanges(id, k);
        for (Work* w : need) {
            auto dev = w->place.leaf->device();
            for (const auto& [s, e] : ranges) {
                if (m_stopWorker || w->failed) break;
                auto lr = mapRange(top, w->place, s, e);
                lr.second = std::min(lr.second, w->dataEnd);
                if (lr.second <= lr.first || kFront + lr.second <= w->next) continue;
                if (lr.second - lr.first < (w->secure ? kMinExtentSecure : kMinExtent)) continue;
                for (uint64_t off = lr.first; off < lr.second && !m_stopWorker;) {
                    const uint64_t len = std::min(kMaxRequest, lr.second - off);
                    auto r = dev ? dev->discard(kFront + off, len) : Result<void>(makeError(UZFS_EIO, "no device"));
                    if (!r || !dev->info().supportsDiscard) {
                        w->failed = true;
                        std::lock_guard<std::mutex> l(m_mu);
                        m_leaves[w->guid].unsupported = true;
                        break;
                    }
                    off += len;
                    w->bytes += len;
                    {
                        std::lock_guard<std::mutex> l(m_mu);
                        m_leaves[w->guid].bytesDone += len;
                    }
                    if (w->rate) {   // -r: bytes per second
                        const auto due = w->t0 + std::chrono::microseconds(uint64_t(double(w->bytes) * 1e6 / double(w->rate)));
                        while (!m_stopWorker && std::chrono::steady_clock::now() < due)
                            std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    }
                }
            }
            if (!m_stopWorker && !w->failed) {
                // Every free range of this metaslab is done (S23 §5.4).
                const auto img = mapRange(top, w->place, ext.start, ext.start + ext.size);
                w->next = std::max(w->next, kFront + std::min(img.second, w->dataEnd));
                std::lock_guard<std::mutex> l(m_mu);
                m_leaves[w->guid].nextOffset = w->next;
            }
        }
        space.returnFreeRanges(id, ranges);
    }
    return {};
}

void TrimEngine::workerMain() {
    // The active leaves, grouped by top-level vdev.
    std::map<vdev::Vdev*, std::vector<uint64_t>> byTop;
    {
        std::lock_guard<std::mutex> l(m_mu);
        for (const auto& top : m_pool.root().children()) {
            if (!top->isConcrete()) continue;
            for (const auto& p : placesOf(*top)) {
                auto it = m_leaves.find(p.leaf->guid());
                if (it != m_leaves.end() && it->second.state == kTrimActive && !it->second.unsupported)
                    byTop[top.get()].push_back(p.leaf->guid());
            }
        }
    }
    for (auto& [top, guids] : byTop) {
        if (m_stopWorker) break;
        (void)trimTop(*top, guids);
    }
    if (!m_stopWorker) {
        std::lock_guard<std::mutex> lock(m_pool.m_mutex);
        if (!m_pool.m_exported) {
            std::vector<uint64_t> done, failed;
            {
                std::lock_guard<std::mutex> l(m_mu);
                for (auto& [top, guids] : byTop)
                    for (uint64_t g : guids) {
                        LeafTrimStatus& st = m_leaves[g];
                        if (st.state != kTrimActive) continue;
                        st.actionTime = now();
                        if (st.unsupported) {
                            st.state = kTrimCanceled;
                            failed.push_back(g);
                        } else {
                            st.state = kTrimComplete;
                            done.push_back(g);
                        }
                    }
            }
            (void)persistLocked(done, "complete");
            (void)persistLocked(failed, "canceled");
            (void)m_pool.syncLocked();
        }
    }
    std::lock_guard<std::mutex> l(m_mu);
    m_workerRunning = false;
    m_cv.notify_all();
}

bool TrimEngine::running() const {
    std::lock_guard<std::mutex> l(m_mu);
    return m_workerRunning;
}

bool TrimEngine::wait(uint64_t timeoutMs) {
    std::unique_lock<std::mutex> l(m_mu);
    auto idle = [&] { return !m_workerRunning; };
    if (timeoutMs == 0) {
        m_cv.wait(l, idle);
        return true;
    }
    return m_cv.wait_for(l, std::chrono::milliseconds(timeoutMs), idle);
}

std::vector<LeafTrimStatus> TrimEngine::status() {
    {
        std::lock_guard<std::mutex> lock(m_pool.m_mutex);
        if (!m_pool.m_exported) (void)loadLocked();
    }
    std::vector<LeafTrimStatus> out;
    std::map<uint64_t, bool> unsupported;
    std::function<void(vdev::Vdev&)> walk = [&](vdev::Vdev& v) {
        if (v.isLeaf()) unsupported[v.guid()] = !v.device() || !v.device()->info().supportsDiscard;
        for (const auto& c : v.children()) walk(*c);
    };
    walk(m_pool.root());
    std::lock_guard<std::mutex> l(m_mu);
    for (auto [g, st] : m_leaves) {
        if (unsupported[g]) st.unsupported = true;
        out.push_back(st);
    }
    return out;
}

bool TrimEngine::autotrimOnLocked() {
    write::ObjectWriter& mos = *m_pool.m_mos;
    const uint64_t props = lookupOr0(mos, kObjDir, "pool_props");
    return props && lookupOr0(mos, props, "autotrim") == 1;   // S23 §3.10
}

void TrimEngine::autotrimRanges() {
    auto& space = *m_pool.m_space;
    auto released = space.takeReleased();
    for (const auto& r : released) {
        if (m_stopAuto) break;
        if (r.end - r.start < kMinExtent) continue;
        vdev::Vdev* top = nullptr;
        for (const auto& t : m_pool.root().children())
            if (t->id() == r.vdev && t->isConcrete()) top = t.get();
        if (!top) continue;
        const auto parts = space.takeFreeSubrange(r.vdev, r.start, r.end);
        for (const auto& p : placesOf(*top)) {
            auto dev = p.leaf->device();
            if (!dev || !p.leaf->state().open || !dev->info().supportsDiscard) continue;
            const uint64_t end = dataEndOf(*p.leaf);
            for (const auto& [s, e] : parts) {
                auto lr = mapRange(*top, p, s, e);
                lr.second = std::min(lr.second, end);
                if (lr.second <= lr.first || lr.second - lr.first < kMinExtent) continue;
                (void)dev->discard(kFront + lr.first, lr.second - lr.first);
            }
        }
        space.returnFreeRanges(r.vdev, parts);
    }
}

void TrimEngine::autoMain() {
    std::unique_lock<std::mutex> l(m_mu);
    while (!m_stopAuto) {
        m_autoCv.wait_for(l, std::chrono::seconds(1));
        if (m_stopAuto) break;
        l.unlock();
        bool on = false;
        {
            std::lock_guard<std::mutex> lock(m_pool.m_mutex);
            if (m_pool.m_exported) break;
            on = autotrimOnLocked();
        }
        m_pool.m_space->setCollectReleased(on);
        if (on) autotrimRanges();
        l.lock();
    }
}

Result<void> TrimEngine::resumeAfterImport() {
    {
        std::lock_guard<std::mutex> lock(m_pool.m_mutex);
        if (auto r = loadLocked(); !r) return r;
    }
    startWorker();
    if (!m_auto.joinable()) {
        m_stopAuto = false;
        m_auto = std::thread([this] { autoMain(); });
    }
    return {};
}

void TrimEngine::shutdown() {
    stopWorker();
    m_stopAuto = true;
    m_autoCv.notify_all();
    if (m_auto.joinable()) m_auto.join();
    std::lock_guard<std::mutex> lock(m_pool.m_mutex);
    if (m_pool.m_exported || !m_loaded) return;
    std::vector<uint64_t> active;
    {
        std::lock_guard<std::mutex> l(m_mu);
        for (const auto& [g, st] : m_leaves)
            if (st.state == kTrimActive) active.push_back(g);
    }
    // S23 §5.2: exported with state 1, the importing software resumes.
    (void)persistLocked(active, nullptr);
}

} // namespace userzfs::scan
