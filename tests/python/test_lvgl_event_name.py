# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/lvgl_event_name.py.

LVGL 9.6 renumbered lv_event_code_t, so the same code names different events
on 9.5 and 9.6 builds. The decoder must pick its table from the crash's
lvgl_version the way the crash worker does, and mask LV_EVENT_PREPROCESS.
"""

import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

from lvgl_event_name import event_name  # noqa: E402


@pytest.mark.parametrize("code, version, name", [
    (42, "", "LV_EVENT_DELETE"),  # no lvgl_version: the 9.5 table
    (48, "", "LV_EVENT_SCREEN_LOADED"),
    (48, "9.6", "LV_EVENT_DELETE"),
    (42, "9.6", "LV_EVENT_READY"),
    (48, "10.0", "LV_EVENT_DELETE"),  # a later LVGL uses the current table
    (42 | 0x8000, "", "LV_EVENT_DELETE"),  # the preprocess flag is masked off
    (48 | 0x8000, "9.6", "LV_EVENT_DELETE"),
    (9999, "9.6", ""),
])
def test_an_event_code_decodes_by_lvgl_version(code, version, name):
    assert event_name(code, version) == name
