#pragma once
// MoldUDP64 framing.
//
// Downstream packet:  session[10] | sequence u64 BE | count u16 BE | count x (len u16 BE | message)
//   sequence = sequence number of the first message in the packet
//   count 0       = heartbeat; sequence is the next message to be sent
//   count 0xFFFF  = end of session; sequence is one past the last message
// Request packet (receiver -> retransmit server): session[10] | sequence u64 | count u16
//
// Message blocks use the same 2-byte length prefix as the .NASDAQ_ITCH50 file, so packets
// are built by copying file frames verbatim.

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>

#include "itch/endian.hpp"

namespace net {

inline constexpr std::size_t kSessionLen = 10;
inline constexpr std::size_t kHeaderLen = 20;
inline constexpr std::uint16_t kHeartbeat = 0;
inline constexpr std::uint16_t kEndOfSession = 0xFFFF;
inline constexpr std::size_t kMaxPacket = 1472;  // fits a 1500-byte Ethernet MTU over UDP/IPv4

using Session = std::array<char, kSessionLen>;

struct Header {
  Session session;
  std::uint64_t seq;
  std::uint16_t count;
};

inline void store_be16(std::uint8_t* p, std::uint16_t v) noexcept {
  p[0] = static_cast<std::uint8_t>(v >> 8);
  p[1] = static_cast<std::uint8_t>(v);
}
inline void store_be64(std::uint8_t* p, std::uint64_t v) noexcept {
  for (int i = 0; i < 8; ++i) p[i] = static_cast<std::uint8_t>(v >> (56 - 8 * i));
}

inline void write_header(std::uint8_t* p, const Session& s, std::uint64_t seq, std::uint16_t count) noexcept {
  std::memcpy(p, s.data(), kSessionLen);
  store_be64(p + 10, seq);
  store_be16(p + 18, count);
}

[[nodiscard]] inline std::optional<Header> read_header(const std::uint8_t* p, std::size_t len) noexcept {
  if (len < kHeaderLen) return std::nullopt;
  Header h;
  std::memcpy(h.session.data(), p, kSessionLen);
  h.seq = itch::load_be64(p + 10);
  h.count = itch::load_be16(p + 18);
  return h;
}

// Iterate the message blocks of a data packet: f(seq, body, len). Returns false (after
// visiting the blocks that fit) if the packet is shorter than its count says.
template <class F>
inline bool for_each_message(const Header& h, const std::uint8_t* p, std::size_t len, F&& f) {
  std::size_t off = kHeaderLen;
  for (std::uint16_t i = 0; i < h.count; ++i) {
    if (len - off < 2) return false;
    const std::size_t n = itch::load_be16(p + off);
    if (len - off - 2 < n) return false;
    f(h.seq + i, p + off + 2, n);
    off += 2 + n;
  }
  return true;
}

// Appends length-prefixed messages to a packet buffer until the next one would not fit.
class PacketBuilder {
 public:
  PacketBuilder(std::uint8_t* buf, std::size_t cap, const Session& s, std::uint64_t first_seq) noexcept
      : buf_(buf), cap_(cap), session_(s), seq_(first_seq) {}

  // `frame` is a whole block: 2-byte length + body. Returns false if it does not fit.
  bool add_frame(const std::uint8_t* frame, std::size_t frame_len) noexcept {
    if (len_ + frame_len > cap_ || count_ == kEndOfSession - 1) return false;
    std::memcpy(buf_ + len_, frame, frame_len);
    len_ += frame_len;
    ++count_;
    return true;
  }
  // Writes the header; returns the packet length.
  std::size_t finish() noexcept {
    write_header(buf_, session_, seq_, count_);
    return len_;
  }
  [[nodiscard]] std::uint16_t count() const noexcept { return count_; }
  [[nodiscard]] std::uint64_t first_seq() const noexcept { return seq_; }

 private:
  std::uint8_t* buf_;
  std::size_t cap_;
  Session session_;
  std::uint64_t seq_;
  std::size_t len_ = kHeaderLen;
  std::uint16_t count_ = 0;
};

}  // namespace net
