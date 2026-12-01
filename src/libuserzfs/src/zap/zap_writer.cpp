// zap_writer.cpp — creating and updating ZAP objects (spec S11).
//
// Micro ZAPs are edited here directly (one block, S11 §3.2).  An entry that
// a micro ZAP cannot hold converts the object to a fat ZAP (S11 §5.7,
// §5.7.1), which FatEditor (zap_fat_edit.cpp) then maintains.
#include "zap_writer.h"
#include "zap_fat_edit.h"
#include "zap_format.h"

#include "../codec/byteorder.h"
#include "../format/objtype.h"

#include <algorithm>
#include <cstring>
#include <random>

namespace userzfs::zap {

namespace {

Error corrupt(const std::string& what) { return makeError(UZFS_ECORRUPT, "ZAP: " + what); }

// S11 §5.7 writer rule: a micro ZAP may hold at most this many entries with
// one hash, so that they fit one 16384-byte leaf after conversion: the
// count plus one, times 4, must stay below that leaf's 638 chunks.
constexpr unsigned kConvertedLeafChunks = 5 * (kConvertedBlockSize / 128) - 2;

// A new random salt: non-zero, with bit 0 set (S11 §3.2.1).
uint64_t newSalt() {
    thread_local std::mt19937_64 gen{std::random_device{}() ^ (uint64_t(std::random_device{}()) << 32)};
    return gen() | 1;
}

Result<void> checkName(const std::string& name) {
    if (name.empty()) return makeError(UZFS_EINVAL, "ZAP: empty name");
    if (name.find('\0') != std::string::npos) return makeError(UZFS_EINVAL, "ZAP names cannot contain NUL");
    // S11 §3.1: at most 256 bytes with the NUL (long names need a feature).
    if (name.size() + 1 > kMaxNameBytes) return makeError(UZFS_EINVAL, "ZAP: name longer than 255 bytes");
    return {};
}

Result<void> checkValue(uint8_t intSize, std::span<const uint64_t> values) {
    if (intSize != 1 && intSize != 2 && intSize != 4 && intSize != 8)
        return makeError(UZFS_EINVAL, "ZAP: integer size must be 1, 2, 4 or 8");
    if (values.size() * intSize > kMaxValueBytes) return makeError(UZFS_EINVAL, "ZAP: value longer than 8192 bytes");
    if (intSize < 8)
        for (uint64_t v : values)
            if (v >> (8 * intSize)) return makeError(UZFS_EINVAL, "ZAP: value does not fit its integer size");
    return {};
}

bool isZapType(uint8_t type) {
    const auto info = format::objectTypeInfo(type);
    return info.valid && info.byteswap == format::ByteswapClass::Zap;   // S10 §3
}

// Changes the data block size of an object that has a single block (S10
// §4.5); the caller rewrites the data.  Writers without setBlockSize get the
// object re-created at the same number with the same type, bonus and
// indirect shift.
Result<void> setSingleBlockSize(write::ObjectWriter& os, uint64_t object, uint32_t newSize) {
    auto info = os.info(object);
    if (!info) return info.error();
    if (info->dataBlockSize == newSize) return {};
    if (info->maxBlockId != 0) return makeError(UZFS_EINVAL, "ZAP: block size change of a multi-block object");
    auto changed = os.setBlockSize(object, newSize);
    if (changed || changed.error().code != UZFS_ENOTSUP) return changed;
    std::vector<uint8_t> bonus;
    if (info->bonusLength != 0) {
        auto b = os.bonus(object);
        if (!b) return b.error();
        bonus = std::move(*b);
    }
    if (auto r = os.destroyObject(object); !r) return r;
    if (auto r = os.createObjectAt(object, info->type, newSize, info->bonusType, info->bonusLength,
                                   info->indirectShift != 0 ? info->indirectShift : 17);
        !r)
        return r;
    if (!bonus.empty())
        if (auto r = os.setBonus(object, bonus); !r) return r;
    return {};
}

Result<void> writeEmptyMicro(write::ObjectWriter& os, uint64_t object, uint32_t blockSize, uint64_t normFlags) {
    // S11 §3.2.1: block type, salt, normalisation flags; everything else 0.
    std::vector<uint8_t> block(blockSize, 0);
    codec::store64(block.data(), kBlockTypeMicro, os.order());
    codec::store64(block.data() + 8, newSalt(), os.order());
    codec::store64(block.data() + 16, normFlags, os.order());
    return os.write(object, 0, block);
}

// ---------------------------------------------------------------------------
// A micro ZAP block in memory (S11 §3.2)

struct MicroEntry {
    uint32_t slot = 0;
    std::string name;
    uint64_t hash = 0;   // 28-bit truncated hash (S11 §5.1.5)
    uint32_t cd = 0;
    uint64_t value = 0;
};

class MicroZap {
public:
    static Result<MicroZap> load(std::vector<uint8_t> bytes, ByteOrder order) {
        MicroZap z;
        z.m_bytes = std::move(bytes);
        z.m_order = order;
        const uint8_t* p = z.m_bytes.data();
        const uint32_t B = uint32_t(z.m_bytes.size());
        if (B % kMicroBlockStep != 0) return corrupt("micro ZAP block size");
        if (B > ZapWriter::kMaxMicroBlock)
            return makeError(UZFS_ENOTSUP, "ZAP: micro ZAP above 128 KiB (large_microzap) cannot be written");
        z.m_salt = codec::load64(p + 8, order);
        z.m_normFlags = codec::load64(p + 16, order);
        if (z.m_salt == 0) return corrupt("zero salt");
        if (!validNormFlags(z.m_normFlags)) return corrupt("invalid normalisation flags");
        for (uint32_t i = 1; i < B / kMicroSlotSize; ++i) {
            const uint8_t* slot = p + kMicroSlotSize * i;
            if (slot[kMicroNameOffset] == 0) continue;
            const char* name = reinterpret_cast<const char*>(slot + kMicroNameOffset);
            const size_t len = strnlen(name, kMicroNameField);
            if (len == kMicroNameField) return corrupt("micro ZAP name without NUL");
            MicroEntry e;
            e.slot = i;
            e.name.assign(name, len);
            e.cd = codec::load32(slot + kMicroEntryCd, order);
            e.value = codec::load64(slot + kMicroEntryValue, order);
            auto h = z.hash(e.name);
            if (!h) return h.error();
            e.hash = *h;
            z.m_entries.push_back(std::move(e));
        }
        return z;
    }

