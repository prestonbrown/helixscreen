# Tuning a slicer profile from what the printer measured

Research record, 2026-12-28, measured on a Voron V0 with OrcaSlicer 2.5.5. A plugin prototype works;
no feature is approved or scheduled. **Next gate:** the printed wall test below. If walls that differ in measured vibration look the
same, the wall speed part is dropped. The flow part does not depend on it.

## Result of the first wall print: the vibration measure was wrong

By eye, one ASA print, face orientation not marked: every band looked good. Vertical artifacts got finer
from band 5 (140 mm/s) up and were finest in bands 7-8 (170), on faces in both directions. The 170 bands
showed one or two stronger lines next to the left end of each face.

**The main prediction failed.** 170 has the highest measured acceleration on straight walls and looked best.
Likely reason (fitted after seeing the result, so not yet proven): a wall shows how far the nozzle moved, not
how hard it shook. Ripple frequency rises with speed, so the same acceleration moves the nozzle by
1/speed^2 as much. Relative movement, X/Y wall at 100 mm/s = 100:

| Wall | 60 | 80 | 100 | 120 | 140 | 170 | 200 |
|---|---|---|---|---|---|---|---|
| X/Y | 281 | 207 | 100 | 73 | 58 | 64 | 34 |
| 45 degrees | 265 | 107 | 78 | 96 | 49 | 41 | 31 |

This assumes all the shaking is ripple locked to motor speed; the recordings are broadband.

- **Do not use the acceleration-based speed suggestions in section 1** (104 mm/s as "quality", 160-185 as speeds
  to avoid). By movement, 140 and up is better, and slow walls are the worst.
- The Vertical Artifact Check thresholds are also in acceleration. It flags about 166-179 mm/s on a Voron, close to
  the speed that looked finest here. Worth checking against a print before trusting its warning.
- The lines after the corners fit ringing or the 4.8 mm the head needs to reach 170 at 3,000 mm/s^2. The left
  end is where the nozzle enters each face. Measure their spacing: about 2.1-2.6 mm means ringing.
- Next print: smaller, faces marked, 100 to 200 mm/s, with the acceleration varied separately.

## Second wall print: faster is smoother, and the stripes match the belt teeth

Labeled octagon, 25 mm faces, 100/140/170/200 mm/s at 3,000 and 8,000 mm/s^2, equal layer time. Measured from
photos of two 45-degree faces (D, F): face flattened, brightness averaged down each band, and only patterns
that repeat through the band's height counted. Straight faces are below.

Stripe strength at 1.41 mm spacing, percent of brightness (3,000 / 8,000 mm/s^2):

| Face | 100 | 140 | 170 | 200 |
|---|---|---|---|---|
| D | 7.9 / 6.4 | 1.3 / 1.6 | 0.7 / 0.0 | 0.0 / 1.1 |
| F | 3.7 / 2.2 | 2.6 / 1.5 | 1.2 / 0.6 | 0.8 / 0.0 |

- Predicted before printing: 200 finest, 100 worst. That held on both faces. 170 and 200 are too close to rank.
  Values near 1 are about the noise level, and light angle affects contrast, so compare within a face only.
- The strongest spacing at 100 and 140 is about 1.4-1.5 mm at either speed, so it is fixed to the belt path, not to
  time. GT2 teeth are 2 mm apart, and a 45-degree wall moves one belt 1.41 times the wall length: 2 / 1.41 = 1.41 mm.
  **Belt teeth meshing on pulleys or idlers are the source.**
- Test of that: a straight wall should show 2.0 mm spacing. It does (next section).
- Driver tuning cannot remove these lines, and the Vertical Artifact Check does not look for them: it
  follows 1x, 2x and 4x of the 0.8 mm electrical cycle only.
- Acceleration: 8,000 was weaker in all four pairs on F, in two of four on D. Not settled.
- The lines next to the corners were not separable from edge shading in these photos. By eye they vary from
  corner to corner and with speed. That fits ringing: each corner pushes the head in a different direction, so it
  excites X and Y differently, and the spacing is speed / resonance (at 66-80 Hz: 1.3-1.5 mm at 100 mm/s,
  2.5-3.0 mm at 200). Belt-tooth lines keep one spacing at every speed.
