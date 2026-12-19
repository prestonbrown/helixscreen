# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for compile_command.nested_make_env: the environment a script's own make
runs with. A recipe that runs a script hands it MAKEFLAGS naming the parent's
jobserver descriptors, which subprocess closes; a child make given them stops
with "read jobs pipe: Bad file descriptor"."""

import os
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

from compile_command import nested_make_env  # noqa: E402


def _closed_fd_pair():
    r, w = os.pipe()
    os.close(r)
    os.close(w)
    return r, w


def test_jobserver_on_closed_descriptors_is_dropped():
    r, w = _closed_fd_pair()
    env = nested_make_env({"MAKEFLAGS": f"-j --jobserver-auth={r},{w} -k"})
    assert "jobserver" not in env["MAKEFLAGS"]
    assert env["MAKEFLAGS"].split() == ["-j", "-k"]


def test_older_jobserver_fds_spelling_on_closed_descriptors_is_dropped():
    r, w = _closed_fd_pair()
    env = nested_make_env({"MFLAGS": f"--jobserver-fds={r},{w}"})
    assert "jobserver" not in env["MFLAGS"]


def test_jobserver_on_open_descriptors_is_dropped():
    # subprocess closes them in the child, and the numbers may be some other file here.
    r, w = os.pipe()
    try:
        env = nested_make_env({"MAKEFLAGS": f"-j --jobserver-auth={r},{w}"})
        assert env["MAKEFLAGS"] == "-j"
    finally:
        os.close(r)
        os.close(w)


def test_fifo_jobserver_is_kept():
    flags = "-j --jobserver-auth=fifo:/run/user/1000/jobpool/fifo"
    assert nested_make_env({"MAKEFLAGS": flags})["MAKEFLAGS"] == flags


def test_other_variables_pass_through():
    env = nested_make_env({"PATH": "/usr/bin", "HOME": "/home/x"})
    assert env == {"PATH": "/usr/bin", "HOME": "/home/x"}
