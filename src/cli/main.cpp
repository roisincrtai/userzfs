// main.cpp — userzfs_cli: administration client for userzfsd.
//
//   userzfs_cli [-s SOCKET | -c CONFIG] [--json] <group> <command> [args...]
//
// Groups:
//   zpool ...   same subcommands and options as the official zpool tool
//   zfs ...     same subcommands and options as the official zfs tool
//   daemon      ping | version | status | log-level [LEVEL] | shutdown
//   iscsi       status
//   smb         status

#include "cache_cli.h"
#include "control_protocol.h"
#include "json.h"
#include "zfs_format.h"
#include "paths.h"
#include "yaml.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

using namespace userzfs;
using json::Value;

namespace {

#ifndef USERZFS_DEFAULT_CONFIG
#define USERZFS_DEFAULT_CONFIG "/etc/userzfs/userzfs.yaml"
#endif

void usage(FILE* out) {
    std::fprintf(out,
        "usage: userzfs_cli [-s socket | -c config] [--json] <group> <command> [args...]\n"
        "\n"
        "groups:\n"
        "  zpool <subcommand> [args]   pool administration (zpool syntax)\n"
        "  zfs <subcommand> [args]     dataset administration (zfs syntax)\n"
        "  daemon ping|version|status|stats|log-level [LEVEL]|shutdown\n"
        "  iscsi status\n"
        "  nbd status\n"
        "  ramdisk create NAME SIZE [--sector 4096] | destroy NAME | list\n"
        "  device probe SPEC          (ram:NAME, /dev/..., or a file)\n"
        "  device scan [PATH...]      scan the named devices and folders of vdev files\n"
        "                             (default: the scan list of userzfs.yaml; /dev is never swept)\n"
        "  mkfile SIZE PATH           sparse file for a file vdev\n"
        "  smb status\n"
        "  tunable list | get NAME | set NAME VALUE\n"
        "                             cache tunables (zfs_arc_max, zfs_prefetch_disable, ...)\n"
        "  arcstat [-a | -v] [-f field,...] [interval [count]]\n"
        "                             ARC statistics like arcstat; -a prints every counter\n"
        "  arcstat flush              drop every cached buffer\n"
        "\n"
        "options:\n"
        "  -s socket   control socket of userzfsd\n"
        "  -c config   read the control socket path from this userzfs.yaml\n"
        "              (default: $USERZFS_SOCKET, then " USERZFS_DEFAULT_CONFIG ")\n"
        "  --json      print the daemon's JSON response\n");
}

std::string socketFromConfig(const std::string& path, bool required) {
    try {
        yaml::Node root = yaml::parseFile(path);
        std::string s = root["daemon"].getString("control_socket");
        if (!s.empty()) return s;
    } catch (const std::exception& e) {
        if (required) {
            std::fprintf(stderr, "userzfs_cli: %s\n", e.what());
            std::exit(2);
        }
    }
    return {};
}

std::string humanSize(long long bytes) {
    static const char* units[] = {"B", "K", "M", "G", "T", "P"};
    double v = static_cast<double>(bytes);
    int u = 0;
    while (v >= 1024 && u < 5) {
        v /= 1024;
        ++u;
    }
    char buf[32];
    if (u == 0) std::snprintf(buf, sizeof(buf), "%lld%s", bytes, units[u]);
    else std::snprintf(buf, sizeof(buf), "%.*f%s", v < 10 ? 2 : (v < 100 ? 1 : 0), v, units[u]);
    return buf;
}

std::string describe(const Value& v) {
    switch (v.type()) {
    case Value::Type::String: return v.asString();
    case Value::Type::Bool: return v.asBool() ? "yes" : "no";
    case Value::Type::Int: return std::to_string(v.asInt());
    case Value::Type::Double: {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.1f", v.asDouble());
        return buf;
    }
    default: return v.dump();
    }
}

// --- request building -------------------------------------------------------

Value argvArray(const std::vector<std::string>& args, size_t from) {
    Value a = Value::array();
    for (size_t i = from; i < args.size(); ++i) a.push(args[i]);
    return a;
}

// --- output -----------------------------------------------------------------

void printStatus(const Value& r) {
    std::printf("userzfsd     pid %lld, %s, up %llds\n", static_cast<long long>(r.get("pid").asInt()),
                r.get("mode").asString().c_str(), static_cast<long long>(r.get("uptime_seconds").asInt()));
    std::printf("config       %s\n", r.get("config").asString().c_str());
    std::printf("socket       %s\n", r.get("control_socket").asString().c_str());
    std::printf("log level    %s\n", r.get("log_level").asString().c_str());
    std::printf("engine       %s\n", r.get("engine").asString().c_str());
    const auto& pools = r.get("pools").items();
    std::printf("pools        %zu configured\n", pools.size());
    for (const Value& p : pools) {
        std::printf("  %-12s %s\n", p.get("name").asString().c_str(), p.get("state").asString().c_str());
        for (const Value& d : p.get("device_status").items())
            std::printf("    %-24s %s%s\n", d.get("spec").asString().c_str(), d.get("state").asString().c_str(),
                        d.has("error") ? (" (" + d.get("error").asString() + ")").c_str() : "");
    }
    const Value& svc = r.get("services");
    for (const char* name : {"iscsi", "nbd", "smb"}) {
        const Value& s = svc.get(name);
        std::string state = !s.get("enabled").asBool() ? "disabled"
                          : s.get("running").asBool()  ? "running"
                                                       : "not running";
        if (s.has("portal")) state += " on " + s.get("portal").asString();
        if (s.has("error")) state += " (" + s.get("error").asString() + ")";
        std::printf("%-12s %s\n", name, state.c_str());
    }
}

void printIscsi(const Value& r) {
    std::string state = !r.get("enabled").asBool() ? "disabled"
                      : r.get("running").asBool()  ? "running"
                                                   : "not running";
    std::printf("portal %s:%lld  %s\n", r.get("address").asString().c_str(),
                static_cast<long long>(r.get("port").asInt()), state.c_str());
    if (r.has("error")) std::printf("error: %s\n", r.get("error").asString().c_str());
    for (const Value& t : r.get("targets").items()) {
        std::printf("\ntarget %s%s\n", t.get("iqn").asString().c_str(),
                    t.get("alias").asString().empty() ? "" : (" (" + t.get("alias").asString() + ")").c_str());
        std::printf("  %-4s %-7s %-9s %-6s %-3s %-8s %s\n", "LUN", "BACKEND", "SIZE", "BLOCK", "RO", "STATE", "SOURCE");
        for (const Value& l : t.get("luns").items()) {
            std::string st = l.get("online").asBool() ? "online" : "offline";
            std::printf("  %-4lld %-7s %-9s %-6lld %-3s %-8s %s%s\n", static_cast<long long>(l.get("lun").asInt()),
                        l.get("backend").asString().c_str(), humanSize(l.get("size").asInt()).c_str(),
                        static_cast<long long>(l.get("block_size").asInt()),
                        l.get("readonly").asBool() ? "yes" : "no", st.c_str(), l.get("source").asString().c_str(),
                        l.has("error") ? ("  [" + l.get("error").asString() + "]").c_str() : "");
        }
        const auto& sessions = t.get("sessions").items();
        if (sessions.empty()) {
            std::printf("  no sessions\n");
        } else {
            for (const Value& s : sessions)
                std::printf("  session %s from %s, read %s, written %s\n", s.get("initiator").asString().c_str(),
                            s.get("address").asString().c_str(), humanSize(s.get("bytes_read").asInt()).c_str(),
                            humanSize(s.get("bytes_written").asInt()).c_str());
        }
    }
}

void printSmb(const Value& r) {
    std::string state = !r.get("enabled").asBool() ? "disabled"
                      : r.get("running").asBool()  ? "running"
                                                   : "not running";
    std::printf("smb %s:%lld  %s, %lld connection(s), %lld session(s)\n", r.get("address").asString().c_str(),
                static_cast<long long>(r.get("port").asInt()), state.c_str(),
                static_cast<long long>(r.get("connections").asInt()), static_cast<long long>(r.get("sessions").asInt()));
    if (r.has("error")) std::printf("error: %s\n", r.get("error").asString().c_str());
    for (const Value& s : r.get("shares").items())
        std::printf("  share %-12s dataset %-20s %-10s %s\n", s.get("name").asString().c_str(),
                    s.get("dataset").asString().c_str(), s.get("readonly").asBool() ? "read-only" : "read-write",
                    s.get("online").asBool() ? "online"
                    : ("offline: " + (s.has("error") ? s.get("error").asString() : std::string())).c_str());
}

void printNbd(const Value& r) {
    std::string state = !r.get("enabled").asBool() ? "disabled"
                      : r.get("running").asBool()  ? "running"
                                                   : "not running";
    std::printf("nbd %s:%lld%s  %s, %lld connection(s)\n", r.get("address").asString().c_str(),
                static_cast<long long>(r.get("port").asInt()),
                r.get("unix_socket").asString().empty() ? "" : (" + " + r.get("unix_socket").asString()).c_str(),
                state.c_str(), static_cast<long long>(r.get("connections").asInt()));
    if (r.has("error")) std::printf("error: %s\n", r.get("error").asString().c_str());
    std::printf("  %-16s %-7s %-9s %-6s %-3s %-8s %s\n", "EXPORT", "BACKEND", "SIZE", "BLOCK", "RO", "STATE", "SOURCE");
    for (const Value& e : r.get("exports").items()) {
        std::printf("  %-16s %-7s %-9s %-6lld %-3s %-8s %s%s\n", e.get("name").asString().c_str(),
                    e.get("backend").asString().c_str(), humanSize(e.get("size").asInt()).c_str(),
                    static_cast<long long>(e.get("block_size").asInt()), e.get("readonly").asBool() ? "yes" : "no",
                    e.get("online").asBool() ? "online" : "offline", e.get("source").asString().c_str(),
                    e.has("error") ? ("  [" + e.get("error").asString() + "]").c_str() : "");
    }
}

void printDevices(const Value& list) {
    std::printf("%-20s %-7s %-9s %-7s %-12s %s\n", "NAME", "KIND", "SIZE", "SECTOR", "READ", "WRITTEN");
    for (const Value& d : list.items())
        std::printf("%-20s %-7s %-9s %-7lld %-12s %s\n", d.get("name").asString().c_str(), d.get("kind").asString().c_str(),
                    humanSize(d.get("size").asInt()).c_str(), static_cast<long long>(d.get("logical_sector").asInt()),
                    humanSize(d.get("bytes_read").asInt()).c_str(), humanSize(d.get("bytes_written").asInt()).c_str());
}

void printGeneric(const Value& r) {
    for (const auto& [k, v] : r.members()) std::printf("%-14s %s\n", k.c_str(), describe(v).c_str());
}

} // namespace

