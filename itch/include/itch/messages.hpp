#pragma once
// Zero-copy views over Nasdaq TotalView-ITCH 5.0 messages.
//
// A view is one pointer to the first byte of a message body (the type byte; the 2-byte
// length prefix is not part of it). Accessors decode a field from the wire on each call.
// Views never own or copy data, so the buffer must outlive them.
//
// Offsets and sizes follow the ITCH 5.0 specification. Every message starts with the
// same 11-byte header:
//   0  type             1 alpha
//   1  stock locate     2 uint
//   3  tracking number  2 uint
//   5  timestamp        6 uint, nanoseconds since midnight
//
// Prices: uint32 with 4 implied decimals (Price4), except MWCB levels, which are
// uint64 with 8 implied decimals (Price8). Alpha fields are space-padded ASCII.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "itch/endian.hpp"

namespace itch {

using Price4 = std::uint32_t;  // 4 implied decimals: 1234500 == $123.45
using Price8 = std::uint64_t;  // 8 implied decimals

inline constexpr std::size_t kHeaderSize = 11;

struct MessageView {
  const std::uint8_t* p;

  [[nodiscard]] char type() const noexcept { return static_cast<char>(p[0]); }
  [[nodiscard]] std::uint16_t stock_locate() const noexcept { return load_be16(p + 1); }
  [[nodiscard]] std::uint16_t tracking_number() const noexcept { return load_be16(p + 3); }
  [[nodiscard]] std::uint64_t timestamp() const noexcept { return load_be48(p + 5); }

