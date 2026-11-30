// byteorder.h — explicit-endianness loads and stores on byte buffers.
#pragma once

#include <bit>
#include <cstdint>
#include <cstring>

namespace userzfs::codec {

enum class ByteOrder : uint8_t { Little, Big };

constexpr ByteOrder hostByteOrder() {
    return std::endian::native == std::endian::little ? ByteOrder::Little : ByteOrder::Big;
}

constexpr ByteOrder otherByteOrder(ByteOrder o) {
    return o == ByteOrder::Little ? ByteOrder::Big : ByteOrder::Little;
}

constexpr uint16_t bswap16(uint16_t v) { return static_cast<uint16_t>((v >> 8) | (v << 8)); }
constexpr uint32_t bswap32(uint32_t v) {
    return (v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) | (v << 24);
}
constexpr uint64_t bswap64(uint64_t v) {
    return (uint64_t(bswap32(uint32_t(v))) << 32) | bswap32(uint32_t(v >> 32));
}

template <class T>
inline T loadRaw(const void* p) {
    T v;
    std::memcpy(&v, p, sizeof(T));
    return v;
}

template <class T>
inline void storeRaw(void* p, T v) {
    std::memcpy(p, &v, sizeof(T));
}

inline uint16_t load16(const void* p, ByteOrder o) {
    uint16_t v = loadRaw<uint16_t>(p);
    return o == hostByteOrder() ? v : bswap16(v);
}
inline uint32_t load32(const void* p, ByteOrder o) {
    uint32_t v = loadRaw<uint32_t>(p);
    return o == hostByteOrder() ? v : bswap32(v);
}
inline uint64_t load64(const void* p, ByteOrder o) {
    uint64_t v = loadRaw<uint64_t>(p);
    return o == hostByteOrder() ? v : bswap64(v);
}
inline void store16(void* p, uint16_t v, ByteOrder o) { storeRaw(p, o == hostByteOrder() ? v : bswap16(v)); }
inline void store32(void* p, uint32_t v, ByteOrder o) { storeRaw(p, o == hostByteOrder() ? v : bswap32(v)); }
inline void store64(void* p, uint64_t v, ByteOrder o) { storeRaw(p, o == hostByteOrder() ? v : bswap64(v)); }

inline uint32_t loadBE32(const void* p) { return load32(p, ByteOrder::Big); }
inline uint64_t loadBE64(const void* p) { return load64(p, ByteOrder::Big); }
inline void storeBE32(void* p, uint32_t v) { store32(p, v, ByteOrder::Big); }
inline void storeBE64(void* p, uint64_t v) { store64(p, v, ByteOrder::Big); }

} // namespace userzfs::codec
