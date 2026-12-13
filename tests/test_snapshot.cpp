// Snapshot round trip: take a snapshot mid-stream, restore it into a fresh feed, then
// continue both with the same messages. Books, trading state and hashes must stay identical.

#include <gtest/gtest.h>

#include <memory>
#include <random>
#include <unordered_map>
#include <vector>

#include "book/feed.hpp"
#include "book/hash.hpp"
#include "book/order_book.hpp"
#include "book_print.hpp"
#include "itch/parser.hpp"
#include "itch_builder.hpp"
#include "net/snapshot.hpp"

namespace {

using namespace book;
namespace t = itch::test;
using Bytes = std::vector<std::uint8_t>;

constexpr Locate kLocs[] = {1, 2, 7, 65535};

// Random but valid ITCH flow over a few symbols, including state changes.
class Flow {
 public:
  explicit Flow(std::uint64_t seed) : rng_(seed) {}

  Bytes header() {
    Bytes s;
    t::append_frame(s, t::system_event({}, 'O'));
    for (Locate l : kLocs) {
      t::append_frame(s, t::stock_directory({l, 0, 0}, "SYM" + std::to_string(l), 'Q', 'N', 100, 'N', 'C', "Z", 'P', 'N',
                                            'N', '1', 'N', 0, 'N'));
      t::append_frame(s, t::trading_action({l, 0, 0}, "S", 'T', ""));
    }
    t::append_frame(s, t::system_event({}, 'Q'));
    return s;
  }

