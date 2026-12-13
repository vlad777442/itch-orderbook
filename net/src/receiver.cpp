// itch_receiver: rebuild books from MoldUDP64 A/B multicast with gap recovery, and check
// them against golden hashes.
//
//   itch_receiver [options]
//     --a HOST:PORT --b HOST:PORT     lines (defaults match itch_replayer)
//     --retx HOST:PORT                retransmit server (default 127.0.0.1:31100)
//     --snap HOST:PORT                snapshot server (default 127.0.0.1:31200)
//     --golden FILE                   golden hashes from `replay_offline --hash-out`
//     --gap-timeout-us N              gap age before the first retransmit request (default 1000)
//     --retx-timeout-us N             wait for a retransmission before asking again (default 5000)
//     --retx-attempts N               requests per gap before falling back to a snapshot (default 4)
//     --window N                      arbiter window, messages, power of two (default 2^22). It must
//                                     cover the messages that arrive while a snapshot is fetched and
//                                     loaded, or the snapshot is stale on arrival.
//     --pool N                        packet buffers (default 2^18)
//     --min-compared F                fail unless this fraction of golden checkpoints was actually
//                                     compared, not skipped by a snapshot (default 0.5)
//     --max-orders N                  book capacity (default 2^23)
//     --idle-timeout-s N              give up after N s without packets (default 10)
//     --drain-budget N                most held messages released per poll iteration (default 2048)
//     --load-budget N                 snapshot orders loaded per poll iteration (default 2048)
//     --cpu N                         pin to a CPU
//     --no-numa-local                 keep the default memory policy (and automatic NUMA balancing)
//
// One thread busy-polls both lines and the retransmit socket with recvmmsg into arbiter
// buffers. The arbiter delivers in sequence order straight into the book feed. Recovery
// policy for a gap that both lines lost:
//   1. after --gap-timeout-us, request a retransmission of the gap from the server
//   2. re-request every --retx-timeout-us while the gap does not move, up to --retx-attempts
//   3. then fetch a TCP snapshot as of seq N >= the highest known sequence, load it, and
//      resume at N+1 using buffered messages after N
// Exit code 0 only if the session completed and every compared checkpoint matched.

#include <sched.h>
#include <sys/resource.h>
#include <sys/socket.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "book/feed.hpp"
#include "book/hash.hpp"
#include "book/order_book.hpp"
#include "itch/parser.hpp"
#include "net/arbiter.hpp"
#include "net/moldudp64.hpp"
#include "net/snapshot.hpp"
#include "net/udp.hpp"

namespace {

using Clock = std::chrono::steady_clock;

std::int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

struct Options {
  net::Endpoint a{"239.192.1.1", 31001}, b{"239.192.1.2", 31002};
  net::Endpoint retx{"127.0.0.1", 31100}, snap{"127.0.0.1", 31200};
  const char* golden = nullptr;
  std::int64_t gap_timeout_ns = 1'000'000;
  std::int64_t retx_timeout_ns = 5'000'000;
  unsigned retx_attempts = 4;
  std::size_t window = std::size_t{1} << 22;  // ~3.5 s of the full day's average rate
  std::size_t pool = std::size_t{1} << 18;    // packet buffers (1.5 KB each)
  double min_compared = 0.5;
  std::size_t max_orders = std::size_t{1} << 23;
  unsigned idle_timeout_s = 10;
  std::size_t drain_budget = 2048;
  std::size_t load_budget = 2048;
  int cpu = -1;
  bool numa_local = true;
};

struct Checkpoint {
  std::uint64_t seq;
  std::vector<std::pair<book::Locate, std::uint64_t>> expect;  // locate -> hash
  std::vector<std::string> names;
};

std::vector<Checkpoint> load_golden(const char* path) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error(std::string("cannot read golden file ") + path);
  std::vector<Checkpoint> cps;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::istringstream ss(line);
    std::uint64_t seq;
    std::string sym, hex;
    unsigned loc;
    if (!(ss >> seq >> sym >> loc >> hex)) throw std::runtime_error("bad golden line: " + line);
    if (cps.empty() || cps.back().seq != seq) cps.push_back({seq, {}, {}});
    cps.back().expect.emplace_back(static_cast<book::Locate>(loc), std::stoull(hex, nullptr, 16));
    cps.back().names.push_back(sym);
  }
  return cps;
}

