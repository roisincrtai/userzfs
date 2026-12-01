// pool_writer.cpp — milestone M3 (W1).  Not implemented yet.
#include "pool_writer.h"

namespace userzfs::pool {
Result<NewTree> buildNewTree(const std::vector<TopLevelSpec>&, uint32_t, bool) { return makeError(UZFS_ENOTSUP, "not implemented yet"); }
Result<void> writeLabels(vdev::Vdev&, const NvList&, uint64_t) { return makeError(UZFS_ENOTSUP, "not implemented yet"); }
Result<void> commitTxg(vdev::Vdev&, const Uberblock&, const NvList*) { return makeError(UZFS_ENOTSUP, "not implemented yet"); }
NvList labelConfigFor(const NvList&, const NvList&, uint64_t, uint64_t) { return NvList(); }
uint64_t guidSumOf(const NvList&) { return 0; }
} // namespace userzfs::pool
