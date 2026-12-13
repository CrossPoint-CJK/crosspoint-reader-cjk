#!/usr/bin/env python3
"""Fail when a large table in lib/GfxRenderer/cjk_ui_font_*.h has no consumer.

A reference inside the declaring header alone is not enough: an accessor that
nothing outside the header calls would keep a dead bitmap alive. A table is
live only when it is reachable from a name that lib/ or src/ references.
"""

import re
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
FONT_DIR = ROOT / "lib" / "GfxRenderer"
FONT_GLOB = "cjk_ui_font_*.h"
SOURCE_ROOTS = (ROOT / "lib", ROOT / "src")
SOURCE_SUFFIXES = {".c", ".cc", ".cpp", ".h", ".hpp", ".ino"}
LARGE_TABLE_BYTES = 512

ARRAY_RE = re.compile(r"static const (\w+)\s+(\w+)\[\]\s*PROGMEM\s*=\s*\{(.*?)\n\};", re.DOTALL)
NAMESPACE_RE = re.compile(r"^namespace (\w+) \{$", re.MULTILINE)
FUNCTION_RE = re.compile(r"^(?:inline\s+)?(?:const\s+)?[A-Za-z_][\w:<>]*[\s\*&]+(\w+)\s*\([^;]*$")
NUMBER_RE = re.compile(r"0x[0-9A-Fa-f]+|(?<![\w.])\d+(?![\w.])")
IDENTIFIER_RE = re.compile(r"[A-Za-z_]\w*")
TYPE_BYTES = {"char": 1, "int8_t": 1, "uint8_t": 1, "int16_t": 2, "uint16_t": 2, "int32_t": 4, "uint32_t": 4}


def font_headers() -> list[Path]:
    return sorted(FONT_DIR.glob(FONT_GLOB))


def read_consumers() -> str:
    chunks = []
    for root in SOURCE_ROOTS:
        for path in root.rglob("*"):
            if path.suffix not in SOURCE_SUFFIXES or not path.is_file():
                continue
            if path.parent == FONT_DIR and path.name.startswith("cjk_ui_font_"):
                continue
            chunks.append(path.read_text(encoding="utf-8", errors="replace"))
    return "\n".join(chunks)


def parse_arrays(text: str) -> dict[str, int]:
    arrays = {}
    for match in ARRAY_RE.finditer(text):
        element_type, name, body = match.group(1), match.group(2), match.group(3)
        body = re.sub(r"//[^\n]*", "", body)
        element_bytes = TYPE_BYTES.get(element_type)
        if element_bytes is None:
            continue
        arrays[name] = len(NUMBER_RE.findall(body)) * element_bytes
    return arrays


def parse_functions(lines: list[str]) -> dict[str, str]:
    functions = {}
    for index, line in enumerate(lines):
        match = FUNCTION_RE.match(line)
        if not match:
            continue
        end = index
        while end + 1 < len(lines) and lines[end].strip() != "}":
            end += 1
        functions[match.group(1)] = "\n".join(lines[index : end + 1])
    return functions


def read_namespace(text: str, path: Path) -> str:
    match = NAMESPACE_RE.search(text)
    if not match:
        raise ValueError(f"Could not find the namespace in {path}")
    return match.group(1)


def macro_exports_namespace(consumers: str, namespace: str) -> bool:
    # A font view macro takes the namespace as an argument, so every accessor in
    # it is consumed through the macro expansion instead of a qualified name.
    pattern = rf"(?<!\w)[A-Za-z_]\w*\s*\(\s*[A-Za-z_]\w*\s*,\s*{namespace}\s*\)"
    return re.search(pattern, consumers) is not None


def reachable(arrays: dict[str, int], functions: dict[str, str], consumers: str, namespace: str) -> set[str]:
    # Otherwise consumers must qualify the name, so a same-named accessor in
    # another font namespace does not keep this header's table alive.
    refers = lambda name: re.search(rf"(?<!\w){namespace}\s*::\s*{name}(?!\w)", consumers) is not None  # noqa: E731
    exported = macro_exports_namespace(consumers, namespace)
    live = {name for name in arrays if refers(name)}
    live.update(name for name in functions if exported or refers(name))
    changed = True
    while changed:
        changed = False
        for name in list(live):
            body = functions.get(name)
            if body is None:
                continue
            for token in IDENTIFIER_RE.findall(body):
                if token in live:
                    continue
                if token in arrays or token in functions:
                    live.add(token)
                    changed = True
    return live


def main() -> int:
    headers = font_headers()
    if not headers:
        print(f"No {FONT_GLOB} headers found under {FONT_DIR.relative_to(ROOT)}.")
        return 1

    consumers = read_consumers()
    dead: list[tuple[Path, str, int]] = []
    large_tables = 0
    for path in headers:
        text = path.read_text(encoding="utf-8")
        arrays = parse_arrays(text)
        functions = parse_functions(text.splitlines())
        live = reachable(arrays, functions, consumers, read_namespace(text, path))
        for name, size in arrays.items():
            if size < LARGE_TABLE_BYTES:
                continue
            large_tables += 1
            if name not in live:
                dead.append((path, name, size))

    if dead:
        print("Large CJK font tables with no consumer in lib/ or src/:")
        for path, name, size in dead:
            print(f"  {path.relative_to(ROOT)}: {name} ({size} bytes)")
        print(f"{sum(size for _, _, size in dead)} bytes of dead font data.")
        return 1

    print(f"All {large_tables} large CJK font tables in {len(headers)} headers are referenced.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
