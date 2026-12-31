# Wall Speed Test

Printed outer walls show fine vertical lines at some speeds: belt teeth every 2.0 mm on walls along
X and Y and every 1.41 mm on 45 degree walls, motor ripple about every 0.8 mm. Calibration > Wall
speed prints one part with six labeled bands, each with its outer wall at one speed. The user taps
every band that looks clean, and the clean speeds and the speeds to avoid are stored with the
printer for slicer profiles to read.

| File | Role |
|---|---|
| `include/wall_speed_test.h`, `src/calibration/wall_speed_test.cpp` | The speeds, the part, the print file and the stored result. Pure |
| `include/ui_wall_speed_test_overlay.h`, `src/ui/calibration/ui_wall_speed_test_overlay.cpp`, `ui_xml/wall_speed_test_overlay.xml`, `ui_xml/components/wall_speed_band.xml` | The screen; publishes `wall_test_*` |
| `include/generated_test_print.h`, `src/calibration/generated_test_print.cpp` | Shared with the max flow test: the print's parameters, the file's opening and closing, the numbers' strokes |
| `include/ui_labeled_test_overlay.h`, `src/ui/calibration/ui_labeled_test_overlay.cpp`, `ui_xml/components/labeled_test_setup.xml` | Shared with the max flow test: filament and range, printing, following the job, coming back for the pick, the run that waits for one, the setup page |

Tests: `tests/unit/test_wall_speed_test.cpp` (`[wall_speed]`).

## The part

A hollow spaceship, 68 by 55 mm and 39 mm tall: a 3 mm base and six 6 mm bands, the slowest at the
bottom, a groove between them. The stern is the front, 33 mm wide, and the speed is engraved there
only. The outer wall prints that side at 50 mm/s: at a band's own speed each stroke leaves ripples
that fill the numbers (first real print, V0, 2026-12-30).

The other seven sides are the ones to judge, each 25 mm long. **Notches in the base number them**,
one to the right of the numbers and one more on each side after it. They cost the bands no time; a
wide nozzle leaves out the ones that do not fit. What the motors do on each side, as parts of the
wall's speed:

| Notches | Direction | CoreXY, motor A / B | X and Y driven apart, X / Y |
|---|---|---|---|
| 1 | 45° | 1.41 / 0 | 0.71 / 0.71 |
| 2 | 150° | 0.37 / 1.37 | 0.87 / 0.50 |
| 3, 5 | 90° | 1.00 / 1.00 | 0 / 1.00 |
| 4 | 0° | 1.00 / 1.00 | 1.00 / 0 |
| 6 | 30° | 1.37 / 0.37 | 0.87 / 0.50 |
| 7 | 135° | 0 / 1.41 | 0.71 / 0.71 |

On a CoreXY 45° turns one motor alone and 135° the other, so neither stands in for the other. 60°
and 120° turn its motors at the same speeds as 30° and 150°, and need no sides of their own.

- **An outer wall and two inner ones**, one for a nozzle over 1.0 mm, whose third line leaves the
  numbers no room (`number_room_mm()`), no top, no infill, a 5 mm brim. A line is as wide as the
  nozzle and at most 0.2 mm tall: thin lines need little flow, so the flow limit allows more speed.
- **Every band layer takes the same time**, 6 s or what the slowest needs. The inner walls run at
  whatever speed makes up for the outer one, so cooling looks the same on every band.
- **One acceleration for all bands**, 7990 mm/s² (`kAccelMmS2`) or the printer's own when that is
  lower. `ToolpathAccelLimit` tells the odd number from a limit the user set and puts the
  printer's own back, also after a cancel. The end of the file does it too.
- **Pressure advance is not touched.**

## The speeds

Until the user sets a range it is 100 to 250 mm/s. `speed_ceiling()` caps its top: the flow limit in
use (`max_flow::limit_for()`, 8 mm³/s when nobody states one), the printer's top speed, and what a
25 mm side reaches while the speed still holds over 60% of it. A band is never printed slower than
its label: `plan()` refuses speeds over the ceiling. The setup page says what caps the range.

The 60% leaves room for Klipper's `minimum_cruise_ratio` up to that value (0.5 unless set). A printer
set higher slows the fastest bands on short moves; the test does not read that setting.

## The pick

Only a completed print can be judged: a band that was never printed would count as one to avoid.

`LabeledTestOverlay` decides for this test and the max flow test which part is offered. The truth is
one record per test in the printer's database (`wall_speed_run`): the printed values, the filament,
`job_start` and `judgeable`. The file name and `job_start`, the start time in the printer's job
history, tell its job from every other one.

- **It replaces the last one as soon as the printer reports the job**, so a part printed over is
  never offered. A start that fails changes nothing.
- **Progress and the end of a job count for it only while the app knows the job is that one**: seen
  from its start, or found in progress in the history, on a connection that has held since.
- **`settle()` brings it up to date** on every open, job end and reconnect: read the record, find the
  newest job of the file, `judge()`. Completed makes it judgeable, a newer job drops it. A failed
  read keeps the record for the next time.
- **Without a job history** only what this app saw from start to end counts, and a newer print
  started outside HelixScreen is not noticed.
- **A connection lost, or an app restarted, before the history named the job** (the first second or
  so) leaves the print without an identity, and it is not offered.
- **A speed or flow factor other than 100%** while labeled pieces print makes the numbers wrong, so
  the part is not offered. Before the first piece and after the last it does not count: the file
  sets both factors, and an end macro may. A change the app was not there to see is not noticed.
- **The acceleration limit is read again** when the screen opens and before the confirmation. When
  that changes the range, the screen says so and asks again.

"None look clean" is an answer too and stores every printed speed as one to avoid.

## The stored result

Moonraker database, namespace `helix-screen`, key `wall_speed_test`:

```json
{"version": 1, "date": "2026-12-29", "material": "ASA", "best": 188,
 "avoid": [{"lo": 140, "hi": 164}],
 "speeds": [140, 152, 164, 176, 188, 200], "clean": [176, 188, 200]}
```

- `best`: the clean speed that looked best, mm/s: the first band tapped. Absent when no band was
  clean. The fastest acceptable one, for a draft, is the highest in `clean`.
- `avoid`: the speeds that were not clean, neighbors as one range. A single one has `lo` equal to
  `hi`.
- `speeds` and `clean`: what was printed and what was marked. A value written by hand may leave
  them out.

`from_json()` drops anything of the wrong type, out of range or too long: any program on the network
can write the key. The Calibration history gets a `wall_speed` record with the best speed.
