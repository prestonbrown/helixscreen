# First-Layer Coach (#1840)

Status: approved 2026-12-07 (Preston), being built. Deleted in the change that ships the work (`docs/CLAUDE.md`).

## Intent

Setting Z offset today means printing something, kneeling at the printer with a flashlight and
babystepping by feel. First-Layer Coach turns that into a guided, on-request calibration routine:
HelixScreen prints a flat test of strips at a ladder of Z offsets, talks the user through watching
it, lets them back off at once when it gets too low, and then walks them through judging the
finished strips by touch against drawings of too high, right and too low. The chosen offset is saved
the way every other calibration result on that printer is saved.

Two outcomes count as success (Preston): the user ends with a good offset in one or two runs, and
the user learns what a good first layer looks and feels like. Seeing too high, right and too low side
by side, on their own printer and filament, serves both.

## Goals

- An on-request routine in the calibration catalog (`src/printer/calibration_catalog.cpp`), beside
  pressure advance tuning, for any printer HelixScreen can start a print on.
- Works with no camera. The user is the judge; the screen coaches.
- Covers a printer that is far off: up to about 0.2 mm either way.
- Never gouges the bed through its own doing: the safe end always prints first, and the user can back
  off at any moment.
- Saves like the other calibration routines, through the existing Z-offset persistence
  (`include/z_offset_persistence.h`, `ZOffsetCalibrationStrategy`).

## Non-goals

- Judging the result from the camera. There is not enough compute on these boards for local image
  interpretation. A camera crop that follows the nozzle may come later as a viewing aid only.
- Per-tool Z offsets on tool changers (`src/printer/tool_offsets.cpp`). Version 1 tunes the offset
  the ZOffset step tunes: the machine-wide one, with the head that is mounted.
- Replacing probe-based Z calibration (`PROBE_CALIBRATE` and friends). This complements it: probe
  calibration finds the trigger point, the coach tunes the squish.

## Anti-goals (failure even if it works)

- A nozzle dragging into the bed because a step went lower before the user could react.
- A firmware restart in the middle of the test print (stock Klipper's `SAVE_CONFIG` restarts the
  firmware: it is only ever offered after the print).
- A second copy of the pressure advance tuner's session, band picker and completion logic.

## The run, as the user sees it

1. **Start.** Calibration › First-layer coach. The coach says plainly that this is interactive:
   stay at the printer and watch each strip as it prints.
2. **One question:** "How does your first layer look today?"

   | Answer | Pass | Offsets (relative to the current offset) |
   |---|---|---|
   | About right | fine | +0.050 down to -0.075, 0.025 steps, 6 strips |
   | Too high: round lines, not sticking | coarse, downward | 0 down to -0.25, 0.05 steps, 6 strips |
   | Too low: scraped, see-through | coarse, from above | +0.25 down to 0, 0.05 steps, 6 strips |
   | Not sure | coarse, wide | +0.20 down to -0.20, 0.08 steps, 6 strips |

   Every pass prints its highest strip first and steps down: the riskiest strip is always last.
