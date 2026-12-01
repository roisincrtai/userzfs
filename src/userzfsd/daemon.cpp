// daemon.cpp — userzfsd runtime.

#include "daemon.h"

#include "bonjour.h"
#include "control_protocol.h"
#include "iscsi_service.h"
#include "logger.h"
#include "nbd/nbd_service.h"
#include "smbfs/smb_service.h"
#include "userzfs.h"
#include "yaml.h"

#include <mutex>
#include <algorithm>
#include <filesystem>
#include <map>
#include <set>
#include <unistd.h>

namespace userzfs::daemon {

namespace {

using json::Value;

// Subcommands of the official zpool and zfs tools. userzfs_cli accepts the
// same names; the daemon reports the ones the engine cannot serve yet.
const std::set<std::string> kZpoolCommands = {
    "add", "attach", "checkpoint", "clear", "create", "ddtprune", "destroy", "detach",
    "events", "export", "get", "history", "import", "initialize", "iostat", "labelclear",
    "list", "offline", "online", "prefetch", "reguid", "remove", "reopen", "replace",
    "resilver", "scrub", "set", "split", "status", "sync", "trim", "upgrade", "version", "wait"};

const std::set<std::string> kZfsCommands = {
    "allow", "bookmark", "change-key", "clone", "create", "destroy", "diff", "get",
    "groupspace", "hold", "holds", "inherit", "list", "load-key", "mount", "program",
    "project", "projectspace", "promote", "receive", "redact", "release", "rename",
    "rewrite", "rollback", "send", "set", "share", "snapshot", "unallow", "unload-key",
    "unmount", "unshare", "upgrade", "userspace", "version", "wait"};

void libLog(int level, const char* subsystem, const char* message, void*) {
    Logger::instance().log(level, std::string("core.") + subsystem, message);
}

Value notImplemented(const std::string& what) {
    return control::makeError(what + ": not supported by this version of userzfs",
                              UZFS_ENOTSUP);
}

} // namespace

Daemon::Daemon(Config config, std::string mode)
    : m_config(std::move(config)), m_mode(std::move(mode)),
      m_started(std::chrono::steady_clock::now()) {}

Daemon::~Daemon() { stop(); }

bool Daemon::start(int controlFd) {
    uzfs_init_opts_t opts{};
    opts.size = sizeof(opts);
    opts.memory_limit = m_config.engine.memoryLimit;
    opts.io_threads = m_config.engine.ioThreads;
    opts.cpu_threads = m_config.engine.cpuThreads;
    opts.log_level = Logger::instance().level();
    opts.log_cb = libLog;
    int rc = uzfs_init(&opts);
    if (rc != UZFS_OK) {
        logError("daemon", std::string("libuserzfs init failed: ") + uzfs_strerror(rc) + " (" +
                               uzfs_last_error() + ")");
        return false;
    }
    m_engineUp = true;
    if (!applyTunables()) return false;   // tunables: of userzfs.yaml

    for (const RamDiskSection& r : m_config.ramdisks) {
        rc = uzfs_ramdisk_create(r.name.c_str(), r.size, r.sectorSize);
        if (rc != UZFS_OK) logError("device", "RAM disk " + r.name + ": " + uzfs_last_error());
    }

    m_pools = std::make_unique<PoolManager>(m_config);
    m_pools->importConfigured();

    auto sink = [](int level, const std::string& cat, const std::string& msg) {
        Logger::instance().log(level, cat, msg);
    };
    // Volume LUNs and exports are opened through the imported pools.
    VolumeOpener opener = [this](const std::string& name, bool ro, VolumeIo& out, std::string& err) {
        return m_pools->openVolume(name, ro, out, err);
    };
    m_config.iscsi.openVolume = opener;
    m_config.nbd.openVolume = opener;
    m_iscsi = std::make_unique<iscsi::IscsiService>(sink);
    if (!m_iscsi->start(m_config.iscsi))
        logError("iscsi", "iSCSI service did not start: " + m_iscsi->status().error);
    m_nbd = std::make_unique<nbd::NbdService>(sink);
    if (!m_nbd->start(m_config.nbd))
        logError("nbd", "NBD service did not start: " + m_nbd->status().error);
    // SMB shares of filesystem datasets open through the filesystem engine
    // (pools_fs.cpp); "mem:" shares are served by smbfs itself.
    m_config.smb.openVfs = [this](const smb::ShareSpec& sh, std::string& err) -> std::shared_ptr<smb::Vfs> {
        return m_pools->openFilesystem(sh.dataset, sh.readOnly, err);
    };
    m_smb = std::make_unique<smb::SmbService>(sink);
    if (!m_smb->start(m_config.smb))
        logError("smb", "SMB service did not start: " + m_smb->status().error);
    advertise();

    m_control.start(controlFd, [this](const Value& req) { return handle(req); });
    logInfo("daemon", "userzfsd " + std::string(uzfs_version()) + " ready (pid " +
                          std::to_string(::getpid()) + ", control socket " +
                          m_config.daemon.controlSocket + ")");
    return true;
}

void Daemon::advertise() {
    auto& adv = bonjour::shared();
    adv.withdrawAll();
    if (m_iscsi && m_config.iscsi.bonjour) {
        auto s = m_iscsi->status();
        if (s.running)
            for (const auto& t : s.targets) {
                bool chap = false;
                for (const auto& spec : m_config.iscsi.targets) if (spec.iqn == t.iqn) chap = spec.chapRequired;
                bonjour::Service svc{"_iscsi._tcp", t.alias.empty() ? t.iqn : t.alias, s.port,
                                     {{"version", "1"}, {"iqn", t.iqn}, {"tpgt", "1"}, {"auth", chap ? "chap" : "none"}}};
                svc.localOnly = bonjour::isLoopback(m_config.iscsi.address);
                adv.publish("iscsi:" + t.iqn, svc);
            }
    }
    if (m_nbd && m_config.nbd.bonjour) {
        auto s = m_nbd->status();
        if (s.running) {
            std::string names;
            for (const auto& e : s.exports) names += (names.empty() ? "" : ",") + e.name;
            bonjour::Service svc{"_nbd._tcp", m_config.smb.serverName, s.port, {{"version", "1"}, {"exports", names}}};
            svc.localOnly = bonjour::isLoopback(m_config.nbd.address);
            adv.publish("nbd", svc);
        }
    }
    if (m_smb && m_config.smb.bonjour) {
        auto s = m_smb->status();
        if (s.running) {
            const bool local = bonjour::isLoopback(m_config.smb.address);
            bonjour::Service svc{"_smb._tcp", m_config.smb.serverName, s.port, {}};
            svc.localOnly = local;
            adv.publish("smb", svc);
            bonjour::Service dev{"_device-info._tcp", m_config.smb.serverName, 0, {{"model", "RackMac"}}};
            dev.localOnly = local;
            adv.publish("smb-device", dev);
        }
    }
}

void Daemon::waitForStop() {
    std::unique_lock<std::mutex> lock(m_stopMutex);
    m_stopCv.wait(lock, [this] { return m_stopRequested; });
    logInfo("daemon", "stopping: " + m_stopReason);
}

void Daemon::requestStop(const std::string& reason) {
    {
        std::lock_guard<std::mutex> lock(m_stopMutex);
        if (m_stopRequested) return;
        m_stopRequested = true;
        m_stopReason = reason;
    }
    m_stopCv.notify_all();
}

void Daemon::stop() {
    m_control.stop();
    bonjour::shared().withdrawAll();
    if (m_smb) {
        m_smb->stop();
        m_smb.reset();
    }
    if (m_nbd) {
        m_nbd->stop();
        m_nbd.reset();
    }
    if (m_iscsi) {
        m_iscsi->stop();
        m_iscsi.reset();
    }
    if (m_pools) {
        m_pools->exportAll();
        m_pools.reset();
    }
    if (m_engineUp) {
        uzfs_fini();
        m_engineUp = false;
    }
}

// ---------------------------------------------------------------------------
// Commands

Value Daemon::handle(const Value& request) {
    const std::string& cmd = request.get("cmd").asString();
    const Value& args = request.get("args");
    logDebug("control", "command " + cmd);

    if (cmd == "daemon.ping") {
        Value r = Value::object();
        r.set("pong", true);
        return control::makeOk(r);
    }
    if (cmd == "daemon.version") return control::makeOk(cmdVersion());
    if (cmd == "daemon.status") return control::makeOk(cmdStatus());
    if (cmd == "daemon.stats") return control::makeOk(cmdStats());
    if (cmd == "daemon.log_level") return cmdLogLevel(args);
    if (cmd == "daemon.shutdown") {
        requestStop("shutdown requested over the control socket");
        return control::makeOk();
    }
    if (cmd.rfind("tunable.", 0) == 0) return cmdTunable(cmd.substr(8), args);
    if (cmd.rfind("arc.", 0) == 0) return cmdArc(cmd.substr(4));
    if (cmd.rfind("ramdisk.", 0) == 0) return cmdRamDisk(cmd.substr(8), args);
    if (cmd.rfind("device.", 0) == 0) return cmdDevice(cmd.substr(7), args);
    if (cmd == "iscsi.status") return control::makeOk(cmdIscsiStatus());
    if (cmd == "smb.status") return control::makeOk(cmdSmbStatus());
    if (cmd == "nbd.status") return control::makeOk(cmdNbdStatus());
    if (cmd.rfind("zpool.", 0) == 0) return cmdZpool(cmd.substr(6), args);
    if (cmd.rfind("zfs.", 0) == 0) return cmdZfs(cmd.substr(4), args);
    return control::makeError("unknown command '" + cmd + "'", UZFS_EINVAL);
}

Value Daemon::cmdVersion() const {
    Value r = Value::object();
    r.set("userzfsd", uzfs_version());
    r.set("libuserzfs", uzfs_version());
    r.set("abi", static_cast<long long>(uzfs_abi_version()));
    r.set("pool_version", static_cast<long long>(uzfs_pool_version()));
    return r;
}

Value Daemon::cmdStatus() const {
    Value r = Value::object();
    r.set("pid", static_cast<long long>(::getpid()));
    r.set("uptime_seconds",
          static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(
                                     std::chrono::steady_clock::now() - m_started)
                                     .count()));
    r.set("mode", m_mode);
    r.set("config", m_config.path);
    r.set("control_socket", m_config.daemon.controlSocket);
    r.set("log_level", Logger::levelName(Logger::instance().level()));
    r.set("engine", m_engineUp ? "running" : "down");
    if (m_engineUp) r.set("cache", cacheSummary());

