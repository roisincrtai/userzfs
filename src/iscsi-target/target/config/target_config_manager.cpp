#include "target_config_manager.h"
#include "platform/platform_paths.h"
#include <chrono>
#include <ctime>
#include <cctype>
#include <cstring>
#include <filesystem>

#ifdef _WIN32
#include <winsock2.h>   // gethostname on Windows
#else
#include <unistd.h>     // gethostname on POSIX (macOS, Linux)
#endif

namespace fs = std::filesystem;

// ============================================================================
// Foundation-backed JSON I/O (target_config_manager_json.mm on Apple;
// target_config_manager_json_stub.cpp elsewhere).  Keeps on-disk bytes
// byte-for-byte interoperable with Swift's JSONSerialization reader.
// ============================================================================
namespace target_config_json {
bool saveTargetConfigToJsonFile(const std::string& path,
                                int configVersion,
                                const IscsiConfig& iscsi,
                                const std::vector<DiskPersistentConfig>& disks,
                                const std::vector<TargetPersistentConfig>& targets);
bool loadTargetConfigFromJsonFile(const std::string& path,
                                  int& outConfigVersion,
                                  IscsiConfig& outIscsi,
                                  std::vector<DiskPersistentConfig>& outDisks,
                                  std::vector<TargetPersistentConfig>& outTargets);
}

// ============================================================================
// TargetConfigManager
// ============================================================================

TargetConfigManager::TargetConfigManager()
{
    // Use platform helper for config path.
    // On macOS with sandbox ON, this automatically uses the app container.
    // On macOS with sandbox OFF, uses ~/Documents/cetusiscsi/config.
    m_configPath = platform::getConfigFilePath();

    initDefaults();
    load();
}

TargetConfigManager::~TargetConfigManager()
{
    save();
}

void TargetConfigManager::setIscsiConfig(const IscsiConfig& cfg)
{
    m_iscsiConfig = cfg;
    syncLegacyFromConfig();
    save();
    if (onSettingsChanged) onSettingsChanged();
}

TargetGlobalSettings TargetConfigManager::globalSettings() const
{
    return m_globalSettings;
}

void TargetConfigManager::setGlobalSettings(const TargetGlobalSettings& settings)
{
    m_globalSettings = settings;
    syncConfigFromLegacy();
    save();
    if (onSettingsChanged) onSettingsChanged();
}

void TargetConfigManager::syncLegacyFromConfig()
{
    m_globalSettings.listenPort               = m_iscsiConfig.portal.listenPort;
    m_globalSettings.listenAddress             = m_iscsiConfig.portal.listenAddress;
    m_globalSettings.autoStart                 = m_iscsiConfig.portal.autoStart;
    m_globalSettings.maxConnections            = m_iscsiConfig.portal.maxConnections;
    m_globalSettings.maxSessions               = m_iscsiConfig.portal.maxSessions;
    m_globalSettings.maxRecvDataSegmentLength  = m_iscsiConfig.session.maxRecvDataSegmentLength;
    m_globalSettings.maxBurstLength            = m_iscsiConfig.session.maxBurstLength;
    m_globalSettings.firstBurstLength          = m_iscsiConfig.session.firstBurstLength;
    m_globalSettings.headerDigest              = m_iscsiConfig.digest.headerDigest;
    m_globalSettings.dataDigest                = m_iscsiConfig.digest.dataDigest;
    m_globalSettings.nopInterval               = m_iscsiConfig.timers.nopInterval;
    m_globalSettings.defaultVirtualDiskPath    = m_iscsiConfig.storageDefaults.defaultVirtualDiskPath;
    m_globalSettings.defaultDiskSizeMB         = m_iscsiConfig.storageDefaults.defaultDiskSizeMB;
}

