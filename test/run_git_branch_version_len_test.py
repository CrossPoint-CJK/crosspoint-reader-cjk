#!/usr/bin/env python3
"""Check the development version against esp_app_desc_t.version[32]."""

import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "git_branch.py"
PREFIX = "0.4.2-dev+"


def main() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        repo = Path(tmp)
        (repo / "scripts").mkdir()
        script = shutil.copy(SCRIPT, repo / "scripts")
        (repo / "platformio.ini").write_text("[crosspoint]\nversion = 0.4.2\n", encoding="utf-8")
        subprocess.run(["git", "init", "-q", "-b", "initial"], cwd=repo, check=True)
        git = ["git", "-c", "user.name=Test", "-c", "user.email=test@example.org"]
        subprocess.run(
            [*git, "commit", "-q", "--no-gpg-sign", "--allow-empty", "-m", "Initial commit"],
            cwd=repo,
            check=True,
        )

        for branch, kept in (
            ("fix/short", "fix/short"),
            ("a" * 21, "a" * 21),
            ("chore/T2-drop-20px-bitmaps", "chore/T2-drop-20px-bi"),
            ("fix/字形", "fix/字形"),
            ("fix/" + "字" * 6, "fix/" + "字" * 5),
        ):
            subprocess.run(["git", "branch", "-m", branch], cwd=repo, check=True)
            output = subprocess.check_output([sys.executable, "-X", "utf8", script], cwd=repo, encoding="utf-8")
            version = PREFIX + kept
            lines = [f"CrossPoint build version: {version}"]
            if branch != kept:
                lines.insert(0, f"INFO [git_branch.py]: version truncated to {version}")
            size = len(version.encode("utf-8"))
            if output.splitlines() != lines or size > 31:
                raise AssertionError(f"{branch}: expected {lines}, got {output!r}")
            print(f"{version} ({size} bytes)")


if __name__ == "__main__":
    main()
