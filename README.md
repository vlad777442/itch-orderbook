# itch-orderbook

Low-latency Nasdaq TotalView-ITCH 5.0 feed handler and price-time-priority limit order book in C++20 on Linux.
See [CLAUDE.md](CLAUDE.md) for the full design goals and rules.

## Status

| Phase | Scope | State |
|-------|-------|-------|
| 1 | Zero-copy ITCH 5.0 parser, message counter | done |
| 2 | Baseline (`std::map`) and optimized book, property test, offline replay | done |
| 3 | Validation against an independent parser (meatpy), benchmarks, golden hashes | done |
| 4 | MoldUDP64 multicast, A/B arbitration, recovery | done |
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

Two optimizations, each with an A/B benchmark below:
- **Batched prefetch.** `itch::parse_stream_batched<8>` passes 8 frames to the feed's
  prefetch hooks before dispatching any of them. The hooks pull in each ref's hash slot, then its
  slab entry, so the cache misses of several messages overlap.
- **Back-scan level lookup.** It scans the 8 levels nearest the inside before falling back to
  binary search.

`book/hash.hpp` defines the canonical book hash (FNV-1a over the full-depth snapshot, including
queue order). It gives the same result for either book implementation.

## Network (`net/`)

- `moldudp64.hpp`: header encode/decode, message-block iteration, packet builder. ITCH frames
  are copied verbatim, so a frame's 2-byte length is the MoldUDP64 message length.
- `arbiter.hpp`: one `next_expected` for both lines. The first copy of a message from any source
  (A, B, retransmit) is delivered and later copies are dropped. Out-of-order messages wait in a
  bounded per-message window that points into ref-counted, pooled packet buffers, so there is no
  copy and no allocation per packet. `gap()` reports what is missing. A drain budget plus
  `pump()` releases a large backlog in slices between socket polls. `pause` and `resync(N)` are
  for snapshot recovery.
- `fault.hpp`: per-line seeded drop / duplicate / reorder (holds a packet back 1–8 packets).
- `snapshot.hpp`: a checksummed snapshot of all books (each level's orders oldest first, so time
  priority survives), the stock directory, system and trading states, as of sequence N.
  `SnapshotLoader` applies it in bounded steps.
- `itch_replayer <file>`: sends the file as MoldUDP64 with sequence = message number, so the
  golden hashes line up. It uses two loopback multicast groups with independently seeded
  faults (`--drop/--reorder/--dup P --seed S`), paced by `--pps` per line, and ends the session
  with an end-of-session packet that announces the last sequence. It also runs:
  - a UDP retransmit server, driven by a sparse seq→offset index. `--retx-drop P` ignores
    requests (seeded) and `--retx-window N` keeps only recent data, to force the fallback;
  - a TCP snapshot server: a replica book follows the sender, and a request for "as of ≥ S"
    gets a snapshot at the replica's position.
- `itch_receiver [--golden FILE]`: non-blocking `recvmmsg` busy-poll on A, B and the retransmit
  socket, feeding the arbiter, then the feed, then the books. Recovery for a gap that both
  lines lost:
  1. After `--gap-timeout-us` (1 ms), request a retransmission. Re-request every 5 ms while the
     gap stays put.
  2. After 4 attempts, fetch a snapshot as of ≥ the highest announced sequence, asynchronously,
     while both lines keep draining into the window.
  3. Pause delivery, load the snapshot in slices, then `resync(N)` and deliver the buffered
     messages after N.

  The receiver compares each golden checkpoint's book hashes as the sequence passes it. It
  freezes delivery at that sequence and hashes 2 symbols per loop iteration, walking the live
  book without allocating. Checkpoints jumped over by a snapshot are counted as skipped. The run passes only with 0
  mismatches, 0 failed book operations, a complete session and at least half the checkpoints
  actually compared.

**Keeping the poll loop short.** Without root, `net.core.rmem_max` caps each socket buffer at
208 KB, about 90 full packets or 3.7 ms at 25k packets/s. A longer pause in the receiver loses
the same packets on *both* lines, and that is a gap only recovery can fix. The receiver reports
its longest loop iteration, which led to four fixes:

| Stall | Found as | Fix |
|-------|----------|-----|
| Automatic NUMA balancing (`kernel.numa_balancing=1`) | ~5.3 ms every ~0.4 s, at random points in the loop; a pinned busy loop with little memory showed none | Task memory policy `MPOL_PREFERRED` on the local node, without `MPOL_F_MOF`, so the balancer skips the process. No privileges needed; both tools do it |
| Golden checkpoint comparison | 24 ms per checkpoint: snapshot copies, then FNV over 100 deep books | Allocation-free hash over the live book (12 ms), then spread over loop iterations with delivery paused |
| Snapshot apply (34 MB, 1.7M orders mid-day) | ~1 s blocking; every snapshot made the next gap | Asynchronous fetch, checksum computed as bytes arrive, stepwise reset and load with delivery paused, then budgeted release of the backlog |
| Arbiter window too small for a snapshot | window overflow: the snapshot was stale on arrival | 2^22-message window (~3.5 s at the day's average rate), buffer pool sized separately |

On the first 1.5 GiB at 25k packets/s per line, these took the longest iteration from 24.6 ms
to 1.86 ms and the clean run from 107 recovered gaps to 0.

```bash
./build/net/itch_receiver --golden golden.txt --cpu 2 &
taskset -c 4-9 ./build/net/itch_replayer data/<file> --pps 25000 --drop 0.001 --reorder 0.001 --dup 0.001 --seed 1
```

## Tools

- `itch_count <file> [--csv] [--no-warm]`: per-type message counts for a `.NASDAQ_ITCH50` file, along with
  framing errors and timestamp regressions. Used for the count check against RITCH or meatpy.
- `replay_offline <file> [--book opt|baseline] [--verify] [--checkpoint-mb N]`: rebuilds every
  symbol's book.
  - Reports book-operation results, crossed/locked counts with the first crossed events, and
    per-symbol share conservation.
  - `--verify` runs both books in lockstep through one pass and compares the full depth of every
    symbol (each level, each order in queue order) plus share flows at every checkpoint.
  - `--limit-mb N` replays only the first N MiB. `--limit-mb 1536 --verify` covers pre-market and
    the open in about a minute.
  - `--hash-out FILE [--symbols top100|all|SYM,..] [--hash-every N]` writes golden hashes: for each
    selected symbol, the book hash after every N messages (default 10M) and after the last one, as
    `<seq> <symbol> <locate> <hash>`. Here seq is the 1-based message number, which becomes the
    MoldUDP64 sequence number in Phase 4.
- `itch_trace <file> <SYMBOL> [--from HH:MM:SS] [--to ..]`: every message for one symbol, decoded.
- `verify_counts.py <file>`: independent per-type counts and share totals using meatpy's
  decoders. Its output diffs directly against `itch_count --csv`. Run it with
  `python -I tools/verify_counts.py`, in a venv with `pip install meatpy`.
- `bench/bench_book`: Google Benchmark covering the order map, a synthetic book workload, and
  parsing and replay of an in-memory slice of real data (set `ITCH_FILE`; `ITCH_BENCH_MB`, default
  1024).
- `bench/latency_book <file> [--limit-mb N] [--cpu N]`: per-message book-update latency from
  rdtsc, as p50/p90/p99/p99.9/p99.99/max by type.

## Tests

`tests/` (GoogleTest, 104 tests, all passing under ASan + UBSan):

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
  routing and the rule that crossed books are only checked during continuous trading. This
  includes the settling window after a halt resumes.
- Batched parsing: identical dispatch to `parse_stream` for batch sizes 1, 7 and 16, including
  stopping at a partial frame. Hook ordering is checked, and the feed produces the same book
  either way.
- Book hash: identical for both implementations, and changes with queue order and with side.
- MoldUDP64 round trip and truncation. Arbiter: in-order, A/B duplicates, hold and drain, tail gap
  announced by end-of-session, window overflow, resync (inside and beyond the window), drain
  budget, pause, wrong session.
  - **Arbiter under faults**: 5 seeds × 50,000 messages over two lines at 5% drop / reorder /
    duplicate each. Gaps are repaired with retransmissions packetized differently from the
    originals. Delivery must be exactly once, in order and byte-exact, with no buffer leaked.
    Mutation-checked: skipping the drain after an in-order message fails 6 tests.
- Snapshot: taken mid-stream and restored (at once, or in 7-unit steps) into a feed with unrelated
  state. Both feeds then process 5,000 more messages and must stay identical: books, hashes,
  trading states and conservation. Corrupt, truncated and bad-magic snapshots are rejected without
  changing state. Mutation-checked: reversed queue order in the encoder fails. Reset returns every
  slab slot.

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
| Per-type counts vs meatpy (`verify_counts.py`) | identical for all 23 types, with 0 size mismatches against meatpy's struct layouts |
| Share totals vs meatpy | identical: added 85,301,854,269 (A+F+U), executed 976,602,228 (E+C), cancelled 2,246,796,212 (X) |
| Book operations (A+F+E+C+X+D+U) | 417,219,234, all valid: 0 unknown refs, 0 executions/cancels larger than the order |
| Optimized vs baseline (`--verify`, 49 checkpoints every 256 MiB) | identical full depth for every symbol at every checkpoint, up to 8,900 non-empty books and 1,922,554 resting orders at one checkpoint |
| Share conservation per symbol | holds for all symbols |
| Crossed or locked book during continuous trading | 0 crossed and 0 locked in 400,398,969 checks |
| Settling after the open or a resume | 8,887 settles. 458 crossed checks fell inside a settling window, which is expected (see below) |
| Peak live orders | 1,925,638 (slab capacity 8,388,608) |
| Golden hashes (`--symbols top100`) | 100 symbols (26.3% of book messages) × 43 checkpoints = 4,300 lines |

**Why 458 crossed checks are expected.** The first version of the cross check reported 458 crossed
books. Every one came from the same pattern, which `itch_trace` showed in DTSS:
1. DTSS hit an LULD pause at 09:42:29 (`H state=P reason=LUDP`), and buy orders at 4.82 queued
   against sells at 3.25.
2. At 09:52:29.890260 Nasdaq printed the reopening cross: a Q cross trade of 22,551 @ 4.11 (type
   H) together with the first three C fills.
3. Then came `H state=T`, followed by about 60 more `C printable=N` fills at 4.11 over the next
   ~320 µs.

The book is legitimately crossed until those trailing fills arrive. The feed now treats each
symbol as "settling" from the open or a resume until its book is first seen uncrossed. With that
rule, the rest of the day has no crossed books.

### Network: full day over loopback multicast

All 423,285,709 messages went out as MoldUDP64 on two loopback multicast groups at 25,000 packets/s
per line (9,019,653 packets per line, about 47 messages per packet, about 1.17 M msg/s, 361–363 s
per run). The receiver was pinned to CPU 12 and the replayer to CPUs 4–9. Each run was compared
on the fly against the golden hashes of the clean offline replay: 100 symbols × 43 checkpoints
(every 10M messages and the last one). Faults are per line, with independent seeds (`seed*2+1`
for A, `seed*2+2` for B). One run each:

| Run | Faults per line (drop / reorder / dup) | Injected drops A + B | Gaps lost on both lines | Retransmit requests | Snapshots | Checkpoints matched | Book ops failed | Longest loop iteration |
|-----|-----|-----|-----|-----|-----|-----|-----|-----|
| clean | 0 | 0 | 0 | 0 | 0 | **43 / 43** | 0 | 2.11 ms |
| seed 1 | 0.1% / 0.1% / 0.1% | 17,940 | 7 | 7 | 0 | **43 / 43** | 0 | 2.07 ms |
| seed 2 | 0.1% / 0.1% / 0.1% | 17,939 | 252 | 252 | 0 | **43 / 43** | 0 | 76.67 ms (see below) |
| seed 3 | 0.1% / 0.1% / 0.1% | 17,908 | 6 | 6 | 0 | **43 / 43** | 0 | 2.40 ms |
| seed 4, all retransmit requests ignored | 0.1% / 0.1% / 0.1% | 18,224 | 4 | 16 (refused) | 4 | **43 / 43** | 0 | 2.90 ms |

- In every run the session completed, there were 0 hash mismatches, 0 parse errors, and 0 crossed
  or locked books. In the four runs without snapshots, all 423,285,709 messages were delivered
  exactly once and in order, and all 417,219,234 book operations succeeded.
- **Seed 2**: one loop iteration took 76.7 ms, during which the receiver did none of its own
  recovery work. It was classed as "other", and the run had 1,735 involuntary context switches,
  so this is most likely preemption on this shared host. Both lines lost about 3,900 packets each
  while it lasted, and 252 retransmit requests repaired them.
- **Snapshot fallback** (seed 4, `--retx-drop 1.0`): each of the 4 double losses went through 4
  refused requests and then a TCP snapshot.
  - The snapshots held 1.74–1.78M orders (about 34 MB) and took 1.06–1.20 s end to end,
    0.49–0.54 s of that loading in steps.
  - Meanwhile 1.27–1.44M messages were buffered in the window and applied after N.
  - No checkpoint fell inside a jumped range, so all 43 were compared.
  - 99,977 messages were never delivered, because the snapshots stood in for them. The 4
    snapshots were as of seq 99,939,753 / 108,741,121 / 111,119,745 / 342,246,996.
- `pacing resets` (11–723 per run) counts times the sender fell more than 16 packets behind its
  schedule and dropped the debt instead of bursting. Effective rates were 24,818–24,998 packets/s.

The clean run at 25k packets/s was lossless only after the stall fixes above. Before them, the
same clean run recovered 1,322 gaps through retransmission, though it still matched 43/43. A
forced-snapshot run fell into a snapshot loop: 262–393 snapshots, with only 1–28 of 43
checkpoints compared.

### Throughput and latency

Benchmarks were pinned to one core (`taskset -c 6`). Google Benchmark reports medians of 3–5
repetitions. Real-data benchmarks use the first 1 GiB of the file held in memory. The machine is shared, so changes are only compared within interleaved A/B runs.

| Benchmark | Result |
|-----------|--------|
| Parse only, real data (`BM_Parse_RealData`) | 127 M msg/s, 3.7 GiB/s (7.8 ns/msg) |
| Order map find hit: 1K / 64K / 2M entries | 3.2 / 2.8 / 7.8 ns |
| Order map insert+erase: 1K / 64K / 2M entries | 4.5 / 6.7 / 32.5 ns per op |
| Full day, optimized book (`replay_offline`, batched, 2 runs) | 66.7 s and 67.6 s, 6.3 M msg/s (158 ns/msg) |
| Full day, `std::map` baseline (`--book baseline`, 1 run, Phase 2) | 434.4 s, 1.0 M msg/s |

Optimization A/B. Each variant is a separate binary, alternated 3 times on the same core:

| Change | Benchmark | Before | After |
|--------|-----------|--------|-------|
| Batched prefetch, batch 8 vs plain walk (same run) | real replay | 5.97 M/s | 7.30 M/s (+22%) |
| Batch size 1 / 4 / 8 / 16 / 32 | real replay | 6.09 / 7.18 / 7.30 / 6.79 / 7.23 M/s | 8 chosen |
| Back-scan level lookup vs binary search | real replay, plain | 5.94–6.06 M/s | 6.48–6.62 M/s (+8%) |
| | real replay, batched 8 | 7.30–7.38 M/s | 8.09–8.17 M/s (+10%) |
| | synthetic, 1M orders / 5,000 symbols | 5.67–6.04 M/s | 6.17–6.30 M/s (+5%) |
| Identity hash vs Fibonacci (rejected) | real replay | 6.49 M/s | 1.77 M/s: dense refs form long probe runs |

Per-message book-update latency (`latency_book`, first 2 GiB = 67.8M book messages, TSC at 2.394 GHz,
unbatched). Each value includes about 12 ns of rdtsc/rdtscp overhead:

| Type | Count | p50 | p90 | p99 | p99.9 | p99.99 |
|------|-------|-----|-----|-----|-------|--------|
| A | 29,322,675 | 148 ns | 263 ns | 485 ns | 737 ns | 5.0 µs |
| D | 27,854,980 | 183 ns | 355 ns | 607 ns | 882 ns | 5.1 µs |
| U | 6,530,826 | 318 ns | 582 ns | 1022 ns | 1678 ns | 11.3 µs |
| E | 1,081,047 | 160 ns | 326 ns | 584 ns | 853 ns | 4.5 µs |
| X | 1,915,188 | 60 ns | 231 ns | 429 ns | 662 ns | 1.1 µs |
| all | 67,797,355 | 158 ns | 356 ns | 649 ns | 1100 ns | 5.5 µs |

Most of the remaining cost is DRAM misses: about 100 ns each on this machine, for the hash slot,
the slab entry and queue neighbours. Batching overlaps these misses for throughput but cannot
lower the latency of a single message. Hugepages (Phase 5) are the next lever. The rare
multi-millisecond maxima are not explained yet; likely candidates are page faults or preemption
on this shared host.