void TargetConfigManager::syncConfigFromLegacy()
{
    m_iscsiConfig.portal.listenPort                   = m_globalSettings.listenPort;
    m_iscsiConfig.portal.listenAddress                = m_globalSettings.listenAddress;
    m_iscsiConfig.portal.autoStart                    = m_globalSettings.autoStart;
    m_iscsiConfig.portal.maxConnections               = m_globalSettings.maxConnections;
    m_iscsiConfig.portal.maxSessions                  = m_globalSettings.maxSessions;
    m_iscsiConfig.session.maxRecvDataSegmentLength    = m_globalSettings.maxRecvDataSegmentLength;
    m_iscsiConfig.session.maxBurstLength              = m_globalSettings.maxBurstLength;
    m_iscsiConfig.session.firstBurstLength            = m_globalSettings.firstBurstLength;
    m_iscsiConfig.digest.headerDigest                 = m_globalSettings.headerDigest;
    m_iscsiConfig.digest.dataDigest                   = m_globalSettings.dataDigest;
    m_iscsiConfig.timers.nopInterval                  = m_globalSettings.nopInterval;
    m_iscsiConfig.storageDefaults.defaultVirtualDiskPath = m_globalSettings.defaultVirtualDiskPath;
    m_iscsiConfig.storageDefaults.defaultDiskSizeMB   = m_globalSettings.defaultDiskSizeMB;
}

std::vector<TargetPersistentConfig> TargetConfigManager::targetConfigs() const
{
    return m_targetConfigs;
}

void TargetConfigManager::addTargetConfig(const TargetPersistentConfig& config)
{
    for (const auto& tgt : m_targetConfigs) {
        if (tgt.targetName == config.targetName) {
            return;
        }
    }

    m_targetConfigs.push_back(config);
    save();
    if (onTargetConfigsChanged) onTargetConfigsChanged();
}

void TargetConfigManager::removeTargetConfig(const std::string& targetName)
{
    for (size_t i = 0; i < m_targetConfigs.size(); ++i) {
        if (m_targetConfigs[i].targetName == targetName) {
            m_targetConfigs.erase(m_targetConfigs.begin() + i);
            save();
            if (onTargetConfigsChanged) onTargetConfigsChanged();
            return;
        }
    }
}

void TargetConfigManager::updateTargetConfig(const TargetPersistentConfig& config)
{
    for (auto& tgt : m_targetConfigs) {
        if (tgt.targetName == config.targetName) {
            tgt = config;
            save();
            if (onTargetConfigsChanged) onTargetConfigsChanged();
            return;
        }
    }
}

TargetPersistentConfig* TargetConfigManager::findTargetConfig(const std::string& targetName)
{
    for (auto& tgt : m_targetConfigs) {
        if (tgt.targetName == targetName) {
            return &tgt;
        }
    }
    return nullptr;
}

std::vector<DiskPersistentConfig> TargetConfigManager::diskConfigs() const
{
    return m_diskConfigs;
}

void TargetConfigManager::addDiskConfig(const DiskPersistentConfig& config)
{
    for (const auto& disk : m_diskConfigs) {
        if (disk.diskId == config.diskId) {
            return;
        }
    }
    m_diskConfigs.push_back(config);
    save();
    if (onDiskConfigsChanged) onDiskConfigsChanged();
}

void TargetConfigManager::removeDiskConfig(const std::string& diskId)
{
    for (size_t i = 0; i < m_diskConfigs.size(); ++i) {
        if (m_diskConfigs[i].diskId == diskId) {
            m_diskConfigs.erase(m_diskConfigs.begin() + i);
            save();
            if (onDiskConfigsChanged) onDiskConfigsChanged();
            return;
        }
    }
}

void TargetConfigManager::updateDiskConfig(const DiskPersistentConfig& config)
{
    for (auto& disk : m_diskConfigs) {
        if (disk.diskId == config.diskId) {
            disk = config;
            save();
            if (onDiskConfigsChanged) onDiskConfigsChanged();
            return;
        }
    }
}

std::string TargetConfigManager::generateDefaultTargetIQN()
{
    auto now = std::chrono::system_clock::now();
    auto time_t = std::chrono::system_clock::to_time_t(now);
    std::tm tm_info{};
#ifdef _WIN32
    localtime_s(&tm_info, &time_t);
#else
    localtime_r(&time_t, &tm_info);
#endif

    char yearMonth[16];
    std::strftime(yearMonth, sizeof(yearMonth), "%Y-%m", &tm_info);
    char timestamp[32];
    std::strftime(timestamp, sizeof(timestamp), "%Y%m%d%H%M%S", &tm_info);

    // Get hostname
    char hostname[256] = "server";
    if (gethostname(hostname, sizeof(hostname)) != 0) {
        strcpy(hostname, "server");
    }

    std::string uniqueName;
    for (unsigned char ch : std::string(hostname)) {
        if (std::isalnum(ch) || ch == '-') {
            uniqueName.push_back(static_cast<char>(std::tolower(ch)));
        } else if (ch == '.' || ch == '_' || ch == ' ') {
            uniqueName.push_back('-');
        }
    }
    if (uniqueName.empty()) {
        uniqueName = "target";
    }
    uniqueName += "-";
    uniqueName += timestamp;

    std::string result = "iqn.";
    result += yearMonth;
    result += ".com.cetuslab:";
    result += uniqueName;
    return result;
}