    Value pools = Value::array();
    for (const PoolSection& p : m_config.pools) {
        Value pv = Value::object();
        pv.set("name", p.name);
        pv.set("devices", static_cast<long long>(p.devices.size()));
        pv.set("device_status", poolDevices(p));
        Value info = m_pools ? m_pools->info(p.name) : Value();
        std::string state;
        if (!info.isNull())
            state = std::string(info.get("readonly").asBool() ? "imported read-only, " : "imported, ") + info.get("state").asString();
        else if (!p.import)
            state = "import disabled";
        else {
            std::string why = m_pools ? m_pools->importError(p.name) : std::string();
            state = why.empty() ? "not imported" : "not imported: " + why;
        }
        pv.set("state", state);
        pools.push(pv);
    }
    r.set("pools", pools);

    Value services = Value::object();
    auto is = m_iscsi ? m_iscsi->status() : iscsi::IscsiServiceStatus{};
    Value iv = Value::object();
    iv.set("enabled", is.enabled);
    iv.set("running", is.running);
    if (is.running) iv.set("portal", is.address + ":" + std::to_string(is.port));
    if (!is.error.empty()) iv.set("error", is.error);
    iv.set("targets", static_cast<long long>(is.targets.size()));
    services.set("iscsi", iv);
    auto ns = m_nbd ? m_nbd->status() : nbd::NbdServiceStatus{};
    Value nv = Value::object();
    nv.set("enabled", ns.enabled);
    nv.set("running", ns.running);
    if (ns.running) nv.set("portal", ns.address + ":" + std::to_string(ns.port));
    if (!ns.error.empty()) nv.set("error", ns.error);
    nv.set("exports", static_cast<long long>(ns.exports.size()));
    services.set("nbd", nv);
    auto ss = m_smb ? m_smb->status() : smb::SmbServiceStatus{};
    Value sv = Value::object();
    sv.set("enabled", ss.enabled);
    sv.set("running", ss.running);
    if (!ss.error.empty()) sv.set("error", ss.error);
    sv.set("shares", static_cast<long long>(ss.shares.size()));
    services.set("smb", sv);
    Value bj = Value::array();
    for (const auto& reg : bonjour::shared().registrations()) {
        Value b = Value::object();
        b.set("id", reg.id);
        b.set("type", reg.service.type);
        b.set("name", reg.service.name);
        b.set("port", static_cast<long long>(reg.service.port));
        b.set("registered", reg.registered);
        if (!reg.error.empty()) b.set("error", reg.error);
        bj.push(b);
    }
    services.set("bonjour", bj);
    services.set("bonjour_available", bonjour::Advertiser::available());
    r.set("services", services);
    return r;
}

