#pragma once
// Big-endian loads from unaligned wire bytes. memcpy + bswap: checked with
// Apple clang 17 -O3 on arm64, the 16/32/64-bit loads compile to one ldr + rev;
// the 48-bit timestamp is two loads (16 + 32 bit).
#include <cstdint>
#include <cstring>

namespace lob::itch {

inline uint16_t load_be16(const uint8_t* p) noexcept {
  uint16_t v;
  std::memcpy(&v, p, sizeof v);
  return __builtin_bswap16(v);
}
inline uint32_t load_be32(const uint8_t* p) noexcept {
  uint32_t v;
  std::memcpy(&v, p, sizeof v);
  return __builtin_bswap32(v);
}
inline uint64_t load_be64(const uint8_t* p) noexcept {
  uint64_t v;
  std::memcpy(&v, p, sizeof v);
  return __builtin_bswap64(v);
}
// ITCH timestamps are 6-byte big-endian nanoseconds since midnight.
inline uint64_t load_be48(const uint8_t* p) noexcept {
  return (uint64_t{load_be16(p)} << 32) | uint64_t{load_be32(p + 2)};
}

}  // namespace lob::itch
