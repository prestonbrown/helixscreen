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

A hollow octagon with 25 mm sides, 39 mm tall: a 3 mm base and six 6 mm bands, the slowest at the
bottom, a groove between them. Four sides run along X and Y and four at 45 degrees, where a CoreXY
moves its belts differently. The speed is engraved on the front and the back only, so the other six
sides stay plain.

- **An outer wall and two inner ones**, one for a nozzle over 1.0 mm, whose third line leaves the
  numbers no room (`number_room_mm()`), no top, no infill, a 5 mm brim. A line is as wide as the
  nozzle and at most 0.2 mm tall: thin lines need little flow, so the flow limit allows more speed.
- **Every layer takes the same time**, 6 s or what the slowest needs. The inner walls run at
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
The printed speeds wait under the key `wall_speed_run` until the user picks.

`LabeledTestOverlay` keeps the run, for this test and the max flow test:

- **From the start of a print** its run is stored in place of the one before it, with a `printing`
  object. A start that fails puts the old one back.
- **After an app restart** the session's start (`resume_labeled_print()`) follows the job again. A
  job that ended meanwhile is offered only when the printer's history says that this very job, by
  file name and start time, completed; without that the run is dropped.
- **A speed or flow factor other than 100%** while labeled pieces print makes the numbers wrong, so
  the part is not offered. Before the first piece it does not count: the file sets both factors.
  A change made and undone while the app was away is not seen.
- **The acceleration limit is read again** when the screen opens and before the confirmation. When
  that changes the range, the screen says so and asks again.

"None look clean" is an answer too and stores every printed speed as one to avoid.

## The stored result

Moonraker database, namespace `helix-screen`, key `wall_speed_test`:

```json
{"version": 1, "date": "2026-12-29", "material": "ASA", "best": 200,
 "avoid": [{"lo": 140, "hi": 164}],
 "speeds": [140, 152, 164, 176, 188, 200], "clean": [176, 188, 200]}
```

- `best`: the fastest clean speed, mm/s. Absent when no band was clean.
- `avoid`: the speeds that were not clean, neighbors as one range. A single one has `lo` equal to
  `hi`.
- `speeds` and `clean`: what was printed and what was marked. A value written by hand may leave
  them out.

`from_json()` drops anything of the wrong type, out of range or too long: any program on the network
can write the key. The Calibration history gets a `wall_speed` record with the best speed.
