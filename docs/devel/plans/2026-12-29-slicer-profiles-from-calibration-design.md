# Slicer profiles from calibration (1.2)

Status: agreed with Preston 2026-12-29, ships in 1.2: phases 1 to 3, and phase 4 if it is ready before the release
candidate.
Evidence: `docs/devel/printer-research/PRINTER_MEASURED_PROFILE_TUNING.md`.

## Intent

Calibration today ends on the printer. The slicer never hears about it, so a well-calibrated printer is still
driven by a generic profile. This is the last step of calibration: the printer's measurements become
OrcaSlicer profiles made for that printer.

## How it fits the 1.2 calibration work

| 1.2 already has | What it gives the profile | Missing |
|---|---|---|
| Input shaper | Wall acceleration limit, from the weaker axis | Compute and publish it |
| Max flow, stored per material and head | Speed cap for every line type | **A test that measures it** |
| Pressure advance per lane | K. Orca's own value overrides the lane's at print start | Turn it off or match it in a Helix filament profile |
| Flow ratio, skew and shrinkage | Filament profile values | Publish them |
| Rotation distance | Nothing directly; it must be right before a flow test | A prerequisite line |
| Vertical Artifact Check | Wall speeds to avoid | Follows motor ripple only, and is right about it on the V0's straight walls. It misses the belt-tooth stripes |
| Test cube | The same part before and after | Print it with the new profile |
| Shared test print rules (`add_test_print_commands()`) | Start, end, fan and flow for the new prints | Use them; no second copy |
| Calibration screen and step catalog | The place for the new tiles | Two or three catalog rows |

## Pieces

1. **Printer facts.** One versioned document in Moonraker's database, built by one function from the stores that already
   exist. Every fact has a value, unit, source (measured, typed, generic), date and conditions (material,
   temperature, nozzle). Not a second copy of the calibration history, whose only writer is the guided run.
2. **Max flow test**, a new calibration step: one layer of flat, labeled patches, each at one steady flow, in mixed order,
   then tap the last clean one. Our own design, not a copy of Orca's ramped tower. The result saves to
   the existing max flow setting, so the PA towers and purges gain from it too, even for people without Orca.
3. **Wall speed test**, a new step: the small labeled octagon, then tap the best band.
4. **Flow ratio and top speed test** (candidate): eight labeled pads, four flow ratios at two top speeds, whole pad at its ratio.
   One V0 print showed that speed mattered more than flow. The result goes to the filament's flow ratio, which also
   changes the walls, and to the profile's top speed.
5. **Slicer profiles tile**, last on the Calibration screen: which facts are known, which test would add the most, and how to
   get the plugin (QR code). No new row on a shared settings page.
6. **Orca plugin**: reads the facts and the open profile, applies the rules, shows old, new and why, and adds
   "Helix Fast" and "Helix Draft" as separate profiles. The user's own profile is never changed. The rules live
   here, because only the plugin sees the open profile.

## The path, start to finish (Preston, 2026-12-29)

One path runs from the first calibration to the new profile, in the order each result feeds the next:

rotation distance > heaters > Z offset > bed mesh > belts > input shaper > **max flow** > pressure advance > **flow ratio and
top speed** > **wall speed** > **slicer profiles** > tolerance part

Max flow comes first because its patches run at a steady flow, where pressure advance hardly matters, and the pressure advance
towers pick their speeds from it. Pressure advance comes before anything judged on short lines or corners: on the V0, tops and
hole fits judged with it wrong had to be printed again.

- **Start anywhere.** Each step shows its result and date. The path opens at the first step without one; any step can be opened on its own.
  It spans days, so progress is stored, never held in the open screen.
- **Mark as done.** For a step tuned elsewhere. It asks for the value when the profile needs one, and shows as
  "Marked done", never as measured. Marked done without a value: the profile keeps its own setting and says so.
