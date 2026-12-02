# SPDX-License-Identifier: GPL-3.0-or-later
"""MedusaHC: the head on the carriage, with its hot end mated to the extruder.

The carriage's cowl carries a blower on each side and the shared extruder on top: the feeder
plates over the drive gears, the NEMA14 behind them and the servo that opens the feeder. The hot
end in use slots into the cowl from the front, its plate and fan facing out, and its perforated
fin runs up the extruder's front to the filament block, where the filament comes in. Parked hot
ends stand in their docks without an extruder, so the drawing shows only the mated head. Each
tool keeps its own filament, so it shows no hub, selector or spool.

The head is the toolhead art's (heads/medusahc.py, measured from the MedusaHC V0.2 STEP), in its
units.
"""
from .. import feeder
from ..heads import medusahc as head
from ..kit import UnitDef


def draw_art(scene, colors, tier):
    scene.margin = 0.04
    head.draw_art(scene, tier)


UNIT = UnitDef(
    "medusahc",
    4,
    draw_art,
    feeder.tray_strip(0x8F9095, 0x3C3D42, combiner="per_tool"),
    mounted_head=True,
)
