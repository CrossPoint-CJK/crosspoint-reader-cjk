#!/usr/bin/env python3
"""Pixel regression harness for the SD-font reader path (T26 guard).

Drives the device_test firmware over serial: reset, open the selected book, turn
pages, and hash the raw framebuffer after every page. The hashes are recorded in
test/sd_font_pixel_fixture.json on an unmodified firmware; afterwards any change to
glyph loading must reproduce them byte for byte.

    python3 test/run_sd_font_pixel_regression.py --record --pages 10
    python3 test/run_sd_font_pixel_regression.py --pages 10

The fixture pins the book, the page count and the firmware label, so a mismatch
means either the rendering changed or the device was reading a different book.
A missing or wrong glyph changes the frame, which is exactly what this catches.
"""

import argparse
import hashlib
import json
import re
import sys
import time
from pathlib import Path

import serial

ROOT = Path(__file__).resolve().parents[1]
FIXTURE = ROOT / "test" / "sd_font_pixel_fixture.json"
SCREENSHOT_MARKER = b"SCREENSHOT_START:"
SCREENSHOT_END = b"SCREENSHOT_END"
PAGE_RENDER = re.compile(r"\[ERS\]\s+Page render")
BOOK = re.compile(r"\[HOME\] Opening recent book: (.*)")
VERSION = re.compile(r"Starting CrossPoint version (.*)")


class Device:
    def __init__(self, port: str):
        self.serial = serial.Serial(port, 115200, timeout=0.05, write_timeout=2)
        self.buffer = bytearray()
        self.lines: list[str] = []
        self.shot_size = -1
        self.shot_data = bytearray()

    def open(self, reset: bool) -> None:
        if reset:
            self.serial.setDTR(False)
            self.serial.setRTS(True)
            time.sleep(0.12)
            self.serial.setRTS(False)

    def close(self) -> None:
        self.serial.close()

    def pump(self, seconds: float) -> None:
        """Read for a while, splitting log lines and the raw screenshot payload."""
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            chunk = self.serial.read(4096)
            if chunk:
                self.buffer.extend(chunk)
            self._consume()

    def _consume(self) -> None:
        while True:
            if self.shot_size >= 0:
                if len(self.shot_data) < self.shot_size:
                    take = self.shot_size - len(self.shot_data)
                    self.shot_data.extend(self.buffer[:take])
                    del self.buffer[:take]
                    if len(self.shot_data) < self.shot_size:
                        return
                index = self.buffer.find(SCREENSHOT_END)
                if index < 0:
                    return
                del self.buffer[: index + len(SCREENSHOT_END)]
                self.lines.append(f"SCREENSHOT_OK:{self.shot_size}")
                return
            marker = self.buffer.find(SCREENSHOT_MARKER)
            if marker < 0:
                self._drain_lines(len(self.buffer))
                return
            self._drain_lines(marker + len(SCREENSHOT_MARKER) - 1)
            end = self.buffer.find(b"\n", marker)
            if end < 0:
                return
            try:
                size = int(self.buffer[marker + len(SCREENSHOT_MARKER) : end].strip())
            except ValueError:
                del self.buffer[: end + 1]
                continue
            del self.buffer[: end + 1]
            self.shot_size = size
            self.shot_data = bytearray()

    def _drain_lines(self, limit: int) -> None:
        while limit > 0:
            end = self.buffer.find(b"\n")
            if end < 0 or end > limit:
                return
            line = self.buffer[:end].decode("utf-8", errors="replace").rstrip("\r")
            del self.buffer[: end + 1]
            limit -= end + 1
            self.shot_size = -1 if line.startswith("SCREENSHOT_END") else self.shot_size
            if line:
                self.lines.append(line)

    def wait_for(self, predicate, timeout: float, description: str) -> str:
        deadline = time.monotonic() + timeout
        index = 0
        while time.monotonic() < deadline:
            self.pump(0.2)
            while index < len(self.lines):
                line = self.lines[index]
                index += 1
                if predicate(line):
                    return line
        raise RuntimeError(f"timeout waiting for {description}; last lines:\n" + "\n".join(self.lines[-20:]))

    def send(self, command: str) -> None:
        self.serial.write(command.encode() + b"\n")

    def screenshot(self, timeout: float = 40.0) -> bytes:
        self.shot_size = -1
        self.shot_data = bytearray()
        self.send("CMD:SCREENSHOT")
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.pump(0.2)
            if any(line.startswith("SCREENSHOT_OK:") for line in self.lines[-3:]):
                return bytes(self.shot_data)
        raise RuntimeError("timeout waiting for the framebuffer dump")


def capture(args: argparse.Namespace) -> dict:
    device = Device(args.port)
    try:
        device.open(reset=not args.no_reset)
        version = device.wait_for(lambda line: VERSION.search(line), 12, "firmware version")
        device.pump(4)
        device.send("CMD:INPUT:CONFIRM:TAP")
        book_line = device.wait_for(lambda line: BOOK.search(line) or "[SCT]" in line, 8, "book opening")
        device.pump(3)

        pages = []
        for index in range(args.pages):
            device.send("CMD:INPUT:RIGHT:TAP")
            device.wait_for(lambda line: PAGE_RENDER.search(line), 30, f"page render {index + 1}")
            device.pump(args.settle)
            frame = device.screenshot()
            pages.append({"sha256": hashlib.sha256(frame).hexdigest(), "length": len(frame)})
            print(f"page {index + 1}: {len(frame)} B sha256={pages[-1]['sha256'][:16]}", flush=True)
        match = BOOK.search(book_line)
        return {
            "firmware": VERSION.search(version).group(1),
            "book": match.group(1) if match else book_line,
            "pages": pages,
        }
    finally:
        device.close()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default="/dev/ttyACM0")
    parser.add_argument("--pages", type=int, default=10)
    parser.add_argument("--settle", type=float, default=0.4, help="seconds between page render and screenshot")
    parser.add_argument("--record", action="store_true", help="overwrite the fixture with this run")
    parser.add_argument("--no-reset", action="store_true", help="do not pulse DTR/RTS (device already on Home)")
    args = parser.parse_args()

    run = capture(args)
    if args.record:
        FIXTURE.write_text(json.dumps(run, indent=2) + "\n", encoding="utf-8")
        print(f"recorded {len(run['pages'])} page hashes to {FIXTURE.relative_to(ROOT)}")
        return 0

    if not FIXTURE.is_file():
        print(f"missing fixture {FIXTURE}; run with --record on an unmodified firmware first", file=sys.stderr)
        return 1
    expected = json.loads(FIXTURE.read_text(encoding="utf-8"))
    problems = []
    if expected["book"] != run["book"]:
        problems.append(f"book changed: {run['book']!r} != {expected['book']!r}")
    if len(expected["pages"]) != len(run["pages"]):
        problems.append(f"page count changed: {len(run['pages'])} != {len(expected['pages'])}")
    for index, (want, got) in enumerate(zip(expected["pages"], run["pages"])):
        if want != got:
            problems.append(f"page {index + 1}: {got['sha256'][:16]} != {want['sha256'][:16]} "
                            f"({got['length']} B vs {want['length']} B)")
    if problems:
        print("PIXEL REGRESSION:", file=sys.stderr)
        for problem in problems:
            print(f"- {problem}", file=sys.stderr)
        return 1
    print(f"SD_FONT_PIXEL_REGRESSION_OK: {len(run['pages'])} pages match ({run['firmware']})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