Value Daemon::cmdZpool(const std::string& sub, const Value& args) {
    if (!kZpoolCommands.count(sub)) return control::makeError("unknown zpool command '" + sub + "'", UZFS_EINVAL);
    if (sub == "version") return control::makeOk(cmdVersion());
    std::vector<std::string> argv;
    for (const Value& a : args.get("argv").items()) argv.push_back(a.asString());
    if (m_pools)
        if (auto r = m_pools->zpool(sub == "iostat" ? "list" : sub, argv)) {
            m_pools->logHistory("zpool", sub, argv, *r);   // command record (S08 §3.6)
            return *r;
        }
    return notImplemented("zpool " + sub);
}

Value Daemon::cmdZfs(const std::string& sub, const Value& args) {
    if (!kZfsCommands.count(sub)) return control::makeError("unknown zfs command '" + sub + "'", UZFS_EINVAL);
    if (sub == "version") return control::makeOk(cmdVersion());
    std::vector<std::string> argv;
    for (const Value& a : args.get("argv").items()) argv.push_back(a.asString());
    if (m_pools)
        if (auto r = m_pools->zfs(sub, argv)) {
            m_pools->logHistory("zfs", sub, argv, *r);
            return *r;
        }
    return notImplemented("zfs " + sub);
}

Value Daemon::cmdIscsiStatus() const {
    auto s = m_iscsi ? m_iscsi->status() : iscsi::IscsiServiceStatus{};
    Value r = Value::object();
    r.set("enabled", s.enabled);
    r.set("running", s.running);
    r.set("address", s.address);
    r.set("port", static_cast<long long>(s.port));
    if (!s.error.empty()) r.set("error", s.error);
    Value targets = Value::array();
    for (const auto& t : s.targets) {
        Value tv = Value::object();
        tv.set("iqn", t.iqn);
        tv.set("alias", t.alias);
        Value luns = Value::array();
        for (const auto& l : t.luns) {
            Value lv = Value::object();
            lv.set("lun", static_cast<long long>(l.lun));
            lv.set("backend", l.backend);
            lv.set("source", l.source);
            lv.set("size", static_cast<long long>(l.sizeBytes));
            lv.set("block_size", static_cast<long long>(l.blockSize));
            lv.set("readonly", l.readOnly);
            lv.set("online", l.online);
            if (!l.error.empty()) lv.set("error", l.error);
            luns.push(lv);
        }
        tv.set("luns", luns);
        Value sessions = Value::array();
        for (const auto& se : t.sessions) {
            Value sv = Value::object();
            sv.set("initiator", se.initiator);
            sv.set("address", se.address);
            sv.set("bytes_read", static_cast<long long>(se.bytesRead));
            sv.set("bytes_written", static_cast<long long>(se.bytesWritten));
            sv.set("connected_seconds", se.connectedSeconds);
            sessions.push(sv);
        }
        tv.set("sessions", sessions);
        targets.push(tv);
    }
    r.set("targets", targets);
    return r;
}

