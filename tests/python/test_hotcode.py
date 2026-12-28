# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/hotcode.py: the hot list to the linker script every armv7 and mips release links with."""
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "scripts"))

import hotcode  # noqa: E402


@pytest.mark.parametrize("line", [
    ".text\t*(.text.a)",                 # no size
    ".data\t*(.data.a)\t4",              # not an output we order
    ".text\t*(.text.a)\tfour",
])
def test_malformed_list_line_is_refused(line):
    with pytest.raises(ValueError, match="line 2"):
        hotcode.parse_list("# header\n" + line + "\n")


def entry(pattern, output=".text", size=16):
    return hotcode.ListEntry(output, pattern, size)


def test_script_inserts_hot_sections_before_the_defaults_in_list_order():
    script, skipped = hotcode.generate_ld([
        entry("*(.text.b)"), entry("*libc.a:ioputs.o(.text)"), entry("*(.text.a)"),
        entry("*(.rodata.t)", ".rodata")])
    assert skipped == 0
    text_block = script[script.index(".text.helix_hot"):script.index("INSERT BEFORE .text;")]
    assert text_block.index("*(.text.b)") < text_block.index("*libc.a:ioputs.o(.text)") \
        < text_block.index("*(.text.a)")
    assert "__helix_hot_text_start" in text_block and "__helix_hot_text_end" in text_block
    rodata_block = script[script.index(".rodata.helix_hot"):script.index("INSERT BEFORE .rodata;")]
    assert "*(.rodata.t)" in rodata_block


@pytest.mark.parametrize("bad", [
    "*(.text.a) *(.text.b)",              # two statements smuggled into one
    "*(.text.a)) } /DISCARD/ : { *(*",   # would discard everything
    "*(.text.a b)",
    "*(text.a)",                          # not a section name
    "*(.text.foo.isra.*)",                # a wildcard costs a scan of every input section
])
def test_entry_a_linker_script_cannot_carry_is_skipped(bad):
    script, skipped = hotcode.generate_ld([entry("*(.text.ok)"), entry(bad)])
    assert skipped == 1
    assert "*(.text.ok)" in script and bad not in script
