# SPDX-License-Identifier: GPL-3.0-or-later
"""
printer.cfg include lines the plugin adds (helix_printer_cfg.py): power-loss
recovery's mesh include and the Klipper companions' include share one set of
rules, so each feature's lines are found, added and removed without touching
the other's or the user's.

Run with: pytest tests/test_helix_printer_cfg.py -v
"""

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).parent.parent))

import helix_printer_cfg as pc

A_MARK, A_LINE = "# Added by HelixScreen: a", "[include a/*.cfg]"
B_MARK, B_LINE = "# Added by HelixScreen: b", "[include b/*.cfg]"
USER = "[printer]\nkinematics: corexy\n"


def test_two_features_keep_their_own_lines():
    text = pc.add_include(pc.add_include(USER, A_MARK, A_LINE), B_MARK, B_LINE)
    stripped, removed = pc.strip_include(text, A_MARK, A_LINE)
    assert removed == 2
    assert pc.include_present(stripped, B_LINE)
    assert not pc.include_present(stripped, A_LINE)
    assert stripped.startswith(USER)


def test_a_users_own_spelling_is_never_ours():
    text = USER + "[include a/*.cfg] # mine\n"
    assert pc.strip_include(text, A_MARK, A_LINE) == (text, 0)


def test_write_change_backs_up_the_old_text(tmp_path):
    cfg = tmp_path / "printer.cfg"
    cfg.write_text(USER)
    pc.write_change(cfg, USER, USER + A_LINE + "\n")
    assert cfg.read_text() == USER + A_LINE + "\n"
    assert (tmp_path / ("printer.cfg" + pc.BACKUP_SUFFIX)).read_text() == USER


SAVE = (
    "\n#*# <---------------------- SAVE_CONFIG ---------------------->\n"
    "#*# DO NOT EDIT THIS BLOCK OR BELOW. The contents are auto-generated.\n"
    "#*#\n#*# [stepper_z]\n#*# position_endstop = 0.5\n"
)
BLOCK = A_MARK + "\n" + A_LINE + "\n"
OTHER = B_MARK + "\n" + B_LINE + "\n"

# printer.cfg before -> after adding feature a's include. Any line below the
# SAVE_CONFIG header makes Klipper discard its block, so those lines move above
# it, in order, and are never deleted.
ADD = {
    "appends": (USER, USER + BLOCK),
    "no_final_newline": ("[printer]", "[printer]\n" + BLOCK),
    "above_the_autosave_block": (USER + SAVE, USER + BLOCK + SAVE),
    "no_blank_line_before_it": (USER + SAVE.lstrip("\n"), USER + BLOCK + SAVE.lstrip("\n")),
    "ours_below_moves_up": (USER + SAVE + BLOCK, USER + BLOCK + SAVE),
    "already_right": (USER + BLOCK + SAVE, USER + BLOCK + SAVE),
    "another_features_lines_move_too": (USER + SAVE + OTHER + BLOCK, USER + OTHER + BLOCK + SAVE),
    "stray_marker": (USER + A_MARK + "\n" + SAVE, USER + BLOCK + SAVE),
    "users_include_above_ours_below": (USER + A_LINE + "\n" + SAVE + BLOCK,
                                       USER + A_LINE + "\n" + SAVE),
    "stray_marker_above_ours_below": (USER + A_MARK + "\n" + SAVE + BLOCK, USER + BLOCK + SAVE),
}


@pytest.mark.parametrize("row", ADD)
def test_add_include(row):
    before, after = ADD[row]
    assert pc.add_include(before, A_MARK, A_LINE) == (None if after == before else after)
    assert pc.add_include(after, A_MARK, A_LINE) is None


def test_an_include_below_the_header_reads_as_not_present():
    assert not pc.include_present(USER + SAVE + BLOCK, A_LINE)
    assert pc.include_present(USER + BLOCK + SAVE, A_LINE)
