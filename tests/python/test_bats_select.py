# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/bats_select.py - which shell test files a change runs.

Each case builds a throwaway repo with a tiny tests/shell/ and trigger table and
runs the real script against it, so the git half (what counts as changed) is
exercised along with the selection.
"""

import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
SELECT = REPO_ROOT / "scripts" / "bats_select.py"

PRODUCT = "tests/shell/test_installer.bats"
TOOL_A = "tests/shell/test_gate_a.bats"
TOOL_B = "tests/shell/test_gate_b.bats"


def _git(root, *args):
    subprocess.run(["git", *args], cwd=root, check=True, capture_output=True)


def _write(root, rel, content="x\n"):
    p = root / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(content)


def _repo(tmp_path, table=None):
    """A committed repo: one product file, two tooling files, their scripts."""
    root = tmp_path / "repo"
    root.mkdir()
    _git(root, "init", "-q", "-b", "main")
    _git(root, "config", "user.email", "t@example.com")
    _git(root, "config", "user.name", "T")
    # Background gc/maintenance writes lock files into .git that race the rmtree below.
    _git(root, "config", "gc.auto", "0")
    _git(root, "config", "maintenance.auto", "false")
    for f in (PRODUCT, TOOL_A, TOOL_B, "tests/shell/helpers.bash",
              "scripts/gate_a.py", "scripts/qc/b.sh", "scripts/lib/installer/main.sh",
              "src/app.cpp"):
        _write(root, f)
    _write(root, "tests/shell/tooling-triggers.tsv", table if table is not None else
           "# comment\n"
           f"{TOOL_A}\tscripts/gate_a.py\n"
           f"{TOOL_B}\tscripts/qc/*.sh mk/\n")
    _write(root, "mk/rules.mk")
    _git(root, "add", "-A")
    _git(root, "commit", "-q", "-m", "base")
    return root


def _run(root, *args, env=None):
    e = {k: v for k, v in os.environ.items() if k != "BATS_ALL"}
    e.update(env or {})
    r = subprocess.run([sys.executable, str(SELECT), "--root", str(root), *args],
                       capture_output=True, text=True, env=e)
    return r.returncode, r.stdout.split(), r.stderr


_TABLE = "tests/shell/tooling-triggers.tsv"
_A_ROW = f"{TOOL_A}\tscripts/gate_a.py\n"
_B_ROW = f"{TOOL_B}\tscripts/qc/*.sh mk/\n"
_ALL = [TOOL_A, TOOL_B, PRODUCT]


@pytest.mark.parametrize("changed, env, want", [
    ({"src/app.cpp": "changed\n"}, None, [PRODUCT]),
    ({"scripts/qc/b.sh": "changed\n"}, None, [TOOL_B, PRODUCT]),
    ({"mk/rules.mk": "changed\n"}, None, [TOOL_B, PRODUCT]),
    ({TOOL_A: "changed\n"}, None, [TOOL_A, PRODUCT]),
    ({"tests/shell/helpers.bash": "changed\n"}, None, _ALL),
    ({}, {"BATS_ALL": "1"}, _ALL),
    ({_TABLE: f"# reworded\n{TOOL_A}\tscripts/gate_a.py src/\n{_B_ROW}"}, None, [TOOL_A, PRODUCT]),
    ({_TABLE: _A_ROW}, None, [TOOL_B, PRODUCT]),
    ({_TABLE: f"{_A_ROW}{TOOL_B}\tmk/\n"}, None, [TOOL_B, PRODUCT]),
    ({_TABLE: f"# a different header\n{_A_ROW}{_B_ROW}"}, None, [PRODUCT]),
], ids=["product", "tooling path", "directory trigger", "tooling test", "helpers", "BATS_ALL",
        "row edited", "row removed", "row changed", "comment only"])
def test_a_change_selects_its_files(tmp_path, changed, env, want):
    root = _repo(tmp_path)
    for rel, content in changed.items():
        _write(root, rel, content)
    rc, files, err = _run(root, "--base", "HEAD", env=env)
    assert rc == 0, err
    assert files == want


def test_a_committed_change_since_the_base_counts(tmp_path):
    root = _repo(tmp_path)
    _write(root, "scripts/gate_a.py", "changed\n")
    _git(root, "commit", "-q", "-am", "edit")
    _, files, _ = _run(root, "--base", "HEAD~1")
    assert files == [TOOL_A, PRODUCT]


def test_an_unlisted_new_file_always_runs(tmp_path):
    root = _repo(tmp_path)
    _git(root, "commit", "-q", "--allow-empty", "-m", "noop")
    new = "tests/shell/test_new_thing.bats"
    _write(root, new)
    _git(root, "add", new)
    _git(root, "commit", "-q", "-m", "new test")
    # Measured from the commit that added it, the new file is not part of the
    # change, and runs anyway because nothing lists it.
    rc, files, _ = _run(root, "--base", "HEAD")
    assert rc == 0
    assert new in files
    assert TOOL_A not in files


@pytest.mark.parametrize("table, message", [
    (f"{TOOL_A}\tscripts/gate_a.py\ntests/shell/test_gone.bats\tscripts/gate_a.py\n",
     "test_gone.bats: listed in"),
    (f"{TOOL_A}\tscripts/renamed_away.py\n", "scripts/renamed_away.py matches no tracked path"),
    (f"{TOOL_A}\tscripts/gate_a.py\n{TOOL_A}\tmk/\n", "listed twice"),
], ids=["missing file", "dead trigger", "listed twice"])
def test_a_broken_table_fails_and_names_the_row(tmp_path, table, message):
    root = _repo(tmp_path)
    _write(root, "tests/shell/tooling-triggers.tsv", table)
    for args in (("--check",), ("--base", "HEAD")):
        rc, files, err = _run(root, *args)
        assert rc == 2 and files == [], args
        assert message in err


def test_the_real_table_resolves():
    rc, _, err = _run(REPO_ROOT, "--check")
    assert rc == 0, err


def test_a_tree_without_git_runs_everything(tmp_path):
    root = _repo(tmp_path)
    shutil.rmtree(root / ".git")
    rc, files, err = _run(root)
    assert rc == 0
    assert files == [TOOL_A, TOOL_B, PRODUCT]
    assert "not a git checkout" in err


APP_A = "tests/shell/test_ctl_drive.bats"
APP_B = "tests/shell/test_binary_path.bats"


def _repo_with_app_files(tmp_path):
    """The base repo plus two product files that drive the built app."""
    root = _repo(tmp_path)
    _write(root, APP_A, '@test "ctl" {\n    require_app "$BIN"\n}\n')
    _write(root, APP_B, 'BIN="$REPO_ROOT/build/bin/helix-screen"\n')
    _git(root, "add", "-A")
    _git(root, "commit", "-q", "-m", "app files")
    return root


def test_the_app_halves_partition_the_selection(tmp_path):
    root = _repo_with_app_files(tmp_path)
    _write(root, "scripts/qc/b.sh", "changed\n")
    _, whole, _ = _run(root, "--base", "HEAD")
    _, needs, _ = _run(root, "--base", "HEAD", "--app", "needs")
    rc, without, err = _run(root, "--base", "HEAD", "--app", "without")
    assert rc == 0, err
    assert needs == [APP_B, APP_A] and without == [TOOL_B, PRODUCT]
    assert sorted(needs + without) == sorted(whole)


def test_the_real_ctl_tests_wait_for_the_app_build():
    rc, files, err = _run(REPO_ROOT, "--all", "--app", "needs")
    assert rc == 0, err
    assert "tests/shell/test_helixctl_json.bats" in files
    assert "tests/shell/test_headless_display.bats" in files
    rc, files, _ = _run(REPO_ROOT, "--all", "--app", "without")
    assert "tests/shell/test_helixctl_json.bats" not in files


@pytest.mark.parametrize("product, changed, args, env, want", [
    (None, "src/app.cpp", ["--gate"], None, []),
    ('run "$REPO_ROOT/src/app.cpp"\n', "src/app.cpp", ["--gate"], None, [PRODUCT]),
    ("require_app\n", "ui_xml/home.xml", ["--gate"], None, [PRODUCT]),
    ("require_app\n", "tests/unit/test_x.cpp", ["--gate"], None, []),
    (None, "scripts/lib/installer/main.sh", ["--gate"], None, [PRODUCT]),
    (None, "src/app.cpp", [], None, [PRODUCT]),
    (None, "src/app.cpp", [], {"BATS_GATE": "1"}, []),
], ids=["cxx only", "names the path", "drives the app", "test source", "not a quiet path",
        "gate off", "BATS_GATE"])
def test_gate_narrows_the_product_files(tmp_path, product, changed, args, env, want):
    root = _repo(tmp_path)
    if product:
        _write(root, PRODUCT, product)
        _git(root, "commit", "-q", "-am", "product")
    _write(root, changed, "changed\n")
    rc, files, err = _run(root, "--base", "HEAD", *args, env=env)
    assert rc == 0, err
    assert files == want
