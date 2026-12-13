#pragma once
// Book snapshot for recovery: the full state a receiver needs to resume at seq + 1.
//
// Layout (all integers big-endian):
//   magic "ITCHSNAP" | version u32 | seq u64 | market_hours u8 | system_event u8 |
//   n_symbols u32 | n_orders u64 |
//   n_symbols x { locate u16 | stock[8] | trading_state u8 | settling u8 }
//   n_orders  x { ref u64 | locate u16 | side u8 | shares u32 | price u32 }
//   fnv1a64 u64 over everything before it
//
// Orders are listed level by level, oldest first within each level. Re-adding them in
// that order rebuilds every queue with its original time priority. Share flows are not
// carried: after a restore, flows restart with added = resting shares, which keeps the
// conservation check valid.
//
// Encoding and decoding allocate and are for the recovery path only.

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "book/feed.hpp"
#include "book/hash.hpp"
#include "book/order_book.hpp"
#include "itch/endian.hpp"

namespace net {

inline constexpr char kSnapMagic[8] = {'I', 'T', 'C', 'H', 'S', 'N', 'A', 'P'};
inline constexpr std::uint32_t kSnapVersion = 1;
inline constexpr std::size_t kSnapHeader = 8 + 4 + 8 + 1 + 1 + 4 + 8;
inline constexpr std::size_t kSnapSymbol = 2 + 8 + 1 + 1;
inline constexpr std::size_t kSnapOrder = 8 + 2 + 1 + 4 + 4;

namespace detail {
inline void put(std::vector<std::uint8_t>& v, std::uint64_t x, int bytes) {
  for (int i = bytes - 1; i >= 0; --i) v.push_back(static_cast<std::uint8_t>(x >> (8 * i)));
}
inline std::uint64_t fnv(const std::uint8_t* p, std::size_t n) {
  std::uint64_t h = 0xCBF29CE484222325ull;
  for (std::size_t i = 0; i < n; ++i) {
    h ^= p[i];
    h *= 0x100000001B3ull;
  }
  return h;
}
}  // namespace detail

// Snapshot of `feed` (and its books) as of sequence `seq`.
inline std::vector<std::uint8_t> encode_snapshot(std::uint64_t seq, const book::Feed<book::OrderBooks>& feed,
                                                 const book::OrderBooks& books) {
  using detail::put;
  const auto st = feed.export_state();
  std::vector<std::uint8_t> sym, ord;
  std::uint32_t n_sym = 0;
  std::uint64_t n_ord = 0;
  for (std::size_t i = 0; i < book::kMaxLocates; ++i) {
    const auto loc = static_cast<book::Locate>(i);
    const std::string_view stock = books.stock(loc);
    const char state = (*st.trading_state)[i];
    const book::BookSnap s = books.snapshot(loc);
    const bool named = stock.find_first_not_of(' ') != std::string_view::npos;
    if (!named && state == ' ' && s.bids.empty() && s.asks.empty()) continue;
    put(sym, loc, 2);
    sym.insert(sym.end(), stock.begin(), stock.end());
    put(sym, static_cast<std::uint8_t>(state), 1);
    put(sym, (*st.settling)[i], 1);
    ++n_sym;
    auto side = [&](const std::vector<book::LevelSnap>& levels, book::Side sd) {
      for (const book::LevelSnap& l : levels) {
        for (const book::OrderSnap& o : l.orders) {
          put(ord, o.ref, 8);
          put(ord, loc, 2);
          put(ord, static_cast<std::uint8_t>(sd), 1);
          put(ord, o.shares, 4);
          put(ord, l.price, 4);
          ++n_ord;
        }
      }
    };
    side(s.bids, book::Side::kBuy);
    side(s.asks, book::Side::kSell);
  }
  std::vector<std::uint8_t> out;
  out.reserve(kSnapHeader + sym.size() + ord.size() + 8);
  for (char c : kSnapMagic) out.push_back(static_cast<std::uint8_t>(c));  // (insert trips a GCC 11 false -Wstringop-overflow)
  put(out, kSnapVersion, 4);
  put(out, seq, 8);
  put(out, st.market_hours ? 1 : 0, 1);
  put(out, static_cast<std::uint8_t>(st.system_event), 1);
  put(out, n_sym, 4);
  put(out, n_ord, 8);
  out.insert(out.end(), sym.begin(), sym.end());
  out.insert(out.end(), ord.begin(), ord.end());
  put(out, detail::fnv(out.data(), out.size()), 8);
  return out;
}

struct SnapshotInfo {
  std::uint64_t seq = 0;
  std::uint32_t symbols = 0;
  std::uint64_t orders = 0;
};

// Check a snapshot without applying it. Returns an error message, or "" if valid.
inline std::string validate_snapshot(const std::uint8_t* p, std::size_t n, SnapshotInfo* info = nullptr) {
  if (n < kSnapHeader + 8) return "snapshot too short";
  if (std::memcmp(p, kSnapMagic, 8) != 0) return "bad magic";
  if (itch::load_be32(p + 8) != kSnapVersion) return "unsupported version";
  const std::uint32_t n_sym = itch::load_be32(p + 22);
  const std::uint64_t n_ord = itch::load_be64(p + 26);
  if (n_ord > (n / kSnapOrder) + 1) return "order count too large";
  const std::size_t want = kSnapHeader + std::size_t{n_sym} * kSnapSymbol + n_ord * kSnapOrder + 8;
  if (n != want) return "length mismatch";
  if (detail::fnv(p, n - 8) != itch::load_be64(p + n - 8)) return "checksum mismatch";
  if (info) *info = {itch::load_be64(p + 12), n_sym, n_ord};
  return "";
}

// Loads a snapshot into a feed in bounded steps, so a receiver can keep draining its
// sockets in between. begin() validates and changes nothing on error. step() does at
// most `budget` units of work (an order added or removed, or a slice of locates) and
// returns true once loading is finished; check error() then. Between begin() and the
// final step the books are partly loaded and must not be fed messages.
class SnapshotLoader {
 public:
  std::string begin(const std::uint8_t* p, std::size_t n, book::Feed<book::OrderBooks>& feed) {
    if (std::string err = validate_snapshot(p, n, &info_); !err.empty()) return err;
    p_ = p;
    feed_ = &feed;
    phase_ = Phase::kReset;
    cursor_ = 0;
    q_ = p + kSnapHeader;
    error_.clear();
    return "";
  }

