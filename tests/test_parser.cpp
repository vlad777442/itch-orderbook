// Dispatch, error handling and length-prefixed framing, including a seeded randomized
// round-trip of every message type through encode -> frame -> parse_stream.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "itch/parser.hpp"
#include "itch_builder.hpp"

namespace {

using namespace itch;
using test::Header;
using Bytes = std::vector<std::uint8_t>;

// ------------------------------------------------------------------ dispatch rules

struct ErrorLog {
  std::vector<ParseError> errors;
  int adds = 0;
  void on(const AddOrder&) { ++adds; }
  void on_error(ParseError e, const std::uint8_t*, std::size_t) { errors.push_back(e); }
};

TEST(Dispatch, UnknownTypeIsReported) {
  Bytes body(20, 0);
  body[0] = 'Z';
  ErrorLog h;
  EXPECT_FALSE(dispatch(body.data(), body.size(), h));
  ASSERT_EQ(h.errors.size(), 1u);
  EXPECT_EQ(h.errors[0], ParseError::kUnknownType);
}

TEST(Dispatch, WrongLengthIsReported) {
  Bytes body = test::add_order({}, 1, 'B', 1, "X", 1);
  ErrorLog h;
  EXPECT_FALSE(dispatch(body.data(), body.size() - 1, h));  // short
  body.push_back(0);
  EXPECT_FALSE(dispatch(body.data(), body.size(), h));  // long
  EXPECT_FALSE(dispatch(body.data(), 0, h));            // empty
  EXPECT_EQ(h.adds, 0);
  EXPECT_EQ(h.errors, (std::vector<ParseError>{ParseError::kBadLength, ParseError::kBadLength, ParseError::kBadLength}));
}

TEST(Dispatch, HandlerWithoutOverloadSkipsType) {
  const Bytes body = test::order_delete({}, 5);
  ErrorLog h;  // has no on(OrderDelete)
  EXPECT_TRUE(dispatch(body.data(), body.size(), h));
  EXPECT_EQ(h.adds, 0);
  EXPECT_TRUE(h.errors.empty());
}

TEST(Dispatch, DerivedMessagesFallBackToBaseOverload) {
  struct BaseOnly {
    int adds = 0, execs = 0;
    void on(const AddOrder&) { ++adds; }
    void on(const OrderExecuted&) { ++execs; }
  } base;
  const Bytes f = test::add_order_mpid({}, 1, 'B', 1, "X", 1, "MPID");
  const Bytes c = test::order_executed_price({}, 1, 1, 1, 'Y', 1);
  EXPECT_TRUE(dispatch(f.data(), f.size(), base));
  EXPECT_TRUE(dispatch(c.data(), c.size(), base));
  EXPECT_EQ(base.adds, 1);
  EXPECT_EQ(base.execs, 1);

  struct Exact {
    int adds = 0, mpid_adds = 0;
    void on(const AddOrder&) { ++adds; }
    void on(const AddOrderMpid&) { ++mpid_adds; }
  } exact;
  EXPECT_TRUE(dispatch(f.data(), f.size(), exact));
  EXPECT_EQ(exact.adds, 0);
  EXPECT_EQ(exact.mpid_adds, 1);
}

// ------------------------------------------------------------------ framing

struct TypeLog {
  std::string types;
  int errors = 0;
  template <class M>
  void on(const M&) {
    types.push_back(M::kType);
  }
  void on_error(ParseError, const std::uint8_t*, std::size_t) { ++errors; }
};

TEST(Stream, WalksFramesAndStopsAtPartialFrame) {
  Bytes buf;
  test::append_frame(buf, test::system_event({}, 'O'));
  test::append_frame(buf, test::add_order({}, 1, 'B', 100, "AAPL", 1));
  test::append_frame(buf, test::order_delete({}, 1));
  const std::size_t whole = buf.size();
  test::append_frame(buf, test::order_cancel({}, 2, 3));

  for (std::size_t cut = whole; cut < buf.size(); ++cut) {
    TypeLog h;
    const StreamResult r = parse_stream(buf.data(), cut, h);
    EXPECT_EQ(r.consumed, whole) << "cut=" << cut;
    EXPECT_EQ(r.messages, 3u);
    EXPECT_EQ(h.types, "SAD");
  }
  TypeLog h;
  const StreamResult r = parse_stream(buf.data(), buf.size(), h);
  EXPECT_EQ(r.consumed, buf.size());
  EXPECT_EQ(h.types, "SADX");
}

TEST(Stream, EmptyAndTinyBuffers) {
  TypeLog h;
  EXPECT_EQ(parse_stream(nullptr, 0, h).consumed, 0u);
  const std::uint8_t one[1] = {0};
  EXPECT_EQ(parse_stream(one, 1, h).consumed, 0u);
  EXPECT_TRUE(h.types.empty());
}

TEST(Stream, BadFramesAreSkippedNotFatal) {
  Bytes buf;
  test::append_frame(buf, test::add_order({}, 1, 'B', 100, "AAPL", 1));
  Bytes junk(17, 0xEE);
  junk[0] = '?';
  test::append_frame(buf, junk);                                          // unknown type
  Bytes short_delete = test::order_delete({}, 9);
  short_delete.pop_back();
  test::append_frame(buf, short_delete);                                  // bad length
  test::append_frame(buf, {});                                            // zero-length frame
  test::append_frame(buf, test::order_delete({}, 1));

  TypeLog h;
  const StreamResult r = parse_stream(buf.data(), buf.size(), h);
  EXPECT_EQ(r.consumed, buf.size());
  EXPECT_EQ(r.messages, 2u);
  EXPECT_EQ(r.errors, 3u);
  EXPECT_EQ(h.errors, 3);
  EXPECT_EQ(h.types, "AD");
}

// ------------------------------------------------------------------ randomized round trip

// One message reduced to comparable numbers: header plus every field in spec order.
// Chars are widened, and alpha fields are packed big-endian into a uint64.
struct Rec {
  char type;
  std::uint16_t locate, tracking;
  std::uint64_t ts;
  std::vector<std::uint64_t> f;
  bool operator==(const Rec&) const = default;
};

std::uint64_t pack(std::string_view s) {
  std::uint64_t v = 0;
  for (char c : s) v = (v << 8) | static_cast<unsigned char>(c);
  return v;
}
std::uint64_t u(char c) { return static_cast<unsigned char>(c); }

// Parser side: decode every field through the view accessors.
struct Extract {
  std::vector<Rec> recs;

