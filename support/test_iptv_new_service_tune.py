#!/usr/bin/env python3
"""Tune a cold automatic IPTV service created by playlist transition or import."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import subprocess
import tempfile
import threading
import time

from test_iptv_bouquet_recovery import api, playlist, snapshot, verify_metadata
from test_iptv_cuid_preview import NETWORK
from test_iptv_cuid_recovery import htsp_channels


def run(binary, segments, legacy=False, ordinary=False):
    requests = []

    class Provider(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            requests.append(self.path)
            if self.path.endswith(".m3u8"):
                body = ("#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:2\n"
                        "#EXT-X-MEDIA-SEQUENCE:0\n" +
                        "".join(f"#EXTINF:2,\n/segment-{i}.ts\n" for i in range(len(segments))) +
                        "#EXT-X-ENDLIST\n").encode()
                kind = "application/vnd.apple.mpegurl"
            else:
                time.sleep(.4)
                body = segments[int(self.path.removeprefix("/segment-").removesuffix(".ts"))]
                kind = "video/mp2t"
            self.send_response(200)
            self.send_header("Content-Type", kind)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            try:
                self.wfile.write(body)
            except (BrokenPipeError, ConnectionResetError):
                pass

    with tempfile.TemporaryDirectory() as work, ThreadingHTTPServer(("127.0.0.1",29999), Provider) as provider:
        threading.Thread(target=provider.serve_forever, daemon=True).start()
        root = Path(work)
        network = root / "input/iptv/networks" / NETWORK
        network.mkdir(parents=True)
        source = root / "playlist.m3u"
        source.write_text(playlist([(11, "Keep", 7)], "ts"))
        (network / "config").write_text(json.dumps({
            "class": "iptv_auto_network", "networkname": "Cold tune fixture",
            "url": source.as_uri(), "enabled": True, "skipinitscan": True,
            "idlescan": False, "scan_create": False, "max_streams": 1,
            "service_sid": 1, "bouquet": True,
        }))
        bouquet = root / "bouquet" / ("cd" * 16)
        bouquet.parent.mkdir()
        bouquet.write_text(json.dumps(dict(name="Cold tune fixture",
            source=f"iptv-network://{NETWORK}", enabled=True, maptoch=True, services={})))
        process = None

        def start(count):
            child = subprocess.Popen([binary, "-c", work, "-C", "--noacl", "--nosatipcli",
                "--http_port", "29981", "--htsp_port", "29982", "--bindaddr", "127.0.0.1"],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                for _ in range(100):
                    assert child.poll() is None
                    try:
                        rows = snapshot()
                        if len(rows) == count:
                            return child
                    except (OSError, KeyError):
                        pass
                    time.sleep(.1)
                raise AssertionError("Profile did not load")
            except BaseException:
                stop(child)
                raise

        def stop(child):
            if child is not None and child.poll() is None:
                child.terminate()
                child.wait(timeout=15)

        try:
            process = start(1)
            target = playlist([(11, "Keep", 7), (13, "Add", 23)], "m3u8")
            if ordinary:
                source.write_text(target)
                api("mpegts/network/refetch", uuid=NETWORK)
                for _ in range(100):
                    try:
                        if len(snapshot()) == 2:
                            break
                    except KeyError:
                        pass
                    time.sleep(.1)
                else:
                    raise AssertionError("M3U import did not add the new channel")
            else:
                request = dict(uuid=NETWORK, playlist=target, transport_origin="http://127.0.0.1:29999")
                preview = api("mpegts/network/preview_playlist", **request)
                assert (preview["matched"], preview["unmatched_new"]) == (1, 1)
                result = api("mpegts/network/stage_playlist", **request, revision=preview["revision"],
                             identity_changes=json.dumps(dict(add=["13"], add_channels=["13"],
                                                                remove=[], retire_channels=[])))
                assert result.get("status") == "restart_required", result.get("reason")
                stop(process)
                process = start(2)
            mux, service, channel = snapshot()["13"]
            if ordinary:
                assert service in channel["services"] and channel["uuid"] in htsp_channels(by_uuid=True)
            else:
                verify_metadata(bouquet, snapshot(), {"11": 7, "13": 23},
                                {"11": {"Lineup"}, "13": {"Lineup"}})
            if legacy:
                stop(process)
                # Reproduce the record emitted by the older transition writer.
                mux_file = network / "muxes" / mux
                mux_file.write_text(json.dumps(dict(config=dict(
                    iptv_cuid="13", iptv_url="http://127.0.0.1:29999/13.m3u8",
                    iptv_url_cmpid="http://127.0.0.1:29999/13.m3u8",
                    iptv_sname="Add", channel_number="23", iptv_tags="Lineup",
                    services={service: dict(sid=1, dvb_servicetype=1)},
                ))))
                process = start(2)
                assert snapshot()["13"][:2] == (mux, service)
                assert snapshot()["13"][2]["uuid"] == channel["uuid"]
            assert not requests
            assert not any(row["scan_state"] for row in api("mpegts/mux/grid")["entries"])
            htsp_channels(playback=("Add", lambda: None))
            assert requests[0] == "/13.m3u8"
            assert snapshot()["13"][2]["uuid"] == channel["uuid"]
            print("PASS first HLS tune, no scan, unchanged identities", "legacy" if legacy else "ordinary M3U" if ordinary else "transition")
        finally:
            stop(process)
            provider.shutdown()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("segments", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--legacy", action="store_true")
    mode.add_argument("--ordinary", action="store_true")
    args = parser.parse_args()
    run(str(args.binary.resolve()), [f.read_bytes() for f in sorted(args.segments.glob("segment-*.ts"))], args.legacy, args.ordinary)