- **Untested rule:** teeth pass at speed / 2 mm on straight CoreXY walls and speed / 1.41 mm on 45-degree walls, so
  lines should peak where that meets the frame resonance the input shaper already measured. For this V0
  (66-80 Hz): 133-160 mm/s straight, 94-113 at 45 degrees. The 45-degree result fits. The first print, where straight
  walls seemed to improve from 140 up, may not. If the rule holds, shaper results alone could suggest a wall speed.

### Straight faces measured: two stripe sources

Faces C, G and A, same method, scale about 2% high (both spacings read 2% over).
Percent of brightness at 3,000 / 8,000 mm/s^2, near 2.0 mm (belt teeth) and near 0.8 mm (motor electrical cycle):

| Face | Spacing | 100 | 140 | 170 | 200 |
|---|---|---|---|---|---|
| C | 2.0 | 0.4 / 0.6 | 0.6 / 0.9 | 1.8 / 1.9 | 0.4 / 0.4 |
| G | 2.0 | 1.0 / 0.3 | 3.3 / 2.0 | 3.0 / 2.8 | 1.7 / 0.9 |
| A | 2.0 | 1.6 / 1.1 | 1.4 / 1.7 | 0.0 / 0.0 | 0.1 / 0.8 |
| C | 0.8 | 0.4 / 0.3 | 1.0 / 1.6 | 2.5 / 1.9 | 0.3 / 0.2 |
| G | 0.8 | 0.3 / 0.6 | 2.3 / 2.3 | 3.8 / 4.2 | 1.5 / 1.0 |
| A | 0.8 | 2.1 / 1.6 | 0.3 / 0.0 | 2.3 / 3.0 | 1.3 / 0.8 |

- 2.0 mm on straight walls was predicted before the photos (1.41 on 45-degree walls): belt teeth confirmed as a source.
- The 0.8 mm lines are motor ripple. They peak at 170 on all three faces, where the Vertical Artifact Check warns (166-179).
  So that check is right for straight walls, and driver tuning may help these lines, not the 2.0 mm ones.
- Straight walls are worst at 140-170, 45-degree walls at 100. 200 is good on both. One part, one printer, photos only.
- The rules script's 156 mm/s outer wall lands in the worst range. Prefer 200 where flow allows (0.2 x 0.4 mm: 14.3 mm^3/s;
  0.28 x 0.45 mm needs 21.8, over the V0's limit; 0.28 x 0.4 needs 19.0).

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

**Limit of this analysis.** Speeds allow for acceleration but not for slowing at corners, so small detailed
parts are overstated. A K2 Plus toolpath simulation averaged 25-32 mm/s inside small lettering with walls
set to 100. A real feature needs the planner's actual speed.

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
- **The V0 cannot do 25 mm^3/s with this ASA at 260 C** (next section), so its real gains are the flow 18 columns.

### Flow ceiling, first run (V0, black ASA, 260 C, 0.4 mm nozzle)

Eight single-layer patches, each 205 mm of filament (0.51 g), 0.9 x 0.4 mm lines, printed in mixed order. Judged from
a photo; not weighed.

| Flow, mm^3/s | 12 | 14 | 16 | 18 | 22 | 24 | 26 | 28 |
|---|---|---|---|---|---|---|---|---|
| Result | clean | clean | clean | clean | 3 gaps | about 10 gaps, wavy lines | many gaps | gaps throughout |

- Highest clean value 18, first failure 22; the fine run below fills in 18 to 21. Skips were audible around the 26 patch.
- The nozzle stayed within 1.5 C of its target and the heater peaked at 88%, so heater power was not the limit.
- The first lines of each failing patch are good: plastic melted during the 10 s pause hides the limit briefly. A test
  patch must be long enough to use it up.
- A photo misses slight under-extrusion, and a clean patch says nothing about layer strength.
- Orca's `filament_max_volumetric_speed` includes the filament flow ratio (checked in sliced G-code), so a result from
  this test can be entered as it is.
