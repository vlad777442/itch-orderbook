#include <gtest/gtest.h>

#include <cstdint>
#include <memory>

#include "itch/endian.hpp"

namespace {

TEST(Endian, LoadsAreBigEndian) {
  const std::uint8_t b[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
  EXPECT_EQ(itch::load_u8(b), 0x01u);
  EXPECT_EQ(itch::load_be16(b), 0x0102u);
  EXPECT_EQ(itch::load_be32(b), 0x01020304u);
  EXPECT_EQ(itch::load_be48(b), 0x010203040506ull);
  EXPECT_EQ(itch::load_be64(b), 0x0102030405060708ull);
}

TEST(Endian, UnalignedLoads) {
  const std::uint8_t b[] = {0xFF, 0xDE, 0xAD, 0xBE, 0xEF, 0xCA, 0xFE, 0xBA, 0xBE, 0x00};
  EXPECT_EQ(itch::load_be16(b + 1), 0xDEADu);
  EXPECT_EQ(itch::load_be32(b + 1), 0xDEADBEEFu);
  EXPECT_EQ(itch::load_be64(b + 1), 0xDEADBEEFCAFEBABEull);
}

TEST(Endian, Load48MaxAndExactExtent) {
  // Heap buffer of exactly 6 bytes: ASan flags any read past the field.
  auto b = std::make_unique<std::uint8_t[]>(6);
  for (int i = 0; i < 6; ++i) b[i] = 0xFF;
  EXPECT_EQ(itch::load_be48(b.get()), 0xFFFFFFFFFFFFull);

  // A realistic timestamp: 15:59:59.999999999 after midnight.
  const std::uint64_t ns = ((15ull * 3600 + 59 * 60 + 59) * 1'000'000'000ull) + 999'999'999ull;
  for (int i = 0; i < 6; ++i) b[i] = static_cast<std::uint8_t>(ns >> (8 * (5 - i)));
  EXPECT_EQ(itch::load_be48(b.get()), ns);
}

}  // namespace
