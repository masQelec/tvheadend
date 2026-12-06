#!/usr/bin/env python3
"""Synthetic HTTP provider for credential privacy tests. Use ONLY on an isolated test network.

Creates a private manifest and records provider-side request evidence without
printing credentials. No requests to external hosts are made. This is the
provider half of the integration test, not the Tvheadend scenario driver.
"""
import argparse
import base64
import binascii
import hmac
import json
import os
import secrets
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import unquote, urlsplit

from credential_log_audit import REQUIRED

EVIDENCE = {
    "iptv_invalid_url": ["unsupported input scheme"],
    "hls_uri": ["HLS: playlist URI resolved"],
    "http_request": ["sending HTTP/1.1 cmd"],
    "http_response": ["response 200"],
    "http_auth": ["authentication accepted"],
    "http_redirect": ["redirection - invalid URL"],
    "libav_http": ["HTTP error 403 (reason withheld)"],
    "htsp_api": ["method api"],
}


def make_manifest():
    return {
        name: {
            "markers": ["PRIVACYTEST" + secrets.token_hex(16) for _ in range(3)],
            "evidence": EVIDENCE[name],
        }
        for name in sorted(REQUIRED)
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bind", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8080)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--segment", type=Path, required=True,
                        help="local synthetic MPEG-TS audio/video fixture")
    args = parser.parse_args()
    os.umask(0o077)
    args.output.mkdir(mode=0o700, parents=True, exist_ok=False)
    segment = args.segment.read_bytes()
    if not segment or len(segment) % 188:
        raise ValueError("fixture must contain aligned MPEG-TS packets")
    manifest = make_manifest()
    with (args.output / "manifest.json").open("x") as f:
        json.dump(manifest, f, indent=2)

    event_lock = threading.Lock()

    def record_event(event):
        with event_lock:
            with (args.output / "provider-events.jsonl").open("a") as f:
                f.write(json.dumps(event) + "\n")

    def marker(name, index=0):
        return manifest[name]["markers"][index]

    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *_):
            pass

        def do_GET(self):
            path = urlsplit(self.path).path
            if path == "/ready":
                self.respond(200, b"ready")
                return
            route = path.strip("/").split("/")[0]
            if route not in REQUIRED:
                self.respond(404, b"unknown")
                return
            # Verify which synthetic markers reached the provider in the
            # request target or headers. Record indices, never values.
            target = unquote(self.path)
            headers = str(self.headers)
            authorization = self.headers.get("Authorization", "")
            basic = b""
            if authorization.lower().startswith("basic "):
                try:
                    basic = base64.b64decode(authorization[6:], validate=True)
                except (ValueError, binascii.Error):
                    pass
            values = manifest[route]["markers"]
            target_seen = [i for i, value in enumerate(values) if value in target]
            header_seen = [i for i, value in enumerate(values) if value in headers]
            basic_seen = [i for i, value in enumerate(values) if value.encode() in basic]
            found = sorted(set(target_seen + header_seen + basic_seen))
            self.event = {
                "scenario": route, "markers_seen": found,
                "target_seen": target_seen, "header_seen": header_seen,
                "basic_seen": basic_seen,
                "resource": "playlist" if path.endswith(".m3u8") else "stream",
            }
            if route == "http_request":
                expected = (marker(route, 1) + ":" + marker(route, 2)).encode()
                if not hmac.compare_digest(basic, expected):
                    self.respond(401, b"authentication required", extra=[
                        ("WWW-Authenticate", 'Basic realm="Privacy test fixture"')
                    ])
                    return
            if route == "hls_uri" and path.endswith(".m3u8"):
                body = ("#EXTM3U\n#EXT-X-VERSION:3\n"
                        "#EXT-X-TARGETDURATION:10\n#EXTINF:10,\n"
                        "/hls_uri/" + marker(route, 1) + ".ts\n"
                        "#EXT-X-ENDLIST\n").encode()
                self.respond(200, body, "application/vnd.apple.mpegurl")
            elif route == "http_response":
                self.respond(200, segment, "video/mp2t",
                             [("Set-Cookie", "fixture=" + marker(route, 1))])
            elif route == "http_redirect":
                self.respond(302, b"", extra=[
                    ("Location", "http://[" + marker(route, 1) + "/")
                ])
            elif route == "libav_http":
                self.respond(403, b"", reason=marker(route, 1))
            else:
                self.respond(200, segment, "video/mp2t")


        def respond(self, status, body, content_type="text/plain",
                    extra=(), reason=None):
            event = getattr(self, "event", None)
            if event is not None:
                record_event(dict(event, response_status=status,
                                  response_bytes=len(body)))
            self.send_response(status, reason)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Connection", "close")
            for key, value in extra:
                self.send_header(key, value)
            self.end_headers()
            try:
                self.wfile.write(body)
            except (BrokenPipeError, ConnectionResetError):
                pass
            finally:
                self.close_connection = True

    class PrivateServer(ThreadingHTTPServer):
        def handle_error(self, request, client_address):
            record_event({"scenario": "provider_internal_error"})

    PrivateServer((args.bind, args.port), Handler).serve_forever()


if __name__ == "__main__":
    main()