- Flat patches need no scale to find a gross failure, and cannot be hit by the toolhead as tall blobs can.

### Flow ceiling, labeled fine run (V0, black ASA, 0.4 mm nozzle)

Same line size, 1 to 2 mm^3/s steps, two temperatures, patches 28 lines of 40 mm with a printed label. Judged from one photo.

| 260 C | 18 | 19 | 20 | 21 | | 270 C | 20 | 22 | 24 | 26 |
|---|---|---|---|---|---|---|---|---|---|---|
| Result | no gaps | no gaps | no gaps | no gaps | | one short dent | no gaps | 5 gaps | about 14 gaps, wavy lines |

- With the first run (3 gaps at 22), the first failure is between 21 and 22 at 260 C, and between 22 and 24 at 270 C.
  So 10 C more buys about 1 to 2 mm^3/s.
- The gaps are all about the same length with a clean start and end, which fits the extruder skipping back.
- Tiny nicks appear in most patches, 18 included, so a nick alone does not mark the limit. A gap showing the plate does.
- 10% under the highest clean value gives 19 at 260 C and 20 at 270 C, close to the 18 already in the profile. On this
  printer more flow is not where the time is; thicker layers are. Strength at these flows is untested.
- Labels printed on top of a tab failed on 2 of 8 patches (18 at 260 C, 26 at 270 C). Print the digits straight on the
  plate, larger and two layers high.

### Orca's own flow test beside ours (same V0, spool, 260 C, 12-29)

- Orca 2.5.5's model, one wall 0.7 x 0.32 mm, 17 mm^3/s plus 0.5 per mm of height, scaled to the bed as Orca does.
  Preston canceled it at 12.4 mm (23.2). Skips were heard by 9.8 mm (22 mm^3/s; commanded flow read from the printer).
- First visible gap at about 9.4 mm, scaled from a photo: 21.7 mm^3/s. Our patches: 21 clean, 22 with gaps. **They agree.**
- Each was run once. Ours needs no measuring or math, and each patch carries its flow; Orca's needs a height and a formula,
  and fills a V0 bed. Ours stays coarser (1 mm^3/s steps).
- Rules script since: max flow 21 with a 10% margin, outer wall 200, and the outer line stays narrow when a wide one
  would not let the wall reach its best speed.

### Printed parts: fit and top surface (V0, black ASA, 260 C, 12-29)

Orca's Tolerance Test, one part per row, fit judged by hand with the part's own 6 mm key. `linear_advance` was 0 instead of the
configured 0.0183 on the first three, left behind by the flow test, so those compare only with each other.

| Profile | 0.05 mm hole | 0.1 | 0.2 | Print time |
|---|---|---|---|---|
| Preston's Fast, 0.20 | no | tight | easy | 11:57 |
| Helix Fast, 0.20 | goes in, except the key's elephant foot | not reported | not reported | 11:45 |
| Helix Draft, 0.28 | very tight | tight | fine | 8:32 |
| Draft V2: flow 0.95, top 50 mm/s, advance restored | tight, goes in | not reported | not reported | 8:31 |

- Draft fits about as well as the normal profile and takes 29% less time on this part.
- Top surface pads, 0.28 mm layers, flow ratio 0.90 / 0.95 / 1.00 / 1.05: at 60 mm/s 0.95 is the most even and 1.05 ripples; at 150 mm/s
  every pad is uneven and 1.00 already ripples. Read from photos.
- Every pad has a coarser band about 3 mm wide along its walls at both speeds. Cause unknown.
- **Pinholes where thin walls meet** are partly the slicer's: Orca plans 82% of the needed plastic at the necks between the holes
  (73% with Classic walls), 97% where the hole walls meet the back wall, 100% on a plain wall. A K2 Plus with a 0.6 mm nozzle shows
  them too. On the V0 they closed with `linear_advance` at 0, so pressure advance probably widens them.

### Speed-first profile (sliced, not printed)