  template <class M>
  void on(const M& m) {
    recs.push_back({m.type(), m.stock_locate(), m.tracking_number(), m.timestamp(), fields(m)});
  }

  static std::vector<std::uint64_t> fields(const SystemEvent& m) { return {u(m.event_code())}; }
  static std::vector<std::uint64_t> fields(const StockDirectory& m) {
    return {pack(m.stock()), u(m.market_category()), u(m.financial_status_indicator()), m.round_lot_size(),
            u(m.round_lots_only()), u(m.issue_classification()), pack(m.issue_sub_type()), u(m.authenticity()),
            u(m.short_sale_threshold_indicator()), u(m.ipo_flag()), u(m.luld_reference_price_tier()),
            u(m.etp_flag()), m.etp_leverage_factor(), u(m.inverse_indicator())};
  }
  static std::vector<std::uint64_t> fields(const StockTradingAction& m) {
    return {pack(m.stock()), u(m.trading_state()), pack(m.reason())};
  }
  static std::vector<std::uint64_t> fields(const RegShoRestriction& m) { return {pack(m.stock()), u(m.reg_sho_action())}; }
  static std::vector<std::uint64_t> fields(const MarketParticipantPosition& m) {
    return {pack(m.mpid()), pack(m.stock()), u(m.primary_market_maker()), u(m.market_maker_mode()),
            u(m.market_participant_state())};
  }
  static std::vector<std::uint64_t> fields(const MwcbDeclineLevel& m) { return {m.level1(), m.level2(), m.level3()}; }
  static std::vector<std::uint64_t> fields(const MwcbStatus& m) { return {u(m.breached_level())}; }
  static std::vector<std::uint64_t> fields(const IpoQuotingPeriodUpdate& m) {
    return {pack(m.stock()), m.ipo_quotation_release_time(), u(m.ipo_quotation_release_qualifier()), m.ipo_price()};
  }
  static std::vector<std::uint64_t> fields(const LuldAuctionCollar& m) {
    return {pack(m.stock()), m.auction_collar_reference_price(), m.upper_auction_collar_price(),
            m.lower_auction_collar_price(), m.auction_collar_extension()};
  }
  static std::vector<std::uint64_t> fields(const OperationalHalt& m) {
    return {pack(m.stock()), u(m.market_code()), u(m.operational_halt_action())};
  }
  static std::vector<std::uint64_t> fields(const AddOrderMpid& m) {
    return {m.order_ref(), u(m.side()), m.shares(), pack(m.stock()), m.price(), pack(m.attribution())};
  }
  static std::vector<std::uint64_t> fields(const AddOrder& m) {
    return {m.order_ref(), u(m.side()), m.shares(), pack(m.stock()), m.price()};
  }
  static std::vector<std::uint64_t> fields(const OrderExecutedWithPrice& m) {
    return {m.order_ref(), m.executed_shares(), m.match_number(), u(m.printable()), m.execution_price()};
  }
  static std::vector<std::uint64_t> fields(const OrderExecuted& m) {
    return {m.order_ref(), m.executed_shares(), m.match_number()};
  }
  static std::vector<std::uint64_t> fields(const OrderCancel& m) { return {m.order_ref(), m.cancelled_shares()}; }
  static std::vector<std::uint64_t> fields(const OrderDelete& m) { return {m.order_ref()}; }
  static std::vector<std::uint64_t> fields(const OrderReplace& m) {
    return {m.original_order_ref(), m.new_order_ref(), m.shares(), m.price()};
  }
  static std::vector<std::uint64_t> fields(const Trade& m) {
    return {m.order_ref(), u(m.side()), m.shares(), pack(m.stock()), m.price(), m.match_number()};
  }
  static std::vector<std::uint64_t> fields(const CrossTrade& m) {
    return {m.shares(), pack(m.stock()), m.cross_price(), m.match_number(), u(m.cross_type())};
  }
  static std::vector<std::uint64_t> fields(const BrokenTrade& m) { return {m.match_number()}; }
  static std::vector<std::uint64_t> fields(const Noii& m) {
    return {m.paired_shares(), m.imbalance_shares(), u(m.imbalance_direction()), pack(m.stock()), m.far_price(),
            m.near_price(), m.current_reference_price(), u(m.cross_type()), u(m.price_variation_indicator())};
  }
  static std::vector<std::uint64_t> fields(const RetailPriceImprovement& m) {
    return {pack(m.stock()), u(m.interest_flag())};
  }
  static std::vector<std::uint64_t> fields(const DirectListingPriceDiscovery& m) {
    return {pack(m.stock()), u(m.open_eligibility_status()), m.minimum_allowable_price(), m.maximum_allowable_price(),
            m.near_execution_price(), m.near_execution_time(), m.lower_price_range_collar(),
            m.upper_price_range_collar()};
  }
};

// Encoder side: random field values, recorded in the same order.
class Gen {
 public:
  explicit Gen(std::uint64_t seed) : rng_(seed) {}

