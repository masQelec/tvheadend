#!/usr/bin/env python3
"""Read-only MPEG-TS boundary audit for recording segments. No media is modified."""
import argparse
import collections
import json
from pathlib import Path

PACKET = 188


def inspect(path):
    states = {}
    errors = collections.Counter()
    count = 0
    with path.open("rb") as stream:
        while True:
            p = stream.read(PACKET)
            if not p:
                break
            if len(p) != PACKET:
                errors["trailing_bytes"] = len(p)
                break
            count += 1
            if p[0] != 0x47:
                errors["sync"] += 1
                continue
            pid = ((p[1] & 31) << 8) | p[2]
            if pid == 8191:
                continue
            afc = (p[3] >> 4) & 3
            cc = p[3] & 15
            if p[1] & 128:
                errors["transport_error"] += 1
            if not afc:
                errors["invalid_afc"] += 1
                continue
            discontinuity = False
            start = 4
            if afc & 2:
                length = p[4]
                start = 5 + length
                if start > PACKET or (afc == 3 and start == PACKET):
                    errors["invalid_adaptation"] += 1
                    continue
                discontinuity = length > 0 and bool(p[5] & 128)
            if not (afc & 1):
                if discontinuity and pid in states:
                    states[pid]["reset"] = True
                continue
            pusi = bool(p[1] & 64)
            state = states.setdefault(pid, {
                "first_cc": cc, "first_pusi": pusi,
                "first_discontinuity": discontinuity,
                "last_cc": None, "payload_packets": 0,
                "cc_breaks": 0, "duplicates": 0,
                "last_pusi_packet": None, "reset": False,
            })
            if state["last_cc"] is not None and not (
                discontinuity or state["reset"]
            ):
                if cc == state["last_cc"] and p == state.get("_last"):
                    state["duplicates"] += 1
                elif cc != ((state["last_cc"] + 1) & 15):
                    state["cc_breaks"] += 1
            state["reset"] = False
            state["last_cc"] = cc
            state["_last"] = p
            state["payload_packets"] += 1
            if pusi:
                state["last_pusi_packet"] = count - 1
                payload = p[start:]
                if len(payload) >= 6 and payload[:3] == b"\x00\x00\x01":
                    state["last_pes_declared"] = int.from_bytes(payload[4:6], "big")
                    state["last_pes_payload_seen"] = len(payload) - 6
                else:
                    state.pop("last_pes_declared", None)
                    state.pop("last_pes_payload_seen", None)
            elif "last_pes_payload_seen" in state:
                state["last_pes_payload_seen"] += PACKET - start
    for state in states.values():
        state.pop("_last", None)
    return {"bytes": path.stat().st_size, "packets": count,
            "errors": dict(errors), "pids": states}


def boundary(a, b):
    result = []
    for pid in sorted(set(a["pids"]) | set(b["pids"])):
        old = a["pids"].get(pid)
        new = b["pids"].get(pid)
        row = {"pid": pid, "present_before": old is not None,
               "present_after": new is not None}
        if old is not None and new is not None:
            expected = (old["last_cc"] + 1) & 15
            row.update(expected_cc=expected, actual_cc=new["first_cc"],
                       cc_jump=expected != new["first_cc"],
                       starts_pusi=new["first_pusi"],
                       starts_discontinuity=new["first_discontinuity"])
            declared = old.get("last_pes_declared")
            seen = old.get("last_pes_payload_seen")
            if declared:
                row["previous_pes_short"] = seen < declared
        result.append(row)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("segments", type=Path, nargs="+")
    args = parser.parse_args()
    if len(args.segments) < 2:
        parser.error("at least two segments required")
    reports = [inspect(p) for p in args.segments]
    print(json.dumps({"segments": reports,
                      "boundaries": [boundary(a, b) for a, b in
                                     zip(reports, reports[1:])]}, indent=2))


if __name__ == "__main__":
    main()
