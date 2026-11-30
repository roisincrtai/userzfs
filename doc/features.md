# Pool features

ZFS pools use version 5000 plus **feature flags**. Each feature has a GUID
(stored on disk) and a short name, plus these properties:

- **Compatibility:**
  - *read-incompatible*: an implementation that does not support the feature
    must refuse a pool where it is active;
  - *read-only compatible* (RO): such an implementation may import the pool
    read-only.
- **Scope:**
  - *pool* features are reference-counted pool-wide;
  - *per-dataset* features are also reference-counted on each dataset that
    uses them;
  - *MOS* marks features that change how the MOS itself is stored. A reader
    needs them even to inspect pool metadata.
- **Dependencies:** enabling a feature first enables the features it depends on.

Feature states per pool: **disabled**, **enabled** (allowed, not used),
**active** (on-disk format uses it).

## libuserzfs support

**Read** is the milestone from which libuserzfs imports a pool with the
feature active. For RO features no read support is needed; "—" means a
read-only import already works. **Write** is the milestone from which
libuserzfs imports read-write and can enable and activate the feature.
Milestones are defined in [plan.md](plan.md#milestones).

| Feature | GUID | Compat | Scope | Depends on | Read | Write | Notes |
|---|---|---|---|---|---|---|---|
| async_destroy | com.delphix:async_destroy | RO | pool | — | — | M3 | background destroy tree; needed to import a pool mid-destroy read-write |
| empty_bpobj | com.delphix:empty_bpobj | RO | pool | — | — | M3 | shared empty block-pointer object |
| lz4_compress | org.illumos:lz4_compress | read-incompat | pool | — | M1 | M3 | active on enable |
| multi_vdev_crash_dump | com.joyent:multi_vdev_crash_dump | read-incompat | pool | — | M14 | never | dump volumes; never activated by libuserzfs |
| spacemap_histogram | com.delphix:spacemap_histogram | RO | pool | — | — | M3 | |
| enabled_txg | com.delphix:enabled_txg | RO | pool | — | — | M3 | |
| hole_birth | com.delphix:hole_birth | read-incompat | pool, MOS | enabled_txg | M1 | M3 | active on enable |
| zpool_checkpoint | com.delphix:zpool_checkpoint | RO | pool | — | — | M14 | |
| spacemap_v2 | com.delphix:spacemap_v2 | RO | pool | — | — | M3 | active on enable |
| extensible_dataset | com.delphix:extensible_dataset | read-incompat | pool | — | M1 | M3 | |
| bookmarks | com.delphix:bookmarks | RO | pool | extensible_dataset | — | M6 | |
| filesystem_limits | com.joyent:filesystem_limits | RO | pool | extensible_dataset | — | M6 | filesystem/snapshot count limits; also apply to volumes |
| embedded_data | com.delphix:embedded_data | read-incompat | pool, MOS | — | M1 | M3 | active on enable |
| livelist | com.delphix:livelist | RO | pool | extensible_dataset | — | M6 | |
| log_spacemap | com.delphix:log_spacemap | RO | pool | spacemap_v2 | — | M3 | active on most current pools |
| large_blocks | org.open-zfs:large_blocks | read-incompat | per-dataset | extensible_dataset | M1 | M12 | blocks > 128 KiB |
| large_dnode | org.zfsonlinux:large_dnode | read-incompat | per-dataset | extensible_dataset | M1 | M12 | |
| sha512 | org.illumos:sha512 | read-incompat | per-dataset | extensible_dataset | M1 | M12 | SHA-512/256 checksum |
| skein | org.illumos:skein | read-incompat | per-dataset | extensible_dataset | M1 | M12 | own implementation from the published spec |
| edonr | org.illumos:edonr | read-incompat | per-dataset | extensible_dataset | M1 | M12 | own implementation from the published spec |
| redaction_bookmarks | com.delphix:redaction_bookmarks | read-incompat | pool | bookmark_v2, extensible_dataset, bookmarks | M10 | M10 | |
| redacted_datasets | com.delphix:redacted_datasets | read-incompat | per-dataset | extensible_dataset | M10 | M10 | |
| bookmark_written | com.delphix:bookmark_written | read-incompat | pool | bookmark_v2, extensible_dataset, bookmarks | M6 | M6 | |
| device_removal | com.delphix:device_removal | read-incompat | pool, MOS | — | M9 | M14 | read through indirect vdevs |
| obsolete_counts | com.delphix:obsolete_counts | RO | pool | extensible_dataset, device_removal | — | M14 | |
| userobj_accounting | org.zfsonlinux:userobj_accounting | RO | per-dataset | extensible_dataset | — | M7 | user/group object accounting of filesystems |
| bookmark_v2 | com.datto:bookmark_v2 | read-incompat | pool | extensible_dataset, bookmarks | M6 | M6 | |
| encryption | com.datto:encryption | read-incompat | per-dataset | extensible_dataset, bookmark_v2 | M6 | M13 | M6: import with encrypted datasets locked (no keys); M13: full |
| project_quota | org.zfsonlinux:project_quota | RO | per-dataset | extensible_dataset | — | M7 | project accounting and quotas of filesystems |
| allocation_classes | org.zfsonlinux:allocation_classes | RO | pool | — | — | M12 | special and dedup vdevs |
| resilver_defer | com.datto:resilver_defer | RO | pool | — | — | M9 | |
| device_rebuild | org.openzfs:device_rebuild | RO | pool | — | — | M9 | sequential rebuild |
| zstd_compress | org.freebsd:zstd_compress | read-incompat | per-dataset | extensible_dataset | M1 | M12 | |
| draid | org.openzfs:draid | read-incompat | pool, MOS | — | M14 | M14 | |
| draid_failure_domains | com.seagate:draid_failure_domains | read-incompat | pool, MOS | draid | M14 | M14 | |
| zilsaxattr | org.openzfs:zilsaxattr | RO | per-dataset | extensible_dataset | — | M7 | intent-log records for system-attribute xattrs |
| head_errlog | com.delphix:head_errlog | read-incompat | pool | — | M1 | M3 | active on enable; per-dataset error log |
| blake3 | org.openzfs:blake3 | read-incompat | per-dataset | extensible_dataset | M1 | M12 | |
| block_cloning | com.fudosecurity:block_cloning | RO | pool | — | — | M12 | block-reference table; volume copy offload |
| block_cloning_endian | com.truenas:block_cloning_endian | RO | pool | — | — | M12 | |
| vdev_zaps_v2 | com.klarasystems:vdev_zaps_v2 | read-incompat | pool, MOS | — | M1 | M3 | root vdev ZAP |
| redaction_list_spill | com.delphix:redaction_list_spill | read-incompat | pool | redaction_bookmarks | M10 | M10 | |
| raidz_expansion | org.openzfs:raidz_expansion | read-incompat | pool, MOS | — | M9 | M14 | reading expanded raidz needs expansion-aware layout |
| fast_dedup | com.klarasystems:fast_dedup | RO | pool | — | — | M12 | log-based dedup table |
| longname | org.zfsonlinux:longname | read-incompat | per-dataset | extensible_dataset | M1 (directories readable from M7) | M7 | file names longer than 255 bytes (limit in S35) |
| large_microzap | com.klarasystems:large_microzap | RO | per-dataset | extensible_dataset, large_blocks | — | M12 | |
| dynamic_gang_header | com.klarasystems:dynamic_gang_header | read-incompat | pool, MOS | — | M1 | M12 | enabled only at pool creation |
| physical_rewrite | com.truenas:physical_rewrite | RO | per-dataset | extensible_dataset | — | M12 | |
| anyraid | com.klarasystems:anyraid | read-incompat | pool, MOS | — | M14 | M14 | |

GUIDs, compatibility and dependencies are on-disk facts. They are confirmed in
spec S03 before implementation.

## Compatibility files

libuserzfs ships a compatibility file per milestone (for example
`userzfs-m3`). It lists the features that milestone supports for writing.
Other implementations can then create pools that libuserzfs imports
read-write: `zpool create -o compatibility=userzfs-m3 ...`. libuserzfs also
honours the `compatibility` pool property on its own pools.

## Open items

| # | Item |
|---|---|
| O1 | Resolved: the filesystem layer (M7) maintains user/group/project accounting, including for received filesystems. |
| O2 | Dump volumes (`multi_vdev_crash_dump`): read support only, or refuse. |
| O3 | Dedup table memory: maximum in-memory entries per pool, and behaviour when exceeded. |
| O4 | Features added by newer ZFS releases are tracked by the interop matrix; each needs an entry here before support. |
