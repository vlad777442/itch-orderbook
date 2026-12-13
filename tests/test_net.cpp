// MoldUDP64 framing, A/B arbitration under seeded faults, gap repair, resync.

#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <vector>

#include "net/arbiter.hpp"
#include "net/fault.hpp"
#include "net/moldudp64.hpp"

namespace {

using namespace net;
using Bytes = std::vector<std::uint8_t>;

const Session kSession = {'S', 'E', 'S', 'S', 'I', 'O', 'N', '0', '0', '1'};

// Message seq has an 8-byte body prefix holding seq, then 0..40 bytes of padding derived
// from seq, so content can be checked on delivery.
Bytes message(std::uint64_t seq) {
  Bytes b(8 + seq % 41);
  store_be64(b.data(), seq);
  for (std::size_t i = 8; i < b.size(); ++i) b[i] = static_cast<std::uint8_t>(seq * 31 + i);
  return b;
}

// Packets covering [first, last], up to max_msgs messages and kMaxPacket bytes each.
std::vector<Bytes> packetize(std::uint64_t first, std::uint64_t last, std::mt19937_64& rng, unsigned max_msgs = 30) {
  std::vector<Bytes> out;
  std::uint64_t seq = first;
  while (seq <= last) {
    Bytes pkt(kMaxPacket);
    PacketBuilder pb(pkt.data(), pkt.size(), kSession, seq);
    const unsigned want = 1 + static_cast<unsigned>(rng() % max_msgs);
    while (seq <= last && pb.count() < want) {
      const Bytes m = message(seq);
      Bytes frame(2 + m.size());
      store_be16(frame.data(), static_cast<std::uint16_t>(m.size()));
      std::copy(m.begin(), m.end(), frame.begin() + 2);
      if (!pb.add_frame(frame.data(), frame.size())) break;
      ++seq;
    }
    pkt.resize(pb.finish());
    out.push_back(std::move(pkt));
  }
  return out;
}

Bytes control(std::uint64_t seq, std::uint16_t count) {
  Bytes p(kHeaderLen);
  write_header(p.data(), kSession, seq, count);
  return p;
}

struct Sink {
  std::uint64_t expect = 1;
  std::uint64_t n = 0;
  bool ok = true;
  void operator()(std::uint64_t seq, const std::uint8_t* body, std::size_t len) {
    const Bytes m = message(seq);
    if (seq != expect || len != m.size() || !std::equal(m.begin(), m.end(), body)) ok = false;
    expect = seq + 1;
    ++n;
  }
};

void feed(Arbiter& a, const Bytes& pkt, Sink& sink) {
  const std::uint32_t b = a.acquire();
  ASSERT_NE(b, Arbiter::kNoBuffer);
  std::memcpy(a.data(b), pkt.data(), pkt.size());
  a.on_packet(b, pkt.size(), sink);
}

// ------------------------------------------------------------------ framing

TEST(MoldUdp64, HeaderAndBlocksRoundTrip) {
  std::mt19937_64 rng(1);
  const auto pkts = packetize(100, 140, rng, 50);
  std::uint64_t next = 100;
  for (const Bytes& p : pkts) {
    const auto h = read_header(p.data(), p.size());
    ASSERT_TRUE(h);
    EXPECT_EQ(h->session, kSession);
    EXPECT_EQ(h->seq, next);
    EXPECT_LE(p.size(), kMaxPacket);
    EXPECT_TRUE(for_each_message(*h, p.data(), p.size(), [&](std::uint64_t seq, const std::uint8_t* b, std::size_t n) {
      const Bytes m = message(seq);
      EXPECT_EQ(seq, next++);
      EXPECT_EQ(Bytes(b, b + n), m);
    }));
  }
  EXPECT_EQ(next, 141u);

  // Truncated: blocks that fit are visited, then failure is reported.
  Bytes cut = pkts[0];
  cut.resize(cut.size() - 1);
  const auto h = read_header(cut.data(), cut.size());
  int visited = 0;
  EXPECT_FALSE(for_each_message(*h, cut.data(), cut.size(), [&](auto...) { ++visited; }));
  EXPECT_EQ(visited, h->count - 1);
  EXPECT_FALSE(read_header(cut.data(), 19));
}

// ------------------------------------------------------------------ arbiter

TEST(Arbiter, InOrderSingleLine) {
  Arbiter a(1 << 10, 1 << 10);
  Sink sink;
  std::mt19937_64 rng(2);
  for (const Bytes& p : packetize(1, 5000, rng)) feed(a, p, sink);
  EXPECT_TRUE(sink.ok);
  EXPECT_EQ(sink.n, 5000u);
  EXPECT_EQ(a.next_expected(), 5001u);
  EXPECT_EQ(a.stats().held, 0u);
  EXPECT_EQ(a.free_buffers(), std::size_t{1} << 10);
}

TEST(Arbiter, DuplicateLinesDeliverOnce) {
  Arbiter a(1 << 10, 1 << 10);
  Sink sink;
  std::mt19937_64 rng(3);
  const auto pkts = packetize(1, 3000, rng);
  for (const Bytes& p : pkts) {
    feed(a, p, sink);  // line A
    feed(a, p, sink);  // line B
  }
  EXPECT_TRUE(sink.ok);
  EXPECT_EQ(sink.n, 3000u);
  EXPECT_EQ(a.stats().duplicates, 3000u);
}

TEST(Arbiter, HoldsOutOfOrderAndDrainsWhenGapFills) {
  Arbiter a(1 << 10, 1 << 10);
  Sink sink;
  std::mt19937_64 rng(4);
  const auto pkts = packetize(1, 100, rng, 10);
  ASSERT_GE(pkts.size(), 3u);
  feed(a, pkts[0], sink);
  for (std::size_t i = 2; i < pkts.size(); ++i) feed(a, pkts[i], sink);  // pkts[1] missing
  const auto h1 = read_header(pkts[1].data(), pkts[1].size());
  EXPECT_EQ(a.next_expected(), h1->seq);
  const Gap g = a.gap();
  EXPECT_EQ(g.from, h1->seq);
  EXPECT_EQ(g.to, h1->seq + h1->count);
  feed(a, pkts[1], sink);
  EXPECT_TRUE(sink.ok);
  EXPECT_EQ(sink.n, 100u);
  EXPECT_EQ(a.gap().from, a.gap().to);
  EXPECT_EQ(a.held_now(), 0u);
  EXPECT_EQ(a.free_buffers(), std::size_t{1} << 10);
}

TEST(Arbiter, TailGapAnnouncedByHeartbeat) {
  Arbiter a(1 << 10, 1 << 10);
  Sink sink;
  std::mt19937_64 rng(5);
  const auto pkts = packetize(1, 50, rng, 10);
  for (std::size_t i = 0; i + 1 < pkts.size(); ++i) feed(a, pkts[i], sink);  // last packet lost
  feed(a, control(51, kEndOfSession), sink);
  EXPECT_FALSE(a.ended());
  const Gap g = a.gap();
  EXPECT_LT(g.from, g.to);
  EXPECT_EQ(g.to, 51u);
  feed(a, pkts.back(), sink);
  EXPECT_TRUE(a.ended());
  EXPECT_EQ(sink.n, 50u);
}

TEST(Arbiter, OverflowAndResync) {
  Arbiter a(16, 64);
  Sink sink;
  std::mt19937_64 rng(6);
  const auto pkts = packetize(1, 200, rng, 1);  // one message per packet
  feed(a, pkts[0], sink);                       // seq 1 delivered
  for (std::size_t i = 4; i < 30; ++i) feed(a, pkts[i], sink);  // seqs 5..30; window covers 2..17
  EXPECT_EQ(a.stats().overflow, 30u - 17u);
  EXPECT_EQ(a.held_now(), 13u);  // 5..17

  // A snapshot as of seq 9 arrives: 10..17 are delivered from the window, the rest dropped.
  sink.expect = 10;
  a.resync(9, sink);
  EXPECT_TRUE(sink.ok);
  EXPECT_EQ(a.next_expected(), 18u);
  EXPECT_EQ(a.held_now(), 0u);
  EXPECT_EQ(a.free_buffers(), 64u);
}

TEST(Arbiter, ResyncFarAheadSweepsWindow) {
  Arbiter a(16, 64);
  Sink sink;
  std::mt19937_64 rng(7);
  const auto pkts = packetize(1, 100, rng, 1);
  feed(a, pkts[0], sink);
  for (std::size_t i = 3; i < 12; ++i) feed(a, pkts[i], sink);  // held 4..12
  sink.expect = 51;
  a.resync(50, sink);  // far beyond everything held
  EXPECT_EQ(a.held_now(), 0u);
  EXPECT_EQ(a.next_expected(), 51u);
  EXPECT_EQ(a.free_buffers(), 64u);
  for (std::size_t i = 50; i < 100; ++i) feed(a, pkts[i], sink);
  EXPECT_TRUE(sink.ok);
  EXPECT_EQ(a.next_expected(), 101u);
}

TEST(Arbiter, DrainBudgetReleasesBacklogInSteps) {
  Arbiter a(1 << 10, 1 << 10);
  a.set_drain_budget(10);
  Sink sink;
  std::mt19937_64 rng(9);
  const auto pkts = packetize(1, 100, rng, 1);
  for (std::size_t i = 1; i < 100; ++i) feed(a, pkts[i], sink);  // 2..100 held
  EXPECT_EQ(a.gap().from, 1u);
  EXPECT_EQ(a.gap().to, 2u);
  feed(a, pkts[0], sink);  // 1 in order + 10 from the window
  EXPECT_EQ(sink.n, 11u);
  EXPECT_TRUE(a.backlog());
  EXPECT_EQ(a.gap().from, a.gap().to) << "a pending backlog is not a gap";
  feed(a, pkts[11], sink);  // duplicate of a held message while backlogged
  feed(a, pkts[12], sink);  // seq 13 is held: duplicate
  int pumps = 0;
  while (a.backlog()) {
    a.pump(sink);
    ++pumps;
  }
  EXPECT_EQ(pumps, 9);
  EXPECT_TRUE(sink.ok);
  EXPECT_EQ(sink.n, 100u);
  EXPECT_EQ(a.free_buffers(), std::size_t{1} << 10);
}

TEST(Arbiter, PausedHoldsEvenInOrderMessages) {
  Arbiter a(1 << 10, 1 << 10);
  Sink sink;
  std::mt19937_64 rng(10);
  const auto pkts = packetize(1, 50, rng, 1);
  for (std::size_t i = 0; i < 10; ++i) feed(a, pkts[i], sink);
  a.set_paused(true);
  for (std::size_t i = 10; i < 30; ++i) feed(a, pkts[i], sink);
  EXPECT_EQ(sink.n, 10u);
  EXPECT_EQ(a.held_now(), 20u);
  a.pump(sink);
  EXPECT_EQ(sink.n, 10u);
  // Snapshot as of 15 loaded: resume.
  a.set_paused(false);
  sink.expect = 16;
  a.resync(15, sink);
  for (std::size_t i = 30; i < 50; ++i) feed(a, pkts[i], sink);
  EXPECT_TRUE(sink.ok);
  EXPECT_EQ(a.next_expected(), 51u);
  EXPECT_EQ(a.free_buffers(), std::size_t{1} << 10);
}

TEST(Arbiter, WrongSessionDropped) {
  Arbiter a(16, 64);
  Sink sink;
  std::mt19937_64 rng(8);
  const auto pkts = packetize(1, 10, rng, 10);
  feed(a, pkts[0], sink);
  Bytes other = pkts.back();
  other[0] = 'X';
  feed(a, other, sink);
  EXPECT_EQ(a.stats().wrong_session, 1u);
}

// Two lines with independent seeded faults, then repair of what both lost via
// "retransmissions" that cover different ranges than the original packets.
class ArbiterFaults : public ::testing::TestWithParam<std::uint64_t> {};

TEST_P(ArbiterFaults, ExactlyOnceInOrderAfterRepair) {
  const std::uint64_t seed = GetParam();
  constexpr std::uint64_t kN = 50'000;
  std::mt19937_64 rng(seed);
  const auto pkts = packetize(1, kN, rng);

  FaultConfig fa{0.05, 0.05, 0.05, 8, seed * 2 + 1};
  FaultConfig fb{0.05, 0.05, 0.05, 8, seed * 2 + 2};
  FaultInjector ia(fa), ib(fb);
  Arbiter a(1 << 14, (1 << 14) + 64);
  const bool budgeted = seed % 2 == 0;  // even seeds: small drain budget, pumped per packet
  if (budgeted) a.set_drain_budget(5);
  Sink sink;
  auto send = [&](const std::uint8_t* p, std::size_t n) {
    feed(a, Bytes(p, p + n), sink);
    if (budgeted) a.pump(sink);
  };
  for (const Bytes& p : pkts) {
    ia.submit(p.data(), p.size(), send);
    ib.submit(p.data(), p.size(), send);
  }
  ia.flush(send);
  ib.flush(send);
  feed(a, control(kN + 1, kEndOfSession), sink);
  ASSERT_TRUE(sink.ok);
  EXPECT_GT(a.stats().duplicates, 0u);
  EXPECT_GT(a.stats().held, 0u);

  int repairs = 0;
  while (a.backlog()) a.pump(sink);
  while (!a.ended()) {
    const Gap g = a.gap();
    ASSERT_LT(g.from, g.to);
    std::mt19937_64 r2(seed + static_cast<std::uint64_t>(repairs));
    for (const Bytes& p : packetize(g.from, g.to - 1, r2, 7)) feed(a, p, sink);
    while (a.backlog()) a.pump(sink);
    ASSERT_LT(++repairs, 100'000);
  }
  EXPECT_TRUE(sink.ok);
  EXPECT_EQ(sink.n, kN);
  EXPECT_EQ(a.held_now(), 0u);
  EXPECT_EQ(a.free_buffers(), (std::size_t{1} << 14) + 64) << "buffer leak";
  // With 5% drop per line, ~0.25% of packets are lost on both: repairs must have happened.
  EXPECT_GT(repairs, 0);
}

INSTANTIATE_TEST_SUITE_P(Seeds, ArbiterFaults, ::testing::Values(1u, 2u, 3u, 42u, 20261212u));

// ------------------------------------------------------------------ fault injector

TEST(FaultInjector, DeterministicBySeedAndRoughlyAtRate) {
  auto run = [](std::uint64_t seed) {
    FaultInjector f(FaultConfig{0.01, 0.02, 0.03, 4, seed});
    std::vector<std::uint64_t> out;
    for (std::uint64_t i = 0; i < 100'000; ++i) {
      std::uint8_t b[8];
      store_be64(b, i);
      f.submit(b, 8, [&](const std::uint8_t* p, std::size_t) { out.push_back(itch::load_be64(p)); });
    }
    f.flush([&](const std::uint8_t* p, std::size_t) { out.push_back(itch::load_be64(p)); });
    return std::make_pair(out, f.stats());
  };
  const auto [a, sa] = run(7);
  const auto [b, sb] = run(7);
  const auto [c, sc] = run(8);
  EXPECT_EQ(a, b);
  EXPECT_NE(a, c);
  EXPECT_NEAR(static_cast<double>(sa.dropped), 1000, 150);
  EXPECT_NEAR(static_cast<double>(sa.reordered), 0.99 * 2000, 200);
  EXPECT_EQ(sa.sent, sa.in - sa.dropped + sa.duplicated);
  EXPECT_EQ(a.size(), sa.sent);
  // Reordered packets arrive late, but by at most reorder_depth positions.
  std::size_t late = 0;
  for (std::size_t i = 1; i < a.size(); ++i) late += a[i] < a[i - 1];
  EXPECT_GT(late, 0u);
}

}  // namespace
