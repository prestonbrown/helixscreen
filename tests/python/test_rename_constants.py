# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/rename_constants.py and its added-lines gate,
scripts/check_constant_naming.py."""

import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import check_constant_naming as gate  # noqa: E402
import rename_constants as rc  # noqa: E402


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


def plan(tmp_path):
    out = tmp_path / "plan.tsv"
    rc.main(["--plan", str(out), "--root", str(tmp_path)])
    rows = {}
    for line in out.read_text().splitlines():
        if not line.startswith("#"):
            status, old, new, _sites = line.split("\t")
            rows[old] = (status, new)
    return rows, out.read_text()


# --- conversion -------------------------------------------------------------

# --- declarations -----------------------------------------------------------

# --- plan: exclusions -------------------------------------------------------

BASE = {
    "src/a.cpp": (
        "constexpr int RENAME_ME = 1;\n"
        "constexpr int MACRO_CLASH = 2;\n"
        "constexpr int DATA_USE = 3;\n"
        "constexpr int ENUM_CLASH = 4;\n"
        "constexpr int MAX_3D = 5;\n"
        "constexpr int MAX3D = 6;\n"
        "constexpr int TAKEN_NAME = 7;\n"
        "constexpr int kTakenName = 8;\n"
        "enum class E { ENUM_CLASH, OTHER_VALUE };\n"
        "const char* k = \"DATA_USE\";\n"
        "int f() { return RENAME_ME + MACRO_CLASH; } // RENAME_ME here\n"
        "const char* s = \"RENAME_ME stays\";\n"
    ),
    "lib/vendor/v.h": "#define MACRO_CLASH 9\n",
}


# --- plan: collisions across scopes -----------------------------------------

# --- skip reporting ---------------------------------------------------------

def branch_adding(root, rel, text):
    (root / rel).write_text(text)
    subprocess.run(["git", "add", rel], cwd=root, check=True)
    subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-qm", "b"],
                   cwd=root, check=True)


# --- apply ------------------------------------------------------------------

# --- the added-lines gate ---------------------------------------------------

def diff(path, added, removed=()):
    lines = [f"--- a/{path}", f"+++ b/{path}", f"@@ -1,{len(removed)} +1,{len(added)} @@"]
    lines += [f"-{r}" for r in removed] + [f"+{a}" for a in added]
    return "\n".join(lines) + "\n"


def run_gate(path, added, removed=(), content=None):
    text = content if content is not None else "\n".join(added) + "\n"
    return gate.findings(diff(path, added, removed), lambda p: text)


def test_gate_fires_on_a_new_upper_snake_constant():
    hits = run_gate("src/x.cpp", ["static constexpr int NEW_LIMIT = 3;"])
    assert [(h[0], h[1], h[2]) for h in hits] == [("src/x.cpp", 1, "NEW_LIMIT")]


def test_gate_ignores_macros_enumerators_and_kcamel_constants():
    added = [
        "#define NEW_MACRO 1",
        "enum class Mode { NEW_ENUMERATOR, OTHER_ENUMERATOR };",
        "enum { PLAIN_ENUMERATOR = 2 };",
        "constexpr int kNewLimit = 3;",
        'const char* s = "constexpr int IN_STRING = 1;";',
    ]
    assert run_gate("src/x.cpp", added) == []


def test_gate_ignores_a_changed_line_that_keeps_its_name():
    hits = run_gate("src/x.cpp", ["constexpr int MACRO_CLASH = kOther;"],
                    removed=["constexpr int MACRO_CLASH = OTHER;"])
    assert hits == []


def test_gate_honours_the_escape_hatch_on_the_line_or_above():
    same = ["constexpr int WIRE_NAME = 1;  // CONST_NAME_OK: mirrors the protocol field"]
    above = ["// CONST_NAME_OK: mirrors the protocol field", "constexpr int WIRE_NAME = 1;"]
    assert run_gate("src/x.cpp", same) == []
    assert run_gate("src/x.cpp", above) == []


def test_gate_skips_lib_c_files_and_non_code():
    line = ["constexpr int NEW_LIMIT = 3;"]
    for path in ("lib/lvgl/x.h", "src/x.c", "docs/x.md", "scripts/x.py"):
        assert run_gate(path, line) == [], path


def test_gate_reads_the_index_in_staged_mode(tmp_path):
    root = make_repo(tmp_path, {"src/x.cpp": "int a = 1;\n"})
    (root / "src/x.cpp").write_text("int a = 1;\nconstexpr int NEW_LIMIT = 3;\n")
    assert gate.main(["--staged", "--root", str(root)]) == 0
    subprocess.run(["git", "add", "src/x.cpp"], cwd=root, check=True)
    assert gate.main(["--staged", "--root", str(root)]) == 1


