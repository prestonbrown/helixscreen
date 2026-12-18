#!/usr/bin/env python3
# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""Fail when a test names a /tmp path that another test process can name too.

The failure this exists to catch: a test builds its fixture at a fixed path
under /tmp, and so does every other process that runs that test on the
machine. Catch2 shards are separate processes on one /tmp, and so are two
suites' runs or two CI runs on one host (tests/CLAUDE.md, "Test isolation").
A second process rebuilds or removes the fixture between the first one's
write and its read, and the first reads an archive that is not theirs, or
none. Sixteen processes at once failed 187 of 192 runs of the zip cases this
way, and twelve more groups of cases the same.

A path literal under /tmp or /var/tmp passes when its statement does any of:

  - makes the path this process's own: it holds a template (`XXXXXX`), or
    getpid(), or unique_suffix(), unique_temp_dir() or unique_temp_file()
    from tests/test_helpers/unique_temp_dir.h;
  - compares it (`==`, `!=`) and calls no writer (remove, create, save,
    set_*, setenv, ...) on it;
  - carries `// FIXED_TMP_OK: <reason>` on its line or the line above. A path
    that is only read takes that hatch, and its reason says so.

Everything else is a finding, a literal handed to a function inside a REQUIRE
included: that is the shape of the bug, and a lint that guessed which callees
write would pass it silently.

Exit: 0 clean, 1 findings. Tests: tests/shell/test_test_tmp_paths_gate.bats

Usage:
    python3 scripts/check_test_tmp_paths.py                # every source under tests/
    python3 scripts/check_test_tmp_paths.py --staged-only  # the staged blobs (a commit)
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from source_strip import blank_cxx  # noqa: E402
from staged_content import staged_files  # noqa: E402

SCAN_DIR = "tests"
SCAN_SUFFIXES = (".cpp", ".h", ".hpp")
SKIP_NAMES = ("catch_amalgamated",)
SKIP_DIRS = ("fixtures", "python", "build")

# The whole literal is one path under a shared temp directory. The directory on
# its own ("/tmp" as a HOME to expand under) names no file.
TMP_PATH = re.compile(r"/(?:var/)?tmp/.+")
# What makes a path this process's own.
UNIQUE = re.compile(r"XXXXXX|\w*pid\w*|unique_suffix|unique_temp_(?:dir|file)")
# A call that writes at, creates or deletes the path it is given, so a
# comparison around it is not a read.
WRITER = re.compile(
    r"\b(?:\w+::)?(?:remove_all|remove|unlink|rmdir|rename|copy_file|copy_directory|"
    r"copy_symlink|create_directories|create_directory|create_symlink|create_hard_link|"
    r"symlink|link|mkdir|mkfifo|truncate|resize_file|fopen|freopen|ofstream|fstream|fwrite|"
    r"setenv|putenv|write_\w+|save_\w+|dump\w*|store\w*|set_\w+|touch\w*|install_\w+|"
    r"extract_\w+)\s*\(")
COMPARED = re.compile(r"==|!=")
RAW_OPEN = re.compile(r'(?:u8|u|U|L)?R"([^()\\\s]{0,16})\(')
ORDINARY = re.compile(r'"(?:[^"\\\n]|\\.)*"')
NEXT_LITERAL = re.compile(r'\s*("(?:[^"\\\n]|\\.)*")')
ESCAPE = re.compile(r"//\s*FIXED_TMP_OK\s*:")


def literals(code: str):
    """Yield (offset, text) of each string literal, comments already gone.

    Two literals side by side are one (`"/tmp/" "x"` is `/tmp/x`). A raw string
    is skipped whole: its body is data, never a path of the test's own.
    """
    i = 0
    n = len(code)
    while i < n:
        if code[i] in "uULR":
            m = RAW_OPEN.match(code, i)
            if m:
                end = code.find(")" + m.group(1) + '"', m.end())
                i = n if end < 0 else end + len(m.group(1)) + 2
                continue
        if code[i] == '"':
            m = ORDINARY.match(code, i)
            if m:
                text, i = m.group(0), m.end()
                while True:
                    nxt = NEXT_LITERAL.match(code, i)
                    if not nxt:
                        break
                    text = '"' + text[1:-1] + nxt.group(1)[1:-1] + '"'
                    i = nxt.end()
                yield m.start(), text
                continue
        i += 1


def statement_around(code: str, start: int, end: int) -> str:
    """The source from the previous ; { or } to the next ;, comments gone."""
    first = max(code.rfind(c, 0, start) for c in ";{}") + 1
    last = code.find(";", end)
    return code[first:last if last >= 0 else len(code)]


def findings_in(rel: str, text: str):
    """(line, path) for every path literal in one source that another test
    process can name too."""
    if "/tmp" not in text:
        return []
    code = blank_cxx(text, strings="keep")
    hatched = {i for i, line in enumerate(text.split("\n"), 1) if ESCAPE.search(line)}
    found = []
    for offset, lit in literals(code):
        body = lit[1:-1]
        if not TMP_PATH.fullmatch(body):
            continue
        line = code.count("\n", 0, offset) + 1
        if line in hatched or line - 1 in hatched:
            continue
        stmt = statement_around(code, offset, offset + len(lit))
        if UNIQUE.search(stmt):
            continue
        if COMPARED.search(stmt) and not WRITER.search(stmt):
            continue
        found.append((line, body))
    return found


def in_scope(rel: str) -> bool:
    parts = Path(rel).parts
    return (len(parts) > 1 and parts[0] == SCAN_DIR and not parts[1].startswith(SKIP_NAMES)
            and not any(part in SKIP_DIRS for part in parts[1:-1]))


def scan(root_dir: Path):
    """(file, line, path) over every source under tests/."""
    findings = []
    for path in sorted((root_dir / SCAN_DIR).rglob("*")):
        rel = str(path.relative_to(root_dir))
        if path.suffix not in SCAN_SUFFIXES or not path.is_file() or not in_scope(rel):
            continue
        try:
            text = path.read_text(errors="replace")
        except OSError:
            continue
        findings += [(rel, line, body) for line, body in findings_in(rel, text)]
    return findings


def scan_staged():
    """(file, line, path) over the staged sources under tests/."""
    findings = []
    for rel, text in staged_files(suffixes=SCAN_SUFFIXES):
        if in_scope(rel):
            findings += [(rel, line, body) for line, body in findings_in(rel, text)]
    return findings


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--root", default=".")
    ap.add_argument("--staged-only", action="store_true",
                    help="scan the staged sources under tests/, as a commit will hold them")
    args = ap.parse_args()

    findings = scan_staged() if args.staged_only else scan(Path(args.root).resolve())
    if not findings:
        print("\u2705 Test tmp paths: no test names a /tmp path another test process can name")
        return 0

    print(f"\u274c {len(findings)} /tmp path(s) in tests that another test process can name too:")
    for f, ln, body in findings:
        print(f"   {f}:{ln}: {body}")
    print("\n   Shards and suites run in separate processes on one /tmp "
          '(tests/CLAUDE.md, "Test isolation"). Build the fixture under a path of '
          "this process's own (helix::test::ScopedTempDir, unique_temp_dir(), a XXXXXX "
          "template), or, for a path that is only read, annotate with "
          "// FIXED_TMP_OK: <reason> on its line or the line above.")
    return 1


if __name__ == "__main__":
    sys.exit(main())