- **Automate wherever the hardware can.** A step is measured when the printer has the sensor, else read by the user off a labeled print.
  Works today: input shaper with an accelerometer, Gauge PA with a nozzle force sensor. To test: max flow
  from a force sensor or a filament motion sensor, and reading a print by camera.
- **Suggest a repeat** when what a result depends on changed: nozzle, hotend, belts, filament.

Builds on the catalog, the Calibration screen and `CalibrationHistory`. New: only the guided run writes the history today,
so steps run on their own, and steps marked done, must write it too; and the guided run drives four steps, all unattended after
the first, while test prints need a clear bed and an answer from the user.

## No guesswork (Preston, 2026-12-29: "EVERYTHING needs clear measurement/labels")

- Every test print carries its values, units and orientation in the plastic, joined to the part so they stay with it.
- The screen shows the same picture with the same labels, and what good and bad look like. The user taps what they see.
- Never ask for a ruler, a formula, a count of layers, or a number the printer already knows.
- Every shown value has its unit and its source: measured, marked done or generic, with the date.
- A test print that changes a printer setting puts it back at the end, and after a cancel or an error.
- Small pinholes where thin walls meet are the slicer's, not the profile's. They never count against a result.
- "None of them are good" and "all of them are good" are answers too, each with a next step.

## What the plugin prototype settled (2026-12-29, Orca 2.5.5)

- Adding profiles works, and never touches the user's own.
- They are snapshots of the open profile, so the plugin says when the original has changed since, and offers to update them.
- **It must add a filament profile too,** with the measured flow limit. Without one Orca keeps its own lower limit and
  Draft gains almost nothing. The table shows speeds after both limits, never a speed Orca will not reach.
- It shows the time saved on the user's own part, per group of changes: it slices in the background (PRINTER_MEASURED_PROFILE_TUNING.md § 5).

## Rules that keep it honest

- Suggest only from a fact. No fact: keep the profile's value and say which test would supply it.
- Wall speed changes only after the user's own wall test, until other printers confirm a rule that predicts it.
- Travel speed, travel acceleration and infill acceleration go to 90% of Klipper's `max_velocity` and `max_accel`
  (Preston, 2026-12-29). Walls stay at the shaper limit. Never lower a value the profile already has.
- Klipper's limits are what the owner typed, not what the machine was proven to do, and a skipped step ruins a print. A
  profile goes to them only for a printer whose limits have been run at speed; a skip test (home, fast moves, home
  again, compare) is a candidate step.
- A profile whose real gain is tiny says so.
- **Fast** keeps the layer height and line widths. **Draft** trades quality for time, with thicker layers and wider lines, and its
  description says so: visible layer lines, less fine detail (Preston, 2026-12-29).
- The facts are untrusted input: anyone on the LAN can write Moonraker's database. The plugin checks type and range of
  every value, writes only settings from a fixed list, and never copies text from the printer into G-code fields.

## Phases

| Phase | What | Gate |
|---|---|---|
| 1 | Rules as a pure script, run on V0 and K2 data; plugin prototype adding profiles | Answers look right to Preston |
| 2 | Printer facts, max flow test, acceleration limit | V0 and K2 |
| 3 | Slicer profiles tile and the plugin, first public beta | One real part printed with each profile on two printers |
| 4 | Wall speed test | Useful on a CoreXY and a bed slinger |
| 1.3 | Strength bars, measuring a photo, print history suggestions, opt-in sharing of results | |

Phases 1 to 3 are the 1.2 feature. Phase 4 joins if it is ready before the release candidate, when features freeze.

## Max flow test: ours against Orca's

Orca (2.5.5, `Plater::calib_max_vol_speed`) prints a one-wall spiral whose speed rises with height; the user measures the
height of the first fault and converts it. Ours holds each flow steady, so no measuring or math, and mixed order keeps
slow heat drift from looking like a flow limit. Ours has gaps too: it steps 2 mm^3/s or more where Orca ramps in
small steps, and one layer pressed onto the bed says nothing about layer bonding. Test B below covers the first; the 1.3 strength bars cover the second. Run side by side on the V0 (2026-12-29)
they agreed: ours 21 clean and 22 bad, Orca's first gap at about 21.7 mm^3/s.

