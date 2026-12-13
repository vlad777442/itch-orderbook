#pragma once
// ITCH 5.0 handler that applies book messages to a Books implementation (the optimized
// book::OrderBooks or book::baseline::OrderBooks) and tracks what the invariant checks need.
//
//   A/F -> add        E/C -> execute     X -> cancel     D -> remove     U -> replace
//   R   -> symbol directory               H -> per-symbol trading state
//   S   -> system state (market hours)    P/Q/B -> counted only, no book effect
//
// After every successful book update it checks that symbol's inside market, but only
// during continuous trading (market hours, trading state 'T'). Auctions, halts, pauses and
// quotation-only periods are skipped, since the book may legitimately cross then.
//
// Settling: when a symbol enters continuous trading (the start of market hours, or an H
// message moving it to 'T' after a halt or LULD pause), the auction's fills can trail the
// state change. Nasdaq prints the cross (Q) and the H 'T', then the remaining C executions
// at the cross price, and until they arrive the book is still crossed. So a symbol is
// "settling" from that moment until its book is first seen uncrossed. Crossed books while
// settling are counted separately (crossed_settling), not as violations.

#include <array>
#include <cstdint>

#include "book/types.hpp"
#include "itch/endian.hpp"
#include "itch/messages.hpp"

namespace book {

// One crossed or locked inside market seen during continuous trading.
struct CrossEvent {
  std::uint64_t timestamp;  // ns since midnight, from the message that caused it
  Locate locate;
  Price4 bid;
  Price4 ask;
};

struct FeedStats {
  std::array<std::uint64_t, static_cast<std::size_t>(Status::kCount)> status{};  // book ops by result
  std::uint64_t trades = 0;        // P
  std::uint64_t cross_trades = 0;  // Q
  std::uint64_t broken_trades = 0; // B
  std::uint64_t cross_checks = 0;  // inside-market checks during continuous trading
  std::uint64_t crossed = 0;       // best bid > best ask
  std::uint64_t locked = 0;        // best bid == best ask
  std::uint64_t crossed_settling = 0;  // crossed right after entering 'T', before first uncrossing
  std::uint64_t settles = 0;           // times a symbol entered 'T' and then uncrossed
  static constexpr std::size_t kKeepEvents = 64;
  std::array<CrossEvent, kKeepEvents> first_crossed{};  // the first crossed events, for diagnosis

  [[nodiscard]] std::uint64_t ok() const noexcept { return status[0]; }
  [[nodiscard]] std::uint64_t failed() const noexcept {
    std::uint64_t n = 0;
    for (std::size_t i = 1; i < status.size(); ++i) n += status[i];
    return n;
  }
};

template <class Books>
class Feed {
 public:
  explicit Feed(Books& books, bool check_cross = true) noexcept : books_(books), check_cross_(check_cross) {
    state_.fill(' ');
  }

  // ---- state
  void on(const itch::SystemEvent& m) noexcept {
    const char c = m.event_code();
    if (c == 'Q') {  // start of market hours: every symbol settles after the opening cross
      market_hours_ = true;
      settling_.fill(1);
    }
    if (c == 'M') market_hours_ = false;  // end of market hours
    system_event_ = c;
  }
  void on(const itch::StockDirectory& m) { books_.on_directory(m.stock_locate(), m.stock()); }
  void on(const itch::StockTradingAction& m) noexcept {
    const Locate loc = m.stock_locate();
    if (m.trading_state() == 'T' && state_[loc] != 'T') settling_[loc] = 1;
    state_[loc] = m.trading_state();
  }

  // ---- book (F reaches on(AddOrder) and C reaches on(OrderExecuted) by overload fallback)
  void on(const itch::AddOrder& m) noexcept {
    done(m, books_.add(m.order_ref(), m.stock_locate(), side_from_itch(m.side()), m.shares(), m.price()));
  }
  void on(const itch::OrderExecuted& m) noexcept {
    done(m, books_.execute(m.order_ref(), m.executed_shares()));
  }
  void on(const itch::OrderCancel& m) noexcept {
    done(m, books_.cancel(m.order_ref(), m.cancelled_shares()));
  }
  void on(const itch::OrderDelete& m) noexcept { done(m, books_.remove(m.order_ref())); }
  void on(const itch::OrderReplace& m) noexcept {
    done(m, books_.replace(m.original_order_ref(), m.new_order_ref(), m.shares(), m.price()));
  }

