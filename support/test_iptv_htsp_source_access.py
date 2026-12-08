#!/usr/bin/env python3
"""Exercise HTSP and HTTP pass against a clear HLS feed and rejected requests."""
import argparse
import json
from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from urllib.error import HTTPError
from urllib.parse import urlencode, urlsplit
from urllib.request import urlopen

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib/py"))
from tvh import htsmsg


def check(binary, media, expected_error):
    key = bytes(range(16))
    iv = bytes(reversed(range(16)))
    encrypted = subprocess.check_output(
        ["openssl", "enc", "-aes-128-cbc", "-K", key.hex(), "-iv", iv.hex()], input=media)
    statuses = {"401": 401, "403": 403, "late": 403}
    long_modes = tuple(f"long{n}" for n in (512, 1024, 2048, 4096))

    class Provider(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *_):
            pass

        def do_GET(self):
            uri = urlsplit(self.path)
            mode, resource = uri.path.strip("/").split("/")
            long = mode in long_modes
            signature = "a" * (int(mode[4:]) + 1) if long else ""
            signed = "?sig=" + signature if long else ""
            if long and resource == "index.m3u8":
                self.send_response(302)
                self.send_header("Location", f"/{mode}/master.m3u8{signed}")
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            if long and uri.query != "sig=" + signature:
                self.send_error(403)
                return
            if mode == "warm":
                self.send_response(200)
                self.send_header("Content-Type", "video/mp2t")
                self.send_header("Connection", "close")
                self.end_headers()
                try:
                    while True:
                        for pos in range(0, len(media), 188 * 7):
                            self.wfile.write(media[pos:pos + 188 * 7])
                            time.sleep(0.002)
                except (BrokenPipeError, ConnectionResetError):
                    return
            if resource in ("index.m3u8", "master.m3u8"):
                if mode in ("401", "403"):
                    self.send_error(statuses[mode])
                    return
                body = f"#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=500000\nmedia.m3u8{signed}\n".encode()
            elif resource == "media.m3u8":
                body = ("#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:2\n"
                        "#EXT-X-MEDIA-SEQUENCE:0\n")
                if mode == "aes" or long:
                    body += f'#EXT-X-KEY:METHOD=AES-128,URI="key{signed}",IV=0x{iv.hex()}\n'
                for segment in ("0.ts", "1.ts"):
                    ref = f"/{mode}/{segment}{signed}" if long else segment
                    body += f"#EXTINF:2,\n{ref}\n"
                body = (body + "#EXT-X-ENDLIST\n").encode()
            elif resource == "key":
                body = key
            elif mode == "late" and resource == "1.ts":
                time.sleep(2)
                self.send_error(403)
                return
            else:
                time.sleep(0.35)
                body = encrypted if mode == "aes" or long else media
            self.send_response(200)
            self.send_header("Content-Type", "application/vnd.apple.mpegurl"
                             if resource.endswith(".m3u8") else "application/octet-stream")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            try:
                self.wfile.write(body)
            except BrokenPipeError:
                pass

    def available_port():
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            return sock.getsockname()[1]

    web, htsp = available_port(), available_port()
    base = f"http://127.0.0.1:{web}/"

    def api(path, **fields):
        with urlopen(base + "api/" + path, urlencode(fields or {"limit": 16}).encode(), timeout=5) as r:
            return json.load(r)

    def recv(stream):
        size, = struct.unpack(">I", stream.read(4))
        return htsmsg.deserialize0(stream.read(size))

    def subscribe(channel, mode):
        events, packets = [], 0
        with socket.create_connection(("127.0.0.1", htsp), timeout=12) as sock, sock.makefile("rb") as stream:
            def send(**fields):
                sock.sendall(htsmsg.serialize(fields))

            send(method="hello", htspversion=42, clientname="IPTV access fixture", seq=1)
            assert recv(stream).get("htspversion")
            send(method="subscribe", channelId=channel, subscriptionId=1, profile="htsp", seq=2)
            deadline = time.monotonic() + 14
            while time.monotonic() < deadline:
                event = recv(stream)
                method = event.get("method")
                if event.get("seq") == 2:
                    assert not event.get("error") and not event.get("noaccess"), event
                if method in ("subscriptionStart", "subscriptionStatus", "subscriptionStop"):
                    events.append((method, event.get("subscriptionError")))
                if method == "muxpkt":
                    assert event.get("payload")
                    packets += 1
                if (mode in ("good", "aes", *long_modes) and packets >= 20) or event.get("subscriptionError"):
                    break
            send(method="unsubscribe", subscriptionId=1, seq=3)
            while recv(stream).get("seq") != 3:
                pass
        return events, packets

    def http(uuid):
        try:
            with urlopen(base + "stream/channel/" + uuid + "?profile=pass", timeout=12) as r:
                return r.read(188 * 200)
        except (HTTPError, OSError):
            return b""

    with ThreadingHTTPServer(("127.0.0.1", 0), Provider) as provider, tempfile.TemporaryDirectory() as work:
        thread = threading.Thread(target=provider.serve_forever, daemon=True)
        thread.start()
        root = Path(work)
        network = root / "input/iptv/networks" / ("a" * 32) / "config"
        network.parent.mkdir(parents=True)
        playlist = root / "playlist.m3u"
        endpoint = f"http://127.0.0.1:{provider.server_port}"
        playlist.write_text(f'#EXTM3U\n#EXTINF:-1 CUID="1",Fixture\n{endpoint}/warm/input.ts\n')
        network.write_text(json.dumps(dict(**{"class": "iptv_auto_network"},
                            networkname="HLS access fixture", url=playlist.as_uri(), enabled=True,
                            skipinitscan=False, idlescan=False, scan_create=True, service_sid=1)))
        child = subprocess.Popen([binary, "-c", work, "-C", "--noacl", "--nosatipcli",
                                  "--http_port", str(web), "--htsp_port", str(htsp),
                                  "--bindaddr", "127.0.0.1"], stdout=subprocess.DEVNULL,
                                 stderr=subprocess.DEVNULL)
        try:
            for _ in range(250):
                assert child.poll() is None
                try:
                    services = api("mpegts/service/grid")["entries"]
                    if services and api("mpegts/mux/grid")["entries"][0]["scan_result"] == 1:
                        break
                except OSError:
                    pass
                time.sleep(0.1)
            else:
                raise RuntimeError("IPTV service not created")
            service, = services
            uuid = api("channel/create", conf=json.dumps({"services": [service["uuid"]]}))["uuid"]
            channel = htsmsg.uuid2int(uuid)
            for mode in ("401", "403", "good", "aes", "late", *long_modes):
                api("idnode/save", node=json.dumps(dict(uuid=service["multiplex_uuid"],
                    iptv_url=f"{endpoint}/{mode}/index.m3u8", use_libav=-1)))
                with ThreadPoolExecutor() as pool:
                    capture = pool.submit(http, uuid)
                    events, packets = subscribe(channel, mode)
                    data = capture.result()
                print(f"{mode}: {events}, {packets} HTSP packets, {len(data)} TS bytes", flush=True)
                if mode in ("good", "aes", "late", *long_modes):
                    assert ("subscriptionStart", None) in events and packets and data
                    assert all(data[i] == 0x47 and not data[i+3] & 0xC0 for i in range(0, len(data), 188))
                else:
                    assert not packets and not data and not any(e[0] == "subscriptionStart" for e in events)
                if mode not in ("good", "aes", *long_modes):
                    method = "subscriptionStop" if mode == "late" else "subscriptionStatus"
                    assert (method, expected_error) in events, events
                for _ in range(60):
                    if not api("status/subscriptions")["entries"]:
                        break
                    time.sleep(0.1)
                else:
                    raise AssertionError("subscription leaked")
        finally:
            child.terminate()
            child.wait(timeout=15)
            provider.shutdown()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("ts_fixture", type=Path, help="Clear two-second MPEG-TS with audio, video and service ID 1")
    parser.add_argument("--expected-error", default="userAccess")
    args = parser.parse_args()
    check(args.binary, args.ts_fixture.read_bytes(), args.expected_error)