Thicker, wider lines reach the flow limit at a lower speed, so the speed can stay in a quiet window
while the hotend runs at its limit. Speed that reaches 18 / 25 mm^3/s: 0.2 x 0.4 mm line 252 / 350 mm/s,
0.28 x 0.45 mm line 165 / 229, 0.3 x 0.5 mm line 138 / 191.

| Part | Fast now | 0.2 mm, flow 18 | 0.2 mm, flow 25 | 0.28 mm, flow 18 | 0.28 mm, flow 25 |
|---|---|---|---|---|---|
| 4 g part | 8m 44s | 8m 15s | 8m 03s | 6m 40s | 6m 15s |
| 9 g part | 26m 49s | 24m 52s | 24m 31s | 19m 33s | 18m 46s |
| 110 x 110 x 20 block | 70m 04s | 65m 32s | 59m 47s | 58m 19s | 50m 48s |
| 220 x 220 x 20 block | 246m 41s | 230m 15s | 208m 50s | 206m 33s | 179m 08s |

All four variants: outer wall 140 mm/s at 8,000 mm/s^2, inner walls and infill 500 mm/s requested (the
flow limit sets the real speed), inner wall acceleration 17,000, top surface 250 mm/s.

- Layer height wins more than flow: 0.28 mm at the present limit saves 16-27%, on small parts too.
- Outer walls avoid 160-185 mm/s: an X/Y wall peaks at 170 (3199). 140 (1942) is the fast end of the quiet
  range. Near 200 it falls to 2344, a possible second window. The sweep ends at belt speed 283 mm/s.
- Infill is hidden, so resonance there matters little for looks. Noise and lost steps are untested.
- 17,000 on inner walls is over the Y shaper limit and may show through the outer wall.

### Max flow test, two stages (proposed)

1. **Ceiling.** Purge a fixed length at rising flow and weigh each blob. The weight falls when the
   extruder starts to slip. Per filament, temperature and nozzle. Needs a 0.01 g scale.
2. **Strength.** Print upright bars at several flows below the ceiling and snap them across the
   layers with a hanging scale. Bonding may weaken before the weight falls. Layer time and fan must
   be the same for every bar, or the test measures cooling.

Use the lower result with a margin. Test temperature too: hotter may allow more flow.
Orca has one flow limit per filament, so a lower limit for walls has to be set through wall speeds.

### Rules script, first run (sliced, nothing printed)

`rules.py` in the raw data turns facts and a profile into changes with reasons. Results on the V0 and K2 Plus profiles:

- With no facts it changes no speed or acceleration, and names the test for each gap.
- Ludicrous on the V0: outer wall 156 mm/s, not 170, because 18 mm^3/s less a 5% margin caps a 0.45 x 0.28 mm line.
- K2 Plus, 0.6 mm nozzle, Hyper PLA at Orca's stock 23 mm^3/s, from "0.24mm Optimal - Strength":

| Part | Now | Hidden lines at the flow limit | 0.42 mm layers, wider lines | 0.42 mm and flow 40 |
|---|---|---|---|---|
| 9 g at 0.2 mm (`d`) | 29m17 | 29m01 | **20m43** | 19m14 |
| 110 mm block | 1h31 | 1h22 | **1h11** | 53m |

- So thicker layers help even near the flow limit, and that K2 profile leaves 11% on a large part by running inner walls and
  infill below it. Fast therefore raises those too.
- The block uses 11% more filament at 0.42 mm. The table shown to the user needs a filament column.
- Wall acceleration for the K2 comes from an older Y shaper result (MZV 39.6 Hz, 4,620 mm/s^2). No K2 print has checked it.

### Where the time comes from (V0, ASA, sliced one group at a time, 12-29)

Compare against Orca's **stock** 0.20mm Standard profile and stock ASA limit (12 mm3/s), not against a
profile someone already tuned. Outer walls at 200 mm/s in Fast and 179 in Draft, flow limit 17.1.

| Part | Stock | Fast | Draft | Owner's tuned profile | Fast from that |
|---|---|---|---|---|---|
| Tolerance test, 2.6 g | 13m23 | 10m26 | 7m48 | 10m39 | 10m24 |
| Real part, 9 g | 34m36 | 27m38 | 23m07 | 26m49 | 26m08 |
| 80 mm block, 32 g | 1h06m45 | 49m05 | 45m26 | 40m25 | 38m58 |

