#!/usr/bin/env python3
"""Run with a native Tvheadend binary and test_iptv_cuid_recovery_fault.so.

Uses loopback ports 29981 and 29982 and generates its own profile.
"""

import argparse
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time
from urllib.parse import urlencode
from urllib.request import urlopen

from test_iptv_cuid_preview import NETWORK
from test_iptv_cuid_recovery import htsp_channels


def api(endpoint, **fields):
    with urlopen(f"http://127.0.0.1:29981/api/{endpoint}",
                 urlencode(fields or {"limit": 2048}).encode(), timeout=5) as response:
        return json.load(response)


def verify_metadata(bouquet, channels, numbers, groups):
    persisted = json.loads(bouquet.read_text())["services"]
    expected = {service: numbers[cuid] * 1000000
                for cuid, (_, service, _) in channels.items()}
    assert {key: value["lcn"] for key, value in persisted.items()} == expected
    htsp, tags = htsp_channels(by_uuid=True, metadata=True)
    assert set(htsp) == {row["uuid"] for _, _, row in channels.values()}
    assert len({row["channelId"] for row in htsp.values()}) == len(htsp)
    for cuid, (_, _, row) in channels.items():
        event = htsp[row["uuid"]]
        assert (event["channelNumber"], event.get("channelNumberMinor", 0)) == (numbers[cuid], 0)
        assert groups[cuid] <= {tag["tagName"] for tag in tags.values()
                               if tag["tagId"] in event.get("tags", [])}
    return {uuid: row["channelId"] for uuid, row in htsp.items()}


def snapshot():
    services = {row["multiplex_uuid"]: row["uuid"] for row in api("mpegts/service/grid")["entries"]}
    channels = {sid: row for row in api("channel/grid")["entries"] if row["enabled"]
                for sid in row["services"]}
    return {str(row["iptv_cuid"]): (row["uuid"], services[row["uuid"]],
                                    channels[services[row["uuid"]]])
            for row in api("mpegts/mux/grid")["entries"]}


def playlist(rows, suffix):
    return "#EXTM3U\n" + "".join(
        f'#EXTINF:-1 CUID="{cuid}" tvg-id="{name}" tvh-chnum="{lcn}" group-title="Lineup",{name}\n'
        f"http://127.0.0.1:29999/{cuid}.{suffix}\n" for cuid, name, lcn in rows)


def run(binary, fault_library):
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        network = root / "input/iptv/networks" / NETWORK
        network.mkdir(parents=True)
        source = root / "playlist.m3u"
        source.write_text(playlist([(11, "Keep", 7), (12, "Remove", 8)], "ts"))
        target = playlist([(11, "Keep", 17), (13, "Add", 23)], "m3u8")
        (network / "config").write_text(json.dumps({
            "class": "iptv_auto_network", "networkname": "Bouquet regression",
            "url": source.as_uri(), "enabled": True, "skipinitscan": True,
            "idlescan": False, "scan_create": False, "service_sid": 1, "bouquet": True,
        }))
        bouquet = root / "bouquet" / ("cd" * 16)
        bouquet.parent.mkdir()
        bouquet.write_text(json.dumps({
            "name": "Bouquet regression", "source": f"iptv-network://{NETWORK}",
            "enabled": True, "maptoch": True, "mapopt": ["mapradio", "encrypted"],
            "services": {},
        }))
        process = None

        def start(fault=None):
            env = os.environ.copy()
            if fault:
                env.update(LD_PRELOAD=str(fault_library), IPTV_REPLAY_FAULT=fault)
            return subprocess.Popen([
                binary, "-c", work, "-C", "--noacl", "--nosatipcli",
                "--http_port", "29981", "--htsp_port", "29982", "--bindaddr", "127.0.0.1",
            ], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        def stop():
            if process.poll() is None:
                process.terminate()
            process.wait(timeout=15)

        def wait(count):
            for _ in range(120):
                assert process.poll() is None
                try:
                    rows = api("channel/grid")["entries"]
                    if sum(row["enabled"] for row in rows) == count:
                        return
                except OSError:
                    pass
                time.sleep(.25)
            raise AssertionError(f"Expected {count} active channels")

        try:
            process = start()
            wait(2)
            before = snapshot()
            kept = before["11"][2]
            manual = api("channeltag/create", conf=json.dumps(
                {"name": "Manual", "enabled": True}))["uuid"]
            api("idnode/save", node=json.dumps({"uuid": kept["uuid"], "tags": kept["tags"] + [manual]}))
            old_ids = htsp_channels(by_uuid=True)
            request = dict(uuid=NETWORK, playlist=target, transport_origin="http://127.0.0.1:29999")
            preview = api("mpegts/network/preview_playlist", **request)
            assert (preview["matched"], preview["unmatched_old"], preview["unmatched_new"]) == (1, 1, 1)
            changes = dict(add=["13"], remove=[before["12"][0]], add_channels=["13"],
                           retire_channels=[before["12"][2]["uuid"]])
            staged = api("mpegts/network/stage_playlist", **request, revision=preview["revision"],
                         identity_changes=json.dumps(changes))
            assert staged.get("status") == "restart_required", staged.get("reason")
            journal = network / ".playlist-transition"
            stop()
            process = start("bouquet_eio")
            wait(0)
            assert journal.exists() and not api("mpegts/mux/grid")["entries"]
            stop()
            process = start("bouquet_kill")
            assert process.wait(timeout=20) == -signal.SIGKILL and journal.exists()

            recovered_ids = None
            for _ in range(2):
                process = start()
                wait(2)
                after = snapshot()
                assert set(after) == {"11", "13"}
                assert after["11"][:2] == before["11"][:2] and after["11"][2]["uuid"] == kept["uuid"]
                assert not journal.exists() and source.read_text() == target
                retired = json.loads((root / "channel/config" / before["12"][2]["uuid"]).read_text())
                assert not retired["enabled"] and not retired["services"]
                ids = verify_metadata(root / "bouquet" / kept["bouquet"], after,
                                      {"11": 17, "13": 23}, {"11": {"Lineup", "Manual"}, "13": {"Lineup"}})
                assert ids[kept["uuid"]] == old_ids[kept["uuid"]]
                assert ids[after["13"][2]["uuid"]] not in old_ids.values()
                if recovered_ids is not None:
                    assert ids == recovered_ids
                recovered_ids = ids
                stop()
            print("PASS bouquet LCN, UUIDs, HTSP and groups after EIO, SIGKILL and restart")
        finally:
            if process is not None:
                stop()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("fault_library", type=Path)
    args = parser.parse_args()
    run(args.binary.resolve(), args.fault_library.resolve())
