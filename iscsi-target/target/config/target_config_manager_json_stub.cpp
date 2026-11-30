// target_config_manager_json_stub.cpp
// ============================================================================
// Non-Apple stub for the Foundation-backed JSON bridge defined in
// target_config_manager_json.mm.  Linked into headless Linux/Windows builds.
//
// Headless target has no persistent state — save() is a no-op and load()
// always fails, causing TargetConfigManager to keep its in-memory defaults.
// ============================================================================

#include "target_config_manager.h"
#include "iscsi_config.h"

#include <string>
#include <vector>

namespace target_config_json {

bool saveTargetConfigToJsonFile(const std::string& /*path*/,
                                int /*configVersion*/,
                                const IscsiConfig& /*iscsi*/,
                                const std::vector<DiskPersistentConfig>& /*disks*/,
                                const std::vector<TargetPersistentConfig>& /*targets*/) {
    return false;
}

bool loadTargetConfigFromJsonFile(const std::string& /*path*/,
                                  int& /*outConfigVersion*/,
                                  IscsiConfig& /*outIscsi*/,
                                  std::vector<DiskPersistentConfig>& /*outDisks*/,
                                  std::vector<TargetPersistentConfig>& /*outTargets*/) {
    return false;
}

} // namespace target_config_json