Value Daemon::cmdSmbStatus() const {
    auto s = m_smb ? m_smb->status() : smb::SmbServiceStatus{};
    Value r = Value::object();
    r.set("enabled", s.enabled);
    r.set("running", s.running);
    r.set("address", s.address);
    r.set("port", static_cast<long long>(s.port));
    if (!s.error.empty()) r.set("error", s.error);
    r.set("connections", static_cast<long long>(s.connections));
    r.set("sessions", static_cast<long long>(s.sessions));
    r.set("bytes_read", static_cast<long long>(s.bytesRead));
    r.set("bytes_written", static_cast<long long>(s.bytesWritten));
    Value shares = Value::array();
    for (const auto& sh : s.shares) {
        Value v = Value::object();
        v.set("name", sh.name);
        v.set("dataset", sh.dataset);
        v.set("readonly", sh.readOnly);
        v.set("online", sh.online);
        if (!sh.error.empty()) v.set("error", sh.error);
        shares.push(v);
    }
    r.set("shares", shares);
    return r;
}

Value Daemon::cmdNbdStatus() const {
    auto s = m_nbd ? m_nbd->status() : nbd::NbdServiceStatus{};
    Value r = Value::object();
    r.set("enabled", s.enabled);
    r.set("running", s.running);
    r.set("address", s.address);
    r.set("port", static_cast<long long>(s.port));
    r.set("unix_socket", s.unixSocket);
    if (!s.error.empty()) r.set("error", s.error);
    r.set("connections", static_cast<long long>(s.connections));
    r.set("bytes_read", static_cast<long long>(s.bytesRead));
    r.set("bytes_written", static_cast<long long>(s.bytesWritten));
    Value exports = Value::array();
    for (const auto& e : s.exports) {
        Value v = Value::object();
        v.set("name", e.name);
        v.set("backend", e.backend);
        v.set("source", e.source);
        v.set("size", static_cast<long long>(e.sizeBytes));
        v.set("block_size", static_cast<long long>(e.blockSize));
        v.set("readonly", e.readOnly);
        v.set("online", e.online);
        if (!e.error.empty()) v.set("error", e.error);
        exports.push(v);
    }
    r.set("exports", exports);
    return r;
}

