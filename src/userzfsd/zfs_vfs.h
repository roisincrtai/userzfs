// zfs_vfs.h — the SMB server's filesystem interface (smbfs::Vfs) over a ZFS
// filesystem dataset, through the library's uzfs_fs_* API.
#pragma once

#include "smbfs/vfs.h"
#include "userzfs.h"

#include <functional>
#include <memory>
#include <string>

namespace userzfs::daemon {

// The snapshots of a dataset: name after '@' and its object-set id.
using SnapshotLister = std::function<std::vector<std::pair<std::string, uint64_t>>()>;

// Serves `dataset` of `pool`.  The dataset's snapshots are presented
// read-only under .zfs/snapshot/<name> (S33 §5.5; hidden from listings).
// `onClose` runs when the last reference goes away.
std::shared_ptr<smb::Vfs> makeZfsVfs(uzfs_pool_t* pool, const std::string& dataset, bool readOnly,
                                     SnapshotLister snapshots, std::function<void()> onClose, std::string& error);

// SID text <-> FUID mapping used for SMB security descriptors (S36 §5.3):
// S-1-22-1-<uid> and S-1-22-2-<gid> are POSIX ids (index 0); other SIDs use
// the FUID table (domain = the SID without its last sub-authority).
std::string fuidToSid(uzfs_fs_t* fs, uint64_t fuid, bool group);
bool sidToFuid(uzfs_fs_t* fs, const std::string& sid, bool group, bool create, uint64_t& fuid);

} // namespace userzfs::daemon
