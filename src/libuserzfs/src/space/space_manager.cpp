// space_manager.cpp — milestone M3 (W1).  Not implemented yet.
#include "space_manager.h"

namespace userzfs::space {
Result<std::unique_ptr<SpaceManager>> SpaceManager::forNewPool(vdev::Vdev&) {
    return makeError(UZFS_ENOTSUP, "space manager not implemented yet");
}
Result<std::unique_ptr<SpaceManager>> SpaceManager::load(vdev::Vdev&, write::ObjectWriter&, const std::vector<uint64_t>&,
                                                         const std::vector<uint64_t>&) {
    return makeError(UZFS_ENOTSUP, "space manager not implemented yet");
}
} // namespace userzfs::space
