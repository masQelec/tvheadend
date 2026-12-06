#!/usr/bin/env python3
"""Credential log privacy audit. Run against isolated synthetic-credential fixtures.

The manifest is a JSON object mapping scenario names to objects with:
  markers: nonempty list of unique synthetic ASCII alphanumeric secrets
  evidence: nonempty list of expected safe diagnostic strings
Each scenario must have its own freshly captured log file <scenario>.log.
The driver must independently verify actual requests and positive behavior.
Never use real credentials in this manifest.
"""
import argparse
import base64
import binascii
import json
import re
import sys
from pathlib import Path

REQUIRED = {
    "iptv_invalid_url", "hls_uri", "http_request", "http_response",
    "http_auth", "http_redirect", "libav_http", "htsp_api",
}
MARKER = re.compile(r"PRIVACYTEST[A-Za-z0-9]{12,}")


def hex_rows(data):
    """Recover consecutive Tvheadend 16-byte dump rows, without prefixes.

    tvhlog_hexdump emits 48 columns of hex followed by 16 ASCII columns.
    A non-dump line terminates a run; never join unrelated diagnostics.
    """
    row = re.compile(rb"(?<![0-9A-Fa-f])((?:[0-9A-Fa-f]{2} ){1,16})"
                     rb"((?: {3}){0,15})(.{0,16})$")
    run = bytearray()
    for line in data.splitlines():
        match = row.search(line)
        if match and len(match[1]) + len(match[2]) == 48:
            run.extend(bytes.fromhex(match[1].decode("ascii")))
            if match[2]:
                yield bytes(run)
                run.clear()
        elif run:
            yield bytes(run)
            run.clear()
    if run:
        yield bytes(run)


def marker_present(marker, data):
    needle = marker.lower().encode("ascii")
    # Inspect literal text, percent-encoded ASCII, and complete base64
    # tokens (including Basic authentication with username prefixes).
    from urllib.parse import unquote_to_bytes
    variants = [data, unquote_to_bytes(data)]
    variants.extend(hex_rows(data))
    for raw in variants:
        if needle in raw.lower():
            return True
        if marker.encode("ascii").hex().encode() in raw.lower():
            return True
        for token in re.findall(rb"[A-Za-z0-9+/_-]{16,}={0,2}", raw):
            try:
                decoded = base64.b64decode(
                    token + b"=" * (-len(token) % 4),
                    altchars=b"-_", validate=True
                )
            except (ValueError, binascii.Error):
                continue
            if needle in decoded.lower():
                return True
    return False


def audit(manifest, directory):
    if not isinstance(manifest, dict) or set(manifest) != REQUIRED:
        raise ValueError("manifest must cover all eight scenarios")
    failures = 0
    used = set()
    for name in sorted(REQUIRED):
        case = manifest[name]
        markers = case["markers"]
        evidence = case["evidence"]
        if not isinstance(markers, list) or not markers:
            raise ValueError("missing synthetic markers")
        if not isinstance(evidence, list) or not evidence:
            raise ValueError("missing diagnostic evidence")
        for marker in markers:
            if not isinstance(marker, str) or not MARKER.fullmatch(marker):
                raise ValueError("invalid synthetic marker")
            if marker.lower() in used:
                raise ValueError("markers must be unique")
            used.add(marker.lower())
        if any(not isinstance(x, str) or not x.strip() for x in evidence):
            raise ValueError("invalid diagnostic evidence")
    # Deferred callbacks may leak credentials from an earlier scenario.
    all_markers = [m for name in sorted(REQUIRED)
                   for m in manifest[name]["markers"]]
    for name in sorted(REQUIRED):
        evidence = manifest[name]["evidence"]
        data = (directory / (name + ".log")).read_bytes()
        leaks = sum(marker_present(marker, data) for marker in all_markers)
        missing = sum(x.encode() not in data for x in evidence)
        passed = bool(data) and not leaks and not missing
        failures += not passed
        print(f"{name}: {'PASS' if passed else 'FAIL'} "
              f"leaked_markers={leaks} missing_evidence={missing}")
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("log_directory", type=Path)
    args = parser.parse_args()
    try:
        failures = audit(json.loads(args.manifest.read_text()), args.log_directory)
    except (OSError, ValueError, KeyError, TypeError):
        print("CREDENTIAL_LOG_AUDIT=INVALID_INPUT", file=sys.stderr)
        return 2
    print("CREDENTIAL_LOG_AUDIT=" + ("FAIL" if failures else "PASS"))
    return int(bool(failures))


if __name__ == "__main__":
    sys.exit(main())
