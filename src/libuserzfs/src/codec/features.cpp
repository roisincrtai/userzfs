// features.cpp — feature registry built from the table in spec S03 §8.

#include "features.h"

#include <functional>

namespace userzfs::codec {

#if USERZFS_HAVE_ZSTD
constexpr bool kZstdReadable = true;
#else
constexpr bool kZstdReadable = false;
#endif

const std::vector<FeatureInfo>& featureTable() {
    // supportedRead/supportedWrite become true as milestones implement each
    // feature (doc/features.md).
    static const std::vector<FeatureInfo> table = {
        {"async_destroy", "com.delphix:async_destroy", kFeatureReadOnlyCompat, FeatureType::Boolean, {}, true, false},
        {"empty_bpobj", "com.delphix:empty_bpobj", kFeatureReadOnlyCompat, FeatureType::Boolean, {}, true, false},
        {"lz4_compress", "org.illumos:lz4_compress", kFeatureActivateOnEnable, FeatureType::Boolean, {}, true, false},
        {"multi_vdev_crash_dump", "com.joyent:multi_vdev_crash_dump", 0, FeatureType::Boolean, {}, false, false},
        {"spacemap_histogram", "com.delphix:spacemap_histogram", kFeatureReadOnlyCompat, FeatureType::Boolean, {}, true, false},
        {"enabled_txg", "com.delphix:enabled_txg", kFeatureReadOnlyCompat, FeatureType::Boolean, {}, true, false},
        {"hole_birth", "com.delphix:hole_birth", kFeatureMos | kFeatureActivateOnEnable, FeatureType::Boolean, {"enabled_txg"}, true, false},
        {"zpool_checkpoint", "com.delphix:zpool_checkpoint", kFeatureReadOnlyCompat, FeatureType::Boolean, {}, true, false},
        {"spacemap_v2", "com.delphix:spacemap_v2", kFeatureReadOnlyCompat | kFeatureActivateOnEnable, FeatureType::Boolean, {}, true, false},
        {"extensible_dataset", "com.delphix:extensible_dataset", 0, FeatureType::Boolean, {}, true, false},
        {"bookmarks", "com.delphix:bookmarks", kFeatureReadOnlyCompat, FeatureType::Boolean, {"extensible_dataset"}, true, false},
        {"filesystem_limits", "com.joyent:filesystem_limits", kFeatureReadOnlyCompat, FeatureType::Boolean, {"extensible_dataset"}, true, false},
        {"embedded_data", "com.delphix:embedded_data", kFeatureMos | kFeatureActivateOnEnable, FeatureType::Boolean, {}, true, false},
        {"livelist", "com.delphix:livelist", kFeatureReadOnlyCompat, FeatureType::Boolean, {"extensible_dataset"}, true, false},
        {"log_spacemap", "com.delphix:log_spacemap", kFeatureReadOnlyCompat, FeatureType::Boolean, {"spacemap_v2"}, true, false},
        {"large_blocks", "org.open-zfs:large_blocks", kFeaturePerDataset, FeatureType::Boolean, {"extensible_dataset"}, true, false},
        {"large_dnode", "org.zfsonlinux:large_dnode", kFeaturePerDataset, FeatureType::Boolean, {"extensible_dataset"}, true, false},
        {"sha512", "org.illumos:sha512", kFeaturePerDataset, FeatureType::Boolean, {"extensible_dataset"}, true, false},
        {"skein", "org.illumos:skein", kFeaturePerDataset, FeatureType::Boolean, {"extensible_dataset"}, false, false},
        {"edonr", "org.illumos:edonr", kFeaturePerDataset, FeatureType::Boolean, {"extensible_dataset"}, false, false},
        {"redaction_bookmarks", "com.delphix:redaction_bookmarks", 0, FeatureType::Boolean, {"bookmark_v2", "extensible_dataset", "bookmarks"}, false, false},
        {"redacted_datasets", "com.delphix:redacted_datasets", kFeaturePerDataset, FeatureType::Uint64Array, {"extensible_dataset"}, false, false},
        {"bookmark_written", "com.delphix:bookmark_written", 0, FeatureType::Boolean, {"bookmark_v2", "extensible_dataset", "bookmarks"}, true, false},
        {"device_removal", "com.delphix:device_removal", kFeatureMos, FeatureType::Boolean, {}, false, false},
        {"obsolete_counts", "com.delphix:obsolete_counts", kFeatureReadOnlyCompat, FeatureType::Boolean, {"extensible_dataset", "device_removal"}, true, false},
        {"userobj_accounting", "org.zfsonlinux:userobj_accounting", kFeatureReadOnlyCompat | kFeaturePerDataset, FeatureType::Boolean, {"extensible_dataset"}, true, false},
        {"bookmark_v2", "com.datto:bookmark_v2", 0, FeatureType::Boolean, {"extensible_dataset", "bookmarks"}, true, false},
        {"encryption", "com.datto:encryption", kFeaturePerDataset, FeatureType::Boolean, {"extensible_dataset", "bookmark_v2"}, false, false},
        {"project_quota", "org.zfsonlinux:project_quota", kFeatureReadOnlyCompat | kFeaturePerDataset, FeatureType::Boolean, {"extensible_dataset"}, true, false},
        {"allocation_classes", "org.zfsonlinux:allocation_classes", kFeatureReadOnlyCompat, FeatureType::Boolean, {}, true, false},
        {"resilver_defer", "com.datto:resilver_defer", kFeatureReadOnlyCompat, FeatureType::Boolean, {}, true, false},
        {"device_rebuild", "org.openzfs:device_rebuild", kFeatureReadOnlyCompat, FeatureType::Boolean, {}, true, false},
        {"zstd_compress", "org.freebsd:zstd_compress", kFeaturePerDataset, FeatureType::Boolean, {"extensible_dataset"}, kZstdReadable, false},
        {"draid", "org.openzfs:draid", kFeatureMos, FeatureType::Boolean, {}, false, false},
        {"draid_failure_domains", "com.seagate:draid_failure_domains", kFeatureMos, FeatureType::Boolean, {"draid"}, false, false},
        {"zilsaxattr", "org.openzfs:zilsaxattr", kFeatureReadOnlyCompat | kFeaturePerDataset, FeatureType::Boolean, {"extensible_dataset"}, true, false},
        {"head_errlog", "com.delphix:head_errlog", kFeatureActivateOnEnable, FeatureType::Boolean, {}, true, false},
        {"blake3", "org.openzfs:blake3", kFeaturePerDataset, FeatureType::Boolean, {"extensible_dataset"}, false, false},
        {"block_cloning", "com.fudosecurity:block_cloning", kFeatureReadOnlyCompat, FeatureType::Boolean, {}, true, false},
        {"block_cloning_endian", "com.truenas:block_cloning_endian", kFeatureReadOnlyCompat, FeatureType::Boolean, {}, true, false},
        {"vdev_zaps_v2", "com.klarasystems:vdev_zaps_v2", kFeatureMos, FeatureType::Boolean, {}, true, false},
        {"redaction_list_spill", "com.delphix:redaction_list_spill", 0, FeatureType::Boolean, {"redaction_bookmarks"}, false, false},
        {"raidz_expansion", "org.openzfs:raidz_expansion", kFeatureMos, FeatureType::Boolean, {}, false, false},
        {"fast_dedup", "com.klarasystems:fast_dedup", kFeatureReadOnlyCompat, FeatureType::Boolean, {}, true, false},
        {"longname", "org.zfsonlinux:longname", kFeaturePerDataset, FeatureType::Boolean, {"extensible_dataset"}, false, false},
        {"large_microzap", "com.klarasystems:large_microzap", kFeatureReadOnlyCompat | kFeaturePerDataset, FeatureType::Boolean, {"extensible_dataset", "large_blocks"}, true, false},
        {"dynamic_gang_header", "com.klarasystems:dynamic_gang_header", kFeatureMos | kFeatureNoUpgrade, FeatureType::Boolean, {}, true, false},
        {"physical_rewrite", "com.truenas:physical_rewrite", kFeatureReadOnlyCompat | kFeaturePerDataset, FeatureType::Boolean, {"extensible_dataset"}, true, false},
        {"anyraid", "com.klarasystems:anyraid", kFeatureMos, FeatureType::Boolean, {}, false, false},
    };
    return table;
}

const FeatureInfo* featureByName(std::string_view name) {
    for (const auto& f : featureTable())
        if (f.name == name) return &f;
    return nullptr;
}

const FeatureInfo* featureByGuid(std::string_view guid) {
    for (const auto& f : featureTable())
        if (f.guid == guid) return &f;
    return nullptr;
}

bool isValidFeatureGuid(std::string_view guid) {
    size_t colon = guid.find(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 == guid.size()) return false;
    if (guid.find(':', colon + 1) != std::string_view::npos) return false;
    for (size_t i = 0; i < guid.size(); ++i) {
        char c = guid[i];
        if (i == colon) continue;
        bool lowerOrDigit = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        bool ok = i < colon ? (lowerOrDigit || c == '.' || c == '-') : (lowerOrDigit || c == '_');
        if (!ok) return false;
    }
    return true;
}

std::vector<const FeatureInfo*> featureWithDependencies(std::string_view name) {
    std::vector<const FeatureInfo*> order;
    std::function<void(std::string_view)> visit = [&](std::string_view n) {
        const FeatureInfo* f = featureByName(n);
        if (!f) return;
        for (const FeatureInfo* seen : order)
            if (seen == f) return;
        for (std::string_view d : f->depends) visit(d);
        order.push_back(f);
    };
    visit(name);
    return order;
}

ImportCheck checkImport(const std::set<std::string>& labelFeatures,
                        const std::map<std::string, uint64_t>& forRead,
                        const std::map<std::string, uint64_t>& forWrite) {
    ImportCheck r;
    auto readable = [](const std::string& guid) {
        const FeatureInfo* f = featureByGuid(guid);
        return f && f->supportedRead;
    };
    auto writable = [](const std::string& guid) {
        const FeatureInfo* f = featureByGuid(guid);
        return f && f->supportedWrite;
    };
    for (const auto& guid : labelFeatures)
        if (!readable(guid)) r.unsupportedForRead.push_back(guid);
    for (const auto& [guid, refcount] : forRead)
        if (refcount > 0 && !readable(guid) && !labelFeatures.count(guid)) r.unsupportedForRead.push_back(guid);
    // Read-only-compatible features block only read-write imports.
    for (const auto& [guid, refcount] : forWrite)
        if (refcount > 0 && !writable(guid)) r.unsupportedForWrite.push_back(guid);
    // Read-incompatible features must also be writable for a read-write import.
    for (const auto& [guid, refcount] : forRead)
        if (refcount > 0 && readable(guid) && !writable(guid)) r.unsupportedForWrite.push_back(guid);
    if (!r.unsupportedForRead.empty()) r.mode = ImportMode::Refuse;
    else if (!r.unsupportedForWrite.empty()) r.mode = ImportMode::ReadOnly;
    return r;
}

} // namespace userzfs::codec