3. **Printing.** The coach screen replaces Print Status for the test print: a map of the strips with
   the one printing lit and its offset shown, the next step announced before it starts ("next strip:
   0.05 lower"), and two controls that act at once:
   - **Back up one step:** return to the previous strip's offset and stop descending; the rest of the
     strips print at that height.
   - **Back to start height:** return to the offset the run started from, and stop descending.

   Both leave the print running so every strip printed so far can still be judged. The printer's
   e-stop stays where it always is for a true emergency. A coarse pass reminds the user to keep a
   finger on "Back up one step".
4. **Judging.** When the 2 layers finish, the coach walks the strips one at a time: run a fingernail
   across it, look at it, compare with the drawings (too high: separate round lines, gaps, peels off;
   right: flat, lines fused, smooth; too low: ridges, rough, thin or see-through, plowed edges). The
   user taps the best strip. A stopped descent counts too: the strip before the one where they backed
   off is the lowest candidate.
5. **Refine.** After a coarse pass, the coach offers a fine pass (0.025 steps) centered on the chosen
   strip. If the best strip is at either end of a pass, it offers a pass shifted that way.
6. **Save.** The chosen offset is applied and saved through the firmware's own route, exactly as the
   other routines do it. Where that route is `SAVE_CONFIG`, it runs after the print, with the usual
   restart notice.

## Approach: generalize the pressure advance tuner's banded session

The pressure advance tuner (`include/pa_tuning.h`, `src/printer/pa_tuning.cpp`,
`src/ui/calibration/ui_overlay_pa_tuning.cpp`) already is this routine with K instead of Z: it
generates a banded test print, sends a value per band live during the print, restores the original
on abandon, has the user pick a band, recognizes its own prints at completion (`is_tuner_print`,
`src/print/print_completion.cpp`) and saves the result.

Approved approach (A): pull the parameter-agnostic part into a shared banded tuning session and make
the coach its second user. Rejected: a standalone coach overlay (a near-twin of the session, picker
and completion logic), and a plain ScriptedStep catalog routine (no print-time coaching or back-off).

**Shared (one implementation, both routines):**
- The session state machine, today `pa::TuningSession`: Idle, Starting, Printing, Picking, Done;
  ramp versus manual mode; abandon restores the original; pick a band; keep the current value. The
  parameter becomes the caller's: a send function, a format function, the original value.
- The band log and `fit_bands`.
- The band picker screen and its subjects.
- Test-print plumbing already free of K: `pick_machine_macros`, `start_macro_call`,
  `printable_area`, `hold_to_flow_limit`, `estimate_print_seconds`, `machine_ready_lines`, the
  filename recognition behind `is_tuner_print` (one prefix per routine).

**Per routine:**
- PA keeps the tower geometry (bands by layer), K, its ramp defaults and its Moonraker record.
- The coach adds:
  - **Geometry:** one strip per band across a single square about 2/3 of the printable width,
    centered, 2 layers, with small gaps between strips. Strip length and count fit a time budget
    through `estimate_print_seconds` (target: a pass in about 12-15 minutes).
  - **Band progression by position, not layer.** The generated file marks each strip's start with a
    tagged `RESPOND` line; HelixScreen sees it in the G-code response stream and the session advances.
    The file itself carries no offsets.
  - **The value: Z offset**, sent by the coach as `SET_GCODE_OFFSET Z_ADJUST=<step>` at each strip
    start, and the two back-off controls, which set the session to manual at a chosen value (the
    previous strip's, or the starting offset).
  - **The starting question, the pass table above, and the refine logic.**
  - **The judging walk-through** with the three drawings.

## Safety rules

- Every pass prints its highest offset first and descends.
- No strip ever goes below the start offset minus 0.25 mm, nor beyond the printer's own Z limits; the
  pass table is clamped to both.
- The run refuses to start when the current Z offset cannot be read.
- Back-off controls are always on screen while the test prints, and act immediately: the coach sends
  the change the moment they are tapped.
- **Latency the user should know about:** Klipper has already queued about 1 to 2 seconds of moves,
  so any Z change, including the back-off controls, lands after that, the same as babystepping in
  any other interface. The coach prints at a modest first-layer speed to keep that window short in
  distance, and each step is small enough (0.025 or 0.05 mm) to see coming.
- The printer's e-stop remains available for a real emergency; the coach does not replace it.

## Decisions made (Preston, 2026-12-06)

- On request only, a calibration routine; it fits the recent calibration and tuning work (#2150).
- No camera required: a flat 2-layer square about 2/3 of the bed width.
- A ladder of strips rather than a pause per strip (pauses ooze and vary by printer).
- The user needs an immediate "back up a step" or "back to start height", short of an emergency stop.
- Cover changes up to about 0.2 mm, with the starting question choosing the pass.
- Judge by touch, with example drawings of too high and too low.
- Save like the other calibration routines.
- Coach that the process is interactive; camera interpretation is out of scope.

## Left to the builder

- The exact generalization seam in `pa::TuningSession` (template on the value, or a small value
  interface), keeping every existing PA test green through the refactor.
- Strip width, gap and speed, fitted to the time budget and the flow limit.
- The coach screen's layout at 800x480 and at the smallest breakpoint, measured with `ctl geom`
  before drawing (root `CLAUDE.md` § Design Work Here), reusing existing components.
- The three drawings (SVG or LVGL-drawn), and their wording, in every shipped locale.
- Mock support so the whole run can be driven headless under `--test` (strip markers in the mock's
  G-code response stream, `homing_origin` updates on `SET_GCODE_OFFSET`).

## Open questions

- Which printer to prove it on first (Preston: not decided).
- Whether the Z step for "Not sure" should stay at 0.08 mm or use more strips at 0.05 mm with a longer
  run.
