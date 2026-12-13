# CLAUDE.md

## Project
Low-latency Nasdaq TotalView-ITCH 5.0 feed handler and price-time-priority limit order book in C++20 on Linux.
Goal: rebuild full-depth books for the 100 most active symbols from a real trading day. Ingest over fault-tolerant
UDP multicast (A/B arbitration, gap detection, recovery). Prove that the book stays consistent under injected loss.

Spec: https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf
Sample data: https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/ (decompress once into `data/`, which is gitignored)

## Build & run
```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
cmake -B build-dbg -DCMAKE_BUILD_TYPE=Debug -DSANITIZE=ON && cmake --build build-dbg -j   # ASan + UBSan
ctest --test-dir build-dbg --output-on-failure
./build/bench/bench_book
./build/tools/replay_offline data/<file>.NASDAQ_ITCH50 --symbols top100 --hash-out golden.txt
```

## Layout
- `itch/`: zero-copy message parser (big-endian decoding, type dispatch)
- `book/`: order store, price levels, per-symbol books indexed by stock locate
  - `book/baseline/`: `std::map` reference book, used only by tests
- `net/`:
  - MoldUDP64 framing
  - replayer + fault injector
  - A/B arbiter
  - retransmit + snapshot servers
- `tools/`: offline replay, message counter, book hasher
- `tests/`: GoogleTest unit and property tests
- `bench/`: Google Benchmark, rdtsc latency histograms

## ITCH 5.0 rules (get these right)
- Every message has a 2-byte big-endian length prefix. All integers are big-endian. Decode with explicit byte loads
  and bswap; never reinterpret_cast packed structs.
- Timestamp: 6 bytes, nanoseconds since midnight. Price: uint32 with 4 implied decimals. Order ref: uint64.
- Book messages:
  - **R**: stock directory (locate → symbol)
  - **A/F**: add
  - **E**: executed
  - **C**: executed with price
  - **X**: partial cancel
  - **D**: delete
  - **U**: replace
- **U** = delete old ref + add new ref, and the order loses time priority.
- E/C/X reduce shares. Remove the order when shares reach 0.
- **P/Q/B** trades do not change the displayed book. Count them only.
- Track **S/H** (system and trading state) so invariant checks can skip auctions and halts.

## Hot-path conventions
- No heap allocation, exceptions, virtual calls or std::string on the hot path.
- Orders live in a preallocated slab with intrusive prev/next links. Look up refs in an open-addressing hash map
  reserved at startup.
- Levels are a sorted vector per side, best price at the back. Each level holds a FIFO list of orders.
- Per-symbol state is an array indexed by stock locate.
- Any optimization must keep the property test passing and come with a benchmark showing the gain.

## Correctness (must stay green)
- Per-type message counts match an independent parser (RITCH or meatpy).
- Property test: the optimized book and `book/baseline` agree after every random add/cancel/exec/replace.
- Invariants hold:
  - every E/C/X/D/U references a live order with enough shares
  - the book is never crossed outside auctions and halts
  - shares are conserved per symbol
- Network: under seeded drop/reorder/duplicate at a 0.1% rate, the per-symbol book hashes at checkpoints and at
  end of day equal the golden hashes from the clean offline replay.

## Networking
- MoldUDP64 header: 10-byte session, 8-byte sequence number, 2-byte message count.
- Two multicast groups (A/B) over loopback (IP_MULTICAST_LOOP) or network namespaces. Use non-blocking sockets,
  recvmmsg and busy-polling.
- Arbiter:
  - keeps one next_expected sequence
  - takes the first copy from either line and drops duplicates
  - holds out-of-order packets in a bounded window
- Gap missing on both lines past a timeout: send a retransmit request. If that fails, fetch a TCP snapshot as of
  seq N, then apply buffered messages after N.
- The fault injector always takes a seed, so failures reproduce.

## Workflow
- Make small commits. Run the debug + sanitizer tests before each commit.
- Report real measured numbers only (message counts, throughput, p50/p99/p99.9). Record them in README.md along
  with the hardware and the flags used.
- Phases: (1) parser → (2) baseline + optimized book → (3) validation + benchmarks → (4) multicast + recovery →
  (5) stretch: SPSC ring between the network and book threads, hugepages, analytics.