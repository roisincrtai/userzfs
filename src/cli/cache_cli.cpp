// cache_cli.cpp — userzfs_cli tunable and arcstat.
//
//   userzfs_cli tunable list
//   userzfs_cli tunable get NAME
//   userzfs_cli tunable set NAME VALUE        (VALUE may carry K/M/G/T)
//   userzfs_cli arcstat [-a] [-f field,...] [interval [count]]
//   userzfs_cli arcstat flush                 (drop every cached buffer)

#include "cache_cli.h"

#include "control_protocol.h"
#include "json.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <map>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace userzfs::cli {

namespace {

using json::Value;

struct Conn {
    int fd = -1;
    ~Conn() {
        if (fd >= 0) ::close(fd);
    }
};

bool call(Conn& c, const Value& request, Value& result, bool jsonOut) {
    Value response;
    std::string error;
    if (!control::sendMessage(c.fd, request) || !control::recvMessage(c.fd, response, &error)) {
        std::fprintf(stderr, "userzfs_cli: %s\n", error.empty() ? "connection failed" : error.c_str());
        return false;
    }
    if (jsonOut) std::printf("%s\n", response.dump(true).c_str());
    if (!response.get("ok").asBool()) {
        if (!jsonOut) std::fprintf(stderr, "userzfs_cli: %s\n", response.get("error").asString().c_str());
        return false;
    }
    result = response.get("result");
    return true;
}

// arcstat-style numbers: 1.2K, 34M, 5.6G (powers of 1000 for counts, 1024 for sizes).
std::string nice(double v, bool bytes) {
    static const char* units = " KMGTPE";
    const double base = bytes ? 1024.0 : 1000.0;
    int u = 0;
    while (v >= base && u < 6) {
        v /= base;
        ++u;
    }
    char buf[32];
    if (u == 0) std::snprintf(buf, sizeof buf, "%.0f", v);
    else std::snprintf(buf, sizeof buf, v < 10 ? "%.1f%c" : "%.0f%c", v, units[u]);
    return buf;
}

using Stats = std::map<std::string, double>;

Stats flatten(const Value& r) {
    Stats s;
    for (const auto& [k, v] : r.get("arcstats").members()) s[k] = double(v.asInt());
    for (const auto& [k, v] : r.get("zfetchstats").members()) s["zfetch_" + k] = double(v.asInt());
    return s;
}

struct Field {
    const char* name;
    int width;
    const char* help;
};

const std::vector<Field>& fields() {
    static const std::vector<Field> f = {
        {"time", 8, "time of the sample"},
        {"read", 5, "ARC accesses per second"},
        {"hits", 5, "ARC hits per second"},
        {"miss", 5, "ARC misses per second"},
        {"hit%", 4, "ARC hit percentage"},
        {"miss%", 5, "ARC miss percentage"},
        {"dread", 5, "demand accesses per second"},
        {"dh%", 4, "demand hit percentage"},
        {"ddread", 6, "demand data accesses per second"},
        {"ddh%", 4, "demand data hit percentage"},
        {"dmread", 6, "demand metadata accesses per second"},
        {"dmh%", 4, "demand metadata hit percentage"},
        {"pread", 5, "prefetch accesses per second"},
        {"ph%", 4, "prefetch hit percentage"},
        {"pdh", 5, "demand hits on prefetched buffers per second"},
        {"mrug", 5, "MRU ghost hits per second"},
        {"mfug", 5, "MFU ghost hits per second"},
        {"evict", 5, "evictions per second"},
        {"mru", 5, "MRU size"},
        {"mfu", 5, "MFU size"},
        {"meta", 5, "metadata size"},
        {"size", 5, "ARC size"},
        {"c", 5, "ARC target size"},
        {"p", 5, "MRU target size"},
        {"avail", 5, "memory available to the system"},
        {"l2read", 6, "L2ARC accesses per second"},
        {"l2hit%", 6, "L2ARC hit percentage"},
        {"l2size", 6, "L2ARC size"},
        {"l2bytes", 7, "L2ARC bytes read per second"},
    };
    return f;
}

std::string cell(const std::string& f, const Stats& now, const Stats& before, double secs) {
    auto d = [&](const char* k) {
        auto a = now.find(k), b = before.find(k);
        const double x = a == now.end() ? 0 : a->second, y = b == before.end() ? 0 : b->second;
        return x >= y ? x - y : 0.0;
    };
    auto v = [&](const char* k) {
        auto a = now.find(k);
        return a == now.end() ? 0.0 : a->second;
    };
    auto rate = [&](double x) { return nice(x / secs, false); };
    auto pct = [](double h, double total) { return total > 0 ? std::to_string(int(h * 100.0 / total + 0.5)) : std::string("0"); };
    const double ddh = d("demand_data_hits"), ddm = d("demand_data_misses"), dmh = d("demand_metadata_hits"),
                 dmm = d("demand_metadata_misses"), pdh = d("prefetch_data_hits"), pdm = d("prefetch_data_misses"),
                 pmh = d("prefetch_metadata_hits"), pmm = d("prefetch_metadata_misses");
    const double hits = d("hits"), miss = d("misses");
    if (f == "time") {
        char buf[16];
        const std::time_t t = std::time(nullptr);
        std::strftime(buf, sizeof buf, "%H:%M:%S", std::localtime(&t));
        return buf;
    }
    if (f == "read") return rate(hits + miss);
    if (f == "hits") return rate(hits);
    if (f == "miss") return rate(miss);
    if (f == "hit%") return pct(hits, hits + miss);
    if (f == "miss%") return pct(miss, hits + miss);
    if (f == "dread") return rate(ddh + ddm + dmh + dmm);
    if (f == "dh%") return pct(ddh + dmh, ddh + ddm + dmh + dmm);
    if (f == "ddread") return rate(ddh + ddm);
    if (f == "ddh%") return pct(ddh, ddh + ddm);
    if (f == "dmread") return rate(dmh + dmm);
    if (f == "dmh%") return pct(dmh, dmh + dmm);
    if (f == "pread") return rate(pdh + pdm + pmh + pmm);
    if (f == "ph%") return pct(pdh + pmh, pdh + pdm + pmh + pmm);
    if (f == "pdh") return rate(d("demand_hit_predictive_prefetch"));
    if (f == "mrug") return rate(d("mru_ghost_hits"));
    if (f == "mfug") return rate(d("mfu_ghost_hits"));
    if (f == "evict") return rate(d("evictions"));
    if (f == "mru") return nice(v("mru_size"), true);
    if (f == "mfu") return nice(v("mfu_size"), true);
    if (f == "meta") return nice(v("metadata_size"), true);
    if (f == "size") return nice(v("size"), true);
    if (f == "c") return nice(v("c"), true);
    if (f == "p") return nice(v("p"), true);
    if (f == "avail") return nice(v("memory_available_bytes"), true);
    if (f == "l2read") return rate(d("l2_hits") + d("l2_misses"));
    if (f == "l2hit%") return pct(d("l2_hits"), d("l2_hits") + d("l2_misses"));
    if (f == "l2size") return nice(v("l2_asize"), true);
    if (f == "l2bytes") return nice(d("l2_read_bytes") / secs, true);
    return "-";
}

int arcstat(Conn& c, const std::vector<std::string>& args, bool jsonOut) {
    bool all = false;
    std::vector<std::string> cols = {"time", "read", "ddread", "ddh%", "dmread", "dmh%", "pread", "ph%", "size", "c", "avail"};
    std::vector<long> nums;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "-a") all = true;
        else if (a == "-v") {
            for (const Field& f : fields()) std::printf("%-8s %s\n", f.name, f.help);
            return 0;
        } else if (a == "-f" && i + 1 < args.size()) {
            cols.clear();
            std::string list = args[++i];
            size_t pos = 0;
            while (pos <= list.size()) {
                size_t comma = list.find(',', pos);
                if (comma == std::string::npos) comma = list.size();
                std::string name = list.substr(pos, comma - pos);
                bool known = false;
                for (const Field& f : fields()) known = known || name == f.name;
                if (!known) {
                    std::fprintf(stderr, "userzfs_cli: arcstat: unknown field '%s' (-v lists them)\n", name.c_str());
                    return 2;
                }
                cols.push_back(name);
                pos = comma + 1;
            }
        } else if (a == "flush") {
            Value r;
            return call(c, control::makeRequest("arc.flush"), r, jsonOut) ? 0 : 1;
        } else if (!a.empty() && std::isdigit(static_cast<unsigned char>(a[0]))) {
            nums.push_back(std::atol(a.c_str()));
        } else {
            std::fprintf(stderr, "usage: userzfs_cli arcstat [-a | -v] [-f field,...] [interval [count]] | flush\n");
            return 2;
        }
    }
    Value r;
    if (all || jsonOut) {
        if (!call(c, control::makeRequest("arc.stats"), r, jsonOut)) return 1;
        if (jsonOut) return 0;
        for (const char* group : {"arcstats", "zfetchstats"}) {
            std::printf("%s\n", group);
            for (const auto& [k, v] : r.get(group).members())
                std::printf("  %-34s %lld\n", k.c_str(), static_cast<long long>(v.asInt()));
        }
        for (const Value& d : r.get("cache_devices").items())
            std::printf("cache device %s (pool %s, %s): %s of %s, %lld entries, %lld log blocks, %lld hits, %lld misses, "
                        "%lld checksum errors; rebuild: %s\n",
                        d.get("path").asString().c_str(), d.get("pool").asString().c_str(), d.get("state").asString().c_str(),
                        nice(double(d.get("allocated").asInt()), true).c_str(),
                        nice(double(d.get("size").asInt()), true).c_str(), static_cast<long long>(d.get("entries").asInt()),
                        static_cast<long long>(d.get("log_blocks").asInt()),
                        static_cast<long long>(d.get("hits").asInt()), static_cast<long long>(d.get("misses").asInt()),
                        static_cast<long long>(d.get("checksum_errors").asInt()), d.get("rebuild").asString().c_str());
        return 0;
    }
    const long interval = nums.empty() ? 0 : std::max(1L, nums[0]);
    const long count = nums.size() > 1 ? nums[1] : (interval ? -1 : 1);
    auto header = [&] {
        std::string line;
        for (const std::string& f : cols)
            for (const Field& d : fields())
                if (f == d.name) {
                    char buf[32];
                    std::snprintf(buf, sizeof buf, "%*s ", d.width, d.name);
                    line += buf;
                }
        std::printf("%s\n", line.c_str());
    };
    if (!call(c, control::makeRequest("arc.stats"), r, false)) return 1;
    Stats before;   // first line: totals since the daemon started (as arcstat)
    Stats now = flatten(r);
    auto t0 = std::chrono::steady_clock::now();
    double secs = 1;
    for (long n = 0; count < 0 || n < count; ++n) {
        if (n % 20 == 0) header();
        std::string line;
        for (const std::string& f : cols)
            for (const Field& d : fields())
                if (f == d.name) {
                    char buf[48];
                    std::snprintf(buf, sizeof buf, "%*s ", d.width, cell(f, now, before, secs).c_str());
                    line += buf;
                }
        std::printf("%s\n", line.c_str());
        std::fflush(stdout);
        if (count >= 0 && n + 1 >= count) break;
        std::this_thread::sleep_for(std::chrono::seconds(interval));
        before = now;
        if (!call(c, control::makeRequest("arc.stats"), r, false)) return 1;
        now = flatten(r);
        const auto t1 = std::chrono::steady_clock::now();
        secs = std::max(0.001, std::chrono::duration<double>(t1 - t0).count());
        t0 = t1;
    }
    return 0;
}