### Two tests: A finds the area, B the number (Preston, 2026-12-29)

Shipped flow limits are often conservative, so the stored limit is where A starts, never its ceiling.

- **A, wide.** Eight patches, each about 30% above the one before, from a little under the stored limit to several times it.
  For a stored 12: 10, 13, 17, 22, 28, 37, 48, 62. The top is cut to what the heater and extruder could plausibly do.
- **The start value is filled in and editable** (Preston, 2026-12-29), with where it came from: the last result, the stored limit, or a
  generic value for the material. Changing it redraws the patch list before printing. Values outside what the heater
  and extruder could plausibly do are refused with the allowed range. A typed start changes this test only, never the stored limit.
- **Generic start:** 15 mm^3/s for PLA, ABS and ASA on a modern hotend. Preston's field estimate: most do 20 or more with PLA and
  16 to 18 with ASA, some far more; the V0's ASA result was 18. Today's shipped defaults are Orca's generic 12.
- **Stock printers get a start value per model and material in the printer database**, taken from the vendor's own Orca profiles.
  `max_flow::limit_for()` gains that source between the product's and the type's. Voron, RatRig and other self-built
  printers have no stock hotend, so they get the generic start and the test.
- **B, fine, optional.** Evenly spaced patches between A's last clean one and its first bad one, both included, so B also
  checks A. Offered with its time and what it could gain.
- **Stopping after A is fine.** The result is A's last clean value, which is safe and maybe low.
- All clean: offer A again, higher. None clean: offer it lower, and point at temperature, a partial clog or rotation distance.
- Every patch must last long enough to outrun the heat already in the nozzle, so faster patches get more filament. The time
  needed is not measured yet; the V0 patches ran 16 to 40 seconds.
- The profile uses the result less a margin. The size of the margin waits for the strength bars.

The V0 has done both by hand: 12 to 28 found 18 clean and 22 bad, and the next run covers 18 to 21.

## Orca data, refreshed every release (Preston, 2026-12-29)

`make regen-filaments` already imports temperatures, flow limits and ids from pinned Orca tags. The pin is v2.4.1; Orca is at
2.5.5, and no release step ever moves it.

- **Add per printer model:** the flow limit per material at each nozzle size. Facts only, as the importer does now: no Orca profile
  file is copied or shipped, and `_attribution` names the tag.
- **When:** on main during each release's beta, never at the release candidate or in a point release.
- **How:** move both pins to the newest stable Orca tag, regenerate, and review a short report of what changed: values
  that moved by more than 20%, products added, products gone. Hand-added rows and existing ids must survive (#2026).
- **A user's own value or test result always wins** over a refreshed default.
- `make release-gate` warns when the pin is behind the newest stable Orca tag. It never blocks.

## Open

- Where the plugin lives, how it updates, and who signs it.
- Orca's Plugins dialog did not open in some sessions on a virtual desktop. It opens on Preston's real desktop (2.5.5, Linux).
- Background slicing on Windows and macOS.
- Oldest supported Orca: 2.5.5 is the only version tested. Other slicers and Orca forks are out for 1.2.
- Printers whose Moonraker needs an API key, and more than one printer in Orca.
- Printers with a nonlinear pressure advance (Kalico `tanh`/`recipr`) already adapt it to flow. Orca's own value, fixed or
  adaptive, sends a bare `ADVANCE=`, which replaces one term and keeps the tuned offset. The Helix filament profile must leave
  Orca's pressure advance off there.
- How filament values (max flow, K, flow ratio, shrinkage) map to a filament profile when one profile serves two printers.
- Label the Vertical Artifact Check as motor ripple only, or add belt teeth, before its result feeds a profile.