struct Stats {
  std::uint64_t packets[3] = {0, 0, 0};  // A, B, retransmit
  std::uint64_t recv_calls = 0;
  std::uint64_t pool_exhausted = 0;
  std::uint64_t gaps = 0;               // distinct gaps that outlived the gap timeout
  std::uint64_t retx_requests = 0;
  std::uint64_t snapshots = 0;
  std::uint64_t snapshot_failures = 0;
  std::uint64_t snapshots_stale = 0;
  std::int64_t max_iter_ns = 0;  // longest poll-loop iteration (socket buffers must cover it)
  std::uint64_t slow_iters = 0;  // iterations over 2 ms
  std::uint64_t slow_by[4] = {};  // ... of which: golden check, snapshot fetch/load, backlog, other  // arrived after the gap was already filled; discarded
  std::uint64_t parse_errors = 0;
  std::uint64_t cp_matched = 0, cp_mismatched = 0, cp_skipped = 0;  // per checkpoint
  std::uint64_t sym_mismatches = 0;
};

class Receiver {
 public:
  explicit Receiver(const Options& o)
      : o_(o),
        arb_(o.window, o.pool),
        books_(std::make_unique<book::OrderBooks>(book::BookConfig{o.max_orders, 64})),
        feed_(std::make_unique<book::Feed<book::OrderBooks>>(*books_, true)),
        fa_(net::multicast_receiver(o.a)),
        fb_(net::multicast_receiver(o.b)),
        fr_(net::udp_bound({"127.0.0.1", 0}, true)) {
    if (o.golden) cps_ = load_golden(o.golden);
    arb_.set_drain_budget(o.drain_budget);
    retx_addr_ = net::to_sockaddr(o.retx);
  }

  int run() {
    const std::int64_t start = now_ns();
    std::int64_t last_packet = start;
    std::int64_t first_packet = 0;
    while (!arb_.ended() || checking_) {  // finish a comparison started by the last message
      const std::size_t got = poll(fa_.get(), 0) + poll(fb_.get(), 1) + poll(fr_.get(), 2);
      if (checking_) check_step();
      if (arb_.backlog()) arb_.pump(deliver_);
      const std::int64_t now = now_ns();
      if (prev_iter_ != 0) {
        const std::int64_t d = now - prev_iter_;
        if (d > stats_.max_iter_ns) stats_.max_iter_ns = d;
        if (d > 2'000'000) {
          ++stats_.slow_iters;
          ++stats_.slow_by[iter_checked_ ? 0 : was_loading_ ? 1 : was_backlog_ ? 2 : 3];
        }
      }
      iter_checked_ = false;
      was_loading_ = loading_ || snap_fd_;
      was_backlog_ = arb_.backlog();
      prev_iter_ = now;
      if (got > 0) {
        last_packet = now;
        if (first_packet == 0) first_packet = now;
      } else if (!arb_.backlog() && !loading_ && !checking_ && now - last_packet > static_cast<std::int64_t>(o_.idle_timeout_s) * 1'000'000'000) {
        std::fprintf(stderr, "[receiver] no packets for %u s; next expected %llu, announced %llu\n", o_.idle_timeout_s,
                     static_cast<unsigned long long>(arb_.next_expected()),
                     static_cast<unsigned long long>(arb_.announced()));
        break;
      }
      if (arb_.have_session() && !checking_) recover(now);
    }
    const double secs = static_cast<double>(now_ns() - (first_packet ? first_packet : start)) / 1e9;
    return report(secs);
  }

 private:
  // Receive one batch from fd into arbiter buffers and process it. Returns packets received.
  std::size_t poll(int fd, int src) {
    constexpr int kBatch = 32;
    mmsghdr msgs[kBatch];
    iovec iov[kBatch];
    std::uint32_t bufs[kBatch];
    int k = 0;
    for (; k < kBatch; ++k) {
      bufs[k] = arb_.acquire();
      if (bufs[k] == net::Arbiter::kNoBuffer) {
        ++stats_.pool_exhausted;
        break;
      }
      iov[k] = {arb_.data(bufs[k]), net::Arbiter::buffer_size()};
      msgs[k] = {};
      msgs[k].msg_hdr.msg_iov = &iov[k];
      msgs[k].msg_hdr.msg_iovlen = 1;
    }
    const int n = k > 0 ? ::recvmmsg(fd, msgs, static_cast<unsigned>(k), MSG_DONTWAIT, nullptr) : 0;
    ++stats_.recv_calls;
    const int got = n > 0 ? n : 0;
    for (int i = 0; i < got; ++i) {
      arb_.on_packet(bufs[i], msgs[i].msg_len, deliver_);
    }
    for (int i = got; i < k; ++i) arb_.give_back(bufs[i]);
    stats_.packets[src] += static_cast<std::uint64_t>(got);
    return static_cast<std::size_t>(got);
  }

