# itch-orderbook

Low-latency Nasdaq TotalView-ITCH 5.0 feed handler and price-time-priority limit order book in C++20 on Linux.
See [CLAUDE.md](CLAUDE.md) for the full design goals and rules.

## Status

| Phase | Scope | State |
|-------|-------|-------|
| 1 | Zero-copy ITCH 5.0 parser, message counter | done |
| 2 | Baseline (`std::map`) and optimized book, property test, offline replay | done |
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

## Book (`book/`)

Both books expose the same operations: `add`, `execute` (E/C), `cancel` (X), `remove` (D) and
`replace` (U). Each returns a `Status`, and any status other than `kOk` leaves the book unchanged.
They also answer the same queries: `best`, `flows`, `open_shares` and `snapshot`. This lets the
property test and `replay_offline --verify` drive them in lockstep.

- `book/order_book.hpp`: the optimized book.
  - Orders sit in a 32-byte slab preallocated at startup, with intrusive prev/next FIFO links and a
    free list.
  - Order refs map to slab slots through `book/order_map.hpp`, an open-addressing table with
    linear probing, ≤50% load and backward-shift deletion (no tombstones).
  - Each side is a sorted `std::vector` of 24-byte levels with the best price at the back.
  - Per-symbol state is an array indexed by stock locate.
  - Nothing on the hot path allocates except a level vector outgrowing its reserve, and that is counted.
- `book/baseline/`: the `std::map` + `std::list` + `std::unordered_map` reference book. Used only by
  tests and verification.
- `book/feed.hpp`: the ITCH handler.
  - Maps A/F/E/C/X/D/U onto the book and counts P/Q/B trades.
  - Tracks system events (market hours) and per-symbol trading state (H).
  - Checks for crossed or locked books after each update, only during continuous trading.

U removes the old order and adds the new ref at the back of the queue, so the order loses time
priority even when price and size are unchanged.

## Tools

- `itch_count <file> [--csv] [--no-warm]`: per-type message counts for a `.NASDAQ_ITCH50` file, along with
  framing errors and timestamp regressions. Used for the count check against RITCH or meatpy.
- `replay_offline <file> [--book opt|baseline] [--verify] [--checkpoint-mb N]`: rebuilds every
  symbol's book.
  - Reports book-operation results, crossed/locked counts with the first crossed events, and
    per-symbol share conservation.
  - `--verify` runs both books in lockstep through one pass and compares the full depth of every
    symbol (each level, each order in queue order) plus share flows at every checkpoint.

## Tests

`tests/` (GoogleTest, 78 tests, all passing under ASan + UBSan):

- Field-level decoding of every message type, including one Add Order written as literal bytes,
  independent of the test encoder.
- Dispatch rules: unknown type, wrong length, overload fallback (F→A, C→E).
- Framing: partial frames at every cut point, bad frames skipped.
- Seeded randomized round-trip: 5 seeds × 20,000 random messages over all 23 types, encoded, framed and
  parsed. Every field must match, both as one buffer and when fed in random 1–300-byte chunks.
- Book behaviour, typed over both implementations: price ordering, FIFO, partial and full
  execution, replace losing priority, rejected operations leaving the book unchanged, extreme prices.
- Order map: 4 seeds × 200,000 insert/erase steps on a nearly full 64-entry table, checked against
  `std::unordered_map`.
- **Property test**: 7 seeds × 20,000 random operations, including invalid ones (duplicate and
  unknown refs, oversize and zero-share reductions, zero-share adds and replaces).
  - After every operation both books must return the same status and have identical full-depth
    snapshots, best quotes and share flows.
  - Shares must be conserved in each.
  - It was mutation-checked: two injected bugs (a partial execution that skips the level total, and
    a replace that keeps queue position) both fail within the first seed.
- Feed: ITCH bytes → parser → feed → book for both books, including the F→add and C→execute
  routing and the rule that crossed books are only checked during continuous trading.

## Measurements

Hardware: Intel Xeon Silver 4210R @ 2.40 GHz (40 logical CPUs), 62 GB RAM, Ubuntu 22.04, Linux 5.15.
Compiler: GCC 11.4, Release (`-O3 -DNDEBUG -march=native`). The machine is shared, and each figure
below comes from a single run, so the timings are preliminary. Phase 3 replaces them with repeated
benchmarks.

Data: `01302020.NASDAQ_ITCH50` (Jan 30 2020, 12,952,050,754 bytes).

### Correctness on the full day

| Check | Result |
|-------|--------|
| Messages parsed | 423,285,709; 0 unknown types, 0 bad lengths, 0 trailing bytes, 0 timestamp regressions |
| Book operations (A+F+E+C+X+D+U) | 417,219,234, all valid: 0 unknown refs, 0 executions/cancels larger than the order |
| Optimized vs baseline (`--verify`, 49 checkpoints every 256 MiB) | identical full depth for every symbol at every checkpoint, up to 8,900 non-empty books and 1,922,554 resting orders at one checkpoint |
| Share conservation per symbol | holds for all symbols |
| Peak live orders | 1,925,638 (slab capacity 8,388,608) |
| Crossed inside market during continuous trading | 458 checks found a crossed book. The first 64 are all one symbol (DTSS, 09:52:29.89, bid 4.82 > ask 3.25). Not yet explained: see Phase 3 |

Per-type counts (`itch_count`) have not yet been compared with an independent parser (Phase 3).

### Throughput (single runs, before any optimization)

| What | Time | Rate |
|------|------|------|
| Parse only (`itch_count`, pages pre-touched) | 6.5 s and 12.7 s on two runs | 65.4 and 33.4 M msg/s |
| Parse + optimized book (`replay_offline`) | 95.7 s | 4.4 M msg/s, 226 ns/msg |
| Parse + `std::map` baseline (`replay_offline --book baseline`) | 434.4 s | 1.0 M msg/s, 1026 ns/msg |
