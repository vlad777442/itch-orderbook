// Property test: the optimized book and the std::map baseline agree after every random
// add / execute / cancel / delete / replace, invalid operations included. They must return
// the same status and identical full-depth snapshots (time priority included), and both
// must conserve shares per symbol.

#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <unordered_map>
#include <vector>

#include "book/baseline/baseline_book.hpp"
#include "book_print.hpp"
#include "book/order_book.hpp"

namespace {

using namespace book;

constexpr Locate kLocates[] = {0, 1, 65535};

class Lockstep {
 public:
  explicit Lockstep(std::uint64_t seed) : rng_(seed), opt_(BookConfig{1 << 12, 4}) {}

  void step(int i) {
    const unsigned roll = static_cast<unsigned>(rng_() % 100);
    const char* what = nullptr;
    Status so{}, sb{};

    if (live_.empty() || roll < 38 || (live_.size() < 20 && roll < 60)) {
      what = "add";
      const OrderRef ref = new_ref();
      const Locate loc = kLocates[rng_() % std::size(kLocates)];
      const Side side = rng_() % 2 ? Side::kBuy : Side::kSell;
      const auto shares = static_cast<std::uint32_t>(rng_() % 20 == 0 ? 0 : 1 + rng_() % 500);
      const Price4 price = price_near(side);
      so = opt_.add(ref, loc, side, shares, price);
      sb = base_.add(ref, loc, side, shares, price);
      if (sb == Status::kOk) track(ref, shares);
    } else if (roll < 55) {
      what = "execute";
      const auto [ref, n] = pick_reduce();
      so = opt_.execute(ref, n);
      sb = base_.execute(ref, n);
      if (sb == Status::kOk) reduce(ref, n);
    } else if (roll < 70) {
      what = "cancel";
      const auto [ref, n] = pick_reduce();
      so = opt_.cancel(ref, n);
      sb = base_.cancel(ref, n);
      if (sb == Status::kOk) reduce(ref, n);
    } else if (roll < 83 || live_.size() > 400) {
      what = "delete";
      const OrderRef ref = pick_ref();
      so = opt_.remove(ref);
      sb = base_.remove(ref);
      if (sb == Status::kOk) untrack(ref);
    } else {
      what = "replace";
      const OrderRef old_ref = pick_ref();
      // Mostly fresh refs; sometimes a live one (duplicate) or the same ref.
      const unsigned r = static_cast<unsigned>(rng_() % 20);
      const OrderRef new_ref = r == 0 ? pick_ref() : r == 1 ? old_ref : new_ref_();
      const auto shares = static_cast<std::uint32_t>(rng_() % 25 == 0 ? 0 : 1 + rng_() % 500);
      const Side side = rng_() % 2 ? Side::kBuy : Side::kSell;  // only steers the price
      const Price4 price = price_near(side);
      so = opt_.replace(old_ref, new_ref, shares, price);
      sb = base_.replace(old_ref, new_ref, shares, price);
      if (sb == Status::kOk) {
        untrack(old_ref);
        track(new_ref, shares);
      }
    }

    ASSERT_EQ(so, sb) << "op " << i << " " << what << ": optimized=" << to_string(so)
                      << " baseline=" << to_string(sb);
    ++status_[static_cast<std::size_t>(so)];
    compare(i, what);
  }

  void compare(int i, const char* what) {
    ASSERT_EQ(opt_.live_orders(), base_.live_orders()) << "op " << i << " " << what;
    ASSERT_EQ(opt_.live_orders(), live_.size());
    for (Locate loc : kLocates) {
      ASSERT_EQ(opt_.snapshot(loc), base_.snapshot(loc)) << "op " << i << " " << what << " locate " << loc;
      ASSERT_EQ(opt_.best(loc, Side::kBuy), base_.best(loc, Side::kBuy)) << "op " << i;
      ASSERT_EQ(opt_.best(loc, Side::kSell), base_.best(loc, Side::kSell)) << "op " << i;
      ASSERT_EQ(opt_.flows(loc), base_.flows(loc)) << "op " << i;
      ASSERT_EQ(opt_.flows(loc).open(), opt_.open_shares(loc)) << "share conservation, op " << i;
      ASSERT_EQ(base_.flows(loc).open(), base_.open_shares(loc)) << "share conservation, op " << i;
    }
  }

