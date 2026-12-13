// replay_offline: rebuild every symbol's book from a .NASDAQ_ITCH50 file.
//
//   replay_offline <file> [--book opt|baseline] [--verify] [--checkpoint-mb N]
//                         [--max-orders N] [--no-cross-check]
//
//   --book      which implementation to replay and time (default opt)
//   --verify    instead of a timed run, drive the optimized book and the std::map
//               baseline in lockstep through one pass, and compare full-depth books
//               (every level, every order in queue order) and share flows for all
//               symbols every --checkpoint-mb MiB of input (default 256) and at the end
//   --limit-mb  replay only the first N MiB (a quick check; the open is in the first ~1.5 GiB)
//   --max-orders  slab / hash-map capacity for the optimized book (default 2^23)
//   --hash-out F  instead of a timed run, write golden book hashes to F: for each selected
//               symbol, book::book_hash of its full-depth book after every --hash-every
//               messages (default 10,000,000) and after the last message. Lines are
//               "<seq> <symbol> <locate> <hash>", where seq is the 1-based message number in
//               the file (the MoldUDP64 sequence number in Phase 4)
//   --symbols S top100 (default: the 100 symbols with the most book messages), all, or a
//               comma-separated list of symbols
//
// Reports book-operation results (every E/C/X/D/U must hit a live order with enough
// shares), crossed/locked inside markets during continuous trading, per-symbol share
// conservation, and timing.
//
// Exit code 0 only if every book op succeeded, shares are conserved for every symbol and,
// with --verify, both books agree.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "book/baseline/baseline_book.hpp"
#include "book/feed.hpp"
#include "book/hash.hpp"
#include "book/order_book.hpp"
#include "itch/parser.hpp"
#include "mapped_file.hpp"