Saved by each group from stock, added in this order (the order shifts the split, not the total):

| Group | 9 g part | 80 mm block |
|---|---|---|
| Inner wall and infill speed, from flow | 0:19 | 4:57 |
| Acceleration, from the input shaper | 5:19 | 10:51 |
| Travel | 0:43 | 0:11 |
| Outer wall speed | 0:37 | 1:41 |

- Acceleration is most of the gain. Outer wall speed is chosen for looks.
- Printed, 9 g part, same spool: stock 35m15 (34m36 estimated), Fast 28m27 (27m38 estimated). Saved
  6m48, 19%, against 6m58 estimated. Both used 3829 mm of filament.
- Judged side by side by the owner (12-30): largely indistinguishable, surface finish basically the
  same, so 8000 mm/s2 and 200 mm/s on outer walls pass on this part. Both lifted at the thinnest
  corner. One part, one material, one printer.
- Enlarged photos show small differences on the Fast part: more wisps in the narrow slit, and a wider
  rough band where the top lines turn at the edge. Top surface settings were the same in both files, so
  the band would come from the faster solid layers below, or from the light. Not settled. No ripple
  after corners is visible, but the photos are not sharp enough on the walls to rule it out.
- A sliced file leaves its last `SET_VELOCITY_LIMIT` behind: `max_accel` read 3000 after this print,
  8000 before. Anything that reads the live limit as the printer's own is wrong after a print.
- Klipper also keeps M220 and M221 from print to print. A labeled test resets both.

## 5. What Orca allows (2.5.5)

- `orca.host.preset.process.begin_update()`, `.set(key, value)`, `.commit()` edit the active preset in
  the window and leave it unsaved. Filament and printer presets have the same calls.
  `docs/devel/PRESSURE_ADVANCE_TUNING.md` § OrcaSlicer still says preset access is read-only.
- **A plugin can add new profiles** (run in 2.5.5). It writes preset files to
  `<data dir>/user/<folder>/_local/<bundle id>/process/` and calls `orca.host.preset.bundles.reload_local(bundle_id)`.
  They appear under "Bundle presets > HelixScreen", survive a restart with the plugin off, and a second run updates them.
  The user's own preset files stayed byte-identical.
- **Such a profile can only inherit a system preset.** Orca loads local bundles before user presets, so a child of a user
  preset vanishes at the next start, with only a log line. The plugin inherits the system parent and copies the
  user's settings: a snapshot, which later edits to the user's preset do not reach until the plugin runs again.
- **The filament preset's flow limit caps every speed.** With Generic PLA (12 mm^3/s) Ludicrous printed its outer wall
  at 112 mm/s, not the 164 shown, and saved 1 minute of 14.6. A process profile alone cannot use a measured flow.
- A plugin cannot start a slice or read its time estimate in 2.5.5 (source). Bundle presets do not sync to the user's
  Orca account (source).
- Runs only from a Script capability, on its worker thread.
- `outer_wall_speed` is a list, one entry per nozzle variant.
- Return `skipped()` for an expected problem. `failure()` unloads the plugin until it is reactivated.
- The network permission covers a host on all ports. The printer preset's `print_host` is readable
  (seen in source, not run). The host must be known when the plugin loads, or be granted at run time.
- **A plugin can slice in the background** (run, Linux AppImage, 12-29): `subprocess.Popen` of
  `$APPIMAGE` with fixed arguments, 1.4 s for a 9 g part, the same estimate as by hand. Orca asks once
  per exact command line, so file paths stay fixed. Passing `DEVNULL` raises a second question, for
  `/dev/null`. Started from a window's message handler it is **not** asked about: start it from the
  plugin's worker thread. Windows and macOS not tried.
- Plugin windows get Orca's live colors: `--orca-bg`, `-fg`, `-muted`, `-border`, `-accent`,
  `-accent-fg`, `-font` and `data-orca-theme` on the root element.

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
