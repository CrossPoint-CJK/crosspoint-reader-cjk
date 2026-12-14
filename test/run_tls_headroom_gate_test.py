#!/usr/bin/env python3
"""Guards the TLS heap gate and the pre-TLS heap instrumentation (T27).

Two kinds of evidence:
  * host: the floor predicate is compiled from the real header and exercised at the
    boundaries, so a relaxed constant or an inverted comparison fails here;
  * structure: the gate has to run *before* any TLS entry point in HttpDownloader, its
    refusal has to log and return without allocating, and both network flows must emit
    the phase samples. A mutation self-check proves these assertions bite: a copy of
    HttpDownloader.cpp with the gate replaced by `true` must fail them.
"""

import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "src" / "network" / "NetHeadroom.h"
DOWNLOADER = ROOT / "src" / "network" / "HttpDownloader.cpp"
FONT = ROOT / "src" / "activities" / "settings" / "FontDownloadActivity.cpp"
OTA = ROOT / "src" / "activities" / "settings" / "OtaUpdateActivity.cpp"
OTA_UPDATER = ROOT / "src" / "network" / "OtaUpdater.cpp"
HOST_TEST = ROOT / "test" / "tls_headroom" / "HeadroomGateTest.cpp"

PHASES = {
    FONT: ["fd-begin", "fd-before-sta", "fd-after-release", "fd-before-tls", "fd-done"],
    OTA: ["ota-after-release", "ota-before-tls", "ota-done"],
}
ALLOCATION_CALLS = ("new ", "new(", "std::string", "reserve(", "malloc(", "calloc(", "realloc(")


def run_host_test(compiler: str) -> list[str]:
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / "HeadroomGateTest"
        build = subprocess.run(
            [compiler, "-std=c++20", "-Wall", "-Wextra", f"-I{ROOT / 'src'}", str(HOST_TEST), "-o", str(binary)],
            cwd=ROOT, text=True, capture_output=True)
        if build.returncode != 0:
            return [f"host build failed:\n{build.stdout}{build.stderr}"]
        result = subprocess.run([str(binary)], cwd=ROOT, text=True, capture_output=True)
        print(result.stdout.strip())
        if result.returncode != 0:
            return [f"host predicate test failed:\n{result.stdout}{result.stderr}"]
    return []


def function_body(text: str, signature: str) -> str:
    start = text.find(signature)
    if start < 0:
        raise AssertionError(f"missing function: {signature}")
    depth = 0
    for index in range(start, len(text)):
        if text[index] == "{":
            depth += 1
        elif text[index] == "}":
            depth -= 1
            if depth == 0:
                return text[start : index + 1]
    raise AssertionError(f"unbalanced function: {signature}")


def check_structure(downloader: str, font: str, ota: str, ota_updater: str) -> list[str]:
    failures = []
    try:
        gate = function_body(downloader, "bool ensureTlsHeadroom()")
        wolf = function_body(downloader, "HttpDownloader::DownloadError runGetWolf(")
        plain = function_body(downloader, "HttpDownloader::DownloadError runGet(")
    except AssertionError as error:
        return [str(error)]
    if "tlsHeadroomSufficient(headroom)" not in gate:
        failures.append("ensureTlsHeadroom() does not use the shared predicate")
    if 'LOG_ERR("NET", "tls headroom insufficient' not in gate:
        failures.append("ensureTlsHeadroom() does not log the [NET] tls headroom insufficient line")
    if "return false;" not in gate or "return true;" not in gate:
        failures.append("ensureTlsHeadroom() does not return a decision")
    for call in ALLOCATION_CALLS:
        if call in gate:
            failures.append(f"ensureTlsHeadroom() allocates ({call.strip()}) on the failure path")

    if "ensureTlsHeadroom()" not in wolf:
        failures.append("runGetWolf() never checks the TLS headroom")
    elif wolf.index("ensureTlsHeadroom()") > wolf.index("part.begin("):
        failures.append("runGetWolf() checks the headroom after it starts TLS")

    if "ensureTlsHeadroom()" not in plain:
        failures.append("runGet() never checks the TLS headroom for https")
    elif plain.index("ensureTlsHeadroom()") > plain.index("esp_http_client_init("):
        failures.append("runGet() allocates the client before checking the headroom")

    for path, phases in PHASES.items():
        content = font if path is FONT else ota
        for phase in phases:
            if f'logHeapPoint("{phase}")' not in content:
                failures.append(f"{path.name}: missing heap phase {phase}")
    if "MAX_MANIFEST_BYTES, \"fd\")" not in font or "file.size, \"fd\")" not in font:
        failures.append("FontDownloadActivity never requests the fd-first-body sample")
    if '"ota");' not in ota_updater:
        failures.append("OtaUpdater never requests the ota-first-body sample")
    if '"%s-first-body free=%u max=%u maxAlloc=%u"' not in downloader:
        failures.append("HttpDownloader does not emit the <phase>-first-body sample format")
    if 'LOG_INF("HEAP"' not in downloader or 'logHeapPoint' not in downloader:
        failures.append("HttpDownloader does not print the [HEAP] phase samples")
    return failures


