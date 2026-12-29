# Tuning a slicer profile from what the printer measured

Research record, 2026-12-28, measured on a Voron V0 with OrcaSlicer 2.5.5. A plugin prototype works;
no feature is approved or scheduled. **Next gate:** the printed wall test below. If walls that differ in measured vibration look the
same, the wall speed part is dropped. The flow part does not depend on it.

## The idea

A printer knows things its slicer profile does not: which speeds shake, how much acceleration its
input shaper can take, how much its hotend can melt. HelixScreen measures or stores some of this,
and Orca plugins can edit the active profile. Together: "tune my profile for this printer", for
**speed**, for **quality**, or for both.

Rules for the feature:
- Suggest only what was measured, or estimated from real prints, and label each line as one of
  measured, estimated, or not measured yet (with an offer to run the missing test).
- Show old value -> new value, the reason and a checkbox for every change.
- Compare with the profile that is open, never with the print history's average.
- Leave the change unsaved in Orca. The user saves it.
- Show the real time difference for the open model. It depends heavily on part size (below).

## Evidence labels

- **Measured**: read from an accelerometer or a slicer run.
- **Predicted**: calculated from measurements. No print has confirmed it.

All printer numbers are from ONE machine, a Voron V0 (CoreXY, TMC2209, 0.64 A run current).

## 1. Vibration and wall speed

**Speeds convert by wall angle on a CoreXY.** An X- or Y-aligned wall at `v` turns both motors at
belt speed `v`. A 45-degree wall turns one motor at `1.41 v`. So one wall speed has two or more
vibration levels, and a check that only considers X/Y walls misses the diagonal peak.
`src/printer/print_start_checks.cpp#gate_outer_wall_speed` judges X/Y walls only.

**Model** (predicted): `vib = sqrt(A^2 + B^2 - floor^2)`, with A and B the measured vibration of each
motor's direction at its belt speed, and floor 190 mm/s^2.

| Predicted vibration | 100 mm/s | 120 | 140 | 144 | 170 |
|---|---|---|---|---|---|
| X/Y wall | 1723 | 1821 | 1942 | 2012 | 3199 (loudest) |
| 45-degree wall | 1407 | 2263 (loudest) | 1642 | | |

**Recent prints** (21 Orca files, 426 m of outer wall): 58% of the length within 10 degrees of X or
Y, 13% near 45 degrees, 28% between. Only 64% printed at the profile speed; Orca slowed the rest for
small loops, overhangs and layer time.

| Outer wall speed | Predicted vibration | Outer-wall time |
|---|---|---|
| 100 | -11.3% | +15% |
| 104 (quietest from 80 up) | -12.6% | +12% |
| 120 | -1.7% | +4% |
| 140 | -0.3% | -3% |
| 160 | +14.1% | -8% |

These compare with what was printed, a mix of 120 and 144 mm/s profiles.

**Little history.** Compared with the choice from all 21 files, the choice from 2 random files was
within 0.4% in 9 of 10 draws, and from 1 file within 3.1%. With no history, taking the speed whose
worst wall direction is lowest also gave 104. Weighting all angles equally did badly (picked 80, 12%
worse). Wording: "Not enough print history yet, but we suggest ...".

## 2. Motor driver (chopper) tuning

