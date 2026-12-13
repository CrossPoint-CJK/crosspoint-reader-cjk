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
INTERACTIVE = re.compile(r"\[ERS\]\s+Interactive page render")
BOOK = re.compile(r"\[HOME\] Opening recent book: (.*)")
VERSION = re.compile(r"Starting CrossPoint version (.*)")


class FrameReader:
    """Splits a serial byte stream into log lines and whole screenshot payloads.

    `SCREENSHOT_START:<n>` announces exactly n raw bytes; everything else is line
    oriented. Markers stay visible as lines, the payload is handed over as one object,
    and a payload is only accepted after the declared length AND the closing marker are
    both seen -- a short frame must fail instead of silently eating the marker.

    Lines queue up until a caller takes them; `take_line()` only ever matches what is
    already queued, and `drain()` is how the caller throws away everything that arrived
    before a new page turn.
    """

    GENERATION = re.compile(r"Interactive page render \(generation (\d+)\)")

    def __init__(self):
        self.buffer = bytearray()
        self.lines: deque[str] = deque()
        self.frames: deque[bytes] = deque()
        self.errors: deque[str] = deque()
        self.bytes_fed = 0
        self.generation = 0
        self._payload_size = -1
        self._payload = bytearray()

    def feed(self, chunk: bytes) -> None:
        if not chunk:
            return
        self.bytes_fed += len(chunk)
        self.buffer.extend(chunk)
        self._consume()

    def _framing_error(self, message: str) -> None:
        self.errors.append(message)
        self._payload = bytearray()
        self._payload_size = -1

    def _consume(self) -> None:
        while True:
            if self._payload_size >= 0:
                need = self._payload_size - len(self._payload)
                if need > 0:
                    # A payload that begins with the closing marker means the declared
                    # length is wrong; take it as a framing error instead of stealing 'S'.
                    if self.buffer.startswith(SCREENSHOT_END):
                        self._framing_error(
                            f"frame truncated: {len(self._payload)} of {self._payload_size} declared bytes, "
                            f"end marker found early")
                        continue
                    take = min(need, len(self.buffer))
                    self._payload.extend(self.buffer[:take])
                    del self.buffer[:take]
                    if need > take:
                        return
                if self.buffer.startswith(b"\r\n"):
                    del self.buffer[:2]
                elif self.buffer.startswith(b"\n"):
                    del self.buffer[:1]
                if not self.buffer.startswith(SCREENSHOT_END):
                    self._framing_error(
                        f"frame of {self._payload_size} declared bytes has no closing marker "
                        f"(next bytes: {bytes(self.buffer[:16])!r})")
                    continue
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
                try:
                    self._payload_size = int(text[len(SCREENSHOT_MARKER) :].strip())
                except ValueError:
                    self._payload_size = -1
                continue
            if line_end < 0:
                return
            text = self.buffer[:line_end].decode("utf-8", errors="replace").rstrip("\r")
            del self.buffer[: line_end + 1]
            if text:
                self.lines.append(text)

    def take_line(self, predicate, min_generation: int | None = None) -> str | None:
        """Match only lines that are already queued; stale renders can never satisfy it."""
        while self.lines:
            line = self.lines.popleft()
            match = self.GENERATION.search(line)
            if match:
                self.generation = max(self.generation, int(match.group(1)))
            # The floor applies to the high-water generation, so a page-render line
            # that arrived before the new render started can never satisfy a turn.
            if min_generation is not None and self.generation < min_generation:
                continue
            if predicate(line):
                return line
        return None

    def take_frame(self) -> bytes | None:
        return self.frames.popleft() if self.frames else None

    def discard_pending(self) -> None:
        """Drop everything queued so far; the generation high-water mark is kept."""
        self.lines.clear()
        self.frames.clear()
        self.errors.clear()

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

    def settle(self, quiet: float = 0.35, limit: float = 8.0) -> None:
        """Read until the link goes quiet, then throw away everything that arrived."""
        deadline = time.monotonic() + limit
        last_data = time.monotonic()
        while time.monotonic() < deadline:
            before = self.reader.bytes_fed
            self.pump(0.06)
            if self.reader.bytes_fed != before:
                last_data = time.monotonic()
            elif time.monotonic() - last_data >= quiet:
                break
        self.reader.discard_pending()

    def wait_for(self, predicate, timeout: float, description: str, min_generation: int | None = None) -> str:
        """Match only data that arrives after this call; stale log lines can never satisfy it."""
        deadline = time.monotonic() + timeout
        recent: deque[str] = deque(maxlen=20)
        while time.monotonic() < deadline:
            if self.reader.errors:
                raise RuntimeError(self.reader.errors.popleft())
            self.pump(0.2)
            line = self.reader.take_line(predicate, min_generation)
            if line is not None:
                return line
            while (extra := self.reader.take_line(lambda _line: True)) is not None:
                recent.append(extra)
        raise RuntimeError(f"timeout waiting for {description} (generation floor {min_generation}); "
                           "recent lines:\n" + "\n".join(recent))

    def send(self, command: str) -> None:
        self.serial.write(command.encode() + b"\n")

    def screenshot(self, timeout: float = 40.0) -> bytes:
        """Return a frame that arrived after this call; queued frames are never reused."""
        self.reader.frames.clear()
        self.send("CMD:SCREENSHOT")
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.reader.errors:
                raise RuntimeError(self.reader.errors.popleft())
            self.pump(0.2)
            frame = self.reader.take_frame()
            if frame is not None:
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
            # Nothing that arrived before this turn may satisfy it: clear the queues,
            # then require a render generation above the high-water mark we saw so far.
            device.settle()
            baseline = device.reader.generation
            bytes_before = device.reader.bytes_fed
            device.send("CMD:INPUT:RIGHT:TAP")
            device.wait_for(lambda line: INTERACTIVE.search(line), 30, f"render start {index + 1}",
                            min_generation=baseline + 1)
            device.wait_for(lambda line: PAGE_RENDER.search(line), 30, f"page render {index + 1}")
            device.pump(args.settle)
            frame = device.screenshot()
            pages.append({
                "page": index + 1,
                "generation": device.reader.generation,
                "generation_baseline": baseline,
                "bytes_before_turn": bytes_before,
                "bytes_after_capture": device.reader.bytes_fed,
                "captured_at_s": round(time.monotonic(), 3),
                "sha256": hashlib.sha256(frame).hexdigest(),
                "length": len(frame),
            })
            print(f"page {index + 1}: generation {pages[-1]['generation']} ({len(frame)} B) "
                  f"sha256={pages[-1]['sha256'][:16]}", flush=True)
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