  std::pair<Bytes, Rec> next() {
    const char type = itch::kAllTypes[pick(itch::kAllTypes.size())];
    Header h{static_cast<std::uint16_t>(rng_()), static_cast<std::uint16_t>(rng_()), rng_() & 0xFFFF'FFFF'FFFFull};
    Rec r{type, h.locate, h.tracking, h.timestamp, {}};
    auto c = [&] { char x = letter(); r.f.push_back(u(x)); return x; };
    auto u32 = [&] { auto x = static_cast<std::uint32_t>(rng_()); r.f.push_back(x); return x; };
    auto u64 = [&] { std::uint64_t x = rng_(); r.f.push_back(x); return x; };
    auto a = [&](std::size_t n) { std::string s = alpha(n); r.f.push_back(pack(s)); return s; };

    Bytes b;
    switch (type) {
      case 'S': b = test::system_event(h, c()); break;
      case 'R': {
        auto stock = a(8); auto cat = c(); auto fin = c(); auto lot = u32(); auto rlo = c(); auto ic = c();
        auto sub = a(2); auto auth = c(); auto ssti = c(); auto ipo = c(); auto tier = c(); auto etp = c();
        auto lev = u32(); auto inv = c();
        b = test::stock_directory(h, stock, cat, fin, lot, rlo, ic, sub, auth, ssti, ipo, tier, etp, lev, inv);
        break;
      }
      case 'H': { auto s = a(8); auto st = c(); auto reason = a(4); b = test::trading_action(h, s, st, reason); break; }
      case 'Y': { auto s = a(8); auto x = c(); b = test::reg_sho(h, s, x); break; }
      case 'L': { auto m = a(4); auto s = a(8); auto p = c(); auto mo = c(); auto st = c(); b = test::mp_position(h, m, s, p, mo, st); break; }
      case 'V': { auto l1 = u64(); auto l2 = u64(); auto l3 = u64(); b = test::mwcb_decline(h, l1, l2, l3); break; }
      case 'W': b = test::mwcb_status(h, c()); break;
      case 'K': { auto s = a(8); auto t = u32(); auto q = c(); auto p = u32(); b = test::ipo_update(h, s, t, q, p); break; }
      case 'J': { auto s = a(8); auto p1 = u32(); auto p2 = u32(); auto p3 = u32(); auto e = u32(); b = test::luld_collar(h, s, p1, p2, p3, e); break; }
      case 'h': { auto s = a(8); auto m = c(); auto x = c(); b = test::operational_halt(h, s, m, x); break; }
      case 'A': { auto ref = u64(); auto sd = c(); auto sh = u32(); auto s = a(8); auto p = u32(); b = test::add_order(h, ref, sd, sh, s, p); break; }
      case 'F': { auto ref = u64(); auto sd = c(); auto sh = u32(); auto s = a(8); auto p = u32(); auto m = a(4); b = test::add_order_mpid(h, ref, sd, sh, s, p, m); break; }
      case 'E': { auto ref = u64(); auto sh = u32(); auto mn = u64(); b = test::order_executed(h, ref, sh, mn); break; }
      case 'C': { auto ref = u64(); auto sh = u32(); auto mn = u64(); auto pr = c(); auto p = u32(); b = test::order_executed_price(h, ref, sh, mn, pr, p); break; }
      case 'X': { auto ref = u64(); auto sh = u32(); b = test::order_cancel(h, ref, sh); break; }
      case 'D': b = test::order_delete(h, u64()); break;
      case 'U': { auto o = u64(); auto n = u64(); auto sh = u32(); auto p = u32(); b = test::order_replace(h, o, n, sh, p); break; }
      case 'P': { auto ref = u64(); auto sd = c(); auto sh = u32(); auto s = a(8); auto p = u32(); auto mn = u64(); b = test::trade(h, ref, sd, sh, s, p, mn); break; }
      case 'Q': { auto sh = u64(); auto s = a(8); auto p = u32(); auto mn = u64(); auto ct = c(); b = test::cross_trade(h, sh, s, p, mn, ct); break; }
      case 'B': b = test::broken_trade(h, u64()); break;
      case 'I': {
        auto ps = u64(); auto is = u64(); auto d = c(); auto s = a(8); auto fp = u32(); auto np = u32();
        auto cp = u32(); auto ct = c(); auto pv = c();
        b = test::noii(h, ps, is, d, s, fp, np, cp, ct, pv);
        break;
      }
      case 'N': { auto s = a(8); auto fl = c(); b = test::rpii(h, s, fl); break; }
      case 'O': {
        auto s = a(8); auto el = c(); auto mn = u32(); auto mx = u32(); auto np = u32(); auto nt = u64();
        auto lc = u32(); auto uc = u32();
        b = test::dlcr(h, s, el, mn, mx, np, nt, lc, uc);
        break;
      }
      default: ADD_FAILURE() << "generator missing type " << type;
    }
    EXPECT_EQ(b.size(), itch::kMessageSize[static_cast<unsigned char>(type)]) << "type " << type;
    return {std::move(b), std::move(r)};
  }

