#!/usr/bin/env python3
"""The layout pass must expose per-stage heap and retained-capacity telemetry."""

import pathlib
import re
import sys

root = pathlib.Path(__file__).resolve().parents[1]
source = (root / "lib" / "Epub" / "Epub" / "ParsedText.cpp").read_text(encoding="utf-8")

stages = ["enter", "after-sdfont-ready", "after-linebreaks", "after-lines", "exit"]
for stage in stages:
    if f'layLog("{stage}")' not in source:
        print(f"layout trace is missing stage {stage}", file=sys.stderr)
        raise SystemExit(1)
if 'LOG_INF("LAY", "stage=dp-tables' not in source:
    print("layout trace does not report the DP tables", file=sys.stderr)
    raise SystemExit(1)

# Every log line must carry free and maxAlloc, and the per-object capacities that outlive the call.
required_fields = ["free=%u", "maxAlloc=%u", "arena=%u", "off=%u", "len=%u", "sty=%u", "flg=%u", "scratch=%u"]
for field in required_fields:
    if field not in source:
        print(f"layout trace does not report {field}", file=sys.stderr)
        raise SystemExit(1)

# Counter-proof: a trace without the exit stage would hide exactly what this task measures.
mutated = source.replace('layLog("exit");', "", 1)
if mutated == source:
    print("mutation self-check could not apply", file=sys.stderr)
    raise SystemExit(1)
if all(f'layLog("{stage}")' in mutated for stage in stages):
    print("mutation self-check: dropping the exit stage is not caught", file=sys.stderr)
    raise SystemExit(1)

print("LAYOUT_MEMORY_TRACE_OK")
