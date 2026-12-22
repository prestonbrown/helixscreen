# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for compile_command.nested_make_env: the environment a script's own make
runs with. A recipe that runs a script hands it MAKEFLAGS naming the parent's
jobserver descriptors, which subprocess closes; a child make given them stops
with "read jobs pipe: Bad file descriptor"."""

import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

from compile_command import nested_make_env  # noqa: E402


# subprocess closes the jobserver descriptors in the child, open here or not, and
# the numbers may name some other file there. A fifo is reached by path.
@pytest.mark.parametrize("name, given, passed", [
    ("MAKEFLAGS", "-j --jobserver-auth=900,901 -k", "-j -k"),
    ("MFLAGS", "--jobserver-fds=900,901", ""),
    ("MAKEFLAGS", "-j --jobserver-auth=0,1", "-j"),
    ("MAKEFLAGS", "-j --jobserver-auth=fifo:/run/jobpool/fifo",
     "-j --jobserver-auth=fifo:/run/jobpool/fifo"),
    ("HOME", "/home/x", "/home/x"),
])
def test_only_a_descriptor_jobserver_is_dropped(name, given, passed):
    assert nested_make_env({name: given})[name] == passed
