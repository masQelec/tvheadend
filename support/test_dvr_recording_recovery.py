#!/usr/bin/env python3
"""Exercise active HTSP reads and restarted DVR playback with a local TS fixture."""

import argparse
from contextlib import contextmanager
import json
from pathlib import Path
import signal
import socket
import struct
import subprocess
import tempfile
import time
from urllib.request import Request, urlopen

from test_iptv_bouquet_recovery import api, playlist
from test_iptv_cuid_preview import NETWORK
from test_iptv_cuid_recovery import controlled_provider, htsp_channels


@contextmanager
def htsp():
    with socket.create_connection(("127.0.0.1", 29982), timeout=3) as sock:
        with sock.makefile("rb") as stream:
            seq = 0

            def call(method, **arguments):
                nonlocal seq
                seq += 1
                packet = bytearray()
                for key, value in dict(method=method, seq=seq, **arguments).items():
                    name = key.encode()
                    if isinstance(value, int):
                        kind, data = 2, value.to_bytes(8, "little")
                    else:
                        kind, data = 3, value.encode()
                    packet += struct.pack(">BBI", kind, len(name), len(data)) + name + data
                sock.sendall(struct.pack(">I", len(packet)) + packet)
                size, = struct.unpack(">I", stream.read(4))
                message = stream.read(size)
                result = {}
                pos = 0
                while pos < size:
                    kind, name_len, length = struct.unpack_from(">BBI", message, pos)
                    pos += 6
                    name = message[pos:pos + name_len].decode()
                    pos += name_len
                    value = message[pos:pos + length]
                    pos += length
                    if kind == 2:
                        value = int.from_bytes(value, "little")
                    elif kind == 3:
                        value = value.decode()
                    result[name] = value
                assert result["seq"] == seq and not result.get("error"), result
                return result

            call("hello", htspversion=35, clientname="DVR recovery regression")
            yield call


def wait_for(predicate, seconds=10):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        try:
            result = predicate()
            if result:
                return result
        except (OSError, KeyError, ValueError):
            pass
        time.sleep(.1)
    raise AssertionError("timed out waiting for DVR state")


def read_http(uuid, interval=None):
    headers = {"Range": f"bytes={interval[0]}-{interval[1]}"} if interval else {}
    request = Request(f"http://127.0.0.1:29981/dvrfile/{uuid}", headers=headers)
    with urlopen(request, timeout=5) as response:
        assert response.status == (206 if interval else 200)
        return response.read()


