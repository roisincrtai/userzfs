// config.cpp — reads userzfs.yaml into the daemon's config model.

#include "config.h"

#include "yaml.h"

#include <set>
#include <stdexcept>

namespace userzfs::daemon {

namespace {

using yaml::Node;

[[noreturn]] void bad(const Node& n, const std::string& msg) { throw yaml::Error(msg, n.line()); }

void checkKeys(const Node& n, const std::set<std::string>& allowed, const std::string& section) {
    if (n.isNull()) return;
    if (!n.isMap()) bad(n, section + ": expected a mapping");
    for (const auto& [k, v] : n.entries())
        if (!allowed.count(k)) bad(v, section + ": unknown key '" + k + "'");
}

std::vector<std::string> stringList(const Node& n, const std::string& what) {
    std::vector<std::string> out;
    if (n.isNull()) return out;
    if (n.isScalar()) {
        out.push_back(n.str());
        return out;
    }
    if (!n.isSeq()) bad(n, what + ": expected a list");
    for (const Node& item : n.items()) out.push_back(item.str());
    return out;
}

void loadDaemon(const Node& n, DaemonSection& d) {
    checkKeys(n, {"control_socket", "pid_file", "log_file", "log_level", "state_dir"}, "daemon");
    d.controlSocket = n.getString("control_socket", d.controlSocket);
    d.pidFile = n.getString("pid_file", d.pidFile);
    d.logFile = n.getString("log_file", d.logFile);
    d.logLevel = n.getString("log_level", d.logLevel);
    d.stateDir = n.getString("state_dir", d.stateDir);
    if (parseLogLevel(d.logLevel) < 0) bad(n["log_level"], "daemon.log_level: unknown level '" + d.logLevel + "'");
    if (d.controlSocket.empty()) bad(n, "daemon.control_socket must not be empty");
}

void loadEngine(const Node& n, EngineSection& e) {
    checkKeys(n, {"memory_limit", "io_threads", "cpu_threads"}, "engine");
    e.memoryLimit = n.getSize("memory_limit", e.memoryLimit);
    e.ioThreads = static_cast<unsigned>(n.getInt("io_threads", e.ioThreads));
    e.cpuThreads = static_cast<unsigned>(n.getInt("cpu_threads", e.cpuThreads));
}

void loadTunables(const Node& n, std::vector<TunableSetting>& out) {
    if (n.isNull()) return;
    if (!n.isMap()) bad(n, "tunables: expected a mapping of tunable names to values");
    for (const auto& [k, v] : n.entries()) {
        if (!v.isScalar()) bad(v, "tunables." + k + ": expected a number or size");
        TunableSetting t;
        t.name = k;
        t.line = v.line();
        try {
            t.value = v.asSize();   // plain numbers and sizes (4G)
        } catch (const yaml::Error&) {
            bad(v, "tunables." + k + ": expected a number or size");
        }
        out.push_back(t);
    }
}

void loadRamDisks(const Node& n, std::vector<RamDiskSection>& out) {
    if (n.isNull()) return;
    if (!n.isSeq()) bad(n, "ramdisks: expected a list");
    std::set<std::string> names;
    for (const Node& r : n.items()) {
        checkKeys(r, {"name", "size", "sector_size"}, "ramdisks[]");
        RamDiskSection rd;
        rd.name = r.getString("name");
        if (rd.name.empty() || rd.name.find_first_of(" /:") != std::string::npos)
            bad(r, "ramdisks[]: name is required and must not contain spaces, '/' or ':'");
        if (!names.insert(rd.name).second) bad(r, "duplicate RAM disk " + rd.name);
        rd.size = r.getSize("size", 0);
        rd.sectorSize = static_cast<unsigned>(r.getInt("sector_size", 512));
        if (rd.sectorSize != 512 && rd.sectorSize != 4096) bad(r, rd.name + ": sector_size must be 512 or 4096");
        if (rd.size < (64ULL << 20) || rd.size % rd.sectorSize) bad(r, rd.name + ": size must be at least 64M and a multiple of sector_size");
        out.push_back(rd);
    }
}

void loadPools(const Node& n, std::vector<PoolSection>& pools) {
    if (n.isNull()) return;
    if (!n.isSeq()) bad(n, "pools: expected a list");
    std::set<std::string> names;
    for (const Node& p : n.items()) {
        checkKeys(p, {"name", "devices", "import", "readonly", "layout"}, "pools[]");
        PoolSection ps;
        ps.name = p.getString("name");
        if (ps.name.empty()) bad(p, "pools[]: name is required");
        if (!names.insert(ps.name).second) bad(p, "pools[]: duplicate pool '" + ps.name + "'");
        ps.devices = stringList(p["devices"], "pools[].devices");
        if (ps.devices.empty()) bad(p, "pool '" + ps.name + "': devices are required");
        ps.import = p.getBool("import", true);
        ps.readOnly = p.getBool("readonly", false);
        ps.layout = p.getString("layout", "stripe");
        if (ps.layout != "stripe" && ps.layout != "mirror" && ps.layout != "raidz1" && ps.layout != "raidz2" &&
            ps.layout != "raidz3")
            bad(p, "pool '" + ps.name + "': layout must be stripe, mirror, raidz1, raidz2 or raidz3");
        pools.push_back(std::move(ps));
    }
}

bool digestFlag(const Node& n, const std::string& key) {
    std::string v = n.getString(key, "none");
    if (v == "none") return false;
    if (v == "crc32c") return true;
    bad(n[key], "iscsi.negotiation." + key + ": use none or crc32c");
}

void loadIscsi(const Node& n, iscsi::IscsiServiceConfig& c, const std::string& stateDir) {
    checkKeys(n, {"enabled", "bonjour", "portal", "negotiation", "targets"}, "iscsi");
    c.stateDir = stateDir;
    c.enabled = n.getBool("enabled", false);
    c.bonjour = n.getBool("bonjour", true);
    const Node& portal = n["portal"];
    checkKeys(portal, {"address", "port"}, "iscsi.portal");
    c.address = portal.getString("address", c.address);
    c.port = static_cast<uint16_t>(portal.getInt("port", c.port));

    const Node& neg = n["negotiation"];
    checkKeys(neg, {"max_recv_data_segment_length", "max_burst_length", "first_burst_length",
                    "initial_r2t", "immediate_data", "header_digest", "data_digest"},
              "iscsi.negotiation");
    c.maxRecvDataSegmentLength =
        static_cast<uint32_t>(neg.getSize("max_recv_data_segment_length", c.maxRecvDataSegmentLength));
    c.maxBurstLength = static_cast<uint32_t>(neg.getSize("max_burst_length", c.maxBurstLength));
    c.firstBurstLength = static_cast<uint32_t>(neg.getSize("first_burst_length", c.firstBurstLength));
    c.initialR2T = neg.getBool("initial_r2t", c.initialR2T);
    c.immediateData = neg.getBool("immediate_data", c.immediateData);
    if (!neg.isNull()) {
        c.headerDigest = digestFlag(neg, "header_digest");
        c.dataDigest = digestFlag(neg, "data_digest");
    }

    const Node& targets = n["targets"];
    if (targets.isNull()) return;
    if (!targets.isSeq()) bad(targets, "iscsi.targets: expected a list");
    std::set<std::string> iqns;
    for (const Node& t : targets.items()) {
        checkKeys(t, {"iqn", "alias", "auth", "luns"}, "iscsi.targets[]");
        iscsi::TargetSpec ts;
        ts.iqn = t.getString("iqn");
        if (ts.iqn.empty()) bad(t, "iscsi.targets[]: iqn is required");
        if (!iqns.insert(ts.iqn).second) bad(t, "duplicate target " + ts.iqn);
        ts.alias = t.getString("alias");
        const Node& auth = t["auth"];
        checkKeys(auth, {"method", "user", "secret", "mutual_user", "mutual_secret"}, "auth");
        std::string method = auth.getString("method", "none");
        if (method == "chap" || method == "mutual_chap") {
            ts.chapRequired = true;
            ts.chapUser = auth.getString("user");
            ts.chapSecret = auth.getString("secret");
            if (ts.chapUser.empty() || ts.chapSecret.size() < 12)
                bad(auth, ts.iqn + ": CHAP needs a user and a secret of at least 12 characters");
            if (method == "mutual_chap") {
                ts.mutualChap = true;
                ts.mutualChapUser = auth.getString("mutual_user");
                ts.mutualChapSecret = auth.getString("mutual_secret");
                if (ts.mutualChapUser.empty() || ts.mutualChapSecret.size() < 12)
                    bad(auth, ts.iqn + ": mutual CHAP needs mutual_user and a mutual_secret of at least 12 characters");
            }
        } else if (method != "none") {
            bad(auth, ts.iqn + ": auth.method must be none, chap or mutual_chap");
        }

        const Node& luns = t["luns"];
        if (!luns.isNull() && !luns.isSeq()) bad(luns, ts.iqn + ": luns must be a list");
        std::set<uint64_t> lunIds;
        for (const Node& l : luns.items()) {
            checkKeys(l, {"lun", "backend", "path", "volume", "size", "block_size", "readonly", "alias"},
                      "luns[]");
            iscsi::LunSpec ls;
            ls.lun = static_cast<uint64_t>(l.getInt("lun", static_cast<long long>(lunIds.size())));
            if (!lunIds.insert(ls.lun).second) bad(l, ts.iqn + ": duplicate LUN " + std::to_string(ls.lun));
            std::string backend = l.getString("backend", "ram");
            ls.path = l.getString("path");
            ls.volume = l.getString("volume");
            ls.sizeBytes = l.getSize("size", 0);
            ls.blockSize = static_cast<uint32_t>(l.getInt("block_size", 512));
            ls.readOnly = l.getBool("readonly", false);
            ls.alias = l.getString("alias");
            if (ls.blockSize != 512 && ls.blockSize != 4096)
                bad(l, ts.iqn + ": block_size must be 512 or 4096");
            if (backend == "ram") {
                ls.backend = iscsi::LunBackend::Ram;
                if (ls.sizeBytes == 0) bad(l, ts.iqn + ": ram LUN needs a size");
            } else if (backend == "file") {
                ls.backend = iscsi::LunBackend::File;
                if (ls.path.empty()) bad(l, ts.iqn + ": file LUN needs a path");
            } else if (backend == "volume") {
                ls.backend = iscsi::LunBackend::Volume;
                if (ls.volume.empty()) bad(l, ts.iqn + ": volume LUN needs volume: pool/dataset");
            } else {
                bad(l, ts.iqn + ": backend must be ram, file or volume");
            }
            if (ls.sizeBytes % ls.blockSize) bad(l, ts.iqn + ": size must be a multiple of block_size");
            ts.luns.push_back(std::move(ls));
        }
        c.targets.push_back(std::move(ts));
    }
}

void loadNbd(const Node& n, nbd::NbdServiceConfig& c) {
    checkKeys(n, {"enabled", "bonjour", "listen", "unix_socket", "exports"}, "nbd");
    c.enabled = n.getBool("enabled", false);
    c.bonjour = n.getBool("bonjour", true);
    const Node& listen = n["listen"];
    checkKeys(listen, {"address", "port"}, "nbd.listen");
    c.address = listen.getString("address", c.address);
    c.port = static_cast<uint16_t>(listen.getInt("port", c.port));
    c.unixSocket = n.getString("unix_socket", "");
    const Node& exports = n["exports"];
    if (exports.isNull()) return;
    if (!exports.isSeq()) bad(exports, "nbd.exports: expected a list");
    std::set<std::string> names;
    for (const Node& e : exports.items()) {
        checkKeys(e, {"name", "description", "backend", "path", "volume", "size", "block_size", "readonly"},
                  "nbd.exports[]");
        nbd::ExportSpec x;
        x.name = e.getString("name");
        if (x.name.empty()) bad(e, "nbd.exports[]: name is required");
        if (x.name.size() > 4096) bad(e, "nbd.exports[]: name too long");
        if (!names.insert(x.name).second) bad(e, "duplicate NBD export " + x.name);
        x.description = e.getString("description");
        x.path = e.getString("path");
        x.volume = e.getString("volume");
        x.sizeBytes = e.getSize("size", 0);
        x.blockSize = static_cast<uint32_t>(e.getInt("block_size", 512));
        x.readOnly = e.getBool("readonly", false);
        if (x.blockSize != 512 && x.blockSize != 4096) bad(e, x.name + ": block_size must be 512 or 4096");
        std::string backend = e.getString("backend", "ram");
        if (backend == "ram") {
            x.backend = nbd::ExportBackend::Ram;
            if (x.sizeBytes == 0) bad(e, x.name + ": ram export needs a size");
        } else if (backend == "file") {
            x.backend = nbd::ExportBackend::File;
            if (x.path.empty()) bad(e, x.name + ": file export needs a path");
        } else if (backend == "volume") {
            x.backend = nbd::ExportBackend::Volume;
            if (x.volume.empty()) bad(e, x.name + ": volume export needs volume: pool/dataset");
        } else {
            bad(e, x.name + ": backend must be ram, file or volume");
        }
        if (x.sizeBytes % x.blockSize) bad(e, x.name + ": size must be a multiple of block_size");
        c.exports.push_back(std::move(x));
    }
}

void loadSmb(const Node& n, smb::SmbServiceConfig& c) {
    checkKeys(n, {"enabled", "bonjour", "listen", "server_name", "workgroup", "min_dialect", "max_dialect",
                  "require_signing", "require_encryption", "users", "guest_ok", "shares"},
              "smb");
    c.enabled = n.getBool("enabled", false);
    c.bonjour = n.getBool("bonjour", true);
    const Node& listen = n["listen"];
    checkKeys(listen, {"address", "port"}, "smb.listen");
    c.address = listen.getString("address", c.address);
    c.port = static_cast<uint16_t>(listen.getInt("port", c.port));
    c.serverName = n.getString("server_name", c.serverName);
    c.workgroup = n.getString("workgroup", c.workgroup);
    c.minDialect = n.getString("min_dialect", c.minDialect);
    c.maxDialect = n.getString("max_dialect", c.maxDialect);
    c.requireSigning = n.getBool("require_signing", c.requireSigning);
    c.requireEncryption = n.getBool("require_encryption", c.requireEncryption);
    static const std::set<std::string> dialects = {"1.0", "2.0.2", "2.1", "3.0", "3.0.2", "3.1.1"};
    if (!dialects.count(c.minDialect)) bad(n["min_dialect"], "smb.min_dialect: unknown dialect");
    if (!dialects.count(c.maxDialect)) bad(n["max_dialect"], "smb.max_dialect: unknown dialect");
    c.guestOk = n.getBool("guest_ok", c.guestOk);
    const Node& users = n["users"];
    if (!users.isNull()) {
        if (!users.isSeq()) bad(users, "smb.users: expected a list");
        std::set<std::string> unames;
        for (const Node& u : users.items()) {
            checkKeys(u, {"name", "password", "nt_hash"}, "smb.users[]");
            smb::SmbUser su;
            su.name = u.getString("name");
            su.password = u.getString("password");
            su.ntHash = u.getString("nt_hash");
            if (su.name.empty()) bad(u, "smb.users[]: name is required");
            if (su.password.empty() == su.ntHash.empty())
                bad(u, "smb.users[]: " + su.name + ": give exactly one of password and nt_hash");
            if (!su.ntHash.empty() &&
                (su.ntHash.size() != 32 || su.ntHash.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos))
                bad(u, "smb.users[]: " + su.name + ": nt_hash must be 32 hex digits");
            std::string key;
            for (char ch : su.name) key += char(ch >= 'a' && ch <= 'z' ? ch - 32 : ch);
            if (!unames.insert(key).second) bad(u, "duplicate SMB user " + su.name);
            c.users.push_back(std::move(su));
        }
    }

    const Node& shares = n["shares"];
    if (shares.isNull()) return;
    if (!shares.isSeq()) bad(shares, "smb.shares: expected a list");
    std::set<std::string> names;
    for (const Node& s : shares.items()) {
        checkKeys(s, {"name", "dataset", "comment", "readonly", "browseable"}, "smb.shares[]");
        smb::ShareSpec sh;
        sh.name = s.getString("name");
        sh.dataset = s.getString("dataset");
        if (sh.name.empty() || sh.dataset.empty()) bad(s, "smb.shares[]: name and dataset are required");
        if (sh.name.size() > 80 || sh.name.find_first_of("\\/:*?\"<>|") != std::string::npos)
            bad(s, "smb.shares[]: invalid share name '" + sh.name + "'");
        if (sh.dataset == "mem:") bad(s, "smb.shares[]: " + sh.name + ": mem: dataset needs a name (mem:NAME)");
        if (!names.insert(sh.name).second) bad(s, "duplicate share " + sh.name);
        sh.comment = s.getString("comment");
        sh.readOnly = s.getBool("readonly", false);
        sh.browseable = s.getBool("browseable", true);
        c.shares.push_back(std::move(sh));
    }
}

} // namespace

int parseLogLevel(const std::string& name) {
    if (name == "trace") return 0;
    if (name == "debug") return 1;
    if (name == "info") return 2;
    if (name == "warn" || name == "warning") return 3;
    if (name == "error") return 4;
    return -1;
}

Config loadConfig(const std::string& path) {
    try {
        Node root = yaml::parseFile(path);
        Config c;
        c.path = path;
        if (root.isNull()) return c;
        if (!root.isMap()) bad(root, "top level must be a mapping");
        checkKeys(root, {"daemon", "engine", "tunables", "ramdisks", "scan", "pools", "iscsi", "nbd", "smb"}, "top level");
        loadDaemon(root["daemon"], c.daemon);
        loadEngine(root["engine"], c.engine);
        loadTunables(root["tunables"], c.tunables);
        loadRamDisks(root["ramdisks"], c.ramdisks);
        c.scan = stringList(root["scan"], "scan");
        loadPools(root["pools"], c.pools);
        loadIscsi(root["iscsi"], c.iscsi, c.daemon.stateDir);
        loadNbd(root["nbd"], c.nbd);
        loadSmb(root["smb"], c.smb);
        return c;
    } catch (const yaml::Error& e) {
        throw std::runtime_error(path + ": " + e.what());
    }
}

} // namespace userzfs::daemon
