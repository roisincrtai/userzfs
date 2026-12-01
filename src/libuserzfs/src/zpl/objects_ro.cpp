// objects_ro.cpp — a read-only ObjectWriter over a dmu::ObjectSet, so that
// the zpl code reads snapshots and read-only imports through the same
// interface as writable heads.
#include "zpl.h"

#include <map>

namespace userzfs::zpl {
namespace {

class ReadOnlyObjects final : public write::ObjectWriter {
public:
    explicit ReadOnlyObjects(dmu::ObjectSet& os) : m_os(os) {}

    Result<uint64_t> createObject(uint8_t, uint32_t, uint8_t, uint16_t, uint8_t) override { return rofs(); }
    Result<void> createObjectAt(uint64_t, uint8_t, uint32_t, uint8_t, uint16_t, uint8_t) override { return rofs(); }
    Result<void> destroyObject(uint64_t) override { return rofs(); }
    Result<void> write(uint64_t, uint64_t, std::span<const uint8_t>) override { return rofs(); }
    Result<void> freeRange(uint64_t, uint64_t, uint64_t) override { return rofs(); }
    Result<void> setBonus(uint64_t, std::span<const uint8_t>) override { return rofs(); }

    Result<void> read(uint64_t object, uint64_t offset, std::span<uint8_t> out) override {
        auto d = dnode(object);
        if (!d) return d.error();
        return (*d)->read(offset, out);
    }
    Result<std::vector<uint8_t>> bonus(uint64_t object) override {
        auto d = dnode(object);
        if (!d) return d.error();
        return (*d)->info().bonus;
    }
    Result<dmu::DnodeInfo> info(uint64_t object) override {
        auto d = dnode(object);
        if (!d) return d.error();
        return (*d)->info();
    }
    Result<std::vector<uint8_t>> spill(uint64_t object) override {
        auto d = dnode(object);
        if (!d) return d.error();
        const auto& info = (*d)->info();
        if (!info.spill || info.spill->isHole()) return std::vector<uint8_t>{};
        auto b = m_os.reader().read(*info.spill);
        if (!b) return b.error();
        return std::vector<uint8_t>(b->data(), b->data() + b->size());
    }
    ByteOrder order() const override { return m_os.order(); }

private:
    static Error rofs() { return makeError(UZFS_EROFS, "read-only object set"); }
    Result<dmu::Dnode*> dnode(uint64_t object) {
        auto it = m_cache.find(object);
        if (it != m_cache.end()) return &it->second;
        auto d = m_os.dnode(object);
        if (!d) return d.error();
        if (m_cache.size() >= 256) m_cache.clear();
        return &m_cache.emplace(object, std::move(*d)).first->second;
    }
    dmu::ObjectSet& m_os;
    std::map<uint64_t, dmu::Dnode> m_cache;
};

} // namespace

std::unique_ptr<write::ObjectWriter> readOnlyObjects(dmu::ObjectSet& os) { return std::make_unique<ReadOnlyObjects>(os); }

} // namespace userzfs::zpl
