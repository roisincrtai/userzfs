// properties.h — dataset and pool properties (spec S20; storage S18 §5,
// S08 §3.5; features S03).
//
// The catalogue of native properties, parsing and formatting of values, and
// the effective-value lookup of S18 §5.3 over any MOS reader (a read-only
// PoolView or a WritablePool).  The write rules (zfs set / inherit, zpool
// set, feature enable) are members of WritablePool implemented in
// properties.cpp.
#pragma once

#include "../util/result.h"
#include "dsl_records.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace userzfs::dsl {
class PoolView;
}

namespace userzfs::dsl::props {

// --- catalogue (S20 §4, §5) --------------------------------------------------

enum class Kind : uint8_t { Index, Number, String };
enum TypeMask : uint8_t { kFs = 1, kVol = 2, kSnap = 4 };
// S20 §2: I inheritable, L local only, O set once, R read-only.
enum class Cls : uint8_t { Inherit, Local, Once, ReadOnly };
// Where the value lives (S20 §3.1).
enum class Store : uint8_t { Zap, Elsewhere, Computed };
// How a number is shown (human form).
enum class Fmt : uint8_t { Plain, Size, SizeNone, Count, Time, Ratio };

struct IndexName {
    std::string_view name;
    uint64_t value;
    bool alias = false;   // accepted on input, never printed
};

struct PropDef {
    std::string_view name;
    Kind kind;
    uint8_t types;
    Cls cls;
    Store store;
    uint64_t defNum = 0;
    std::string_view defStr;
    std::vector<IndexName> names;     // Index kind
    Fmt fmt = Fmt::Plain;
    bool hidden = false;              // not listed by "all"
    bool settable = true;             // false for R and for names this writer never sets
};

const std::vector<PropDef>& table();
// Canonical name or alias (compress, recsize, refer, ...).
const PropDef* find(std::string_view name);
// The "all" listing order (S20 catalogue, in the reference tool's order).
const std::vector<std::string_view>& allOrder();

// User property names (S20 §6.4): at least one ':', characters a-z 0-9 - _ . :,
// at most 255 bytes, not beginning with '-'.
bool isUserPropertyName(std::string_view name);
// Names reserved for S37 (userused@...) and written@ / written# queries.
bool isReservedQueryName(std::string_view name);

// A value as stored in a ZAP entry.
struct Value {
    bool isString = false;
    uint64_t num = 0;
    std::string str;
};

// Parses a command-line value of a native property into its stored form.
Result<Value> parseValue(const PropDef& def, std::string_view text);
// Parses a size or count ("1G", "512K", "none", "1.5M").
Result<uint64_t> parseSizeText(std::string_view text, bool allowNone);
// Name of an index value, or the number when it is not in the table.
std::string indexName(const PropDef& def, uint64_t v);
// zfs-style size: 0B, 512B, 1.50K, 16.1M, 107G.
std::string niceNumber(uint64_t v);
// "1.85x" (human) or "1.85" (parsable) from a ×100 ratio.
std::string ratioText(uint64_t ratio100, bool parsable);
// Human and parsable forms of a number of property `def`.
std::string formatNumber(const PropDef& def, uint64_t v, bool parsable);

// --- compression and checksum values (S20 §4.2, §4.4) -----------------------

inline uint8_t compressionAlgorithm(uint64_t v) { return uint8_t(v & 0x7f); }
inline uint8_t compressionLevel(uint64_t v) { return uint8_t(v >> 7); }

// --- MOS access for the lookup -----------------------------------------------

using ZapMap = std::map<std::string, Value>;

class MosReader {
public:
    virtual ~MosReader() = default;
    virtual Result<DirRecord> dir(uint64_t obj) = 0;
    virtual Result<DatasetRecord> ds(uint64_t obj) = 0;
    // Every entry of a ZAP object (uint64 or string values).  Entries with
    // other value forms are returned as numbers of their first integer.
    virtual Result<ZapMap> zap(uint64_t obj) = 0;
    // Object type (S10) of a MOS object; 196 for extended DSL objects.
    virtual Result<uint8_t> objectType(uint64_t obj) = 0;
    // `used` of a deadlist header (S19 §3.1).
    virtual Result<uint64_t> deadlistUsed(uint64_t obj) = 0;
};

// Backend over a read-only pool.
std::unique_ptr<MosReader> readerFor(PoolView& view);

// --- reporting ---------------------------------------------------------------

struct DatasetRef {
    std::string name;
    uint64_t dirObj = 0, dsObj = 0;
    bool snapshot = false, volume = false;
    uint64_t volsize = 0, volblocksize = 0;
};

struct PoolContext {
    std::string poolName;
    uint64_t rootDir = 0, originSnap = 0;
    std::map<uint64_t, std::string> dirNames;   // directory object -> full name
    std::map<uint64_t, std::string> dsNames;    // dataset object -> full name
    bool readOnlyImport = false;
    bool haveSpace = false;
    uint64_t adjustedPoolSize = 0;              // P of S20 §6.10
    // Values kept in a filesystem's master node (S33 §3.2): version,
    // normalization, utf8only, casesensitivity; nullopt when not a filesystem.
    std::function<std::optional<uint64_t>(uint64_t dsObj, const std::string& prop)> zplValue;
};

struct PropValue {
    std::string property;
    std::string value;      // as the tool prints it
    std::string parsable;   // -p form
    std::string source;     // "-", "default", "local", "received", "temporary", "inherited from X"
    std::string received;   // the received value, when one exists ("-" otherwise)
};

// The effective value and its source by S18 §5.3 (S20 §6.1).
struct Lookup {
    bool found = false;
    Value value;
    std::string source;       // "local", "received", "inherited from X", "default"
    uint64_t atDir = 0;       // directory where the value was found
    bool fromRecvd = false;
};
Result<Lookup> lookupProperty(MosReader& mos, const PoolContext& pc, const DatasetRef& d, const std::string& name,
                              bool inheritable);

// zfs get: `names` empty or {"all"} = every property applicable to the type
// plus user properties.  Unknown names are an error (UZFS_EINVAL).
Result<std::vector<PropValue>> getDatasetProperties(MosReader& mos, const PoolContext& pc, const DatasetRef& d,
                                                    const std::vector<std::string>& names);

// Space available to directory `dirObj` (S20 §6.10 A(d)); UINT64_MAX = no limit.
Result<uint64_t> availableToDir(MosReader& mos, const PoolContext& pc, uint64_t dirObj);
// The `available` property of head dataset `d` (§6.10).
Result<uint64_t> availableForDataset(MosReader& mos, const PoolContext& pc, const DatasetRef& d);

// auto(V, B) of S20 §6.11 for a pool whose top-level vdevs are described by
// `tops` (raidz: children, parity, ashift; others: children 0).
struct TopLevelShape {
    bool raidz = false;
    uint64_t children = 0, parity = 0, ashift = 9;
};
uint64_t autoRefreservation(uint64_t volsize, uint64_t volblocksize, const std::vector<TopLevelShape>& tops, uint64_t copies = 1);

// --- pool properties (S20 §6.14) ---------------------------------------------

struct PoolPropDef {
    std::string_view name;
    Kind kind;
    bool settable;
    bool stored;            // in pool_props
    uint64_t defNum;
    std::string_view defStr;
    std::vector<IndexName> names;
};
const std::vector<PoolPropDef>& poolTable();
const PoolPropDef* findPool(std::string_view name);

// Everything zpool get reports, gathered by the caller.
struct PoolPropInput {
    std::string name;
    uint64_t guid = 0;
    std::string health;
    bool readOnly = false;
    bool haveSize = false, haveAllocated = false;
    uint64_t size = 0, allocated = 0, freeing = 0, leaked = 0, loadGuid = 0;
    std::optional<std::string> comment, compatibility;
    std::string cachefile;
    uint64_t version = 5000;
    ZapMap poolProps;                // the pool_props object
    std::map<std::string, uint64_t> features;   // GUID -> refcount (both ZAPs)
    std::map<uint64_t, std::string> dsNames;    // for bootfs
};
// zpool get: names empty or {"all"} = every property, features and user
// properties.  Unknown names are an error.
Result<std::vector<PropValue>> getPoolProperties(const PoolPropInput& in, const std::vector<std::string>& names);

// Read-only pools: the context and the inputs from a PoolView.
Result<PoolContext> contextFor(PoolView& view, MosReader& mos);
Result<PoolPropInput> poolInputFor(PoolView& view, MosReader& mos);

} // namespace userzfs::dsl::props
