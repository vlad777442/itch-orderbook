// Google Benchmark suite for the parser and the optimized book.
//
//   ./build/bench/bench_book [--benchmark_filter=...] [--benchmark_repetitions=5]
//
// Synthetic benchmarks are seeded and need no data. The *_RealData benchmarks replay an
// in-memory copy of the first ITCH_BENCH_MB MiB (default 1024) of the file named by
// ITCH_FILE, and are skipped when ITCH_FILE is unset.

#include <benchmark/benchmark.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#include "book/feed.hpp"
#include "book/order_book.hpp"
#include "book/order_map.hpp"
#include "itch/parser.hpp"
#include "mapped_file.hpp"
#include "workload.hpp"

namespace {

// ------------------------------------------------------------------ order map

void BM_OrderMap_FindHit(benchmark::State& state) {
  const auto n = static_cast<std::size_t>(state.range(0));
  book::OrderMap m(n);
  std::vector<std::uint64_t> keys(n);
  for (std::size_t i = 0; i < n; ++i) {
    keys[i] = 1'000'000 + i * 3;
    m.insert(keys[i], static_cast<std::uint32_t>(i));
  }
  std::mt19937_64 rng(1);
  std::vector<std::uint64_t> probe(1 << 16);
  for (auto& k : probe) k = keys[rng() % n];
  std::size_t i = 0;
  for (auto _ : state) {
    benchmark::DoNotOptimize(m.find(probe[i++ & (probe.size() - 1)]));
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_OrderMap_FindHit)->Arg(1 << 10)->Arg(1 << 16)->Arg(1 << 21);

void BM_OrderMap_InsertErase(benchmark::State& state) {
  const auto n = static_cast<std::size_t>(state.range(0));
  book::OrderMap m(n + 1);
  for (std::size_t i = 0; i < n; ++i) m.insert(i, static_cast<std::uint32_t>(i));
  std::uint64_t oldest = 0, next = n;
  for (auto _ : state) {
    m.erase(oldest++);
    m.insert(next++, 0);
  }
  state.SetItemsProcessed(state.iterations() * 2);
}
BENCHMARK(BM_OrderMap_InsertErase)->Arg(1 << 10)->Arg(1 << 16)->Arg(1 << 21);

// ------------------------------------------------------------------ book, synthetic flow

// Args: target live orders, symbols. Each iteration applies the whole workload to a fresh book.
void BM_Book_SyntheticFlow(benchmark::State& state) {
  const auto live = static_cast<std::size_t>(state.range(0));
  const auto symbols = static_cast<std::size_t>(state.range(1));
  const std::vector<bench::Op> ops = bench::make_workload(live + 2'000'000, live, symbols, 42);
  std::size_t bad = 0;
  for (auto _ : state) {
    state.PauseTiming();
    auto b = std::make_unique<book::OrderBooks>(book::BookConfig{live * 2 + 1024, 64});
    state.ResumeTiming();
    for (const bench::Op& op : ops) {
      book::Status s;
      switch (op.kind) {
        case bench::Op::kAdd: s = b->add(op.ref, op.loc, op.side, op.shares, op.price); break;
        case bench::Op::kDelete: s = b->remove(op.ref); break;
        case bench::Op::kReplace: s = b->replace(op.ref, op.new_ref, op.shares, op.price); break;
        case bench::Op::kExecute: s = b->execute(op.ref, op.shares); break;
        default: s = b->cancel(op.ref, op.shares); break;
      }
      bad += s != book::Status::kOk;
    }
    benchmark::DoNotOptimize(b->live_orders());
    state.PauseTiming();
    b.reset();
    state.ResumeTiming();
  }
  if (bad != 0) state.SkipWithError("workload produced failed book operations");
  state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(ops.size()));
}
BENCHMARK(BM_Book_SyntheticFlow)
    ->Args({10'000, 100})
    ->Args({1'000'000, 100})
    ->Args({1'000'000, 5000})
    ->Unit(benchmark::kMillisecond)
    ->UseRealTime();

// ------------------------------------------------------------------ real data

struct CountAll {
  std::size_t n = 0;
  template <class M>
  void on(const M&) { ++n; }
};

// Parse-only handler: reads one field of every message so the decode is not optimized away.
struct Touch {
  std::uint64_t sum = 0;
  template <class M>
  void on(const M& m) { sum += m.timestamp(); }
};

struct RealData {
  std::vector<std::uint8_t> bytes;
  std::size_t messages = 0;
};

const RealData* real_data() {
  static const std::unique_ptr<RealData> data = []() -> std::unique_ptr<RealData> {
    const char* path = std::getenv("ITCH_FILE");
    if (path == nullptr) return nullptr;
    const char* mb = std::getenv("ITCH_BENCH_MB");
    const std::size_t limit = (mb ? std::strtoull(mb, nullptr, 10) : 1024) << 20;
    const tools::MappedFile f(path);
    auto d = std::make_unique<RealData>();
    // Copy whole frames only, so every pass parses cleanly to the end.
    const std::size_t n = std::min(limit, f.size());
    CountAll all;
    const itch::StreamResult r = itch::parse_stream(f.data(), n, all);
    d->bytes.assign(f.data(), f.data() + r.consumed);
    d->messages = r.messages;
    return d;
  }();
  return data.get();
}

void BM_Parse_RealData(benchmark::State& state) {
  const RealData* d = real_data();
  if (d == nullptr) {
    state.SkipWithError("set ITCH_FILE to run");
    return;
  }
  for (auto _ : state) {
    Touch t;
    itch::StreamResult r = itch::parse_stream(d->bytes.data(), d->bytes.size(), t);
    benchmark::DoNotOptimize(r.consumed);
    benchmark::DoNotOptimize(t.sum);
  }
  state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(d->messages));
  state.SetBytesProcessed(state.iterations() * static_cast<std::int64_t>(d->bytes.size()));
}
BENCHMARK(BM_Parse_RealData)->Unit(benchmark::kMillisecond)->UseRealTime();

// Arg: 1 = with the crossed-book check (as replay_offline), 0 = without.
void BM_Replay_RealData(benchmark::State& state) {
  const RealData* d = real_data();
  if (d == nullptr) {
    state.SkipWithError("set ITCH_FILE to run");
    return;
  }
  const bool check = state.range(0) != 0;
  for (auto _ : state) {
    state.PauseTiming();
    auto b = std::make_unique<book::OrderBooks>(book::BookConfig{std::size_t{1} << 22, 64});
    auto feed = std::make_unique<book::Feed<book::OrderBooks>>(*b, check);
    state.ResumeTiming();
    itch::StreamResult r = itch::parse_stream(d->bytes.data(), d->bytes.size(), *feed);
    benchmark::DoNotOptimize(r.consumed);
    state.PauseTiming();
    if (feed->stats().failed() != 0) state.SkipWithError("book operations failed");
    feed.reset();
    b.reset();
    state.ResumeTiming();
  }
  state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(d->messages));
}
BENCHMARK(BM_Replay_RealData)->Arg(1)->Arg(0)->Unit(benchmark::kMillisecond)->UseRealTime();

// parse_stream_batched with prefetch hooks; template arg = batch size. Cross check off,
// to compare with BM_Replay_RealData/0.
template <std::size_t B>
void BM_ReplayBatched_RealData(benchmark::State& state) {
  const RealData* d = real_data();
  if (d == nullptr) {
    state.SkipWithError("set ITCH_FILE to run");
    return;
  }
  for (auto _ : state) {
    state.PauseTiming();
    auto b = std::make_unique<book::OrderBooks>(book::BookConfig{std::size_t{1} << 22, 64});
    auto feed = std::make_unique<book::Feed<book::OrderBooks>>(*b, false);
    state.ResumeTiming();
    itch::StreamResult r = itch::parse_stream_batched<B>(d->bytes.data(), d->bytes.size(), *feed);
    benchmark::DoNotOptimize(r.consumed);
    state.PauseTiming();
    if (feed->stats().failed() != 0) state.SkipWithError("book operations failed");
    feed.reset();
    b.reset();
    state.ResumeTiming();
  }
  state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(d->messages));
}
BENCHMARK_TEMPLATE(BM_ReplayBatched_RealData, 1)->Unit(benchmark::kMillisecond)->UseRealTime();
BENCHMARK_TEMPLATE(BM_ReplayBatched_RealData, 4)->Unit(benchmark::kMillisecond)->UseRealTime();
BENCHMARK_TEMPLATE(BM_ReplayBatched_RealData, 8)->Unit(benchmark::kMillisecond)->UseRealTime();
BENCHMARK_TEMPLATE(BM_ReplayBatched_RealData, 16)->Unit(benchmark::kMillisecond)->UseRealTime();
BENCHMARK_TEMPLATE(BM_ReplayBatched_RealData, 32)->Unit(benchmark::kMillisecond)->UseRealTime();

}  // namespace

BENCHMARK_MAIN();
