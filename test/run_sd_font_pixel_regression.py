#!/usr/bin/env python3
"""Pixel regression harness for the SD-font reader path (T26 guard, device side).

Drives the device_test firmware over serial: reset, open the selected book, turn
pages, and hash the raw framebuffer after every page. The hashes are recorded in
test/sd_font_pixel_fixture.json on an unmodified firmware; afterwards any change to
glyph loading must reproduce them byte for byte.

    python3 test/run_sd_font_pixel_regression.py --record --pages 10
    python3 test/run_sd_font_pixel_regression.py --pages 10

Only the device produces these frames: the bytes come from the real framebuffer that
GfxRenderer built from SdCardFont data, so a missing or wrong glyph shows up as a hash
mismatch on the page that drew it. Nothing here models the renderer.

The framing that splits log lines from the raw screenshot payload lives in FrameReader
and is covered offline by test/run_serial_frame_framing_test.py.
"""

import argparse
import hashlib
import json
import re
import sys
import time
from collections import deque
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FIXTURE = ROOT / "test" / "sd_font_pixel_fixture.json"
SCREENSHOT_MARKER = b"SCREENSHOT_START:"
SCREENSHOT_END = b"SCREENSHOT_END"
PAGE_RENDER = re.compile(r"\[ERS\]\s+Page render")
BOOK = re.compile(r"\[HOME\] Opening recent book: (.*)")
VERSION = re.compile(r"Starting CrossPoint version (.*)")


class FrameReader:
    """Splits a serial byte stream into log lines and whole screenshot payloads.

    `SCREENSHOT_START:<n>` announces exactly n raw bytes; everything else is line
    oriented. Markers are kept as lines so callers can still see them, and the payload
    is handed over as one object, so framing never depends on scanning for text inside
    the frame.
    """

    def __init__(self):
        self.buffer = bytearray()
        self.lines: deque[str] = deque()
        self.frames: deque[bytes] = deque()
        self._payload_size = -1
        self._payload = bytearray()

    def feed(self, chunk: bytes) -> None:
        if chunk:
            self.buffer.extend(chunk)
        self._consume()

    def _consume(self) -> None:
        while True:
            if self._payload_size >= 0:
                take = self._payload_size - len(self._payload)
                if take > 0:
                    self._payload.extend(self.buffer[:take])
                    del self.buffer[:take]
                    if len(self._payload) < self._payload_size:
                        return
                self.frames.append(bytes(self._payload))
                self._payload = bytearray()
                self._payload_size = -1
                continue
            marker = self.buffer.find(SCREENSHOT_MARKER)
            line_end = self.buffer.find(b"\n")
            if marker >= 0 and (line_end < 0 or marker < line_end):
                if line_end < 0:
                    return
                text = self.buffer[:line_end].decode("utf-8", errors="replace").rstrip("\r")
                del self.buffer[: line_end + 1]
                self.lines.append(text)
                size_text = text[len(SCREENSHOT_MARKER) :].strip()
                try:
                    self._payload_size = int(size_text)
                except ValueError:
                    self._payload_size = -1
                continue
            if line_end < 0:
                return
            text = self.buffer[:line_end].decode("utf-8", errors="replace").rstrip("\r")
            del self.buffer[: line_end + 1]
            if text:
                self.lines.append(text)

    def next_line(self) -> str | None:
        return self.lines.popleft() if self.lines else None

    def next_frame(self) -> bytes | None:
        return self.frames.popleft() if self.frames else None


class Device:
    def __init__(self, port: str):
        import serial  # imported lazily so the framing test needs no pyserial

        self.serial = serial.Serial(port, 115200, timeout=0.05, write_timeout=2)
        self.reader = FrameReader()

    def open(self, reset: bool) -> None:
        if reset:
            self.serial.setDTR(False)
            self.serial.setRTS(True)
            time.sleep(0.12)
            self.serial.setRTS(False)

    def close(self) -> None:
        self.serial.close()

    def pump(self, seconds: float) -> None:
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            chunk = self.serial.read(4096)
            if chunk:
                self.reader.feed(chunk)

    def wait_for(self, predicate, timeout: float, description: str) -> str:
        """Return the first line seen *from now on* that matches; old lines never count."""
        deadline = time.monotonic() + timeout
        recent: deque[str] = deque(maxlen=20)
        while time.monotonic() < deadline:
            self.pump(0.2)
            while (line := self.reader.next_line()) is not None:
                recent.append(line)
                if predicate(line):
                    return line
        raise RuntimeError(f"timeout waiting for {description}; recent lines:\n" + "\n".join(recent))

    def send(self, command: str) -> None:
        self.serial.write(command.encode() + b"\n")

    def screenshot(self, timeout: float = 40.0) -> bytes:
        self.send("CMD:SCREENSHOT")
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.pump(0.2)
            if (frame := self.reader.next_frame()) is not None:
                return frame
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
            # Only lines that arrive after this turn count, so a render left over from
            # the previous page can never be mistaken for this one.
            device.send("CMD:INPUT:RIGHT:TAP")
            device.wait_for(lambda line: PAGE_RENDER.search(line), 30, f"page render {index + 1}")
            device.pump(args.settle)
            frame = device.screenshot()
            pages.append({
                "page": index + 1,
                "captured_at_s": round(time.monotonic(), 3),
                "sha256": hashlib.sha256(frame).hexdigest(),
                "length": len(frame),
            })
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
    for want, got in zip(expected["pages"], run["pages"]):
        if want["sha256"] != got["sha256"] or want["length"] != got["length"]:
            problems.append(f"page {got['page']}: {got['sha256'][:16]} != {want['sha256'][:16]} "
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
