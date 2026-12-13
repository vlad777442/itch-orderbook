#pragma once
// Type dispatch and length-prefixed framing for ITCH 5.0.
//
// Dispatch is static. A handler is any object with `on(const M&)` overloads for the
// message views it cares about; types it has no overload for are skipped at compile time.
// No virtual calls, no allocation, no exceptions.
//
// Normal overload resolution applies, so a derived view reaches a base-class overload when
// it has no exact one: an 'F' (AddOrderMpid) message calls `on(const AddOrder&)` and a 'C'
// (OrderExecutedWithPrice) calls `on(const OrderExecuted&)` unless the handler overloads
// those types too. A book handler gets that for free; a counting handler that must tell
// them apart needs either an exact overload per type or a generic `on(const auto&)`.
//
// Optional hooks:
//   void on_error(ParseError, const std::uint8_t* body, std::size_t len)
//
// Framing: the same "2-byte big-endian length, then body" layout is used by the
// .NASDAQ_ITCH50 files and by MoldUDP64 message blocks, so parse_stream serves both.

#include <cstddef>
#include <cstdint>

#include "itch/endian.hpp"
#include "itch/messages.hpp"

namespace itch {

enum class ParseError : std::uint8_t {
  kUnknownType,  // type byte not defined by ITCH 5.0 (frame skipped)
  kBadLength,    // frame length differs from the type's fixed size, or is 0 (frame skipped)
};

namespace detail {

template <class M, class H>
inline void deliver(const std::uint8_t* body, H& h) noexcept {
  if constexpr (requires(H& hh, const M& m) { hh.on(m); }) {
    h.on(M{{body}});
  }
}

template <class H>
inline void report(H& h, ParseError e, const std::uint8_t* body, std::size_t len) noexcept {
  if constexpr (requires(H& hh) { hh.on_error(e, body, len); }) {
    h.on_error(e, body, len);
  }
}

}  // namespace detail

// Dispatch one message body (no length prefix) of `len` bytes.
// Returns false, after reporting it, if the type is unknown or the length is wrong.
template <class H>
inline bool dispatch(const std::uint8_t* body, std::size_t len, H& h) noexcept {
  if (len == 0) [[unlikely]] {
    detail::report(h, ParseError::kBadLength, body, len);
    return false;
  }
  const std::uint8_t expected = kMessageSize[body[0]];
  if (expected == 0) [[unlikely]] {
    detail::report(h, ParseError::kUnknownType, body, len);
    return false;
  }
  if (len != expected) [[unlikely]] {
    detail::report(h, ParseError::kBadLength, body, len);
    return false;
  }

  switch (static_cast<char>(body[0])) {
    // Book messages first: they are ~95% of a trading day.
    case 'A': detail::deliver<AddOrder>(body, h); break;
    case 'D': detail::deliver<OrderDelete>(body, h); break;
    case 'U': detail::deliver<OrderReplace>(body, h); break;
    case 'E': detail::deliver<OrderExecuted>(body, h); break;
    case 'X': detail::deliver<OrderCancel>(body, h); break;
    case 'F': detail::deliver<AddOrderMpid>(body, h); break;
    case 'C': detail::deliver<OrderExecutedWithPrice>(body, h); break;
    case 'P': detail::deliver<Trade>(body, h); break;
    case 'Q': detail::deliver<CrossTrade>(body, h); break;
    case 'B': detail::deliver<BrokenTrade>(body, h); break;
    case 'S': detail::deliver<SystemEvent>(body, h); break;
    case 'R': detail::deliver<StockDirectory>(body, h); break;
    case 'H': detail::deliver<StockTradingAction>(body, h); break;
    case 'Y': detail::deliver<RegShoRestriction>(body, h); break;
    case 'L': detail::deliver<MarketParticipantPosition>(body, h); break;
    case 'V': detail::deliver<MwcbDeclineLevel>(body, h); break;
    case 'W': detail::deliver<MwcbStatus>(body, h); break;
    case 'K': detail::deliver<IpoQuotingPeriodUpdate>(body, h); break;
    case 'J': detail::deliver<LuldAuctionCollar>(body, h); break;
    case 'h': detail::deliver<OperationalHalt>(body, h); break;
    case 'I': detail::deliver<Noii>(body, h); break;
    case 'N': detail::deliver<RetailPriceImprovement>(body, h); break;
    case 'O': detail::deliver<DirectListingPriceDiscovery>(body, h); break;
    default: __builtin_unreachable();  // every nonzero kMessageSize entry is handled above
  }
  return true;
}

struct StreamResult {
  std::size_t consumed = 0;  // bytes of whole frames processed; the rest is a partial frame
  std::size_t messages = 0;  // frames dispatched successfully
  std::size_t errors = 0;    // frames skipped (unknown type / bad length)
};

// Walk a buffer of length-prefixed frames, dispatching each one. Stops at the first frame
// that is not wholly inside the buffer; `consumed` says where to resume once more bytes
// arrive. A bad frame is skipped by its length prefix and does not stop the walk.
template <class H>
inline StreamResult parse_stream(const std::uint8_t* buf, std::size_t len, H& h) noexcept {
  StreamResult r;
  std::size_t off = 0;
  while (len - off >= 2) {
    const std::size_t n = load_be16(buf + off);
    if (len - off - 2 < n) break;  // partial frame
    if (dispatch(buf + off + 2, n, h)) {
      ++r.messages;
    } else {
      ++r.errors;
    }
    off += 2 + n;
  }
  r.consumed = off;
  return r;
}

}  // namespace itch