def run(binary, media):
    with tempfile.TemporaryDirectory() as work, controlled_provider(media):
        root = Path(work)
        network = root / "input/iptv/networks" / NETWORK
        network.mkdir(parents=True)
        source = root / "playlist.m3u"
        source.write_text(playlist([(11, "Recovery fixture", 7)], "ts"))
        (network / "config").write_text(json.dumps({
            "class": "iptv_auto_network", "networkname": "Recovery fixture",
            "url": source.as_uri(), "enabled": True, "skipinitscan": True,
            "idlescan": False, "scan_create": False, "service_sid": 1,
            "bouquet": True,
        }))
        bouquet = root / "bouquet" / ("cd" * 16)
        bouquet.parent.mkdir()
        bouquet.write_text(json.dumps(dict(name="Recovery fixture",
            source=f"iptv-network://{NETWORK}", enabled=True, maptoch=True, services={})))
        recordings = root / "recordings"
        recordings.mkdir()
        profile = root / "dvr/config" / ("ef" * 16)
        profile.parent.mkdir(parents=True)
        profile.write_text(json.dumps({"name": "Recovery", "storage": str(recordings),
                                       "profile": "pass", "warm-time": 0}))

        def launch():
            return subprocess.Popen([binary, "-c", work, "-C", "--noacl", "--nosatipcli",
                "--http_port", "29981", "--htsp_port", "29982", "--bindaddr", "127.0.0.1"],
                stdout=subprocess.DEVNULL, stderr=None)

        def stop(child):
            if child.poll() is None:
                child.terminate()
                child.wait(timeout=12)

        try:
            child = launch()
            channel = wait_for(lambda: api("channel/grid", limit=10)["entries"])[0]["uuid"]
            htsp_channels(playback=("Recovery fixture", lambda: None))
            pass_uuid = next(row["key"] for row in api("profile/list", all=1)["entries"]
                             if row["val"] == "pass")
            modified = profile.stat().st_mtime_ns
            api("idnode/save", node=json.dumps({
                "uuid": profile.name, "name": "Recovery regression", "storage": str(recordings), "profile": pass_uuid,
                "pre-extra-time": 0, "post-extra-time": 0, "warm-time": 0,
            }))
            wait_for(lambda: profile.stat().st_mtime_ns != modified)
            now = int(time.time())
            uuid = api("dvr/entry/create", conf=json.dumps({
                "title": {"eng": "DVR recovery"}, "channel": channel,
                "config_name": profile.name, "start": now + 2, "stop": now + 20,
                "start_extra": 0, "stop_extra": 0,
            }))["uuid"]
            saved = root / "dvr/log" / uuid
            first = wait_for(lambda: next((p for p in recordings.glob("*.ts")
                                           if p.stat().st_size >= 188 * 128), None))
            assert json.loads(saved.read_text())["files"][0]["g3bd_file_open"] == 1
            child.kill()
            assert child.wait(timeout=5) == -signal.SIGKILL
            assert first.stat().st_size % 188 == 0
            before = first.read_bytes()
            # Preserve a torn packet physically while hiding it from the TS view.
            torn = bytes((0x47, 0, 1))
            with first.open("ab") as stream:
                stream.write(torn)

            child = launch()
            second = wait_for(lambda: next((p for p in recordings.glob("*.ts")
                                            if p != first and p.stat().st_size >= 188 * 128), None))
            boundary = len(before)
            cross = before[-188:] + second.read_bytes()[:188]
            numeric = int.from_bytes(bytes.fromhex(uuid)[:4], "little") & 0x7fffffff
            with htsp() as call:
                handle = call("fileOpen", file=f"dvr/{numeric}")
                assert handle["size"] >= boundary + 188
                id = handle["id"]
                call("fileSeek", id=id, offset=boundary - 188)
                assert call("fileRead", id=id, size=376)["data"] == cross
                # The writer may have passed the last advertised size before
                # a read crosses it. Return the bytes that now exist.
                advertised = call("fileStat", id=id)["size"]
                wait_for(lambda: len(before) + second.stat().st_size >= advertised + 188)
                data = call("fileRead", id=id, offset=advertised - 188, size=376)["data"]
                assert len(data) == 376, ("stale growing size", len(data))
                # EOF while active is temporary. Keep the handle and cursor
                # open until the writer reaches the same byte position.
                future = len(before) + second.stat().st_size + 188 * 4096
                call("fileSeek", id=id, offset=future)
                assert call("fileRead", id=id, size=188)["data"] == b""
                wait_for(lambda: len(before) + second.stat().st_size >= future + 188)
                assert len(call("fileRead", id=id, size=188)["data"]) == 188
                size = second.stat().st_size
                call("fileClose", id=id, playcount=0)
                wait_for(lambda: second.stat().st_size > size)

                def recording_descriptors():
                    count = 0
                    for fd in Path(f"/proc/{child.pid}/fd").iterdir():
                        try:
                            if fd.readlink() in (first, second):
                                count += 1
                        except FileNotFoundError:
                            pass
                    return count

                assert recording_descriptors() == 1
                for _ in range(5):
                    handle = call("fileOpen", file=f"dvr/{numeric}")
                    assert call("fileRead", id=handle["id"], size=188)["data"] == before[:188]
                    call("fileClose", id=handle["id"], playcount=0)
                    assert recording_descriptors() == 1
            assert read_http(uuid, (boundary - 188, boundary + 187)) == cross

            wait_for(lambda: int(time.time()) > now + 21, seconds=24)
            stop(child)
            child = launch()
            wait_for(lambda: api("serverinfo"))
            body = read_http(uuid)
            assert first.read_bytes() == before + torn
            assert body == before + second.read_bytes()
            assert json.loads(saved.read_text())["files"][0]["segment_interrupted"] == 1
            with htsp() as call:
                handle = call("fileOpen", file=f"dvr/{numeric}")
                assert handle["size"] == len(body)
                id = handle["id"]
                data = call("fileRead", id=id, size=376, offset=boundary - 188)["data"]
                assert data == cross
                assert not call("fileRead", id=id, size=188, offset=len(body))["data"]
                call("fileClose", id=id, playcount=0)
            print("PASS DVR: SIGKILL, two segments, active STOP and seek, HTTP/HTSP after restart")
        finally:
            stop(child)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("media", type=Path, help="Local MPEG-TS with playable video and audio")
    args = parser.parse_args()
    run(str(args.binary.resolve()), args.media)