int main(int argc, char** argv) {
    std::string socketPath;
    std::string configPath;
    bool jsonOut = false;
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (args.empty() && a == "-s" && i + 1 < argc) socketPath = argv[++i];
        else if (args.empty() && a == "-c" && i + 1 < argc) configPath = argv[++i];
        else if (args.empty() && a == "--json") jsonOut = true;
        else if (args.empty() && (a == "-h" || a == "--help" || a == "help")) { usage(stdout); return 0; }
        else args.push_back(a);
    }
    if (args.empty()) {
        usage(stderr);
        return 2;
    }

    if (socketPath.empty() && !configPath.empty()) socketPath = socketFromConfig(configPath, true);
    if (socketPath.empty()) {
        if (const char* env = std::getenv("USERZFS_SOCKET")) socketPath = env;
    }
    if (socketPath.empty()) socketPath = socketFromConfig(paths::defaultConfigPath(USERZFS_DEFAULT_CONFIG), false);
    if (socketPath.empty()) socketPath = control::kDefaultSocketPath;

    // Build the request.
    const std::string& group = args[0];
    if (group == "tunable" || group == "arcstat")
        return cli::runCacheCommand(socketPath, group, std::vector<std::string>(args.begin() + 1, args.end()), jsonOut);
    std::string sub = args.size() > 1 ? args[1] : "";
    Value request;
    std::string kind;  // how to print the result
    if (group == "zpool" || group == "zfs") {
        if (sub.empty()) {
            std::fprintf(stderr, "userzfs_cli: %s needs a subcommand\n", group.c_str());
            return 2;
        }
        if (sub == "recv") sub = "receive";
        if (sub == "snap") sub = "snapshot";
        if (sub == "umount") sub = "unmount";
        Value a = Value::object();
        a.set("argv", argvArray(args, 2));
        request = control::makeRequest(group + "." + sub, a);
        kind = group + "." + sub;
    } else if (group == "daemon") {
        static const std::set<std::string> cmds = {"ping", "version", "status", "stats", "log-level", "shutdown"};
        if (!cmds.count(sub)) {
            std::fprintf(stderr, "userzfs_cli: daemon commands: ping, version, status, stats, log-level, shutdown\n");
            return 2;
        }
        Value a = Value::object();
        if (sub == "log-level" && args.size() > 2) a.set("level", args[2]);
        request = control::makeRequest("daemon." + (sub == "log-level" ? std::string("log_level") : sub), a);
        kind = "daemon." + sub;
    } else if (group == "ramdisk" && (sub == "list" || sub == "create" || sub == "destroy")) {
        Value a = Value::object();
        if (sub == "create") {
            if (args.size() < 4) { std::fprintf(stderr, "usage: userzfs_cli ramdisk create NAME SIZE [--sector 4096]\n"); return 2; }
            a.set("name", args[2]);
            a.set("size", args[3]);
            if (args.size() >= 6 && args[4] == "--sector") a.set("sector_size", std::atoll(args[5].c_str()));
        } else if (sub == "destroy") {
            if (args.size() < 3) { std::fprintf(stderr, "usage: userzfs_cli ramdisk destroy NAME\n"); return 2; }
            a.set("name", args[2]);
        }
        request = control::makeRequest("ramdisk." + sub, a);
        kind = "ramdisk." + sub;
    } else if (group == "device" && sub == "scan") {
        Value a = Value::object();
        a.set("paths", argvArray(args, 2));
        request = control::makeRequest("device.scan", a);
        kind = "device.scan";
    } else if (group == "device" && sub == "probe") {
        if (args.size() < 3) { std::fprintf(stderr, "usage: userzfs_cli device probe SPEC\n"); return 2; }
        Value a = Value::object();
        a.set("spec", args[2]);
        request = control::makeRequest("device.probe", a);
        kind = "device.probe";
    } else if (group == "mkfile") {
        if (args.size() < 3) { std::fprintf(stderr, "usage: userzfs_cli mkfile SIZE PATH\n"); return 2; }
        Value a = Value::object();
        a.set("size", args[1]);
        a.set("path", args[2]);
        request = control::makeRequest("device.mkfile", a);
        kind = "device.mkfile";
    } else if ((group == "iscsi" || group == "smb" || group == "nbd") && sub == "status") {
        request = control::makeRequest(group + ".status");
        kind = group + ".status";
    } else {
        std::fprintf(stderr, "userzfs_cli: unknown command '%s%s%s'\n", group.c_str(), sub.empty() ? "" : " ",
                     sub.c_str());
        usage(stderr);
        return 2;
    }

    std::string error;
    int fd = control::connectUnix(socketPath, error);
    if (fd < 0) {
        std::fprintf(stderr, "userzfs_cli: cannot reach userzfsd: %s\n", error.c_str());
        return 1;
    }
    Value response;
    if (!control::sendMessage(fd, request) || !control::recvMessage(fd, response, &error)) {
        std::fprintf(stderr, "userzfs_cli: %s\n", error.empty() ? "connection failed" : error.c_str());
        ::close(fd);
        return 1;
    }
    ::close(fd);

    if (jsonOut) {
        std::printf("%s\n", response.dump(true).c_str());
        return response.get("ok").asBool() ? 0 : 1;
    }
    if (!response.get("ok").asBool()) {
        std::fprintf(stderr, "userzfs_cli: %s\n", response.get("error").asString().c_str());
        return 1;
    }
    const Value& r = response.get("result");
    if (kind == "daemon.ping") std::printf("userzfsd is alive\n");
    else if (kind == "daemon.version" || kind == "zpool.version" || kind == "zfs.version") {
        std::printf("userzfs-%s\nlibuserzfs-%s (pool version %lld)\n", r.get("userzfsd").asString().c_str(),
                    r.get("libuserzfs").asString().c_str(), static_cast<long long>(r.get("pool_version").asInt()));
    } else if (kind == "daemon.status") printStatus(r);
    else if (kind == "daemon.shutdown") std::printf("userzfsd is shutting down\n");
    else if (kind == "daemon.stats") {
        std::printf("%-8s %12s %12s %12s %12s\n", "SOURCE", "READS", "WRITES", "READ", "WRITTEN");
        for (const char* src : {"iscsi", "nbd", "devices"}) {
            const Value& c = r.get(src);
            std::printf("%-8s %12lld %12lld %12s %12s\n", src, static_cast<long long>(c.get("reads").asInt()),
                        static_cast<long long>(c.get("writes").asInt()), humanSize(c.get("bytes_read").asInt()).c_str(),
                        humanSize(c.get("bytes_written").asInt()).c_str());
        }
    }
    else if (kind == "daemon.log-level") std::printf("log level %s\n", r.get("level").asString().c_str());
    else if (kind == "iscsi.status") printIscsi(r);
    else if (kind == "smb.status") printSmb(r);
    else if (kind == "nbd.status") printNbd(r);
    else if (kind == "ramdisk.list") {
        if (r.get("ramdisks").items().empty()) std::printf("no RAM disks\n");
        else printDevices(r.get("ramdisks"));
    } else if (kind == "ramdisk.create") std::printf("RAM disk %s created\n", args[2].c_str());
    else if (kind == "ramdisk.destroy") std::printf("RAM disk %s destroyed\n", args[2].c_str());
    else if (kind == "device.mkfile") std::printf("created %s (%s)\n", args[2].c_str(), args[1].c_str());
    else if (kind == "device.scan") {
        if (r.get("scanned").items().empty()) std::printf("nothing to scan: name devices or folders, or set 'scan' in userzfs.yaml\n");
        else if (r.get("devices").items().empty()) std::printf("no devices found\n");
        else printDevices(r.get("devices"));
        for (const Value& e : r.get("errors").items())
            std::fprintf(stderr, "%s: %s\n", e.get("path").asString().c_str(), e.get("error").asString().c_str());
    } else if (kind == "device.probe") {
        Value one = Value::array();
        one.push(r);
        printDevices(one);
    }
    else if (kind.rfind("zpool.", 0) == 0) cli::printZpool(kind.substr(6), std::vector<std::string>(args.begin() + 1, args.end()), r);
    else if (kind.rfind("zfs.", 0) == 0) cli::printZfs(kind.substr(4), std::vector<std::string>(args.begin() + 1, args.end()), r);
    else printGeneric(r);
    return 0;
}
