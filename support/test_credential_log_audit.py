#!/usr/bin/env python3
"""Synthetic unit tests; no network, real credentials or Tvheadend required."""
import base64
import contextlib
import io
import tempfile
import unittest
from pathlib import Path

from credential_log_audit import REQUIRED, audit, marker_present

MARKER = "PRIVACYTEST0123456789abcdef0123456789"
RAW = MARKER.encode("ascii")


def dump(data):
    lines = []
    for pos in range(0, len(data), 16):
        row = data[pos:pos + 16]
        hexpart = "".join("%02X " % b for b in row).ljust(48)
        ascii_part = "".join(chr(b) if 32 <= b < 127 else "." for b in row)
        lines.append("2026-01-01 12:00:00.000 [ TRACE] httpc: "
                     + hexpart + ascii_part.ljust(16))
    return "\n".join(lines).encode()


class MarkerTests(unittest.TestCase):
    def test_literal_and_case(self):
        for value in (RAW, RAW.lower(), RAW.upper()):
            self.assertTrue(marker_present(MARKER, b"GET /" + value))

    def test_url(self):
        self.assertTrue(marker_present(MARKER, b"http://user:" + RAW + b"@fixture/"))

    def test_percent_encoded(self):
        encoded = b"".join(b"%%%02X" % b for b in RAW)
        self.assertTrue(marker_present(MARKER, encoded))

    def test_basic(self):
        token = base64.b64encode(b"fixture-user:" + RAW)
        self.assertTrue(marker_present(MARKER, b"Authorization: Basic " + token))

    def test_urlsafe_unpadded(self):
        token = base64.urlsafe_b64encode(b"\xfb\xff" + RAW).rstrip(b"=")
        self.assertTrue(marker_present(MARKER, token))

    def test_hex(self):
        self.assertTrue(marker_present(MARKER, RAW.hex().upper().encode()))

    def test_native_hexdump_all_alignments(self):
        for offset in range(16):
            with self.subTest(offset=offset):
                self.assertTrue(marker_present(MARKER, dump(b"x" * offset + RAW)))

    def test_basic_inside_native_hexdump(self):
        token = base64.b64encode(b"user:" + RAW)
        self.assertTrue(marker_present(MARKER, dump(b"Authorization: Basic " + token)))

    def test_clean_log(self):
        self.assertFalse(marker_present(MARKER, b"HTTP response 200\nrecovered data"))

    def test_unrelated_rows(self):
        left = dump(RAW[:16])
        right = dump(RAW[16:])
        self.assertFalse(marker_present(MARKER, left + b"\nunrelated event\n" + right))


class AuditTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.manifest = {
            name: {"markers": ["PRIVACYTEST%032x" % i], "evidence": ["safe event"]}
            for i, name in enumerate(sorted(REQUIRED))
        }
        for name in REQUIRED:
            (self.root / (name + ".log")).write_text("safe event\n")

    def run_audit(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = audit(self.manifest, self.root)
        for case in self.manifest.values():
            for marker in case["markers"]:
                self.assertNotIn(marker, output.getvalue())
        return result

    def test_clean(self):
        self.assertEqual(self.run_audit(), 0)

    def test_leak(self):
        name = "http_request"
        marker = self.manifest[name]["markers"][0]
        (self.root / (name + ".log")).write_text("safe event\n" + marker)
        self.assertEqual(self.run_audit(), 1)

    def test_cross_scenario_leak(self):
        marker = self.manifest["http_request"]["markers"][0]
        (self.root / "libav_http.log").write_text("safe event\n" + marker)
        self.assertEqual(self.run_audit(), 1)

    def test_cross_scenario_encoded_leak(self):
        marker = self.manifest["hls_uri"]["markers"][0]
        token = base64.b64encode(("user:" + marker).encode())
        (self.root / "htsp_api.log").write_bytes(b"safe event\n" + dump(token))
        self.assertEqual(self.run_audit(), 1)

    def test_missing_evidence(self):
        (self.root / "http_request.log").write_text("other event\n")
        self.assertEqual(self.run_audit(), 1)

    def test_empty_log(self):
        (self.root / "http_request.log").write_bytes(b"")
        self.assertEqual(self.run_audit(), 1)

    def test_missing_scenario(self):
        del self.manifest["http_request"]
        with self.assertRaises(ValueError):
            self.run_audit()

    def test_duplicate_marker(self):
        self.manifest["http_request"]["markers"] = self.manifest["http_auth"]["markers"]
        with self.assertRaises(ValueError):
            self.run_audit()

    def test_missing_file(self):
        (self.root / "http_request.log").unlink()
        with self.assertRaises(OSError):
            self.run_audit()


if __name__ == "__main__":
    unittest.main()