  bool step(std::size_t budget) {
    book::OrderBooks& books = feed_->books();
    while (budget > 0) {
      switch (phase_) {
        case Phase::kReset: {
          // ~64 locates per unit: emptying a locate without orders is a few stores.
          const std::size_t span = budget >= book::kMaxLocates ? book::kMaxLocates : 64 * budget;
          const std::size_t hi = std::min<std::size_t>(cursor_ + span, book::kMaxLocates);
          const std::size_t before = books.live_orders();
          books.reset_range(cursor_, hi);
          const std::size_t work = (hi - cursor_) / 64 + (before - books.live_orders());
          budget = work >= budget ? 0 : budget - work;
          cursor_ = hi;
          if (cursor_ == book::kMaxLocates) {
            feed_->import_state(p_[20] != 0, static_cast<char>(p_[21]));
            phase_ = Phase::kSymbols;
            cursor_ = 0;
          }
          break;
        }
        case Phase::kSymbols:
          for (; cursor_ < info_.symbols && budget > 0; ++cursor_, q_ += kSnapSymbol, --budget) {
            const book::Locate loc = itch::load_be16(q_);
            books.on_directory(loc, std::string_view(reinterpret_cast<const char*>(q_ + 2), 8));
            feed_->import_symbol(loc, static_cast<char>(q_[10]), q_[11]);
          }
          if (cursor_ == info_.symbols) {
            phase_ = Phase::kOrders;
            cursor_ = 0;
          }
          break;
        case Phase::kOrders:
          for (; cursor_ < info_.orders && budget > 0; ++cursor_, q_ += kSnapOrder, --budget) {
            const book::Status s = books.add(itch::load_be64(q_), itch::load_be16(q_ + 8),
                                             q_[10] == 0 ? book::Side::kBuy : book::Side::kSell,
                                             itch::load_be32(q_ + 11), itch::load_be32(q_ + 15));
            if (s != book::Status::kOk) {
              error_ = std::string("snapshot order rejected: ") + book::to_string(s);
              phase_ = Phase::kDone;
              return true;
            }
          }
          if (cursor_ == info_.orders) phase_ = Phase::kDone;
          break;
        case Phase::kDone:
          return true;
      }
    }
    return phase_ == Phase::kDone;
  }

  [[nodiscard]] const SnapshotInfo& info() const noexcept { return info_; }
  [[nodiscard]] const std::string& error() const noexcept { return error_; }

 private:
  enum class Phase { kReset, kSymbols, kOrders, kDone };
  const std::uint8_t* p_ = nullptr;
  const std::uint8_t* q_ = nullptr;
  book::Feed<book::OrderBooks>* feed_ = nullptr;
  SnapshotInfo info_;
  Phase phase_ = Phase::kDone;
  std::uint64_t cursor_ = 0;
  std::string error_;
};

// Replace the feed's and books' state with the snapshot, in one go. A snapshot that fails
// validation changes nothing. An order rejected while loading (only possible if the
// snapshot exceeds the slab capacity) leaves the books partly loaded; treat that as fatal.
inline std::string apply_snapshot(const std::uint8_t* p, std::size_t n, book::Feed<book::OrderBooks>& feed,
                                  SnapshotInfo* info = nullptr) {
  SnapshotLoader l;
  if (std::string err = l.begin(p, n, feed); !err.empty()) return err;
  while (!l.step(SIZE_MAX / 2)) {
  }
  if (info) *info = l.info();
  return l.error();
}

}  // namespace net
