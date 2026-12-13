#pragma once
// Optimized full-depth price-time-priority books for every symbol in the feed.
//
// Layout:
//   - Orders live in a slab preallocated at startup, linked into their level's FIFO with
//     intrusive prev/next indices. Free slots form a singly linked free list.
//   - Order refs map to slab indices through OrderMap (open addressing, no allocation).
//   - Each side is a vector of levels sorted so the best price is at the back. Both sides
//     sort ascending by a key: bid key = price, ask key = ~price. Most activity is near
//     the inside, so inserts and erases there shift few elements.
//   - Per-symbol state is an array indexed by stock locate.
//
// Hot path: no exceptions, no virtual calls, no strings. The only possible allocation is
// a level vector outgrowing its reserve, which is counted in level_growths() so it can
// be measured and tuned. Every failing operation leaves the book unchanged.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "book/order_map.hpp"
#include "book/types.hpp"

namespace book {

struct BookConfig {
  std::size_t max_orders = std::size_t{1} << 23;  // live orders at once, across all symbols
  std::size_t level_reserve = 64;                 // levels reserved per side on first use
};

class OrderBooks {
 public:
  explicit OrderBooks(const BookConfig& cfg = {})
      : map_(cfg.max_orders), books_(kMaxLocates), level_reserve_(cfg.level_reserve) {
    if (cfg.max_orders >= kNil) throw std::invalid_argument("OrderBooks: max_orders too large");
    slab_.resize(cfg.max_orders);
    reset_slab();
  }

  // Empty every book, keeping all reserved memory (level capacity included). Used before
  // loading a snapshot. Cost is O(live orders + locates): each live order is erased from
  // the map and returned to the free list, so the slab and map are not swept.
  void reset() noexcept { reset_range(0, kMaxLocates); }

  // Incremental reset: empties locates starting at `loc`, a level at a time, until about
  // `budget` units are done (an order removed or an empty locate visited). Advances `loc`;
  // the reset is complete when loc == kMaxLocates. Returns the units used.
  std::size_t reset_step(std::size_t& loc, std::size_t budget) noexcept {
    std::size_t used = 0;
    while (loc < books_.size() && used < budget) {
      SymbolBook& b = books_[loc];
      std::vector<Level>* side = !b.bids.empty() ? &b.bids : !b.asks.empty() ? &b.asks : nullptr;
      if (side == nullptr) {
        b.flows = {};
        std::memset(b.stock, ' ', sizeof b.stock);
        ++loc;
        ++used;
        continue;
      }
      const Level& l = side->back();
      for (std::uint32_t i = l.head; i != kNil;) {
        const std::uint32_t nx = slab_[i].next;
        map_.erase(slab_[i].ref);
        release(i);
        i = nx;
      }
      used += l.count + 1;
      side->pop_back();
    }
    if (map_.size() == 0) peak_orders_ = 0;
    return used;
  }

  // reset() for locates [lo, hi), so a large reset can be spread over several calls.
  void reset_range(std::size_t lo, std::size_t hi) noexcept {
    for (std::size_t loc = lo; loc < hi && loc < books_.size(); ++loc) {
      SymbolBook& b = books_[loc];
      for (auto* side : {&b.bids, &b.asks}) {
        for (const Level& l : *side) {
          for (std::uint32_t i = l.head; i != kNil;) {
            const std::uint32_t nx = slab_[i].next;
            map_.erase(slab_[i].ref);
            release(i);
            i = nx;
          }
        }
        side->clear();
      }
      b.flows = {};
      std::memset(b.stock, ' ', sizeof b.stock);
    }
    if (map_.size() == 0) peak_orders_ = 0;
  }

  OrderBooks(const OrderBooks&) = delete;
  OrderBooks& operator=(const OrderBooks&) = delete;

  // Called for each Stock Directory message. Records the symbol and reserves level
  // storage, so that allocation happens before the open rather than on the first add.
  void on_directory(Locate loc, std::string_view stock) {
    SymbolBook& b = books_[loc];
    std::memcpy(b.stock, stock.data(), std::min(stock.size(), sizeof b.stock));
    reserve(b);
  }

