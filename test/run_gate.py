#!/usr/bin/env python3
"""Repository gate: generated prerequisites, formatting, host suites, mechanical checks, diff check, firmware build.

Run `python3 test/run_gate.py` before merging; `--fast` skips the firmware build for a per-task worktree check.
Exit code is 0 only when every stage passes.
"""

import argparse
import os
import shutil
import signal
import subprocess
import sys
import time
from contextlib import contextmanager
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GATE_TESTS = ROOT / "test" / "gate_tests.txt"
CXX_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx"}
TAIL_LINES = 40
BUILD_LOCK_TIMEOUT = 45 * 60


def run(cmd, cwd=ROOT):
    """Run a command in the checkout and return (exit code, combined output)."""
    try:
        completed = subprocess.run(
            [str(part) for part in cmd],
            cwd=str(cwd),
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
        )
    except OSError as error:
        return 127, f"failed to execute {cmd[0]}: {error}"
    return completed.returncode, completed.stdout or ""


def tail(text, lines=TAIL_LINES):
    rows = (text or "").rstrip("\n").splitlines()
    return "\n".join(rows[-lines:])


def main_checkout_root():
    """Return the main checkout root, derived from the shared git directory."""
    code, out = run(["git", "rev-parse", "--git-common-dir"])
    if code != 0:
        return None
    common_dir = Path(out.strip())
    if not common_dir.is_absolute():
        common_dir = (ROOT / common_dir).resolve()
    return common_dir.parent


def gate_suites():
    """Return the suite file names listed in test/gate_tests.txt."""
    names = []
    for line in GATE_TESTS.read_text(encoding="utf-8").splitlines():
        name = line.split("#", 1)[0].strip()
        if name:
            names.append(name)
    return names


def stage_generated_prerequisites():
    """Generate ignored prerequisites: i18n tables and embedded web assets."""
    for script in ("scripts/gen_i18n.py", "scripts/build_html.py"):
        code, out = run([sys.executable, script])
        if code != 0:
            return False, f"{script} exited {code}\n{tail(out)}"
        print(f"  ok   {script}")
    return True, ""


def stage_clang_format():
    """Check staged, unstaged and untracked C/C++ files without editing them."""
    files = set()
    for cmd in (["git", "diff", "--name-only", "-z", "HEAD"], ["git", "ls-files", "-o", "--exclude-standard", "-z"]):
        code, out = run(cmd)
        if code != 0:
            return False, f"{' '.join(cmd)} exited {code}\n{tail(out)}"
        files.update(path for path in out.split("\0") if path)
    changed = sorted(
        path for path in files if Path(path).suffix.lower() in CXX_SUFFIXES and (ROOT / path).is_file()
    )
    if not changed:
        print("  skip no changed C/C++ files")
        return True, ""

    executable = shutil.which("clang-format")
    if executable is None:
        return False, (
            "clang-format not found in PATH; install clang-format 21+ "
            "(see AGENTS.md section 3) or add it to PATH"
        )
    for path in changed:
        code, out = run([executable, "--dry-run", "--Werror", "--", path])
        if code != 0:
            return False, f"clang-format --dry-run --Werror -- {path} exited {code}\n{tail(out)}"
    print(f"  checked {len(changed)} file(s) with {executable}")
    return True, ""


def stage_host_tests():
    """Run every host contract suite listed in test/gate_tests.txt."""
    names = gate_suites()
    if not names:
        return False, "test/gate_tests.txt lists no suites"

    missing = [name for name in names if not (ROOT / "test" / name).is_file()]
    if missing:
        return False, "missing suite file(s) under test/:\n" + "\n".join(f"  {name}" for name in missing)

    failures = []
    for name in names:
        code, out = run([sys.executable, "test/" + name])
        if code == 0:
            print(f"  ok   {name}")
        else:
            print(f"  FAIL {name} (exit {code})")
            failures.append((name, out))
    if failures:
        blocks = [
            f"---- {name} (last {TAIL_LINES} lines) ----\n{tail(out)}" for name, out in failures
        ]
        return False, "\n".join(blocks)
    print(f"  {len(names)} suite(s) passed")
    return True, ""


def stage_repo_checks():
    """Run every mechanical repository check script."""
    scripts_dir = ROOT / "scripts"
    scripts = sorted(scripts_dir.glob("check_*.py")) + sorted(scripts_dir.glob("validate_*.py"))
    if not scripts:
        return False, "no scripts/check_*.py or scripts/validate_*.py found"

    failures = []
    for script in scripts:
        relative = script.relative_to(ROOT).as_posix()
        code, out = run([sys.executable, relative])
        if code == 0:
            print(f"  ok   {relative}")
        else:
            print(f"  FAIL {relative} (exit {code})")
            failures.append((relative, out))
    if failures:
        blocks = [f"---- {name} (last {TAIL_LINES} lines) ----\n{tail(out)}" for name, out in failures]
        return False, "\n".join(blocks)
    print(f"  {len(scripts)} script(s) passed")
    return True, ""