    uint64_t salt() const { return m_salt; }
    uint64_t normFlags() const { return m_normFlags; }
    const std::vector<MicroEntry>& entries() const { return m_entries; }
    const std::vector<uint8_t>& bytes() const { return m_bytes; }
    uint32_t slots() const { return uint32_t(m_bytes.size() / kMicroSlotSize); }

    Result<uint64_t> hash(std::string_view name) const {
        auto h = zapHashChecked(name, m_salt, m_normFlags);   // S11 §5.1.2
        if (!h) return h.error();
        return zapTruncateHash(*h, 28);
    }

    // The entry with exactly this stored name.
    const MicroEntry* find(std::string_view name) const {
        for (const MicroEntry& e : m_entries)
            if (e.name == name) return &e;
        return nullptr;
    }

    // First free slot, or 0 if none.
    uint32_t freeSlot() const {
        for (uint32_t i = 1; i < slots(); ++i)
            if (m_bytes[kMicroSlotSize * i + kMicroNameOffset] == 0) return i;
        return 0;
    }

    // Adds 512 bytes (8 slots) at the end of the block (S11 §3.2).
    void grow() { m_bytes.resize(m_bytes.size() + kMicroBlockStep, 0); }

    void setValue(uint32_t slot, uint64_t value) {
        codec::store64(m_bytes.data() + kMicroSlotSize * slot + kMicroEntryValue, value, m_order);
    }

    // S11 §3.2.2: value, cd, zero reserved field, name with NUL padding.
    void writeSlot(uint32_t slot, std::string_view name, uint64_t value, uint32_t cd) {
        uint8_t* s = m_bytes.data() + kMicroSlotSize * slot;
        std::memset(s, 0, kMicroSlotSize);
        codec::store64(s + kMicroEntryValue, value, m_order);
        codec::store32(s + kMicroEntryCd, cd, m_order);
        std::memcpy(s + kMicroNameOffset, name.data(), name.size());
    }

