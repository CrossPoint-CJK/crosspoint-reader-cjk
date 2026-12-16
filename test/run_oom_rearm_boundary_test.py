#!/usr/bin/env python3
"""The reserve may only be rearmed outside the OomSafeNet critical section."""

import pathlib
import sys

root = pathlib.Path(__file__).resolve().parents[1]
source = (root / "lib" / "Epub" / "Epub" / "Section.cpp").read_text(encoding="utf-8")

start = source.index("std::unique_ptr<Page> Section::loadPage(")
end = source.index("\n}\n", start)
body = source[start:end]

if "OomSafeNet::CriticalSection criticalSection;" not in body:
    print("loadPage no longer guards page deserialization", file=sys.stderr)
    raise SystemExit(1)
if "OomSafeNet::rearmReservation();" not in body:
    print("loadPage does not rearm the reserve at its page boundary", file=sys.stderr)
    raise SystemExit(1)

# The rearm must sit after the critical-section scope closes, not inside it.
critical_start = body.index("OomSafeNet::CriticalSection criticalSection;")
rearm_at = body.index("OomSafeNet::rearmReservation();")
close_at = body.index("\n  }", critical_start)
if rearm_at < close_at:
    print("rearmReservation() is still inside the critical section (depth != 0 refuses it)", file=sys.stderr)
    raise SystemExit(1)

# Both page sources must reach the same boundary: the build page cannot return early.
if "return loadPageDuringBuild(page);" in body:
    print("build page returns before the page boundary", file=sys.stderr)
    raise SystemExit(1)
if "if (loaded) {" not in body:
    print("page boundary is not gated on a successfully loaded page", file=sys.stderr)
    raise SystemExit(1)

# Counter-proof: the pre-fix shape (rearm inside the critical section) must fail the check.
mutated = body.replace(
    "    OomSafeNet::CriticalSection criticalSection;",
    "    OomSafeNet::CriticalSection criticalSection;\n    OomSafeNet::rearmReservation();",
    1,
).replace("    OomSafeNet::rearmReservation();\n    if (firstLoad) {", "    if (firstLoad) {", 1)
if mutated == body or "OomSafeNet::rearmReservation();" not in mutated:
    print("mutation self-check could not apply", file=sys.stderr)
    raise SystemExit(1)
m_close = mutated.index("\n  }", mutated.index("OomSafeNet::CriticalSection criticalSection;"))
m_rearm = mutated.index("OomSafeNet::rearmReservation();")
if m_rearm > m_close:
    print("mutation self-check: an in-scope rearm would not be caught", file=sys.stderr)
    raise SystemExit(1)

print("OOM_REARM_BOUNDARY_OK")
