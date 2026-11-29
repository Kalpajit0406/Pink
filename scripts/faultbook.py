"""Reads the fault books a diagnostics run writes
(`LEONIDA_FAULT_BOOK=<file>`, `runtime/src/fault_book.h`): what the title's
faults on guarded view memory cost, per frame, and which blocks fault again
and again.

    python -I scripts/faultbook.py <file>.0.bin [<file>.1.bin ...] [--freq HZ]

Records of 40 bytes: ticks of the performance counter, three words, the
thread, what. The counter runs at 10 MHz on the Windows versions we run on;
`--freq` says otherwise. Only the standard library is used.

Adapted from the fork's scripts/faultbook.py (same record layout, same
report shape); the What codes match runtime/src/fault_book.h.
"""

import argparse
import bisect
import collections
import struct
import sys

RECORD = struct.Struct("<qQQQII")
WHAT = {
    0: "frame",
    1: "fault",
    2: "taken",
    3: "known",
    4: "asked",
    5: "ours",
    6: "alias",
    7: "open",
    9: "site",
    10: "stored",
    11: "unlocked",
}


def records(path):
    with open(path, "rb") as stream:
        data = stream.read()
    usable = len(data) - len(data) % RECORD.size
    return [RECORD.unpack_from(data, at) for at in range(0, usable, RECORD.size)]


def spread(values):
    """p50, p90, p99, max and sum of `values` (microseconds)."""
    if not values:
        return "none"
    v = sorted(values)

    def q(p):
        return v[min(len(v) - 1, int(p * len(v)))]

    return "n %d, p50 %.1f, p90 %.1f, p99 %.1f, max %.1f, sum %.2f ms" % (
        len(v), q(0.5), q(0.9), q(0.99), v[-1], sum(v) / 1000)


def book(path, freq):
    rs = records(path)
    print("== %s: %d records" % (path, len(rs)))
    if not rs:
        return
    us = lambda ticks: ticks * 1e6 / freq
    by_what = collections.Counter(WHAT.get(r[5], "unknown(%d)" % r[5]) for r in rs)
    print("by kind: " + ", ".join("%s %d" % kv for kv in sorted(by_what.items())))
    # Per-frame fault cost: ticks between a frame record and the next frame
    # record that fault records (what == 1) span, in microseconds.
    frames = [i for i, r in enumerate(rs) if r[5] == 0]
    fault_costs = []
    repeat = collections.Counter()
    for r in rs:
        if r[5] == 1:
            repeat[r[1]] += 1  # block `a` faulted again
    for start, end in zip(frames, frames[1:]):
        span = [r for r in rs[start:end] if r[5] == 1]
        if span:
            # c of a fault record is nanoseconds with the guards' lock held
            # (fork faultbook.rs); report it directly when present.
            fault_costs.append(sum(r[3] for r in span) / 1000.0)
    if fault_costs:
        print("fault cost per frame with faults (us): %s" % spread(fault_costs))
    if repeat:
        print("blocks that fault again and again (block: times):")
        for block, times in repeat.most_common(10):
            print("  0x%x: %d" % (block, times))
    # Sites: which instruction faulted, and on which block.
    sites = collections.Counter((r[1], r[2]) for r in rs if r[5] == 9)
    if sites:
        print("fault sites (instruction, block: times):")
        for (insn, block), times in sites.most_common(10):
            print("  0x%x on 0x%x: %d" % (insn, block, times))


def main(argv=None):
    parser = argparse.ArgumentParser(description="Analyze LEONIDA_FAULT_BOOK books.")
    parser.add_argument("books", nargs="+", help="<file>.<n>.bin from a diagnostics run")
    parser.add_argument("--freq", type=float, default=10_000_000,
                        help="performance-counter frequency in Hz (default 10 MHz)")
    args = parser.parse_args(argv)
    for path in args.books:
        book(path, args.freq)
    return 0


if __name__ == "__main__":
    sys.exit(main())
