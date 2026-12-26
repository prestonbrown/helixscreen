# SPDX-License-Identifier: GPL-3.0-or-later
"""HELIX_BOX_DRY arms the off timer before it heats a QIDI Box."""

import pytest

from test_material_pa_macro import render

PRINTER = {"heater_generic heater_box1": {}}


def refuse(message):
    raise ValueError(message)


def box_dry(**params):
    lines = render("HELIX_BOX_DRY", PRINTER, params, action_raise_error=refuse)
    return [line for line in lines if not line.startswith("#")]


def test_the_off_timer_is_armed_before_the_heat():
    lines = box_dry(BOX="1", TEMP="55", MINUTES="240", END="1700000000")
    assert lines[0] == "UPDATE_DELAYED_GCODE ID=_HELIX_BOX_DRY_OFF_1 DURATION=14400"
    assert lines[-1] == "SET_HEATER_TEMPERATURE HEATER=heater_box1 TARGET=55"


@pytest.mark.parametrize("params", [
    {"BOX": "5", "TEMP": "55", "MINUTES": "240"},
    {"BOX": "2", "TEMP": "55", "MINUTES": "240"},  # no such heater
    {"BOX": "1", "TEMP": "55"},
    {"BOX": "1", "TEMP": "55", "MINUTES": "721"},
])
def test_a_request_it_cannot_time_sends_nothing(params):
    with pytest.raises(ValueError):
        box_dry(**params)
