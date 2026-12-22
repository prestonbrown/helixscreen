# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for merge_compile_commands.entry_argv - the one tokenizer every
compile-command replay path uses (the clang divergence gate, syntax_check.py).

A fragment is rewritten only when its object is, and make rebuilds an object
when a prerequisite is newer - not when the command line changes. So the
database on disk mixes entries recorded by builds with different quoting
conventions for quoted defines, all of them stamped with the current version
and therefore trusted. The tokenizer must hand the compiler the same argv for
both shapes, or the replay manufactures diagnostics about the recording, not
about the code.
"""

import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

from merge_compile_commands import entry_argv  # noqa: E402

_DEFINE = '-DHELIX_VERSION="1.1.0-beta.1"'


@pytest.mark.parametrize("entry, argv", [
    # What emit-compile-command writes, and the bare double quotes older
    # fragments carry: a POSIX split of the latter would strip the quotes.
    ({"command": "g++ -DHELIX_VERSION='\"1.1.0-beta.1\"' -c a.cpp"}, ["g++", _DEFINE, "-c", "a.cpp"]),
    ({"command": 'g++ -DHELIX_VERSION="1.1.0-beta.1" -c a.cpp'}, ["g++", _DEFINE, "-c", "a.cpp"]),
    ({"arguments": ["clang++", _DEFINE, "-c", "a.cpp"]}, ["clang++", _DEFINE, "-c", "a.cpp"]),
    # Quoting of a whole argument is one layer and comes off.
    ({"command": "g++ -c 'a b.cpp' -o 'a b.o'"}, ["g++", "-c", "a b.cpp", "-o", "a b.o"]),
], ids=["shell quoted", "double quoted", "arguments array", "quoted whole"])
def test_a_recorded_command_becomes_the_argv(entry, argv):
    assert entry_argv(entry) == argv
