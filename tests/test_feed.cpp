// ITCH bytes -> parser -> Feed -> book, for both book implementations.

#include <gtest/gtest.h>

#include <memory>
#include <vector>

#include "book/baseline/baseline_book.hpp"
#include "book_print.hpp"
#include "book/feed.hpp"
#include "book/order_book.hpp"
#include "itch/parser.hpp"
#include "itch_builder.hpp"

namespace {

using namespace book;
namespace t = itch::test;
using Bytes = std::vector<std::uint8_t>;

constexpr Locate L = 42;
t::Header h(std::uint64_t ts = 0) { return {L, 0, ts}; }

template <class B>
std::unique_ptr<B> make_book();
template <>
std::unique_ptr<OrderBooks> make_book<OrderBooks>() {
  return std::make_unique<OrderBooks>(BookConfig{1024, 4});
}
template <>
std::unique_ptr<baseline::OrderBooks> make_book<baseline::OrderBooks>() {
  return std::make_unique<baseline::OrderBooks>();
}

template <class B>
class FeedTest : public ::testing::Test {
 protected:
  std::unique_ptr<B> bk = make_book<B>();
  Feed<B> feed{*bk};
  Bytes stream;

  void push(const Bytes& body) { t::append_frame(stream, body); }
  itch::StreamResult run() {
    auto r = itch::parse_stream(stream.data(), stream.size(), feed);
    stream.clear();
    return r;
  }
};

using Impls = ::testing::Types<OrderBooks, baseline::OrderBooks>;
TYPED_TEST_SUITE(FeedTest, Impls);

TYPED_TEST(FeedTest, AppliesAllBookMessageTypes) {
  this->push(t::stock_directory(h(), "AAPL", 'Q', 'N', 100, 'N', 'C', "Z", 'P', 'N', 'N', '1', 'N', 0, 'N'));
  this->push(t::add_order(h(), 1, 'B', 100, "AAPL", 50'0000));
  this->push(t::add_order_mpid(h(), 2, 'B', 200, "AAPL", 50'0000, "GSCO"));  // F -> add
  this->push(t::add_order(h(), 3, 'S', 300, "AAPL", 50'0100));
  this->push(t::order_executed(h(), 1, 40, 1));                        // E
  this->push(t::order_executed_price(h(), 2, 50, 2, 'Y', 49'9900));    // C -> execute, book price unchanged
  this->push(t::order_cancel(h(), 3, 100));                            // X
  this->push(t::order_replace(h(), 1, 4, 70, 50'0200));                // U: side B carries over
  this->push(t::order_delete(h(), 3));                                 // D
  this->push(t::trade(h(), 0, 'B', 10, "AAPL", 50'0000, 3));           // P: no book effect
  this->push(t::cross_trade(h(), 1000, "AAPL", 50'0000, 4, 'O'));      // Q
  this->push(t::broken_trade(h(), 3));                                 // B
  const auto r = this->run();
  ASSERT_EQ(r.errors, 0u);
  ASSERT_EQ(r.messages, 12u);

  auto& b = *this->bk;
  EXPECT_EQ(b.best(L, Side::kBuy), (Quote{50'0200, 70, 1}));
  const BookSnap s = b.snapshot(L);
  ASSERT_EQ(s.bids.size(), 2u);
  EXPECT_EQ(s.bids[1], (LevelSnap{50'0000, 150, {{2, 150}}}));
  EXPECT_TRUE(s.asks.empty());

  const FeedStats& st = this->feed.stats();
  EXPECT_EQ(st.ok(), 8u);
  EXPECT_EQ(st.failed(), 0u);
  EXPECT_EQ(st.trades, 1u);
  EXPECT_EQ(st.cross_trades, 1u);
  EXPECT_EQ(st.broken_trades, 1u);
  EXPECT_EQ(b.flows(L).open(), b.open_shares(L));
}

// The optimized feed has prefetch hooks; the batched walk must give the same book.
TEST(FeedBatched, SameBookAsPlainWalk) {
  Bytes stream;
  for (std::uint64_t r = 1; r <= 40; ++r) {
    t::append_frame(stream, t::add_order(h(), r, r % 2 ? 'B' : 'S', 100, "X", static_cast<std::uint32_t>(10'0000 + (r % 5) * 100)));
  }
  for (std::uint64_t r = 1; r <= 40; r += 3) t::append_frame(stream, t::order_executed(h(), r, 30, r));
  for (std::uint64_t r = 2; r <= 40; r += 4) t::append_frame(stream, t::order_replace(h(), r, 100 + r, 50, 10'0300));
  for (std::uint64_t r = 3; r <= 40; r += 5) t::append_frame(stream, t::order_delete(h(), r));
  t::append_frame(stream, t::order_delete(h(), 9999));  // unknown ref: prefetch must cope

  OrderBooks a(BookConfig{256, 4}), b(BookConfig{256, 4});
  Feed<OrderBooks> fa(a), fb(b);
  itch::parse_stream(stream.data(), stream.size(), fa);
  itch::parse_stream_batched<8>(stream.data(), stream.size(), fb);
  EXPECT_EQ(a.snapshot(L), b.snapshot(L));
  EXPECT_EQ(a.flows(L), b.flows(L));
  EXPECT_EQ(fa.stats().ok(), fb.stats().ok());
  // Unknown refs: 9999, plus deletes of 18 and 38, which were already replaced.
  EXPECT_EQ(fa.stats().failed(), 3u);
  EXPECT_EQ(fb.stats().failed(), 3u);
}

TYPED_TEST(FeedTest, CountsInvalidReferences) {
  this->push(t::order_delete(h(), 99));
  this->push(t::order_executed(h(), 99, 1, 1));
  this->push(t::add_order(h(), 1, 'S', 10, "X", 1));
  this->push(t::order_cancel(h(), 1, 11));
  this->run();
  const FeedStats& st = this->feed.stats();
  EXPECT_EQ(st.status[static_cast<std::size_t>(Status::kUnknownRef)], 2u);
  EXPECT_EQ(st.status[static_cast<std::size_t>(Status::kTooManyShares)], 1u);
  EXPECT_EQ(st.ok(), 1u);
}

TYPED_TEST(FeedTest, CrossCheckOnlyDuringContinuousTrading) {
  const FeedStats& st = this->feed.stats();

  // Pre-market: a crossed book is not checked.
  this->push(t::system_event(h(), 'O'));
  this->push(t::trading_action(h(), "X", 'T', ""));
  this->push(t::add_order(h(), 1, 'B', 10, "X", 10'1000));
  this->push(t::add_order(h(), 2, 'S', 10, "X", 10'0000));
  this->run();
  EXPECT_EQ(st.cross_checks, 0u);
  EXPECT_FALSE(this->feed.continuous(L));

  // Market opens. The book is still crossed from pre-market: that is settling, not a violation.
  this->push(t::system_event(h(), 'Q'));
  this->push(t::add_order(h(), 3, 'B', 10, "X", 9'0000));
  this->run();
  EXPECT_TRUE(this->feed.continuous(L));
  EXPECT_EQ(st.cross_checks, 0u);
  EXPECT_EQ(st.crossed_settling, 1u);
  EXPECT_EQ(st.crossed, 0u);

  // The crossing bid leaves: the symbol settles and is checked from here on.
  this->push(t::order_delete(h(), 1));
  this->run();
  EXPECT_EQ(st.settles, 1u);
  EXPECT_EQ(st.cross_checks, 1u);

  // A bid at the ask locks; a bid through the ask is now a violation.
  this->push(t::add_order(h(), 4, 'B', 10, "X", 10'0000));
  this->push(t::add_order(h(), 5, 'B', 10, "X", 10'0100));
  this->run();
  EXPECT_EQ(st.locked, 1u);
  EXPECT_EQ(st.crossed, 1u);
  EXPECT_EQ(st.first_crossed[0].locate, L);
  EXPECT_EQ(st.first_crossed[0].bid, 10'0100u);
  EXPECT_EQ(st.first_crossed[0].ask, 10'0000u);
  this->push(t::order_delete(h(), 5));
  this->push(t::order_delete(h(), 4));
  this->run();
  EXPECT_EQ(st.cross_checks, 5u);

  // Halted symbol: not checked.
  this->push(t::trading_action(h(), "X", 'H', "T1"));
  this->push(t::add_order(h(), 6, 'B', 10, "X", 11'0000));
  this->run();
  EXPECT_EQ(st.cross_checks, 5u);

  // Resumption, as Nasdaq prints it: the cross (Q), H 'T', then trailing fills (C) at the
  // cross price. Crossed while the fills arrive = settling; uncrossed afterwards = checked.
  this->push(t::cross_trade(h(), 10, "X", 10'5000, 9, 'H'));
  this->push(t::trading_action(h(), "X", 'T', ""));
  this->push(t::order_executed_price(h(), 2, 5, 10, 'N', 10'5000));
  this->push(t::order_executed_price(h(), 6, 5, 10, 'N', 10'5000));
  this->run();
  EXPECT_EQ(st.crossed_settling, 3u);
  EXPECT_EQ(st.crossed, 1u);
  this->push(t::order_executed_price(h(), 2, 5, 11, 'N', 10'5000));  // ask gone: uncrossed
  this->run();
  EXPECT_EQ(st.settles, 2u);
  EXPECT_EQ(st.crossed, 1u);
  EXPECT_EQ(st.cross_checks, 6u);

  // End of market hours.
  this->push(t::system_event(h(), 'M'));
  this->push(t::add_order(h(), 7, 'B', 10, "X", 12'0000));
  this->run();
  EXPECT_EQ(st.cross_checks, 6u);
}

}  // namespace