  // ------------------------------------------------------------------ operations

  Status add(OrderRef ref, Locate loc, Side side, std::uint32_t shares, Price4 price) noexcept {
    if (shares == 0) [[unlikely]] return Status::kBadShares;
    if (free_head_ == kNil) [[unlikely]] return Status::kFull;
    const std::uint32_t idx = free_head_;
    if (!map_.insert(ref, idx)) [[unlikely]] {
      return map_.find(ref) != OrderMap::kNone ? Status::kDuplicateRef : Status::kFull;
    }
    free_head_ = slab_[idx].next;

    Order& o = slab_[idx];
    o.ref = ref;
    o.shares = shares;
    o.price = price;
    o.locate = loc;
    o.side = side;
    SymbolBook& b = books_[loc];
    link_back(b, idx);
    b.flows.added += shares;
    if (map_.size() > peak_orders_) peak_orders_ = map_.size();
    return Status::kOk;
  }

  // E and C. Removes the order when it reaches 0 shares.
  Status execute(OrderRef ref, std::uint32_t shares) noexcept { return reduce(ref, shares, true); }

  // X: partial cancel. Removes the order when it reaches 0 shares.
  Status cancel(OrderRef ref, std::uint32_t shares) noexcept { return reduce(ref, shares, false); }

  // D
  Status remove(OrderRef ref) noexcept {
    const std::uint32_t idx = map_.erase(ref);
    if (idx == OrderMap::kNone) [[unlikely]] return Status::kUnknownRef;
    Order& o = slab_[idx];
    SymbolBook& b = books_[o.locate];
    b.flows.removed += o.shares;
    unlink(b, idx);
    release(idx);
    return Status::kOk;
  }

  // U: the old order leaves the book; a new order with the same symbol and side joins
  // the back of the queue at the new price, losing time priority.
  Status replace(OrderRef old_ref, OrderRef new_ref, std::uint32_t shares, Price4 price) noexcept {
    const std::uint32_t idx = map_.find(old_ref);
    if (idx == OrderMap::kNone) [[unlikely]] return Status::kUnknownRef;
    if (shares == 0) [[unlikely]] return Status::kBadShares;
    if (new_ref != old_ref && map_.find(new_ref) != OrderMap::kNone) [[unlikely]] return Status::kDuplicateRef;

    // Reuse the slab slot: unlink, rewrite, relink at the tail. The map entry is erased
    // and reinserted, so map size and free list stay unchanged and cannot fail.
    Order& o = slab_[idx];
    SymbolBook& b = books_[o.locate];
    b.flows.removed += o.shares;
    unlink(b, idx);
    map_.erase(old_ref);
    map_.insert(new_ref, idx);
    o.ref = new_ref;
    o.shares = shares;
    o.price = price;
    link_back(b, idx);
    b.flows.added += shares;
    return Status::kOk;
  }

  // ------------------------------------------------------------------ prefetch hints
  // Neither changes state. Stage 1 pulls in the ref's hash slot; stage 2 (after stage 1
  // has landed) looks the ref up and pulls in its slab entry and its queue neighbours'
  // entries, which unlink/relink will write.

  void prefetch_ref(OrderRef ref) const noexcept { map_.prefetch(ref); }

  void prefetch_order(OrderRef ref) const noexcept {
    const std::uint32_t idx = map_.find(ref);
    if (idx == OrderMap::kNone) return;
    const Order& o = slab_[idx];
    __builtin_prefetch(&o, 1, 3);
  }

  // ------------------------------------------------------------------ queries

  [[nodiscard]] Quote best(Locate loc, Side side) const noexcept {
    const std::vector<Level>& lv = levels(books_[loc], side);
    if (lv.empty()) return {};
    const Level& l = lv.back();
    return {price_of(l.key, side), l.shares, l.count};
  }

