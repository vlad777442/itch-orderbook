#pragma once
// Test-only ITCH 5.0 encoder. Fields are appended in spec order with explicit
// big-endian writes, never by offset, so it checks the parser's offset table instead of
// sharing it.

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace itch::test {

struct Header {
  std::uint16_t locate = 0;
  std::uint16_t tracking = 0;
  std::uint64_t timestamp = 0;  // 48-bit
};

class Writer {
 public:
  Writer& u8(std::uint8_t v) {
    buf_.push_back(v);
    return *this;
  }
  Writer& ch(char c) { return u8(static_cast<std::uint8_t>(c)); }
  Writer& be(std::uint64_t v, int bytes) {
    for (int i = bytes - 1; i >= 0; --i) buf_.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    return *this;
  }
  Writer& u16(std::uint16_t v) { return be(v, 2); }
  Writer& u32(std::uint32_t v) { return be(v, 4); }
  Writer& u48(std::uint64_t v) { return be(v, 6); }
  Writer& u64(std::uint64_t v) { return be(v, 8); }
  // Space-padded alpha field, as ITCH uses for symbols and MPIDs.
  Writer& alpha(std::string_view s, std::size_t n) {
    if (s.size() > n) throw std::invalid_argument("alpha field too long");
    for (char c : s) ch(c);
    for (std::size_t i = s.size(); i < n; ++i) ch(' ');
    return *this;
  }
  Writer& header(char type, const Header& h) { return ch(type).u16(h.locate).u16(h.tracking).u48(h.timestamp); }

  [[nodiscard]] const std::vector<std::uint8_t>& bytes() const { return buf_; }
  [[nodiscard]] std::vector<std::uint8_t> take() { return std::move(buf_); }

 private:
  std::vector<std::uint8_t> buf_;
};

// Prefix a body with its 2-byte big-endian length and append it to `out`.
inline void append_frame(std::vector<std::uint8_t>& out, const std::vector<std::uint8_t>& body) {
  out.push_back(static_cast<std::uint8_t>(body.size() >> 8));
  out.push_back(static_cast<std::uint8_t>(body.size()));
  out.insert(out.end(), body.begin(), body.end());
}

// ---- message builders (bodies, no length prefix) ----

inline std::vector<std::uint8_t> system_event(Header h, char code) { return Writer{}.header('S', h).ch(code).take(); }

inline std::vector<std::uint8_t> stock_directory(Header h, std::string_view stock, char category, char fin_status,
                                                 std::uint32_t round_lot, char round_lots_only, char issue_class,
                                                 std::string_view issue_sub, char authenticity, char ssti, char ipo,
                                                 char luld_tier, char etp, std::uint32_t leverage, char inverse) {
  return Writer{}
      .header('R', h)
      .alpha(stock, 8)
      .ch(category)
      .ch(fin_status)
      .u32(round_lot)
      .ch(round_lots_only)
      .ch(issue_class)
      .alpha(issue_sub, 2)
      .ch(authenticity)
      .ch(ssti)
      .ch(ipo)
      .ch(luld_tier)
      .ch(etp)
      .u32(leverage)
      .ch(inverse)
      .take();
}

inline std::vector<std::uint8_t> trading_action(Header h, std::string_view stock, char state, std::string_view reason) {
  return Writer{}.header('H', h).alpha(stock, 8).ch(state).ch(' ').alpha(reason, 4).take();
}

inline std::vector<std::uint8_t> add_order(Header h, std::uint64_t ref, char side, std::uint32_t shares,
                                           std::string_view stock, std::uint32_t price) {
  return Writer{}.header('A', h).u64(ref).ch(side).u32(shares).alpha(stock, 8).u32(price).take();
}

inline std::vector<std::uint8_t> add_order_mpid(Header h, std::uint64_t ref, char side, std::uint32_t shares,
                                                std::string_view stock, std::uint32_t price, std::string_view mpid) {
  return Writer{}.header('F', h).u64(ref).ch(side).u32(shares).alpha(stock, 8).u32(price).alpha(mpid, 4).take();
}

inline std::vector<std::uint8_t> order_executed(Header h, std::uint64_t ref, std::uint32_t shares, std::uint64_t match) {
  return Writer{}.header('E', h).u64(ref).u32(shares).u64(match).take();
}

inline std::vector<std::uint8_t> order_executed_price(Header h, std::uint64_t ref, std::uint32_t shares,
                                                      std::uint64_t match, char printable, std::uint32_t price) {
  return Writer{}.header('C', h).u64(ref).u32(shares).u64(match).ch(printable).u32(price).take();
}

inline std::vector<std::uint8_t> order_cancel(Header h, std::uint64_t ref, std::uint32_t shares) {
  return Writer{}.header('X', h).u64(ref).u32(shares).take();
}

inline std::vector<std::uint8_t> order_delete(Header h, std::uint64_t ref) {
  return Writer{}.header('D', h).u64(ref).take();
}

inline std::vector<std::uint8_t> order_replace(Header h, std::uint64_t old_ref, std::uint64_t new_ref,
                                               std::uint32_t shares, std::uint32_t price) {
  return Writer{}.header('U', h).u64(old_ref).u64(new_ref).u32(shares).u32(price).take();
}

inline std::vector<std::uint8_t> trade(Header h, std::uint64_t ref, char side, std::uint32_t shares,
                                       std::string_view stock, std::uint32_t price, std::uint64_t match) {
  return Writer{}.header('P', h).u64(ref).ch(side).u32(shares).alpha(stock, 8).u32(price).u64(match).take();
}

inline std::vector<std::uint8_t> cross_trade(Header h, std::uint64_t shares, std::string_view stock,
                                             std::uint32_t price, std::uint64_t match, char cross_type) {
  return Writer{}.header('Q', h).u64(shares).alpha(stock, 8).u32(price).u64(match).ch(cross_type).take();
}

inline std::vector<std::uint8_t> broken_trade(Header h, std::uint64_t match) {
  return Writer{}.header('B', h).u64(match).take();
}

inline std::vector<std::uint8_t> reg_sho(Header h, std::string_view stock, char action) {
  return Writer{}.header('Y', h).alpha(stock, 8).ch(action).take();
}

inline std::vector<std::uint8_t> mp_position(Header h, std::string_view mpid, std::string_view stock, char primary,
                                             char mode, char state) {
  return Writer{}.header('L', h).alpha(mpid, 4).alpha(stock, 8).ch(primary).ch(mode).ch(state).take();
}

inline std::vector<std::uint8_t> mwcb_decline(Header h, std::uint64_t l1, std::uint64_t l2, std::uint64_t l3) {
  return Writer{}.header('V', h).u64(l1).u64(l2).u64(l3).take();
}

inline std::vector<std::uint8_t> mwcb_status(Header h, char level) { return Writer{}.header('W', h).ch(level).take(); }

inline std::vector<std::uint8_t> ipo_update(Header h, std::string_view stock, std::uint32_t release_time,
                                            char qualifier, std::uint32_t price) {
  return Writer{}.header('K', h).alpha(stock, 8).u32(release_time).ch(qualifier).u32(price).take();
}

inline std::vector<std::uint8_t> luld_collar(Header h, std::string_view stock, std::uint32_t ref, std::uint32_t upper,
                                             std::uint32_t lower, std::uint32_t extension) {
  return Writer{}.header('J', h).alpha(stock, 8).u32(ref).u32(upper).u32(lower).u32(extension).take();
}

inline std::vector<std::uint8_t> operational_halt(Header h, std::string_view stock, char market, char action) {
  return Writer{}.header('h', h).alpha(stock, 8).ch(market).ch(action).take();
}

inline std::vector<std::uint8_t> noii(Header h, std::uint64_t paired, std::uint64_t imbalance, char direction,
                                      std::string_view stock, std::uint32_t far, std::uint32_t near,
                                      std::uint32_t current, char cross_type, char variation) {
  return Writer{}
      .header('I', h)
      .u64(paired)
      .u64(imbalance)
      .ch(direction)
      .alpha(stock, 8)
      .u32(far)
      .u32(near)
      .u32(current)
      .ch(cross_type)
      .ch(variation)
      .take();
}

inline std::vector<std::uint8_t> rpii(Header h, std::string_view stock, char flag) {
  return Writer{}.header('N', h).alpha(stock, 8).ch(flag).take();
}

inline std::vector<std::uint8_t> dlcr(Header h, std::string_view stock, char eligible, std::uint32_t min_price,
                                      std::uint32_t max_price, std::uint32_t near_price, std::uint64_t near_time,
                                      std::uint32_t lower_collar, std::uint32_t upper_collar) {
  return Writer{}
      .header('O', h)
      .alpha(stock, 8)
      .ch(eligible)
      .u32(min_price)
      .u32(max_price)
      .u32(near_price)
      .u64(near_time)
      .u32(lower_collar)
      .u32(upper_collar)
      .take();
}

}  // namespace itch::test
