// itch_replayer: replay an ITCH 5.0 file as MoldUDP64 over two multicast lines (A/B), with
// seeded per-line faults, plus the retransmit (UDP) and snapshot (TCP) servers.
//
//   itch_replayer <file> [options]
//     --limit-mb N           replay only the first N MiB (whole frames)
//     --a HOST:PORT          line A group (default 239.192.1.1:31001)
//     --b HOST:PORT          line B group (default 239.192.1.2:31002)
//     --retx HOST:PORT       retransmit server (default 127.0.0.1:31100)
//     --snap HOST:PORT       snapshot server (default 127.0.0.1:31200)
//     --pps N                packets per second per line (default 80000; 0 = unpaced)
//     --drop P --reorder P --dup P   per-line fault rates (default 0)
//     --seed S               fault seed (line A uses S*2+1, line B S*2+2; default 1)
//     --retx-window N        retransmit only the last N sent messages (default 0 = all)
//     --retx-drop P          ignore this fraction of retransmit requests (seeded)
//     --max-msgs N           messages per packet cap (default 0 = as many as fit)
//     --start-delay-ms N     wait before sending, for receivers to join (default 500)
//     --linger-s N           after the end, keep serving until N s pass without requests (default 5)
//     --max-orders N         replica book capacity (default 2^23)
//
// Sequence numbers are message numbers in the file, from 1, so they match the golden
// hashes from `replay_offline --hash-out`.

#include <sys/socket.h>
#include <sys/time.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "book/feed.hpp"
#include "book/order_book.hpp"
#include "itch/parser.hpp"
#include "mapped_file.hpp"
#include "net/fault.hpp"
#include "net/moldudp64.hpp"
#include "net/snapshot.hpp"
#include "net/udp.hpp"

namespace {

using Clock = std::chrono::steady_clock;

struct Options {
  const char* path = nullptr;
  std::size_t limit = 0;
  net::Endpoint a{"239.192.1.1", 31001}, b{"239.192.1.2", 31002};
  net::Endpoint retx{"127.0.0.1", 31100}, snap{"127.0.0.1", 31200};
  double pps = 80'000;
  net::FaultConfig fault;
  std::uint64_t retx_window = 0;
  double retx_drop = 0;
  unsigned max_msgs = 0;
  unsigned start_delay_ms = 500;
  unsigned linger_s = 5;
  std::size_t max_orders = std::size_t{1} << 23;
};

constexpr std::uint64_t kIndexStride = 1024;

// The replayed data plus a sparse index: offset of message seq k*kIndexStride + 1.
struct Data {
  const std::uint8_t* p;
  std::size_t size;
  std::uint64_t messages = 0;
  std::vector<std::uint64_t> index;