namespace {

Value deviceInfoJson(const uzfs_device_info_t& d) {
    static const char* kinds[] = {"memory", "file", "disk"};
    Value v = Value::object();
    v.set("name", d.name);
    v.set("kind", (d.kind >= 0 && d.kind <= 2) ? kinds[d.kind] : "?");
    v.set("size", static_cast<long long>(d.bytes));
    v.set("logical_sector", static_cast<long long>(d.logical_sector));
    v.set("physical_sector", static_cast<long long>(d.physical_sector));
    v.set("readonly", d.read_only != 0);
    v.set("discard", d.supports_discard != 0);
    v.set("reads", static_cast<long long>(d.reads));
    v.set("writes", static_cast<long long>(d.writes));
    v.set("bytes_read", static_cast<long long>(d.bytes_read));
    v.set("bytes_written", static_cast<long long>(d.bytes_written));
    return v;
}

// Sizes arrive as strings ("1G") or integers.
bool parseSize(const Value& v, unsigned long long& out, std::string& err) {
    if (v.isNumber()) {
        out = static_cast<unsigned long long>(v.asInt());
        return true;
    }
    try {
        out = yaml::Node::scalar(v.asString(), 0).asSize();
        return true;
    } catch (const std::exception& e) {
        err = e.what();
        return false;
    }
}

} // namespace

Value Daemon::poolDevices(const PoolSection& p) const {
    Value arr = Value::array();
    for (const std::string& spec : p.devices) {
        Value d = Value::object();
        d.set("spec", spec);
        uzfs_device_info_t info{};
        info.size = sizeof(info);
        if (uzfs_device_probe(spec.c_str(), &info) == UZFS_OK) {
            d.set("state", "available");
            d.set("size", static_cast<long long>(info.bytes));
        } else {
            d.set("state", "unavailable");
            d.set("error", uzfs_last_error());
        }
        arr.push(d);
    }
    return arr;
}

