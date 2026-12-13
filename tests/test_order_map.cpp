#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <unordered_map>
#include <vector>

#include "book/order_map.hpp"

namespace {

using book::OrderMap;

TEST(OrderMap, InsertFindErase) {
  OrderMap m(8);
  EXPECT_EQ(m.find(42), OrderMap::kNone);
  EXPECT_TRUE(m.insert(42, 7));
  EXPECT_FALSE(m.insert(42, 8));  // duplicate
  EXPECT_EQ(m.find(42), 7u);
  EXPECT_EQ(m.size(), 1u);
  EXPECT_EQ(m.erase(42), 7u);
  EXPECT_EQ(m.erase(42), OrderMap::kNone);
  EXPECT_EQ(m.find(42), OrderMap::kNone);
  EXPECT_EQ(m.size(), 0u);
}

TEST(OrderMap, RejectsInsertAtCapacity) {
  OrderMap m(4);
  for (std::uint64_t k = 1; k <= 4; ++k) EXPECT_TRUE(m.insert(k, static_cast<std::uint32_t>(k)));
  EXPECT_FALSE(m.insert(5, 5));
  EXPECT_EQ(m.erase(2), 2u);
  EXPECT_TRUE(m.insert(5, 5));
}

TEST(OrderMap, KeyZeroIsAValidKey) {
  OrderMap m(4);
  EXPECT_TRUE(m.insert(0, 3));
  EXPECT_EQ(m.find(0), 3u);
  EXPECT_EQ(m.erase(0), 3u);
}

// Heavy churn on a small, nearly full table forces long probe runs, wraparound and
// backward shifts. Compared against std::unordered_map after every step.
TEST(OrderMap, ChurnMatchesUnorderedMap) {
  for (std::uint64_t seed : {1u, 2u, 3u, 99u}) {
    std::mt19937_64 rng(seed);
    constexpr std::size_t kCap = 64;
    OrderMap m(kCap);
    std::unordered_map<std::uint64_t, std::uint32_t> ref;
    std::vector<std::uint64_t> keys;
    for (int step = 0; step < 200'000; ++step) {
      const bool do_insert = keys.empty() || (keys.size() < kCap && rng() % 2 == 0);
      if (do_insert) {
        // Mix sequential refs (like ITCH) and random ones.
        const std::uint64_t k = (rng() % 4 == 0) ? rng() : static_cast<std::uint64_t>(step);
        const auto v = static_cast<std::uint32_t>(rng() % 1'000'000);
        const bool fresh = !ref.count(k);
        ASSERT_EQ(m.insert(k, v), fresh) << "seed " << seed << " step " << step;
        if (fresh) {
          ref[k] = v;
          keys.push_back(k);
        }
      } else {
        const std::size_t i = rng() % keys.size();
        const std::uint64_t k = keys[i];
        ASSERT_EQ(m.erase(k), ref[k]) << "seed " << seed << " step " << step;
        ref.erase(k);
        keys[i] = keys.back();
        keys.pop_back();
      }
      ASSERT_EQ(m.size(), ref.size());
      if (step % 64 == 0) {
        for (auto [k, v] : ref) ASSERT_EQ(m.find(k), v) << "seed " << seed << " step " << step;
        ASSERT_EQ(m.find(rng() | (std::uint64_t{1} << 63)), OrderMap::kNone);
      }
    }
  }
}

}  // namespace
