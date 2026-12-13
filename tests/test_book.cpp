// Book behaviour, run against both the optimized book and the std::map baseline.

#include <gtest/gtest.h>

#include <memory>

#include "book/baseline/baseline_book.hpp"
#include "book_print.hpp"
#include "book/order_book.hpp"

namespace {

using namespace book;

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
class BookTest : public ::testing::Test {
 protected:
  std::unique_ptr<B> bk = make_book<B>();
  static constexpr Locate kL = 7;

  std::vector<OrderRef> queue(Side side, std::size_t level) {
    const BookSnap s = bk->snapshot(kL);
    const auto& lv = side == Side::kBuy ? s.bids : s.asks;
    std::vector<OrderRef> refs;
    if (level < lv.size()) {
      for (const auto& o : lv[level].orders) refs.push_back(o.ref);
    }
    return refs;
  }
  void expect_conserved() {
    EXPECT_EQ(bk->flows(kL).open(), bk->open_shares(kL));
  }
};

using Impls = ::testing::Types<OrderBooks, baseline::OrderBooks>;
TYPED_TEST_SUITE(BookTest, Impls);

TYPED_TEST(BookTest, EmptyBook) {
  EXPECT_EQ(this->bk->best(this->kL, Side::kBuy), Quote{});
  EXPECT_EQ(this->bk->best(this->kL, Side::kSell), Quote{});
  EXPECT_EQ(this->bk->live_orders(), 0u);
  EXPECT_EQ(this->bk->snapshot(this->kL), BookSnap{});
}

TYPED_TEST(BookTest, BestPricesAndLevelOrdering) {
  auto& b = *this->bk;
  const Locate L = this->kL;
  ASSERT_EQ(b.add(1, L, Side::kBuy, 100, 10'0000), Status::kOk);
  ASSERT_EQ(b.add(2, L, Side::kBuy, 200, 10'0100), Status::kOk);
  ASSERT_EQ(b.add(3, L, Side::kBuy, 300, 9'9900), Status::kOk);
  ASSERT_EQ(b.add(4, L, Side::kSell, 50, 10'0300), Status::kOk);
  ASSERT_EQ(b.add(5, L, Side::kSell, 60, 10'0200), Status::kOk);
  ASSERT_EQ(b.add(6, L, Side::kSell, 70, 10'0200), Status::kOk);

  EXPECT_EQ(b.best(L, Side::kBuy), (Quote{10'0100, 200, 1}));
  EXPECT_EQ(b.best(L, Side::kSell), (Quote{10'0200, 130, 2}));

  const BookSnap s = b.snapshot(L);
  ASSERT_EQ(s.bids.size(), 3u);
  EXPECT_EQ(s.bids[0].price, 10'0100u);
  EXPECT_EQ(s.bids[1].price, 10'0000u);
  EXPECT_EQ(s.bids[2].price, 9'9900u);
  ASSERT_EQ(s.asks.size(), 2u);
  EXPECT_EQ(s.asks[0].price, 10'0200u);
  EXPECT_EQ(s.asks[1].price, 10'0300u);
  EXPECT_EQ(b.live_orders(), 6u);
  this->expect_conserved();
}

TYPED_TEST(BookTest, FifoWithinLevel) {
  auto& b = *this->bk;
  for (OrderRef r = 1; r <= 4; ++r) ASSERT_EQ(b.add(r, this->kL, Side::kBuy, 10, 5'0000), Status::kOk);
  EXPECT_EQ(this->queue(Side::kBuy, 0), (std::vector<OrderRef>{1, 2, 3, 4}));
  ASSERT_EQ(b.remove(2), Status::kOk);  // middle
  EXPECT_EQ(this->queue(Side::kBuy, 0), (std::vector<OrderRef>{1, 3, 4}));
  ASSERT_EQ(b.remove(1), Status::kOk);  // head
  ASSERT_EQ(b.remove(4), Status::kOk);  // tail
  EXPECT_EQ(this->queue(Side::kBuy, 0), (std::vector<OrderRef>{3}));
  ASSERT_EQ(b.add(5, this->kL, Side::kBuy, 10, 5'0000), Status::kOk);
  EXPECT_EQ(this->queue(Side::kBuy, 0), (std::vector<OrderRef>{3, 5}));
  this->expect_conserved();
}

TYPED_TEST(BookTest, PartialAndFullExecution) {
  auto& b = *this->bk;
  ASSERT_EQ(b.add(1, this->kL, Side::kSell, 100, 2'0000), Status::kOk);
  ASSERT_EQ(b.add(2, this->kL, Side::kSell, 50, 2'0000), Status::kOk);
  ASSERT_EQ(b.execute(1, 30), Status::kOk);
  EXPECT_EQ(b.best(this->kL, Side::kSell), (Quote{2'0000, 120, 2}));
  ASSERT_EQ(b.cancel(1, 20), Status::kOk);
  EXPECT_EQ(b.best(this->kL, Side::kSell), (Quote{2'0000, 100, 2}));
  ASSERT_EQ(b.execute(1, 50), Status::kOk);  // reaches 0: removed
  EXPECT_EQ(b.best(this->kL, Side::kSell), (Quote{2'0000, 50, 1}));
  EXPECT_EQ(b.live_orders(), 1u);
  EXPECT_EQ(b.execute(1, 1), Status::kUnknownRef);
  ASSERT_EQ(b.cancel(2, 50), Status::kOk);  // cancel to 0 also removes, and the level goes
  EXPECT_EQ(b.best(this->kL, Side::kSell), Quote{});
  EXPECT_EQ(b.live_orders(), 0u);

  const Flows f = b.flows(this->kL);
  EXPECT_EQ(f.added, 150u);
  EXPECT_EQ(f.executed, 80u);
  EXPECT_EQ(f.cancelled, 70u);
  EXPECT_EQ(f.removed, 0u);
  this->expect_conserved();
}

TYPED_TEST(BookTest, ExecutionWithZeroSharesIsNoOp) {
  auto& b = *this->bk;
  ASSERT_EQ(b.add(1, this->kL, Side::kBuy, 10, 1), Status::kOk);
  EXPECT_EQ(b.execute(1, 0), Status::kOk);
  EXPECT_EQ(b.best(this->kL, Side::kBuy), (Quote{1, 10, 1}));
}

TYPED_TEST(BookTest, ReplaceLosesTimePriority) {
  auto& b = *this->bk;
  ASSERT_EQ(b.add(1, this->kL, Side::kBuy, 10, 5'0000), Status::kOk);
  ASSERT_EQ(b.add(2, this->kL, Side::kBuy, 10, 5'0000), Status::kOk);
  ASSERT_EQ(b.add(3, this->kL, Side::kBuy, 10, 5'0000), Status::kOk);
  // Same price, same size: the order still goes to the back under its new ref.
  ASSERT_EQ(b.replace(1, 11, 10, 5'0000), Status::kOk);
  EXPECT_EQ(this->queue(Side::kBuy, 0), (std::vector<OrderRef>{2, 3, 11}));
  // New price creates a new best level; side and symbol carry over.
  ASSERT_EQ(b.replace(2, 12, 7, 5'0100), Status::kOk);
  EXPECT_EQ(b.best(this->kL, Side::kBuy), (Quote{5'0100, 7, 1}));
  EXPECT_EQ(this->queue(Side::kBuy, 1), (std::vector<OrderRef>{3, 11}));
  EXPECT_EQ(b.live_orders(), 3u);
  EXPECT_EQ(b.remove(1), Status::kUnknownRef);  // old refs are gone
  EXPECT_EQ(b.remove(2), Status::kUnknownRef);

  const Flows f = b.flows(this->kL);
  EXPECT_EQ(f.added, 30u + 10 + 7);
  EXPECT_EQ(f.removed, 20u);
  this->expect_conserved();
}

TYPED_TEST(BookTest, ReplaceToSameRef) {
  auto& b = *this->bk;
  ASSERT_EQ(b.add(1, this->kL, Side::kSell, 10, 3'0000), Status::kOk);
  ASSERT_EQ(b.add(2, this->kL, Side::kSell, 10, 3'0000), Status::kOk);
  ASSERT_EQ(b.replace(1, 1, 15, 3'0000), Status::kOk);
  EXPECT_EQ(this->queue(Side::kSell, 0), (std::vector<OrderRef>{2, 1}));
  EXPECT_EQ(b.best(this->kL, Side::kSell), (Quote{3'0000, 25, 2}));
  this->expect_conserved();
}

TYPED_TEST(BookTest, RejectedOperationsLeaveBookUnchanged) {
  auto& b = *this->bk;
  ASSERT_EQ(b.add(1, this->kL, Side::kBuy, 100, 1'0000), Status::kOk);
  ASSERT_EQ(b.add(2, this->kL, Side::kSell, 100, 1'0100), Status::kOk);
  const BookSnap before = b.snapshot(this->kL);
  const Flows flows_before = b.flows(this->kL);

  EXPECT_EQ(b.add(1, this->kL, Side::kSell, 5, 9), Status::kDuplicateRef);
  EXPECT_EQ(b.add(3, this->kL, Side::kSell, 0, 9), Status::kBadShares);
  EXPECT_EQ(b.execute(9, 1), Status::kUnknownRef);
  EXPECT_EQ(b.execute(1, 101), Status::kTooManyShares);
  EXPECT_EQ(b.cancel(1, 101), Status::kTooManyShares);
  EXPECT_EQ(b.cancel(9, 1), Status::kUnknownRef);
  EXPECT_EQ(b.remove(9), Status::kUnknownRef);
  EXPECT_EQ(b.replace(9, 10, 5, 1), Status::kUnknownRef);
  EXPECT_EQ(b.replace(1, 2, 5, 1), Status::kDuplicateRef);
  EXPECT_EQ(b.replace(1, 10, 0, 1), Status::kBadShares);

  EXPECT_EQ(b.snapshot(this->kL), before);
  EXPECT_EQ(b.flows(this->kL), flows_before);
  EXPECT_EQ(b.live_orders(), 2u);
}

TYPED_TEST(BookTest, SymbolsAreIndependent) {
  auto& b = *this->bk;
  ASSERT_EQ(b.add(1, 1, Side::kBuy, 10, 100), Status::kOk);
  ASSERT_EQ(b.add(2, 2, Side::kBuy, 20, 100), Status::kOk);
  EXPECT_EQ(b.best(1, Side::kBuy), (Quote{100, 10, 1}));
  EXPECT_EQ(b.best(2, Side::kBuy), (Quote{100, 20, 1}));
  ASSERT_EQ(b.remove(1), Status::kOk);
  EXPECT_EQ(b.best(1, Side::kBuy), Quote{});
  EXPECT_EQ(b.best(2, Side::kBuy), (Quote{100, 20, 1}));
}

TYPED_TEST(BookTest, ExtremePrices) {
  auto& b = *this->bk;
  ASSERT_EQ(b.add(1, this->kL, Side::kSell, 1, 0xFFFF'FFFFu), Status::kOk);
  ASSERT_EQ(b.add(2, this->kL, Side::kSell, 1, 0), Status::kOk);
  ASSERT_EQ(b.add(3, this->kL, Side::kBuy, 1, 0xFFFF'FFFFu), Status::kOk);
  ASSERT_EQ(b.add(4, this->kL, Side::kBuy, 1, 0), Status::kOk);
  EXPECT_EQ(b.best(this->kL, Side::kSell).price, 0u);
  EXPECT_EQ(b.best(this->kL, Side::kBuy).price, 0xFFFF'FFFFu);
  const BookSnap s = b.snapshot(this->kL);
  EXPECT_EQ(s.asks.back().price, 0xFFFF'FFFFu);
  EXPECT_EQ(s.bids.back().price, 0u);
}

// ---- optimized-book specifics

TEST(OrderBooksCapacity, FullSlabRejectsThenRecovers) {
  OrderBooks b(BookConfig{3, 2});
  ASSERT_EQ(b.add(1, 0, Side::kBuy, 1, 1), Status::kOk);
  ASSERT_EQ(b.add(2, 0, Side::kBuy, 1, 2), Status::kOk);
  ASSERT_EQ(b.add(3, 0, Side::kBuy, 1, 3), Status::kOk);
  EXPECT_EQ(b.add(4, 0, Side::kBuy, 1, 4), Status::kFull);
  EXPECT_EQ(b.add(1, 0, Side::kBuy, 1, 4), Status::kFull);  // full is checked before duplicates
  EXPECT_EQ(b.live_orders(), 3u);
  // Replace never needs a free slot.
  EXPECT_EQ(b.replace(1, 5, 2, 9), Status::kOk);
  ASSERT_EQ(b.remove(2), Status::kOk);
  EXPECT_EQ(b.add(4, 0, Side::kBuy, 1, 4), Status::kOk);
  EXPECT_EQ(b.live_orders(), 3u);
}

TEST(OrderBooksCapacity, LevelGrowthIsCounted) {
  OrderBooks b(BookConfig{64, 2});
  b.on_directory(0, "TEST    ");
  for (OrderRef r = 1; r <= 2; ++r) ASSERT_EQ(b.add(r, 0, Side::kBuy, 1, static_cast<Price4>(r)), Status::kOk);
  EXPECT_EQ(b.level_growths(), 0u);
  ASSERT_EQ(b.add(3, 0, Side::kBuy, 1, 3), Status::kOk);
  EXPECT_EQ(b.level_growths(), 1u);
  EXPECT_EQ(b.stock(0), "TEST    ");
}

}  // namespace

// ---- canonical hash

#include "book/hash.hpp"

namespace {

TEST(BookHash, SameForBothImplementationsAndSensitiveToQueueOrder) {
  using namespace book;
  OrderBooks a(BookConfig{64, 4});
  baseline::OrderBooks b;
  auto load = [](auto& bk) {
    ASSERT_EQ(bk.add(1, 3, Side::kBuy, 100, 10'0000), Status::kOk);
    ASSERT_EQ(bk.add(2, 3, Side::kBuy, 200, 10'0000), Status::kOk);
    ASSERT_EQ(bk.add(3, 3, Side::kSell, 50, 10'0100), Status::kOk);
  };
  load(a);
  load(b);
  const std::uint64_t ha = book_hash(a.snapshot(3));
  EXPECT_EQ(ha, book_hash(b.snapshot(3)));
  EXPECT_EQ(ha, book_hash_live(a, 3));
  EXPECT_EQ(book_hash(BookSnap{}), book_hash_live(a, 4));
  EXPECT_NE(ha, book_hash(BookSnap{}));

  // Same levels and totals, different queue order: different hash.
  OrderBooks c(BookConfig{64, 4});
  ASSERT_EQ(c.add(2, 3, Side::kBuy, 200, 10'0000), Status::kOk);
  ASSERT_EQ(c.add(1, 3, Side::kBuy, 100, 10'0000), Status::kOk);
  ASSERT_EQ(c.add(3, 3, Side::kSell, 50, 10'0100), Status::kOk);
  EXPECT_NE(ha, book_hash(c.snapshot(3)));

  // Bids and asks are not interchangeable.
  BookSnap s = a.snapshot(3);
  std::swap(s.bids, s.asks);
  EXPECT_NE(ha, book_hash(s));
}

}  // namespace