Value Daemon::cmdRamDisk(const std::string& sub, const Value& args) {
    if (sub == "list") {
        size_t count = 0;
        uzfs_ramdisk_list(nullptr, 0, &count);
        std::vector<uzfs_device_info_t> list(count);
        for (auto& d : list) d.size = sizeof(d);
        if (uzfs_ramdisk_list(list.data(), list.size(), &count) != UZFS_OK)
            return control::makeError(uzfs_last_error(), UZFS_EIO);
        Value r = Value::object();
        Value arr = Value::array();
        for (size_t i = 0; i < count && i < list.size(); ++i) arr.push(deviceInfoJson(list[i]));
        r.set("ramdisks", arr);
        return control::makeOk(r);
    }
    const std::string& name = args.get("name").asString();
    if (name.empty()) return control::makeError("ramdisk " + sub + ": name missing", UZFS_EINVAL);
    if (sub == "create") {
        unsigned long long size = 0;
        std::string err;
        if (!parseSize(args.get("size"), size, err)) return control::makeError("ramdisk create: " + err, UZFS_EINVAL);
        uint32_t sector = static_cast<uint32_t>(args.get("sector_size").asInt(512));
        int rc = uzfs_ramdisk_create(name.c_str(), size, sector);
        if (rc != UZFS_OK) return control::makeError(uzfs_last_error(), rc);
        return control::makeOk();
    }
    if (sub == "destroy") {
        int rc = uzfs_ramdisk_destroy(name.c_str());
        if (rc != UZFS_OK) return control::makeError(uzfs_last_error(), rc);
        return control::makeOk();
    }
    return control::makeError("unknown ramdisk command '" + sub + "'", UZFS_EINVAL);
}

namespace {

// Probes one device specification into `out`; records failures in `errors`.
void scanOne(const std::string& spec, Value& out, Value& errors) {
    uzfs_device_info_t info{};
    info.size = sizeof(info);
    if (uzfs_device_probe(spec.c_str(), &info) == UZFS_OK) {
        Value v = deviceInfoJson(info);
        v.set("zfs_label", "unknown (label reader not implemented yet)");
        out.push(v);
    } else {
        Value e = Value::object();
        e.set("path", spec);
        e.set("error", uzfs_last_error());
        errors.push(e);
    }
}

} // namespace

Value Daemon::cmdDevice(const std::string& sub, const Value& args) {
    if (sub == "scan") {
        // Only the locations named in the request, or else in the config's
        // scan list, are looked at: never an automatic sweep of /dev.
        std::vector<std::string> locations;
        for (const Value& p : args.get("paths").items()) locations.push_back(p.asString());
        if (locations.empty()) locations = m_config.scan;
        Value r = Value::object();
        Value devices = Value::array();
        Value errors = Value::array();
        Value scanned = Value::array();
        for (const std::string& loc : locations) {
            scanned.push(loc);
            std::error_code ec;
            if (std::filesystem::is_directory(loc, ec)) {
                std::vector<std::string> files;
                for (const auto& entry : std::filesystem::directory_iterator(loc, ec)) {
                    if (!entry.is_regular_file(ec)) continue;
                    auto size = entry.file_size(ec);
                    if (ec || size < (64ULL << 20) || size % 512) continue;  // not a plausible vdev file
                    files.push_back(entry.path().string());
                }
                std::sort(files.begin(), files.end());
                for (const auto& f : files) scanOne(f, devices, errors);
            } else {
                scanOne(loc, devices, errors);
            }
        }
        r.set("scanned", scanned);
        r.set("devices", devices);
        r.set("errors", errors);
        return control::makeOk(r);
    }
    if (sub == "probe") {
        const std::string& spec = args.get("spec").asString();
        uzfs_device_info_t info{};
        info.size = sizeof(info);
        int rc = uzfs_device_probe(spec.c_str(), &info);
        if (rc != UZFS_OK) return control::makeError(uzfs_last_error(), rc);
        return control::makeOk(deviceInfoJson(info));
    }
    if (sub == "mkfile") {
        const std::string& path = args.get("path").asString();
        unsigned long long size = 0;
        std::string err;
        if (!parseSize(args.get("size"), size, err)) return control::makeError("mkfile: " + err, UZFS_EINVAL);
        int rc = uzfs_device_create_file(path.c_str(), size);
        if (rc != UZFS_OK) return control::makeError(uzfs_last_error(), rc);
        return control::makeOk();
    }
    return control::makeError("unknown device command '" + sub + "'", UZFS_EINVAL);
}

