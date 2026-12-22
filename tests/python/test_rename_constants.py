# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/check_constant_naming.py, the added-lines gate."""

import subprocess
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import check_constant_naming as gate  # noqa: E402


def make_repo(tmp_path, files):
    for rel, text in files.items():
        p = tmp_path / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text)
    subprocess.run(["git", "init", "-q"], cwd=tmp_path, check=True)
    subprocess.run(["git", "add", "-A"], cwd=tmp_path, check=True)
    subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-qm", "init"],
                   cwd=tmp_path, check=True)
    return tmp_path


def diff(path, added, removed=()):
    lines = [f"--- a/{path}", f"+++ b/{path}", f"@@ -1,{len(removed)} +1,{len(added)} @@"]
    lines += [f"-{r}" for r in removed] + [f"+{a}" for a in added]
    return "\n".join(lines) + "\n"


def run_gate(path, added, removed=(), content=None):
    text = content if content is not None else "\n".join(added) + "\n"
    return gate.findings(diff(path, added, removed), lambda p: text)


_NEW = "constexpr int NEW_LIMIT = 3;"
_HATCH = "// CONST_NAME_OK: mirrors the protocol field"


@pytest.mark.parametrize("path, added, removed, hits", [
    ("src/x.cpp", ["static " + _NEW], [], [("src/x.cpp", 1, "NEW_LIMIT")]),
    # Macros, enumerators, kCamel names and strings are not constants to rename.
    ("src/x.cpp", ["#define NEW_MACRO 1", "enum class Mode { NEW_ENUMERATOR, OTHER_ENUMERATOR };",
                   "enum { PLAIN_ENUMERATOR = 2 };", "constexpr int kNewLimit = 3;",
                   'const char* s = "constexpr int IN_STRING = 1;";'], [], []),
    # A changed line that keeps its name.
    ("src/x.cpp", ["constexpr int MACRO_CLASH = kOther;"], ["constexpr int MACRO_CLASH = OTHER;"], []),
    ("src/x.cpp", [f"constexpr int WIRE_NAME = 1;  {_HATCH}"], [], []),
    ("src/x.cpp", [_HATCH, "constexpr int WIRE_NAME = 1;"], [], []),
    ("lib/lvgl/x.h", [_NEW], [], []),
    ("src/x.c", [_NEW], [], []),
    ("docs/x.md", [_NEW], [], []),
    ("scripts/x.py", [_NEW], [], []),
])
def test_the_gate_names_only_a_new_upper_snake_constant(path, added, removed, hits):
    assert [h[:3] for h in run_gate(path, added, removed)] == hits


def test_gate_reads_the_index_in_staged_mode(tmp_path):
    root = make_repo(tmp_path, {"src/x.cpp": "int a = 1;\n"})
    (root / "src/x.cpp").write_text("int a = 1;\nconstexpr int NEW_LIMIT = 3;\n")
    assert gate.main(["--staged", "--root", str(root)]) == 0
    subprocess.run(["git", "add", "src/x.cpp"], cwd=root, check=True)
    assert gate.main(["--staged", "--root", str(root)]) == 1
