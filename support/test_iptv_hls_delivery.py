#!/usr/bin/env python3
"""Check an isolated Tvheadend pass stream against a known complete MPEG-TS capture.

Start Tvheadend with an idle, disposable configuration containing the IPTV
mux and mapped channel under test. Serve the input fixture as a finite HLS playlist. Supply a validated pass
capture of that fixture containing the initial SDT.
Additional playlist URLs may inject a failed segment download or use AES-128.
The test changes the mux URL and restores it when finished.
"""

import argparse
import json
from pathlib import Path
import urllib.parse
import urllib.request

TS_SIZE = 188
SDT_PID = 0x11


def packets(data):
    if len(data) % TS_SIZE:
        raise AssertionError("Truncated TS packet")
    for offset in range(0, len(data), TS_SIZE):
        packet = data[offset:offset + TS_SIZE]
        if packet[0] != 0x47 or packet[1] & 0x80:
            raise AssertionError(f"Invalid TS packet at byte {offset}")
        yield ((packet[1] & 31) << 8) | packet[2], packet


def selected_packets(data, pids):
    # The pass muxer can assign different continuity counters.
    return [
        (pid, packet[:3] + bytes([packet[3] & 0xf0]) + packet[4:])
        for pid, packet in packets(data) if pid in pids
    ]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", required=True, help="Isolated Tvheadend HTTP URL")
    parser.add_argument("--mux", required=True, help="IPTV mux UUID")
    parser.add_argument("--channel", required=True, help="Mapped channel UUID")
    parser.add_argument("--pid", action="append", type=lambda x: int(x, 0), required=True,
                        help="Elementary PID to compare, repeat for each audio/video PID")
    parser.add_argument("--reference", type=Path, required=True,
                        help="Complete reference capture from the pass profile")
    parser.add_argument("--queue-size", type=int, help="Optional HTTP capture queue override")
    parser.add_argument("playlist", nargs="+", help="Nominal and fault-injection playlist URLs")
    args = parser.parse_args()
    base = args.server.rstrip("/") + "/"

    def api(endpoint, params):
        request = urllib.request.Request(base + "api/" + endpoint,
                                         urllib.parse.urlencode(params).encode())
        with urllib.request.urlopen(request, timeout=10) as response:
            return json.loads(response.read() or "{}")

    def save(url, use_libav):
        api("idnode/save", {"node": json.dumps({"uuid": args.mux,
                                               "iptv_url": url, "use_libav": use_libav})})

    pids = set(args.pid) | {SDT_PID}
    expected = selected_packets(args.reference.read_bytes(), pids)
    if not expected or expected[0][0] != SDT_PID:
        raise ValueError("The fixture must start with an SDT before elementary media")
    params = {"profile": "pass"}
    if args.queue_size is not None:
        params["qsize"] = args.queue_size
    stream = f"{base}stream/channel/{args.channel}?{urllib.parse.urlencode(params)}"
    original = api("idnode/load", {"uuid": args.mux})["entries"][0]["params"]
    original = {entry["id"]: entry.get("value") for entry in original}
    try:
        for url in args.playlist:
            save(url, -1)
            with urllib.request.urlopen(stream, timeout=45) as response:
                capture = response.read()
            actual = selected_packets(capture, pids)
            if actual != expected:
                mismatch = next((i for i, pair in enumerate(zip(expected, actual))
                                 if pair[0] != pair[1]), min(len(expected), len(actual)))
                raise AssertionError(
                    f"{url} differs at selected packet {mismatch}. "
                    f"Expected {len(expected)}, received {len(actual)}."
                )
            print(f"PASS {url} ({len(capture) // TS_SIZE} TS packets)", flush=True)
    finally:
        save(original["iptv_url"], original["use_libav"])


if __name__ == "__main__":
    main()
