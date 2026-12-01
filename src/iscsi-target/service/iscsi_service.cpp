// iscsi_service.cpp — wires the iSCSI target core to the daemon.

#include "iscsi_service.h"

#include "../common/iscsi/iscsi_logger.h"
#include "../common/platform/platform_paths.h"
#include "../target/config/target_config_manager.h"
#include "../target/iscsi/iscsi_target.h"
#include "../target/lun/lun_manager.h"
#include "../target/storage/disk_manager.h"

#include <filesystem>
#include <mutex>

namespace fs = std::filesystem;

namespace userzfs::iscsi {

namespace {

const char* backendName(LunBackend b) {
    switch (b) {
    case LunBackend::Ram: return "ram";
    case LunBackend::File: return "file";
    case LunBackend::Volume: return "volume";
    }
    return "?";
}

} // namespace

struct IscsiService::Impl {
    LogSink sink;
    mutable std::mutex mutex;
    std::unique_ptr<DiskManager> disks;
    std::unique_ptr<TargetConfigManager> configManager;
    std::unique_ptr<IscsiTarget> target;
    IscsiServiceConfig config;
    IscsiServiceStatus status;

    void log(int level, const std::string& msg) {
        if (sink) sink(level, "iscsi", msg);
    }

    // Creates the disk behind one LUN and maps it. Fills `ls`.
    void addLun(const TargetSpec& t, const LunSpec& l, LunStatus& ls) {
        ls.lun = l.lun;
        ls.backend = backendName(l.backend);
        ls.blockSize = l.blockSize;
        ls.readOnly = l.readOnly;
        const std::string diskId = t.iqn + "#lun" + std::to_string(l.lun);
        const std::string what = "LUN " + std::to_string(l.lun) + " of " + t.iqn;
        bool ok = false;
        switch (l.backend) {
        case LunBackend::Ram:
            ls.source = "memory";
            ls.sizeBytes = l.sizeBytes;
            ok = disks->addRamDisk(diskId, l.sizeBytes, l.blockSize, l.alias);
            break;
        case LunBackend::File: {
            ls.source = l.path;
            std::error_code ec;
            if (fs::exists(l.path, ec)) {
                ok = disks->addExistingVirtualDisk(diskId, l.path, l.blockSize, l.alias);
                if (ok) ls.sizeBytes = disks->diskInfo(diskId).sizeBytes;
            } else {
                fs::create_directories(fs::path(l.path).parent_path(), ec);
                ls.sizeBytes = l.sizeBytes;
                ok = disks->addVirtualDisk(diskId, l.path, l.sizeBytes, l.blockSize, l.alias);
            }
            break;
        }
        case LunBackend::Volume: {
            ls.source = l.volume;
            if (!config.openVolume) {
                ls.error = "volumes are not available in this process";
                log(3, what + ": " + ls.error);
                return;
            }
            userzfs::VolumeIo io;
            std::string err;
            if (!config.openVolume(l.volume, l.readOnly, io, err)) {
                ls.error = err;
                log(3, what + ": " + ls.error);
                return;
            }
            if (l.blockSize && io.size % l.blockSize == 0) io.blockSize = l.blockSize;   // the LUN's logical block size
            ls.sizeBytes = io.size;
            ls.blockSize = io.blockSize;
            ls.readOnly = io.readOnly;
            ok = disks->addCallbackDisk(diskId, std::move(io), l.alias);
            break;
        }
        }
        if (!ok) {
            ls.error = "cannot open backing store";
            log(4, what + ": " + ls.error + " (" + ls.source + ")");
            return;
        }
        LunManager* lm = target->lunManager(t.iqn);
        if (!lm || !lm->addLun(l.lun, diskId, ls.readOnly, l.alias)) {
            ls.error = "cannot map LUN";
            disks->removeDisk(diskId);
            log(4, what + ": " + ls.error);
            return;
        }
        ls.online = true;
    }
};

IscsiService::IscsiService(LogSink sink) : m_impl(std::make_unique<Impl>()) {
    m_impl->sink = std::move(sink);
}

IscsiService::~IscsiService() { stop(); }

bool IscsiService::start(const IscsiServiceConfig& cfg) {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    Impl& d = *m_impl;
    d.config = cfg;
    d.status = {};
    d.status.enabled = cfg.enabled;
    d.status.address = cfg.address;
    d.status.port = cfg.port;
    if (!cfg.enabled) return true;

    if (!cfg.stateDir.empty()) platform::setStateDirectory(cfg.stateDir);

    IscsiLogger::instance()->setLogCallback([sink = d.sink](const LogEntry& e) {
        if (sink) sink(static_cast<int>(e.level), "iscsi." + e.category, e.message);
    });

    d.disks = std::make_unique<DiskManager>();
    d.configManager = std::make_unique<TargetConfigManager>();
    IscsiConfig& ic = d.configManager->iscsiConfig();
    ic.portal.listenAddress = cfg.address;
    ic.portal.listenPort = cfg.port;
    ic.session.maxRecvDataSegmentLength = cfg.maxRecvDataSegmentLength;
    ic.session.maxBurstLength = cfg.maxBurstLength;
    ic.session.firstBurstLength = cfg.firstBurstLength;
    ic.session.initialR2T = cfg.initialR2T;
    ic.session.immediateData = cfg.immediateData;
    ic.digest.headerDigest = cfg.headerDigest;
    ic.digest.dataDigest = cfg.dataDigest;
    ic.bonjour.enabled = false;
    d.target = std::make_unique<IscsiTarget>(d.disks.get(), d.configManager.get());

    for (const TargetSpec& t : cfg.targets) {
        TargetConfig tc;
        tc.targetName = t.iqn;
        tc.alias = t.alias;
        tc.listenAddress = cfg.address;
        tc.listenPort = cfg.port;
        tc.authConfig.chapRequired = t.chapRequired;
        tc.authConfig.chapUsername = t.chapUser;
        tc.authConfig.chapSecret = t.chapSecret;
        tc.authConfig.mutualChapEnabled = t.mutualChap;
        tc.authConfig.mutualChapUsername = t.mutualChapUser;
        tc.authConfig.mutualChapSecret = t.mutualChapSecret;
        TargetStatus ts;
        ts.iqn = t.iqn;
        ts.alias = t.alias;
        if (!d.target->addTarget(tc)) {
            d.log(4, "cannot add target " + t.iqn);
            d.status.targets.push_back(ts);
            continue;
        }
        for (const LunSpec& l : t.luns) {
            LunStatus ls;
            d.addLun(t, l, ls);
            ts.luns.push_back(ls);
        }
        d.status.targets.push_back(ts);
    }

    if (!d.target->startPortal(cfg.address, cfg.port)) {
        d.status.error = "cannot listen on " + cfg.address + ":" + std::to_string(cfg.port);
        d.log(4, d.status.error);
        return false;
    }
    d.status.running = true;
    d.log(2, "portal listening on " + cfg.address + ":" + std::to_string(cfg.port) + " with " +
                 std::to_string(cfg.targets.size()) + " target(s)");
    return true;
}

void IscsiService::stop() {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    Impl& d = *m_impl;
    if (d.target) {
        d.target->stopPortal();
        d.target.reset();
        d.log(2, "portal stopped");
    }
    d.configManager.reset();
    if (d.disks) {
        d.disks->syncAll();
        d.disks.reset();
    }
    if (d.status.enabled) IscsiLogger::instance()->setLogCallback(nullptr);
    d.status.running = false;
}

IscsiServiceStatus IscsiService::status() const {
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    const Impl& d = *m_impl;
    IscsiServiceStatus s = d.status;
    if (d.disks) {
        for (TargetStatus& ts : s.targets)
            for (LunStatus& ls : ts.luns)
                d.disks->diskStats(ts.iqn + "#lun" + std::to_string(ls.lun), &ls.bytesRead, &ls.bytesWritten,
                                   &ls.readOps, &ls.writeOps);
    }
    if (d.target) {
        for (TargetStatus& ts : s.targets) {
            for (const TargetSessionSnapshot& snap : d.target->sessionSnapshotsForTarget(ts.iqn)) {
                SessionStatus ss;
                ss.initiator = snap.initiatorName;
                ss.address = snap.initiatorAddress + ":" + std::to_string(snap.initiatorPort);
                ss.bytesRead = snap.bytesRead;
                ss.bytesWritten = snap.bytesWritten;
                ss.connectedSeconds = snap.connectedSeconds;
                ts.sessions.push_back(ss);
            }
        }
    }
    return s;
}

} // namespace userzfs::iscsi