// ============================================================================
// Save / Load — thin wrappers over the NSJSONSerialization bridge.
// On-disk format is real nested JSON matching examples/iscsi_target.json;
// the Swift UI (target/src/ui/ConfigManager.swift) reads it with
// JSONSerialization.jsonObject(with:).
// ============================================================================

void TargetConfigManager::save()
{
    target_config_json::saveTargetConfigToJsonFile(
        m_configPath,
        ISCSI_CONFIG_VERSION,
        m_iscsiConfig,
        m_diskConfigs,
        m_targetConfigs);
}

void TargetConfigManager::load()
{
    // Start from clean defaults.  If the file is missing or unparseable we
    // keep the defaults rather than accepting a half-populated config.
    initDefaults();
    m_targetConfigs.clear();
    m_diskConfigs.clear();

    IscsiConfig iscsi;
    std::vector<DiskPersistentConfig> disks;
    std::vector<TargetPersistentConfig> targets;
    int savedVersion = ISCSI_CONFIG_VERSION;

    if (!target_config_json::loadTargetConfigFromJsonFile(
            m_configPath, savedVersion, iscsi, disks, targets)) {
        return;
    }

    m_iscsiConfig   = iscsi;
    m_diskConfigs   = std::move(disks);
    m_targetConfigs = std::move(targets);
    m_iscsiConfig.configVersion = ISCSI_CONFIG_VERSION;
    syncLegacyFromConfig();

    // Rewrite with the current version tag if we loaded an older schema.
    if (savedVersion < ISCSI_CONFIG_VERSION) {
        save();
    }
}

bool TargetConfigManager::reloadIscsiSection()
{
    IscsiConfig iscsi;
    std::vector<DiskPersistentConfig> disks;
    std::vector<TargetPersistentConfig> targets;
    int savedVersion = ISCSI_CONFIG_VERSION;
    if (!target_config_json::loadTargetConfigFromJsonFile(
            m_configPath, savedVersion, iscsi, disks, targets)) {
        return false;
    }
    m_iscsiConfig = iscsi;
    m_iscsiConfig.configVersion = ISCSI_CONFIG_VERSION;
    syncLegacyFromConfig();
    return true;
}

void TargetConfigManager::resetToDefaults()
{
    initDefaults();
    m_targetConfigs.clear();
    m_diskConfigs.clear();
    save();
}

bool TargetConfigManager::exportConfig(const std::string& filePath) const
{
    return target_config_json::saveTargetConfigToJsonFile(
        filePath,
        ISCSI_CONFIG_VERSION,
        m_iscsiConfig,
        m_diskConfigs,
        m_targetConfigs);
}

bool TargetConfigManager::importConfig(const std::string& filePath)
{
    IscsiConfig iscsi;
    std::vector<DiskPersistentConfig> disks;
    std::vector<TargetPersistentConfig> targets;
    int savedVersion = ISCSI_CONFIG_VERSION;

    if (!target_config_json::loadTargetConfigFromJsonFile(
            filePath, savedVersion, iscsi, disks, targets)) {
        return false;
    }

    m_iscsiConfig   = iscsi;
    m_diskConfigs   = std::move(disks);
    m_targetConfigs = std::move(targets);
    m_iscsiConfig.configVersion = ISCSI_CONFIG_VERSION;
    syncLegacyFromConfig();

    save();
    if (onSettingsChanged) onSettingsChanged();
    if (onTargetConfigsChanged) onTargetConfigsChanged();
    if (onDiskConfigsChanged) onDiskConfigsChanged();
    return true;
}

void TargetConfigManager::initDefaults()
{
    m_iscsiConfig.resetDefaults();
    syncLegacyFromConfig();
}
