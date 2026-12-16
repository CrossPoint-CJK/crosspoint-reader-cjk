#!/usr/bin/env python3
"""CMD:OPEN:<path> must reuse the normal book-open entry, not a private copy.

The serial test command exists so a remote test can reach the reader (and its embedded
images) without button navigation. It must call the same ActivityManager::goToReader the
home screen and file browser call, and it must report failure on the wire.
"""

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MAIN = (ROOT / "src" / "main.cpp").read_text(encoding="utf-8")

failures: list[str] = []


def require(needle: str, where: str) -> None:
    if needle not in MAIN:
        failures.append(f"{where}: missing {needle!r}")


require('cmd.startsWith("OPEN:")', "main.cpp")
require('activityManager.goToReader(std::string(path.c_str()));', "main.cpp")
require('logSerial.printf("OPEN_FAIL:%s\\n", path.c_str());', "main.cpp")

# The command must live in the test-only branch, next to READ:, and must not build a
# reader itself (that would be a second open path).
test_branch = MAIN.index("#ifdef ENABLE_SERIAL_INPUT_TEST")
read_branch = MAIN.index('cmd.startsWith("READ:")', test_branch)
open_branch = MAIN.index('cmd.startsWith("OPEN:")', test_branch)
if open_branch < read_branch:
    failures.append("main.cpp: OPEN: must be handled in the ENABLE_SERIAL_INPUT_TEST branch after READ:")
if "make_unique<EpubReaderActivity>" in MAIN[open_branch : open_branch + 500]:
    failures.append("main.cpp: OPEN: must not construct a reader directly")

if failures:
    for failure in failures:
        print(f"FAIL: {failure}", file=sys.stderr)
    sys.exit(1)

print("SERIAL_OPEN_COMMAND_OK")