  // ---- prefetch hooks for itch::parse_stream_batched. A/F/E/C/X/D/U all carry their
  // order ref at body offset 11 (for U, the original ref).
  void prefetch(const std::uint8_t* body, std::size_t len) const noexcept {
    if constexpr (requires(const Books& b) { b.prefetch_ref(OrderRef{}); }) {
      if (len >= 19 && is_order_msg(body[0])) books_.prefetch_ref(itch::load_be64(body + 11));
    }
  }
  void prefetch_order(const std::uint8_t* body, std::size_t len) const noexcept {
    if constexpr (requires(const Books& b) { b.prefetch_order(OrderRef{}); }) {
      // Adds create the order: nothing to look up.
      if (len >= 19 && is_order_msg(body[0]) && body[0] != 'A' && body[0] != 'F') {
        books_.prefetch_order(itch::load_be64(body + 11));
      }
    }
  }

  // ---- trades: no displayed-book effect
  void on(const itch::Trade&) noexcept { ++stats_.trades; }
  void on(const itch::CrossTrade&) noexcept { ++stats_.cross_trades; }
  void on(const itch::BrokenTrade&) noexcept { ++stats_.broken_trades; }

  // ---- recovery: the non-book state a snapshot must carry (see net/snapshot.hpp)
  struct State {
    bool market_hours;
    char system_event;
    const std::array<char, kMaxLocates>* trading_state;
    const std::array<std::uint8_t, kMaxLocates>* settling;
  };
  [[nodiscard]] State export_state() const noexcept { return {market_hours_, system_event_, &state_, &settling_}; }
  void import_state(bool market_hours, char system_event) noexcept {
    market_hours_ = market_hours;
    system_event_ = system_event;
    state_.fill(' ');
    settling_.fill(0);
  }
  void import_symbol(Locate loc, char trading_state, std::uint8_t settling) noexcept {
    state_[loc] = trading_state;
    settling_[loc] = settling;
  }
  [[nodiscard]] Books& books() noexcept { return books_; }

  [[nodiscard]] const FeedStats& stats() const noexcept { return stats_; }
  [[nodiscard]] char trading_state(Locate loc) const noexcept { return state_[loc]; }
  [[nodiscard]] bool market_hours() const noexcept { return market_hours_; }
  [[nodiscard]] char system_event() const noexcept { return system_event_; }
  [[nodiscard]] bool continuous(Locate loc) const noexcept { return market_hours_ && state_[loc] == 'T'; }

 private:
  static bool is_order_msg(std::uint8_t t) noexcept {
    return t == 'A' || t == 'F' || t == 'E' || t == 'C' || t == 'X' || t == 'D' || t == 'U';
  }

  void done(const itch::MessageView& m, Status s) noexcept {
    ++stats_.status[static_cast<std::size_t>(s)];
    const Locate loc = m.stock_locate();
    if (s != Status::kOk || !check_cross_ || !continuous(loc)) return;
    const Quote bid = books_.best(loc, Side::kBuy);
    const Quote ask = books_.best(loc, Side::kSell);
    const bool crossed = bid.orders != 0 && ask.orders != 0 && bid.price > ask.price;
    if (settling_[loc]) [[unlikely]] {
      if (crossed) {
        ++stats_.crossed_settling;
        return;
      }
      settling_[loc] = 0;
      ++stats_.settles;
    }
    ++stats_.cross_checks;
    if (bid.orders == 0 || ask.orders == 0) return;
    if (crossed) {
      if (stats_.crossed < FeedStats::kKeepEvents) stats_.first_crossed[stats_.crossed] = {m.timestamp(), loc, bid.price, ask.price};
      ++stats_.crossed;
    }
    stats_.locked += bid.price == ask.price;
  }

  Books& books_;
  bool check_cross_;
  bool market_hours_ = false;
  char system_event_ = ' ';
  std::array<char, kMaxLocates> state_{};
  std::array<std::uint8_t, kMaxLocates> settling_{};
  FeedStats stats_;
};

}  // namespace book
