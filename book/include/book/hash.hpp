#pragma once
// Canonical book hash, for golden-file comparison between the offline replay and the
// network path (Phase 4).
//
// FNV-1a 64 over a full-depth snapshot. For each side, bids then asks, best level first,
// it covers: a side marker, the level count, and for every level its price, total shares,
// order count and each order's (ref, shares) in time priority. Two books hash equal only
// if they agree on every level and on queue order. Built from BookSnap, so any Books
// implementation hashes the same way. It allocates, so it is for checkpoints only.

#include <cstdint>

#include "book/types.hpp"

namespace book {

class Fnv1a64 {
 public:
  void u64(std::uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i) {
      h_ ^= static_cast<std::uint8_t>(v >> (8 * i));
      h_ *= 0x100000001B3ull;
    }
  }
  [[nodiscard]] std::uint64_t value() const noexcept { return h_; }

 private:
  std::uint64_t h_ = 0xCBF29CE484222325ull;
};

[[nodiscard]] inline std::uint64_t book_hash(const BookSnap& s) noexcept {
  Fnv1a64 h;
  auto side = [&h](std::uint64_t marker, const std::vector<LevelSnap>& levels) {
    h.u64(marker);
    h.u64(levels.size());
    for (const LevelSnap& l : levels) {
      h.u64(l.price);
      h.u64(l.shares);
      h.u64(l.orders.size());
      for (const OrderSnap& o : l.orders) {
        h.u64(o.ref);
        h.u64(o.shares);
      }
    }
  };
  side(0xB1D5, s.bids);
  side(0xA5C5, s.asks);
  return h.value();
}

}  // namespace book
