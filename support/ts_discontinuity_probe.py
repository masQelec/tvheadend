#!/usr/bin/env python3
"""Experimental read-only boundary repair streamed to stdout.

Preserve original payload, PCR, PTS and DTS. Insert an adaptation-only
discontinuity packet before the first packet of each non-null PID at
each segment boundary. This is a diagnostic, not a production muxer:
it does not repair truncated PES, change PID maps or normalize clocks.
"""
import argparse
import sys
from pathlib import Path

TS = 188


def discontinuity_packet(pid, cc):
    if not 0 <= pid < 8191 or not 0 <= cc <= 15:
        raise ValueError("invalid PID or continuity counter")
    return bytes((0x47, pid >> 8, pid & 255, 0x20 | cc,
                  183, 0x80)) + b"\xff" * 182


def packets(source):
    while True:
        p = source.read(TS)
        if not p:
            return
        if len(p) != TS or p[0] != 0x47:
            raise ValueError("invalid or truncated transport packet")
        yield p


def repair(paths, output):
    last = {}
    for index, path in enumerate(paths):
        seen = set()
        with path.open("rb") as source:
            for p in packets(source):
                pid = ((p[1] & 31) << 8) | p[2]
                cc = p[3] & 15
                if pid != 8191:
                    if index and pid not in seen:
                        output.write(discontinuity_packet(
                            pid, last.get(pid, cc)))
                    seen.add(pid)
                    last[pid] = cc
                output.write(p)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("segments", nargs="+", type=Path)
    args = parser.parse_args()
    if len(args.segments) < 2:
        parser.error("at least two segments required")
    if sys.stdout.isatty():
        parser.error("redirect binary output to a decoder or test file")
    repair(args.segments, sys.stdout.buffer)


if __name__ == "__main__":
    main()