  std::size_t pick(std::size_t n) { return std::uniform_int_distribution<std::size_t>(0, n - 1)(rng_); }

 private:
  char letter() { return static_cast<char>('A' + pick(26)); }
  // Random symbol of 1..n letters, space-padded to n, like real alpha fields.
  std::string alpha(std::size_t n) {
    std::string s(1 + pick(n), ' ');
    for (char& ch : s) ch = letter();
    s.resize(n, ' ');
    return s;
  }

  std::mt19937_64 rng_;
};

class RoundTrip : public ::testing::TestWithParam<std::uint64_t> {};

TEST_P(RoundTrip, EveryFieldSurvivesEncodeFrameParse) {
  Gen gen(GetParam());
  Bytes stream;
  std::vector<Rec> expected;
  for (int i = 0; i < 20'000; ++i) {
    auto [body, rec] = gen.next();
    test::append_frame(stream, body);
    expected.push_back(std::move(rec));
  }

  Extract whole;
  const StreamResult r = parse_stream(stream.data(), stream.size(), whole);
  ASSERT_EQ(r.consumed, stream.size());
  ASSERT_EQ(r.errors, 0u);
  ASSERT_EQ(whole.recs.size(), expected.size());
  for (std::size_t i = 0; i < expected.size(); ++i) {
    ASSERT_EQ(whole.recs[i], expected[i]) << "message " << i << " type " << expected[i].type;
  }

  // Feed the same bytes in random-sized chunks, carrying partial frames over as a network
  // reader would. The result must be identical.
  Extract chunked;
  Bytes pending;
  std::size_t off = 0;
  while (off < stream.size()) {
    const std::size_t n = std::min(stream.size() - off, 1 + gen.pick(300));
    pending.insert(pending.end(), stream.begin() + static_cast<std::ptrdiff_t>(off),
                   stream.begin() + static_cast<std::ptrdiff_t>(off + n));
    off += n;
    const StreamResult cr = parse_stream(pending.data(), pending.size(), chunked);
    ASSERT_EQ(cr.errors, 0u);
    pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(cr.consumed));
  }
  EXPECT_TRUE(pending.empty());
  ASSERT_EQ(chunked.recs, expected);