  // One message, appended to `out`.
  void next(Bytes& out) {
    const unsigned r = static_cast<unsigned>(rng_() % 100);
    const Locate loc = kLocs[rng_() % std::size(kLocs)];
    const t::Header h{loc, 0, ++ts_};
    if (live_.empty() || r < 45) {
      const OrderRef ref = next_ref_++;
      const char side = rng_() % 2 ? 'B' : 'S';
      const auto px = static_cast<std::uint32_t>(side == 'B' ? 99'0000 - (rng_() % 10) * 100 : 101'0000 + (rng_() % 10) * 100);
      const auto sh = static_cast<std::uint32_t>(1 + rng_() % 500);
      t::append_frame(out, t::add_order(h, ref, side, sh, "S", px));
      track(ref, loc, sh);
    } else if (r < 75) {
      const auto [ref, l] = pick();
      t::append_frame(out, t::order_delete({l, 0, ++ts_}, ref));
      untrack(ref);
    } else if (r < 85) {
      const auto [ref, l] = pick();
      const OrderRef nr = next_ref_++;
      const auto sh = static_cast<std::uint32_t>(1 + rng_() % 500);
      t::append_frame(out, t::order_replace({l, 0, ++ts_}, ref, nr, sh, 100'0000 - static_cast<std::uint32_t>(rng_() % 5) * 100));
      untrack(ref);
      track(nr, l, sh);
    } else if (r < 97) {
      const auto [ref, l] = pick();
      const std::uint32_t have = shares_[ref];
      const auto n = static_cast<std::uint32_t>(1 + rng_() % have);
      if (r < 91) t::append_frame(out, t::order_executed({l, 0, ++ts_}, ref, n, 1));
      else t::append_frame(out, t::order_cancel({l, 0, ++ts_}, ref, n));
      if ((shares_[ref] -= n) == 0) untrack(ref);
    } else {
      // Halt or resume a symbol (exercises trading state and settling in the snapshot).
      t::append_frame(out, t::trading_action(h, "S", rng_() % 2 ? 'H' : 'T', ""));
    }
  }

 private:
  void track(OrderRef r, Locate l, std::uint32_t sh) {
    pos_[r] = live_.size();
    live_.push_back({r, l});
    shares_[r] = sh;
  }
  void untrack(OrderRef r) {
    const std::size_t i = pos_.at(r);
    pos_[live_.back().first] = i;
    live_[i] = live_.back();
    live_.pop_back();
    pos_.erase(r);
    shares_.erase(r);
  }
  std::pair<OrderRef, Locate> pick() { return live_[rng_() % live_.size()]; }

  std::mt19937_64 rng_;
  std::uint64_t ts_ = 0;
  OrderRef next_ref_ = 1;
  std::vector<std::pair<OrderRef, Locate>> live_;
  std::unordered_map<OrderRef, std::size_t> pos_;
  std::unordered_map<OrderRef, std::uint32_t> shares_;
};

void expect_same(Feed<OrderBooks>& a, Feed<OrderBooks>& b, const char* when) {
  for (Locate l : kLocs) {
    ASSERT_EQ(a.books().snapshot(l), b.books().snapshot(l)) << when << " locate " << l;
    EXPECT_EQ(book_hash(a.books().snapshot(l)), book_hash(b.books().snapshot(l)));
    EXPECT_EQ(book_hash_live(a.books(), l), book_hash(a.books().snapshot(l))) << "live hash differs";
    EXPECT_EQ(book_hash_live(b.books(), l), book_hash(b.books().snapshot(l))) << "live hash differs";
    EXPECT_EQ(a.trading_state(l), b.trading_state(l)) << when;
    EXPECT_EQ(a.continuous(l), b.continuous(l)) << when;
    EXPECT_EQ(a.books().stock(l), b.books().stock(l));
    EXPECT_EQ(b.books().flows(l).open(), b.books().open_shares(l)) << "conservation after restore";
  }
  EXPECT_EQ(a.books().live_orders(), b.books().live_orders());
  EXPECT_EQ(a.market_hours(), b.market_hours());
  EXPECT_EQ(a.system_event(), b.system_event());
}

class SnapshotRoundTrip : public ::testing::TestWithParam<std::uint64_t> {};

TEST_P(SnapshotRoundTrip, RestoredFeedTracksOriginal) {
  Flow flow(GetParam());
  auto ba = std::make_unique<OrderBooks>(BookConfig{1 << 14, 8});
  auto bb = std::make_unique<OrderBooks>(BookConfig{1 << 14, 8});
  Feed<OrderBooks> fa(*ba), fb(*bb);

  // Give B some unrelated state first: the restore must wipe it.
  Bytes junk;
  t::append_frame(junk, t::add_order({1, 0, 0}, 999'999, 'B', 5, "S", 1));
  itch::parse_stream(junk.data(), junk.size(), fb);

  Bytes before = flow.header();
  for (int i = 0; i < 5000; ++i) flow.next(before);
  itch::parse_stream(before.data(), before.size(), fa);

  const std::vector<std::uint8_t> snap = net::encode_snapshot(4242, fa, *ba);
  net::SnapshotInfo info;
  if (GetParam() % 2 == 0) {
    // Load in small steps, as the receiver does.
    net::SnapshotLoader l;
    ASSERT_EQ(l.begin(snap.data(), snap.size(), fb), "");
    int steps = 1;
    while (!l.step(7)) ++steps;
    ASSERT_EQ(l.error(), "");
    EXPECT_GT(steps, 100);
    info = l.info();
  } else {
    ASSERT_EQ(net::apply_snapshot(snap.data(), snap.size(), fb, &info), "");
  }
  EXPECT_EQ(info.seq, 4242u);
  EXPECT_EQ(info.orders, ba->live_orders());
  expect_same(fa, fb, "after restore");

  Bytes after;
  for (int i = 0; i < 5000; ++i) flow.next(after);
  itch::parse_stream(after.data(), after.size(), fa);
  itch::parse_stream(after.data(), after.size(), fb);
  expect_same(fa, fb, "after continuing");
  EXPECT_EQ(fb.stats().failed(), 0u);
}

INSTANTIATE_TEST_SUITE_P(Seeds, SnapshotRoundTrip, ::testing::Values(1u, 2u, 3u, 77u));

TEST(Snapshot, CorruptOrTruncatedIsRejectedWithoutChange) {
  Flow flow(9);
  auto ba = std::make_unique<OrderBooks>(BookConfig{1 << 12, 8});
  Feed<OrderBooks> fa(*ba);
  Bytes s = flow.header();
  for (int i = 0; i < 500; ++i) flow.next(s);
  itch::parse_stream(s.data(), s.size(), fa);
  const auto snap = net::encode_snapshot(1, fa, *ba);

  auto bb = std::make_unique<OrderBooks>(BookConfig{1 << 12, 8});
  Feed<OrderBooks> fb(*bb);
  ASSERT_EQ(bb->add(5, 1, Side::kBuy, 10, 10), Status::kOk);
  const BookSnap before = bb->snapshot(1);

  auto bad = snap;
  bad[bad.size() / 2] ^= 0x40;
  EXPECT_EQ(net::apply_snapshot(bad.data(), bad.size(), fb), "checksum mismatch");
  EXPECT_EQ(net::apply_snapshot(snap.data(), snap.size() - 1, fb), "length mismatch");
  EXPECT_EQ(net::apply_snapshot(snap.data(), 10, fb), "snapshot too short");
  auto magic = snap;
  magic[0] = 'X';
  EXPECT_EQ(net::apply_snapshot(magic.data(), magic.size(), fb), "bad magic");
  EXPECT_EQ(bb->snapshot(1), before);
  EXPECT_EQ(bb->live_orders(), 1u);
}

TEST(Snapshot, EmptyBook) {
  auto ba = std::make_unique<OrderBooks>(BookConfig{64, 4});
  Feed<OrderBooks> fa(*ba);
  const auto snap = net::encode_snapshot(0, fa, *ba);
  EXPECT_EQ(snap.size(), net::kSnapHeader + 8);
  auto bb = std::make_unique<OrderBooks>(BookConfig{64, 4});
  Feed<OrderBooks> fb(*bb);
  EXPECT_EQ(net::apply_snapshot(snap.data(), snap.size(), fb), "");
  EXPECT_EQ(bb->live_orders(), 0u);
}

}  // namespace

namespace {
TEST(OrderBooksReset, ReturnsEverySlotAndEmptiesMap) {
  constexpr std::size_t kCap = 1000;
  auto b = std::make_unique<book::OrderBooks>(book::BookConfig{kCap, 4});
  for (int round = 0; round < 3; ++round) {
    for (std::size_t i = 0; i < kCap; ++i) {
      const auto loc = static_cast<book::Locate>(1 + i % 7);
      const auto side = i % 2 ? book::Side::kBuy : book::Side::kSell;
      const auto px = static_cast<std::uint32_t>(side == book::Side::kBuy ? 1000 - i % 13 : 2000 + i % 11);
      ASSERT_EQ(b->add(round * 10'000 + i + 1, loc, side, 10, px), book::Status::kOk) << round << " " << i;
    }
    EXPECT_EQ(b->add(999'999, 1, book::Side::kBuy, 1, 1), book::Status::kFull);
    // Some churn so free-list order differs from slab order.
    for (std::size_t i = 0; i < kCap; i += 3) ASSERT_EQ(b->remove(round * 10'000 + i + 1), book::Status::kOk);
    if (round == 1) {
      std::size_t loc = 0;
      int steps = 0;
      while (loc < book::kMaxLocates) {
        b->reset_step(loc, 5);
        ++steps;
      }
      EXPECT_GT(steps, 100);
    } else {
      b->reset();
    }
    EXPECT_EQ(b->live_orders(), 0u);
    for (book::Locate l = 1; l <= 7; ++l) {
      EXPECT_TRUE(b->snapshot(l).bids.empty());
      EXPECT_TRUE(b->snapshot(l).asks.empty());
    }
    EXPECT_EQ(b->remove(round * 10'000 + 2), book::Status::kUnknownRef);
  }
}
}  // namespace