  // Called by the arbiter for each message, in sequence order.
  void deliver(std::uint64_t seq, const std::uint8_t* body, std::size_t len) {
    if (!itch::dispatch(body, len, *feed_)) ++stats_.parse_errors;
    if (next_cp_ < cps_.size() && seq == cps_[next_cp_].seq) {
      // Freeze the books at this sequence and compare a few symbols per loop iteration,
      // so the comparison never stalls socket draining.
      checking_ = &cps_[next_cp_++];
      check_pos_ = 0;
      check_bad_ = 0;
      arb_.set_paused(true);
    }
  }

  // Compare up to kPerStep symbols of the pending checkpoint; resume delivery when done.
  void check_step() {
    constexpr std::size_t kPerStep = 2;
    iter_checked_ = true;
    const Checkpoint& cp = *checking_;
    for (std::size_t k = 0; k < kPerStep && check_pos_ < cp.expect.size(); ++k, ++check_pos_) {
      const auto [loc, want] = cp.expect[check_pos_];
      const std::uint64_t h = book::book_hash_live(*books_, loc);
      if (h != want) {
        if (stats_.sym_mismatches < 10) {
          std::fprintf(stderr, "[receiver] MISMATCH at seq %llu: %s locate %u hash %016llx, golden %016llx\n",
                       static_cast<unsigned long long>(cp.seq), cp.names[check_pos_].c_str(), loc,
                       static_cast<unsigned long long>(h), static_cast<unsigned long long>(want));
        }
        ++stats_.sym_mismatches;
        ++check_bad_;
      }
    }
    if (check_pos_ < cp.expect.size()) return;
    (check_bad_ == 0 ? stats_.cp_matched : stats_.cp_mismatched)++;
    checking_ = nullptr;
    arb_.set_paused(false);
  }

  void recover(std::int64_t now) {
    if (poll_snapshot()) return;
    const net::Gap g = arb_.gap();
    if (g.from >= g.to) {
      gap_from_ = 0;
      return;
    }
    if (g.from != gap_from_) {  // a new gap, or the old one moved: restart the clock
      gap_from_ = g.from;
      gap_since_ = now;
      last_request_ = 0;
      attempts_ = 0;
      counted_ = false;
    }
    if (now - gap_since_ < o_.gap_timeout_ns) return;
    if (!counted_) {
      ++stats_.gaps;
      counted_ = true;
    }
    if (last_request_ != 0 && now - last_request_ < o_.retx_timeout_ns) return;
    if (attempts_ < o_.retx_attempts) {
      request(g);
      last_request_ = now;
      ++attempts_;
      return;
    }
    start_snapshot();
    gap_from_ = 0;
  }

  void request(const net::Gap& g) {
    std::uint8_t req[net::kHeaderLen];
    const std::uint64_t n = std::min<std::uint64_t>(g.to - g.from, 0xFFFE);
    net::write_header(req, arb_.session(), g.from, static_cast<std::uint16_t>(n));
    ::sendto(fr_.get(), req, sizeof req, 0, reinterpret_cast<const sockaddr*>(&retx_addr_), sizeof retx_addr_);
    ++stats_.retx_requests;
  }

  // Asynchronous snapshot fetch: connect and send the request, then read the reply in
  // pieces from the poll loop, so both lines keep draining into the arbiter window while
  // the snapshot is in flight.
  void start_snapshot() {
    snap_want_ = std::max(arb_.announced(), arb_.next_expected()) - 1;
    snap_t0_ = now_ns();
    try {
      snap_fd_ = net::tcp_connect(o_.snap);
      std::uint8_t req[8];
      net::store_be64(req, snap_want_);
      if (!net::write_all(snap_fd_.get(), req, 8)) throw std::runtime_error("send snapshot request");
      net::set_nonblocking(snap_fd_.get());
      snap_got_ = 0;
      snap_sized_ = false;
    } catch (const std::exception& e) {
      snap_fd_ = net::Fd();
      ++stats_.snapshot_failures;
      std::fprintf(stderr, "[receiver] snapshot failed: %s\n", e.what());
    }
  }

