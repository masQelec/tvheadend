#!/usr/bin/env python3
"""Exercise the native CUID plan against a Tvheadend binary in a network namespace."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time
from urllib.parse import urlencode, urlsplit
from urllib.request import urlopen


NETWORK = "ab" * 16


def playlist(entries):
    lines = ["#EXTM3U"]
    for cuid, name, epg, url in entries:
        lines.extend((
            f'#EXTINF:-1 CUID="{cuid}" tvg-id="{epg}",{name}',
            f"http://127.0.0.1:29999/{url}",
        ))
    return "\n".join(lines) + "\n"


def review(binary, port, before, expected_count, cases, *, check_timer=False, transport_origin=None, rejected_cases=()):
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        source = root / "playlist.m3u"
        source.write_text(before, encoding="utf-8")
        config = root / "config"
        network = config / "input/iptv/networks" / NETWORK / "config"
        network.parent.mkdir(parents=True)
        network.write_text(json.dumps({
            "class": "iptv_auto_network", "networkname": "CUID preview",
            "url": source.as_uri(), "enabled": True, "skipinitscan": True,
            "idlescan": False, "scan_create": False, "service_sid": 1,
            "bouquet": False, "refetch_period": 1440, "remove_args": "ticket",
        }), encoding="utf-8")

        def api(path, args):
            data = urlencode(args).encode()
            with urlopen(f"http://127.0.0.1:{port}/api/{path}", data, timeout=8) as response:
                return json.load(response)

        def snapshot():
            result = {}
            for resource in ("mpegts/mux", "mpegts/service", "channel"):
                entries = api(resource + "/grid", {"limit": 2048})["entries"]
                result[resource] = sorted(
                    (row["uuid"], row.get("iptv_cuid"), row.get("iptv_url")) for row in entries
                )
            return result

        process = subprocess.Popen([
            str(binary), "-c", str(config), "-C", "--noacl", "--nosatipcli",
            "--http_port", str(port), "--htsp_port", str(port + 1), "--bindaddr",
            "127.0.0.1",
        ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            for _ in range(150):
                if process.poll() is not None:
                    raise RuntimeError("Tvheadend exited before preview")
                try:
                    initial = snapshot()
                    if len(initial["mpegts/mux"]) == expected_count:
                        break
                except OSError:
                    pass
                time.sleep(0.1)
            else:
                raise RuntimeError("Tvheadend did not import the baseline")

            for label, candidate, checks in cases:
                request = {"uuid": NETWORK, "playlist": candidate}
                if transport_origin is not None:
                    request["transport_origin"] = transport_origin
                outcome = api("mpegts/network/preview_playlist", request)
                for key, value in checks.items():
                    assert outcome.get(key) == value, (label, key, outcome)
                assert snapshot() == initial, (label, "preview changed persisted identities")
                print(label, outcome)

            for label, candidate, decisions, checks in rejected_cases:
                request = {"uuid": NETWORK, "playlist": candidate, "transport_origin": transport_origin,
                           "reject_matches": json.dumps(decisions)}
                outcome = api("mpegts/network/preview_playlist", request)
                for key, value in checks.items():
                    assert outcome.get(key) == value, (label, key, outcome)
                assert snapshot() == initial, (label, "preview changed persisted identities")
                print(label, outcome)

            if check_timer:
                alpha = next(mux for mux, cuid, _ in initial["mpegts/mux"] if cuid == "101")
                service = next(row["uuid"] for row in api("mpegts/service/grid", {"limit": 16})["entries"]
                               if row["multiplex_uuid"] == alpha)
                channel = api("channel/create", {"conf": json.dumps({
                    "name": "Preview timer channel", "services": [service],
                })})["uuid"]
                start = int(time.time()) + 3600
                timer = api("dvr/entry/create", {"conf": json.dumps({
                    "enabled": True, "channel": channel, "start": start, "stop": start + 300,
                    "title": {"eng": "Preview timer"}, "disp_title": "Preview timer",
                })})["uuid"]
                with_timer = snapshot()
                outcome = api("mpegts/network/preview_playlist", {
                    "uuid": NETWORK, "playlist": playlist([(102, "Beta", "EPG2", "b.ts")]),
                })
                assert outcome["pending_dvr_removals"] == 1, outcome
                assert snapshot() == with_timer
                assert any(row["uuid"] == timer for row in
                           api("dvr/entry/grid_upcoming", {"limit": 16})["entries"])
                print("pending_timer", outcome)
        finally:
            process.terminate()
            process.wait(timeout=15)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--port", type=int, default=29981)
    parser.add_argument("--original", type=Path)
    parser.add_argument("--replacement", type=Path)
    args = parser.parse_args()
    binary = args.binary.resolve()
    before = [(101, "Alpha", "EPG1", "a.ts"), (102, "Beta", "EPG2", "b.ts"),
              (103, "Gamma", "EPG3", "c.ts")]
    cases = [
        ("stable", before, {"matched": 3, "changed_cuid": 0}),
        ("reordered", before[::-1], {"matched": 3, "changed_cuid": 0}),
        ("changed_url", [(101, "Alpha", "EPG1", "a.m3u8"), *before[1:]], {"matched": 3}),
        ("changed_cuid", [(111, "Alpha", "EPG1", "a.ts"), *before[1:]], {"changed_cuid": 1}),
        ("all_urls_and_cuids", [(111, "Alpha", "EPG1", "a.m3u8"),
                                (112, "Beta", "EPG2", "b.m3u8"),
                                (113, "Gamma", "EPG3", "c.m3u8")],
         {"matched": 3, "changed_cuid": 3}),
        ("cycle", [(102, "Alpha", "EPG1", "a.m3u8"), (103, "Beta", "EPG2", "b.m3u8"),
                   (101, "Gamma", "EPG3", "c.m3u8")],
         {"matched": 3, "changed_cuid": 3, "reused_cuid": 3}),
        ("swap", [(102, "Alpha", "EPG1", "a.m3u8"), (101, "Beta", "EPG2", "b.m3u8"),
                  before[2]], {"matched": 3, "changed_cuid": 2, "reused_cuid": 2}),
        ("stable_and_regenerated", [(101, "Alpha", "EPG1", "a.m3u8"),
                                     (112, "Beta", "EPG2", "b.m3u8"),
                                     (103, "Gamma", "EPG3", "c.m3u8")],
         {"matched": 3, "changed_cuid": 1}),
        ("rename", [(101, "New Alpha", "EPG1", "new.m3u8"), *before[1:]],
         {"matched": 3, "unresolved_cuid": 0}),
        ("conflict", [(101, "Beta", "EPG2", "a.ts"), (112, "Alpha", "EPG1", "new.m3u8"),
                      before[2]], {"reason": "conflicting_identity_evidence"}),
        ("ambiguous", [(111, "Alpha", "EPG1", "new.m3u8"), (112, "Alpha", "EPG1", "new2.m3u8"),
                       *before[1:]], {"matched": 2, "ambiguous": 2}),
        ("missing_epg", [(101, "Alpha", "", "a.m3u8"), *before[1:]],
         {"matched": 2, "unresolved_cuid": 1}),
        ("reused_by_addition", [(111, "Alpha", "EPG1", "a.m3u8"),
                                (101, "New Channel", "EPG4", "new.m3u8"), before[2]],
         {"matched": 2, "reused_cuid": 1, "unmatched_new": 1, "unmatched_old": 1}),
        ("duplicate_cuid", [before[0], (101, "Beta", "EPG2", "b.ts")],
         {"reason": "invalid_playlist"}),
        ("duplicate_url", [before[0], (102, "Beta", "EPG2", "a.ts?ticket=1")],
         {"reason": "invalid_playlist"}),
    ]
    review(binary, args.port, playlist(before), 3,
           [(label, playlist(items), checks) for label, items, checks in cases] +
           [("incomplete", playlist(before) + "#EXTINF:-1 CUID=999,Truncated\n",
             {"reason": "invalid_playlist"})], check_timer=True)
    origin = "http://127.0.0.1:29999"
    before = [(101, "Alpha", "EPG1", "account/1.ts"),
              (102, "Beta", "EPG2", "account/2.ts")]
    technical = [
        ("transport_permutation", [(102, "Alpha changed", "", "account/1.m3u8"),
                                   (101, "Beta changed", "", "account/2.m3u8")],
         {"matched": 2, "transport_pairs": 2, "transport_only_matches": 2, "changed_cuid": 2}),
        ("other_account", [(211, "Alpha changed", "", "other/1.m3u8")],
         {"transport_pairs": 0, "matched": 0}),
        ("ambiguous_transport_destination", [(211, "Alpha", "", "account/1.ts"),
                                              (212, "Other", "", "account/1.m3u8")],
         {"reason": "duplicate_transport_key"}),
        ("epg_transport_conflict", [(211, "Alpha", "EPG3", "account/1.m3u8")],
         {"reason": "conflicting_transport_evidence", "transport_epg_conflicts": 1}),
        ("metadata_transport_conflict", [(211, "Beta", "EPG2", "account/1.m3u8")],
         {"reason": "conflicting_transport_evidence", "transport_identity_conflicts": 1}),
        ("query_outside_contract", [(211, "Alpha changed", "", "account/1.m3u8?ticket=1")],
         {"transport_pairs": 0, "matched": 0}),
    ]
    review(binary, args.port, playlist(before), 2,
           [(label, playlist(items), checks) for label, items, checks in technical] +
           [("different_origin", playlist([(211, "Alpha changed", "", "account/1.m3u8")])
             .replace("127.0.0.1:", "127.0.0.2:"), {"transport_pairs": 0, "matched": 0})],
           transport_origin=origin)
    duplicated = before + [(103, "Other", "", "account/1.m3u8")]
    review(binary, args.port, playlist(duplicated), 3,
           [("ambiguous_transport_source", playlist(before), {"reason": "duplicate_transport_key"})],
           transport_origin=origin)
    original = playlist([(101, "Alpha", "EPG1", "account/1.ts"),
                         (102, "Beta", "EPG2", "account/2.ts")])
    replacement = playlist([(101, "Beta", "EPG2", "account/1.m3u8")])
    decisions = {"old_sha256": hashlib.sha256(original.encode()).hexdigest(),
                 "new_sha256": hashlib.sha256(replacement.encode()).hexdigest()}
    review(binary, args.port, original, 2, [], transport_origin=origin, rejected_cases=[
        ("reject_only_transport", replacement, dict(decisions, pairs={"101": ["101"]}),
         {"matched": 1, "unmatched_old": 1, "unmatched_new": 0, "transport_identity_conflicts": 0}),
        ("reject_all_candidates", replacement, dict(decisions, pairs={"101": ["101", "102"]}),
         {"matched": 0, "unmatched_old": 2, "unmatched_new": 1, "unresolved_cuid": 0}),
        ("unrelated_rejection_keeps_conflict", replacement, dict(decisions, pairs={"101": ["102"]}),
         {"reason": "conflicting_transport_evidence"}),
        ("stale_source_hash", replacement, dict(decisions, old_sha256="0" * 64, pairs={"101": ["101"]}),
         {"reason": "stale_playlist"}),
        ("duplicate_rejection", replacement, dict(decisions, pairs={"101": ["101", "101"]}),
         {"reason": "invalid_match_rejections"}),
    ])
    if args.original and args.replacement:
        original = args.original.read_text(encoding="utf-8")
        replacement = args.replacement.read_text(encoding="utf-8")
        review(binary, args.port, original, 714, [("traditional_to_hls", replacement, {})])
        review(binary, args.port, replacement, 716, [("hls_to_traditional", original, {})])
        first_url = next(urlsplit(line) for line in original.splitlines() if line.startswith(("http://", "https://")))
        scope = first_url.scheme + "://" + first_url.netloc
        for label, source, count, candidate in (
            ("traditional_to_hls_transport", original, 714, replacement),
            ("hls_to_traditional_transport", replacement, 716, original),
        ):
            review(binary, args.port, source, count, [(label, candidate, {
                "reason": "conflicting_transport_evidence", "transport_pairs": 690,
                "transport_identity_conflicts": 2, "transport_epg_conflicts": 2,
            })], transport_origin=scope)



if __name__ == "__main__":
    main()
