#!/usr/bin/env python3
"""Offline check of the serial framing used by the device pixel harness (T26 guard).

Feeds synthetic serial streams through FrameReader with several chunkings and asserts
that a screenshot payload comes back byte for byte even when it contains the marker
text, newlines, or a chunk boundary right at the marker.
"""

import importlib.util
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HARNESS = ROOT / "test" / "run_sd_font_pixel_regression.py"
FRAME_SIZE = 48000


def load_reader_class():
    spec = importlib.util.spec_from_file_location("sd_font_pixel_regression", HARNESS)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.FrameReader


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


def run_chunked(readers, frame: bytes, chunks: list[int]) -> None:
    data = stream(frame)
    reader = readers()
    offset = 0
    for size in chunks:
        reader.feed(data[offset:offset + size])
        offset += size
    reader.feed(data[offset:])
    got = []
    while (item := reader.next_frame()) is not None:
        got.append(item)
    if got != [frame]:
        raise AssertionError(f"chunking {chunks[:6]}: framed {len(got)} payload(s), "
                             f"first length {len(got[0]) if got else 0}")
    lines = []
    while (line := reader.next_line()) is not None:
        lines.append(line)
    if not any(line.startswith("SCREENSHOT_START:") for line in lines):
        raise AssertionError("marker line was swallowed")
    if not any(line == "SCREENSHOT_END" for line in lines):
        raise AssertionError("end marker was swallowed")
    if not any("Page render" in line for line in lines):
        raise AssertionError("line after the payload was lost")
    if "TEST_INPUT" in "".join(lines):
        raise AssertionError("payload bytes leaked into the line stream")


def main() -> None:
    readers = load_reader_class()
    frame = synthetic_frame()
    for chunks in ([len(stream(frame))], [1] * 40, [7] * 30, [len(b"SCREENSHOT_START:48000\n")],
                   [23, 5, 48000, 3], [100, 4096, 4096, 4096]):
        run_chunked(readers, frame, chunks)
        print(f"chunking {chunks[:6]}{'...' if len(chunks) > 6 else ''}: frame framed intact")

    # Two captures in a row must stay separate, and old frames must not be re-served.
    reader = readers()
    reader.feed(stream(frame))
    reader.feed(stream(bytes(FRAME_SIZE)))
    first = reader.next_frame()
    second = reader.next_frame()
    if first != frame or second != bytes(FRAME_SIZE) or reader.next_frame() is not None:
        raise AssertionError("consecutive captures were not kept separate")
    print("two consecutive captures: separated, not re-served")
    print("SERIAL_FRAME_FRAMING_OK")


if __name__ == "__main__":
    sys.exit(main())
