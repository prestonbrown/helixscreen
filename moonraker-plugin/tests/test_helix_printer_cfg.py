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

sys.path.insert(0, str(Path(__file__).parent.parent))

import helix_printer_cfg as pc

A_MARK, A_LINE = "# Added by HelixScreen: a", "[include a/*.cfg]"
B_MARK, B_LINE = "# Added by HelixScreen: b", "[include b/*.cfg]"
USER = "[printer]\nkinematics: corexy\n"


def test_add_appends_marker_and_line_once():
    text = pc.add_include(USER, A_MARK, A_LINE)
    assert text == USER + A_MARK + "\n" + A_LINE + "\n"
    assert pc.add_include(text, A_MARK, A_LINE) is None


def test_add_to_a_file_without_a_final_newline():
    assert pc.add_include("[printer]", A_MARK, A_LINE).startswith("[printer]\n" + A_MARK)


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


def test_add_goes_above_the_autosave_block():
    assert pc.add_include(USER + SAVE, A_MARK, A_LINE) == USER + BLOCK + SAVE


def test_add_without_a_blank_line_before_the_header():
    save = SAVE.lstrip("\n")
    assert pc.add_include(USER + save, A_MARK, A_LINE) == USER + BLOCK + save


def test_an_include_below_the_header_moves_up_and_nothing_else_changes():
    text = USER + SAVE + BLOCK
    assert pc.add_include(text, A_MARK, A_LINE) == USER + BLOCK + SAVE


def test_a_correctly_placed_include_is_left_alone():
    assert pc.add_include(USER + BLOCK + SAVE, A_MARK, A_LINE) is None


def test_another_features_lines_below_the_header_move_above_it_unchanged():
    # Any line below the header makes Klipper discard its block, so the repair
    # moves it above, in order, and never deletes it.
    other = B_MARK + "\n" + B_LINE + "\n"
    text = USER + SAVE + other + BLOCK
    out = pc.add_include(text, A_MARK, A_LINE)
    assert out == USER + other + BLOCK + SAVE


def test_a_stray_marker_is_replaced_not_duplicated_above_the_block():
    out = pc.add_include(USER + A_MARK + "\n" + SAVE, A_MARK, A_LINE)
    assert out.count(A_MARK) == 1 and out == USER + BLOCK + SAVE


def test_an_include_below_the_header_reads_as_not_present():
    assert not pc.include_present(USER + SAVE + BLOCK, A_LINE)
    assert pc.include_present(USER + BLOCK + SAVE, A_LINE)


def test_ours_below_and_the_users_own_include_above_leaves_one_include():
    text = USER + A_LINE + "\n" + SAVE + BLOCK
    out = pc.add_include(text, A_MARK, A_LINE)
    assert out == USER + A_LINE + "\n" + SAVE
    assert pc.add_include(out, A_MARK, A_LINE) is None


def test_a_stray_marker_above_and_ours_below_leave_one_marker():
    text = USER + A_MARK + "\n" + SAVE + BLOCK
    out = pc.add_include(text, A_MARK, A_LINE)
    assert out.count(A_MARK) == 1 and out == USER + BLOCK + SAVE


def test_a_block_edit_backup_survives_pruning_when_the_clock_ran_behind(tmp_path):
    import helix_config
    keep = tmp_path / ".helix_backups"
    keep.mkdir()
    for i in range(1, 8):
        (keep / ("printer.cfg.helixbak-2026010%d-000000" % i)).write_text(str(i))
    pc.backup_block_edit(tmp_path, "fresh", 1_000_000_000.0)  # year 2001, sorts oldest
    assert [p.read_text() for p in keep.glob("*") if p.read_text() == "fresh"] == ["fresh"]
    assert len(list(keep.glob("printer.cfg.helixbak-*"))) == helix_config.BACKUPS_KEPT
