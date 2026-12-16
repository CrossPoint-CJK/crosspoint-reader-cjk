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
if "if (validAttempt) {" not in body:
    print("page boundary is not gated on a valid read attempt", file=sys.stderr)
    raise SystemExit(1)
# A valid attempt that failed must still recover: its partial page is already released.
if "validAttempt = true;" not in body or body.count("validAttempt = true;") < 2:
    print("a valid read attempt is not recorded for the recovery point", file=sys.stderr)
    raise SystemExit(1)
# An out-of-range request is not a recovery point.
if "if (page < onDisk) {" not in body:
    print("out-of-range requests are not distinguished from valid attempts", file=sys.stderr)
    raise SystemExit(1)

# The reader retries once the rendered page (and its arena) is released.
activity = (root / "src" / "activities" / "reader" / "EpubReaderActivity.cpp").read_text(encoding="utf-8")
render_at = activity.index("renderContents(std::move(p), orientedMarginTop")
after_render = activity[render_at : render_at + 600]
if "OomSafeNet::rearmReservation();" not in after_render:
    print("no reserve retry after the rendered page is released", file=sys.stderr)
    raise SystemExit(1)

# Counter-proof: dropping the failure recovery point must fail the check.
fail_mutated = body.replace("if (validAttempt) {", "if (loaded) {", 1)
if fail_mutated == body or "if (validAttempt) {" in fail_mutated:
    print("mutation self-check could not apply", file=sys.stderr)
    raise SystemExit(1)
# Counter-proof: dropping the post-render retry must fail the check.
retry_mutated = activity.replace("    OomSafeNet::rearmReservation();\n    if (lock.isStale()) {", "    if (lock.isStale()) {", 1)
if retry_mutated == activity:
    print("mutation self-check: post-render retry could not be removed", file=sys.stderr)
    raise SystemExit(1)
if "OomSafeNet::rearmReservation();" in retry_mutated[retry_mutated.index("renderContents(std::move(p), orientedMarginTop"):][:600]:
    print("mutation self-check: post-render retry removal is not caught", file=sys.stderr)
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
