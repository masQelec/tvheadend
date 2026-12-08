#!/usr/bin/env python3
"""Stage a synthetic IPTV identity transition and inspect the restarted server."""

import argparse
from contextlib import contextmanager
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import signal
import socket
import struct
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import subprocess
import tempfile
import time
from urllib.error import HTTPError
from urllib.parse import urlencode
from urllib.request import urlopen

from test_iptv_cuid_preview import NETWORK, playlist


def htsp_channels(playback=None, *, by_uuid=False, metadata=False):
    def encode(fields):
        output = b""
        for name, value in fields.items():
            name = name.encode()
            kind = 2 if isinstance(value, int) else 3
            data = value.to_bytes(4, "little") if kind == 2 else value.encode()
            output += struct.pack(">BBI", kind, len(name), len(data)) + name + data
        return struct.pack(">I", len(output)) + output

    def decode(message, is_list=False):
        values = [] if is_list else {}
        offset = 0
        while offset < len(message):
            kind, name_len, size = struct.unpack_from(">BBI", message, offset)
            offset += 6
            name = message[offset:offset + name_len].decode()
            offset += name_len
            value = message[offset:offset + size]
            offset += size
            if kind == 2:
                value = int.from_bytes(value, "little")
            elif kind == 3:
                value = value.decode()
            elif kind in (1, 5):
                value = decode(value, is_list=kind == 5)
            else:
                continue
            if is_list:
                values.append(value)
            else:
                values[name] = value
        return values

    channels = {}
    groups = {}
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
                if playback:
                    name, verify = playback
                    conn.sendall(encode({"method": "subscribe", "subscriptionId": 1,
                                         "channelId": channels[name], "weight": 100, "seq": 3}))
                    for _ in range(500):
                        size, = struct.unpack(">I", stream.read(4))
                        status = decode(stream.read(size))
                        assert not status.get("error") and not status.get("subscriptionError"), status
                        if status.get("method") == "muxpkt":
                            verify()
                            break
                    else:
                        raise AssertionError("no synthetic HTSP media")
                return (channels, groups) if metadata else channels
            if event.get("method") == "channelAdd":
                key = event["channelIdStr" if by_uuid else "channelName"]
                if by_uuid:
                    assert key not in channels
                channels[key] = event if metadata else event["channelId"]
            if metadata and event.get("method") in ("tagAdd", "tagUpdate"):
                groups.setdefault(event["tagId"], {}).update(event)


@contextmanager
def controlled_provider(media):
    payload = media.read_bytes()

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            self.send_response(200)
            self.send_header("Content-Type", "video/mp2t")
            self.end_headers()
            try:
                while True:
                    for offset in range(0, len(payload), 188 * 7):
                        self.wfile.write(payload[offset:offset + 188 * 7])
                        time.sleep(0.002)
            except (BrokenPipeError, ConnectionResetError):
                return

    with ThreadingHTTPServer(("127.0.0.1", 29999), Handler) as server:
        worker = threading.Thread(target=server.serve_forever)
        worker.start()
        try:
            yield
        finally:
            server.shutdown()
            worker.join()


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


