#!/usr/bin/env python3
"""Stage a synthetic IPTV identity transition and inspect the restarted server."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import tempfile
import time
from urllib.parse import urlencode
from urllib.request import urlopen

from test_iptv_cuid_preview import NETWORK, playlist


def htsp_channels():
    def encode(fields):
        output = b""
        for name, value in fields.items():
            name = name.encode()
            kind = 2 if isinstance(value, int) else 3
            data = value.to_bytes(4, "little") if kind == 2 else value.encode()
            output += struct.pack(">BBI", kind, len(name), len(data)) + name + data
        return struct.pack(">I", len(output)) + output

    def decode(message):
        values = {}
        offset = 0
        while offset < len(message):
            kind, name_len, size = struct.unpack_from(">BBI", message, offset)
            offset += 6
            name = message[offset:offset + name_len].decode()
            offset += name_len
            value = message[offset:offset + size]
            offset += size
            if kind == 2:
                values[name] = int.from_bytes(value, "little")
            elif kind == 3:
                values[name] = value.decode()
        return values

    channels = {}
    with socket.create_connection(("127.0.0.1", 29982), timeout=5) as conn, conn.makefile("rb") as stream:
        conn.sendall(encode({"method": "hello", "clientname": "CUID fixture", "htspversion": 42, "seq": 1}))
        size, = struct.unpack(">I", stream.read(4))
        hello = decode(stream.read(size))
        assert hello.get("htspversion"), hello
        conn.sendall(encode({"method": "enableAsyncMetadata", "epg": 0, "seq": 2}))
        while True:
            size, = struct.unpack(">I", stream.read(4))
            event = decode(stream.read(size))
            if event.get("method") == "initialSyncCompleted":
                return channels
            if event.get("method") == "channelAdd":
                channels[event["channelName"]] = event["channelId"]


def add_metadata(data, update=False):
    lines = []
    position = 0
    for line in data.splitlines():
        if line.startswith("#EXTINF:"):
            position += 1
            header, name = line.split(",", 1)
            number = position + (20 if update else 0)
            icon = "updated" if update else "original"
            line = (f'{header} tvg-chno="{number}" tvg-logo="http://127.0.0.1/{icon}.png"'
                    f',{name}')
        lines.append(line)
    return "\n".join(lines) + "\n"


def run(binary, fault_library, structural):
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        source = root / "playlist.m3u"
        config = root / "config"
        network = config / "input/iptv/networks" / NETWORK / "config"
        journal = network.parent / ".playlist-transition"
        original = add_metadata(playlist([(11, "Alpha", "EPG1", "account/1.ts"),
                             (12, "Beta", "EPG2", "account/2.ts"),
                             (13, "Gamma", "", "account/3.ts")]))
        target = add_metadata(playlist([(12, "Alpha renamed", "EPG1", "account/1.m3u8"),
                           (13, "Beta", "EPG2", "account/2.m3u8"),
                           (11, "Gamma", "EPG3", "account/3.m3u8")]), update=True)
        if structural:
            original += playlist([(14, "Delta", "EPG4", "account/4.ts")]).split("\n", 1)[1]
            target += playlist([(15, "Epsilon", "EPG5", "account/5.m3u8")]).split("\n", 1)[1]
        source.write_text(original)
        expected_count = 4 if structural else 3
        attested = None
        network.parent.mkdir(parents=True)
        network.write_text(json.dumps({
            "class": "iptv_auto_network", "networkname": "CUID commit fixture",
            "url": source.as_uri(), "enabled": True, "skipinitscan": True,
            "idlescan": False, "scan_create": False, "service_sid": 1,
            "bouquet": False, "refetch_period": 1440,
        }))

        def api(path, args=None):
            data = urlencode(args or {}).encode()
            with urlopen(f"http://127.0.0.1:29981/api/{path}", data, timeout=4) as response:
                return json.load(response)

        def grid(resource):
            return api(resource + "/grid", {"limit": 16, "hidemode": "none"})["entries"]

        def launch(mode=None):
            env = os.environ.copy()
            if mode:
                env.update(LD_PRELOAD=str(fault_library), IPTV_REPLAY_FAULT=mode)
            return subprocess.Popen([
                str(binary), "-c", str(config), "-C", "--noacl", "--nosatipcli",
                "--http_port", "29981", "--htsp_port", "29982", "--bindaddr", "127.0.0.1",
            ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)

        def stop(child, force=False):
            if child.poll() is None:
                child.send_signal(signal.SIGKILL if force else signal.SIGTERM)
            child.wait(timeout=12)

        def wait(child, count):
            for _ in range(150):
                assert child.poll() is None
                try:
                    rows = grid("mpegts/mux")
                    if len(rows) == count:
                        return rows
                except OSError:
                    pass
                time.sleep(0.1)
            raise RuntimeError("expected mux count not reached")

        def plan(candidate=target):
            return api("mpegts/network/preview_playlist", {
                "uuid": NETWORK, "playlist": candidate, "transport_origin": "http://127.0.0.1:29999",
            })

        def stage(revision, candidate=target):
            options = {"uuid": NETWORK, "playlist": candidate, "revision": revision,
                       "transport_origin": "http://127.0.0.1:29999"}
            if attested is not None:
                options["identity_changes"] = json.dumps(attested)
            return api("mpegts/network/stage_playlist", options)

        child = launch("stage" if fault_library else None)
        try:
            rows = wait(child, expected_count)
            first = {row["iptv_sname"]: row for row in rows}
            services = grid("mpegts/service")
            assert len(services) == expected_count
            channels = {}
            for service in services:
                if structural and service["multiplex_uuid"] == first["Delta"]["uuid"]:
                    continue
                settings = {"services": [service["uuid"]]}
                if service["multiplex_uuid"] != first["Alpha"]["uuid"]:
                    settings["name"] = service["uuid"]
                channel = api("channel/create", {"conf": json.dumps(settings)})
                channels[channel["uuid"]] = {service["uuid"]}
            htsp_before = htsp_channels()
            assert len(htsp_before) == 3 and "Alpha" in htsp_before, htsp_before
            current = plan()
            assert current["changed_cuid"] == 3, current
            api("idnode/save", {"node": json.dumps({"uuid": NETWORK, "priority": 2})})
            assert stage(current["revision"])["reason"] == "stale_plan"
            incomplete = target.splitlines(keepends=True)
            incomplete = "".join(incomplete[:-2])
            assert stage(plan(incomplete)["revision"], incomplete)["reason"] == "complete_identity_mapping_required"
            assert not journal.exists()
            if structural:
                assert stage(plan()["revision"])["reason"] == "complete_identity_mapping_required"
                without_alpha = "#EXTM3U\n" + "".join(original.splitlines(keepends=True)[3:])
                attested = {"add": [], "remove": [first["Alpha"]["uuid"]]}
                assert stage(plan(without_alpha)["revision"], without_alpha)["reason"] == "removal_has_references"
                attested = {"add": ["14"], "remove": [first["Delta"]["uuid"]]}
                assert stage(plan()["revision"])["reason"] == "addition_not_attested"
                attested = {"add": ["15"], "remove": [first["Delta"]["uuid"]]}
            grouped = target.replace('tvg-chno="21"', 'tvg-chno="21" group-title="New managed group"', 1)
            assert stage(plan(grouped)["revision"], grouped)["reason"] == "transactional_group_change_unsupported"
            assert not journal.exists()
            start = int(time.time()) + 3600
            timer = api("dvr/entry/create", {"conf": json.dumps({
                "enabled": True, "channel": next(iter(channels)), "start": start, "stop": start + 300,
                "title": {"eng": "Transition timer"}, "disp_title": "Transition timer",
            })})["uuid"]
            assert stage(plan()["revision"])["reason"] == "network_has_active_or_pending_dvr"
            api("dvr/entry/cancel", {"uuid": timer})
            if fault_library:
                assert stage(plan()["revision"])["reason"] == "journal_write_failed"
                assert not journal.exists()
                print("stage_io_no_journal_or_mutation", flush=True)
            revision = plan()["revision"]
            with ThreadPoolExecutor(max_workers=2) as requests:
                decisions = list(requests.map(stage, (revision, revision)))
            assert sum(item.get("status") == "restart_required" for item in decisions) == 1, decisions
            assert sum(item.get("reason") == "transition_already_pending" for item in decisions) == 1, decisions
            assert source.read_text() == original
            assert journal.is_file()
            assert journal.stat().st_mode & 0o077 == 0
            assert {row["iptv_cuid"] for row in grid("mpegts/mux")} == {str(row["iptv_cuid"]) for row in first.values()}, [(r["iptv_sname"],r["iptv_cuid"]) for r in grid("mpegts/mux")]
        finally:
            stop(child, force=True)

        edited = original + "# concurrent local edit\n"
        source.write_text(edited)
        child = launch()
        try:
            wait(child, 0)
            assert not grid("mpegts/network")[0]["enabled"]
            assert journal.is_file()
            assert source.read_text() == edited
            print("concurrent_playlist_edit_blocks_recovery", flush=True)
        finally:
            stop(child)
        source.write_text(original)

        if fault_library:
            modes = ("io", "io", "kill")
            if structural:
                modes += ("retire_kill",)
            modes += ("playlist_eio", "playlist_enospc", "playlist_kill")
            for mode in modes:
                child = launch(mode)
                try:
                    if mode in ("kill", "retire_kill", "playlist_kill"):
                        assert child.wait(timeout=15) == -signal.SIGKILL
                    else:
                        wait(child, 0)
                        assert not grid("mpegts/network")[0]["enabled"]
                    assert journal.is_file()
                    expected = target if mode == "playlist_kill" else original
                    assert source.read_text() == expected
                    print(mode, "journal_retained", flush=True)
                finally:
                    stop(child)

        child = launch()
        try:
            rows = {row["iptv_sname"]: row for row in wait(child, expected_count)}
            assert not journal.exists()
            assert source.read_text() == target
            assert grid("mpegts/network")[0]["enabled"]
            for position, (old_name, new_name, cuid) in enumerate((
                ("Alpha", "Alpha renamed", "12"), ("Beta", "Beta", "13"), ("Gamma", "Gamma", "11"),
            ), 21):
                row = rows[new_name]
                assert row["uuid"] == first[old_name]["uuid"]
                assert row["iptv_cuid"] == cuid
                assert row["iptv_url"].endswith(".m3u8")
                assert row["iptv_icon"].endswith("/updated.png")
                assert float(row["channel_number"]) == position, row["channel_number"]
            assert rows["Gamma"]["iptv_epgid"] == "EPG3"
            now_services = grid("mpegts/service")
            preserved = {first[name]["uuid"] for name in ("Alpha", "Beta", "Gamma")}
            assert {(r["uuid"], r["multiplex_uuid"]) for r in now_services
                    if r["multiplex_uuid"] in preserved} == {
                (r["uuid"], r["multiplex_uuid"]) for r in services if r["multiplex_uuid"] in preserved}
            if structural:
                assert "Delta" not in rows and rows["Epsilon"]["iptv_cuid"] == "15"
                assert all(row["uuid"] != first["Delta"]["uuid"] for row in rows.values())
                assert sum(r["multiplex_uuid"] == rows["Epsilon"]["uuid"] for r in now_services) == 1
                attested = None
            assert {row["uuid"]: set(row["services"]) for row in grid("channel")} == channels
            assert stage(plan()["revision"])["status"] == "unchanged"
            assert not journal.exists()
            htsp_after = dict(htsp_before)
            htsp_after["Alpha renamed"] = htsp_after.pop("Alpha")
            assert htsp_channels() == htsp_after
            if structural:
                attested = {"add": ["14"], "remove": [rows["Epsilon"]["uuid"]]}
            reversed_stage = stage(plan(original)["revision"], original)
            assert reversed_stage.get("status") == "restart_required", reversed_stage
            print("restart_recovered_uuid_references_and_htsp", flush=True)
        finally:
            stop(child)

        child = launch()
        try:
            rows = {row["iptv_sname"]: row for row in wait(child, expected_count)}
            assert not journal.exists()
            assert source.read_text() == original
            assert grid("mpegts/network")[0]["enabled"]
            for name in ("Alpha", "Beta", "Gamma"):
                for key in ("uuid", "iptv_cuid", "iptv_url", "iptv_icon", "channel_number"):
                    assert rows[name][key] == first[name][key]
            if structural:
                assert "Epsilon" not in rows and rows["Delta"]["iptv_cuid"] == "14"
                assert rows["Delta"]["uuid"] != first["Delta"]["uuid"]
            assert htsp_channels() == htsp_before
            print("reverse_recovered_original_identity", flush=True)
        finally:
            stop(child)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--fault-library", type=Path)
    parser.add_argument("--structural", action="store_true")
    options = parser.parse_args()
    run(options.binary.resolve(), options.fault_library, options.structural)