Tool: [chopper-autotune](https://github.com/anton-vinogradov/chopper-autotune) 1.1.0, unsaved run.
Values are tbl/toff/hstrt/hend.

- Motor A best 1/2/3/3, motor B best 1/4/3/5: 7.3% and 6.4% below Klipper's defaults.
- Against the 1/1/5/3 that klipper_tmc_autotune had set, by Shake&Tune (before, tuned, before):
  -26% at 2-30 mm/s, -13% at 32-60, -4% at 62-100, no change above. Repeat scatter about 2%.
- Predicted on real outer walls: about 5% less vibration, against 13% for the speed change alone.
- **Untested:** Klipper's defaults may give most of the gain over klipper_tmc_autotune's values.
- `[autotune_tmc]` rewrites the registers at every Klipper start, so a saved tune needs it removed.
- A run took about 74 minutes here, not the 32 the tool estimated.

## 3. Acceleration

From Klipper's own smoothing formula at 0.12 mm, square corner velocity 5 (calculated):
X (MZV 79.8 Hz) 18,760 mm/s^2, Y (EI 66.4 Hz) **8,212**. The Fast profile uses 10,000 for inner walls
and 17,000 by default, so it is over the Y limit on walls.

## 4. Flow decides how much time can be won

**HelixScreen has no max flow test.** It stores a limit per material and per head
(`docs/devel/MAX_VOLUMETRIC_FLOW.md`), typed in or taken from Orca's generic profiles.

Slicer runs (Orca 2.5.5, V0 Fast profile, 20 mm tall solid blocks, 10% infill, 3 walls):

| Block | Now | Quality | Both | Both, flow limit 25 |
|---|---|---|---|---|
| 40 x 40 | 13m 41s | +5.2% | +4.9% | +1.5% |
| 80 x 80 | 40m 26s | +3.4% | +1.3% | -4.1% |
| 110 x 110 | 70m 04s | +2.7% | +0.1% | -6.1% |
| 160 x 160 | 136m 48s | +2.0% | -1.1% | -8.1% |
| 220 x 220 | 246m 41s | +1.5% | -1.9% | -9.4% (23 min) |

- Quality: outer wall 104, wall acceleration 8,000. Both: outer wall 104, outer 5,000 and inner 6,000
  acceleration, sparse and solid infill 400 mm/s. Flow limit 18 mm^3/s unless stated.
- Two small real parts (4 g and 9 g) got 2-9% slower with Quality and did not win it back with faster infill.
- The bigger the part, the bigger the win. Owners of 300 mm and larger printers gain most.
- Infill at 225 mm/s already sits at the 18 mm^3/s limit, so faster infill does little without more flow.
- **Not measured:** whether the V0 can do 25 mm^3/s.

### Max flow test, two stages (proposed)

1. **Ceiling.** Purge a fixed length at rising flow and weigh each blob. The weight falls when the
   extruder starts to slip. Per filament, temperature and nozzle. Needs a 0.01 g scale.
2. **Strength.** Print upright bars at several flows below the ceiling and snap them across the
   layers with a hanging scale. Bonding may weaken before the weight falls. Layer time and fan must
   be the same for every bar, or the test measures cooling.

Use the lower result with a margin. Test temperature too: hotter may allow more flow.
Orca has one flow limit per filament, so a lower limit for walls has to be set through wall speeds.

## 5. What Orca allows (2.5.5)

- `orca.host.preset.process.begin_update()`, `.set(key, value)`, `.commit()` edit the active preset in
  the window and leave it unsaved. Filament and printer presets have the same calls.
  `docs/devel/PRESSURE_ADVANCE_TUNING.md` § OrcaSlicer still says preset access is read-only.
- Runs only from a Script capability, on its worker thread.
- `outer_wall_speed` is a list, one entry per nozzle variant.
- Return `skipped()` for an expected problem. `failure()` unloads the plugin until it is reactivated.
- The network permission covers a host on all ports. The printer preset's `print_host` is readable
  (seen in source, not run). The host must be known when the plugin loads, or be granted at run time.
- **Unknown:** whether a plugin can start a slice and read the time estimate.

Prototype proven on a virtual desktop: choices shown, 104 applied and marked modified, preset file
unchanged on disk, thin-history wording, and no change when the server is down or sends 900 mm/s.

## 6. The wall test print

`v0_wall_speed_test_ASA.gcode`: a 40 mm tall octagon ring, eight 5 mm bands with a groove between.
From the bottom: 120, 100, 140, 170 mm/s, each with current then tuned driver registers.

Predictions to check, written before the result was known:
- The 170 bands look worst on the straight faces. If they do not, vibration does not limit wall quality.
- On the 45-degree faces the 120 bands look worst, and 140 looks better than 120.
- Current against tuned drivers is hard or impossible to see at these speeds.

## Order of work, if it goes ahead

1. Judge the wall print. 2. Max flow test. 3. Wall speed and acceleration in the plugin, against the
open profile. 4. Speeds that follow from flow. 5. Pressure advance and flow ratio into the filament
profile. 6. Repeat on a second, larger printer before trusting any default.

Left out until something measures them: retraction, cooling, temperature.

## Raw data

Scripts, the per-speed measurements, Shake&Tune images, the test file, the plugin and its
screenshots: `.claude/scratchpad/profile-tuning-2026-12-28/` in the main checkout on thelio, with a
copy on zeus under `~/helix-research/profile-tuning-2026-12-28/`.