  // The batched walk must dispatch exactly the same messages, for any batch size, and stop
  // at the same partial frame.
  auto batched = [&](auto tag, std::size_t n) {
    constexpr std::size_t B = decltype(tag)::value;
    Extract e;
    const StreamResult br = parse_stream_batched<B>(stream.data(), n, e);
    Extract plain;
    const StreamResult pr = parse_stream(stream.data(), n, plain);
    EXPECT_EQ(br.consumed, pr.consumed) << "B=" << B << " n=" << n;
    EXPECT_EQ(br.messages, pr.messages);
    EXPECT_EQ(e.recs, plain.recs) << "B=" << B;
  };
  for (std::size_t n : {stream.size(), stream.size() - 1, stream.size() / 2 + 3}) {
    batched(std::integral_constant<std::size_t, 1>{}, n);
    batched(std::integral_constant<std::size_t, 7>{}, n);
    batched(std::integral_constant<std::size_t, 16>{}, n);
  }
}

// Prefetch hooks are called for every frame of a batch before any of them is dispatched.
TEST(Stream, BatchedCallsPrefetchHooksBeforeDispatch) {
  Bytes buf;
  for (int i = 0; i < 10; ++i) test::append_frame(buf, test::order_delete({}, static_cast<std::uint64_t>(i)));
  struct Hooks {
    std::string log;
    void prefetch(const std::uint8_t*, std::size_t) { log += 'p'; }
    void prefetch_order(const std::uint8_t*, std::size_t) { log += 'o'; }
    void on(const OrderDelete&) { log += 'D'; }
  } h;
  const StreamResult r = parse_stream_batched<4>(buf.data(), buf.size(), h);
  EXPECT_EQ(r.messages, 10u);
  EXPECT_EQ(h.log, "ppppooooDDDD" "ppppooooDDDD" "ppooDD");
}

INSTANTIATE_TEST_SUITE_P(Seeds, RoundTrip, ::testing::Values(1u, 2u, 3u, 0xC0FFEEu, 20261212u));

}  // namespace