Value Daemon::cmdStats() const {
    struct Io {
        uint64_t ro = 0, wo = 0, br = 0, bw = 0;
        void add(uint64_t r, uint64_t w, uint64_t b1, uint64_t b2) { ro += r; wo += w; br += b1; bw += b2; }
        void add(const Io& o) { add(o.ro, o.wo, o.br, o.bw); }
        Value json() const {
            Value v = Value::object();
            v.set("reads", static_cast<long long>(ro));
            v.set("writes", static_cast<long long>(wo));
            v.set("bytes_read", static_cast<long long>(br));
            v.set("bytes_written", static_cast<long long>(bw));
            return v;
        }
    };
    // Per-object counters, keyed "kind:name": device:SPEC, pool:NAME,
    // dataset:NAME, target:IQN, lun:IQN/N, export:NAME, share:NAME, pools
    // (all pools) and service:iscsi|nbd|smb.
    std::map<std::string, Io> objects;
    Value r = Value::object();
    r.set("time_ms", static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                std::chrono::steady_clock::now() - m_started).count()));
    Io iscsiTotal, nbdTotal, devTotal;
    if (m_iscsi) {
        for (const auto& t : m_iscsi->status().targets)
            for (const auto& l : t.luns) {
                Io io;
                io.add(l.readOps, l.writeOps, l.bytesRead, l.bytesWritten);
                iscsiTotal.add(io);
                objects["lun:" + t.iqn + "/" + std::to_string(l.lun)].add(io);
                objects["target:" + t.iqn].add(io);
                if (l.backend == "volume" && !l.source.empty()) objects["dataset:" + l.source].add(io);
            }
    }
    auto ns = m_nbd ? m_nbd->status() : nbd::NbdServiceStatus{};
    nbdTotal.add(ns.readOps, ns.writeOps, ns.bytesRead, ns.bytesWritten);
    for (const auto& e : ns.exports) {
        Io io;
        io.add(e.readOps, e.writeOps, e.bytesRead, e.bytesWritten);
        objects["export:" + e.name].add(io);
        if (e.backend == "volume" && !e.source.empty()) objects["dataset:" + e.source].add(io);
    }
    size_t count = 0;
    uzfs_ramdisk_list(nullptr, 0, &count);
    std::vector<uzfs_device_info_t> list(count);
    for (auto& d : list) d.size = sizeof(d);
    if (uzfs_ramdisk_list(list.data(), list.size(), &count) == UZFS_OK) {
        for (size_t i = 0; i < count && i < list.size(); ++i) {
            Io io;
            io.add(list[i].reads, list[i].writes, list[i].bytes_read, list[i].bytes_written);
            devTotal.add(io);
            objects[std::string("device:ram:") + list[i].name].add(io);
        }
    }
    // A pool's I/O is the I/O of its devices.
    for (const PoolSection& p : m_config.pools) {
        Io io;
        for (const std::string& spec : p.devices) {
            auto it = objects.find("device:" + spec);
            if (it != objects.end()) io.add(it->second);
        }
        objects["pool:" + p.name].add(io);
        objects["pools"].add(io);
    }
    objects["pools"];
    Io smbTotal;
    auto smbs = m_smb ? m_smb->status() : smb::SmbServiceStatus{};
    smbTotal.add(smbs.readOps, smbs.writeOps, smbs.bytesRead, smbs.bytesWritten);
    for (const auto& sh : smbs.shares) {
        Io io;
        io.add(sh.readOps, sh.writeOps, sh.bytesRead, sh.bytesWritten);
        objects["share:" + sh.name].add(io);
    }
    objects["service:iscsi"] = iscsiTotal;
    objects["service:nbd"] = nbdTotal;
    objects["service:smb"] = smbTotal;
    r.set("iscsi", iscsiTotal.json());
    r.set("nbd", nbdTotal.json());
    r.set("devices", devTotal.json());
    Value obj = Value::array();
    for (const auto& [k, v] : objects) {
        Value o = v.json();
        o.set("id", k);
        obj.push(o);
    }
    r.set("objects", obj);
    return r;
}

Value Daemon::cmdLogLevel(const Value& args) {
    const std::string& name = args.get("level").asString();
    if (name.empty()) {
        Value r = Value::object();
        r.set("level", Logger::levelName(Logger::instance().level()));
        return control::makeOk(r);
    }
    int lvl = parseLogLevel(name);
    if (lvl < 0) return control::makeError("unknown log level '" + name + "'", UZFS_EINVAL);
    Logger::instance().setLevel(lvl);
    logInfo("daemon", std::string("log level set to ") + Logger::levelName(lvl));
    Value r = Value::object();
    r.set("level", Logger::levelName(lvl));
    return control::makeOk(r);
}

} // namespace userzfs::daemon
