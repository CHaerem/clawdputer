#!/usr/bin/env python3
"""Hardware-in-the-loop test driver for clawdputer.

Talks to the running firmware over USB serial via the test harness baked
into main.cpp. Lets us write end-to-end tests that script app
navigation, key presses, and state checks without anyone having to
press buttons on the device.

Usage:
    hwtest.py <test-name> [--port /dev/cu.usbmodemXXXX]

Available tests:
    smoke         basic boot + home tile visible
    bruce-cycle   open Bruce → download → boot → return

Run via the Python interpreter that has pyserial installed; the
project's /tmp/pio-py313 venv works:
    /tmp/pio-py313/bin/python tools/hwtest/hwtest.py smoke
"""

from __future__ import annotations

import argparse
import re
import sys
import time
from collections.abc import Iterable
from contextlib import contextmanager
from dataclasses import dataclass, field

import serial

DEFAULT_PORT = "/dev/cu.usbmodem1101"
BAUD = 115200


# ── thin wrapper around pyserial with line-oriented reads ───────────────────


@dataclass
class Device:
    port: str = DEFAULT_PORT
    log: list[str] = field(default_factory=list)
    _ser: serial.Serial | None = None
    _buf: bytes = b""

    def open(self) -> None:
        self._ser = serial.Serial(self.port, BAUD, timeout=0.1)
        # Drain any pending output for a clean baseline.
        time.sleep(0.3)
        self._ser.reset_input_buffer()

    def close(self) -> None:
        if self._ser:
            self._ser.close()
            self._ser = None

    def send(self, cmd: str) -> None:
        assert self._ser is not None
        self._ser.write((cmd + "\n").encode())
        self._ser.flush()
        print(f"  > {cmd}")

    def pump(self, max_seconds: float = 0.5) -> list[str]:
        """Drain stdout, return new lines since last call."""
        assert self._ser is not None
        new_lines: list[str] = []
        deadline = time.monotonic() + max_seconds
        while time.monotonic() < deadline:
            chunk = self._ser.read(1024)
            if chunk:
                self._buf += chunk
                while b"\n" in self._buf:
                    line, self._buf = self._buf.split(b"\n", 1)
                    text = line.decode(errors="replace").rstrip("\r")
                    self.log.append(text)
                    new_lines.append(text)
                    print(f"  < {text}")
            else:
                time.sleep(0.02)
        return new_lines

    def wait_for(self, pattern: str, timeout: float = 30.0) -> re.Match | None:
        rx = re.compile(pattern)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            for line in self.pump(0.3):
                m = rx.search(line)
                if m:
                    return m
        return None

    def expect(self, pattern: str, timeout: float = 30.0) -> re.Match:
        m = self.wait_for(pattern, timeout)
        if not m:
            raise AssertionError(
                f"timeout waiting for /{pattern}/ after {timeout}s"
            )
        return m


@contextmanager
def device(port: str):
    d = Device(port=port)
    d.open()
    try:
        yield d
    finally:
        d.close()


# ── tests ──────────────────────────────────────────────────────────────────


def test_smoke(d: Device) -> None:
    """Confirm the device is alive, home tile is showing."""
    d.send("clearcrash")
    d.expect(r"\[test\] ok clearcrash", timeout=3)
    d.send("home")
    d.expect(r"\[test\] ok home", timeout=3)
    d.send("state")
    m = d.expect(r"\[test\] state app=(\w+)", timeout=3)
    assert m.group(1) == "home", f"expected app=home, got {m.group(1)}"
    print("smoke: PASS")


