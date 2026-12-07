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


def test_product_only_change_runs_no_tooling_file(tmp_path):
    root = _repo(tmp_path)
    _write(root, "src/app.cpp", "changed\n")
    rc, files, _ = _run(root, "--base", "HEAD")
    assert rc == 0
    assert files == [PRODUCT]


def test_a_tooling_path_runs_its_file_and_the_product(tmp_path):
    root = _repo(tmp_path)
    _write(root, "scripts/qc/b.sh", "changed\n")
    rc, files, _ = _run(root, "--base", "HEAD")
    assert rc == 0
    assert files == [TOOL_B, PRODUCT]


def test_a_directory_trigger_covers_everything_under_it(tmp_path):
    root = _repo(tmp_path)
    _write(root, "mk/rules.mk", "changed\n")
    rc, files, _ = _run(root, "--base", "HEAD")
    assert files == [TOOL_B, PRODUCT]


def test_a_committed_change_since_the_base_counts(tmp_path):
    root = _repo(tmp_path)
    _write(root, "scripts/gate_a.py", "changed\n")
    _git(root, "commit", "-q", "-am", "edit")
    rc, files, _ = _run(root, "--base", "HEAD~1")
    assert files == [TOOL_A, PRODUCT]


def test_editing_a_tooling_test_itself_runs_it(tmp_path):
    root = _repo(tmp_path)
    _write(root, TOOL_A, "changed\n")
    rc, files, _ = _run(root, "--base", "HEAD")
    assert files == [TOOL_A, PRODUCT]


def test_a_helpers_change_runs_everything(tmp_path):
    root = _repo(tmp_path)
    _write(root, "tests/shell/helpers.bash", "changed\n")
    rc, files, err = _run(root, "--base", "HEAD")
    assert rc == 0
    assert files == [TOOL_A, TOOL_B, PRODUCT]
    assert "helpers.bash" in err


def test_bats_all_runs_everything(tmp_path):
    root = _repo(tmp_path)
    rc, files, _ = _run(root, "--base", "HEAD", env={"BATS_ALL": "1"})
    assert files == [TOOL_A, TOOL_B, PRODUCT]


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


def test_a_listed_file_that_does_not_exist_fails(tmp_path):
    root = _repo(tmp_path, table=f"{TOOL_A}\tscripts/gate_a.py\n"
                                 "tests/shell/test_gone.bats\tscripts/gate_a.py\n")
    rc, files, err = _run(root, "--check")
    assert rc == 2
    assert "test_gone.bats" in err and "does not exist" in err
    rc, files, _ = _run(root, "--base", "HEAD")
    assert rc == 2 and files == []


def test_a_trigger_matching_nothing_fails(tmp_path):
    root = _repo(tmp_path, table=f"{TOOL_A}\tscripts/renamed_away.py\n")
    rc, _, err = _run(root, "--check")
    assert rc == 2
    assert "scripts/renamed_away.py matches no tracked path" in err


def test_a_file_listed_twice_fails(tmp_path):
    root = _repo(tmp_path, table=f"{TOOL_A}\tscripts/gate_a.py\n{TOOL_A}\tmk/\n")
    rc, _, err = _run(root, "--check")
    assert rc == 2
    assert "listed twice" in err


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


def test_app_needs_selects_only_files_that_drive_the_built_binary(tmp_path):
    root = _repo_with_app_files(tmp_path)
    rc, files, err = _run(root, "--base", "HEAD", "--app", "needs")
    assert rc == 0, err
    assert files == [APP_B, APP_A]


def test_app_without_selects_the_rest_and_the_halves_partition_the_selection(tmp_path):
    root = _repo_with_app_files(tmp_path)
    _write(root, "scripts/qc/b.sh", "changed\n")
    _, whole, _ = _run(root, "--base", "HEAD")
    _, needs, _ = _run(root, "--base", "HEAD", "--app", "needs")
    rc, without, err = _run(root, "--base", "HEAD", "--app", "without")
    assert rc == 0, err
    assert without == [TOOL_B, PRODUCT]
    assert sorted(needs + without) == sorted(whole)
    assert not set(needs) & set(without)


def test_app_split_never_adds_a_file_the_change_did_not_select(tmp_path):
    root = _repo_with_app_files(tmp_path)
    _write(root, TOOL_A, 'require_app "$BIN"\n')
    _git(root, "commit", "-q", "-am", "tooling file drives the app")
    rc, files, _ = _run(root, "--base", "HEAD", "--app", "needs")
    assert rc == 0
    assert TOOL_A not in files


