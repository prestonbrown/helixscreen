# SPDX-License-Identifier: GPL-3.0-or-later

"""The print-start grade dialog (PLA-CF loaded for a PLA job), driven through a
real instance. It warns, the lane still maps, and the print can go on.

HELIX_MOCK_AMS_STATE=grade puts PLA-CF in every lane, since the cube's tool can
reach any lane. The gate's two directions are in test_print_start_gates.cpp.
"""

from __future__ import annotations

import time
from pathlib import Path

import pytest

from helix.app import HelixCtlError

_REPO_ROOT = Path(__file__).resolve().parents[2]

# The print-select grid, newest first. Card 0 is the planted copy of the
# calibration cube (single used tool, plain PLA), newer than every pinned fixture.
_CARD0 = ("s/app_layout_0/content_area/panel_container/print_select_panel"
          "/card_view_container/card_root[0]")
_CARD0_NAME = "grade-cube-on-bed"
_CUBE = _REPO_ROOT / "assets" / "test_gcodes" / "xyz-10mm-calibration-cube.gcode"
# By name, not by path: the modal's screen index depends on how many screens
# the instance has created, so an "s/5/..." path is per-instance and breaks the
# moment a test boots its own app.
_DIALOG_TITLE = "dialog_title"
_DIALOG_MESSAGE = "dialog_message"
_DIALOG_PRIMARY = "btn_primary"


def _plant_cube_on_bed(directory: Path) -> Path:
    directory.mkdir(parents=True, exist_ok=True)
    text = _CUBE.read_text(encoding="utf-8", errors="surrogateescape")
    planted = directory / f"{_CARD0_NAME}.gcode"
    planted.write_text(text, encoding="utf-8", errors="surrogateescape")
    return planted


@pytest.fixture
def cube_app(boot_app, tmp_path):
    """cube_app(**env): an app whose print-select card 0 is the planted cube."""
    gcode_dir = tmp_path / "gcodes"
    _plant_cube_on_bed(gcode_dir)
    return lambda **env: boot_app(HELIX_MOCK_GCODE_DIR=str(gcode_dir), **env)


def _await_widget(app, name: str, timeout: float = 20.0) -> None:
    """Poll until `name` exists.

    wait_idle() is not enough on its own here: the detail view fetches metadata
    and builds its filament card well after the click that opened it settles,
    and the print-start gates only have a context to evaluate once that has
    landed. Tapping Print before then produces no dialog at all, which reads as
    a missing feature rather than a race.
    """
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            app.geom(name)
            return
        except HelixCtlError:
            time.sleep(0.25)
    raise AssertionError(f"{name} never appeared within {timeout}s")


def _tap_print_until_a_dialog_answers(app, attempts: int = 6) -> None:
    """Tap Print, retrying until a dialog answers.

    PrintStartController drops any Print tap inside a one-second grace period
    after startup ("Rejected print start during startup grace period"), and a
    headless boot reaches this point well inside that second. The tap is
    swallowed with no dialog and no print, so a single click makes this suite
    fail on roughly a third of runs -- measured, not theorized. Retrying is
    right rather than sleeping past it: the grace period is wall-clock from
    startup, so the cost is one extra round trip on a fast boot and nothing at
    all on a slow one.
    """
    for _ in range(attempts):
        app.click("print_button")
        app.wait_idle()
        deadline = time.monotonic() + 3.0
        while time.monotonic() < deadline:
            try:
                app.geom(_DIALOG_TITLE)
                return
            except HelixCtlError:
                time.sleep(0.25)
    raise AssertionError(
        f"no print-start dialog after {attempts} taps; the gate pipeline never ran")


def _tap_print_on_the_pla_cube(app) -> None:
    """Open the plain-PLA fixture and tap Print, leaving whatever dialog fires."""
    app.navigate("print_select")
    app.wait_idle()
    shown = app.text(f"{_CARD0}/metadata_overlay/filename_label")
    assert shown == _CARD0_NAME, (
        f"print-select card 0 is {shown!r}, not the planted plain-PLA cube these "
        "tests drive; HELIX_MOCK_GCODE_DIR may not have reached the mock")
    app.click(_CARD0)
    app.wait_idle()
    # The filament card is the observable end of the metadata load the gates read.
    _await_widget(app, "filament_mapping_card")
    _tap_print_until_a_dialog_answers(app)


def test_filled_lane_warns_and_the_print_can_go_on(cube_app):
    app = cube_app(HELIX_MOCK_AMS_STATE="grade")
    _tap_print_on_the_pla_cube(app)

    # Both the loaded and the sliced-for material are named.
    message = app.text(_DIALOG_MESSAGE)
    assert "PLA-CF" in message
    assert "PLA" in message.replace("PLA-CF", "")

    # A warning, not a block: the primary button is live and closes the dialog.
    primary = app.state(_DIALOG_PRIMARY)
    assert primary["disabled"] is False
    assert primary["flags"]["hidden"] is False
    app.click(_DIALOG_PRIMARY)
    app.wait_idle()
    with pytest.raises(HelixCtlError):
        app.geom(_DIALOG_TITLE)


def test_matching_lane_shows_no_grade_dialog(cube_app):
    """The default mock's lanes hold plain filament: no grade dialog."""
    app = cube_app()
    _tap_print_on_the_pla_cube(app)

    # The ordinary material dialog is up (the cube's tool falls through to an
    # ASA lane) and it names no filled grade.
    assert app.text(_DIALOG_TITLE).strip()
    message = app.text(_DIALOG_MESSAGE)
    assert "ASA" in message
    assert "PLA-CF" not in message