namespace {

struct Options {
  const char* path = nullptr;
  bool baseline = false;
  bool verify = false;
  bool cross_check = true;
  std::size_t max_orders = std::size_t{1} << 23;
  std::size_t checkpoint_bytes = std::size_t{256} << 20;
  std::size_t limit_bytes = 0;  // 0 = whole file
  const char* hash_out = nullptr;
  std::uint64_t hash_every = 10'000'000;
  std::string symbols = "top100";
};

// The part of the file being replayed. With --limit-mb it ends mid-file, and the walk
// stops at the last whole frame.
struct Input {
  const std::uint8_t* p;
  std::size_t n;
  bool limited;
  [[nodiscard]] const std::uint8_t* data() const noexcept { return p; }
  [[nodiscard]] std::size_t size() const noexcept { return n; }
  [[nodiscard]] bool complete(std::size_t consumed) const noexcept { return limited || consumed == n; }
};

int usage(const char* argv0) {
  std::fprintf(stderr,
               "usage: %s <file.NASDAQ_ITCH50> [--book opt|baseline] [--verify] [--checkpoint-mb N] "
               "[--limit-mb N] [--max-orders N] [--no-cross-check]\n"
               "       %s <file.NASDAQ_ITCH50> --hash-out FILE [--symbols top100|all|SYM,SYM] [--hash-every N]\n",
               argv0, argv0);
  return 2;
}

template <class Books>
struct Run {
  book::FeedStats stats;
  itch::StreamResult parse;
  double secs = 0;
};

template <class Books>
Run<Books> replay(const Input& f, Books& books, bool cross_check) {
  auto feed = std::make_unique<book::Feed<Books>>(books, cross_check);
  Run<Books> r;
  const auto t0 = std::chrono::steady_clock::now();
  // Batched walk: the optimized feed prefetches 8 messages ahead (the baseline has no
  // hooks and gets plain dispatch). Same results as parse_stream; see bench_book.
  r.parse = itch::parse_stream_batched<8>(f.data(), f.size(), *feed);
  const auto t1 = std::chrono::steady_clock::now();
  r.secs = std::chrono::duration<double>(t1 - t0).count();
  r.stats = feed->stats();
  return r;
}

template <class Books>
void report(const char* name, const Run<Books>& r) {
  const std::uint64_t total = r.parse.messages + r.parse.errors;
  std::printf("[%s] %llu messages in %.3f s: %.1f M msg/s, %.1f ns/msg\n", name,
              static_cast<unsigned long long>(total), r.secs, static_cast<double>(total) / r.secs / 1e6,
              r.secs * 1e9 / static_cast<double>(total));
  std::printf("[%s] book ops:", name);
  for (std::size_t i = 0; i < r.stats.status.size(); ++i) {
    std::printf(" %s=%llu", book::to_string(static_cast<book::Status>(i)),
                static_cast<unsigned long long>(r.stats.status[i]));
  }
  std::printf("\n[%s] trades P=%llu Q=%llu B=%llu; continuous-trading checks %llu, crossed %llu, locked %llu\n", name,
              static_cast<unsigned long long>(r.stats.trades), static_cast<unsigned long long>(r.stats.cross_trades),
              static_cast<unsigned long long>(r.stats.broken_trades),
              static_cast<unsigned long long>(r.stats.cross_checks), static_cast<unsigned long long>(r.stats.crossed),
              static_cast<unsigned long long>(r.stats.locked));
  std::printf("[%s] settling after open/resume: %llu settled, %llu crossed checks while settling (not violations)\n",
              name, static_cast<unsigned long long>(r.stats.settles),
              static_cast<unsigned long long>(r.stats.crossed_settling));
}

template <class Books>
std::size_t conservation_failures(const Books& books);

// Share flows summed over all symbols; compare with verify_counts.py (meatpy) totals.
template <class Books>
void print_flow_totals(const char* name, const Books& books) {
  book::Flows t;
  for (std::size_t i = 0; i < book::kMaxLocates; ++i) {
    const book::Flows f = books.flows(static_cast<book::Locate>(i));
    t.added += f.added;
    t.executed += f.executed;
    t.cancelled += f.cancelled;
    t.removed += f.removed;
  }
  std::printf("[%s] share flows: added %llu, executed %llu, cancelled %llu, removed %llu, open %llu\n", name,
              static_cast<unsigned long long>(t.added), static_cast<unsigned long long>(t.executed),
              static_cast<unsigned long long>(t.cancelled), static_cast<unsigned long long>(t.removed),
              static_cast<unsigned long long>(t.open()));
}

void print_cross_events(const book::FeedStats& st, const book::OrderBooks& books) {
  const std::size_t n = std::min<std::uint64_t>(st.crossed, book::FeedStats::kKeepEvents);
  if (n == 0) return;
  std::printf("first %zu crossed events (time, locate, symbol, bid, ask):\n", n);
  for (std::size_t i = 0; i < n; ++i) {
    const book::CrossEvent& e = st.first_crossed[i];
    const std::uint64_t ns = e.timestamp;
    std::printf("  %02llu:%02llu:%02llu.%09llu  %5u  %.8s  %u.%04u > %u.%04u\n",
                static_cast<unsigned long long>(ns / 3'600'000'000'000ull),
                static_cast<unsigned long long>(ns / 60'000'000'000ull % 60),
                static_cast<unsigned long long>(ns / 1'000'000'000ull % 60),
                static_cast<unsigned long long>(ns % 1'000'000'000ull), e.locate, books.stock(e.locate).data(),
                e.bid / 10000, e.bid % 10000, e.ask / 10000, e.ask % 10000);
  }
}

// Forwards every message to two feeds.
template <class A, class B>
struct Tee {
  A& a;
  B& b;
  template <class M>
  void on(const M& m) {
    if constexpr (requires { a.on(m); }) a.on(m);
    if constexpr (requires { b.on(m); }) b.on(m);
  }
};

// Compare every symbol's full-depth book and flows. Returns the number that differ.
std::size_t compare_all(const book::OrderBooks& opt, const book::baseline::OrderBooks& base, std::size_t& nonempty,
                        std::size_t& orders) {
  std::size_t diff = 0;
  for (std::size_t i = 0; i < book::kMaxLocates; ++i) {
    const auto loc = static_cast<book::Locate>(i);
    const book::BookSnap a = opt.snapshot(loc);
    if (!a.bids.empty() || !a.asks.empty()) ++nonempty;
    for (const auto& l : a.bids) orders += l.orders.size();
    for (const auto& l : a.asks) orders += l.orders.size();
    if (!(a == base.snapshot(loc)) || !(opt.flows(loc) == base.flows(loc))) {
      if (diff < 10) std::printf("  books differ for locate %zu (%.8s)\n", i, opt.stock(loc).data());
      ++diff;
    }
  }
  return diff;
}

bool verify(const Input& file, const Options& o) {
  auto opt = std::make_unique<book::OrderBooks>(book::BookConfig{o.max_orders, 64});
  auto base = std::make_unique<book::baseline::OrderBooks>();
  auto fa = std::make_unique<book::Feed<book::OrderBooks>>(*opt, o.cross_check);
  auto fb = std::make_unique<book::Feed<book::baseline::OrderBooks>>(*base, o.cross_check);
  Tee<book::Feed<book::OrderBooks>, book::Feed<book::baseline::OrderBooks>> tee{*fa, *fb};

  std::size_t off = 0, checkpoints = 0, diffs = 0, messages = 0, errors = 0;
  std::size_t max_nonempty = 0, max_orders_seen = 0;
  const auto t0 = std::chrono::steady_clock::now();
  while (off < file.size()) {
    const std::size_t len = std::min(o.checkpoint_bytes, file.size() - off);
    const itch::StreamResult r = itch::parse_stream(file.data() + off, len, tee);
    messages += r.messages;
    errors += r.errors;
    if (r.consumed == 0) break;  // only a partial frame left: truncated file
    off += r.consumed;
    std::size_t nonempty = 0, orders = 0;
    const std::size_t d = compare_all(*opt, *base, nonempty, orders);
    ++checkpoints;
    diffs += d;
    max_nonempty = std::max(max_nonempty, nonempty);
    max_orders_seen = std::max(max_orders_seen, orders);
    std::printf("[verify] checkpoint %3zu at msg %10zu: %5zu non-empty books, %8zu orders: %s\n", checkpoints,
                messages, nonempty, orders, d == 0 ? "identical" : "MISMATCH");
    std::fflush(stdout);
  }
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

  const book::FeedStats& sa = fa->stats();
  const book::FeedStats& sb = fb->stats();
  std::printf("[verify] %zu messages, %zu checkpoints in %.1f s; up to %zu non-empty books and %zu orders compared "
              "at one checkpoint\n",
              messages, checkpoints, secs, max_nonempty, max_orders_seen);
  std::printf("[verify] stats opt vs baseline: ok %llu/%llu, failed %llu/%llu, crossed %llu/%llu\n",
              static_cast<unsigned long long>(sa.ok()), static_cast<unsigned long long>(sb.ok()),
              static_cast<unsigned long long>(sa.failed()), static_cast<unsigned long long>(sb.failed()),
              static_cast<unsigned long long>(sa.crossed), static_cast<unsigned long long>(sb.crossed));
  const std::size_t bad = conservation_failures(*opt);
  const bool ok = diffs == 0 && errors == 0 && file.complete(off) && sa.failed() == 0 && sb.failed() == 0 &&
                  sa.ok() == sb.ok() && sa.crossed == sb.crossed && bad == 0 &&
                  opt->live_orders() == base->live_orders();
  std::printf("[verify] %s: %zu checkpoint mismatches, share conservation %s\n", ok ? "identical" : "MISMATCH", diffs,
              bad == 0 ? "ok" : "BROKEN");
  print_flow_totals("opt", *opt);
  print_cross_events(sa, *opt);
  return ok;
}

// Per-symbol share conservation: flows say what should rest in the book; levels say what does.
template <class Books>
std::size_t conservation_failures(const Books& books) {
  std::size_t bad = 0;
  for (std::size_t i = 0; i < book::kMaxLocates; ++i) {
    const auto loc = static_cast<book::Locate>(i);
    if (books.flows(loc).open() != books.open_shares(loc)) {
      if (bad < 10) {
        std::printf("  conservation broken for locate %zu: flows %llu, book %llu\n", i,
                    static_cast<unsigned long long>(books.flows(loc).open()),
                    static_cast<unsigned long long>(books.open_shares(loc)));
      }
      ++bad;
    }
  }
  return bad;
}

// ------------------------------------------------------------------ golden hashes

// First pass: symbol names, and book messages per locate (to rank symbols by activity).
struct SymbolScan {
  std::vector<std::string> names = std::vector<std::string>(book::kMaxLocates);
  std::vector<std::uint64_t> book_msgs = std::vector<std::uint64_t>(book::kMaxLocates, 0);
  void on(const itch::StockDirectory& m) { names[m.stock_locate()] = std::string(m.stock()); }
  void on(const itch::AddOrder& m) { ++book_msgs[m.stock_locate()]; }  // also F
  void on(const itch::OrderExecuted& m) { ++book_msgs[m.stock_locate()]; }  // also C
  void on(const itch::OrderCancel& m) { ++book_msgs[m.stock_locate()]; }
  void on(const itch::OrderDelete& m) { ++book_msgs[m.stock_locate()]; }
  void on(const itch::OrderReplace& m) { ++book_msgs[m.stock_locate()]; }
};

std::string trim(std::string s) {
  while (!s.empty() && s.back() == ' ') s.pop_back();
  return s;
}

std::vector<book::Locate> select_symbols(const SymbolScan& scan, const std::string& spec) {
  std::vector<book::Locate> out;
  if (spec == "all" || spec.rfind("top", 0) == 0) {
    for (std::size_t i = 0; i < book::kMaxLocates; ++i) {
      if (scan.book_msgs[i] > 0) out.push_back(static_cast<book::Locate>(i));
    }
    if (spec != "all") {
      const std::size_t n = std::strtoull(spec.c_str() + 3, nullptr, 10);
      std::stable_sort(out.begin(), out.end(),
                       [&](book::Locate a, book::Locate b) { return scan.book_msgs[a] > scan.book_msgs[b]; });
      if (out.size() > n) out.resize(n);
      std::sort(out.begin(), out.end());
    }
    return out;
  }
  std::size_t start = 0;
  while (start <= spec.size()) {
    const std::size_t comma = std::min(spec.find(',', start), spec.size());
    const std::string sym = spec.substr(start, comma - start);
    bool found = false;
    for (std::size_t i = 0; i < book::kMaxLocates && !found; ++i) {
      if (!scan.names[i].empty() && trim(scan.names[i]) == sym) {
        out.push_back(static_cast<book::Locate>(i));
        found = true;
      }
    }
    if (!found) throw std::invalid_argument("symbol not in stock directory: " + sym);
    start = comma + 1;
  }
  return out;
}

// Applies each message to the feed, then numbers it; every `every` messages, hashes the
// selected books.
struct Checkpointer {
  book::Feed<book::OrderBooks>& feed;
  const book::OrderBooks& books;
  const std::vector<book::Locate>& symbols;
  const SymbolScan& scan;
  std::FILE* out;
  std::uint64_t every;
  std::uint64_t seq = 0;
  std::uint64_t last_written = 0;
  std::size_t lines = 0;

  template <class M>
  void on(const M& m) {
    if constexpr (requires { feed.on(m); }) feed.on(m);
    tick();
  }
  void on_error(itch::ParseError, const std::uint8_t*, std::size_t) { tick(); }
  void tick() {
    if (++seq % every == 0) write();
  }
  void write() {
    for (book::Locate loc : symbols) {
      std::fprintf(out, "%llu %s %u %016llx\n", static_cast<unsigned long long>(seq), trim(scan.names[loc]).c_str(),
                   loc, static_cast<unsigned long long>(book::book_hash(books.snapshot(loc))));
      ++lines;
    }
    last_written = seq;
  }
};

bool write_hashes(const Input& file, const Options& o) {
  SymbolScan scan;
  itch::parse_stream(file.data(), file.size(), scan);
  const std::vector<book::Locate> symbols = select_symbols(scan, o.symbols);

  std::FILE* out = std::fopen(o.hash_out, "w");
  if (out == nullptr) throw std::runtime_error(std::string("cannot write ") + o.hash_out);
  std::fprintf(out, "# golden book hashes: %s, %zu bytes, symbols=%s (%zu), every %llu messages + end\n", o.path,
               file.size(), o.symbols.c_str(), symbols.size(), static_cast<unsigned long long>(o.hash_every));
  std::fprintf(out, "# <seq> <symbol> <locate> <fnv1a64 of full-depth book after message seq>\n");

  auto books = std::make_unique<book::OrderBooks>(book::BookConfig{o.max_orders, 64});
  auto feed = std::make_unique<book::Feed<book::OrderBooks>>(*books, o.cross_check);
  Checkpointer cp{*feed, *books, symbols, scan, out, o.hash_every};
  const itch::StreamResult r = itch::parse_stream(file.data(), file.size(), cp);
  if (cp.last_written != cp.seq) cp.write();  // end of input
  std::fclose(out);

  std::uint64_t book_msgs = 0;
  for (book::Locate loc : symbols) book_msgs += scan.book_msgs[loc];
  std::printf("[hash] %zu symbols (%llu book messages, %.1f%% of all), %llu messages, %zu hash lines -> %s\n",
              symbols.size(), static_cast<unsigned long long>(book_msgs),
              100.0 * static_cast<double>(book_msgs) / static_cast<double>(feed->stats().ok() + feed->stats().failed()),
              static_cast<unsigned long long>(cp.seq), cp.lines, o.hash_out);
  return r.errors == 0 && file.complete(r.consumed) && feed->stats().failed() == 0;
}

}  // namespace

int main(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--verify") {
      o.verify = true;
    } else if (a == "--no-cross-check") {
      o.cross_check = false;
    } else if (a == "--book" && i + 1 < argc) {
      const std::string_view v = argv[++i];
      if (v == "baseline") o.baseline = true;
      else if (v != "opt") return usage(argv[0]);
    } else if (a == "--checkpoint-mb" && i + 1 < argc) {
      o.checkpoint_bytes = std::strtoull(argv[++i], nullptr, 10) << 20;
      if (o.checkpoint_bytes == 0) return usage(argv[0]);
    } else if (a == "--hash-out" && i + 1 < argc) {
      o.hash_out = argv[++i];
    } else if (a == "--hash-every" && i + 1 < argc) {
      o.hash_every = std::strtoull(argv[++i], nullptr, 10);
      if (o.hash_every == 0) return usage(argv[0]);
    } else if (a == "--symbols" && i + 1 < argc) {
      o.symbols = argv[++i];
    } else if (a == "--limit-mb" && i + 1 < argc) {
      o.limit_bytes = std::strtoull(argv[++i], nullptr, 10) << 20;
    } else if (a == "--max-orders" && i + 1 < argc) {
      o.max_orders = std::strtoull(argv[++i], nullptr, 10);
    } else if (!a.empty() && a[0] == '-') {
      return usage(argv[0]);
    } else if (o.path == nullptr) {
      o.path = argv[i];
    } else {
      return usage(argv[0]);
    }
  }
  if (o.path == nullptr) return usage(argv[0]);

  try {
    const tools::MappedFile mapped(o.path);
    const bool limited = o.limit_bytes != 0 && o.limit_bytes < mapped.size();
    const Input file{mapped.data(), limited ? o.limit_bytes : mapped.size(), limited};
    mapped.prefault(file.size());
    if (limited) std::printf("replaying the first %zu MiB of %zu MiB\n", file.size() >> 20, mapped.size() >> 20);
    bool ok = true;

    if (o.hash_out != nullptr) {
      ok = write_hashes(file, o);
    } else if (o.verify) {
      ok = verify(file, o);
    } else if (o.baseline) {
      auto base = std::make_unique<book::baseline::OrderBooks>();
      const auto r = replay(file, *base, o.cross_check);
      report("baseline", r);
      std::printf("[baseline] live orders at end %zu\n", base->live_orders());
      ok = r.stats.failed() == 0 && r.parse.errors == 0 && file.complete(r.parse.consumed);
    } else {
      auto opt = std::make_unique<book::OrderBooks>(book::BookConfig{o.max_orders, 64});
      const auto r = replay(file, *opt, o.cross_check);
      report("opt", r);
      std::printf("[opt] live orders at end %zu, peak %zu of %zu; level vector growths %llu\n", opt->live_orders(),
                  opt->peak_orders(), opt->max_orders(), static_cast<unsigned long long>(opt->level_growths()));
      const std::size_t bad = conservation_failures(*opt);
      std::printf("[opt] share conservation: %s (%zu symbols failing)\n", bad == 0 ? "ok" : "BROKEN", bad);
      print_flow_totals("opt", *opt);
      print_cross_events(r.stats, *opt);
      ok = r.stats.failed() == 0 && r.parse.errors == 0 && file.complete(r.parse.consumed) && bad == 0;
    }

    std::printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
  }
}
