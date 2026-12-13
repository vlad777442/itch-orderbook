#pragma once
// A/B line arbiter for MoldUDP64.
//
// Delivers every message exactly once, in sequence order, from whichever source has it
// first: line A, line B or a retransmission. It keeps one next_expected sequence:
//   seq <  next             duplicate, dropped
//   seq == next             delivered immediately (zero-copy, from the packet buffer)
//   next < seq < next + W   held in the window until the gap before it fills
//   seq >= next + W         window overflow: dropped and counted (recovery must resync)
//
// The window is per message, not per packet. Each held message points into a pooled,
// reference-counted packet buffer, so packets from different sources can overlap or split
// ranges arbitrarily. Pool and window are allocated at construction; on_packet allocates
// nothing and does not throw.
//
// Gap handling is policy, so it lives in the receiver. The arbiter reports gap(): the first
// missing sequence and how far known data extends past it.

#include <cstdint>
#include <climits>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "net/moldudp64.hpp"

namespace net {

struct ArbiterStats {
  std::uint64_t packets = 0;
  std::uint64_t heartbeats = 0;
  std::uint64_t delivered = 0;
  std::uint64_t duplicates = 0;       // messages already delivered or already held
  std::uint64_t held = 0;             // messages that went through the window
  std::uint64_t overflow = 0;         // messages dropped: beyond the window
  std::uint64_t malformed = 0;        // packets shorter than their count says
  std::uint64_t wrong_session = 0;    // packets from another session, dropped
  std::uint64_t resyncs = 0;
};

struct Gap {
  std::uint64_t from;  // first missing sequence (== next_expected)
  std::uint64_t to;    // exclusive: first sequence known to be held or announced after it
};

class Arbiter {
 public:
  static constexpr std::uint32_t kNoBuffer = UINT32_MAX;

  // window: messages held beyond next_expected (power of two). pool: packet buffers.
  explicit Arbiter(std::size_t window = std::size_t{1} << 16, std::size_t pool = (std::size_t{1} << 16) + 64)
      : slots_(window), bufs_(pool), mask_(window - 1) {
    if (window == 0 || (window & (window - 1)) != 0) throw std::invalid_argument("Arbiter: window must be 2^k");
    for (std::size_t i = 0; i < pool; ++i) free_.push_back(static_cast<std::uint32_t>(pool - 1 - i));
  }

  // A buffer to recvmmsg into; kNoBuffer if the pool is exhausted.
  [[nodiscard]] std::uint32_t acquire() noexcept {
    if (free_.empty()) return kNoBuffer;
    const std::uint32_t b = free_.back();
    free_.pop_back();
    bufs_[b].refs = 1;  // the caller's reference, released at the end of on_packet
    return b;
  }
  // Return a buffer from acquire() that was not filled (e.g. recvmmsg returned fewer).
  void give_back(std::uint32_t b) noexcept { release(b); }
  [[nodiscard]] std::uint8_t* data(std::uint32_t b) noexcept { return bufs_[b].data; }
  [[nodiscard]] static constexpr std::size_t buffer_size() noexcept { return kMaxPacket; }

  // Process a received packet held in buffer b (from acquire). deliver(seq, body, len) is
  // called for each message that becomes deliverable, in order. Releases the caller's
  // reference to b.
  template <class Deliver>
  void on_packet(std::uint32_t b, std::size_t len, Deliver&& deliver) {
    const std::uint8_t* p = bufs_[b].data;
    const auto h = read_header(p, len);
    ++stats_.packets;
    if (!h) {
      ++stats_.malformed;
      release(b);
      return;
    }
    if (!have_session_) {
      session_ = h->session;
      have_session_ = true;
    } else if (h->session != session_) {
      ++stats_.wrong_session;
      release(b);
      return;
    }
    if (h->count == kHeartbeat || h->count == kEndOfSession) {
      ++stats_.heartbeats;
      if (h->count == kEndOfSession) end_seq_ = h->seq;
      if (h->seq > announced_) announced_ = h->seq;  // h->seq is one past the last sent
      release(b);
      return;
    }
    const bool ok = for_each_message(*h, p, len, [&](std::uint64_t seq, const std::uint8_t* body, std::size_t n) {
      if (seq + 1 > announced_) announced_ = seq + 1;
      if (seq < next_) {
        ++stats_.duplicates;
      } else if (seq == next_ && !paused_) {
        if (backlog()) {  // already held, waiting to be pumped
          ++stats_.duplicates;
          return;
        }
        deliver(seq, body, n);
        ++stats_.delivered;
        ++next_;
        drain(deliver);
      } else if (seq - next_ >= slots_.size()) {
        ++stats_.overflow;
      } else {
        Slot& s = slots_[seq & mask_];
        if (s.buf != kNoBuffer && s.seq == seq) {
          ++stats_.duplicates;
        } else {
          if (s.buf != kNoBuffer) clear(s);  // cannot happen within one window; never leak a ref
          s = Slot{seq, b, static_cast<std::uint32_t>(body - p), static_cast<std::uint16_t>(n)};
          ++bufs_[b].refs;
          ++stats_.held;
          ++held_now_;
        }
      }
    });
    if (!ok) ++stats_.malformed;
    release(b);
  }

