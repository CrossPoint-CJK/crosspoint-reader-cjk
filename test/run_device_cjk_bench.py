#!/usr/bin/env python3
"""Measure interactive EPUB page turns on a reader running the device_test firmware."""

import argparse
import re
import statistics
import sys
import time
from collections import deque
from dataclasses import dataclass, field
from pathlib import Path

import serial


MEMORY = re.compile(
    r"\[MEM\]\s+Free: (\d+) bytes, Total: \d+ bytes, Min Free: (\d+) bytes, MaxAlloc: (\d+) bytes"
)
CLEAR_TO_DISPLAY = re.compile(r"\[GFX\] Time = (\d+) ms from clearScreen to displayBuffer")
RENDER = re.compile(r"\[ERS\]\s+Page render(?: \([^)]+\))?: .*?\btotal=(\d+)ms")


@dataclass
class Samples:
    renders: int = 0
    prewarm: int = 0
    mini_bitmap: int = 0
    codepoint_buffer: int = 0
    memory: list[tuple[int, int, int]] = field(default_factory=list)
    clear_times: list[int] = field(default_factory=list)
    totals: list[int] = field(default_factory=list)

    def record(self, line: str) -> None:
        if "[ERS] Interactive page render" in line:
            self.renders += 1
        elif "[ERS] SD font prewarm unavailable" in line:
            self.prewarm += 1
        elif "[SDCF] Failed to allocate mini bitmap" in line:
            self.mini_bitmap += 1
        elif "[SDCF] buildAdvanceTable: failed to allocate codepoint buffer" in line:
            self.codepoint_buffer += 1
        elif match := MEMORY.search(line):
            self.memory.append(tuple(map(int, match.groups())))
        elif match := CLEAR_TO_DISPLAY.search(line):
            self.clear_times.append(int(match[1]))
        elif match := RENDER.search(line):
            self.totals.append(int(match[1]))

    def markdown(self, pages: int, interval_ms: int, required: int) -> str:
        rows = [
            "# CJK page-turn benchmark (device_test)",
            "",
            f"`CMD:INPUT:RIGHT:TAP` × {pages}, {interval_ms} ms apart. Book opening excluded.",
            "",
            "| Metric | Value |",
            "| --- | ---: |",
            f"| Complete `total=` samples / required (60%) | {len(self.totals)} / {required} |",
            f"| Interactive page renders / requested turns | {self.renders} / {pages} |",
            f"| Prewarm unavailable / observed renders | {self.prewarm} / {self.renders} |",
            f"| MEM samples | {len(self.memory)} |",
        ]
        for index, label in enumerate(("Free", "Min Free", "MaxAlloc")):
            minimum = min((sample[index] for sample in self.memory), default="N/A")
            rows.append(f"| MEM {label} minimum (bytes) | {minimum} |")
        for label, values in (
            ("Page render total", self.totals),
            ("clearScreen to displayBuffer", self.clear_times),
        ):
            rows.append(f"| {label} samples | {len(values)} |")
            rows.append(f"| {label} median (ms) | {statistics.median(values) if values else 'N/A'} |")
            rows.append(f"| {label} maximum (ms) | {max(values, default='N/A')} |")
        rows.append(f"| SDCF mini bitmap allocation failures | {self.mini_bitmap} |")
        rows.append(f"| SDCF codepoint buffer allocation failures | {self.codepoint_buffer} |")
        return "\n".join(rows) + "\n"


def capture(port: serial.Serial, args: argparse.Namespace) -> Samples:
    tail = deque(maxlen=40)
    samples = Samples()
    pending = bytearray()

    def fail(message: str) -> None:
        if pending:
            tail.append(pending.decode("utf-8", errors="replace"))
        raise RuntimeError(message + " Last 40 lines:\n" + "\n".join(tail))

    def read_for(seconds: float, markers: tuple[str, ...] = (), *, measure: bool = False) -> bool:
        found = False
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            pending.extend(port.read(port.in_waiting or 1))
            while (end := pending.find(b"\n")) >= 0:
                line = pending[:end].decode("utf-8", errors="replace").rstrip("\r")
                del pending[: end + 1]
                tail.append(line)
                if measure:
                    samples.record(line)
                elif any(marker in line for marker in markers):
                    found = True
        return found

    if args.reset:
        port.setDTR(False)
        port.setRTS(True)
        time.sleep(0.12)
        port.setRTS(False)
        if not read_for(6, ("ESP-ROM:esp32c3", "Hardware detect: X4")):
            fail("Reset not confirmed: no ESP32-C3 or X4 boot marker.")
        read_for(3)
    else:
        read_for(5)
    if args.open_book:
        port.write(b"CMD:INPUT:CONFIRM:TAP\n")
        if not read_for(5, ("[ERS]", "[SCT]")):
            fail("Book opening not confirmed: no [ERS] or [SCT] log. Select an EPUB on Home.")
    interval = args.inter_key_ms / 1000
    for page in range(args.pages):
        port.write(b"CMD:INPUT:RIGHT:TAP\n")
        read_for(interval if page + 1 < args.pages else max(interval, 5), measure=True)
    required = required_samples(args.pages)
    if len(samples.totals) < required:
        fail(
            f"Not enough complete page renders: {len(samples.totals)} of {args.pages} turns reported "
            f"`total=`, need {required} (60%). {samples.renders} render(s) started. "
            "A stale turn (next key before the page finished) never prints total=; "
            "raise --inter-key-ms above the single-page render time."
        )
    return samples


def required_samples(pages: int) -> int:
    return (pages * 3 + 4) // 5  # ceil(60% of the requested turns)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default="/dev/ttyACM0", help="USB serial port (default: /dev/ttyACM0)")
    parser.add_argument("--pages", type=int, default=20, help="number of RIGHT taps (default: 20)")
    parser.add_argument(
        "--inter-key-ms", type=int, default=6500,
        help="time between taps in ms (default: 6500); must exceed the single-page render time "
             "(baseline 4.7-6.3 s) or the next key makes the render stale and no total= is printed",
    )
    parser.add_argument("--out", type=Path, help="Markdown output path (default: stdout)")
    parser.add_argument(
        "--reset", action=argparse.BooleanOptionalAction, default=True,
        help="reset the device via DTR/RTS (default); use --no-reset to keep the current session",
    )
    parser.add_argument(
        "--open-book", action=argparse.BooleanOptionalAction, default=True,
        help="open the selected book from Home (default); use --no-reset --no-open-book if already reading",
    )
    args = parser.parse_args()
    if args.pages <= 0 or args.inter_key_ms <= 0:
        parser.error("--pages and --inter-key-ms must be positive")
    try:
        with serial.Serial(args.port, 115200, timeout=0.05, write_timeout=2) as port:
            samples = capture(port, args)
    except (OSError, RuntimeError) as error:
        print(f"Benchmark failed on {args.port}: {error}", file=sys.stderr)
        return 1

    report = samples.markdown(args.pages, args.inter_key_ms, required_samples(args.pages))
    if args.out is None:
        sys.stdout.write(report)
    else:
        try:
            args.out.write_text(report, encoding="utf-8")
        except OSError as error:
            print(f"Cannot write report to {args.out}: {error}", file=sys.stderr)
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
