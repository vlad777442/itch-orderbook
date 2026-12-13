#pragma once
// GoogleTest printers so a snapshot mismatch shows prices and queues, not raw bytes.

#include <ostream>

#include "book/types.hpp"

namespace book {

inline void PrintTo(const Quote& q, std::ostream* os) {
  *os << "{px=" << q.price << " sh=" << q.shares << " n=" << q.orders << "}";
}

inline void PrintTo(const Flows& f, std::ostream* os) {
  *os << "{added=" << f.added << " exec=" << f.executed << " cxl=" << f.cancelled << " removed=" << f.removed << "}";
}

inline void print_side(const char* name, const std::vector<LevelSnap>& side, std::ostream* os) {
  *os << "\n  " << name << ":";
  for (const LevelSnap& l : side) {
    *os << "\n    " << l.price << " x " << l.shares << " [";
    for (const OrderSnap& o : l.orders) *os << " " << o.ref << ":" << o.shares;
    *os << " ]";
  }
}

inline void PrintTo(const LevelSnap& l, std::ostream* os) { print_side("level", {l}, os); }

inline void PrintTo(const BookSnap& s, std::ostream* os) {
  print_side("bids", s.bids, os);
  print_side("asks", s.asks, os);
}

}  // namespace book
