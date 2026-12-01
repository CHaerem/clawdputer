#!/usr/bin/env python3
"""Smoke-test each app on cardputer-idf5 to find IDF5-specific
regressions. For each visible app we send `app <id>` over serial and
watch for crashes / Guru Meditation Errors in the log within 10 s.
"""

import re
import sys
import time

sys.path.insert(0, '/Users/christopherhaerem/Privat/Cardputer/tools/hwtest')
from hwtest import Device

APPS_TO_TEST = [
    "home",      # baseline
    "buddy",     # BLE — most likely to break
    "chat",      # BLE / bridge
    "snake",     # IMU + canvas
    "tetris",    # canvas
    "settings",  # touches many services
    "sysinfo",   # info app
    "battery",   # power
    "wifi",      # WiFi scan
    "report",    # github HTTPS
    "usage",     # stats
    "bruce",     # manifest fetch (IDF5 esp_http_client path)
]

CRASH_RX = re.compile(
    r"Guru Meditation|StoreProhibited|LoadProhibited|stack overflow|"
    r"abort\(\)|panic'ed|task_wdt:|CORRUPT"
)


def test_app(d: Device, app: str) -> tuple[bool, str]:
    d.send("home")
    d.expect(r"\[test\] ok home", timeout=5)
    d.pump(0.5)
    d.send(f"app {app}")
    try:
        d.expect(r"\[test\] ok app " + app, timeout=10)
    except AssertionError as e:
        return False, f"ack: {e}"

    # Watch for 8 s for crash markers.
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        for line in d.pump(0.5):
            if CRASH_RX.search(line):
                return False, line.strip()
    return True, "no crash within 8 s"


def main():
    port = "/dev/cu.usbmodem2101"
    if len(sys.argv) > 1:
        port = sys.argv[1]
    print(f"=== IDF5 app smoke-test (port {port}) ===")
    d = Device(port=port)
    d.open()
    try:
        d.send("clearcrash")
        d.expect(r"\[test\] ok clearcrash", timeout=3)
        results = {}
        for app in APPS_TO_TEST:
            print(f"\n--- {app} ---")
            ok, msg = test_app(d, app)
            results[app] = (ok, msg)
            status = "PASS" if ok else "FAIL"
            print(f"  {status}: {msg}")
        print("\n=== Summary ===")
        for app, (ok, msg) in results.items():
            mark = "✓" if ok else "✗"
            print(f"  {mark} {app:10s}  {msg}")
        failures = [a for a, (ok, _) in results.items() if not ok]
        return 0 if not failures else 1
    finally:
        d.close()


if __name__ == "__main__":
    sys.exit(main())