def test_bruce_cycle(d: Device) -> None:
    """Full Bruce flow: open tile → fetch manifest → download → ready."""
    d.send("clearcrash")
    d.expect(r"\[test\] ok clearcrash", timeout=3)
    d.send("home")
    d.expect(r"\[test\] ok home", timeout=3)
    d.pump(1.0)   # drain leftover output

    d.send("app bruce")
    # Combined wait: manifest fetch + entered app, in either order.
    # Don't pre-wait for "entered app" alone because that match would
    # consume manifest line on the way past.
    deadline = time.monotonic() + 30
    manifest_sha = None
    entered = False
    while time.monotonic() < deadline and not (manifest_sha and entered):
        for line in d.pump(0.5):
            m = re.search(r"\[bruce_updater\] manifest: sha=(\w+)", line)
            if m:
                manifest_sha = m.group(1)
            if "entered app: bruce" in line:
                entered = True
    if not entered:
        raise AssertionError("Bruce app did not enter")
    if not manifest_sha:
        raise AssertionError("manifest fetch did not log a sha")
    print(f"bruce-cycle: manifest sha={manifest_sha}")

    # Press Enter on whatever prompt is showing. NotInstalled → download
    # (blocking 30+ s); Ready → load (blocking 15+ s then reboot). We
    # do NOT wait for the [test] ok ack — when the firmware is mid-
    # download or mid-OTA-stream the main loop is blocked and the ack
    # only comes after the work finishes. Skip ahead to the terminal
    # outcomes.
    d.send("key enter")

    # Wait for one of these FINAL outcomes within 180 s. We deliberately
    # ignore transient mid-stream errors like "SSL - Bad input" and
    # "connection dropped" because downloadToSd wraps them in a 3-retry
    # loop; only the last attempt's failure is meaningful.
    rx = re.compile(
        r"(\[bruce_updater\] installed sha=(\w+))"   # success
        r"|(\[bruce_updater\] attempt 3/3 failed)"   # all retries exhausted
        r"|(Guru Meditation)"                         # panic
    )
    deadline = time.monotonic() + 180
    outcome = None
    while time.monotonic() < deadline:
        for line in d.pump(1.0):
            m2 = rx.search(line)
            if m2:
                outcome = m2.group(0)
                break
        if outcome:
            break
    if not outcome:
        raise AssertionError("bruce-cycle: no terminal outcome within 120s")
    if "installed sha=" in outcome:
        print(f"bruce-cycle: PASS — {outcome}")
        return
    raise AssertionError(f"bruce-cycle: FAIL — {outcome}")


def test_bruce_manifest(d: Device) -> None:
    """Verify Bruce tile fetches manifest and reaches a known stage.

    We don't drive Enter past the manifest check because the actual
    SD→ota_0 load reboots the device (or shows "not installed" without
    SD content). This test just confirms the manifest fetch works
    end-to-end on hardware, since that's the only network leg we still
    rely on after going manual-install for the binary itself.
    """
    d.send("clearcrash")
    d.expect(r"\[test\] ok clearcrash", timeout=3)
    d.send("home")
    d.expect(r"\[test\] ok home", timeout=3)
    d.pump(1.0)

    d.send("app bruce")
    # Manifest fetch and "entered app" can arrive in either order — drain
    # output for up to 25 s while watching for both. Use the full log
    # buffer, not wait_for's new-line stream, because expect() would
    # consume one before we got to check for the other.
    rx_manifest = re.compile(r"\[bruce_updater\] manifest: sha=(\w+)")
    rx_entered  = re.compile(r"entered app: bruce")
    deadline = time.monotonic() + 25
    manifest_sha = None
    entered = False
    while time.monotonic() < deadline and not (manifest_sha and entered):
        d.pump(0.5)
        for line in d.log:
            if not manifest_sha:
                m = rx_manifest.search(line)
                if m:
                    manifest_sha = m.group(1)
            if not entered and rx_entered.search(line):
                entered = True
    if not entered:
        raise AssertionError("Bruce app did not enter within 25 s")
    if not manifest_sha:
        raise AssertionError("manifest fetch did not log a sha within 25 s")
    print(f"bruce-manifest: PASS — manifest sha={manifest_sha}")


TESTS = {
    "smoke": test_smoke,
    "bruce-cycle": test_bruce_cycle,
    "bruce-manifest": test_bruce_manifest,
}


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("test", choices=sorted(TESTS) + ["all"])
    p.add_argument("--port", default=DEFAULT_PORT)
    args = p.parse_args()

    fns: Iterable[tuple[str, callable]]
    if args.test == "all":
        fns = list(TESTS.items())
    else:
        fns = [(args.test, TESTS[args.test])]

    failed = 0
    for name, fn in fns:
        print(f"\n=== {name} ===")
        try:
            with device(args.port) as d:
                fn(d)
        except AssertionError as e:
            print(f"{name}: FAIL — {e}")
            failed += 1
        except Exception as e:  # noqa: BLE001 - report any failure and run the next test
            print(f"{name}: ERROR — {type(e).__name__}: {e}")
            failed += 1
    print(f"\n{'all pass' if failed == 0 else f'{failed} test(s) failed'}")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
