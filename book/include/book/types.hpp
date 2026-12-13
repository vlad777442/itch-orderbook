#pragma once
// Types shared by the optimized book and the std::map baseline, so the two can be driven
// in lockstep and compared field for field.

#include <cstdint>
#include <vector>

#include "itch/messages.hpp"

namespace book {

using itch::Price4;
using OrderRef = std::uint64_t;
using Locate = std::uint16_t;

inline constexpr std::size_t kMaxLocates = 65536;  // stock locate is a uint16

enum class Side : std::uint8_t { kBuy = 0, kSell = 1 };

[[nodiscard]] inline Side side_from_itch(char c) noexcept { return c == 'S' ? Side::kSell : Side::kBuy; }

// Result of one book operation. Anything but kOk leaves the book unchanged.
enum class Status : std::uint8_t {
  kOk,
  kDuplicateRef,   // add / replace: the new ref is already live
  kUnknownRef,     // execute / cancel / delete / replace: the ref is not live
  kTooManyShares,  // execute / cancel: more shares than the order has left
  kBadShares,      // add / replace with 0 shares
  kFull,           // optimized book only: order slab exhausted
  kCount,
};

[[nodiscard]] inline const char* to_string(Status s) noexcept {
  switch (s) {
    case Status::kOk: return "ok";
    case Status::kDuplicateRef: return "duplicate_ref";
    case Status::kUnknownRef: return "unknown_ref";
    case Status::kTooManyShares: return "too_many_shares";
    case Status::kBadShares: return "bad_shares";
    case Status::kFull: return "full";
    case Status::kCount: break;
  }
  return "?";
}

// Best level on one side. orders == 0 means the side is empty.
struct Quote {
  Price4 price = 0;
  std::uint64_t shares = 0;
  std::uint32_t orders = 0;
  bool operator==(const Quote&) const = default;
};

// Share flows per symbol, for the conservation invariant:
//   added - executed - cancelled - removed == shares resting in the book
// `removed` is what was still open when an order left by delete or by the old half of a
// replace. The new half of a replace counts as added.
struct Flows {
  std::uint64_t added = 0;
  std::uint64_t executed = 0;
  std::uint64_t cancelled = 0;
  std::uint64_t removed = 0;
  [[nodiscard]] std::uint64_t open() const noexcept { return added - executed - cancelled - removed; }
  bool operator==(const Flows&) const = default;
};

// Full-depth copy of one symbol's book, best level first, orders in time priority.
// Allocates, so it is for tests, verification and hashing, not the hot path.
struct OrderSnap {
  OrderRef ref;
  std::uint32_t shares;
  bool operator==(const OrderSnap&) const = default;
};
struct LevelSnap {
  Price4 price;
  std::uint64_t shares;
  std::vector<OrderSnap> orders;
  bool operator==(const LevelSnap&) const = default;
};
struct BookSnap {
  std::vector<LevelSnap> bids;  // highest price first
  std::vector<LevelSnap> asks;  // lowest price first
  bool operator==(const BookSnap&) const = default;
};

}  // namespace book