def stage_diff_check():
    """Reject whitespace errors and conflict markers in staged and unstaged diffs."""
    failures = []
    for cmd in (["git", "diff", "--check", "--cached"], ["git", "diff", "--check"]):
        code, out = run(cmd)
        if code != 0:
            failures.append(f"{' '.join(cmd)} exited {code}\n{tail(out)}")
    return not failures, "\n".join(failures)


def resolve_pio():
    """Resolve the pio executable: PLATFORMIO, PATH, then the main checkout .venv."""
    notes = []
    candidates = []
    if os.environ.get("PLATFORMIO"):
        candidates.append(("PLATFORMIO", Path(os.environ["PLATFORMIO"]).expanduser()))
    if shutil.which("pio"):
        candidates.append(("PATH", Path(shutil.which("pio"))))
    main_root = main_checkout_root()
    if main_root is not None:
        candidates.append(("main checkout .venv", main_root / ".venv" / "bin" / "pio"))

    seen = set()
    for source, path in candidates:
        key = os.path.realpath(str(path))
        if key in seen:
            continue
        seen.add(key)
        if path.is_file() and os.access(str(path), os.X_OK):
            return str(path), source, notes
        notes.append(f"{source}: {path} (not an executable file)")
    return None, None, notes


@contextmanager
def firmware_build_lock():
    """Serialize PlatformIO's shared core rebuild across worktrees, not the host checks."""
    try:
        import fcntl
    except ImportError:
        print("[warn] firmware-build: fcntl unavailable; building without a shared lock", flush=True)
        yield
        return

    cache = Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache")
    path = cache / "crosspoint" / "gate-build.lock"
    path.parent.mkdir(parents=True, exist_ok=True)

    def timeout(signum, frame):
        raise TimeoutError(f"timed out after {BUILD_LOCK_TIMEOUT}s waiting for {path}")

    with path.open("a") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            print(f"[wait] firmware-build: another worktree is building ({path})", flush=True)
            previous = signal.signal(signal.SIGALRM, timeout)
            try:
                signal.alarm(BUILD_LOCK_TIMEOUT)
                fcntl.flock(lock, fcntl.LOCK_EX)
            finally:
                signal.alarm(0)
                signal.signal(signal.SIGALRM, previous)
        yield


def stage_firmware_build():
    """Build the default ESP32-C3 firmware environment."""
    executable, source, notes = resolve_pio()
    if executable is None:
        lines = ["pio not found; probed:"]
        lines.extend(f"  {note}" for note in notes)
        lines.append(
            "set PLATFORMIO to the pio executable, put pio on PATH, "
            "or install it at <main checkout>/.venv/bin/pio; --fast skips the build"
        )
        return False, "\n".join(lines)

    print(f"  using pio from {source}: {executable}")
    try:
        with firmware_build_lock():
            code, out = run([executable, "run", "-e", "default"])
    except OSError as error:
        return False, f"firmware build lock failed: {error}"
    if code != 0:
        return False, f"pio run -e default exited {code}\n{tail(out)}"
    return True, ""


def main(argv=None):
    parser = argparse.ArgumentParser(description="Run the repository gate.")
    parser.add_argument("--fast", action="store_true", help="skip the pio run -e default firmware build")
    args = parser.parse_args(argv)

    stages = [
        ("generated-prerequisites", stage_generated_prerequisites),
        ("clang-format", stage_clang_format),
        ("host-tests", stage_host_tests),
        ("repo-checks", stage_repo_checks),
        ("diff-check", stage_diff_check),
    ]
    if not args.fast:
        stages.append(("firmware-build", stage_firmware_build))

    mode = "fast" if args.fast else "full"
    print(f"== gate ({mode}) in {ROOT}", flush=True)

    failed = []
    for name, stage in stages:
        started = time.monotonic()
        passed, detail = stage()
        elapsed = time.monotonic() - started
        if passed:
            print(f"[ok] {name} ({elapsed:.1f}s)", flush=True)
        else:
            print(f"[fail] {name} ({elapsed:.1f}s)", flush=True)
            if detail:
                print(detail, flush=True)
            failed.append(name)

    if args.fast:
        print("[skip] firmware-build (--fast)", flush=True)

    if failed:
        print(f"[gate] {len(failed)} of {len(stages)} stage(s) failed: {', '.join(failed)}", flush=True)
        return 1
    print(f"[gate] {len(stages)} stage(s) passed", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
