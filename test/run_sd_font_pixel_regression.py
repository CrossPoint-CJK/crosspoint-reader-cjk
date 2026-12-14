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

Frame boundaries are handled as bytes, never as lines: the header announces an exact
payload length, the payload is taken by that length alone (a literal marker inside a
frame is just data), and the closing marker must start immediately after it. Log lines
are only parsed in the gaps before a header. The framing and page gating are covered
offline by test/run_serial_frame_framing_test.py.
"""

import argparse
import hashlib
import json
import re
import sys
import time
from collections import deque
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FIXTURE = ROOT / "test" / "sd_font_pixel_fixture.json"
PAGE_RENDER = re.compile(r"\[ERS\]\s+Page render")
INTERACTIVE = re.compile(r"\[ERS\]\s+Interactive page render")
BOOK = re.compile(r"\[HOME\] Opening recent book: (.*)")
VERSION = re.compile(r"Starting CrossPoint version (.*)")
GENERATION = re.compile(r"Interactive page render \(generation (\d+)\)")


@dataclass(frozen=True)
class LogLine:
    """One parsed log line plus the render generation in effect when it arrived.

    The generation travels with the line so a caller can never be handed a line that
    belongs to an older render just because a newer render had started elsewhere in
    the same batch.
    """

    text: str
    generation: int


class FrameReader:
    """Byte-exact splitter for the log + screenshot stream.

    `SCREENSHOT_START:<n>\\n` announces exactly n raw bytes. Everything before a header
    is line oriented; the payload is sliced by n alone and must be followed by
    `SCREENSHOT_END`. `max_generation_seen` is a high-water mark updated by every parsed
    line, including the ones a caller discards, so a page turn can require a strictly
    newer render.
    """

    HEADER = b"SCREENSHOT_START:"
    END = b"SCREENSHOT_END"

    def __init__(self):
        self.buffer = bytearray()
        self.lines: deque[LogLine] = deque()
        self.frames: deque[bytes] = deque()
        self.errors: deque[str] = deque()
        self.bytes_fed = 0
        self.max_generation_seen = 0
        self._payload_size = -1
        self._payload = bytearray()

    # -- input ---------------------------------------------------------------
    def feed(self, chunk: bytes) -> None:
        if not chunk:
            return
        self.bytes_fed += len(chunk)
        self.buffer.extend(chunk)
        self._consume()

    # -- parsing -------------------------------------------------------------
    def _push_line(self, text: str) -> None:
        if not text:
            return
        match = GENERATION.search(text)
        if match:
            self.max_generation_seen = max(self.max_generation_seen, int(match.group(1)))
        # Lines without their own generation belong to whatever render is in effect.
        self.lines.append(LogLine(text, self.max_generation_seen))

    def _drain_lines(self, limit: int) -> None:
        """Parse complete lines that end before `limit`, leaving the rest buffered."""
        while True:
            end = self.buffer.find(b"\n")
            if end < 0 or end > limit:
                return
            text = self.buffer[:end].decode("utf-8", errors="replace").rstrip("\r")
            del self.buffer[: end + 1]
            limit -= end + 1
            self._push_line(text)

    def _framing_error(self, message: str) -> None:
        self.errors.append(message)
        self._payload = bytearray()
        self._payload_size = -1

    def _consume(self) -> None:
        while True:
            if self._payload_size >= 0:
                need = self._payload_size - len(self._payload)
                if need > 0:
                    take = min(need, len(self.buffer))
                    self._payload.extend(self.buffer[:take])
                    del self.buffer[:take]
                    if len(self._payload) < self._payload_size:
                        return
                # Payload is complete. The marker has to start at this exact byte, but
                # give it time to arrive across chunks before judging it.
                if len(self.buffer) < len(self.END):
                    return
                if not self.buffer.startswith(self.END):
                    self._framing_error(
                        f"frame of {self._payload_size} declared bytes is not followed by SCREENSHOT_END "
                        f"(next bytes: {bytes(self.buffer[:16])!r})")
                    continue
                del self.buffer[: len(self.END)]
                self.frames.append(bytes(self._payload))
                self._payload = bytearray()
                self._payload_size = -1
                continue

            header = self.buffer.find(self.HEADER)
            if header < 0:
                # Consume every complete line; a partial line (possibly the start of a
                # split header) simply stays buffered until the rest arrives.
                self._drain_lines(len(self.buffer))
                return
            self._drain_lines(header)
            header = self.buffer.find(self.HEADER)
            if header != 0:
                return
            end = self.buffer.find(b"\n")
            if end < 0:
                return  # header still incomplete; wait for the rest
            raw = bytes(self.buffer[:end])
            del self.buffer[: end + 1]
            self._push_line(raw.decode("utf-8", errors="replace").rstrip("\r"))
            try:
                self._payload_size = int(raw[len(self.HEADER) :].strip())
            except ValueError:
                self._payload_size = -1

    # -- consumption ---------------------------------------------------------
    def take_line(self, predicate, above_generation: int | None = None) -> LogLine | None:
        """Match queued lines, gated on each line's own generation.

        A floor of N only accepts lines that arrived while generation N+1 or later was in
        effect, so a batch that mixes an old render's start and completion with a new
        render's start can never hand the old lines to the new turn.
        """
        while self.lines:
            line = self.lines.popleft()
            if above_generation is not None and line.generation <= above_generation:
                continue
            if predicate(line.text):
                return line
        return None

    def take_frame(self) -> bytes | None:
        return self.frames.popleft() if self.frames else None

    def discard_pending(self) -> None:
        """Drop queued lines, frames and errors; the generation high-water mark survives."""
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
        """Wait for the link to go quiet, then drop everything that arrived.

        A stream that never goes quiet is an error: better to record nothing than to
        attribute an unknown page to this turn.
        """
        started = time.monotonic()
        last_data = started
        while True:
            before = self.reader.bytes_fed
            self.pump(0.06)
            now = time.monotonic()
            if self.reader.bytes_fed != before:
                last_data = now
            elif now - last_data >= quiet:
                self.reader.discard_pending()
                return
            if now - started >= limit:
                raise RuntimeError(
                    f"settle timeout: stream still busy after {limit:.1f}s "
                    f"(no {quiet:.2f}s of quiet); refusing to record this page")

    def wait_for(self, predicate, timeout: float, description: str,
                 above_generation: int | None = None) -> LogLine:
        """Match only data that arrives after this call; old lines can never satisfy it."""
        deadline = time.monotonic() + timeout
        recent: deque[str] = deque(maxlen=20)
        while time.monotonic() < deadline:
            if self.reader.errors:
                raise RuntimeError(self.reader.errors.popleft())
            self.pump(0.2)
            line = self.reader.take_line(predicate, above_generation)
            if line is not None:
                return line
            while (extra := self.reader.take_line(lambda _text: True)) is not None:
                recent.append(extra.text)
        raise RuntimeError(f"timeout waiting for {description} (generation floor {above_generation}); "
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
        version = device.wait_for(lambda text: VERSION.search(text), 12, "firmware version")
        device.pump(4)
        device.send("CMD:INPUT:CONFIRM:TAP")
        book_line = device.wait_for(lambda text: BOOK.search(text) or "[SCT]" in text, 8, "book opening")
        device.pump(3)

        pages = []
        for index in range(args.pages):
            # Nothing parsed before this turn may satisfy it: settle() drops the queues
            # but keeps the generation high-water mark, which becomes the floor.
            device.settle()
            baseline = device.reader.max_generation_seen
            bytes_before = device.reader.bytes_fed
            device.send("CMD:INPUT:RIGHT:TAP")
            start = device.wait_for(lambda text: INTERACTIVE.search(text), 30, f"render start {index + 1}",
                                    above_generation=baseline)
            device.wait_for(lambda text: PAGE_RENDER.search(text), 30, f"page render {index + 1}",
                            above_generation=baseline)
            device.pump(args.settle)
            frame = device.screenshot()
            pages.append({
                "page": index + 1,
                "generation": start.generation,
                "generation_baseline": baseline,
                "bytes_before_turn": bytes_before,
                "bytes_after_capture": device.reader.bytes_fed,
                "captured_at_s": round(time.monotonic(), 3),
                "sha256": hashlib.sha256(frame).hexdigest(),
                "length": len(frame),
            })
            print(f"page {index + 1}: generation {pages[-1]['generation']} ({len(frame)} B) "
                  f"sha256={pages[-1]['sha256'][:16]}", flush=True)
        match = BOOK.search(book_line.text)
        return {
            "firmware": VERSION.search(version.text).group(1),
            "book": match.group(1) if match else book_line.text,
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