  // Returns true while the fetch is still in progress.
  bool poll_snapshot() {
    if (loading_) return load_step();
    if (!snap_fd_) return false;
    std::uint8_t* dst = snap_sized_ ? snap_data_.get() : snap_hdr_;
    const std::size_t want = snap_sized_ ? snap_size_ : sizeof snap_hdr_;
    // At most 256 KB per call, so one call never stalls socket draining.
    const std::size_t chunk = std::min<std::size_t>(want - snap_got_, 256 << 10);
    const ssize_t r = ::recv(snap_fd_.get(), dst + snap_got_, chunk, MSG_DONTWAIT);
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return true;
    if (r <= 0) return finish_snapshot("connection closed early");
    if (snap_sized_) {
      // Checksum the body incrementally as it arrives (all but the trailing 8 bytes).
      const std::size_t body = snap_size_ - 8;
      const std::size_t lo = snap_got_, hi = std::min(snap_got_ + static_cast<std::size_t>(r), body);
      if (hi > lo) snap_hash_ = net::detail::fnv(dst + lo, hi - lo, snap_hash_);
    }
    snap_got_ += static_cast<std::size_t>(r);
    if (snap_got_ < want) return true;
    if (!snap_sized_) {
      const std::uint64_t n = itch::load_be64(snap_hdr_);
      if (n < net::kSnapHeader + 8 || n > (std::uint64_t{1} << 34)) return finish_snapshot("snapshot size implausible");
      if (n > snap_cap_) {
        snap_data_.reset(new std::uint8_t[n]);  // uninitialized: no zero-fill pass
        snap_cap_ = n;
      }
      snap_size_ = n;
      snap_got_ = 0;
      snap_sized_ = true;
      snap_hash_ = net::detail::kFnvBasis;
      return true;
    }
    return finish_snapshot(nullptr);
  }

  // Transfer complete (or failed): validate, then start loading in steps with delivery paused.
  bool finish_snapshot(const char* io_error) {
    snap_fd_ = net::Fd();
    if (!io_error && itch::load_be64(snap_data_.get() + 12) < arb_.next_expected()) {
      // The gap was filled while the snapshot was in flight: the books are already past it.
      ++stats_.snapshots_stale;
      return false;
    }
    const std::string err = io_error ? io_error : loader_.begin(snap_data_.get(), snap_size_, *feed_, &snap_hash_);
    if (!err.empty()) {
      ++stats_.snapshot_failures;
      std::fprintf(stderr, "[receiver] snapshot failed: %s\n", err.c_str());
      return false;
    }
    arb_.set_paused(true);
    loading_ = true;
    load_t0_ = now_ns();
    return true;
  }

  // One bounded slice of loading. Returns true while loading continues.
  bool load_step() {
    if (!loader_.step(o_.load_budget)) return true;
    loading_ = false;
    arb_.set_paused(false);
    if (!loader_.error().empty()) {
      // Books are partly loaded: unrecoverable here.
      throw std::runtime_error("snapshot load failed: " + loader_.error());
    }
    const net::SnapshotInfo& info = loader_.info();
    // Checkpoints inside the jumped-over range cannot be compared.
    while (next_cp_ < cps_.size() && cps_[next_cp_].seq <= info.seq) {
      ++stats_.cp_skipped;
      ++next_cp_;
    }
    ++stats_.snapshots;
    const std::int64_t now = now_ns();
    std::fprintf(stderr, "[receiver] snapshot loaded: seq %llu (asked >= %llu, next was %llu, %zu held), %llu orders; "
                         "%.1f ms total, %.1f ms loading\n",
                 static_cast<unsigned long long>(info.seq), static_cast<unsigned long long>(snap_want_),
                 static_cast<unsigned long long>(arb_.next_expected()), arb_.held_now(),
                 static_cast<unsigned long long>(info.orders), static_cast<double>(now - snap_t0_) / 1e6,
                 static_cast<double>(now - load_t0_) / 1e6);
    arb_.resync(info.seq, deliver_);
    return false;
  }

