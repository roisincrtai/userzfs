#pragma once
#include "../iscsi/iscsi_target_session.h"
#include "../storage/disk_manager.h"
#include "iscsi_config.h"
#include <vector>
#include <string>
#include <functional>

// Persistent LUN config (saved to disk)
// Serialized via target_config_manager_json.mm on Apple; headless builds
// have no persistent state.
struct LunPersistentConfig {
    uint64_t lunId;
    std::string diskId;       // reference to disk by ID
    bool readOnly;
    std::string alias;
    bool online;
};

struct TargetPersistentConfig {
    std::string targetName;     // IQN
    std::string alias;
    TargetAuthConfig authConfig;
    bool enabled;
    std::string listenAddress = "0.0.0.0";  // Per-target listen address
    uint16_t listenPort    = 3260;       // Per-target listen port
    std::vector<LunPersistentConfig> luns;
};

// Persistent disk config (saved to disk)
struct DiskPersistentConfig {
    std::string diskId;
    DiskType type;          // DiskType_RamDisk or DiskType_VirtualDisk
    std::string filePath;       // empty for ramdisk
    uint64_t sizeBytes;
    uint32_t blockSize;
    std::string alias;
    std::string serialNumber;   // Unique per-device SN, auto-generated if empty
};

// Legacy struct — populated from IscsiConfig for backward compatibility
struct TargetGlobalSettings {
    uint16_t listenPort;
    std::string listenAddress;
    bool autoStart;
    int maxConnections;
    int maxSessions;
    uint32_t maxRecvDataSegmentLength;
    uint32_t maxBurstLength;
    uint32_t firstBurstLength;
    bool headerDigest;
    bool dataDigest;
    int nopInterval;
    std::string defaultVirtualDiskPath;
    uint64_t defaultDiskSizeMB;
};

class TargetConfigManager {
public:
    explicit TargetConfigManager();
    ~TargetConfigManager();

    // New: direct access to structured config
    const IscsiConfig& iscsiConfig() const { return m_iscsiConfig; }
    IscsiConfig& iscsiConfig() { return m_iscsiConfig; }
    void setIscsiConfig(const IscsiConfig& cfg);

    // Legacy: global settings (auto-populated from IscsiConfig)
    TargetGlobalSettings globalSettings() const;
    void setGlobalSettings(const TargetGlobalSettings& settings);

    // Target configs
    std::vector<TargetPersistentConfig> targetConfigs() const;
    void addTargetConfig(const TargetPersistentConfig& config);
    void removeTargetConfig(const std::string& targetName);
    void updateTargetConfig(const TargetPersistentConfig& config);
    TargetPersistentConfig* findTargetConfig(const std::string& targetName);

    // Disk configs
    std::vector<DiskPersistentConfig> diskConfigs() const;
    void addDiskConfig(const DiskPersistentConfig& config);
    void removeDiskConfig(const std::string& diskId);
    void updateDiskConfig(const DiskPersistentConfig& config);

    // Generate default target IQN
    static std::string generateDefaultTargetIQN();

    // Export/Import
    bool exportConfig(const std::string& filePath) const;
    bool importConfig(const std::string& filePath);

    void save();
    void load();
    // Re-read only the iscsi section (protocol settings the app's settings
    // UI writes to the same file); targets and disks are left alone.
    bool reloadIscsiSection();
    void resetToDefaults();

    std::string configFilePath() const { return m_configPath; }

    // Callbacks for change notifications
    std::function<void()> onSettingsChanged;
    std::function<void()> onTargetConfigsChanged;
    std::function<void()> onDiskConfigsChanged;

private:
    std::string m_configPath;
    IscsiConfig m_iscsiConfig;
    TargetGlobalSettings m_globalSettings;  // legacy, kept in sync
    std::vector<TargetPersistentConfig> m_targetConfigs;
    std::vector<DiskPersistentConfig> m_diskConfigs;

    void syncLegacyFromConfig();  // populate m_globalSettings from m_iscsiConfig
    void syncConfigFromLegacy();  // reverse: legacy → m_iscsiConfig
    void initDefaults();
};
