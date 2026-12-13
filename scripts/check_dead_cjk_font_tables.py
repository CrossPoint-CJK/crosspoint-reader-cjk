#!/usr/bin/env python3
"""Fail when a table in lib/GfxRenderer/cjk_ui_font_*.h has no consumer.

A reference inside the declaring header alone is not enough: an accessor that
nothing outside the header calls would keep a dead bitmap alive. A table is
live only when it is reachable from a name that lib/ or src/ references.
"""

import argparse
import re
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
FONT_DIR = ROOT / "lib" / "GfxRenderer"
FONT_GLOB = "cjk_ui_font_*.h"
SOURCE_ROOTS = (ROOT / "lib", ROOT / "src")
SOURCE_SUFFIXES = {".c", ".cc", ".cpp", ".h", ".hpp", ".ino"}

ARRAY_RE = re.compile(r"static const (\w+)\s+(\w+)\[\]\s*PROGMEM\s*=\s*\{(.*?)\}\s*;", re.DOTALL)
NAMESPACE_RE = re.compile(r"\bnamespace\s+(\w+)\s*\{")
FUNCTION_RE = re.compile(r"^\s*inline\s+[^;{}()]+?\b(\w+)\s*\([^;]*\)\s*\{")
DEFINE_RE = re.compile(r"^[ \t]*#[ \t]*define[ \t]+(\w+)\(([^()\n]*)\)(.*)$", re.MULTILINE)
COMMENT_OR_STRING = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"', re.DOTALL)
NUMBER_RE = re.compile(r"0x[0-9A-Fa-f]+|(?<![\w.])\d+(?![\w.])")
IDENTIFIER_RE = re.compile(r"[A-Za-z_]\w*")
TYPE_BYTES = {"char": 1, "int8_t": 1, "uint8_t": 1, "int16_t": 2, "uint16_t": 2, "int32_t": 4, "uint32_t": 4}


def font_headers() -> list[Path]:
    return sorted(FONT_DIR.glob(FONT_GLOB))


def read_consumers(namespaces: set[str]) -> dict[str, set[str]]:
    """Resolve qualified names and single-level font macros with identifier arguments."""
    definitions = {}
    chunks = []
    for root in SOURCE_ROOTS:
        for path in root.rglob("*"):
            if path.suffix not in SOURCE_SUFFIXES or not path.is_file():
                continue
            if path.parent == FONT_DIR and path.name.startswith("cjk_ui_font_"):
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            has_font = any(namespace in text for namespace in namespaces)
            if not has_font and "define" not in text:
                continue
            text = COMMENT_OR_STRING.sub(" ", text.replace("\\\n", ""))
            for macro, params, body in DEFINE_RE.findall(text):
                definitions.setdefault(macro, set()).add((params, body))
            if has_font:
                chunks.append(DEFINE_RE.sub("", text))

    consumers = "\n".join(chunks)
    pattern = re.compile(r"\b(\w+)\s*\(\s*(\w+(?:\s*,\s*\w+)*)\s*\)")
    for macro, args in pattern.findall(consumers):
        arguments = [arg.strip() for arg in args.split(",")]
        if namespaces.isdisjoint(arguments):
            continue
        if macro not in definitions:
            raise ValueError(f"Missing #define for {macro}({args})")
        if len(definitions[macro]) != 1:
            raise ValueError(f"Ambiguous #define for {macro}({args})")
        params_text, body = next(iter(definitions[macro]))
        params = [param.strip() for param in params_text.split(",")]
        if len(params) != len(arguments):
            raise ValueError(f"Unexpected argument count for {macro}({args})")
        bindings = dict(zip(params, arguments))
        chunks.append(IDENTIFIER_RE.sub(lambda m: bindings.get(m[0], m[0]), body))

    references = {namespace: set() for namespace in namespaces}
    for namespace, symbol in re.findall(r"\b(\w+)\s*::\s*(\w+)", "\n".join(chunks)):
        if namespace in references:
            references[namespace].add(symbol)
    return references


def parse_arrays(text: str) -> dict[str, int]:
    arrays = {}
    for match in ARRAY_RE.finditer(text):
        element_type, name, body = match.group(1), match.group(2), match.group(3)
        element_bytes = TYPE_BYTES.get(element_type)
        if element_bytes is None:
            raise ValueError(f"Unknown element type for {name}: {element_type}")
        arrays[name] = len(NUMBER_RE.findall(body)) * element_bytes
    return arrays


def parse_functions(lines: list[str]) -> dict[str, str]:
    functions = {}
    for index, line in enumerate(lines):
        match = FUNCTION_RE.match(line)
        if not match:
            continue
        depth = 0
        for end in range(index, len(lines)):
            depth += lines[end].count("{") - lines[end].count("}")
            if depth == 0:
                functions[match.group(1)] = "\n".join(lines[index : end + 1])
                break
        else:
            raise ValueError(f"Unclosed function: {match.group(1)}")
    return functions


def read_namespace(text: str, path: Path) -> str:
    match = NAMESPACE_RE.search(text)
    if not match:
        raise ValueError(f"Could not find the namespace in {path}")
    return match.group(1)


def reachable(arrays: dict[str, int], functions: dict[str, str], references: set[str]) -> set[str]:
    live = references.copy()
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
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--report", action="store_true", help="list each array's byte count and the repository total")
    args = parser.parse_args()
    headers = font_headers()
    if not headers:
        print(f"No {FONT_GLOB} headers found under {FONT_DIR.relative_to(ROOT)}.")
        return 1

    fonts = {path: COMMENT_OR_STRING.sub(" ", path.read_text(encoding="utf-8")) for path in headers}
    namespaces = {path: read_namespace(text, path) for path, text in fonts.items()}
    consumers = read_consumers(set(namespaces.values()))
    dead: list[tuple[Path, str, int]] = []
    tables = 0
    total_bytes = 0
    for path, text in fonts.items():
        arrays = parse_arrays(text)
        functions = parse_functions(text.splitlines())
        live = reachable(arrays, functions, consumers[namespaces[path]])
        for name, size in arrays.items():
            tables += 1
            if args.report:
                total_bytes += size
                print(f"{path.relative_to(ROOT).as_posix()}: {name} ({size} bytes)")
            if name not in live:
                dead.append((path, name, size))

    if args.report:
        for path, name, size in dead:
            print(f"DEAD {path.relative_to(ROOT).as_posix()}: {name} ({size} bytes)")
        print(f"Total: {total_bytes} bytes")
        return int(bool(dead))

    if dead:
        print("CJK font tables with no consumer in lib/ or src/:")
        for path, name, size in dead:
            print(f"  {path.relative_to(ROOT)}: {name} ({size} bytes)")
        print(f"{sum(size for _, _, size in dead)} bytes of dead font data.")
        return 1

    print(f"All {tables} CJK font tables in {len(headers)} headers are referenced.")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except ValueError as error:
        print(error, file=sys.stderr)
        raise SystemExit(1)