 protected:
  [[nodiscard]] char ch(std::size_t off) const noexcept { return static_cast<char>(p[off]); }
  [[nodiscard]] std::string_view alpha(std::size_t off, std::size_t n) const noexcept {
    return {reinterpret_cast<const char*>(p + off), n};
  }
};

// ---------------------------------------------------------------- system / reference

struct SystemEvent : MessageView {  // 'S'
  static constexpr char kType = 'S';
  static constexpr std::size_t kSize = 12;
  [[nodiscard]] char event_code() const noexcept { return ch(11); }
};

struct StockDirectory : MessageView {  // 'R'
  static constexpr char kType = 'R';
  static constexpr std::size_t kSize = 39;
  [[nodiscard]] std::string_view stock() const noexcept { return alpha(11, 8); }
  [[nodiscard]] char market_category() const noexcept { return ch(19); }
  [[nodiscard]] char financial_status_indicator() const noexcept { return ch(20); }
  [[nodiscard]] std::uint32_t round_lot_size() const noexcept { return load_be32(p + 21); }
  [[nodiscard]] char round_lots_only() const noexcept { return ch(25); }
  [[nodiscard]] char issue_classification() const noexcept { return ch(26); }
  [[nodiscard]] std::string_view issue_sub_type() const noexcept { return alpha(27, 2); }
  [[nodiscard]] char authenticity() const noexcept { return ch(29); }
  [[nodiscard]] char short_sale_threshold_indicator() const noexcept { return ch(30); }
  [[nodiscard]] char ipo_flag() const noexcept { return ch(31); }
  [[nodiscard]] char luld_reference_price_tier() const noexcept { return ch(32); }
  [[nodiscard]] char etp_flag() const noexcept { return ch(33); }
  [[nodiscard]] std::uint32_t etp_leverage_factor() const noexcept { return load_be32(p + 34); }
  [[nodiscard]] char inverse_indicator() const noexcept { return ch(38); }
};

struct StockTradingAction : MessageView {  // 'H'
  static constexpr char kType = 'H';
  static constexpr std::size_t kSize = 25;
  [[nodiscard]] std::string_view stock() const noexcept { return alpha(11, 8); }
  [[nodiscard]] char trading_state() const noexcept { return ch(19); }  // H, P, Q, T
  [[nodiscard]] char reserved() const noexcept { return ch(20); }
  [[nodiscard]] std::string_view reason() const noexcept { return alpha(21, 4); }
};

struct RegShoRestriction : MessageView {  // 'Y'
  static constexpr char kType = 'Y';
  static constexpr std::size_t kSize = 20;
  [[nodiscard]] std::string_view stock() const noexcept { return alpha(11, 8); }
  [[nodiscard]] char reg_sho_action() const noexcept { return ch(19); }
};

struct MarketParticipantPosition : MessageView {  // 'L'
  static constexpr char kType = 'L';
  static constexpr std::size_t kSize = 26;
  [[nodiscard]] std::string_view mpid() const noexcept { return alpha(11, 4); }
  [[nodiscard]] std::string_view stock() const noexcept { return alpha(15, 8); }
  [[nodiscard]] char primary_market_maker() const noexcept { return ch(23); }
  [[nodiscard]] char market_maker_mode() const noexcept { return ch(24); }
  [[nodiscard]] char market_participant_state() const noexcept { return ch(25); }
};

struct MwcbDeclineLevel : MessageView {  // 'V'
  static constexpr char kType = 'V';
  static constexpr std::size_t kSize = 35;
  [[nodiscard]] Price8 level1() const noexcept { return load_be64(p + 11); }
  [[nodiscard]] Price8 level2() const noexcept { return load_be64(p + 19); }
  [[nodiscard]] Price8 level3() const noexcept { return load_be64(p + 27); }
};

struct MwcbStatus : MessageView {  // 'W'
  static constexpr char kType = 'W';
  static constexpr std::size_t kSize = 12;
  [[nodiscard]] char breached_level() const noexcept { return ch(11); }
};

struct IpoQuotingPeriodUpdate : MessageView {  // 'K'
  static constexpr char kType = 'K';
  static constexpr std::size_t kSize = 28;
  [[nodiscard]] std::string_view stock() const noexcept { return alpha(11, 8); }
  [[nodiscard]] std::uint32_t ipo_quotation_release_time() const noexcept { return load_be32(p + 19); }
  [[nodiscard]] char ipo_quotation_release_qualifier() const noexcept { return ch(23); }
  [[nodiscard]] Price4 ipo_price() const noexcept { return load_be32(p + 24); }
};

struct LuldAuctionCollar : MessageView {  // 'J'
  static constexpr char kType = 'J';
  static constexpr std::size_t kSize = 35;
  [[nodiscard]] std::string_view stock() const noexcept { return alpha(11, 8); }
  [[nodiscard]] Price4 auction_collar_reference_price() const noexcept { return load_be32(p + 19); }
  [[nodiscard]] Price4 upper_auction_collar_price() const noexcept { return load_be32(p + 23); }
  [[nodiscard]] Price4 lower_auction_collar_price() const noexcept { return load_be32(p + 27); }
  [[nodiscard]] std::uint32_t auction_collar_extension() const noexcept { return load_be32(p + 31); }
};

struct OperationalHalt : MessageView {  // 'h'
  static constexpr char kType = 'h';
  static constexpr std::size_t kSize = 21;
  [[nodiscard]] std::string_view stock() const noexcept { return alpha(11, 8); }
  [[nodiscard]] char market_code() const noexcept { return ch(19); }
  [[nodiscard]] char operational_halt_action() const noexcept { return ch(20); }
};

// ---------------------------------------------------------------- order book

struct AddOrder : MessageView {  // 'A'
  static constexpr char kType = 'A';
  static constexpr std::size_t kSize = 36;
  [[nodiscard]] std::uint64_t order_ref() const noexcept { return load_be64(p + 11); }
  [[nodiscard]] char side() const noexcept { return ch(19); }  // 'B' or 'S'
  [[nodiscard]] std::uint32_t shares() const noexcept { return load_be32(p + 20); }
  [[nodiscard]] std::string_view stock() const noexcept { return alpha(24, 8); }
  [[nodiscard]] Price4 price() const noexcept { return load_be32(p + 32); }
};

struct AddOrderMpid : AddOrder {  // 'F': same layout as 'A' plus attribution
  static constexpr char kType = 'F';
  static constexpr std::size_t kSize = 40;
  [[nodiscard]] std::string_view attribution() const noexcept { return alpha(36, 4); }
};

struct OrderExecuted : MessageView {  // 'E'
  static constexpr char kType = 'E';
  static constexpr std::size_t kSize = 31;
  [[nodiscard]] std::uint64_t order_ref() const noexcept { return load_be64(p + 11); }
  [[nodiscard]] std::uint32_t executed_shares() const noexcept { return load_be32(p + 19); }
  [[nodiscard]] std::uint64_t match_number() const noexcept { return load_be64(p + 23); }
};

struct OrderExecutedWithPrice : OrderExecuted {  // 'C'
  static constexpr char kType = 'C';
  static constexpr std::size_t kSize = 36;
  [[nodiscard]] char printable() const noexcept { return ch(31); }
  [[nodiscard]] Price4 execution_price() const noexcept { return load_be32(p + 32); }
};

struct OrderCancel : MessageView {  // 'X'
  static constexpr char kType = 'X';
  static constexpr std::size_t kSize = 23;
  [[nodiscard]] std::uint64_t order_ref() const noexcept { return load_be64(p + 11); }
  [[nodiscard]] std::uint32_t cancelled_shares() const noexcept { return load_be32(p + 19); }
};

struct OrderDelete : MessageView {  // 'D'
  static constexpr char kType = 'D';
  static constexpr std::size_t kSize = 19;
  [[nodiscard]] std::uint64_t order_ref() const noexcept { return load_be64(p + 11); }
};

struct OrderReplace : MessageView {  // 'U'
  static constexpr char kType = 'U';
  static constexpr std::size_t kSize = 35;
  [[nodiscard]] std::uint64_t original_order_ref() const noexcept { return load_be64(p + 11); }
  [[nodiscard]] std::uint64_t new_order_ref() const noexcept { return load_be64(p + 19); }
  [[nodiscard]] std::uint32_t shares() const noexcept { return load_be32(p + 27); }
  [[nodiscard]] Price4 price() const noexcept { return load_be32(p + 31); }
};

// ---------------------------------------------------------------- trades (no book effect)

struct Trade : MessageView {  // 'P': non-cross trade against a hidden order
  static constexpr char kType = 'P';
  static constexpr std::size_t kSize = 44;
  [[nodiscard]] std::uint64_t order_ref() const noexcept { return load_be64(p + 11); }
  [[nodiscard]] char side() const noexcept { return ch(19); }
  [[nodiscard]] std::uint32_t shares() const noexcept { return load_be32(p + 20); }
  [[nodiscard]] std::string_view stock() const noexcept { return alpha(24, 8); }
  [[nodiscard]] Price4 price() const noexcept { return load_be32(p + 32); }
  [[nodiscard]] std::uint64_t match_number() const noexcept { return load_be64(p + 36); }
};

struct CrossTrade : MessageView {  // 'Q'
  static constexpr char kType = 'Q';
  static constexpr std::size_t kSize = 40;
  [[nodiscard]] std::uint64_t shares() const noexcept { return load_be64(p + 11); }
  [[nodiscard]] std::string_view stock() const noexcept { return alpha(19, 8); }
  [[nodiscard]] Price4 cross_price() const noexcept { return load_be32(p + 27); }
  [[nodiscard]] std::uint64_t match_number() const noexcept { return load_be64(p + 31); }
  [[nodiscard]] char cross_type() const noexcept { return ch(39); }
};

struct BrokenTrade : MessageView {  // 'B'
  static constexpr char kType = 'B';
  static constexpr std::size_t kSize = 19;
  [[nodiscard]] std::uint64_t match_number() const noexcept { return load_be64(p + 11); }
};

// ---------------------------------------------------------------- auctions / misc

struct Noii : MessageView {  // 'I': net order imbalance indicator
  static constexpr char kType = 'I';
  static constexpr std::size_t kSize = 50;
  [[nodiscard]] std::uint64_t paired_shares() const noexcept { return load_be64(p + 11); }
  [[nodiscard]] std::uint64_t imbalance_shares() const noexcept { return load_be64(p + 19); }
  [[nodiscard]] char imbalance_direction() const noexcept { return ch(27); }
  [[nodiscard]] std::string_view stock() const noexcept { return alpha(28, 8); }
  [[nodiscard]] Price4 far_price() const noexcept { return load_be32(p + 36); }
  [[nodiscard]] Price4 near_price() const noexcept { return load_be32(p + 40); }
  [[nodiscard]] Price4 current_reference_price() const noexcept { return load_be32(p + 44); }
  [[nodiscard]] char cross_type() const noexcept { return ch(48); }
  [[nodiscard]] char price_variation_indicator() const noexcept { return ch(49); }
};

struct RetailPriceImprovement : MessageView {  // 'N'
  static constexpr char kType = 'N';
  static constexpr std::size_t kSize = 20;
  [[nodiscard]] std::string_view stock() const noexcept { return alpha(11, 8); }
  [[nodiscard]] char interest_flag() const noexcept { return ch(19); }
};

struct DirectListingPriceDiscovery : MessageView {  // 'O'
  static constexpr char kType = 'O';
  static constexpr std::size_t kSize = 48;
  [[nodiscard]] std::string_view stock() const noexcept { return alpha(11, 8); }
  [[nodiscard]] char open_eligibility_status() const noexcept { return ch(19); }
  [[nodiscard]] Price4 minimum_allowable_price() const noexcept { return load_be32(p + 20); }
  [[nodiscard]] Price4 maximum_allowable_price() const noexcept { return load_be32(p + 24); }
  [[nodiscard]] Price4 near_execution_price() const noexcept { return load_be32(p + 28); }
  [[nodiscard]] std::uint64_t near_execution_time() const noexcept { return load_be64(p + 32); }
  [[nodiscard]] Price4 lower_price_range_collar() const noexcept { return load_be32(p + 40); }
  [[nodiscard]] Price4 upper_price_range_collar() const noexcept { return load_be32(p + 44); }
};

// ---------------------------------------------------------------- type table

// Expected body size per type byte; 0 means the type is not defined in ITCH 5.0.
inline constexpr std::array<std::uint8_t, 256> kMessageSize = [] {
  std::array<std::uint8_t, 256> t{};
  auto set = [&t]<class M>() { t[static_cast<unsigned char>(M::kType)] = M::kSize; };
  set.operator()<SystemEvent>();
  set.operator()<StockDirectory>();
  set.operator()<StockTradingAction>();
  set.operator()<RegShoRestriction>();
  set.operator()<MarketParticipantPosition>();
  set.operator()<MwcbDeclineLevel>();
  set.operator()<MwcbStatus>();
  set.operator()<IpoQuotingPeriodUpdate>();
  set.operator()<LuldAuctionCollar>();
  set.operator()<OperationalHalt>();
  set.operator()<AddOrder>();
  set.operator()<AddOrderMpid>();
  set.operator()<OrderExecuted>();
  set.operator()<OrderExecutedWithPrice>();
  set.operator()<OrderCancel>();
  set.operator()<OrderDelete>();
  set.operator()<OrderReplace>();
  set.operator()<Trade>();
  set.operator()<CrossTrade>();
  set.operator()<BrokenTrade>();
  set.operator()<Noii>();
  set.operator()<RetailPriceImprovement>();
  set.operator()<DirectListingPriceDiscovery>();
  return t;
}();

// All 23 ITCH 5.0 type bytes, in spec order (for reports and tests).
inline constexpr std::string_view kAllTypes = "SRHYLVWKJhAFECXDUPQBINO";

// Views must stay a single pointer so they pass in a register.
static_assert(sizeof(AddOrder) == sizeof(void*));
static_assert(sizeof(AddOrderMpid) == sizeof(void*));

}  // namespace itch
