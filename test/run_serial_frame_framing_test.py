#!/usr/bin/env python3
"""Offline checks for the serial framing and page gating of the device pixel harness (T26).

Three boundary cases the device stream really produces, all of which used to give a wrong
answer, plus the generation floor and the busy-stream guard:

  * the header split across chunks, and the closing marker split across chunks;
  * a payload that contains the literal text `SCREENSHOT_END` (must be accepted as data);
  * a frame whose declared length is longer than the bytes sent (must be rejected);
  * a page render seen during settle() must raise the baseline, so an equally-old render
    can never satisfy the next turn;
  * a stream that never goes quiet must abort settle() instead of recording a sample.

Run: python3 test/run_serial_frame_framing_test.py
"""

import importlib.util
import sys
import time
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
    """Deterministic payload that also contains the closing marker text on purpose."""
    frame = bytearray((index * 37 + 11) & 0xFF for index in range(FRAME_SIZE))
    for offset, text in ((100, b"SCREENSHOT_START:"), (200, b"SCREENSHOT_END"), (300, b"\r\n\r\n"),
                         (1000, b"TEST_INPUT")):
        frame[offset:offset + len(text)] = text
    assert len(frame) == FRAME_SIZE
    return bytes(frame)


def stream(frame: bytes) -> bytes:
    return (b"[266] [INF] [MAIN] boot\n"
            b"SCREENSHOT_START:%d\n" % len(frame)
            + frame
            + b"SCREENSHOT_END\n"
            b"[300] [DBG] [ERS] Page render: total=520ms\n")


def feed_all(module, data: bytes, chunks: list[int]):
    reader = module.FrameReader()
    offset = 0
    for size in chunks:
        reader.feed(data[offset:offset + size])
        offset += size
    reader.feed(data[offset:])
    return reader


def check_accepted(module, label: str, data: bytes, chunks: list[int], frame: bytes) -> None:
    reader = feed_all(module, data, chunks)
    frames = []
    while (item := reader.take_frame()) is not None:
        frames.append(item)
    if frames != [frame]:
        raise AssertionError(f"{label}: framed {len(frames)} payload(s) "
                             f"(lengths {[len(f) for f in frames]})")
    if reader.errors:
        raise AssertionError(f"{label}: unexpected framing error {reader.errors[0]}")
    lines = []
    while (line := reader.take_line(lambda _text: True)) is not None:
        lines.append(line.text)
    if "[MAIN] boot" not in " ".join(lines):
        raise AssertionError(f"{label}: log line before the frame was lost")
    if not any("Page render" in line for line in lines):
        raise AssertionError(f"{label}: log line after the frame was lost")
    print(f"{label}: accepted, {len(frames[0])} bytes, markers kept as lines")


def check_marker_split(module) -> None:
    frame = synthetic_frame()
    data = stream(frame)
    header_end = len(b"[266] [INF] [MAIN] boot\nSCREENSHOT_START:48000\n")
    # Split inside the header text, one byte before the end marker, and inside the marker.
    chunks = [7, header_end - 7, len(frame) - 3, 5, 4]
    check_accepted(module, "header/marker split across chunks", data, chunks, frame)


def check_marker_inside_payload(module) -> None:
    frame = synthetic_frame()
    assert b"SCREENSHOT_END" in frame
    check_accepted(module, "literal SCREENSHOT_END inside the payload", stream(frame),
                   [len(stream(frame))], frame)


def check_short_frame(module) -> None:
    reader = module.FrameReader()
    reader.feed(b"SCREENSHOT_START:4\nABC")
    reader.feed(b"SCREENSHOT_END\n")
    if (frame := reader.take_frame()) is not None:
        raise AssertionError(f"short frame was accepted: {frame!r}")
    if not reader.errors:
        raise AssertionError("short frame produced no framing error")
    message = reader.errors.popleft()
    if "4" not in message or "SCREENSHOT_END" not in message:
        raise AssertionError(f"framing error does not explain the mismatch: {message}")
    print(f"short frame rejected: {message}")