int tunable(Conn& c, const std::vector<std::string>& args, bool jsonOut) {
    const std::string sub = args.empty() ? "list" : args[0];
    Value a = Value::object();
    if (sub == "get" || sub == "set") {
        if (args.size() < (sub == "set" ? 3u : 2u)) {
            std::fprintf(stderr, "usage: userzfs_cli tunable get NAME | set NAME VALUE | list\n");
            return 2;
        }
        a.set("name", args[1]);
        if (sub == "set") {
            const std::string& v = args[2];
            bool digits = !v.empty();
            for (char ch : v) digits = digits && std::isdigit(static_cast<unsigned char>(ch));
            if (digits) a.set("value", static_cast<long long>(std::strtoull(v.c_str(), nullptr, 10)));
            else a.set("value", v);
        }
    } else if (sub != "list") {
        std::fprintf(stderr, "usage: userzfs_cli tunable get NAME | set NAME VALUE | list\n");
        return 2;
    }
    Value r;
    if (!call(c, control::makeRequest("tunable." + sub, a), r, jsonOut)) return 1;
    if (jsonOut) return 0;
    if (sub == "list") {
        std::printf("%-28s %20s %20s  %s\n", "NAME", "VALUE", "EFFECTIVE", "DESCRIPTION");
        for (const Value& t : r.get("tunables").items())
            std::printf("%-28s %20lld %20lld  %s\n", t.get("name").asString().c_str(),
                        static_cast<long long>(t.get("value").asInt()), static_cast<long long>(t.get("effective").asInt()),
                        t.get("description").asString().c_str());
        return 0;
    }
    std::printf("%s %lld", r.get("name").asString().c_str(), static_cast<long long>(r.get("value").asInt()));
    if (r.has("effective") && r.get("effective").asInt() != r.get("value").asInt())
        std::printf(" (effective %lld)", static_cast<long long>(r.get("effective").asInt()));
    std::printf("\n");
    return 0;
}

} // namespace

int runCacheCommand(const std::string& socketPath, const std::string& group, const std::vector<std::string>& args,
                    bool jsonOut) {
    Conn c;
    std::string error;
    c.fd = control::connectUnix(socketPath, error);
    if (c.fd < 0) {
        std::fprintf(stderr, "userzfs_cli: cannot reach userzfsd: %s\n", error.c_str());
        return 1;
    }
    return group == "arcstat" ? arcstat(c, args, jsonOut) : tunable(c, args, jsonOut);
}

} // namespace userzfs::cli
