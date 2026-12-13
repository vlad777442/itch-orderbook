// itch_trace: print every message for one symbol, decoded, optionally within a time window.
//
//   itch_trace <file> <SYMBOL> [--from HH:MM:SS[.fff]] [--to HH:MM:SS[.fff]] [--max N]
//
// The symbol is resolved to its stock locate through the Stock Directory (R) message.
// Order-level messages (E/C/X/D/U) carry the locate in their header, so filtering by
// locate catches them too. System events (S) are always printed. For debugging only.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>
#include <string_view>

#include "itch/parser.hpp"
#include "mapped_file.hpp"

namespace {

std::uint64_t parse_time(const char* s) {
  unsigned h = 0, m = 0;
  double sec = 0;
  if (std::sscanf(s, "%u:%u:%lf", &h, &m, &sec) < 2) throw std::invalid_argument(std::string("bad time ") + s);
  return (static_cast<std::uint64_t>(h) * 3600 + m * 60) * 1'000'000'000ull +
         static_cast<std::uint64_t>(sec * 1e9 + 0.5);
}

void ts(std::uint64_t ns) {
  std::printf("%02llu:%02llu:%02llu.%09llu ", static_cast<unsigned long long>(ns / 3'600'000'000'000ull),
              static_cast<unsigned long long>(ns / 60'000'000'000ull % 60),
              static_cast<unsigned long long>(ns / 1'000'000'000ull % 60),
              static_cast<unsigned long long>(ns % 1'000'000'000ull));
}

std::string px(std::uint32_t p) {
  char b[32];
  std::snprintf(b, sizeof b, "%u.%04u", p / 10000, p % 10000);
  return b;
}

struct Tracer {
  std::string_view symbol;  // space-padded to 8
  int locate = -1;
  std::uint64_t from = 0, to = UINT64_MAX;
  std::uint64_t max = UINT64_MAX, printed = 0;

  bool want(const itch::MessageView& m) {
    if (locate < 0 || m.stock_locate() != locate) return false;
    if (m.timestamp() < from || m.timestamp() > to || printed >= max) return false;
    ++printed;
    ts(m.timestamp());
    return true;
  }

  void on(const itch::StockDirectory& m) {
    if (m.stock() == symbol) {
      locate = m.stock_locate();
      std::printf("R %.8s locate=%d category=%c round_lot=%u\n", m.stock().data(), locate, m.market_category(),
                  m.round_lot_size());
    }
  }
  void on(const itch::SystemEvent& m) {
    if (m.timestamp() < from || m.timestamp() > to) return;
    ts(m.timestamp());
    std::printf("S event=%c\n", m.event_code());
  }
  void on(const itch::StockTradingAction& m) {
    if (want(m)) std::printf("H state=%c reason=%.4s\n", m.trading_state(), m.reason().data());
  }
  void on(const itch::RegShoRestriction& m) {
    if (want(m)) std::printf("Y action=%c\n", m.reg_sho_action());
  }
  void on(const itch::LuldAuctionCollar& m) {
    if (want(m))
      std::printf("J ref=%s upper=%s lower=%s ext=%u\n", px(m.auction_collar_reference_price()).c_str(),
                  px(m.upper_auction_collar_price()).c_str(), px(m.lower_auction_collar_price()).c_str(),
                  m.auction_collar_extension());
  }
  void on(const itch::OperationalHalt& m) {
    if (want(m)) std::printf("h market=%c action=%c\n", m.market_code(), m.operational_halt_action());
  }
  void on(const itch::AddOrder& m) {
    if (want(m))
      std::printf("A ref=%llu %c %u @ %s\n", static_cast<unsigned long long>(m.order_ref()), m.side(), m.shares(),
                  px(m.price()).c_str());
  }
  void on(const itch::AddOrderMpid& m) {
    if (want(m))
      std::printf("F ref=%llu %c %u @ %s mpid=%.4s\n", static_cast<unsigned long long>(m.order_ref()), m.side(),
                  m.shares(), px(m.price()).c_str(), m.attribution().data());
  }
  void on(const itch::OrderExecuted& m) {
    if (want(m))
      std::printf("E ref=%llu exec=%u match=%llu\n", static_cast<unsigned long long>(m.order_ref()),
                  m.executed_shares(), static_cast<unsigned long long>(m.match_number()));
  }
  void on(const itch::OrderExecutedWithPrice& m) {
    if (want(m))
      std::printf("C ref=%llu exec=%u @ %s printable=%c\n", static_cast<unsigned long long>(m.order_ref()),
                  m.executed_shares(), px(m.execution_price()).c_str(), m.printable());
  }
  void on(const itch::OrderCancel& m) {
    if (want(m))
      std::printf("X ref=%llu cancel=%u\n", static_cast<unsigned long long>(m.order_ref()), m.cancelled_shares());
  }
  void on(const itch::OrderDelete& m) {
    if (want(m)) std::printf("D ref=%llu\n", static_cast<unsigned long long>(m.order_ref()));
  }
  void on(const itch::OrderReplace& m) {
    if (want(m))
      std::printf("U ref=%llu -> %llu %u @ %s\n", static_cast<unsigned long long>(m.original_order_ref()),
                  static_cast<unsigned long long>(m.new_order_ref()), m.shares(), px(m.price()).c_str());
  }
  void on(const itch::Trade& m) {
    if (want(m)) std::printf("P %c %u @ %s\n", m.side(), m.shares(), px(m.price()).c_str());
  }
  void on(const itch::CrossTrade& m) {
    if (want(m))
      std::printf("Q %llu @ %s type=%c\n", static_cast<unsigned long long>(m.shares()), px(m.cross_price()).c_str(),
                  m.cross_type());
  }
  void on(const itch::Noii& m) {
    if (want(m))
      std::printf("I paired=%llu imbalance=%llu dir=%c ref=%s cross=%c\n",
                  static_cast<unsigned long long>(m.paired_shares()),
                  static_cast<unsigned long long>(m.imbalance_shares()), m.imbalance_direction(),
                  px(m.current_reference_price()).c_str(), m.cross_type());
  }
};

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s <file> <SYMBOL> [--from HH:MM:SS] [--to HH:MM:SS] [--max N]\n", argv[0]);
    return 2;
  }
  try {
    std::string sym = argv[2];
    sym.resize(8, ' ');
    Tracer t;
    t.symbol = sym;
    for (int i = 3; i + 1 < argc; i += 2) {
      const std::string_view a = argv[i];
      if (a == "--from") t.from = parse_time(argv[i + 1]);
      else if (a == "--to") t.to = parse_time(argv[i + 1]);
      else if (a == "--max") t.max = std::strtoull(argv[i + 1], nullptr, 10);
      else throw std::invalid_argument("unknown option " + std::string(a));
    }
    const tools::MappedFile f(argv[1]);
    itch::parse_stream(f.data(), f.size(), t);
    if (t.locate < 0) std::fprintf(stderr, "symbol %s not found in stock directory\n", argv[2]);
    return 0;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
  }
}
