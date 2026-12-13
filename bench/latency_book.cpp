// latency_book: per-message book-update latency on real ITCH data, measured with the TSC.
//
//   latency_book <file> [--limit-mb N] [--cpu N] [--no-cross-check]
//
// Each book message (A/F/E/C/X/D/U) is timed individually: lfence+rdtsc before the Feed
// handler call and rdtscp+lfence after. Parsing and framing are outside the timed region.
// The fixed cost of the timing pair is calibrated and reported. It is NOT subtracted, so
// the numbers are an upper bound. Cycles convert to ns with a TSC frequency calibrated
// against steady_clock.
//
// Histograms are exact up to 2^16 cycles; anything above lands in an overflow bucket (max
// is still exact).

#include <sched.h>
#include <x86intrin.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <string_view>
#include <vector>

#include "book/feed.hpp"
#include "book/order_book.hpp"
#include "itch/parser.hpp"
#include "mapped_file.hpp"

namespace {

inline std::uint64_t tsc_start() noexcept {
  _mm_lfence();
  return __rdtsc();
}
inline std::uint64_t tsc_stop() noexcept {
  unsigned aux;
  const std::uint64_t t = __rdtscp(&aux);
  _mm_lfence();
  return t;
}

double calibrate_tsc_ghz() {
  const auto c0 = std::chrono::steady_clock::now();
  const std::uint64_t t0 = tsc_start();
  while (std::chrono::steady_clock::now() - c0 < std::chrono::milliseconds(200)) {
  }
  const std::uint64_t t1 = tsc_stop();
  const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - c0).count();
  return static_cast<double>(t1 - t0) / ns;
}

struct Histogram {
  static constexpr std::size_t kExact = 1 << 16;
  std::vector<std::uint64_t> counts = std::vector<std::uint64_t>(kExact + 1, 0);
  std::uint64_t n = 0, max = 0, sum = 0;

  void add(std::uint64_t cycles) noexcept {
    ++counts[std::min<std::uint64_t>(cycles, kExact)];
    ++n;
    sum += cycles;
    max = std::max(max, cycles);
  }
  // Smallest value v with at least q of the samples <= v (in cycles; kExact means overflow).
  [[nodiscard]] std::uint64_t quantile(double q) const {
    const auto target = static_cast<std::uint64_t>(q * static_cast<double>(n));
    std::uint64_t acc = 0;
    for (std::size_t i = 0; i <= kExact; ++i) {
      acc += counts[i];
      if (acc > target || (acc == n && n > 0)) return i;
    }
    return kExact;
  }
};

constexpr std::string_view kTypes = "AFECXDU";

struct Timed {
  book::Feed<book::OrderBooks>& feed;
  std::array<Histogram, 7>& hist;
  Histogram& all;

  template <class M>
  void on(const M& m) {
    if constexpr (requires { feed.on(m); }) {
      constexpr std::size_t idx = kTypes.find(M::kType);
      if constexpr (idx != std::string_view::npos) {
        const std::uint64_t t0 = tsc_start();
        feed.on(m);
        const std::uint64_t dt = tsc_stop() - t0;
        hist[idx].add(dt);
        all.add(dt);
      } else {
        feed.on(m);  // R, H, S, P, Q, B: not timed
      }
    }
  }
};

void row(const char* name, const Histogram& h, double ghz) {
  if (h.n == 0) return;
  auto ns = [&](std::uint64_t c) { return static_cast<double>(c) / ghz; };
  auto q = [&](double p) {
    const std::uint64_t c = h.quantile(p);
    return c >= Histogram::kExact ? -1.0 : ns(c);
  };
  std::printf("%-5s %12llu %8.1f %8.1f %8.1f %8.1f %9.1f %10.1f %11.1f\n", name, static_cast<unsigned long long>(h.n),
              ns(h.sum) / static_cast<double>(h.n), q(0.50), q(0.90), q(0.99), q(0.999), q(0.9999), ns(h.max));
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s <file> [--limit-mb N] [--cpu N] [--no-cross-check]\n", argv[0]);
    return 2;
  }
  std::size_t limit = 0;
  int cpu = -1;
  bool cross_check = true;
  for (int i = 2; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--limit-mb" && i + 1 < argc) limit = std::strtoull(argv[++i], nullptr, 10) << 20;
    else if (a == "--cpu" && i + 1 < argc) cpu = std::atoi(argv[++i]);
    else if (a == "--no-cross-check") cross_check = false;
    else {
      std::fprintf(stderr, "unknown option %s\n", argv[i]);
      return 2;
    }
  }
  try {
    if (cpu >= 0) {
      cpu_set_t set;
      CPU_ZERO(&set);
      CPU_SET(cpu, &set);
      if (sched_setaffinity(0, sizeof set, &set) != 0) std::perror("sched_setaffinity");
    }
    const tools::MappedFile f(argv[1]);
    const std::size_t size = limit && limit < f.size() ? limit : f.size();
    f.prefault(size);

    const double ghz = calibrate_tsc_ghz();
    Histogram overhead;
    for (int i = 0; i < 1'000'000; ++i) {
      const std::uint64_t t0 = tsc_start();
      overhead.add(tsc_stop() - t0);
    }

    auto books = std::make_unique<book::OrderBooks>(book::BookConfig{std::size_t{1} << 22, 64});
    auto feed = std::make_unique<book::Feed<book::OrderBooks>>(*books, cross_check);
    auto hist = std::make_unique<std::array<Histogram, 7>>();
    auto all = std::make_unique<Histogram>();
    Timed timed{*feed, *hist, *all};
    const auto w0 = std::chrono::steady_clock::now();
    const itch::StreamResult r = itch::parse_stream(f.data(), size, timed);
    const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - w0).count();

    std::printf("file %s, %zu MiB, %zu messages, wall %.2f s (timed run, includes TSC reads)\n", argv[1], size >> 20,
                r.messages, wall);
    std::printf("TSC %.3f GHz; timing overhead per sample: p50 %.1f ns, min %.1f ns (included below)\n", ghz,
                static_cast<double>(overhead.quantile(0.5)) / ghz, static_cast<double>(overhead.quantile(0.0)) / ghz);
    std::printf("cpu pin: %d (-1 = none); cross check: %s; book ops failed: %llu\n", cpu, cross_check ? "on" : "off",
                static_cast<unsigned long long>(feed->stats().failed()));
    std::printf("\nbook update latency, ns\n");
    std::printf("%-5s %12s %8s %8s %8s %8s %9s %10s %11s\n", "type", "count", "mean", "p50", "p90", "p99", "p99.9",
                "p99.99", "max");
    for (std::size_t i = 0; i < kTypes.size(); ++i) {
      const char name[2] = {kTypes[i], 0};
      row(name, (*hist)[i], ghz);
    }
    row("all", *all, ghz);
    std::printf("(-1 = above %zu cycles, the exact histogram range)\n", Histogram::kExact);
    return feed->stats().failed() == 0 ? 0 : 1;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
  }
}
