// features.h — pool feature registry and import checks (spec S03).
#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace userzfs::codec {

enum FeatureFlag : uint32_t {
    kFeatureReadOnlyCompat = 1u << 0,
    kFeatureMos = 1u << 1,
    kFeatureActivateOnEnable = 1u << 2,
    kFeaturePerDataset = 1u << 3,
    kFeatureNoUpgrade = 1u << 4,
};

enum class FeatureType { Boolean, Uint64Array };

struct FeatureInfo {
    std::string_view name;   // short name
    std::string_view guid;   // on-disk identifier
    uint32_t flags;
    FeatureType type;
    std::vector<std::string_view> depends;  // short names
    bool supportedRead;      // this library can import pools with it active
    bool supportedWrite;     // ... read-write, and can enable/activate it
};

const std::vector<FeatureInfo>& featureTable();
const FeatureInfo* featureByName(std::string_view name);
const FeatureInfo* featureByGuid(std::string_view guid);

// GUID syntax (S03 §3).
bool isValidFeatureGuid(std::string_view guid);

// The feature and everything it depends on, dependencies first.
std::vector<const FeatureInfo*> featureWithDependencies(std::string_view name);

enum class ImportMode { ReadWrite, ReadOnly, Refuse };

struct ImportCheck {
    ImportMode mode = ImportMode::ReadWrite;
    std::vector<std::string> unsupportedForRead;   // block any import
    std::vector<std::string> unsupportedForWrite;  // block read-write import
};

// Applies the import rules of S03 §7.
//   labelFeatures: GUIDs in the label's features_for_read nvlist
//   forRead/forWrite: GUID → refcount from the MOS feature ZAPs
// Support levels come from the registry (supportedRead / supportedWrite).
ImportCheck checkImport(const std::set<std::string>& labelFeatures,
                        const std::map<std::string, uint64_t>& forRead,
                        const std::map<std::string, uint64_t>& forWrite);

} // namespace userzfs::codec