  Data(const std::uint8_t* d, std::size_t n) : p(d), size(n) {
    std::size_t off = 0;
    while (size - off >= 2) {
      const std::size_t fl = itch::load_be16(p + off);
      if (size - off - 2 < fl) break;
      if (messages % kIndexStride == 0) index.push_back(off);
      ++messages;
      off += 2 + fl;
    }
    size = off;  // whole frames only
  }
  // Byte offset of message seq (1-based).
  [[nodiscard]] std::size_t offset_of(std::uint64_t seq) const {
    std::size_t off = index[(seq - 1) / kIndexStride];
    for (std::uint64_t k = (seq - 1) % kIndexStride; k > 0; --k) off += 2 + itch::load_be16(p + off);
    return off;
  }
};

struct Shared {
  std::atomic<std::uint64_t> sent{0};  // highest sequence handed to the lines
  std::atomic<bool> sending_done{false};
  std::atomic<bool> stop{false};
  std::atomic<std::int64_t> last_request_ns{0};
  std::atomic<std::uint64_t> retx_requests{0}, retx_served_packets{0}, retx_ignored_dropped{0}, retx_ignored_expired{0},
      retx_ignored_future{0}, snapshots{0};
};

std::int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

net::Session make_session() {
  net::Session s;
  std::memcpy(s.data(), "ITCH20200130", net::kSessionLen);
  return s;
}

// ------------------------------------------------------------------ retransmit server

void retransmit_server(const Options& o, const Data& d, const net::Session& session, Shared& sh) {
  net::Fd fd = net::udp_bound(o.retx, false);
  timeval tv{0, 100'000};
  ::setsockopt(fd.get(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  std::mt19937_64 rng(o.fault.seed * 7919 + 13);
  std::uint8_t req[64];
  std::uint8_t pkt[net::kMaxPacket];
  while (!sh.stop.load()) {
    sockaddr_in from{};
    socklen_t fl = sizeof from;
    const ssize_t n = ::recvfrom(fd.get(), req, sizeof req, 0, reinterpret_cast<sockaddr*>(&from), &fl);
    if (n < 0) continue;  // timeout: check stop
    const auto h = net::read_header(req, static_cast<std::size_t>(n));
    if (!h || h->session != session || h->seq == 0 || h->count == 0) continue;
    sh.retx_requests.fetch_add(1);
    sh.last_request_ns.store(now_ns());
    if (o.retx_drop > 0 && std::uniform_real_distribution<double>(0, 1)(rng) < o.retx_drop) {
      sh.retx_ignored_dropped.fetch_add(1);
      continue;
    }
    const std::uint64_t hi = sh.sent.load(std::memory_order_acquire);
    if (h->seq > hi) {
      sh.retx_ignored_future.fetch_add(1);
      continue;
    }
    if (o.retx_window != 0 && hi - h->seq >= o.retx_window) {
      sh.retx_ignored_expired.fetch_add(1);
      continue;
    }
    // Up to 16 packets per request; the receiver asks again for the rest.
    std::uint64_t seq = h->seq;
    const std::uint64_t end = std::min<std::uint64_t>(h->seq + h->count - 1, hi);
    std::size_t off = d.offset_of(seq);
    for (int k = 0; k < 16 && seq <= end; ++k) {
      net::PacketBuilder pb(pkt, sizeof pkt, session, seq);
      while (seq <= end) {
        const std::size_t len = 2 + itch::load_be16(d.p + off);
        if (!pb.add_frame(d.p + off, len)) break;
        off += len;
        ++seq;
      }
      const std::size_t len = pb.finish();
      ::sendto(fd.get(), pkt, len, 0, reinterpret_cast<sockaddr*>(&from), fl);
      sh.retx_served_packets.fetch_add(1);
    }
  }
}

// ------------------------------------------------------------------ snapshot server

void snapshot_server(const Options& o, const Data& d, Shared& sh) {
  net::Fd lfd = net::tcp_listen(o.snap);
  auto books = std::make_unique<book::OrderBooks>(book::BookConfig{o.max_orders, 64});
  auto feed = std::make_unique<book::Feed<book::OrderBooks>>(*books, false);
  std::size_t off = 0;
  std::uint64_t applied = 0;
  auto advance = [&](std::uint64_t to) {
    to = std::min(to, d.messages);
    while (applied < to) {
      const std::size_t fl = itch::load_be16(d.p + off);
      itch::dispatch(d.p + off + 2, fl, *feed);
      off += 2 + fl;
      ++applied;
    }
  };
  while (!sh.stop.load()) {
    const int c = ::accept(lfd.get(), nullptr, nullptr);
    if (c >= 0) {
      net::Fd conn(c);
      sh.last_request_ns.store(now_ns());
      timeval tv{5, 0};
      ::setsockopt(conn.get(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
      std::uint8_t req[8];
      if (!net::read_all(conn.get(), req, sizeof req)) continue;
      const std::uint64_t want = itch::load_be64(req);
      advance(std::max(want, applied));
      const std::vector<std::uint8_t> snap = net::encode_snapshot(applied, *feed, *books);
      std::uint8_t hdr[8];
      net::store_be64(hdr, snap.size());
      if (net::write_all(conn.get(), hdr, 8) && net::write_all(conn.get(), snap.data(), snap.size())) {
        sh.snapshots.fetch_add(1);
        std::fprintf(stderr, "[replayer] snapshot as of seq %llu (%zu bytes, %zu orders) for request >= %llu\n",
                     static_cast<unsigned long long>(applied), snap.size(), books->live_orders(),
                     static_cast<unsigned long long>(want));
      }
      continue;
    }
    // Follow the sender so a snapshot is cheap when asked for.
    const std::uint64_t target = sh.sent.load(std::memory_order_acquire);
    if (applied < target) {
      advance(std::min(target, applied + 50'000));
    } else {
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
  }
}

// ------------------------------------------------------------------ sender

int usage(const char* argv0) {
  std::fprintf(stderr, "usage: %s <file> [--limit-mb N] [--a H:P] [--b H:P] [--retx H:P] [--snap H:P] [--pps N]\n"
                       "  [--drop P] [--reorder P] [--dup P] [--seed S] [--retx-window N] [--retx-drop P]\n"
                       "  [--max-msgs N] [--start-delay-ms N] [--linger-s N] [--max-orders N]\n", argv0);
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
      if (a == "--limit-mb") o.limit = std::strtoull(val(), nullptr, 10) << 20;
      else if (a == "--a") o.a = net::parse_endpoint(val());
      else if (a == "--b") o.b = net::parse_endpoint(val());
      else if (a == "--retx") o.retx = net::parse_endpoint(val());
      else if (a == "--snap") o.snap = net::parse_endpoint(val());
      else if (a == "--pps") o.pps = std::atof(val());
      else if (a == "--drop") o.fault.drop = std::atof(val());
      else if (a == "--reorder") o.fault.reorder = std::atof(val());
      else if (a == "--dup") o.fault.duplicate = std::atof(val());
      else if (a == "--seed") o.fault.seed = std::strtoull(val(), nullptr, 10);
      else if (a == "--retx-window") o.retx_window = std::strtoull(val(), nullptr, 10);
      else if (a == "--retx-drop") o.retx_drop = std::atof(val());
      else if (a == "--max-msgs") o.max_msgs = static_cast<unsigned>(std::strtoul(val(), nullptr, 10));
      else if (a == "--start-delay-ms") o.start_delay_ms = static_cast<unsigned>(std::strtoul(val(), nullptr, 10));
      else if (a == "--linger-s") o.linger_s = static_cast<unsigned>(std::strtoul(val(), nullptr, 10));
      else if (a == "--max-orders") o.max_orders = std::strtoull(val(), nullptr, 10);
      else if (!a.empty() && a[0] == '-') return usage(argv[0]);
      else if (!o.path) o.path = argv[i];
      else return usage(argv[0]);
    } catch (const std::exception& e) {
      std::fprintf(stderr, "%s\n", e.what());
      return usage(argv[0]);
    }
  }
  if (!o.path) return usage(argv[0]);

  try {
    const int node = net::prefer_local_numa_node();  // before any thread or big allocation
    std::fprintf(stderr, "[replayer] memory policy: prefer NUMA node %d (NUMA balancing off)\n", node);
    const tools::MappedFile file(o.path);
    const std::size_t size = o.limit && o.limit < file.size() ? o.limit : file.size();
    file.prefault(size);
    const Data d(file.data(), size);
    const net::Session session = make_session();
    std::fprintf(stderr, "[replayer] %llu messages, %zu bytes; A %s:%u B %s:%u; pps/line %.0f; faults drop %.4f "
                         "reorder %.4f dup %.4f seed %llu; retx window %llu drop %.3f\n",
                 static_cast<unsigned long long>(d.messages), d.size, o.a.host.c_str(), o.a.port, o.b.host.c_str(),
                 o.b.port, o.pps, o.fault.drop, o.fault.reorder, o.fault.duplicate,
                 static_cast<unsigned long long>(o.fault.seed), static_cast<unsigned long long>(o.retx_window),
                 o.retx_drop);

    Shared sh;
    std::thread retx([&] { retransmit_server(o, d, session, sh); });
    std::thread snap([&] { snapshot_server(o, d, sh); });

    net::Fd fa = net::multicast_sender(), fb = net::multicast_sender();
    const sockaddr_in ga = net::to_sockaddr(o.a), gb = net::to_sockaddr(o.b);
    std::uint64_t send_errors = 0;
    auto send_to = [&send_errors](int fd, const sockaddr_in* g) {
      return [&send_errors, fd, g](const std::uint8_t* p, std::size_t n) {
        if (::sendto(fd, p, n, 0, reinterpret_cast<const sockaddr*>(g), sizeof *g) < 0) ++send_errors;
      };
    };
    auto sendA = send_to(fa.get(), &ga);
    auto sendB = send_to(fb.get(), &gb);
    net::FaultConfig ca = o.fault, cb = o.fault;
    ca.seed = o.fault.seed * 2 + 1;
    cb.seed = o.fault.seed * 2 + 2;
    net::FaultInjector ia(ca), ib(cb);

    std::this_thread::sleep_for(std::chrono::milliseconds(o.start_delay_ms));
    const auto t0 = Clock::now();
    const std::int64_t interval = o.pps > 0 ? static_cast<std::int64_t>(1e9 / o.pps) : 0;
    std::int64_t next_ns = now_ns();
    std::uint8_t pkt[net::kMaxPacket];
    std::uint64_t seq = 1, packets = 0, pacing_resets = 0;
    constexpr std::int64_t kMaxBurst = 16;  // packets per line sent back to back at most to catch up
    std::size_t off = 0;
    while (seq <= d.messages) {
      net::PacketBuilder pb(pkt, sizeof pkt, session, seq);
      while (seq <= d.messages && (o.max_msgs == 0 || pb.count() < o.max_msgs)) {
        const std::size_t len = 2 + itch::load_be16(d.p + off);
        if (!pb.add_frame(d.p + off, len)) break;
        off += len;
        ++seq;
      }
      const std::size_t len = pb.finish();
      if (interval > 0) {
        std::int64_t now = now_ns();
        while (now < next_ns) now = now_ns();
        // If the sender itself was held up, do not repay the whole debt in one burst: a burst
        // longer than the receiver's socket buffer is lost on both lines at once.
        if (now - next_ns > kMaxBurst * interval) {
          next_ns = now - kMaxBurst * interval;
          ++pacing_resets;
        }
        next_ns += interval;
      }
      // Publish before sending, so a retransmit request for these messages is never early.
      sh.sent.store(seq - 1, std::memory_order_release);
      ia.submit(pkt, len, sendA);
      ib.submit(pkt, len, sendB);
      ++packets;
    }
    ia.flush(sendA);
    ib.flush(sendB);
    const double secs = std::chrono::duration<double>(Clock::now() - t0).count();

    // End of session, repeated: it announces the last sequence, so lost tail packets show
    // up as a gap at the receiver.
    std::uint8_t eos[net::kHeaderLen];
    net::write_header(eos, session, d.messages + 1, net::kEndOfSession);
    for (int k = 0; k < 20; ++k) {
      sendA(eos, sizeof eos);
      sendB(eos, sizeof eos);
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    sh.sending_done.store(true);
    std::fprintf(stderr, "[replayer] sent %llu messages in %llu packets/line in %.2f s (%.0f pkt/s, %.2f M msg/s); "
                         "send errors %llu, pacing resets %llu\n",
                 static_cast<unsigned long long>(d.messages), static_cast<unsigned long long>(packets), secs,
                 static_cast<double>(packets) / secs, static_cast<double>(d.messages) / secs / 1e6,
                 static_cast<unsigned long long>(send_errors), static_cast<unsigned long long>(pacing_resets));
    for (const auto* p : {&ia, &ib}) {
      const net::FaultStats& f = p->stats();
      std::fprintf(stderr, "[replayer] line %c: in %llu sent %llu dropped %llu duplicated %llu reordered %llu\n",
                   p == &ia ? 'A' : 'B', static_cast<unsigned long long>(f.in), static_cast<unsigned long long>(f.sent),
                   static_cast<unsigned long long>(f.dropped), static_cast<unsigned long long>(f.duplicated),
                   static_cast<unsigned long long>(f.reordered));
    }

    // Linger for late recovery requests.
    sh.last_request_ns.store(now_ns());
    while (now_ns() - sh.last_request_ns.load() < static_cast<std::int64_t>(o.linger_s) * 1'000'000'000) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    sh.stop.store(true);
    retx.join();
    snap.join();
    std::fprintf(stderr, "[replayer] retransmit requests %llu, packets served %llu, ignored: dropped %llu expired %llu "
                         "future %llu; snapshots served %llu\n",
                 static_cast<unsigned long long>(sh.retx_requests.load()),
                 static_cast<unsigned long long>(sh.retx_served_packets.load()),
                 static_cast<unsigned long long>(sh.retx_ignored_dropped.load()),
                 static_cast<unsigned long long>(sh.retx_ignored_expired.load()),
                 static_cast<unsigned long long>(sh.retx_ignored_future.load()),
                 static_cast<unsigned long long>(sh.snapshots.load()));
    return 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "[replayer] %s\n", e.what());
    return 1;
  }
}