  int report(double secs) {
    const net::ArbiterStats& a = arb_.stats();
    const book::FeedStats& f = feed_->stats();
    const std::uint64_t delivered = a.delivered;
    std::printf("[receiver] session %s: delivered %llu messages (next %llu, end %llu) in %.2f s, %.2f M msg/s\n",
                arb_.ended() ? "complete" : "INCOMPLETE", static_cast<unsigned long long>(delivered),
                static_cast<unsigned long long>(arb_.next_expected()), static_cast<unsigned long long>(arb_.end_seq()),
                secs, static_cast<double>(delivered) / secs / 1e6);
    std::printf("[receiver] packets A %llu, B %llu, retransmit %llu; duplicate msgs %llu, held out-of-order %llu, "
                "window overflow %llu, malformed %llu\n",
                static_cast<unsigned long long>(stats_.packets[0]), static_cast<unsigned long long>(stats_.packets[1]),
                static_cast<unsigned long long>(stats_.packets[2]), static_cast<unsigned long long>(a.duplicates),
                static_cast<unsigned long long>(a.held), static_cast<unsigned long long>(a.overflow),
                static_cast<unsigned long long>(a.malformed));
    std::printf("[receiver] poll loop: longest iteration %.2f ms, %llu over 2 ms (golden check %llu, snapshot %llu, "
                "backlog %llu, other %llu)\n",
                static_cast<double>(stats_.max_iter_ns) / 1e6, static_cast<unsigned long long>(stats_.slow_iters),
                static_cast<unsigned long long>(stats_.slow_by[0]), static_cast<unsigned long long>(stats_.slow_by[1]),
                static_cast<unsigned long long>(stats_.slow_by[2]), static_cast<unsigned long long>(stats_.slow_by[3]));
    {
      rusage ru{};
      ::getrusage(RUSAGE_SELF, &ru);
      std::printf("[receiver] process: %ld minor / %ld major page faults, %ld voluntary / %ld involuntary context "
                  "switches\n", ru.ru_minflt, ru.ru_majflt, ru.ru_nvcsw, ru.ru_nivcsw);
    }
    if (stats_.pool_exhausted) std::printf("[receiver] packet pool exhausted %llu times\n", static_cast<unsigned long long>(stats_.pool_exhausted));
    std::printf("[receiver] recovery: %llu gaps past timeout, %llu retransmit requests, %llu snapshots (%llu failed, "
                "%llu stale)\n",
                static_cast<unsigned long long>(stats_.gaps), static_cast<unsigned long long>(stats_.retx_requests),
                static_cast<unsigned long long>(stats_.snapshots), static_cast<unsigned long long>(stats_.snapshot_failures),
                static_cast<unsigned long long>(stats_.snapshots_stale));
    std::printf("[receiver] book: ops ok %llu, failed %llu, parse errors %llu; crossed %llu, locked %llu\n",
                static_cast<unsigned long long>(f.ok()), static_cast<unsigned long long>(f.failed()),
                static_cast<unsigned long long>(stats_.parse_errors), static_cast<unsigned long long>(f.crossed),
                static_cast<unsigned long long>(f.locked));
    bool ok = arb_.ended() && stats_.parse_errors == 0;
    if (!cps_.empty()) {
      std::printf("[receiver] golden checkpoints: %llu matched, %llu MISMATCHED (%llu symbol hashes), %llu skipped by "
                  "snapshot, of %zu\n",
                  static_cast<unsigned long long>(stats_.cp_matched), static_cast<unsigned long long>(stats_.cp_mismatched),
                  static_cast<unsigned long long>(stats_.sym_mismatches), static_cast<unsigned long long>(stats_.cp_skipped),
                  cps_.size());
      ok = ok && stats_.cp_mismatched == 0 && stats_.cp_matched + stats_.cp_skipped == cps_.size() &&
           stats_.cp_matched > 0 &&
           static_cast<double>(stats_.cp_matched) >= o_.min_compared * static_cast<double>(cps_.size());
    }
    // Without a snapshot, every book op must have hit a live order. After a snapshot,
    // flows restart, but op validity still holds.
    ok = ok && f.failed() == 0;
    std::printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
  }

