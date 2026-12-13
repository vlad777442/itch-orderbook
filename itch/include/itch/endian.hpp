#pragma once
// Big-endian field loads for ITCH / MoldUDP64 wire data.
//
// Every load is an explicit memcpy of the exact byte count followed by a byte swap.
// memcpy into a local compiles to a single unaligned mov on x86-64, and it is the only
// well-defined way to read an unaligned integer (no reinterpret_cast of packed structs).

#include <bit>
#include <cstdint>
#include <cstring>

namespace itch {

static_assert(std::endian::native == std::endian::little,
              "big-endian loads below assume a little-endian host");

[[nodiscard]] inline std::uint8_t load_u8(const std::uint8_t* p) noexcept { return *p; }

[[nodiscard]] inline std::uint16_t load_be16(const std::uint8_t* p) noexcept {
  std::uint16_t v;
  std::memcpy(&v, p, sizeof v);
  return __builtin_bswap16(v);
}

[[nodiscard]] inline std::uint32_t load_be32(const std::uint8_t* p) noexcept {
  std::uint32_t v;
  std::memcpy(&v, p, sizeof v);
  return __builtin_bswap32(v);
}

[[nodiscard]] inline std::uint64_t load_be64(const std::uint8_t* p) noexcept {
  std::uint64_t v;
  std::memcpy(&v, p, sizeof v);
  return __builtin_bswap64(v);
}

// 6-byte big-endian integer (ITCH timestamps). Copies exactly 6 bytes into the top of a
// zeroed 8-byte word so we never read past the field, then swaps the whole word.
[[nodiscard]] inline std::uint64_t load_be48(const std::uint8_t* p) noexcept {
  std::uint64_t v = 0;
  std::memcpy(reinterpret_cast<unsigned char*>(&v) + 2, p, 6);
  return __builtin_bswap64(v);
}

}  // namespace itch
