#pragma once
// Reference order book: std::map of price levels, std::list FIFO per level, and
// std::unordered_map from ref to order. It is kept small and obvious so the property test
// can trust it. Tests and offline verification only; it allocates on every operation.
//
// It has the same operations, statuses and queries as book::OrderBooks, so the two can be
// driven in lockstep. kFull is never returned (no capacity limit).

#include <cstdint>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "book/types.hpp"

namespace book::baseline {

class OrderBooks {
 public:
  void on_directory(Locate loc, std::string_view stock) { symbols_[loc].stock = std::string(stock); }

  Status add(OrderRef ref, Locate loc, Side side, std::uint32_t shares, Price4 price) {
    if (shares == 0) return Status::kBadShares;
    if (orders_.count(ref)) return Status::kDuplicateRef;
    Symbol& s = symbols_[loc];
    Order o{loc, side, price, shares, {}};
    o.pos = enqueue(s, side, price, ref);
    orders_.emplace(ref, o);
    s.flows.added += shares;
    return Status::kOk;
  }

  Status execute(OrderRef ref, std::uint32_t shares) { return reduce(ref, shares, true); }
  Status cancel(OrderRef ref, std::uint32_t shares) { return reduce(ref, shares, false); }

  Status remove(OrderRef ref) {
    auto it = orders_.find(ref);
    if (it == orders_.end()) return Status::kUnknownRef;
    Symbol& s = symbols_[it->second.locate];
    s.flows.removed += it->second.shares;
    erase(it);
    return Status::kOk;
  }

  Status replace(OrderRef old_ref, OrderRef new_ref, std::uint32_t shares, Price4 price) {
    auto it = orders_.find(old_ref);
    if (it == orders_.end()) return Status::kUnknownRef;
    if (shares == 0) return Status::kBadShares;
    if (new_ref != old_ref && orders_.count(new_ref)) return Status::kDuplicateRef;
    const Locate loc = it->second.locate;
    const Side side = it->second.side;
    symbols_[loc].flows.removed += it->second.shares;
    erase(it);
    return add(new_ref, loc, side, shares, price);
  }

  [[nodiscard]] Quote best(Locate loc, Side side) const {
    auto sit = symbols_.find(loc);
    if (sit == symbols_.end()) return {};
    const Symbol& s = sit->second;
    if (side == Side::kBuy) {
      if (s.bids.empty()) return {};
      return quote(*s.bids.begin());
    }
    if (s.asks.empty()) return {};
    return quote(*s.asks.begin());
  }

  [[nodiscard]] std::size_t live_orders() const { return orders_.size(); }

  [[nodiscard]] Flows flows(Locate loc) const {
    auto it = symbols_.find(loc);
    return it == symbols_.end() ? Flows{} : it->second.flows;
  }

  [[nodiscard]] std::uint64_t open_shares(Locate loc) const {
    std::uint64_t total = 0;
    for (const auto& [ref, o] : orders_) {
      if (o.locate == loc) total += o.shares;
    }
    return total;
  }

  [[nodiscard]] BookSnap snapshot(Locate loc) const {
    BookSnap snap;
    auto sit = symbols_.find(loc);
    if (sit == symbols_.end()) return snap;
    for (const auto& lvl : sit->second.bids) snap.bids.push_back(level_snap(lvl.first, lvl.second));
    for (const auto& lvl : sit->second.asks) snap.asks.push_back(level_snap(lvl.first, lvl.second));
    return snap;
  }

 private:
  using Queue = std::list<OrderRef>;

  struct Order {
    Locate locate;
    Side side;
    Price4 price;
    std::uint32_t shares;
    Queue::iterator pos;
  };

  struct Symbol {
    std::map<Price4, Queue, std::greater<>> bids;  // best (highest) first
    std::map<Price4, Queue, std::less<>> asks;     // best (lowest) first
    Flows flows;
    std::string stock;
  };

  Queue::iterator enqueue(Symbol& s, Side side, Price4 price, OrderRef ref) {
    Queue& q = side == Side::kBuy ? s.bids[price] : s.asks[price];
    q.push_back(ref);
    return std::prev(q.end());
  }

  void erase(std::unordered_map<OrderRef, Order>::iterator it) {
    const Order& o = it->second;
    Symbol& s = symbols_[o.locate];
    if (o.side == Side::kBuy) {
      auto lvl = s.bids.find(o.price);
      lvl->second.erase(o.pos);
      if (lvl->second.empty()) s.bids.erase(lvl);
    } else {
      auto lvl = s.asks.find(o.price);
      lvl->second.erase(o.pos);
      if (lvl->second.empty()) s.asks.erase(lvl);
    }
    orders_.erase(it);
  }

  Status reduce(OrderRef ref, std::uint32_t n, bool exec) {
    auto it = orders_.find(ref);
    if (it == orders_.end()) return Status::kUnknownRef;
    Order& o = it->second;
    if (n > o.shares) return Status::kTooManyShares;
    Symbol& s = symbols_[o.locate];
    (exec ? s.flows.executed : s.flows.cancelled) += n;
    o.shares -= n;
    if (o.shares == 0) erase(it);
    return Status::kOk;
  }

  [[nodiscard]] Quote quote(const std::pair<const Price4, Queue>& lvl) const {
    Quote q{lvl.first, 0, 0};
    for (OrderRef r : lvl.second) {
      q.shares += orders_.at(r).shares;
      ++q.orders;
    }
    return q;
  }

  [[nodiscard]] LevelSnap level_snap(Price4 price, const Queue& q) const {
    LevelSnap ls{price, 0, {}};
    for (OrderRef r : q) {
      const std::uint32_t sh = orders_.at(r).shares;
      ls.orders.push_back({r, sh});
      ls.shares += sh;
    }
    return ls;
  }

  std::unordered_map<OrderRef, Order> orders_;
  std::map<Locate, Symbol> symbols_;
};

}  // namespace book::baseline
