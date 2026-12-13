// itch_count: count ITCH 5.0 messages per type in a .NASDAQ_ITCH50 file.
//
//   itch_count <file> [--csv] [--no-warm]
//
// The file is mmap'd read-only. Unless --no-warm is given, every page is touched first so
// the timed pass measures parsing, not disk I/O. Output is meant to be diffed against an
// independent parser (RITCH / meatpy) for the per-type count check.

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "itch/parser.hpp"

namespace {

struct Counter {
  std::array<std::uint64_t, 256> counts{};
  std::uint64_t unknown_type = 0;
  std::uint64_t bad_length = 0;
  std::uint64_t last_ts = 0;
  std::uint64_t ts_regressions = 0;  // timestamps should be non-decreasing in a file

  template <class M>
  void on(const M& m) noexcept {
    ++counts[static_cast<unsigned char>(M::kType)];
    const std::uint64_t ts = m.timestamp();
    ts_regressions += ts < last_ts;
    last_ts = ts;
  }

  void on_error(itch::ParseError e, const std::uint8_t*, std::size_t) noexcept {
    (e == itch::ParseError::kUnknownType ? unknown_type : bad_length)++;
  }
};

const char* type_name(char t) {
  switch (t) {
    case 'S': return "System Event";
    case 'R': return "Stock Directory";
    case 'H': return "Stock Trading Action";
    case 'Y': return "Reg SHO Restriction";
    case 'L': return "Market Participant Position";
    case 'V': return "MWCB Decline Level";
    case 'W': return "MWCB Status";
    case 'K': return "IPO Quoting Period Update";
    case 'J': return "LULD Auction Collar";
    case 'h': return "Operational Halt";
    case 'A': return "Add Order";
    case 'F': return "Add Order MPID";
    case 'E': return "Order Executed";
    case 'C': return "Order Executed With Price";
    case 'X': return "Order Cancel";
    case 'D': return "Order Delete";
    case 'U': return "Order Replace";
    case 'P': return "Trade";
    case 'Q': return "Cross Trade";
    case 'B': return "Broken Trade";
    case 'I': return "NOII";
    case 'N': return "RPII";
    case 'O': return "DLCR Price Discovery";
    default: return "?";
  }
}

int usage(const char* argv0) {
  std::fprintf(stderr, "usage: %s <file.NASDAQ_ITCH50> [--csv] [--no-warm]\n", argv0);
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  const char* path = nullptr;
  bool csv = false;
  bool warm = true;
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--csv") {
      csv = true;
    } else if (a == "--no-warm") {
      warm = false;
    } else if (!a.empty() && a[0] == '-') {
      return usage(argv[0]);
    } else if (path == nullptr) {
      path = argv[i];
    } else {
      return usage(argv[0]);
    }
  }
  if (path == nullptr) return usage(argv[0]);

  const int fd = ::open(path, O_RDONLY);
  if (fd < 0) {
    std::fprintf(stderr, "open %s: %s\n", path, std::strerror(errno));
    return 1;
  }
  struct stat st {};
  if (::fstat(fd, &st) != 0) {
    std::fprintf(stderr, "fstat %s: %s\n", path, std::strerror(errno));
    return 1;
  }
  const auto size = static_cast<std::size_t>(st.st_size);
  if (size == 0) {
    std::fprintf(stderr, "%s is empty\n", path);
    return 1;
  }
  void* map = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
  if (map == MAP_FAILED) {
    std::fprintf(stderr, "mmap %s: %s\n", path, std::strerror(errno));
    return 1;
  }
  ::close(fd);
  ::madvise(map, size, MADV_SEQUENTIAL);
  const auto* buf = static_cast<const std::uint8_t*>(map);

  if (warm) {
    volatile std::uint8_t sink = 0;
    const long page = ::sysconf(_SC_PAGESIZE);
    for (std::size_t off = 0; off < size; off += static_cast<std::size_t>(page)) sink = sink ^ buf[off];
  }

  Counter c;
  const auto t0 = std::chrono::steady_clock::now();
  const itch::StreamResult r = itch::parse_stream(buf, size, c);
  const auto t1 = std::chrono::steady_clock::now();
  const double secs = std::chrono::duration<double>(t1 - t0).count();

  const std::size_t total = r.messages + r.errors;
  if (csv) {
    std::printf("type,name,count\n");
    for (char t : itch::kAllTypes) {
      std::printf("%c,%s,%llu\n", t, type_name(t),
                  static_cast<unsigned long long>(c.counts[static_cast<unsigned char>(t)]));
    }
  } else {
    std::printf("%-4s %-28s %15s\n", "type", "name", "count");
    for (char t : itch::kAllTypes) {
      std::printf("%-4c %-28s %15llu\n", t, type_name(t),
                  static_cast<unsigned long long>(c.counts[static_cast<unsigned char>(t)]));
    }
    std::printf("%-33s %15zu\n", "total messages", r.messages);
  }

  std::fprintf(stderr,
               "file bytes %zu, consumed %zu, trailing %zu\n"
               "errors: unknown type %llu, bad length %llu; timestamp regressions %llu\n"
               "parse: %.3f s, %.1f M msg/s, %.2f GB/s (%s)\n",
               size, r.consumed, size - r.consumed, static_cast<unsigned long long>(c.unknown_type),
               static_cast<unsigned long long>(c.bad_length),
               static_cast<unsigned long long>(c.ts_regressions), secs,
               secs > 0 ? static_cast<double>(total) / secs / 1e6 : 0.0,
               secs > 0 ? static_cast<double>(r.consumed) / secs / 1e9 : 0.0,
               warm ? "pages pre-touched" : "cold, includes page faults");

  ::munmap(map, size);
  return (r.errors == 0 && r.consumed == size) ? 0 : 3;
}
