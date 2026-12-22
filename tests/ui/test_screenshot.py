# SPDX-License-Identifier: GPL-3.0-or-later

"""Stable capture and widget cropping."""

import os
from pathlib import Path

import pytest
from PIL import Image

from helix.app import HelixApp, HelixCtlError

# Mirrors conftest.py's BINARY: this file's own HELIX_MOCK_AUTO_PRINT test boots
# a private instance with boot-time flags (--sim-speed) the shared fixtures
# don't parametrize, so it can't just request `fresh_helix_app`.
_REPO_ROOT = Path(__file__).resolve().parents[2]
_BINARY = Path(os.environ.get("HELIX_UI_BINARY", str(_REPO_ROOT / "build" / "bin" / "helix-screen")))


def test_stable_capture_is_reproducible_when_frozen(helix_app, tmp_path):
    # Deliberately "settings", not "home". Home carries a live temperature
    # readout driven by moonraker_client_mock_temperature.cpp's temperature_simulation_loop
    # — a perpetual sine wave on a raw background thread, invisible to
    # freeze() (LVGL timers/animations only). Targeting Home here used to make
    # this test intermittently assert something we've documented as
    # impossible: two frozen captures of a screen that never stops changing
    # matching byte-for-byte. Confirmed via a controlled A/B under heavy load
    # (identical logic, identical load, only the screen differs): Home failed,
    # Settings passed 20/20. Console timestamps, free-running spinners (camera)
    # and live telemetry (home, controls, filament, fan) defeat freeze() the
    # same way — don't retarget this back to one of them.
    helix_app.navigate("settings")
    helix_app.wait_idle()
    helix_app.freeze()
    try:
        a = helix_app.capture(stable=True)
        b = helix_app.capture(stable=True)
    finally:
        helix_app.unfreeze()
    assert a.tobytes() == b.tobytes(), "two frozen captures of the same screen differ"


def test_crop_reads_from_the_widgets_actual_position_not_just_its_size(helix_app):
    # The size-only assertions above would still pass if the crop read the
    # right *dimensions* from the wrong *offset* (e.g. a swapped x/y, or a
    # crop anchored at the screen origin instead of the widget's own
    # position). Prove the pixel content is right, not just its shape: crop
    # the full-screen capture in PIL using geom's x/y/w/h (screen-absolute,
    # like capture_frame()'s own crop_to) and byte-compare against the
    # server's own --target crop.
    helix_app.navigate("controls")
    helix_app.wait_idle()
    g = helix_app.geom("btn_motion")["widgets"][0]
    helix_app.freeze()
    try:
        full = helix_app.capture(stable=True)
        cropped = helix_app.capture(target="btn_motion", stable=True)
    finally:
        helix_app.unfreeze()
    expected = full.crop((g["x"], g["y"], g["x"] + g["w"], g["y"] + g["h"]))
    assert cropped.tobytes() == expected.tobytes()


