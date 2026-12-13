#!/usr/bin/env python3
"""Independent per-type message counts and share totals for an ITCH 5.0 file, using meatpy.

    python verify_counts.py <file.NASDAQ_ITCH50> [--limit-mb N] > counts_meatpy.csv

Framing is done here in plain Python. Every message type meatpy knows is decoded with
meatpy's own struct layouts (meatpy.itch50.ITCH50MessageParser.ITCH_factory), and its body
length must equal meatpy's size for that type. Types meatpy 0.0.3 does not implement
(J, h, O) are only counted.

Output, on stdout, matches `itch_count --csv` so the two can be diffed:
    type,name,count
followed by `#`-prefixed share totals, to compare with `replay_offline`'s share-flow totals:
    added     = A + F shares + U new shares
    executed  = E + C executed shares
    cancelled = X cancelled shares
"""

import argparse
import mmap
import sys
import time
from collections import Counter

from meatpy.itch50.itch50_message_parser import ITCH50MessageParser

ALL_TYPES = "SRHYLVWKJhAFECXDUPQBINO"
NAMES = {
    "S": "System Event", "R": "Stock Directory", "H": "Stock Trading Action", "Y": "Reg SHO Restriction",
    "L": "Market Participant Position", "V": "MWCB Decline Level", "W": "MWCB Status",
    "K": "IPO Quoting Period Update", "J": "LULD Auction Collar", "h": "Operational Halt",
    "A": "Add Order", "F": "Add Order MPID", "E": "Order Executed", "C": "Order Executed With Price",
    "X": "Order Cancel", "D": "Order Delete", "U": "Order Replace", "P": "Trade", "Q": "Cross Trade",
    "B": "Broken Trade", "I": "NOII", "N": "RPII", "O": "DLCR Price Discovery",
}
MEATPY_TYPES = set(b"SRHYLVWKAFECXDUPQBIN")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("path")
    ap.add_argument("--limit-mb", type=int, default=0, help="stop after this many MiB (0 = whole file)")
    args = ap.parse_args()

    parser = ITCH50MessageParser()
    factory = parser.ITCH_factory
    counts = Counter()
    added = executed = cancelled = 0
    size_mismatch = 0
    t0 = time.time()

    with open(args.path, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as data:
        end = len(data)
        if args.limit_mb:
            end = min(end, args.limit_mb << 20)
        off = 0
        n = 0
        while off + 2 <= end:
            ln = (data[off] << 8) | data[off + 1]
            if off + 2 + ln > end:
                break
            body = data[off + 2 : off + 2 + ln]
            off += 2 + ln
            t = body[0]
            counts[t] += 1
            n += 1
            if t in MEATPY_TYPES:
                m = factory(body)
                if m.message_size != ln:
                    size_mismatch += 1
                if t == 0x41 or t == 0x46:  # A F
                    added += m.shares
                elif t == 0x55:  # U
                    added += m.shares
                elif t == 0x45 or t == 0x43:  # E C
                    executed += m.shares
                elif t == 0x58:  # X
                    cancelled += m.cancelShares
            if n % 20_000_000 == 0:
                print(f"{n:,} messages, {off / 2**30:.1f} GiB, {time.time() - t0:.0f} s", file=sys.stderr, flush=True)

    print("type,name,count")
    for c in ALL_TYPES:
        print(f"{c},{NAMES[c]},{counts.get(ord(c), 0)}")
    unknown = sum(v for k, v in counts.items() if chr(k) not in ALL_TYPES)
    print(f"# total,{sum(counts.values())}")
    print(f"# unknown_types,{unknown}")
    print(f"# meatpy_size_mismatches,{size_mismatch}")
    print(f"# bytes_consumed,{off}")
    print(f"# shares_added,{added}")
    print(f"# shares_executed,{executed}")
    print(f"# shares_cancelled,{cancelled}")
    print(f"done in {time.time() - t0:.0f} s", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