  [[nodiscard]] std::size_t depth(Locate loc, Side side) const noexcept { return levels(books_[loc], side).size(); }
  [[nodiscard]] std::size_t live_orders() const noexcept { return map_.size(); }
  [[nodiscard]] const Flows& flows(Locate loc) const noexcept { return books_[loc].flows; }
  [[nodiscard]] std::string_view stock(Locate loc) const noexcept { return {books_[loc].stock, sizeof books_[loc].stock}; }
  [[nodiscard]] std::uint64_t level_growths() const noexcept { return level_growths_; }
  [[nodiscard]] std::size_t peak_orders() const noexcept { return peak_orders_; }
  [[nodiscard]] std::size_t max_orders() const noexcept { return slab_.size(); }

  // Shares resting in the book, summed from the levels (compare with flows(loc).open()).
  [[nodiscard]] std::uint64_t open_shares(Locate loc) const noexcept {
    std::uint64_t s = 0;
    for (const Level& l : books_[loc].bids) s += l.shares;
    for (const Level& l : books_[loc].asks) s += l.shares;
    return s;
  }

  // Visit levels best first: f(price, shares, order_count).
  template <class F>
  void for_each_level(Locate loc, Side side, F&& f) const {
    const std::vector<Level>& lv = levels(books_[loc], side);
    for (auto it = lv.rbegin(); it != lv.rend(); ++it) f(price_of(it->key, side), it->shares, it->count);
  }

  // Full depth without allocating: level_fn(price, shares, count) for each level, best
  // first, then order_fn(ref, shares) for each of its orders, oldest first.
  template <class LevelFn, class OrderFn>
  void visit_depth(Locate loc, Side side, LevelFn&& level_fn, OrderFn&& order_fn) const {
    const std::vector<Level>& lv = levels(books_[loc], side);
    for (auto it = lv.rbegin(); it != lv.rend(); ++it) {
      level_fn(price_of(it->key, side), it->shares, it->count);
      for (std::uint32_t i = it->head; i != kNil; i = slab_[i].next) order_fn(slab_[i].ref, slab_[i].shares);
    }
  }
  [[nodiscard]] std::size_t level_count(Locate loc, Side side) const noexcept {
    return levels(books_[loc], side).size();
  }

  [[nodiscard]] BookSnap snapshot(Locate loc) const {
    BookSnap s;
    snap_side(books_[loc], Side::kBuy, s.bids);
    snap_side(books_[loc], Side::kSell, s.asks);
    return s;
  }

 private:
  static constexpr std::uint32_t kNil = UINT32_MAX;

  struct Order {
    OrderRef ref;
    std::uint32_t shares;
    Price4 price;
    std::uint32_t prev;
    std::uint32_t next;  // also the free-list link
    Locate locate;
    Side side;
  };
  static_assert(sizeof(Order) == 32);

  struct Level {
    std::uint32_t key;  // bid: price, ask: ~price; ascending, best at back
    std::uint32_t count;
    std::uint32_t head;  // oldest order (front of the queue)
    std::uint32_t tail;
    std::uint64_t shares;
  };
  static_assert(sizeof(Level) == 24);

  struct SymbolBook {
    std::vector<Level> bids;
    std::vector<Level> asks;
    Flows flows;
    char stock[8] = {' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '};
  };

  [[nodiscard]] static std::uint32_t key_of(Price4 p, Side s) noexcept { return s == Side::kBuy ? p : ~p; }
  [[nodiscard]] static Price4 price_of(std::uint32_t k, Side s) noexcept { return s == Side::kBuy ? k : ~k; }
  [[nodiscard]] static std::vector<Level>& levels(SymbolBook& b, Side s) noexcept {
    return s == Side::kBuy ? b.bids : b.asks;
  }
  [[nodiscard]] static const std::vector<Level>& levels(const SymbolBook& b, Side s) noexcept {
    return s == Side::kBuy ? b.bids : b.asks;
  }

  void reserve(SymbolBook& b) {
    if (b.bids.capacity() < level_reserve_) b.bids.reserve(level_reserve_);
    if (b.asks.capacity() < level_reserve_) b.asks.reserve(level_reserve_);
  }