def test_the_real_ctl_tests_wait_for_the_app_build():
    rc, files, err = _run(REPO_ROOT, "--all", "--app", "needs")
    assert rc == 0, err
    assert "tests/shell/test_helixctl_json.bats" in files
    assert "tests/shell/test_headless_display.bats" in files
    rc, files, _ = _run(REPO_ROOT, "--all", "--app", "without")
    assert "tests/shell/test_helixctl_json.bats" not in files


# --gate: land-gate's narrowing of the product files.

def test_gate_a_cxx_only_change_runs_no_product_file(tmp_path):
    root = _repo(tmp_path)
    _write(root, "src/app.cpp", "changed\n")
    rc, files, err = _run(root, "--base", "HEAD", "--gate")
    assert rc == 0
    assert files == []
    assert "0 of 1 product file(s) the change reaches" in err


def test_gate_a_product_file_naming_the_changed_path_runs(tmp_path):
    root = _repo(tmp_path)
    _write(root, PRODUCT, 'run "$REPO_ROOT/src/app.cpp"\n')
    _git(root, "commit", "-q", "-am", "name it")
    _write(root, "src/app.cpp", "changed\n")
    rc, files, _ = _run(root, "--base", "HEAD", "--gate")
    assert files == [PRODUCT]


def test_gate_a_product_file_driving_the_app_runs_for_app_sources(tmp_path):
    root = _repo(tmp_path)
    _write(root, PRODUCT, "require_app\n")
    _git(root, "commit", "-q", "-am", "drive the app")
    _write(root, "ui_xml/home.xml", "changed\n")
    rc, files, _ = _run(root, "--base", "HEAD", "--gate")
    assert files == [PRODUCT]
    _git(root, "add", "-A")
    _git(root, "commit", "-q", "-m", "x")
    _write(root, "tests/unit/test_x.cpp", "changed\n")
    rc, files, _ = _run(root, "--base", "HEAD", "--gate")
    assert files == []


def test_gate_a_change_outside_the_quiet_paths_runs_every_product_file(tmp_path):
    root = _repo(tmp_path)
    _write(root, "scripts/lib/installer/main.sh", "changed\n")
    rc, files, _ = _run(root, "--base", "HEAD", "--gate")
    assert files == [PRODUCT]


def test_gate_off_keeps_every_product_file(tmp_path):
    root = _repo(tmp_path)
    _write(root, "src/app.cpp", "changed\n")
    rc, files, _ = _run(root, "--base", "HEAD")
    assert files == [PRODUCT]
    rc, files, _ = _run(root, "--base", "HEAD", env={"BATS_GATE": "1"})
    assert files == []


def _edit_table(root, table):
    _write(root, "tests/shell/tooling-triggers.tsv", table)


def test_a_table_edit_runs_only_the_files_whose_rows_changed(tmp_path):
    root = _repo(tmp_path)
    _edit_table(root, "# comment, reworded\n"
                f"{TOOL_A}\tscripts/gate_a.py src/\n"
                f"{TOOL_B}\tscripts/qc/*.sh mk/\n")
    rc, files, err = _run(root, "--base", "HEAD")
    assert rc == 0
    assert files == [TOOL_A, PRODUCT]
    assert TOOL_B not in files


def test_a_new_or_removed_row_runs_its_file(tmp_path):
    root = _repo(tmp_path)
    _edit_table(root, f"{TOOL_A}\tscripts/gate_a.py\n")
    rc, files, _ = _run(root, "--base", "HEAD")
    assert rc == 0
    assert TOOL_B in files and TOOL_A not in files
    _edit_table(root, f"{TOOL_A}\tscripts/gate_a.py\n{TOOL_B}\tmk/\n")
    rc, files, _ = _run(root, "--base", "HEAD")
    assert TOOL_B in files and TOOL_A not in files


def test_a_comment_only_table_edit_runs_no_tooling_file(tmp_path):
    root = _repo(tmp_path)
    _edit_table(root, "# a different header\n"
                f"{TOOL_A}\tscripts/gate_a.py\n"
                f"{TOOL_B}\tscripts/qc/*.sh mk/\n")
    rc, files, _ = _run(root, "--base", "HEAD")
    assert files == [PRODUCT]


def test_a_broken_table_edit_still_fails(tmp_path):
    root = _repo(tmp_path)
    _edit_table(root, f"{TOOL_A}\tscripts/gone.py\n{TOOL_B}\tmk/\n")
    rc, files, err = _run(root, "--base", "HEAD")
    assert rc == 2 and "matches no tracked path" in err