  const Options& o_;
  net::Arbiter arb_;
  std::unique_ptr<book::OrderBooks> books_;
  std::unique_ptr<book::Feed<book::OrderBooks>> feed_;
  net::Fd fa_, fb_, fr_;
  sockaddr_in retx_addr_{};
  std::vector<Checkpoint> cps_;
  std::size_t next_cp_ = 0;
  Stats stats_;
  std::uint64_t gap_from_ = 0;
  std::int64_t gap_since_ = 0, last_request_ = 0;
  unsigned attempts_ = 0;
  bool counted_ = false;
  net::Fd snap_fd_;
  std::uint8_t snap_hdr_[8] = {};
  std::unique_ptr<std::uint8_t[]> snap_data_;
  std::size_t snap_cap_ = 0, snap_size_ = 0;
  std::uint64_t snap_hash_ = 0;
  std::size_t snap_got_ = 0;
  bool snap_sized_ = false;
  std::uint64_t snap_want_ = 0;
  std::int64_t snap_t0_ = 0;
  net::SnapshotLoader loader_;
  bool loading_ = false;
  std::int64_t load_t0_ = 0;
  std::int64_t prev_iter_ = 0;
  const Checkpoint* checking_ = nullptr;
  std::size_t check_pos_ = 0, check_bad_ = 0;
  bool iter_checked_ = false, was_loading_ = false, was_backlog_ = false;
  // Bound once so the arbiter gets a reference to a stable callable.
  struct Deliver {
    Receiver* r;
    void operator()(std::uint64_t seq, const std::uint8_t* body, std::size_t len) const { r->deliver(seq, body, len); }
  } deliver_{this};
};

int usage(const char* argv0) {
  std::fprintf(stderr, "usage: %s [--a H:P] [--b H:P] [--retx H:P] [--snap H:P] [--golden FILE] [--gap-timeout-us N]\n"
                       "  [--retx-timeout-us N] [--retx-attempts N] [--window N] [--pool N] [--min-compared F] [--max-orders N] [--idle-timeout-s N] "
                       "[--drain-budget N] [--load-budget N] [--cpu N] [--no-numa-local]\n", argv0);
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    auto val = [&]() -> const char* {
      if (i + 1 >= argc) throw std::invalid_argument("missing value for " + std::string(a));
      return argv[++i];
    };
    try {
      if (a == "--a") o.a = net::parse_endpoint(val());
      else if (a == "--b") o.b = net::parse_endpoint(val());
      else if (a == "--retx") o.retx = net::parse_endpoint(val());
      else if (a == "--snap") o.snap = net::parse_endpoint(val());
      else if (a == "--golden") o.golden = val();
      else if (a == "--gap-timeout-us") o.gap_timeout_ns = std::atoll(val()) * 1000;
      else if (a == "--retx-timeout-us") o.retx_timeout_ns = std::atoll(val()) * 1000;
      else if (a == "--retx-attempts") o.retx_attempts = static_cast<unsigned>(std::atoi(val()));
      else if (a == "--window") o.window = std::strtoull(val(), nullptr, 10);
      else if (a == "--pool") o.pool = std::strtoull(val(), nullptr, 10);
      else if (a == "--min-compared") o.min_compared = std::atof(val());
      else if (a == "--max-orders") o.max_orders = std::strtoull(val(), nullptr, 10);
      else if (a == "--idle-timeout-s") o.idle_timeout_s = static_cast<unsigned>(std::atoi(val()));
      else if (a == "--cpu") o.cpu = std::atoi(val());
      else if (a == "--no-numa-local") o.numa_local = false;
      else if (a == "--drain-budget") o.drain_budget = std::strtoull(val(), nullptr, 10);
      else if (a == "--load-budget") o.load_budget = std::strtoull(val(), nullptr, 10);
      else return usage(argv[0]);
    } catch (const std::exception& e) {
      std::fprintf(stderr, "%s\n", e.what());
      return usage(argv[0]);
    }
  }
  try {
    if (o.cpu >= 0) {
      cpu_set_t set;
      CPU_ZERO(&set);
      CPU_SET(o.cpu, &set);
      if (::sched_setaffinity(0, sizeof set, &set) != 0) std::perror("sched_setaffinity");
    }
    const int node = o.numa_local ? net::prefer_local_numa_node() : -1;
    if (o.numa_local) std::fprintf(stderr, "[receiver] memory policy: prefer NUMA node %d (NUMA balancing off)\n", node);
    auto r = std::make_unique<Receiver>(o);
    std::fprintf(stderr, "[receiver] joined %s:%u and %s:%u; waiting for data\n", o.a.host.c_str(), o.a.port,
                 o.b.host.c_str(), o.b.port);
    return r->run();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[receiver] %s\n", e.what());
    return 1;
  }
}
