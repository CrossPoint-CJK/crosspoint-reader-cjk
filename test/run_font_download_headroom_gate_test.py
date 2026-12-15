#!/usr/bin/env python3

import pathlib
import re
import subprocess
import tempfile

import shutil


root = pathlib.Path(__file__).resolve().parents[1]
source = root / "src" / "activities" / "settings" / "FontDownloadActivity.cpp"
gate = root / "src" / "network" / "NetHeadroom.h"

activity = source.read_text(encoding="utf-8")
headroom = gate.read_text(encoding="utf-8")

required = [
    '#include "network/NetHeadroom.h"',
    "ESP.getFreeHeap() >= NET_TLS_MIN_FREE_BYTES",
    "ESP.getMaxAllocHeap() >= NET_TLS_MIN_MAX_ALLOC_BYTES",
]
for needle in required:
    if needle not in activity:
        raise SystemExit(f"font download gate is not tied to NetHeadroom: {needle}")

if re.search(r"MIN_NETWORK_(FREE_HEAP|MAX_ALLOC)_BYTES", activity) or "32 * 1024" in activity or "21 * 1024" in activity:
    raise SystemExit("font download keeps its own heap threshold next to NetHeadroom")

free = int(re.search(r"NET_TLS_MIN_FREE_BYTES = (\d+)", headroom).group(1))
maxalloc = int(re.search(r"NET_TLS_MIN_MAX_ALLOC_BYTES = (\d+)", headroom).group(1))
if free != 34000 or maxalloc != 21492:
    raise SystemExit(f"NetHeadroom constants changed: {free}/{maxalloc}")

# Counter-proof: putting the old 32 KiB number back must fail the same check.
mutated = activity.replace(
    "ESP.getFreeHeap() >= NET_TLS_MIN_FREE_BYTES", "ESP.getFreeHeap() >= 32 * 1024", 1
)
if mutated == activity:
    raise SystemExit("mutation self-check could not apply")
if not re.search(r"MIN_NETWORK_(FREE_HEAP|MAX_ALLOC)_BYTES", mutated) and "32 * 1024" not in mutated:
    raise SystemExit("mutation self-check: 32768 slip would not be caught")

print("FONT_DOWNLOAD_HEADROOM_GATE_OK")
