# SPDX-License-Identifier: GPL-3.0-or-later
"""The head drawn for a printer whose own head is not known: no brand, the parts every head has.

A graphite shroud with the hotend fan in its face, part-cooling ducts either side of the nozzle,
an aluminum heater block in a black sock, and a compact extruder on top with its motor behind,
its idler lever in the app's blue."""
import math

from ..head import Drawing, HeadDef, rounded

BODY, PLATE, DARK, HOLE = "#3a3c41", "#4a4d53", "#232428", "#111214"
BLUE, ALU, SOCK = "#3a7cc8", "#b8bcc2", "#18191c"
HALF_WIDTH = 0.25
BODY_BOTTOM, BODY_TOP, DEPTH = 0.17, 0.62, 0.36
FAN_Z, FAN_R = 0.395, 0.135
EXT_HALF, EXT_TOP = 0.2, 0.93
MOTOR_X, MOTOR_Z, MOTOR_R = 0.0, 0.79, 0.16
TIP = (0.0, 0.09, 0.0)


def _motor(d):
    """The stepper behind the extruder: a chamfered square face and its can running back."""
    face = [(-0.19, 0.63), (0.15, 0.63), (0.19, 0.67), (0.19, 0.97), (0.15, 1.01), (-0.15, 1.01), (-0.19, 0.97)]
    d.solid(face, 0.22, 0.26, "#34363b", bevel=0.008)
    d.solid([(x * 0.94, MOTOR_Z + (z - MOTOR_Z) * 0.94) for x, z in face], 0.26, DEPTH + 0.08, "#25262a")


def _ducts(d):
    """The part-cooling duct's two prongs, slanting in under the shroud toward the tip."""
    for side in (1, -1):
        prong = [(0.085, 0.03), (0.135, 0.03), (0.215, BODY_BOTTOM + 0.01), (0.15, BODY_BOTTOM + 0.01)]
        d.solid([(side * x, z) for x, z in prong], 0.03, 0.17, DARK, bevel=0.008)
        # The outlet at the prong's foot, aimed at the tip.
        d.face([(side * 0.088, 0.032), (side * 0.132, 0.032), (side * 0.142, 0.046), (side * 0.098, 0.046)], 0.029, BLUE)


def _hotend(d):
    """The heater block in its black sock under the shroud, a brass nozzle below it."""
    d.solid([(-0.07, 0.07), (0.07, 0.07), (0.07, BODY_BOTTOM + 0.01), (-0.07, BODY_BOTTOM + 0.01)], 0.02, 0.2, SOCK, bevel=0.012)
    if d.detail:
        d.face([(-0.05, 0.1), (0.05, 0.1), (0.05, 0.115), (-0.05, 0.115)], 0.019, "#2a2b2f")
    d.nozzle(TIP[0], TIP[1], 0.07, r_top=0.03, r_tip=0.01, block="#b08d3c", z_tip=TIP[2])


def _shroud(d):
    body = rounded([(-HALF_WIDTH, BODY_BOTTOM), (HALF_WIDTH, BODY_BOTTOM), (HALF_WIDTH, BODY_TOP), (-HALF_WIDTH, BODY_TOP)], 0.06)
    d.solid(body, 0.0, DEPTH, BODY, bevel=0.022)
    plate = rounded([(-0.2, BODY_BOTTOM + 0.04), (0.2, BODY_BOTTOM + 0.04), (0.2, BODY_TOP - 0.04), (-0.2, BODY_TOP - 0.04)], 0.045)
    d.face(plate, -0.001, PLATE)
    # The hotend fan in a ring of the app's blue.
    d.disc(0.0, FAN_Z, FAN_R + 0.022, -0.002, BLUE)
    d.fan(0.0, FAN_Z, FAN_R, -0.003, blade="#2b2c30")
    if d.detail:
        for x, z in ((-0.165, BODY_BOTTOM + 0.07), (0.165, BODY_BOTTOM + 0.07), (-0.165, BODY_TOP - 0.07), (0.165, BODY_TOP - 0.07)):
            d.disc(x, z, 0.014, -0.002, HOLE, sides=12)
        # Vent slots down the flank.
        for i in range(5):
            z = 0.25 + i * 0.06
            d.facet([(HALF_WIDTH + 0.001, 0.08, z), (HALF_WIDTH + 0.001, 0.26, z), (HALF_WIDTH + 0.001, 0.26, z + 0.022), (HALF_WIDTH + 0.001, 0.08, z + 0.022)], HOLE, amb=0.9, dif=0.2, spec=0.0)


def _extruder(d):
    """A compact extruder housing over the shroud, its idler lever on the right."""
    housing = rounded([(-EXT_HALF, BODY_TOP - 0.01), (EXT_HALF, BODY_TOP - 0.01), (EXT_HALF, EXT_TOP - 0.06), (0.12, EXT_TOP), (-0.12, EXT_TOP), (-EXT_HALF, EXT_TOP - 0.06)], 0.03)
    d.solid(housing, 0.04, 0.2, BODY, bevel=0.016)
    d.disc(-0.05, 0.775, 0.06, 0.039, PLATE, sides=24)
    d.disc(-0.05, 0.775, 0.022, 0.038, HOLE, sides=14)
    lever = [(0.06, 0.66), (0.17, 0.66), (0.19, 0.7), (0.19, 0.9), (0.15, 0.94), (0.1, 0.92), (0.07, 0.86)]
    d.solid(lever, 0.0, 0.05, BLUE, bevel=0.01)
    if d.detail:
        d.disc(0.14, 0.88, 0.014, -0.001, HOLE, sides=10)


def draw_art(scene, tier):
    d = Drawing(scene, tier)
    _motor(d)
    _hotend(d)
    _shroud(d)
    _ducts(d)
    _extruder(d)
    d.collet(-0.05, 0.12, EXT_TOP)


HEAD = HeadDef("generic", "DEFAULT", draw_art, TIP, entry=(-0.05, 0.12, EXT_TOP + 0.035))
