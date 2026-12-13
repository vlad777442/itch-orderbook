#pragma once
// Seeded synthetic order-flow workload for book benchmarks.
//
// The operation mix follows the Jan 30 2020 day: adds 44.7%, deletes 43.2%, replaces 8.8%,
// executions 2.0%, partial cancels 1.2%. Prices cluster near each symbol's inside with a
// geometric tail, refs increase like ITCH refs, and deletes favour recent orders, as
// quote-and-cancel flow does. The live-order count hovers around a target, which sets how
// much of the slab and hash map the benchmark touches.

#include <algorithm>
#include <cstdint>
#include <random>
#include <vector>

#include "book/types.hpp"

namespace bench {

struct Op {
  enum Kind : std::uint8_t { kAdd, kDelete, kReplace, kExecute, kCancel } kind;
  book::Side side;
  book::Locate loc;
  std::uint32_t shares;
  book::Price4 price;
  book::OrderRef ref;
  book::OrderRef new_ref;
};

inline std::vector<Op> make_workload(std::size_t n_ops, std::size_t target_live, std::size_t n_symbols,
                                     std::uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::geometric_distribution<int> depth(0.15);  // ticks away from the inside
  struct Live {
    book::OrderRef ref;
    book::Locate loc;
    book::Side side;
    std::uint32_t shares;
  };
  std::vector<Live> live;
  live.reserve(target_live * 2);
  std::vector<Op> ops;
  ops.reserve(n_ops);
  book::OrderRef next_ref = 1;

  auto price_for = [&](book::Locate loc, book::Side side) {
    const book::Price4 mid = 50'0000 + static_cast<book::Price4>(loc) * 1'0000;
    const auto off = static_cast<book::Price4>(1 + depth(rng)) * 100;
    return side == book::Side::kBuy ? mid - off : mid + off;
  };
  // Index of an order to act on: half the time one of the ~1000 most recent, else any.
  auto pick = [&]() -> std::size_t {
    const std::size_t n = live.size();
    if (rng() % 2 == 0) return n - 1 - static_cast<std::size_t>(rng() % std::min<std::size_t>(n, 1000));
    return static_cast<std::size_t>(rng() % n);
  };
  auto drop = [&](std::size_t i) {
    live[i] = live.back();
    live.pop_back();
  };

  // Warm-up adds to reach the target, then the mixed flow.
  while (live.size() < target_live) {
    const auto loc = static_cast<book::Locate>(rng() % n_symbols);
    const book::Side side = rng() % 2 ? book::Side::kBuy : book::Side::kSell;
    const auto shares = static_cast<std::uint32_t>(100 * (1 + rng() % 10));
    ops.push_back({Op::kAdd, side, loc, shares, price_for(loc, side), next_ref, 0});
    live.push_back({next_ref++, loc, side, shares});
  }
  while (ops.size() < n_ops) {
    unsigned r = static_cast<unsigned>(rng() % 1000);
    // Steer the live count back toward the target.
    if (live.size() > target_live + target_live / 10) r = 500;
    if (live.size() < target_live - target_live / 10 || live.empty()) r = 0;
    if (r < 447) {
      const auto loc = static_cast<book::Locate>(rng() % n_symbols);
      const book::Side side = rng() % 2 ? book::Side::kBuy : book::Side::kSell;
      const auto shares = static_cast<std::uint32_t>(100 * (1 + rng() % 10));
      ops.push_back({Op::kAdd, side, loc, shares, price_for(loc, side), next_ref, 0});
      live.push_back({next_ref++, loc, side, shares});
    } else if (r < 879) {
      const std::size_t i = pick();
      ops.push_back({Op::kDelete, live[i].side, live[i].loc, 0, 0, live[i].ref, 0});
      drop(i);
    } else if (r < 967) {
      const std::size_t i = pick();
      Live& o = live[i];
      const auto shares = static_cast<std::uint32_t>(100 * (1 + rng() % 10));
      ops.push_back({Op::kReplace, o.side, o.loc, shares, price_for(o.loc, o.side), o.ref, next_ref});
      o.ref = next_ref++;
      o.shares = shares;
    } else {
      const std::size_t i = pick();
      Live& o = live[i];
      const auto n = static_cast<std::uint32_t>(1 + rng() % o.shares);
      ops.push_back({r < 988 ? Op::kExecute : Op::kCancel, o.side, o.loc, n, 0, o.ref, 0});
      o.shares -= n;
      if (o.shares == 0) drop(i);
    }
  }
  return ops;
}

}  // namespace bench