  [[nodiscard]] const std::array<std::uint64_t, static_cast<std::size_t>(Status::kCount)>& statuses() const {
    return status_;
  }

 private:
  OrderRef new_ref_() { return next_ref_++; }
  OrderRef new_ref() {
    // 1 in 25: reuse a live ref (duplicate add).
    if (!live_.empty() && rng_() % 25 == 0) return pick_ref();
    return new_ref_();
  }

  // A live ref, or 1 in 20 times a ref that is not live.
  OrderRef pick_ref() {
    if (live_.empty() || rng_() % 20 == 0) return next_ref_ + 1'000'000 + rng_() % 1000;
    return live_[rng_() % live_.size()];
  }

  std::pair<OrderRef, std::uint32_t> pick_reduce() {
    const OrderRef ref = pick_ref();
    auto it = shares_.find(ref);
    const std::uint32_t have = it == shares_.end() ? 100 : it->second;
    const unsigned r = static_cast<unsigned>(rng_() % 10);
    std::uint32_t n;
    if (r == 0) n = have;            // to zero: order leaves the book
    else if (r == 1) n = have + 1;   // too many
    else if (r == 2) n = 0;          // no-op
    else n = 1 + static_cast<std::uint32_t>(rng_() % have);
    return {ref, n};
  }

  // Prices cluster in a 20-tick band so levels are shared. Bids sit slightly below asks,
  // but the bands overlap, so crossed books happen too: the book must not care.
  Price4 price_near(Side side) {
    const Price4 mid = 100'0000;
    const auto tick = static_cast<Price4>(rng_() % 20) * 100;
    return side == Side::kBuy ? mid - tick + 500 : mid + tick - 500;
  }

  void track(OrderRef ref, std::uint32_t shares) {
    pos_[ref] = live_.size();
    live_.push_back(ref);
    shares_[ref] = shares;
  }
  void untrack(OrderRef ref) {
    const std::size_t i = pos_.at(ref);
    pos_[live_.back()] = i;
    live_[i] = live_.back();
    live_.pop_back();
    pos_.erase(ref);
    shares_.erase(ref);
  }
  void reduce(OrderRef ref, std::uint32_t n) {
    auto it = shares_.find(ref);
    if (it == shares_.end()) return;
    it->second -= n;
    if (it->second == 0) untrack(ref);
  }

  std::mt19937_64 rng_;
  OrderBooks opt_;
  baseline::OrderBooks base_;
  OrderRef next_ref_ = 1;
  std::vector<OrderRef> live_;
  std::unordered_map<OrderRef, std::size_t> pos_;
  std::unordered_map<OrderRef, std::uint32_t> shares_;
  std::array<std::uint64_t, static_cast<std::size_t>(Status::kCount)> status_{};
};

class BookProperty : public ::testing::TestWithParam<std::uint64_t> {};

TEST_P(BookProperty, OptimizedMatchesBaselineAfterEveryOp) {
  Lockstep t(GetParam());
  for (int i = 0; i < 20'000; ++i) {
    t.step(i);
    if (::testing::Test::HasFatalFailure()) return;
  }
  // The generator must actually exercise every outcome the two books share.
  const auto& s = t.statuses();
  for (Status st : {Status::kOk, Status::kDuplicateRef, Status::kUnknownRef, Status::kTooManyShares,
                    Status::kBadShares}) {
    EXPECT_GT(s[static_cast<std::size_t>(st)], 0u) << "never produced " << to_string(st);
  }
}

INSTANTIATE_TEST_SUITE_P(Seeds, BookProperty, ::testing::Values(1u, 2u, 3u, 4u, 5u, 0xBADC0DEu, 20261212u));

}  // namespace