    // Writers zero the whole slot of a removed entry (S11 §3.2.2).
    void clearSlot(uint32_t slot) { std::memset(m_bytes.data() + kMicroSlotSize * slot, 0, kMicroSlotSize); }

private:
    std::vector<uint8_t> m_bytes;
    ByteOrder m_order = ByteOrder::Little;
    uint64_t m_salt = 0, m_normFlags = 0;
    std::vector<MicroEntry> m_entries;
};

enum class Form { Micro, Fat };

// The form named by block 0's first word (S11 §2.3).  Blocks of the other
// byte order cannot be told apart through ObjectWriter, which reads data in
// the object set's order, so they are refused rather than misread.
Result<Form> formOf(std::span<const uint8_t> block0, ByteOrder order) {
    const uint64_t type = codec::load64(block0.data(), order);
    if (type == kBlockTypeMicro) return Form::Micro;
    if (type == kBlockTypeHeader) return Form::Fat;
    const uint64_t swapped = codec::load64(block0.data(), codec::otherByteOrder(order));
    if (swapped == kBlockTypeMicro || swapped == kBlockTypeHeader)
        return makeError(UZFS_ENOTSUP, "ZAP: blocks in the other byte order cannot be modified");
    return corrupt("block 0 is neither a micro ZAP nor a fat ZAP header");
}

struct Loaded {
    Form form;
    uint32_t blockSize;
    std::vector<uint8_t> block0;
};

Result<Loaded> loadBlock0(write::ObjectWriter& os, uint64_t object) {
    auto info = os.info(object);
    if (!info) return info.error();
    if (!info->allocated()) return makeError(UZFS_ENOENT, "ZAP: object is free");
    if (info->dataBlockSize < kMicroBlockStep) return corrupt("block size below 512");
    Loaded l;
    l.blockSize = info->dataBlockSize;
    l.block0.resize(l.blockSize);
    if (auto r = os.read(object, 0, l.block0); !r) return r.error();
    auto form = formOf(l.block0, os.order());
    if (!form) return form.error();
    l.form = *form;
    return l;
}

// S11 §5.7.1: the micro ZAP's entries, with their cds, in a new fat ZAP of
// 16384-byte blocks; then `name` is added.  Built in memory first, so a
// failure leaves the micro ZAP untouched.
Result<void> convertAndPut(write::ObjectWriter& os, uint64_t object, const MicroZap& micro, const std::string& name,
                           uint8_t intSize, std::span<const uint64_t> values) {
    FatEditor fat = FatEditor::createEmpty(os, object, kConvertedBlockSize, micro.salt(), micro.normFlags(), 0);
    for (const MicroEntry& e : micro.entries()) {
        const uint64_t v[] = {e.value};
        if (auto r = fat.putWithCd(e.name, e.cd, 8, v); !r) return r;
    }
    if (auto r = fat.put(name, intSize, values); !r) return r;
    if (auto r = setSingleBlockSize(os, object, kConvertedBlockSize); !r) return r;
    return fat.flush();
}

} // namespace

// ---------------------------------------------------------------------------
// Creation

Result<uint64_t> ZapWriter::create(write::ObjectWriter& os, uint8_t type, uint64_t normFlags) {
    if (!isZapType(type)) return makeError(UZFS_EINVAL, "ZAP: object type is not a ZAP type");
    if (!validNormFlags(normFlags)) return makeError(UZFS_EINVAL, "ZAP: invalid normalisation flags");
    // S18: new ZAPs are micro ZAPs of 512 bytes, without bonus buffer (S10).
    auto object = os.createObject(type, kNewMicroBlock, 0, 0);
    if (!object) return object.error();
    if (auto r = writeEmptyMicro(os, *object, kNewMicroBlock, normFlags); !r) return r.error();
    return *object;
}

Result<void> ZapWriter::createAt(write::ObjectWriter& os, uint64_t object, uint8_t type, uint64_t normFlags) {
    if (!isZapType(type)) return makeError(UZFS_EINVAL, "ZAP: object type is not a ZAP type");
    if (!validNormFlags(normFlags)) return makeError(UZFS_EINVAL, "ZAP: invalid normalisation flags");
    auto info = os.info(object);
    if (!info) return info.error();
    if (info->type != type) return makeError(UZFS_EINVAL, "ZAP: object has a different type");
    if (info->maxBlockId != 0) return makeError(UZFS_EINVAL, "ZAP: object already has several blocks");
    // Keep the creator's block size when a micro ZAP may use it (S11 §3.2).
    uint32_t blockSize = info->dataBlockSize;
    if (blockSize % kMicroBlockStep != 0 || blockSize == 0 || blockSize > kMaxMicroBlock) {
        blockSize = kNewMicroBlock;
        if (auto r = setSingleBlockSize(os, object, blockSize); !r) return r;
    }
    return writeEmptyMicro(os, object, blockSize, normFlags);
}

// ---------------------------------------------------------------------------
// Entries

Result<void> ZapWriter::setUint64(const std::string& name, uint64_t value) {
    const uint64_t v[] = {value};
    return put(name, 8, v);
}

Result<void> ZapWriter::setArray(const std::string& name, uint8_t intSize, std::span<const uint64_t> values) {
    return put(name, intSize, values);
}

Result<void> ZapWriter::setString(const std::string& name, const std::string& value) {
    // Integer size 1, the characters followed by one NUL.
    if (value.find('\0') != std::string::npos) return makeError(UZFS_EINVAL, "ZAP: string value contains NUL");
    std::vector<uint64_t> chars(value.begin(), value.end());
    for (uint64_t& c : chars) c &= 0xFF;
    chars.push_back(0);
    return put(name, 1, chars);
}

Result<void> ZapWriter::put(const std::string& name, uint8_t intSize, std::span<const uint64_t> values) {
    if (auto r = checkName(name); !r) return r;
    if (auto r = checkValue(intSize, values); !r) return r;
    auto loaded = loadBlock0(m_os, m_object);
    if (!loaded) return loaded.error();

    if (loaded->form == Form::Fat) {
        auto fat = FatEditor::open(m_os, m_object, loaded->blockSize);
        if (!fat) return fat.error();
        if (auto r = fat->put(name, intSize, values); !r) return r;
        return fat->flush();
    }

    auto micro = MicroZap::load(std::move(loaded->block0), m_os.order());
    if (!micro) return micro.error();
    // S11 §5.7 rules 1 and 2: one 8-byte integer and a name of 1 - 49 bytes.
    const bool fitsMicro = intSize == 8 && values.size() == 1 && name.size() <= kMicroMaxNameLen;
    if (fitsMicro) {
        if (const MicroEntry* e = micro->find(name)) {
            micro->setValue(e->slot, values[0]);
            return m_os.write(m_object, 0, micro->bytes());
        }
        auto H = micro->hash(name);
        if (!H) return H.error();
        std::vector<uint32_t> used;
        for (const MicroEntry& e : micro->entries())
            if (e.hash == *H) used.push_back(e.cd);
        // S11 §5.7 writer rule: convert before a hash gets too many entries.
        if ((used.size() + 1) * 4 < kConvertedLeafChunks) {
            std::sort(used.begin(), used.end());
            uint32_t cd = 0;   // S11 §5.3: lowest unused cd for this hash
            for (uint32_t u : used)
                if (u == cd) ++cd;
            uint32_t slot = micro->freeSlot();
            // Rule 4: grow 512 bytes at a time up to 128 KiB (S11 §3.2, §5.7).
            if (slot == 0 && micro->bytes().size() + kMicroBlockStep <= kMaxMicroBlock) {
                slot = micro->slots();
                micro->grow();
                if (auto r = setSingleBlockSize(m_os, m_object, uint32_t(micro->bytes().size())); !r) return r;
            }
            if (slot != 0) {
                micro->writeSlot(slot, name, values[0], cd);
                return m_os.write(m_object, 0, micro->bytes());
            }
        }
    }
    return convertAndPut(m_os, m_object, *micro, name, intSize, values);
}

Result<void> ZapWriter::remove(const std::string& name) {
    if (name.find('\0') != std::string::npos) return makeError(UZFS_EINVAL, "ZAP names cannot contain NUL");
    if (name.empty() || name.size() + 1 > kMaxNameBytes) return makeError(UZFS_ENOENT, "ZAP: no such name");
    auto loaded = loadBlock0(m_os, m_object);
    if (!loaded) return loaded.error();
    if (loaded->form == Form::Fat) {
        auto fat = FatEditor::open(m_os, m_object, loaded->blockSize);
        if (!fat) return fat.error();
        if (auto r = fat->erase(name); !r) return r;
        return fat->flush();
    }
    auto micro = MicroZap::load(std::move(loaded->block0), m_os.order());
    if (!micro) return micro.error();
    const MicroEntry* e = micro->find(name);
    if (!e) return makeError(UZFS_ENOENT, "ZAP: no such name");
    // The block keeps its size; a fat ZAP never becomes micro (S11 §5.7).
    micro->clearSlot(e->slot);
    return m_os.write(m_object, 0, micro->bytes());
}

} // namespace userzfs::zap