  // lower_bound by key. Most activity is within a few levels of the inside (the back), so
  // scan the last kScan levels first and binary-search the rest only when needed.
  [[nodiscard]] static std::vector<Level>::iterator find_level(std::vector<Level>& lv, std::uint32_t key) noexcept {
    constexpr std::size_t kScan = 8;
    const std::size_t n = lv.size();
    std::size_t i = n;
    const std::size_t stop = n > kScan ? n - kScan : 0;
    while (i > stop && lv[i - 1].key >= key) --i;
    if (i > stop || stop == 0) return lv.begin() + static_cast<std::ptrdiff_t>(i);
    return std::lower_bound(lv.begin(), lv.begin() + static_cast<std::ptrdiff_t>(stop), key,
                            [](const Level& l, std::uint32_t k) { return l.key < k; });
  }

  // Append order idx (fields already set) to the tail of its level, creating the level.
  void link_back(SymbolBook& b, std::uint32_t idx) noexcept {
    Order& o = slab_[idx];
    std::vector<Level>& lv = levels(b, o.side);
    const std::uint32_t key = key_of(o.price, o.side);
    auto it = find_level(lv, key);
    if (it == lv.end() || it->key != key) {
      if (lv.size() == lv.capacity()) [[unlikely]] ++level_growths_;
      it = lv.insert(it, Level{key, 0, kNil, kNil, 0});
    }
    Level& l = *it;
    o.prev = l.tail;
    o.next = kNil;
    if (l.tail != kNil) {
      slab_[l.tail].next = idx;
    } else {
      l.head = idx;
    }
    l.tail = idx;
    ++l.count;
    l.shares += o.shares;
  }

  // Remove order idx from its level's queue; erase the level if it empties.
  void unlink(SymbolBook& b, std::uint32_t idx) noexcept {
    Order& o = slab_[idx];
    std::vector<Level>& lv = levels(b, o.side);
    auto it = find_level(lv, key_of(o.price, o.side));
    Level& l = *it;  // an order is always on its level
    if (o.prev != kNil) slab_[o.prev].next = o.next; else l.head = o.next;
    if (o.next != kNil) slab_[o.next].prev = o.prev; else l.tail = o.prev;
    l.shares -= o.shares;
    if (--l.count == 0) lv.erase(it);
  }

  void reset_slab() noexcept {
    for (std::uint32_t i = 0; i + 1 < slab_.size(); ++i) slab_[i].next = i + 1;
    slab_.back().next = kNil;
    free_head_ = 0;
  }

  void release(std::uint32_t idx) noexcept {
    slab_[idx].next = free_head_;
    free_head_ = idx;
  }

  Status reduce(OrderRef ref, std::uint32_t n, bool exec) noexcept {
    const std::uint32_t idx = map_.find(ref);
    if (idx == OrderMap::kNone) [[unlikely]] return Status::kUnknownRef;
    Order& o = slab_[idx];
    if (n > o.shares) [[unlikely]] return Status::kTooManyShares;
    SymbolBook& b = books_[o.locate];
    (exec ? b.flows.executed : b.flows.cancelled) += n;
    if (n == o.shares) {
      unlink(b, idx);  // subtracts the remaining n shares from the level
      map_.erase(ref);
      release(idx);
    } else {
      std::vector<Level>& lv = levels(b, o.side);
      find_level(lv, key_of(o.price, o.side))->shares -= n;
      o.shares -= n;
    }
    return Status::kOk;
  }

  void snap_side(const SymbolBook& b, Side side, std::vector<LevelSnap>& out) const {
    const std::vector<Level>& lv = levels(b, side);
    for (auto it = lv.rbegin(); it != lv.rend(); ++it) {
      LevelSnap ls{price_of(it->key, side), it->shares, {}};
      for (std::uint32_t i = it->head; i != kNil; i = slab_[i].next) ls.orders.push_back({slab_[i].ref, slab_[i].shares});
      out.push_back(std::move(ls));
    }
  }

  std::vector<Order> slab_;
  std::uint32_t free_head_ = kNil;
  OrderMap map_;
  std::vector<SymbolBook> books_;
  std::size_t level_reserve_;
  std::uint64_t level_growths_ = 0;
  std::size_t peak_orders_ = 0;
};

}  // namespace book
