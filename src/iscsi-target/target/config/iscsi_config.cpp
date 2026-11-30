#include "iscsi_config.h"
#include "platform/platform_paths.h"

// ============================================================================
// resetDefaults — zero out each sub-config to its struct-default initializer.
// All JSON serialization lives in target_config_manager_json.mm (Apple) or
// target_config_manager_json_stub.cpp (non-Apple).  Kept separate so the
// runtime C++ core has no dependency on Foundation or a JSON library.
// ============================================================================

void PortalConfig::resetDefaults()          { *this = PortalConfig{}; }
void SessionConfig::resetDefaults()         { *this = SessionConfig{}; }
void DigestConfig::resetDefaults()          { *this = DigestConfig{}; }
void ErrorRecoveryConfig::resetDefaults()   { *this = ErrorRecoveryConfig{}; }
void TimerConfig::resetDefaults()           { *this = TimerConfig{}; }
void AuthConfig::resetDefaults()            { *this = AuthConfig{}; }
void BonjourConfig::resetDefaults()         { *this = BonjourConfig{}; }

void StorageDefaultsConfig::resetDefaults() {
    *this = StorageDefaultsConfig{};
    defaultVirtualDiskPath = platform::getDefaultDiskPath();
}

IscsiConfig::IscsiConfig() {
    storageDefaults.defaultVirtualDiskPath = platform::getDefaultDiskPath();
}

void IscsiConfig::resetDefaults() {
    portal.resetDefaults();
    session.resetDefaults();
    digest.resetDefaults();
    errorRecovery.resetDefaults();
    timers.resetDefaults();
    auth.resetDefaults();
    bonjour.resetDefaults();
    storageDefaults.resetDefaults();
    configVersion = ISCSI_CONFIG_VERSION;
}