def run(binary, fault_library, structural, pvr_channels=False, activity_media=None):
    with tempfile.TemporaryDirectory() as work:
        root = Path(work)
        source = root / "playlist.m3u"
        config = root / "config"
        network = config / "input/iptv/networks" / NETWORK / "config"
        journal = network.parent / ".playlist-transition"
        alloc_flag = root / "allocate-once"
        historical = None
        original = add_metadata(playlist([(11, "Alpha", "EPG1", "account/1.ts"),
                             (12, "Beta", "EPG2", "account/2.ts"),
                             (13, "Gamma", "", "account/3.ts")]))
        target = add_metadata(playlist([(12, "Alpha renamed", "EPG1", "account/1.m3u8"),
                           (13, "Beta", "EPG2", "account/2.m3u8"),
                           (11, "Gamma", "EPG3", "account/3.m3u8")]), update=True)
        if structural:
            original += playlist([(14, "Delta", "EPG4", "account/4.ts")]).split("\n", 1)[1]
            target += playlist([(15, "Epsilon", "EPG5", "account/5.m3u8")]).split("\n", 1)[1]
        if pvr_channels:
            target = target.replace('tvg-chno="21"', 'tvg-chno="21" group-title="Shared|Managed"', 1)
            target = target.replace('tvg-id="EPG5"', 'tvg-id="EPG5" group-title="Managed|Added"', 1)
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
            return api(resource + "/grid", {"limit": 16, "hidemode": "none", "all": 1})["entries"]

        def launch(mode=None):
            env = os.environ.copy()
            if mode:
                env.update(LD_PRELOAD=str(fault_library), IPTV_REPLAY_FAULT=mode,
                           IPTV_ALLOC_FLAG=str(alloc_flag))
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
            retired_channel = None
            for service in services:
                retired = structural and service["multiplex_uuid"] == first["Delta"]["uuid"]
                if retired and not pvr_channels:
                    continue
                settings = {"services": [service["uuid"]]}
                if service["multiplex_uuid"] != first["Alpha"]["uuid"] and not retired:
                    settings["name"] = service["uuid"]
                channel = api("channel/create", {"conf": json.dumps(settings)})
                if retired:
                    retired_channel = channel["uuid"]
                else:
                    channels[channel["uuid"]] = {service["uuid"]}
            manual = None
            if pvr_channels:
                manual = api("channeltag/create", {"conf": json.dumps({"name": "Shared", "enabled": True})})["uuid"]
                for channel in channels:
                    api("idnode/save", {"node": json.dumps({"uuid": channel, "tags": [manual]})})
            htsp_before = htsp_channels()
            assert len(htsp_before) == (4 if pvr_channels else 3) and "Alpha" in htsp_before, htsp_before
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
                if pvr_channels:
                    assert stage(plan()["revision"])["reason"] == "removal_has_references"
                    attested.update(add_channels=["15"], retire_channels=[retired_channel])
            if activity_media:
                other_playlist = root / "other.m3u"
                other_playlist.write_text(playlist([(900, "Other network", "", "untouched/1.ts")]))
                other = api("mpegts/network/create", {"class": "iptv_auto_network", "conf": json.dumps({
                    "networkname": "Other network", "url": other_playlist.as_uri(),
                    "enabled": True, "skipinitscan": True, "idlescan": False,
                    "scan_create": False, "service_sid": 1, "bouquet": False,
                })})["uuid"]
                other_mux = next(r["uuid"] for r in wait(child, expected_count + 1)
                                 if r["network_uuid"] == other)
                other_service = next(r["uuid"] for r in grid("mpegts/service")
                                     if r["multiplex_uuid"] == other_mux)
                other_channel = api("channel/create", {"conf": json.dumps({
                    "name": "Other network", "services": [other_service],
                })})["uuid"]

                def verify_other():
                    response = stage(plan()["revision"])
                    assert response["reason"] == "restart_has_active_subscriptions", response
                    assert not journal.exists()
                    print("other_network_htsp_deferred", flush=True)

                with controlled_provider(activity_media):
                    htsp_channels(("Other network", verify_other))
                api("idnode/delete", {"uuid": other_channel})
                api("idnode/delete", {"uuid": other})
                wait(child, expected_count)

                recordings = root / "recordings"
                recordings.mkdir()
                profile = grid("dvr/config")[0]["uuid"]
                api("idnode/save", {"node": json.dumps({
                    "uuid": profile, "storage": str(recordings),
                })})

                def verify_active():
                    nonlocal historical
                    assert stage(plan()["revision"])["reason"] == "network_has_active_or_pending_dvr"
                    starts = int(time.time()) + 2
                    historical = api("dvr/entry/create", {"conf": json.dumps({
                        "enabled": True, "channel": retired_channel, "config_name": profile,
                        "start": starts, "stop": starts + 90,
                        "start_extra": 0, "stop_extra": 0, "title": {"eng": "Synthetic history"},
                        "disp_title": "Synthetic history",
                    })})["uuid"]
                    for _ in range(60):
                        media_files = list(recordings.rglob("*.ts"))
                        if any(path.stat().st_size for path in media_files):
                            break
                        time.sleep(0.2)
                    else:
                        raise AssertionError("DVR did not record synthetic media")
                    assert stage(plan()["revision"])["reason"] == "network_has_active_or_pending_dvr"
                    print("active_htsp_and_dvr_deferred", flush=True)

                with controlled_provider(activity_media):
                    htsp_channels(("Delta", verify_active))
                    assert stage(plan()["revision"])["reason"] == "network_has_active_or_pending_dvr"
                    api("dvr/entry/stop", {"uuid": historical})
                    for _ in range(100):
                        if not api("status/subscriptions")["entries"]:
                            break
                        time.sleep(0.1)
                    else:
                        raise AssertionError("subscriptions did not finish")
                recording_file = next(recordings.rglob("*.ts"))
                recorded = recording_file.read_bytes()
                assert recorded
                print("active_services_finished", flush=True)
            start = int(time.time()) + 3600
            timer = api("dvr/entry/create", {"conf": json.dumps({
                "enabled": True, "channel": next(iter(channels)), "start": start, "stop": start + 300,
                "title": {"eng": "Transition timer"}, "disp_title": "Transition timer",
            })})["uuid"]
            assert stage(plan()["revision"])["reason"] == "network_has_active_or_pending_dvr"
            api("dvr/entry/cancel", {"uuid": timer})
            if fault_library:
                revision = plan()["revision"]
                alloc_flag.touch()
                try:
                    stage(revision)
                except HTTPError as error:
                    assert 400 <= error.code < 600
                else:
                    raise AssertionError("allocation fault did not reject staging")
                assert not alloc_flag.exists() and not journal.exists()
                assert source.read_text() == original
                print("allocation_failure_no_decision", flush=True)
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
            if pvr_channels:
                modes += ("tag_eio", "channel_eio", "channel_enospc", "channel_kill", "channel_eio")
            for mode in modes:
                child = launch(mode)
                try:
                    if mode in ("kill", "retire_kill", "playlist_kill", "channel_kill"):
                        assert child.wait(timeout=15) == -signal.SIGKILL
                    else:
                        wait(child, 0)
                        assert not grid("mpegts/network")[0]["enabled"]
                        if mode.startswith("channel_"):
                            assert "Epsilon" not in htsp_channels()
                    assert journal.is_file()
                    expected = target if mode.startswith(("tag_", "channel_")) or mode == "playlist_kill" else original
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
            all_channels = {row["uuid"]: row for row in grid("channel")}
            if pvr_channels:
                preserved_channels = {uid: set(all_channels[uid]["services"]) for uid in channels}
                assert preserved_channels == channels
                assert not all_channels[retired_channel]["enabled"]
                assert all_channels[retired_channel]["services"] == []
                new_service = next(r["uuid"] for r in now_services
                                   if r["multiplex_uuid"] == rows["Epsilon"]["uuid"])
                new_channel, = [r for r in all_channels.values() if new_service in r["services"]]
                assert new_channel["enabled"] and new_channel["uuid"] != retired_channel
                labels = {row["name"]: row["uuid"] for row in grid("channeltag")}
                assert labels["Shared"] == manual
                assert len(labels) == 3, labels
                assert set(new_channel["tags"]) == {labels["Managed"], labels["Added"]}
                alpha_service = next(r["uuid"] for r in now_services
                                     if r["multiplex_uuid"] == rows["Alpha renamed"]["uuid"])
                alpha_channel, = [r for r in all_channels.values() if alpha_service in r["services"]]
                assert set(alpha_channel["tags"]) == {manual, labels["Managed"]}
                assert all(set(all_channels[uid]["tags"]) == {manual}
                           for uid in channels if uid != alpha_channel["uuid"])
                print("managed_and_manual_groups_recovered", flush=True)
            else:
                assert {uid: set(row["services"]) for uid, row in all_channels.items()} == channels
            if historical:
                assert any(row["uuid"] == historical for row in grid("dvr/entry"))
                assert recording_file.read_bytes() == recorded
                with urlopen(f"http://127.0.0.1:29981/dvrfile/{historical}", timeout=5) as response:
                    assert response.read(len(recorded) + 1) == recorded
                print("historical_recording_preserved", flush=True)
            assert stage(plan()["revision"])["status"] == "unchanged"
            assert not journal.exists()
            htsp_after = dict(htsp_before)
            htsp_after["Alpha renamed"] = htsp_after.pop("Alpha")
            actual_htsp = htsp_channels()
            if pvr_channels:
                htsp_after.pop("Delta")
                assert actual_htsp.pop("Epsilon") not in htsp_before.values()
            assert actual_htsp == htsp_after
            if structural:
                attested = {"add": ["14"], "remove": [rows["Epsilon"]["uuid"]]}
                if pvr_channels:
                    attested.update(add_channels=["14"], retire_channels=[new_channel["uuid"]])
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
            if pvr_channels:
                reverse_channels = {row["uuid"]: row for row in grid("channel")}
                assert all(set(reverse_channels[uid]["tags"]) == {manual} for uid in channels)
                assert not reverse_channels[new_channel["uuid"]]["enabled"]
                assert not reverse_channels[new_channel["uuid"]]["tags"]
                print("inverse_kept_manual_groups", flush=True)
            actual_htsp = htsp_channels()
            if pvr_channels:
                assert actual_htsp.pop("Delta") != htsp_before["Delta"]
                htsp_before.pop("Delta")
            assert actual_htsp == htsp_before
            print("reverse_recovered_original_identity", flush=True)
        finally:
            stop(child)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--fault-library", type=Path)
    parser.add_argument("--structural", action="store_true")
    parser.add_argument("--pvr-channels", action="store_true")
    parser.add_argument("--activity-media", type=Path)
    options = parser.parse_args()
    run(options.binary.resolve(), options.fault_library,
        options.structural or options.pvr_channels, options.pvr_channels, options.activity_media)