  // Missing data: next_expected .. first held/announced sequence after it. `to == from`
  // means no gap.
  [[nodiscard]] Gap gap() const noexcept {
    if (announced_ <= next_) return {next_, next_};
    if (held_now_ == 0) return {next_, announced_};
    // First held sequence after next_ (scan is bounded by the window; only called on gaps).
    for (std::uint64_t s = next_; s < announced_ && s - next_ < slots_.size(); ++s) {
      const Slot& sl = slots_[s & mask_];
      if (sl.buf != kNoBuffer && sl.seq == s) return {next_, s};
    }
    return {next_, announced_};
  }

  // After a snapshot as of `seq` has been applied: the next message to deliver is seq + 1.
  // Held messages at or before seq are dropped; later ones are delivered via deliver().
  template <class Deliver>
  void resync(std::uint64_t seq, Deliver&& deliver) {
    ++stats_.resyncs;
    if (seq + 1 > next_) {
      for (std::uint64_t s = next_; s <= seq && s - next_ < slots_.size(); ++s) {
        Slot& sl = slots_[s & mask_];
        if (sl.buf != kNoBuffer && sl.seq == s) clear(sl);
      }
      // Anything held further than one window past the old next_ is stale too: sweep.
      if (seq + 1 - next_ >= slots_.size()) {
        for (Slot& sl : slots_) {
          if (sl.buf != kNoBuffer && sl.seq <= seq) clear(sl);
        }
      }
      next_ = seq + 1;
      if (announced_ < next_) announced_ = next_;
    }
    drain(deliver);
  }

  // Deliver held messages that are now in order, up to the drain budget. With a finite
  // budget, the owner calls this from its poll loop until backlog() is false, so a large
  // release (gap filled, resync) never stalls socket draining.
  template <class Deliver>
  void pump(Deliver&& deliver) {
    drain(deliver);
  }
  [[nodiscard]] bool backlog() const noexcept {
    const Slot& s = slots_[next_ & mask_];
    return s.buf != kNoBuffer && s.seq == next_;
  }
  // While paused, nothing is delivered: in-order messages are held like out-of-order ones
  // (used while a snapshot is being loaded in steps).
  void set_paused(bool p) noexcept { paused_ = p; }
  [[nodiscard]] bool paused() const noexcept { return paused_; }
  // Most messages one on_packet/resync/pump call delivers from the window (default: all).
  void set_drain_budget(std::size_t n) noexcept { drain_budget_ = n == 0 ? 1 : n; }

  void set_next(std::uint64_t seq) noexcept {
    next_ = seq;
    if (announced_ < next_) announced_ = next_;
  }

  [[nodiscard]] std::uint64_t next_expected() const noexcept { return next_; }
  [[nodiscard]] std::uint64_t announced() const noexcept { return announced_; }
  [[nodiscard]] bool ended() const noexcept { return end_seq_ != 0 && next_ >= end_seq_; }
  [[nodiscard]] std::uint64_t end_seq() const noexcept { return end_seq_; }
  [[nodiscard]] bool have_session() const noexcept { return have_session_; }
  [[nodiscard]] const Session& session() const noexcept { return session_; }
  [[nodiscard]] std::size_t held_now() const noexcept { return held_now_; }
  [[nodiscard]] std::size_t free_buffers() const noexcept { return free_.size(); }
  [[nodiscard]] std::size_t window() const noexcept { return slots_.size(); }
  [[nodiscard]] const ArbiterStats& stats() const noexcept { return stats_; }

 private:
  struct Slot {
    std::uint64_t seq = 0;
    std::uint32_t buf = kNoBuffer;
    std::uint32_t off = 0;
    std::uint16_t len = 0;
  };
  struct Buffer {
    std::uint8_t data[kMaxPacket];
    std::uint32_t refs = 0;
  };

  void release(std::uint32_t b) noexcept {
    if (--bufs_[b].refs == 0) free_.push_back(b);
  }
  void clear(Slot& s) noexcept {
    release(s.buf);
    s.buf = kNoBuffer;
    --held_now_;
  }

  template <class Deliver>
  void drain(Deliver& deliver) {
    for (std::size_t k = drain_budget_; k != 0 && held_now_ != 0 && !paused_; --k) {  // deliver may pause
      Slot& s = slots_[next_ & mask_];
      if (s.buf == kNoBuffer || s.seq != next_) return;
      deliver(next_, bufs_[s.buf].data + s.off, s.len);
      ++stats_.delivered;
      ++next_;
      clear(s);
    }
  }

  std::vector<Slot> slots_;
  std::vector<Buffer> bufs_;
  std::vector<std::uint32_t> free_;
  std::size_t mask_;
  std::size_t held_now_ = 0;
  std::size_t drain_budget_ = SIZE_MAX;
  bool paused_ = false;
  std::uint64_t next_ = 1;       // MoldUDP64 sequences start at 1
  std::uint64_t announced_ = 1;  // one past the highest sequence known to exist
  std::uint64_t end_seq_ = 0;
  Session session_{};
  bool have_session_ = false;
  ArbiterStats stats_;
};

}  // namespace net
