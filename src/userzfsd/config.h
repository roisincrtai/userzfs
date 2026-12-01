// config.h — userzfs.yaml model for userzfsd.
#pragma once

#include "iscsi_service.h"
#include "nbd/nbd_service.h"
#include "smbfs/smb_service.h"

#include <string>
#include <vector>

namespace userzfs::daemon {

struct DaemonSection {
    std::string controlSocket = "/var/run/userzfs/userzfsd.sock";
    std::string pidFile = "/var/run/userzfs/userzfsd.pid";
    std::string logFile;        // empty: stderr in the foreground, syslog as a daemon
    std::string logLevel = "info";
    std::string stateDir = "/var/lib/userzfs";
};

struct EngineSection {
    unsigned long long memoryLimit = 0;  // 0: automatic
    unsigned ioThreads = 0;
    unsigned cpuThreads = 0;
};

// One entry of `tunables:` (cache tunables with their ZFS names, applied
// at startup through uzfs_tunable_set; unknown names stop the start).
struct TunableSetting {
    std::string name;
    unsigned long long value = 0;
    int line = 0;
};

struct RamDiskSection {
    std::string name;
    unsigned long long size = 0;
    unsigned sectorSize = 512;
};

struct PoolSection {
    std::string name;
    std::vector<std::string> devices;
    bool import = true;
    bool readOnly = false;
    std::string layout = "stripe";   // stripe, mirror, raidz1-3: used to create a pool on blank RAM disks
};

struct Config {
    std::string path;  // file the config was loaded from
    DaemonSection daemon;
    EngineSection engine;
    std::vector<TunableSetting> tunables;
    std::vector<RamDiskSection> ramdisks;
    std::vector<std::string> scan;   // device paths and folders the device scan may look at
    std::vector<PoolSection> pools;
    iscsi::IscsiServiceConfig iscsi;
    nbd::NbdServiceConfig nbd;
    smb::SmbServiceConfig smb;
};

// Loads and validates a config file. Throws std::runtime_error with a
// message naming the file and line on any error.
Config loadConfig(const std::string& path);

// Log level names: trace, debug, info, warn, error. Returns -1 if unknown.
int parseLogLevel(const std::string& name);

} // namespace userzfs::daemon
