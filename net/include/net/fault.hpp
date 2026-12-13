#pragma once
// Seeded packet fault injector, one per line. Same seed and same input give the same output.
//
// For each packet submitted, independently:
//   drop      with probability `drop`: never sent
//   duplicate with probability `duplicate`: sent twice
//   reorder   with probability `reorder`: held back and released after 1..reorder_depth
//             later packets, so it arrives late
// Held packets are copied (this runs on the sender side, not the hot receive path).

#include <cstdint>
#include <cstring>
#include <random>
#include <vector>

namespace net {

struct FaultConfig {
  double drop = 0;
  double reorder = 0;
  double duplicate = 0;
  std::uint32_t reorder_depth = 8;
  std::uint64_t seed = 1;
  [[nodiscard]] bool any() const noexcept { return drop > 0 || reorder > 0 || duplicate > 0; }
};

struct FaultStats {
  std::uint64_t in = 0, sent = 0, dropped = 0, duplicated = 0, reordered = 0;
};

class FaultInjector {
 public:
  explicit FaultInjector(const FaultConfig& c) : cfg_(c), rng_(c.seed) {}

  // send(const uint8_t*, size_t) is called zero or more times, now or for later packets.
  template <class Send>
  void submit(const std::uint8_t* p, std::size_t len, Send&& send) {
    ++stats_.in;
    if (roll() < cfg_.drop) {
      ++stats_.dropped;
    } else if (roll() < cfg_.reorder) {
      ++stats_.reordered;
      const auto delay = 1 + static_cast<std::uint32_t>(rng_() % cfg_.reorder_depth);
      held_.push_back(Held{std::vector<std::uint8_t>(p, p + len), delay});
    } else {
      emit(p, len, send);
      if (roll() < cfg_.duplicate) {
        ++stats_.duplicated;
        emit(p, len, send);
      }
    }
    // Every submitted packet counts down the held ones; release those that are due.
    for (std::size_t i = 0; i < held_.size();) {
      if (--held_[i].after == 0) {
        emit(held_[i].bytes.data(), held_[i].bytes.size(), send);
        held_[i] = std::move(held_.back());
        held_.pop_back();
      } else {
        ++i;
      }
    }
  }

  // Send everything still held (end of stream).
  template <class Send>
  void flush(Send&& send) {
    for (auto& h : held_) emit(h.bytes.data(), h.bytes.size(), send);
    held_.clear();
  }

  [[nodiscard]] const FaultStats& stats() const noexcept { return stats_; }

 private:
  struct Held {
    std::vector<std::uint8_t> bytes;
    std::uint32_t after;
  };
  double roll() { return std::uniform_real_distribution<double>(0.0, 1.0)(rng_); }
  template <class Send>
  void emit(const std::uint8_t* p, std::size_t len, Send& send) {
    ++stats_.sent;
    send(p, len);
  }

  FaultConfig cfg_;
  std::mt19937_64 rng_;
  std::vector<Held> held_;
  FaultStats stats_;
};

}  // namespace net
