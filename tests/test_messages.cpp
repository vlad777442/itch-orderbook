// Field-level decoding of every ITCH 5.0 message type.

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <vector>

#include "itch/messages.hpp"
#include "itch/parser.hpp"
#include "itch_builder.hpp"

namespace {

using namespace itch;
using test::Header;

// Captures the single message of type M passed to dispatch.
template <class M>
struct Capture {
  std::optional<M> got;
  int calls = 0;
  void on(const M& m) {
    got = m;
    ++calls;
  }
};

// A decoded view together with the bytes it points into. Views do not own memory, so
// the buffer has to travel with them (moving a vector keeps its heap buffer in place).
template <class M>
struct Owned {
  std::vector<std::uint8_t> bytes;
  M view;
  const M* operator->() const { return &view; }
};

template <class M>
Owned<M> decode(std::vector<std::uint8_t> body) {
  EXPECT_EQ(body.size(), M::kSize) << "builder wrote the wrong number of bytes for '" << M::kType << "'";
  Owned<M> o{std::move(body), M{{nullptr}}};
  Capture<M> c;
  EXPECT_TRUE(dispatch(o.bytes.data(), o.bytes.size(), c));
  EXPECT_EQ(c.calls, 1);
  if (c.got) o.view = *c.got;
  return o;
}

constexpr Header kHdr{0x1234, 0x0007, 0x0000'3A4C'8B2D'1F07ull};

void expect_header(const MessageView& m, char type) {
  EXPECT_EQ(m.type(), type);
  EXPECT_EQ(m.stock_locate(), kHdr.locate);
  EXPECT_EQ(m.tracking_number(), kHdr.tracking);
  EXPECT_EQ(m.timestamp(), kHdr.timestamp);
}

TEST(MessageTable, AllTwentyThreeTypesHaveSpecSizes) {
  int defined = 0;
  for (int t = 0; t < 256; ++t) defined += kMessageSize[static_cast<std::size_t>(t)] != 0;
  EXPECT_EQ(defined, 23);
  EXPECT_EQ(kAllTypes.size(), 23u);

  // Sizes as printed in the ITCH 5.0 specification, independent of the structs.
  const std::pair<char, int> spec[] = {{'S', 12}, {'R', 39}, {'H', 25}, {'Y', 20}, {'L', 26}, {'V', 35},
                                       {'W', 12}, {'K', 28}, {'J', 35}, {'h', 21}, {'A', 36}, {'F', 40},
                                       {'E', 31}, {'C', 36}, {'X', 23}, {'D', 19}, {'U', 35}, {'P', 44},
                                       {'Q', 40}, {'B', 19}, {'I', 50}, {'N', 20}, {'O', 48}};
  for (auto [t, n] : spec) EXPECT_EQ(kMessageSize[static_cast<unsigned char>(t)], n) << "type " << t;
}

// Hand-laid bytes, written without the builder: guards against the builder and the
// parser agreeing on a wrong layout.
TEST(Messages, AddOrderFromLiteralBytes) {
  const std::uint8_t body[36] = {
      'A',                                             // type
      0x00, 0x0D,                                      // locate = 13
      0x00, 0x00,                                      // tracking = 0
      0x00, 0x00, 0x1E, 0x2B, 0x7C, 0x4D,              // timestamp = 0x1E2B7C4D
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x30, 0x39,  // order ref = 12345
      'B',                                             // side
      0x00, 0x00, 0x00, 0x64,                          // shares = 100
      'A', 'A', 'P', 'L', ' ', ' ', ' ', ' ',          // stock
      0x00, 0x1C, 0x3A, 0x90,                          // price = 1850000 ($185.0000)
  };
  const auto m = decode<AddOrder>({std::begin(body), std::end(body)});
  EXPECT_EQ(m->stock_locate(), 13);
  EXPECT_EQ(m->tracking_number(), 0);
  EXPECT_EQ(m->timestamp(), 0x1E2B7C4Du);
  EXPECT_EQ(m->order_ref(), 12345u);
  EXPECT_EQ(m->side(), 'B');
  EXPECT_EQ(m->shares(), 100u);
  EXPECT_EQ(m->stock(), "AAPL    ");
  EXPECT_EQ(m->price(), 1'850'000u);
}

TEST(Messages, SystemEvent) {
  const auto m = decode<SystemEvent>(test::system_event(kHdr, 'Q'));
  expect_header(m.view, 'S');
  EXPECT_EQ(m->event_code(), 'Q');
}

TEST(Messages, StockDirectory) {
  const auto m = decode<StockDirectory>(
      test::stock_directory(kHdr, "MSFT", 'Q', 'N', 100, 'N', 'C', "Z", 'P', 'N', ' ', '1', 'N', 0, 'N'));
  expect_header(m.view, 'R');
  EXPECT_EQ(m->stock(), "MSFT    ");
  EXPECT_EQ(m->market_category(), 'Q');
  EXPECT_EQ(m->financial_status_indicator(), 'N');
  EXPECT_EQ(m->round_lot_size(), 100u);
  EXPECT_EQ(m->round_lots_only(), 'N');
  EXPECT_EQ(m->issue_classification(), 'C');
  EXPECT_EQ(m->issue_sub_type(), "Z ");
  EXPECT_EQ(m->authenticity(), 'P');
  EXPECT_EQ(m->short_sale_threshold_indicator(), 'N');
  EXPECT_EQ(m->ipo_flag(), ' ');
  EXPECT_EQ(m->luld_reference_price_tier(), '1');
  EXPECT_EQ(m->etp_flag(), 'N');
  EXPECT_EQ(m->etp_leverage_factor(), 0u);
  EXPECT_EQ(m->inverse_indicator(), 'N');
}

TEST(Messages, StockTradingAction) {
  const auto m = decode<StockTradingAction>(test::trading_action(kHdr, "GME", 'H', "LUDP"));
  expect_header(m.view, 'H');
  EXPECT_EQ(m->stock(), "GME     ");
  EXPECT_EQ(m->trading_state(), 'H');
  EXPECT_EQ(m->reason(), "LUDP");
}

TEST(Messages, AddOrderMpid) {
  const auto m = decode<AddOrderMpid>(test::add_order_mpid(kHdr, 0xFFFF'FFFF'FFFF'FFFEull, 'S', 4'000'000'000u,
                                                           "QQQ", 0xFFFF'FFFFu, "GSCO"));
  expect_header(m.view, 'F');
  EXPECT_EQ(m->order_ref(), 0xFFFF'FFFF'FFFF'FFFEull);
  EXPECT_EQ(m->side(), 'S');
  EXPECT_EQ(m->shares(), 4'000'000'000u);
  EXPECT_EQ(m->stock(), "QQQ     ");
  EXPECT_EQ(m->price(), 0xFFFF'FFFFu);
  EXPECT_EQ(m->attribution(), "GSCO");
}

TEST(Messages, OrderExecuted) {
  const auto m = decode<OrderExecuted>(test::order_executed(kHdr, 77, 25, 0x0102030405060708ull));
  expect_header(m.view, 'E');
  EXPECT_EQ(m->order_ref(), 77u);
  EXPECT_EQ(m->executed_shares(), 25u);
  EXPECT_EQ(m->match_number(), 0x0102030405060708ull);
}

TEST(Messages, OrderExecutedWithPrice) {
  const auto m = decode<OrderExecutedWithPrice>(test::order_executed_price(kHdr, 78, 10, 999, 'Y', 1'234'500));
  expect_header(m.view, 'C');
  EXPECT_EQ(m->order_ref(), 78u);
  EXPECT_EQ(m->executed_shares(), 10u);
  EXPECT_EQ(m->match_number(), 999u);
  EXPECT_EQ(m->printable(), 'Y');
  EXPECT_EQ(m->execution_price(), 1'234'500u);
}

TEST(Messages, OrderCancel) {
  const auto m = decode<OrderCancel>(test::order_cancel(kHdr, 79, 300));
  expect_header(m.view, 'X');
  EXPECT_EQ(m->order_ref(), 79u);
  EXPECT_EQ(m->cancelled_shares(), 300u);
}

TEST(Messages, OrderDelete) {
  const auto m = decode<OrderDelete>(test::order_delete(kHdr, 80));
  expect_header(m.view, 'D');
  EXPECT_EQ(m->order_ref(), 80u);
}

TEST(Messages, OrderReplace) {
  const auto m = decode<OrderReplace>(test::order_replace(kHdr, 81, 82, 500, 99'9900));
  expect_header(m.view, 'U');
  EXPECT_EQ(m->original_order_ref(), 81u);
  EXPECT_EQ(m->new_order_ref(), 82u);
  EXPECT_EQ(m->shares(), 500u);
  EXPECT_EQ(m->price(), 99'9900u);
}

TEST(Messages, Trade) {
  const auto m = decode<Trade>(test::trade(kHdr, 0, 'B', 200, "TSLA", 2'500'000, 4242));
  expect_header(m.view, 'P');
  EXPECT_EQ(m->order_ref(), 0u);
  EXPECT_EQ(m->side(), 'B');
  EXPECT_EQ(m->shares(), 200u);
  EXPECT_EQ(m->stock(), "TSLA    ");
  EXPECT_EQ(m->price(), 2'500'000u);
  EXPECT_EQ(m->match_number(), 4242u);
}

TEST(Messages, CrossTrade) {
  const auto m = decode<CrossTrade>(test::cross_trade(kHdr, 1'000'000'000'000ull, "SPY", 4'700'000, 5, 'O'));
  expect_header(m.view, 'Q');
  EXPECT_EQ(m->shares(), 1'000'000'000'000ull);
  EXPECT_EQ(m->stock(), "SPY     ");
  EXPECT_EQ(m->cross_price(), 4'700'000u);
  EXPECT_EQ(m->match_number(), 5u);
  EXPECT_EQ(m->cross_type(), 'O');
}

TEST(Messages, BrokenTrade) {
  const auto m = decode<BrokenTrade>(test::broken_trade(kHdr, 4242));
  expect_header(m.view, 'B');
  EXPECT_EQ(m->match_number(), 4242u);
}

TEST(Messages, RegSho) {
  const auto m = decode<RegShoRestriction>(test::reg_sho(kHdr, "AMC", '1'));
  expect_header(m.view, 'Y');
  EXPECT_EQ(m->stock(), "AMC     ");
  EXPECT_EQ(m->reg_sho_action(), '1');
}

TEST(Messages, MarketParticipantPosition) {
  const auto m = decode<MarketParticipantPosition>(test::mp_position(kHdr, "NITE", "INTC", 'Y', 'N', 'A'));
  expect_header(m.view, 'L');
  EXPECT_EQ(m->mpid(), "NITE");
  EXPECT_EQ(m->stock(), "INTC    ");
  EXPECT_EQ(m->primary_market_maker(), 'Y');
  EXPECT_EQ(m->market_maker_mode(), 'N');
  EXPECT_EQ(m->market_participant_state(), 'A');
}

TEST(Messages, MwcbDeclineLevel) {
  const auto m = decode<MwcbDeclineLevel>(test::mwcb_decline(kHdr, 1, 2, 0xFFFF'FFFF'FFFF'FFFFull));
  expect_header(m.view, 'V');
  EXPECT_EQ(m->level1(), 1u);
  EXPECT_EQ(m->level2(), 2u);
  EXPECT_EQ(m->level3(), 0xFFFF'FFFF'FFFF'FFFFull);
}

TEST(Messages, MwcbStatus) {
  const auto m = decode<MwcbStatus>(test::mwcb_status(kHdr, '2'));
  expect_header(m.view, 'W');
  EXPECT_EQ(m->breached_level(), '2');
}

TEST(Messages, IpoQuotingPeriodUpdate) {
  const auto m = decode<IpoQuotingPeriodUpdate>(test::ipo_update(kHdr, "ARM", 41'400, 'A', 510'000));
  expect_header(m.view, 'K');
  EXPECT_EQ(m->stock(), "ARM     ");
  EXPECT_EQ(m->ipo_quotation_release_time(), 41'400u);
  EXPECT_EQ(m->ipo_quotation_release_qualifier(), 'A');
  EXPECT_EQ(m->ipo_price(), 510'000u);
}

TEST(Messages, LuldAuctionCollar) {
  const auto m = decode<LuldAuctionCollar>(test::luld_collar(kHdr, "NVDA", 100, 110, 90, 3));
  expect_header(m.view, 'J');
  EXPECT_EQ(m->stock(), "NVDA    ");
  EXPECT_EQ(m->auction_collar_reference_price(), 100u);
  EXPECT_EQ(m->upper_auction_collar_price(), 110u);
  EXPECT_EQ(m->lower_auction_collar_price(), 90u);
  EXPECT_EQ(m->auction_collar_extension(), 3u);
}

TEST(Messages, OperationalHalt) {
  const auto m = decode<OperationalHalt>(test::operational_halt(kHdr, "META", 'Q', 'H'));
  expect_header(m.view, 'h');
  EXPECT_EQ(m->stock(), "META    ");
  EXPECT_EQ(m->market_code(), 'Q');
  EXPECT_EQ(m->operational_halt_action(), 'H');
}

TEST(Messages, Noii) {
  const auto m = decode<Noii>(test::noii(kHdr, 10, 20, 'B', "AMZN", 30, 40, 50, 'C', 'L'));
  expect_header(m.view, 'I');
  EXPECT_EQ(m->paired_shares(), 10u);
  EXPECT_EQ(m->imbalance_shares(), 20u);
  EXPECT_EQ(m->imbalance_direction(), 'B');
  EXPECT_EQ(m->stock(), "AMZN    ");
  EXPECT_EQ(m->far_price(), 30u);
  EXPECT_EQ(m->near_price(), 40u);
  EXPECT_EQ(m->current_reference_price(), 50u);
  EXPECT_EQ(m->cross_type(), 'C');
  EXPECT_EQ(m->price_variation_indicator(), 'L');
}

TEST(Messages, RetailPriceImprovement) {
  const auto m = decode<RetailPriceImprovement>(test::rpii(kHdr, "AAPL", 'A'));
  expect_header(m.view, 'N');
  EXPECT_EQ(m->stock(), "AAPL    ");
  EXPECT_EQ(m->interest_flag(), 'A');
}

TEST(Messages, DirectListingPriceDiscovery) {
  const auto m = decode<DirectListingPriceDiscovery>(test::dlcr(kHdr, "RBLX", 'Y', 1, 2, 3, 0x0A0B0C0D0E0F1011ull, 4, 5));
  expect_header(m.view, 'O');
  EXPECT_EQ(m->stock(), "RBLX    ");
  EXPECT_EQ(m->open_eligibility_status(), 'Y');
  EXPECT_EQ(m->minimum_allowable_price(), 1u);
  EXPECT_EQ(m->maximum_allowable_price(), 2u);
  EXPECT_EQ(m->near_execution_price(), 3u);
  EXPECT_EQ(m->near_execution_time(), 0x0A0B0C0D0E0F1011ull);
  EXPECT_EQ(m->lower_price_range_collar(), 4u);
  EXPECT_EQ(m->upper_price_range_collar(), 5u);
}

}  // namespace
