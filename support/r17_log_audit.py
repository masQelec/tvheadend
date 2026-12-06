#!/usr/bin/env python3
"""R17 log privacy audit. Run against isolated synthetic-credential fixtures.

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
MARKER = re.compile(r"R17TEST[A-Za-z0-9]{12,}")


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
        data = (directory / (name + ".log")).read_bytes()
        lower = data.lower()
        # Also scan decoded Basic/base64 tokens and contiguous hex dumps.
        # Decode complete candidate tokens rather than encoding the marker
        # alone: Basic credentials prepend a username and colon.
        decoded = []
        for token in re.findall(rb"[A-Za-z0-9+/_-]{16,}={0,2}", data):
            try:
                decoded.append(base64.b64decode(
                    token + b"=" * (-len(token) % 4),
                    altchars=b"-_", validate=True
                ).lower())
            except (ValueError, binascii.Error):
                pass
        compact = re.sub(rb"[^0-9a-f]", b"", lower)
        leaks = sum(
            marker.lower().encode() in lower
            or marker.encode().hex().encode() in compact
            or any(marker.lower().encode() in item for item in decoded)
            for marker in markers
        )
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
        print("R17_LOG_AUDIT=INVALID_INPUT", file=sys.stderr)
        return 2
    print("R17_LOG_AUDIT=" + ("FAIL" if failures else "PASS"))
    return int(bool(failures))


if __name__ == "__main__":
    sys.exit(main())
