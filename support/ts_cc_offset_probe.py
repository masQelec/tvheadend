#!/usr/bin/env python3
"""Read-only continuity analysis: constant per-PID CC offset at each boundary.

Unlike unconditional renumbering, this preserves existing within-segment
counter jumps, duplicate counters, and all payload/clock bytes.
Only intended for independently aligned 188-byte TS files.
"""
import argparse
import sys
from pathlib import Path


def normalize(paths, output):
    last = {}
    for path in paths:
        offsets = {}
        with path.open("rb") as source:
            while True:
                p = source.read(188)
                if not p:
                    break
                if len(p) != 188 or p[0] != 0x47:
                    raise ValueError("invalid transport packet")
                pid = ((p[1] & 31) << 8) | p[2]
                afc = (p[3] >> 4) & 3
                cc = p[3] & 15
                if not afc:
                    raise ValueError("invalid adaptation control")
                if afc & 2 and (p[4] > 183 or (afc == 3 and p[4] == 183)):
                    raise ValueError("invalid adaptation field")
                if pid != 8191:
                    if pid not in offsets:
                        offsets[pid] = (
                            (last[pid] + bool(afc & 1) - cc) & 15
                            if pid in last else 0
                        )
                    cc = (cc + offsets[pid]) & 15
                    p = p[:3] + bytes([(p[3] & 240) | cc]) + p[4:]
                    last[pid] = cc
                output.write(p)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("segments", nargs="+", type=Path)
    args = parser.parse_args()
    if len(args.segments) < 2 or sys.stdout.isatty():
        parser.error("provide at least two files and redirect output")
    normalize(args.segments, sys.stdout.buffer)


if __name__ == "__main__":
    main()
