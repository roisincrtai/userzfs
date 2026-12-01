// zfs_format.cpp — see zfs_format.h.

#include "zfs_format.h"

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

void printVdev(const Value& v, int depth, const std::string& poolName, std::vector<std::vector<std::string>>& rows) {
    std::string name;
    if (depth == 0) name = poolName;
    else if (v.has("path")) name = v.get("path").asString();
    else name = v.get("type").asString() + "-" + std::to_string(u64(v.get("id")));
    rows.push_back({std::string(size_t(depth) * 2, ' ') + name, v.get("state").asString(), "0", "0", "0"});
    for (const Value& c : v.get("children").items()) printVdev(c, depth + 1, poolName, rows);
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
                std::printf("status: The pool is imported read-write (last txg %llu).\nconfig:\n\n", u64(p.get("txg")));
            else
                std::printf("status: The pool is imported read-only (txg %llu).\nconfig:\n\n", u64(p.get("txg")));
            std::vector<std::vector<std::string>> rows;
            printVdev(p.get("vdevs"), 0, p.get("name").asString(), rows);
            std::vector<size_t> w{4, 5};
            for (const auto& row : rows) { w[0] = std::max(w[0], row[0].size()); w[1] = std::max(w[1], row[1].size()); }
            std::printf("\t%-*s  %-*s  %5s %5s %5s\n", int(w[0]), "NAME", int(w[1]), "STATE", "READ", "WRITE", "CKSUM");
            for (const auto& row : rows)
                std::printf("\t%-*s  %-*s  %5s %5s %5s\n", int(w[0]), row[0].c_str(), int(w[1]), row[1].c_str(), row[2].c_str(),
                            row[3].c_str(), row[4].c_str());
            unsigned long long errs = u64(p.get("read_stats").get("checksum_errors"));
            std::printf("\nerrors: %s\n", errs ? (std::to_string(errs) + " checksum errors").c_str() : "No known data errors");
            for (const Value& w2 : p.get("warnings").items()) std::printf("warning: %s\n", w2.asString().c_str());
        }
        return;
    }
    if (sub == "get") {
        std::vector<std::vector<std::string>> rows;
        std::string props = r.get("properties").asString();
        std::vector<std::string> want = props.empty() || props == "all" ? std::vector<std::string>{"size", "health", "guid", "version", "readonly", "txg"}
                                                                         : split(props, ',');
        for (const Value& p : r.get("pools").items()) {
            for (const auto& prop : want) {
                std::string v = "-";
                if (prop == "name") v = p.get("name").asString();
                else if (prop == "health") v = p.get("state").asString();
                else if (prop == "guid") v = p.get("guid").asString();
                else if (prop == "version") v = u64(p.get("version")) == 5000 ? "-" : std::to_string(u64(p.get("version")));
                else if (prop == "readonly") v = p.get("readonly").isBool() && !p.get("readonly").asBool() ? "off" : "on";
                else if (prop == "txg") v = std::to_string(u64(p.get("txg")));
                else if (prop == "size") {
                    unsigned long long s = 0;
                    for (const Value& t : p.get("vdevs").get("children").items()) s += u64(t.get("asize"));
                    v = parsable ? std::to_string(s) : niceNumber(s);
                }
                rows.push_back({p.get("name").asString(), prop, v, "-"});
            }
        }
        table({"NAME", "PROPERTY", "VALUE", "SOURCE"}, rows, scripted);
        return;
    }
    std::printf("%s\n", r.dump(true).c_str());
}

void printZfs(const std::string& sub, const std::vector<std::string>& args, const Value& r) {
    if (sub == "create" || sub == "destroy" || sub == "snapshot" || sub == "snap" || sub == "rollback" || sub == "clone" ||
        sub == "hold" || sub == "release")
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
        std::string props = r.get("properties").asString();
        std::vector<std::string> want = props.empty() || props == "all" ? kAllDatasetProperties : split(props, ',');
        std::vector<std::vector<std::string>> rows;
        for (const Value& d : list)
            for (const auto& p : want) rows.push_back({d.get("name").asString(), p, datasetProperty(d, p, parsable), "-"});
        table({"NAME", "PROPERTY", "VALUE", "SOURCE"}, rows, scripted);
        return;
    }
    std::printf("%s\n", r.dump(true).c_str());
}

} // namespace userzfs::cli
