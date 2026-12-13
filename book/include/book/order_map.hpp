#pragma once
// Open-addressing hash map from order reference to slab index.
//
// Linear probing over a power-of-two table sized at construction for at most 50% load,
// so lookups stay short and nothing allocates after startup. Deletion uses backward
// shifting, so there are no tombstones and probe chains never degrade over a long day of
// add/delete churn.

#include <algorithm>
#include <bit>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace book {

class OrderMap {
 public:
  static constexpr std::uint32_t kNone = UINT32_MAX;

  // Holds up to `max_entries` keys. Throws at startup only.
  explicit OrderMap(std::size_t max_entries) {
    if (max_entries == 0 || max_entries > (std::size_t{1} << 31)) throw std::invalid_argument("OrderMap: bad capacity");
    const std::size_t cap = std::bit_ceil(max_entries * 2);
    slots_.assign(cap, Slot{0, kNone});
    mask_ = cap - 1;
    shift_ = static_cast<unsigned>(64 - std::countr_zero(cap));
    max_entries_ = max_entries;
  }

  [[nodiscard]] std::uint32_t find(std::uint64_t key) const noexcept {
    for (std::size_t i = home(key);; i = (i + 1) & mask_) {
      const Slot& s = slots_[i];
      if (s.val == kNone) return kNone;
      if (s.key == key) return s.val;
    }
  }

  // False if the key is already present or the map is at capacity.
  bool insert(std::uint64_t key, std::uint32_t val) noexcept {
    if (size_ >= max_entries_) [[unlikely]] return false;
    std::size_t i = home(key);
    for (;; i = (i + 1) & mask_) {
      Slot& s = slots_[i];
      if (s.val == kNone) break;
      if (s.key == key) return false;
    }
    slots_[i] = Slot{key, val};
    ++size_;
    return true;
  }

  // Removes the key and returns its value, or kNone if absent.
  std::uint32_t erase(std::uint64_t key) noexcept {
    std::size_t i = home(key);
    for (;; i = (i + 1) & mask_) {
      if (slots_[i].val == kNone) return kNone;
      if (slots_[i].key == key) break;
    }
    const std::uint32_t val = slots_[i].val;
    // Backward shift: pull later entries of the probe run into the hole whenever the hole
    // lies between their home slot and their current slot.
    for (std::size_t j = (i + 1) & mask_;; j = (j + 1) & mask_) {
      const Slot& s = slots_[j];
      if (s.val == kNone) break;
      const std::size_t h = home(s.key);
      if (((j - h) & mask_) >= ((j - i) & mask_)) {
        slots_[i] = s;
        i = j;
      }
    }
    slots_[i] = Slot{0, kNone};
    --size_;
    return val;
  }

  // Remove every entry (startup/recovery only: touches the whole table).
  void clear() noexcept {
    std::fill(slots_.begin(), slots_.end(), Slot{0, kNone});
    size_ = 0;
  }

  // Hint: pull the key's home slot into cache ahead of a find/insert/erase.
  void prefetch(std::uint64_t key) const noexcept { __builtin_prefetch(&slots_[home(key)], 1, 3); }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] std::size_t capacity() const noexcept { return max_entries_; }

 private:
  struct Slot {
    std::uint64_t key;
    std::uint32_t val;
  };

  // Fibonacci hashing: order refs are near-sequential, and the multiply spreads them.
  [[nodiscard]] std::size_t home(std::uint64_t key) const noexcept {
    return static_cast<std::size_t>((key * 0x9E3779B97F4A7C15ull) >> shift_);
  }

  std::vector<Slot> slots_;
  std::size_t mask_ = 0;
  unsigned shift_ = 0;
  std::size_t size_ = 0;
  std::size_t max_entries_ = 0;
};

}  // namespace book
