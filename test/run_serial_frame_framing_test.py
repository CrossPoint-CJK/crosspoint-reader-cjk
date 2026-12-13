#!/usr/bin/env python3
"""Offline checks for the serial framing and page gating of the device pixel harness (T26).

Feeds synthetic serial streams through the harness' FrameReader and asserts:
  * a screenshot payload is framed byte for byte across awkward chunk boundaries,
    even when the payload itself contains the marker text or newlines;
  * a frame whose declared length is longer than the bytes actually sent fails
    loudly instead of swallowing the first byte of the closing marker;
  * log lines that arrived before a page turn can never satisfy that turn (the
    generation floor rejects them), which is what keeps a stale render from being
    credited to the next page.

Run: python3 test/run_serial_frame_framing_test.py
"""

import importlib.util
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HARNESS = ROOT / "test" / "run_sd_font_pixel_regression.py"
FRAME_SIZE = 48000


def load_harness():
    spec = importlib.util.spec_from_file_location("sd_font_pixel_regression", HARNESS)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def synthetic_frame() -> bytes:
    """Deterministic payload that also contains the marker text and newlines on purpose."""
    frame = bytearray((index * 37 + 11) & 0xFF for index in range(FRAME_SIZE))
    frame[100:117] = b"SCREENSHOT_START:"
    frame[200:213] = b"SCREENSHOT_END"
    frame[300:304] = b"\r\n\r\n"
    frame[1000:1010] = b"TEST_INPUT"
    return bytes(frame)


def stream(frame: bytes) -> bytes:
    return (b"[266] [INF] [MAIN] boot\n"
            b"SCREENSHOT_START:%d\n" % len(frame)
            + frame
            + b"SCREENSHOT_END\n"
            b"[300] [DBG] [ERS] Page render: total=520ms\n")


def check_framing(module, frame: bytes, chunks: list[int]) -> None:
    data = stream(frame)
    reader = module.FrameReader()
    offset = 0
    for size in chunks:
        reader.feed(data[offset:offset + size])
        offset += size
    reader.feed(data[offset:])

    frames = []
    while (item := reader.take_frame()) is not None:
        frames.append(item)
    if frames != [frame]:
        raise AssertionError(f"chunking {chunks[:6]}: framed {len(frames)} payload(s), "
                             f"first length {len(frames[0]) if frames else 0}")
    if reader.errors:
        raise AssertionError(f"chunking {chunks[:6]}: unexpected framing error {reader.errors[0]}")

    lines = []
    while (line := reader.take_line(lambda _line: True)) is not None:
        lines.append(line)
    if not any(line.startswith("SCREENSHOT_START:") for line in lines):
        raise AssertionError("marker line was swallowed")
    if not any(line == "SCREENSHOT_END" for line in lines):
        raise AssertionError("end marker was swallowed")
    if not any("Page render" in line for line in lines):
        raise AssertionError("line after the payload was lost")
    if "TEST_INPUT" in "".join(lines):
        raise AssertionError("payload bytes leaked into the line stream")


def check_short_frame(module) -> None:
    """Declared 4 bytes, only 'ABC' sent: must fail, must not return 'ABCS'."""
    reader = module.FrameReader()
    reader.feed(b"SCREENSHOT_START:4\nABC")
    reader.feed(b"SCREENSHOT_END\n")
    frame = reader.take_frame()
    if frame is not None:
        raise AssertionError(f"short frame was accepted: {frame!r}")
    if not reader.errors:
        raise AssertionError("short frame produced no framing error")
    message = reader.errors.popleft()
    if "truncated" not in message and "no closing marker" not in message:
        raise AssertionError(f"unclear framing error: {message}")
    if "3" not in message or "4" not in message:
        raise AssertionError(f"framing error does not report the byte counts: {message}")
    print(f"short frame rejected: {message}")


def check_stale_log_rejected(module) -> None:
    """A page-render line queued before the turn must not satisfy it."""
    reader = module.FrameReader()
    reader.feed(b"[900] [DBG] [ERS] Interactive page render (generation 7)\n"
                b"[999] [DBG] [ERS] Page render: prewarm=1ms total=2ms\n")
    baseline = 7  # the caller observed generation 7 before the turn
    if reader.take_line(lambda line: module.PAGE_RENDER.search(line), min_generation=baseline + 1) is not None:
        raise AssertionError("a stale page-render line satisfied the new turn")
    # Starting a render with a fresh generation is what unlocks the turn.
    reader.feed(b"[1000] [DBG] [ERS] Interactive page render (generation 8)\n")
    start = reader.take_line(lambda line: module.INTERACTIVE.search(line), min_generation=baseline + 1)
    if start is None or reader.generation != 8:
        raise AssertionError("fresh generation did not unlock the turn")
    reader.feed(b"[1100] [DBG] [ERS] Page render: prewarm=1ms total=3ms\n")
    if reader.take_line(lambda line: module.PAGE_RENDER.search(line)) is None:
        raise AssertionError("the fresh page render was not accepted")
    print("stale page-render line rejected; a render with a higher generation is accepted")


def check_frames_not_reused(module) -> None:
    frame = synthetic_frame()
    reader = module.FrameReader()
    reader.feed(stream(frame))
    reader.feed(stream(bytes(FRAME_SIZE)))
    first = reader.take_frame()
    second = reader.take_frame()
    if first != frame or second != bytes(FRAME_SIZE) or reader.take_frame() is not None:
        raise AssertionError("consecutive captures were not kept separate")
    reader.discard_pending()
    if reader.take_frame() is not None:
        raise AssertionError("discard_pending left a frame queued")
    print("two consecutive captures: separated, not re-served, discarded on demand")


def main() -> None:
    module = load_harness()
    frame = synthetic_frame()
    for chunks in ([len(stream(frame))], [1] * 40, [7] * 30, [len(b"SCREENSHOT_START:48000\n")],
                   [23, 5, 48000, 3], [100, 4096, 4096, 4096]):
        check_framing(module, frame, chunks)
        print(f"chunking {chunks[:6]}{'...' if len(chunks) > 6 else ''}: frame framed intact")
    check_short_frame(module)
    check_stale_log_rejected(module)
    check_frames_not_reused(module)
    print("SERIAL_FRAME_FRAMING_OK")


if __name__ == "__main__":
    sys.exit(main())
