// policy.h — per-dataset cache policies: the primarycache, secondarycache
// and prefetch properties (S20 index values), as the read path applies them.
// No dependencies, so the block reader and object sets can carry them.
#pragma once

#include <cstdint>

namespace userzfs::cache {

// Values of primarycache / secondarycache / prefetch (S20: none 0,
// metadata 1, all 2).
enum class Policy : uint8_t { None = 0, Metadata = 1, All = 2 };

inline bool allows(Policy p, bool metadata) { return p == Policy::All || (p == Policy::Metadata && metadata); }
inline Policy policyFromValue(uint64_t v) { return v == 0 ? Policy::None : v == 1 ? Policy::Metadata : Policy::All; }

struct CacheHints {
    Policy primary = Policy::All;     // what the ARC may keep
    Policy secondary = Policy::All;   // what may go to cache devices (L2ARC)
    Policy prefetch = Policy::All;    // what predictive prefetch may read ahead
};

} // namespace userzfs::cache