def check_mutation(downloader_text: str) -> list[str]:
    """The structure checks must fail on a copy whose gate is forced open."""
    broken = downloader_text.replace("if (!ensureTlsHeadroom()) return HttpDownloader::HTTP_ERROR;",
                                     "if (false) return HttpDownloader::HTTP_ERROR;")
    if broken == downloader_text:
        return ["mutation self-check could not find the gate call to disable"]
    if not check_structure(broken, FONT.read_text(encoding="utf-8"),
                           OTA.read_text(encoding="utf-8"), OTA_UPDATER.read_text(encoding="utf-8")):
        return ["mutation self-check passed with the gate disabled; the assertions do not bite"]
    print("mutation self-check: disabling the gate call is caught")
    return []


def check_always_true_predicate(compiler: str) -> list[str]:
    """A predicate that always allows the handshake must make the host test fail."""
    with tempfile.TemporaryDirectory() as tmp:
        shadow = Path(tmp) / "network" / "NetHeadroom.h"
        shadow.parent.mkdir(parents=True)
        shadow.write_text(HEADER.read_text(encoding="utf-8").replace(
            "  return headroom.freeBytes >= NET_TLS_MIN_FREE_BYTES && headroom.maxAllocBytes >= NET_TLS_MIN_ALLOC_BYTES;",
            "  return true;").replace(
            "  return headroom.freeBytes >= NET_TLS_MIN_FREE_BYTES && headroom.maxAllocBytes >= NET_TLS_MIN_MAX_ALLOC_BYTES;",
            "  return true;"), encoding="utf-8")
        binary = Path(tmp) / "HeadroomGateTest"
        build = subprocess.run(
            [compiler, "-std=c++20", f"-I{tmp}", f"-I{ROOT / 'src'}", str(HOST_TEST), "-o", str(binary)],
            cwd=ROOT, text=True, capture_output=True)
        if build.returncode != 0:
            return [f"mutation build failed:\n{build.stdout}{build.stderr}"]
        result = subprocess.run([str(binary)], cwd=ROOT, text=True, capture_output=True)
        if result.returncode == 0:
            return ["an always-true headroom predicate still passed the host test; the floor is not enforced"]
    print("mutation self-check: an always-true predicate is caught")
    return []


def main() -> int:
    compiler = next((name for name in ("g++", "clang++", "c++")
                     if subprocess.run(["sh", "-c", f"command -v {name}"], capture_output=True).returncode == 0), None)
    if compiler is None:
        print("No host C++ compiler found; run the PlatformIO firmware build instead", file=sys.stderr)
        return 1

    failures = run_host_test(compiler)
    downloader_text = DOWNLOADER.read_text(encoding="utf-8")
    failures += check_structure(
        downloader_text,
        FONT.read_text(encoding="utf-8"),
        OTA.read_text(encoding="utf-8"),
        OTA_UPDATER.read_text(encoding="utf-8"),
    )
    if not failures:
        failures += check_mutation(downloader_text)
        failures += check_always_true_predicate(compiler)

    for failure in failures:
        print(failure, file=sys.stderr)
    if failures:
        return 1
    print("TLS_HEADROOM_CONTRACT_OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
