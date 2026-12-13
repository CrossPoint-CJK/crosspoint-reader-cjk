#!/usr/bin/env python3
"""Run real gates in two miniature checkouts sharing one fake PlatformIO cache."""

import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path


GATE = Path(__file__).with_name("run_gate.py")
WAIT = "[wait] firmware-build: another worktree is building"
BUILD_SECONDS = 0.6


def checkout(root: Path) -> Path:
    (root / "test").mkdir(parents=True)
    (root / "scripts").mkdir()
    shutil.copy(GATE, root / "test")
    for name in ("scripts/gen_i18n.py", "scripts/build_html.py", "scripts/check_fixture.py", "test/run_fixture.py"):
        (root / name).touch()
    (root / "test/gate_tests.txt").write_text("run_fixture.py\n", encoding="utf-8")
    subprocess.run(["git", "init", "-q"], cwd=root, check=True)
    git = ["git", "-c", "user.name=Test", "-c", "user.email=test@example.org"]
    subprocess.run(
        [*git, "commit", "-q", "--allow-empty", "--no-gpg-sign", "-m", "Fixture"],
        cwd=root,
        check=True,
    )
    return root


def main() -> None:
    if importlib.util.find_spec("fcntl") is None:
        print("No POSIX flock; the gate warns and runs PlatformIO without locking.")
        return
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        pio = root / "pio"
        pio.write_text(
            "#!/usr/bin/env python3\n"
            "import sys, time\n"
            "from pathlib import Path\n"
            "assert sys.argv[1:] == ['run', '-e', 'default']\n"
            "start = time.monotonic()\n"
            f"time.sleep({BUILD_SECONDS})\n"
            "Path('interval').write_text(f'{start} {time.monotonic()}')\n",
            encoding="utf-8",
        )
        pio.chmod(0o755)
        env = dict(os.environ, PLATFORMIO=str(pio), XDG_CACHE_HOME=str(root / "cache"))
        trees = [checkout(root / name) for name in ("a", "b")]
        for count in (1, 2):
            started = time.monotonic()
            processes = [
                subprocess.Popen(
                    [sys.executable, "test/run_gate.py"],
                    cwd=tree,
                    env=env,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    text=True,
                )
                for tree in trees[:count]
            ]
            outputs = [process.communicate(timeout=15)[0] for process in processes]
            elapsed = time.monotonic() - started
            if any(process.returncode for process in processes):
                raise AssertionError(outputs)
            if not (root / "cache/crosspoint/gate-build.lock").is_file():
                raise AssertionError("Missing shared lock under XDG_CACHE_HOME")
            waits = sum(output.count(WAIT) for output in outputs)
            intervals = sorted(tuple(map(float, (tree / "interval").read_text().split())) for tree in trees[:count])
            if waits != count - 1 or elapsed < count * BUILD_SECONDS:
                raise AssertionError((elapsed, waits, outputs))
            if count == 2 and intervals[0][1] > intervals[1][0]:
                raise AssertionError(f"Overlapping pio runs: {intervals}")
            print(f"{count} gate(s): {elapsed:.3f}s, fake pio {BUILD_SECONDS}s each, [wait] × {waits}, no overlap")


if __name__ == "__main__":
    main()
