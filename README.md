# itch-orderbook

Low-latency Nasdaq TotalView-ITCH 5.0 feed handler and price-time-priority limit order book in C++20 on Linux.
See [CLAUDE.md](CLAUDE.md) for the full design goals and rules.

## Status

| Phase | Scope | State |
|-------|-------|-------|
| 1 | Zero-copy ITCH 5.0 parser, message counter | done |
| 2 | Baseline (`std::map`) and optimized book | next |
| 3 | Validation against an independent parser, benchmarks | |
| 4 | MoldUDP64 multicast, A/B arbitration, recovery | |
| 5 | SPSC ring, hugepages, analytics | |

## Build

Requires GCC 11+ (or Clang 14+) and CMake 3.20+. GoogleTest is fetched at configure time.

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
cmake -B build-dbg -DCMAKE_BUILD_TYPE=Debug -DSANITIZE=ON && cmake --build build-dbg -j   # ASan + UBSan
ctest --test-dir build-dbg --output-on-failure
```

Release builds use `-march=native`; pass `-DNATIVE=OFF` for a portable binary.

## Parser (`itch/`)

Header-only.

- `itch/endian.hpp`: big-endian loads (`memcpy` + `bswap`, including the 6-byte timestamp).
- `itch/messages.hpp`: one view type per ITCH 5.0 message (all 23). A view is a single pointer into the
  buffer, and accessors decode fields on demand. There is no copying and no packed-struct casting.
- `itch/parser.hpp`: `dispatch(body, len, handler)` for one message, and `parse_stream(buf, len, handler)`
  for length-prefixed frames. The same framing is used by the `.NASDAQ_ITCH50` files and by MoldUDP64
  message blocks. The handler gets `on(const M&)` calls for the types it overloads, resolved at compile
  time, and an optional `on_error`.

```cpp
struct Book {
  void on(const itch::AddOrder& m);      // also receives 'F' (AddOrderMpid) unless overloaded separately
  void on(const itch::OrderExecuted& m); // also receives 'C' (OrderExecutedWithPrice)
  void on(const itch::OrderDelete& m);
};
Book book;
auto r = itch::parse_stream(data, size, book);  // r.consumed, r.messages, r.errors
```

Frames whose length does not match the type's fixed ITCH 5.0 size, and unknown type bytes, are reported and
skipped. A partial trailing frame stops the walk, and `consumed` says where to resume.

## Tools

- `itch_count <file> [--csv] [--no-warm]`: per-type message counts for a `.NASDAQ_ITCH50` file, along with
  framing errors and timestamp regressions. Used for the count check against RITCH or meatpy.

## Tests

`tests/` (GoogleTest, 39 tests, all passing under ASan + UBSan):

- Field-level decoding of every message type, including one Add Order written as literal bytes,
  independent of the test encoder.
- Dispatch rules: unknown type, wrong length, overload fallback (F→A, C→E).
- Framing: partial frames at every cut point, bad frames skipped.
- Seeded randomized round-trip: 5 seeds × 20,000 random messages over all 23 types, encoded, framed and
  parsed. Every field must match, both as one buffer and when fed in random 1–300-byte chunks.

## Measurements

None yet. Throughput and latency numbers will be recorded here once a full trading day has been replayed,
together with the hardware and the compiler flags used.
