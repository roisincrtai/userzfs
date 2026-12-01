// sa.h — system attributes of filesystem objects (spec S34): the SA
// registry and layouts, the SA buffer of bonus and spill, the legacy znode,
// and the bonus/spill split a writer uses.
#pragma once

#include "../write/object_writer.h"

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace userzfs::zpl {

// The ZPL attributes (S34 §3.6), in table order.  The first 16 have fixed
// legacy numbers 0 … 15.
enum class A : int {
    Atime, Mtime, Ctime, Crtime, Gen, Mode, Size, Parent, Links, Xattr, Rdev, Flags, Uid, Gid, Pad, ZnodeAcl,
    DaclCount, Symlink, Scanstamp, DaclAces, Dxattr, Projid, Seq,
    Count
};
constexpr int kAttrCount = int(A::Count);
// Attributes a writer registers (S34 §5.4.1): every one but ZPL_SEQ, which
// only development software after 2.4 writes (S34 Q5).
constexpr int kAttrsRegistered = int(A::Seq);

struct AttrDef {
    const char* name;
    uint16_t length;   // 0 = variable
    uint8_t swap;      // 0 uint64, 1 uint32, 2 uint16, 3 bytes, 4 ACL
};
const AttrDef& attrDef(A a);

constexpr uint32_t kSaMagic = 0x002F505A;
constexpr uint8_t kBonusZnode = 17, kBonusSa = 44;
constexpr size_t kZnodeSize = 264;          // S34 §3.5
constexpr size_t kZnodeAclOffset = 176;
constexpr size_t kMaxSpill = 131072;

// One registry entry (S34 §3.2).
struct RegEntry {
    std::string name;
    uint16_t num = 0;
    uint8_t swap = 0;
    uint16_t length = 0;
};

// The attribute table of one filesystem (S34 §5.1) and the writer's
// registration of attributes and layouts (§5.4.1).
class SaTable {
public:
    // saMaster = 0: a filesystem without SA (only legacy znodes).
    static Result<SaTable> load(write::ObjectWriter& os, uint64_t saMaster);

    uint64_t saMaster() const { return m_saMaster; }
    // The number of attribute `a` in this filesystem, if it is registered
    // (numbers 0 … 15 always exist through the legacy definitions).
    std::optional<uint16_t> num(A a) const { return m_byAttr[size_t(a)]; }
    const RegEntry* entry(uint16_t num) const;
    const std::vector<uint16_t>* layout(uint16_t number) const;
    // Which ZPL attribute a number is, if any.
    std::optional<A> attrOf(uint16_t num) const;

    // Writer: registers every attribute of the table that is missing
    // (creating the registry), then returns the layout number of `attrs`,
    // adding a layout (and the layouts object) when none matches.
    Result<void> ensureRegistered(write::ObjectWriter& os);
    Result<uint16_t> layoutFor(write::ObjectWriter& os, const std::vector<uint16_t>& attrs);

private:
    void addEntry(const RegEntry& e);
    uint64_t m_saMaster = 0, m_registry = 0, m_layoutsObj = 0;
    std::map<uint16_t, RegEntry> m_entries;
    std::array<std::optional<uint16_t>, kAttrCount> m_byAttr{};
    std::map<uint16_t, std::vector<uint16_t>> m_layouts;   // stored layouts (≥ 2)
    bool m_registryComplete = false;
};

// One attribute of an object: its number and value bytes, in the object
// set's byte order.
struct SaItem {
    uint16_t num = 0;
    std::vector<uint8_t> bytes;
};
using SaList = std::vector<SaItem>;

// Decodes one SA buffer (bonus or spill, S34 §3.4) and appends its
// attributes to `out`, converted to byte order `want`.  An all-zero header is
// the empty layout.  `usedEnd` receives the used size.
Result<void> decodeSaBuffer(const SaTable& t, std::span<const uint8_t> buf, ByteOrder want, SaList& out,
                            size_t* usedEnd = nullptr);

// The legacy znode's 16 attributes as items (S34 §3.5), in `want` order.
Result<SaList> decodeZnode(const SaTable& t, std::span<const uint8_t> bonus, ByteOrder order);

// Header size H for V variable-length attributes (S34 §3.4).
inline size_t saHeaderSize(size_t v) { return ((6 + 2 * std::max<size_t>(v, 1)) + 7) / 8 * 8; }

// The bonus and spill buffers of an attribute list (S34 §5.4.4).
struct SaEncoded {
    std::vector<uint8_t> bonus;
    std::vector<uint8_t> spill;   // empty: no spill block
};
// `attrs` in stored order; dnodeBytes and nblkptr give F; curSpill is the
// current spill block size (it never shrinks while it exists).
Result<SaEncoded> encodeSa(write::ObjectWriter& os, SaTable& t, const SaList& attrs, size_t dnodeBytes, unsigned nblkptr,
                           size_t curSpill);

} // namespace userzfs::zpl
