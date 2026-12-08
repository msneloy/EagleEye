#!/usr/bin/env python3
"""Build and send the ESP32-CAM firmware to its local HTTPS OTA endpoint."""

from __future__ import annotations

import argparse
import base64
import getpass
import json
import ssl
import subprocess
import sys
import time
from pathlib import Path
from urllib.error import HTTPError, URLError
from urllib.request import Request, urlopen


ROOT = Path(__file__).resolve().parents[1]
FIRMWARE = ROOT / ".pio" / "build" / "esp32cam" / "firmware.bin"
MAX_APP_SIZE = 1728 * 1024


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Build and upload EagleEye firmware directly to the camera over LAN."
    )
    parser.add_argument("host", help="camera IP address or hostname, e.g. 192.168.10.177")
    args = parser.parse_args()

    host = args.host.removeprefix("https://").strip().rstrip("/")
    if not host or any(char in host for char in "/?#@"):
        parser.error("host must be an IP address or hostname, without a URL path")

    password = getpass.getpass("Camera Wi-Fi password: ")
    if not password or len(password.encode("utf-8")) > 63:
        print("Password must be 1-63 bytes.", file=sys.stderr)
        return 2

    subprocess.run(["pio", "run", "-e", "esp32cam"], cwd=ROOT, check=True)
    if not FIRMWARE.is_file():
        print(f"Firmware image not found: {FIRMWARE}", file=sys.stderr)
        return 2

    image = FIRMWARE.read_bytes()
    if not image or len(image) > MAX_APP_SIZE:
        print(f"Firmware image size is invalid for OTA: {len(image)} bytes.", file=sys.stderr)
        return 2

    credentials = base64.b64encode(f"admin:{password}".encode("utf-8")).decode("ascii")
    auth_header = f"Basic {credentials}"
    # The device uses a locally generated self-signed certificate. The upload
    # remains TLS-encrypted, but urllib cannot authenticate that certificate.
    context = ssl._create_unverified_context()

    def get_json(path: str) -> dict:
        request = Request(
            f"https://{host}{path}",
            headers={"Authorization": auth_header},
        )
        with urlopen(request, context=context, timeout=5) as response:
            return json.loads(response.read())

    try:
        before = get_json("/stats")
        before_ota = get_json("/ota-status")
        previous_uptime = int(before["uptime_s"])
        previous_partition = before_ota["running_partition"]
        if not before.get("wifi_connected"):
            print("Camera is not connected to Wi-Fi; refusing OTA.", file=sys.stderr)
            return 1
    except (HTTPError, URLError, TimeoutError, OSError, ValueError, KeyError) as error:
        print(f"Camera preflight failed at {host}: {error}", file=sys.stderr)
        return 1

    request = Request(
        f"https://{host}/update",
        data=image,
        headers={
            "Authorization": auth_header,
            "Content-Type": "application/octet-stream",
        },
        method="PUT",
    )
    upload_reply = ""
    try:
        with urlopen(request, context=context, timeout=180) as response:
            upload_reply = response.read().decode("utf-8", errors="replace").strip()
            if response.status != 200:
                print(f"OTA failed ({response.status}): {upload_reply}", file=sys.stderr)
                return 1
    except HTTPError as error:
        detail = error.read().decode("utf-8", errors="replace").strip()
        print(f"OTA failed ({error.code}): {detail}", file=sys.stderr)
        return 1
    except URLError as error:
        # The device intentionally restarts immediately after it validates the
        # image and selects the new OTA partition, which may reset this socket.
        if not isinstance(error.reason, ConnectionResetError):
            print(f"Could not upload to {host}: {error}", file=sys.stderr)
            return 1
        print("Camera closed the upload connection while restarting; checking for it...", flush=True)
    except (TimeoutError, OSError) as error:
        print(f"Could not upload to {host}: {error}", file=sys.stderr)
        return 1

    deadline = time.monotonic() + 240
    while time.monotonic() < deadline:
        try:
            after = get_json("/stats")
            current_uptime = int(after["uptime_s"])
            if after.get("wifi_connected") and current_uptime < previous_uptime:
                after_ota = get_json("/ota-status")
                if (after_ota.get("running_partition") != previous_partition and
                        after_ota.get("ota_state") == 2):
                    print(f"OTA verified: {len(image)} bytes installed to "
                          f"{after_ota['running_partition']}; camera returned online at {host}.")
                    if upload_reply:
                        print(upload_reply)
                    return 0
        except (HTTPError, URLError, TimeoutError, OSError, ValueError, KeyError):
            pass
        time.sleep(2)

    print(f"OTA was not verified: {host} did not boot a new valid partition.", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
