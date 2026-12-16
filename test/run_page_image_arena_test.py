#!/usr/bin/env python3
"""PageImage::deserialize must keep ImageBlock in the page arena (no shared_ptr control block).

The host test compiles the real Page.cpp/PageElementArena.cpp with stubbed blocks, counts
every allocation during deserialization (Page + arena blocks only), and runs under ASan so a
missing ~ImageBlock() on the failure path shows up as a leak.
"""

import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TEST_DIR = ROOT / "test" / "page_image_arena"
STUBS = ROOT / "test" / "support" / "host_stubs"
INCLUDES = [
    TEST_DIR,
    STUBS,
    ROOT / "lib" / "Epub" / "Epub",
    ROOT / "lib" / "Epub",
    ROOT / "lib" / "EpdFont",
    ROOT / "lib" / "GfxRenderer",
    ROOT / "lib" / "Utf8",
    ROOT / "lib" / "MiniBidi",
    ROOT / "lib" / "hal",
    ROOT / "lib",
    ROOT / "lib" / "Memory",
]
SOURCES = [
    TEST_DIR / "PageImageArenaTest.cpp",
    ROOT / "lib" / "Epub" / "Epub" / "Page.cpp",
    ROOT / "lib" / "Epub" / "Epub" / "PageElementArena.cpp",
    ROOT / "lib" / "hal" / "HeapInventory.cpp",
]

CONTRACTS = [
    (ROOT / "lib" / "Epub" / "Epub" / "Page.cpp", "arena.take(sizeof(ImageBlock), alignof(ImageBlock))"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.cpp", "ImageBlock* ib = ImageBlock::constructIn(blockMemory);"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.cpp", "if (!ImageBlock::deserializeInto(file, *ib, arena)) {"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.cpp", "ib->~ImageBlock();"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.h", "ImageBlock* block = nullptr;"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.h", "using PageElements = SmallChunkArray<PageElement*, 512>;"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.h", "PageElements elements;"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.h", "if (!elements.push_back(element)) {"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.cpp", "if (!page->elements.reserve(count)) {"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.cpp", "if (!page->footnotes.resize(fnCount)) {"),
    (ROOT / "lib" / "hal" / "HalStorage.cpp", "if (buf == nullptr) return 0;"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.h", "PageImage(ImageBlock* arenaBlock, const int16_t xPos, const int16_t yPos)"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.h", "if (block != nullptr) const_cast<ImageBlock*>(block)->~ImageBlock();"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.h", "const ImageBlock* getBlock() const { return block; }"),
    (ROOT / "lib" / "Epub" / "Epub" / "blocks" / "ImageBlock.h", "static ImageBlock* constructIn(void* storage);"),
    (ROOT / "lib" / "Epub" / "Epub" / "blocks" / "ImageBlock.h", "static bool deserializeInto(FsFile& file, ImageBlock& block, PageElementArena& arena);"),
    (ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.cpp",
     "self->currentPage->elementArena.take(sizeof(PageImage), alignof(PageImage))"),
    (ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.cpp",
     "ImageBlock::constructIn(blockMemory, cached, resolved, displayWidth,"),
    (ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.cpp",
     "displayHeight, self->currentPage->elementArena);"),
    (ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.cpp",
     "emplaceElement<PageHorizontalRule>(width, ruleThickness, xPos, currentPageNextY)"),
]

BANNED = [
    (ROOT / "lib" / "Epub" / "Epub" / "Page.cpp", "ImageBlock::deserialize(file)"),
    (ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.cpp", "shared_ptr<PageImage>"),
    (ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.cpp", "shared_ptr<PageHorizontalRule>"),
    (ROOT / "lib" / "Epub" / "Epub" / "parsers" / "ChapterHtmlSlimParser.cpp", "shared_ptr<ImageBlock>"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.h", "std::shared_ptr<ImageBlock> ownedBlock;"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.h", "std::vector<PageElement*> elements;"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.cpp", "std::vector<PageElement*>&"),
    (ROOT / "lib" / "Epub" / "Epub" / "Page.cpp", "page->footnotes.resize(fnCount);"),
]


def check_contracts() -> list[str]:
    failures = []
    for path, needle in CONTRACTS:
        if needle not in path.read_text(encoding="utf-8"):
            failures.append(f"missing contract in {path.relative_to(ROOT)}: {needle}")
    for path, needle in BANNED:
        if needle in path.read_text(encoding="utf-8"):
            failures.append(f"banned pattern in {path.relative_to(ROOT)}: {needle}")
    return failures


def main() -> int:
    failures = check_contracts()
    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1

    compiler = next(
        (
            name
            for name in ("g++", "clang++", "c++")
            if subprocess.run(["sh", "-c", f"command -v {name}"], capture_output=True).returncode == 0
        ),
        None,
    )
    if compiler is None:
        print("No host C++ compiler found", file=sys.stderr)
        return 1

    with tempfile.TemporaryDirectory(prefix="page-image-arena-") as temp_dir:
        binary = Path(temp_dir) / "PageImageArenaTest"
        command = [
            compiler,
            "-std=c++20",
            "-O0",
            "-Wall",
            "-Wextra",
            "-Wno-mismatched-new-delete",
            "-fsanitize=address",
            "-fno-omit-frame-pointer",
            *[f"-I{path}" for path in INCLUDES],
            *[str(path) for path in SOURCES],
            "-o",
            str(binary),
        ]
        build = subprocess.run(command, cwd=ROOT, text=True, capture_output=True)
        sys.stdout.write(build.stdout)
        sys.stderr.write(build.stderr)
        if build.returncode != 0:
            return build.returncode
        env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:abort_on_error=1")
        run = subprocess.run([str(binary)], cwd=ROOT, text=True, capture_output=True, env=env)
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        if run.returncode != 0:
            return run.returncode

    # Negative control: ASan cannot see a virtual call on an object whose storage still lives
    # in the arena, but UBSan's vptr check can. The control must abort when it is built.
    with tempfile.TemporaryDirectory(prefix="page-image-arena-ubsan-") as temp_dir:
        ubsan_binary = Path(temp_dir) / "PageImageArenaUbsan"
        command = [
            compiler,
            "-std=c++20",
            "-O0",
            "-Wno-mismatched-new-delete",
            "-fsanitize=undefined",
            "-fno-sanitize-recover=all",
            "-DPAGE_ARENA_UBSAN_NEGATIVE_CONTROL",
            *[f"-I{path}" for path in INCLUDES],
            *[str(path) for path in SOURCES],
            "-o",
            str(ubsan_binary),
        ]
        build = subprocess.run(command, cwd=ROOT, text=True, capture_output=True)
        if build.returncode != 0:
            print("UBSan negative control could not be built; inventory assertions still cover the "
                  "destructor accounting", file=sys.stderr)
            print(build.stderr[-400:], file=sys.stderr)
            return 0
        control = subprocess.run([str(ubsan_binary)], cwd=ROOT, text=True, capture_output=True)
        if control.returncode == 0 or "runtime error" not in (control.stderr + control.stdout):
            print("UBSan negative control did not catch the post-destructor virtual call", file=sys.stderr)
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
