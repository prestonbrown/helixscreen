# SPDX-License-Identifier: GPL-3.0-or-later
"""run_prereqs: a make holding the tree's build lock refuses compile-prereqs
(mk/build-lock.mk), and that refusal reaches the caller as PrereqsRefused, the
same answer another session's build claim gets, never as a failed build."""
import subprocess
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
import compile_command  # noqa: E402


def _fake_make(monkeypatch, returncode, stderr):
    monkeypatch.setenv(compile_command.IGNORE_CLAIM_ENV, "1")
    monkeypatch.setattr(
        compile_command.subprocess, "run",
        lambda *a, **k: subprocess.CompletedProcess(a, returncode, "", stderr))


def test_a_held_build_lock_is_a_refusal(monkeypatch, tmp_path):
    _fake_make(monkeypatch, 2, "[00:00:00] make: another make is building in this tree: .build-lock.build_obj is held by "
                               "12 (make); make compile-prereqs did not run")
    with pytest.raises(compile_command.PrereqsRefused):
        compile_command.run_prereqs(str(tmp_path), make="make")


def test_any_other_failure_is_reported_as_a_failed_make(monkeypatch, tmp_path):
    _fake_make(monkeypatch, 2, "lib/libhv: No rule to make target")
    made, output = compile_command.run_prereqs(str(tmp_path), make="make")
    assert not made
    assert "No rule" in output