def check_generation_floor(module) -> None:
    reader = module.FrameReader()
    reader.feed(b"[900] [DBG] [ERS] Interactive page render (generation 6)\n")
    baseline = reader.max_generation_seen
    if baseline != 6:
        raise AssertionError(f"baseline should be 6, got {baseline}")

    # A render left over from the previous turn must not satisfy the new one.
    reader.feed(b"[950] [DBG] [ERS] Page render: prewarm=1ms total=2ms\n")
    if reader.take_line(lambda text: module.PAGE_RENDER.search(text), above_generation=baseline) is not None:
        raise AssertionError("a stale page-render line satisfied the new turn")

    # settle() parses lines and drops them, but the high-water mark must still rise.
    reader.feed(b"[960] [DBG] [ERS] Interactive page render (generation 7)\n")
    reader.discard_pending()
    if reader.max_generation_seen != 7:
        raise AssertionError(f"settle must keep the generation 7 it saw, got {reader.max_generation_seen}")
    if (reader.take_line(lambda text: module.INTERACTIVE.search(text), above_generation=6)) is not None:
        raise AssertionError("a line discarded by settle was served later")

    # The new floor is 7, so only an even newer render may start the turn.
    reader.feed(b"[970] [DBG] [ERS] Page render: prewarm=1ms total=2ms\n")
    if reader.take_line(lambda text: module.PAGE_RENDER.search(text), above_generation=7) is not None:
        raise AssertionError("generation 7 page render should not satisfy a turn after baseline 7")
    reader.feed(b"[980] [DBG] [ERS] Interactive page render (generation 8)\n")
    start = reader.take_line(lambda text: module.INTERACTIVE.search(text), above_generation=7)
    if start is None or start.generation != 8:
        raise AssertionError("generation 8 did not unlock the turn")
    reader.feed(b"[990] [DBG] [ERS] Page render: prewarm=1ms total=3ms\n")
    if reader.take_line(lambda text: module.PAGE_RENDER.search(text), above_generation=7) is None:
        raise AssertionError("the fresh page render was not accepted")
    print("generation floor: stale renders rejected, settle() raises the baseline to the newest seen")


def check_batch_mixes_old_and_new(module) -> None:
    """One batch: old render start, old render completion, new render start.

    The old completion belongs to generation 7, so neither of the two waits may return it
    just because generation 8 is the highest value anywhere in the batch.
    """
    reader = module.FrameReader()
    reader.feed(b"[100] [DBG] [ERS] Interactive page render (generation 7)\n")
    baseline = reader.max_generation_seen
    reader.feed(b"[110] [DBG] [ERS] Interactive page render (generation 7)\n"
                b"[120] [DBG] [ERS] Page render: prewarm=1ms total=2ms\n"
                b"[130] [DBG] [ERS] Interactive page render (generation 8)\n")
    start = reader.take_line(lambda text: module.INTERACTIVE.search(text), above_generation=baseline)
    if start is None or start.generation != 8:
        raise AssertionError(f"the turn opened on generation {None if start is None else start.generation}")
    if (stale := reader.take_line(lambda text: module.PAGE_RENDER.search(text), above_generation=baseline)) is not None:
        raise AssertionError(f"the old completion line was credited to this turn: {stale.text!r}")
    reader.feed(b"[140] [DBG] [ERS] Page render: prewarm=1ms total=3ms\n")
    fresh = reader.take_line(lambda text: module.PAGE_RENDER.search(text), above_generation=baseline)
    if fresh is None or fresh.generation != 8:
        raise AssertionError("the new completion line was not accepted")
    print("mixed batch: old start/completion rejected, only the generation 8 lines open and close the turn")


def check_busy_stream(module) -> None:
    device = module.Device.__new__(module.Device)  # no serial port needed
    device.reader = module.FrameReader()

    def busy_pump(seconds):
        device.reader.feed(b"[1] [DBG] [ERS] still printing\n")

    device.pump = busy_pump
    started = time.monotonic()
    try:
        module.Device.settle(device, quiet=0.05, limit=0.2)
    except RuntimeError as error:
        if "busy" not in str(error):
            raise AssertionError(f"unexpected settle error: {error}")
        if time.monotonic() - started > 2.0:
            raise AssertionError("settle did not give up near its limit")
        print(f"busy stream refused: {error}")
        return
    raise AssertionError("settle() returned on a stream that never went quiet")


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
    check_marker_split(module)
    check_marker_inside_payload(module)
    check_short_frame(module)
    check_generation_floor(module)
    check_batch_mixes_old_and_new(module)
    check_busy_stream(module)
    check_frames_not_reused(module)
    print("SERIAL_FRAME_FRAMING_OK")


if __name__ == "__main__":
    sys.exit(main())
