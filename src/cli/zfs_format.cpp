// zfs_format.cpp — see zfs_format.h.

#include "zfs_format.h"

#include <cstdlib>
#include <algorithm>
#include <cstdio>
#include <ctime>
#include <map>

namespace userzfs::cli {

using json::Value;

namespace {

bool hasFlag(const std::vector<std::string>& args, char flag) {
    for (const auto& a : args)
        if (a.size() > 1 && a[0] == '-' && a[1] != '-' && a.find(flag) != std::string::npos && a != "-o" && a != "-t" &&
            a != "-d" && a != "-s" && a != "-S")
            return true;
    return false;
}

std::string optionValue(const std::vector<std::string>& args, const std::string& opt) {
    for (size_t i = 0; i + 1 < args.size(); ++i)
        if (args[i] == opt) return args[i + 1];
    return "";
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t start = 0;
    for (;;) {
        size_t p = s.find(sep, start);
        out.push_back(s.substr(start, p == std::string::npos ? std::string::npos : p - start));
        if (p == std::string::npos) break;
        start = p + 1;
    }
    return out;
}

unsigned long long u64(const Value& v) {
    if (v.isString()) return std::strtoull(v.asString().c_str(), nullptr, 10);
    return static_cast<unsigned long long>(v.asInt());
}

// Prints rows as a table: columns padded to their widest cell, or
// tab-separated without a header when scripted (-H).
void table(const std::vector<std::string>& header, const std::vector<std::vector<std::string>>& rows, bool scripted) {
    if (scripted) {
        for (const auto& r : rows) {
            for (size_t i = 0; i < r.size(); ++i) std::printf("%s%s", i ? "\t" : "", r[i].c_str());
            std::printf("\n");
        }
        return;
    }
    std::vector<size_t> w(header.size());
    for (size_t i = 0; i < header.size(); ++i) w[i] = header[i].size();
    for (const auto& r : rows)
        for (size_t i = 0; i < r.size() && i < w.size(); ++i) w[i] = std::max(w[i], r[i].size());
    auto line = [&](const std::vector<std::string>& r) {
        for (size_t i = 0; i < r.size(); ++i) {
            if (i + 1 == r.size()) std::printf("%s", r[i].c_str());
            else std::printf("%-*s  ", int(w[i]), r[i].c_str());
        }
        std::printf("\n");
    };
    line(header);
    for (const auto& r : rows) line(r);
}

std::string upper(std::string s) {
    for (auto& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

// The value of one dataset property as zfs prints it.
std::string datasetProperty(const Value& d, const std::string& prop, bool parsable) {
    auto size = [&](const char* key) {
        if (!d.has(key)) return std::string("-");
        unsigned long long v = u64(d.get(key));
        return parsable ? std::to_string(v) : niceNumber(v);
    };
    const std::string type = d.get("type").asString();
    if (prop == "name") return d.get("name").asString();
    if (prop == "type") return type;
    if (prop == "used") return size("used");
    if (prop == "refer" || prop == "referenced") return size("referenced");
    if (prop == "logicalreferenced" || prop == "lrefer") return size("logicalreferenced");
    if (prop == "volsize") return type == "volume" || d.get("volume_snapshot").asBool() ? size("volsize") : "-";
    if (prop == "volblocksize") return type == "volume" ? size("volblocksize") : "-";
    if (prop == "origin") return d.has("origin") ? d.get("origin").asString() : "-";
    if (prop == "guid") return d.get("guid").asString();
    if (prop == "objsetid") return std::to_string(u64(d.get("objsetid")));
    if (prop == "createtxg") return std::to_string(u64(d.get("createtxg")));
    if (prop == "creation") {
        time_t t = time_t(u64(d.get("creation")));
        if (parsable) return std::to_string(t);
        char buf[64];
        std::strftime(buf, sizeof buf, "%a %b %e %H:%M %Y", std::localtime(&t));
        return buf;
    }
    if (prop == "compressratio" || prop == "refcompressratio") return d.get("compressratio").asString();
    if (prop == "readonly") return d.has("readonly") ? d.get("readonly").asString() : "on";
    if (prop == "avail" || prop == "available") {
        if (!d.has("available")) return "-";
        return parsable ? std::to_string(u64(d.get("available"))) : niceNumber(u64(d.get("available")));
    }
    if (prop == "mountpoint" || prop == "mounted") return "-";
    return "-";
}

const std::vector<std::string> kAllDatasetProperties = {
    "type", "creation", "used", "available", "referenced", "compressratio", "readonly", "createtxg", "guid",
    "logicalreferenced", "objsetid", "origin", "volsize", "volblocksize", "refcompressratio"};

// zfs get / zpool get rows: NAME PROPERTY VALUE [RECEIVED] SOURCE, or the
// -o columns; -p prints the parsable values, -H drops the header.
void printPropertyRows(const std::vector<std::string>& args, const Value& r) {
    const bool scripted = hasFlag(args, 'H'), parsable = hasFlag(args, 'p');
    std::string cols = optionValue(args, "-o");
    std::vector<std::string> fields = cols.empty() || cols == "all" ? std::vector<std::string>{"name", "property", "value", "source"}
                                                                      : split(cols, ',');
    if (cols == "all") fields = {"name", "property", "value", "received", "source"};
    std::vector<std::string> header;
    for (const auto& f : fields) header.push_back(upper(f));
    std::vector<std::vector<std::string>> rows;
    for (const Value& p : r.get("properties").items()) {
        std::vector<std::string> row;
        for (const auto& f : fields) {
            if (f == "name") row.push_back(p.get("name").asString());
            else if (f == "property") row.push_back(p.get("property").asString());
            else if (f == "value") row.push_back(parsable ? p.get("parsable").asString() : p.get("value").asString());
            else if (f == "source") row.push_back(p.get("source").asString());
            else if (f == "received") row.push_back(p.has("received") ? p.get("received").asString() : "-");
            else row.push_back("-");
        }
        rows.push_back(row);
    }
    table(header, rows, scripted);
}

// ctime() without the newline.
std::string ctimeText(unsigned long long t) {
    time_t tt = time_t(t);
    char buf[64];
    std::strftime(buf, sizeof buf, "%a %b %e %H:%M:%S %Y", std::localtime(&tt));
    return buf;
}

// The trim column of one leaf (S23 §4.1): with -t every state, else only an active trim.
std::string trimNote(const Value& v, bool verbose) {
    if (!v.has("trim_state")) return "";
    const std::string st = v.get("trim_state").asString();
    if (v.get("trim_unsupported").asBool()) return verbose ? "(trim unsupported)" : "";
    if (!verbose) return st == "active" ? "(trimming)" : "";
    const unsigned long long done = u64(v.get("trim_bytes_done")), est = u64(v.get("trim_bytes_est"));
    const unsigned long long pct = est ? std::min<unsigned long long>(99, done * 100 / est) : 0;
    const std::string when = ctimeText(u64(v.get("trim_action_time")));
    if (st == "active") return "(" + std::to_string(pct) + "% trimmed, started at " + when + ")";
    if (st == "suspended") return "(" + std::to_string(pct) + "% trimmed, suspended, started at " + when + ")";
    if (st == "complete") return "(100% trimmed, completed at " + when + ")";
    return "(untrimmed)";
}

void printVdev(const Value& v, int depth, const std::string& poolName, std::vector<std::vector<std::string>>& rows,
               bool trimVerbose = false) {
    std::string name;
    if (depth == 0) name = poolName;
    else if (v.has("path")) name = v.get("path").asString();
    else name = v.get("type").asString() + "-" + std::to_string(u64(v.get("id")));
    rows.push_back({std::string(size_t(depth) * 2, ' ') + name, v.get("state").asString(),
                    std::to_string(u64(v.get("read_errors"))), std::to_string(u64(v.get("write_errors"))),
                    std::to_string(u64(v.get("checksum_errors"))), trimNote(v, trimVerbose)});
    for (const Value& c : v.get("children").items()) printVdev(c, depth + 1, poolName, rows, trimVerbose);
}

// [D days ]HH:MM:SS
std::string duration(long long secs) {
    if (secs < 0) secs = 0;
    char b[64];
    const long long d = secs / 86400, h = (secs / 3600) % 24, m = (secs / 60) % 60, s = secs % 60;
    if (d) std::snprintf(b, sizeof b, "%lld days %02lld:%02lld:%02lld", d, h, m, s);
    else std::snprintf(b, sizeof b, "%02lld:%02lld:%02lld", h, m, s);
    return b;
}

// The scan: line of zpool status (S22 §5.1).
void printScan(const Value& s) {
    const std::string fn = s.get("function").asString(), st = s.get("state").asString();
    if (fn.empty() || fn == "none") return;
    const unsigned long long start = u64(s.get("start_time")), end = u64(s.get("end_time"));
    const unsigned long long repaired = u64(s.get("repaired")), errors = u64(s.get("errors"));
    if (st == "finished") {
        if (fn == "scrub")
            std::printf("  scan: scrub repaired %s in %s with %llu errors on %s\n", niceNumber(repaired).c_str(),
                        duration((long long)end - (long long)start).c_str(), errors, ctimeText(end).c_str());
        else
            std::printf("  scan: resilvered %s in %s with %llu errors on %s\n", niceNumber(repaired).c_str(),
                        duration((long long)end - (long long)start).c_str(), errors, ctimeText(end).c_str());
        return;
    }
    if (st == "canceled") {
        std::printf("  scan: %s canceled on %s\n", fn.c_str(), ctimeText(end).c_str());
        return;
    }
    if (st != "scanning") return;
    const unsigned long long total = u64(s.get("to_examine")), examined = u64(s.get("examined")),
                             skipped = u64(s.get("skipped")), issued = u64(s.get("issued"));
    const unsigned long long toIssue = total > skipped ? total - skipped : 0;
    const double pct = toIssue ? std::min(100.0, double(issued) * 100.0 / double(toIssue)) : 0.0;
    if (s.get("paused").asBool()) {
        std::printf("  scan: %s paused since %s\n", fn.c_str(), ctimeText(u64(s.get("paused_since"))).c_str());
        std::printf("\t%s started on %s\n", fn.c_str(), ctimeText(start).c_str());
        std::printf("\t%s / %s scanned, %s / %s issued\n", niceNumber(examined).c_str(), niceNumber(total).c_str(),
                    niceNumber(issued).c_str(), niceNumber(toIssue).c_str());
        std::printf("\t%s repaired, %.2f%% done\n", niceNumber(repaired).c_str(), pct);
        return;
    }
    const long long elapsed = std::max<long long>(1, (long long)time(nullptr) - (long long)u64(s.get("pass_start")));
    const unsigned long long scanRate = u64(s.get("pass_examined")) / (unsigned long long)elapsed;
    const unsigned long long issueRate = u64(s.get("pass_issued")) / (unsigned long long)elapsed;
    std::printf("  scan: %s in progress since %s\n", fn.c_str(), ctimeText(start).c_str());
    std::printf("\t%s / %s scanned at %s/s, %s / %s issued at %s/s\n", niceNumber(examined).c_str(), niceNumber(total).c_str(),
                niceNumber(scanRate).c_str(), niceNumber(issued).c_str(), niceNumber(toIssue).c_str(), niceNumber(issueRate).c_str());
    std::string togo = "no estimated completion time";
    if (issueRate > 0 && toIssue > issued) togo = duration((long long)((toIssue - issued) / issueRate)) + " to go";
    std::printf("\t%s repaired, %.2f%% done, %s\n", niceNumber(repaired).c_str(), pct, togo.c_str());
}

bool statusFlag(const std::vector<std::string>& args, char flag) {
    for (const auto& a : args)
        if (a.size() > 1 && a[0] == '-' && a[1] != '-' && a.find(flag) != std::string::npos && a != "-T") return true;
    return false;
}

// zpool history line: "2026-12-01.10:00:00 zpool create ..." (-i internal records, -l long form).
void printHistoryRecord(const Value& r, bool internal, bool longForm) {
    time_t t = time_t(u64(r.get("history time")));
    char when[64];
    std::strftime(when, sizeof when, "%Y-%m-%d.%H:%M:%S", std::localtime(&t));
    std::string line;
    if (r.has("history command")) {
        line = std::string(when) + " " + r.get("history command").asString();
        if (longForm) {
            line += " [user " + std::to_string(u64(r.get("history who")));
            if (r.has("history hostname")) line += " on " + r.get("history hostname").asString();
            line += "]";
        }
    } else if (r.has("internal_name") || r.has("history internal event")) {
        if (!internal) return;
        const std::string op = r.has("internal_name") ? r.get("internal_name").asString()
                                                      : "event " + std::to_string(u64(r.get("history internal event")));
        line = std::string(when) + " [txg:" + std::to_string(u64(r.get("history txg"))) + "] " + op;
        if (r.has("dsname")) line += " " + r.get("dsname").asString() + " (" + std::to_string(u64(r.get("dsid"))) + ")";
        line += " " + r.get("history internal str").asString();
        if (longForm && r.has("history hostname")) line += " [on " + r.get("history hostname").asString() + "]";
    } else if (r.has("ioctl")) {
        if (!internal) return;
        line = std::string(when) + " ioctl " + r.get("ioctl").asString();
    } else {
        return;
    }
    std::printf("%s\n", line.c_str());
}

} // namespace

std::string niceNumber(unsigned long long v) {
    static const char* units = "BKMGTPE";
    if (v < 1024) return std::to_string(v) + "B";
    double x = double(v);
    int u = 0;
    while (x >= 1024 && u < 6) { x /= 1024; ++u; }
    char buf[32];
    if (x < 10) std::snprintf(buf, sizeof buf, "%.2f%c", x, units[u]);
    else if (x < 100) std::snprintf(buf, sizeof buf, "%.1f%c", x, units[u]);
    else std::snprintf(buf, sizeof buf, "%.0f%c", x, units[u]);
    return buf;
}

void printZpool(const std::string& sub, const std::vector<std::string>& args, const Value& r) {
    bool scripted = hasFlag(args, 'H'), parsable = hasFlag(args, 'p');
    if (sub == "import") {
        if (r.has("importable")) {
            if (r.get("importable").items().empty()) { std::printf("no pools available to import\n"); return; }
            for (const Value& p : r.get("importable").items()) {
                std::printf("   pool: %s\n     id: %s\n  state: %s\n", p.get("name").asString().c_str(),
                            p.get("guid").asString().c_str(), p.get("problems").items().empty() ? "ONLINE" : "DEGRADED");
                std::printf(" action: The pool can be imported using its name or numeric identifier.\n");
                if (!p.get("problems").items().empty())
                    for (const Value& pr : p.get("problems").items()) std::printf("   note: %s\n", pr.asString().c_str());
                std::printf(" config:\n\n");
                for (const Value& d : p.get("devices").items()) std::printf("\t  %s\n", d.asString().c_str());
                std::printf("\n");
            }
        } else {
            for (const Value& n : r.get("imported").items())
                std::printf("imported %s%s\n", n.get("name").asString().c_str(), n.get("readonly").asBool() ? " (read-only)" : "");
        }
        return;
    }
    if (sub == "export" || sub == "create" || sub == "sync" || sub == "destroy") return;
    if (sub == "scrub" || sub == "trim" || sub == "clear" || sub == "wait") return;
    if (sub == "history") {
        const bool internal = statusFlag(args, 'i'), longForm = statusFlag(args, 'l');
        for (const Value& h : r.get("history").items()) {
            std::printf("History for '%s':\n", h.get("pool").asString().c_str());
            for (const Value& rec : h.get("records").items()) printHistoryRecord(rec, internal, longForm);
            std::printf("\n");
        }
        return;
    }
    if (sub == "events") {
        if (r.has("cleared")) {
            std::printf("cleared %llu events\n", u64(r.get("cleared")));
            return;
        }
        const bool verbose = statusFlag(args, 'v');
        if (!scripted) std::printf("%-30s %s\n", "TIME", "CLASS");
        for (const Value& e : r.get("events").items()) {
            time_t t = time_t(u64(e.get("time")));
            char when[64];
            std::strftime(when, sizeof when, "%b %e %Y %H:%M:%S", std::localtime(&t));
            char stamp[96];
            std::snprintf(stamp, sizeof stamp, "%s.%09llu", when, u64(e.get("nsec")));
            if (scripted) std::printf("%s\t%s\n", stamp, e.get("class").asString().c_str());
            else std::printf("%-30s %s\n", stamp, e.get("class").asString().c_str());
            if (verbose) {
                std::printf("        class = \"%s\"\n        pool = \"%s\"\n        eid = %llu\n", e.get("class").asString().c_str(),
                            e.get("pool").asString().c_str(), u64(e.get("eid")));
                for (const auto& [k, v] : e.get("fields").members()) std::printf("        %s = \"%s\"\n", k.c_str(), v.asString().c_str());
                std::printf("        time = %llu %llu\n\n", u64(e.get("time")), u64(e.get("nsec")));
            }
        }
        return;
    }
    if (sub == "list" || sub == "iostat") {
        if (r.get("pools").items().empty()) { std::printf("no pools available\n"); return; }
        std::string cols = optionValue(args, "-o");
        std::vector<std::string> props = cols.empty()
            ? std::vector<std::string>{"name", "size", "alloc", "free", "ckpoint", "expandsz", "frag", "cap", "dedup", "health", "altroot"}
            : split(cols, ',');
        std::vector<std::string> header;
        for (const auto& p : props) header.push_back(upper(p));
        std::vector<std::vector<std::string>> rows;
        for (const Value& p : r.get("pools").items()) {
            std::vector<std::string> row;
            for (const auto& prop : props) {
                unsigned long long size = u64(p.get("size"));
                if (prop == "name") row.push_back(p.get("name").asString());
                else if (prop == "size") row.push_back(parsable ? std::to_string(size) : niceNumber(size));
                else if (prop == "health") row.push_back(p.get("health").asString());
                else if (prop == "guid") row.push_back(p.get("guid").asString());
                else if (prop == "readonly") row.push_back(p.get("readonly").isBool() && !p.get("readonly").asBool() ? "off" : "on");
                else if (prop == "alloc" || prop == "allocated") {
                    if (p.has("allocated")) row.push_back(parsable ? std::to_string(u64(p.get("allocated"))) : niceNumber(u64(p.get("allocated"))));
                    else row.push_back("-");
                } else if (prop == "free") {
                    if (p.has("free")) row.push_back(parsable ? std::to_string(u64(p.get("free"))) : niceNumber(u64(p.get("free"))));
                    else row.push_back("-");
                } else row.push_back("-");
            }
            rows.push_back(row);
        }
        table(header, rows, scripted);
        return;
    }
    if (sub == "status") {
        if (r.get("pools").items().empty()) { std::printf("no pools available\n"); return; }
        bool first = true;
        for (const Value& p : r.get("pools").items()) {
            if (!first) std::printf("\n");
            first = false;
            std::printf("  pool: %s\n state: %s\n", p.get("name").asString().c_str(), p.get("state").asString().c_str());
            if (p.get("readonly").isBool() && !p.get("readonly").asBool())
                std::printf("status: The pool is imported read-write (last txg %llu).\n", u64(p.get("txg")));
            else
                std::printf("status: The pool is imported read-only (txg %llu).\n", u64(p.get("txg")));
            if (p.has("scan")) printScan(p.get("scan"));
            std::printf("config:\n\n");
            std::vector<std::vector<std::string>> rows;
            printVdev(p.get("vdevs"), 0, p.get("name").asString(), rows, statusFlag(args, 't'));
            if (!p.get("l2cache").items().empty()) {   // cache devices (L2ARC)
                rows.push_back({"cache", "", "", "", "", ""});
                for (const Value& c : p.get("l2cache").items())
                    rows.push_back({"  " + c.get("path").asString(), c.get("state").asString(),
                                    std::to_string(c.get("io_errors").asInt()), "0",
                                    std::to_string(c.get("checksum_errors").asInt()), ""});
            }
            std::vector<size_t> w{4, 5};
            for (const auto& row : rows) { w[0] = std::max(w[0], row[0].size()); w[1] = std::max(w[1], row[1].size()); }
            std::printf("\t%-*s  %-*s  %5s %5s %5s\n", int(w[0]), "NAME", int(w[1]), "STATE", "READ", "WRITE", "CKSUM");
            for (const auto& row : rows)
                std::printf("\t%-*s  %-*s  %5s %5s %5s%s%s\n", int(w[0]), row[0].c_str(), int(w[1]), row[1].c_str(), row[2].c_str(),
                            row[3].c_str(), row[4].c_str(), row[5].empty() ? "" : "  ", row[5].c_str());
            const unsigned long long logged = u64(p.get("errlog").get("count"));
            const unsigned long long errs = logged ? logged : u64(p.get("read_stats").get("checksum_errors"));
            if (!errs) {
                std::printf("\nerrors: No known data errors\n");
            } else if (logged && statusFlag(args, 'v')) {
                std::printf("\nerrors: Permanent errors have been detected in the following files:\n\n");
                for (const Value& e : p.get("errlog").get("entries").items()) std::printf("        %s\n", e.asString().c_str());
            } else if (logged) {
                std::printf("\nerrors: %llu data errors, use '-v' for a list\n", logged);
            } else {
                std::printf("\nerrors: %llu checksum errors\n", errs);
            }
            for (const Value& w2 : p.get("warnings").items()) std::printf("warning: %s\n", w2.asString().c_str());
        }
        return;
    }
    if (sub == "get") {
        printPropertyRows(args, r);
        return;
    }
    if (sub == "set") return;
    if (sub == "upgrade") {
        if (r.has("supported")) {
            std::printf("This system supports ZFS pool feature flags.\n\nThe following features are supported:\n\n");
            std::printf("FEAT DESCRIPTION\n-------------------------------------------------------------\n");
            for (const Value& f : r.get("supported").items())
                std::printf("%-24s %s%s\n", f.get("name").asString().c_str(), f.get("guid").asString().c_str(),
                            f.get("upgrade").asBool() ? "" : " (not enabled by upgrade)");
            return;
        }
        if (r.has("upgradable")) {
            std::printf("This system supports ZFS pool feature flags.\n\nAll pools are formatted using feature flags.\n\n");
            if (r.get("upgradable").items().empty()) {
                std::printf("Every feature flags pool has all supported and requested features enabled.\n");
                return;
            }
            std::printf("Some supported features are not enabled on the following pools. Once a\nfeature is enabled the pool may become incompatible with software\nthat does not support the feature. See zpool-features(7) for details.\n\n");
            std::printf("POOL  FEATURE\n---------------\n");
            for (const Value& p : r.get("upgradable").items()) {
                std::printf("%s\n", p.get("pool").asString().c_str());
                for (const Value& f : p.get("disabled").items()) std::printf("      %s\n", f.asString().c_str());
            }
            return;
        }
        for (const Value& p : r.get("upgraded").items()) {
            const auto& en = p.get("enabled").items();
            if (en.empty()) {
                std::printf("Pool '%s' already has all supported and requested features enabled.\n", p.get("pool").asString().c_str());
                continue;
            }
            std::printf("Enabled the following features on '%s':\n", p.get("pool").asString().c_str());
            for (const Value& f : en) std::printf("  %s\n", f.asString().c_str());
        }
        return;
    }
    std::printf("%s\n", r.dump(true).c_str());
}

void printZfs(const std::string& sub, const std::vector<std::string>& args, const Value& r) {
    if (sub == "create" || sub == "destroy" || sub == "snapshot" || sub == "snap" || sub == "rollback" || sub == "clone" ||
        sub == "hold" || sub == "release" || sub == "rename" || sub == "promote" || sub == "set" || sub == "inherit")
        return;
    if (sub == "holds") {
        std::vector<std::vector<std::string>> rows;
        for (const Value& h : r.get("holds").items()) {
            time_t t = time_t(u64(h.get("time")));
            char buf[64];
            std::strftime(buf, sizeof buf, "%a %b %e %H:%M %Y", std::localtime(&t));
            rows.push_back({h.get("name").asString(), h.get("tag").asString(), buf});
        }
        table({"NAME", "TAG", "TIMESTAMP"}, rows, hasFlag(args, 'H'));
        return;
    }
    bool scripted = hasFlag(args, 'H'), parsable = hasFlag(args, 'p');
    const auto& list = r.get("datasets").items();
    if (sub == "list") {
        if (list.empty()) { std::printf("no datasets available\n"); return; }
        std::string cols = optionValue(args, "-o");
        std::vector<std::string> props = cols.empty() ? std::vector<std::string>{"name", "used", "avail", "refer", "mountpoint"}
                                                      : split(cols, ',');
        std::vector<std::string> header;
        for (const auto& p : props) header.push_back(upper(p == "referenced" ? "refer" : p == "available" ? "avail" : p));
        std::vector<std::vector<std::string>> rows;
        for (const Value& d : list) {
            std::vector<std::string> row;
            for (const auto& p : props) row.push_back(datasetProperty(d, p, parsable));
            rows.push_back(row);
        }
        table(header, rows, scripted);
        return;
    }
    if (sub == "get") {
        printPropertyRows(args, r);
        return;
    }
    std::printf("%s\n", r.dump(true).c_str());
}

} // namespace userzfs::cli
