# Pressure Advance Tuning

Tuning Klipper's pressure advance (K) by eye on a live test print, plus a plain live
K stepper in the print Tune overlay. Issue: prestonbrown/helixscreen#982. The automatic,
firmware-measured calibration is a separate screen (`include/ui_panel_calibration_pa.h`,
`helix::pacal`); HelixScreen applies nothing from it, the printer does or you copy the value to the slicer.

## Closed lists: ask Preston first

No new measuring method, and no new place a value is stored or read from, without Preston's yes.

- **Methods:** the printed row of Vs judged by eye, the guided nonlinear towers on Kalico
  `bleeding-edge-v2`, the firmware's own measurement (`include/pa_calibration.h`, the
  FlashForge sweep included), the HelixPrint nozzle force gauge (`pa_gauge`).
- **Read from** ([order](#which-value-applies)): print file, lane record, Spoolman filament
  extra, material default in `[save_variables]`, printer.cfg.
- **Also written to:** Moonraker `helix-screen/pressure_advance` (for other clients) and
  calibration history.

## The V pattern

Calibration > Pressure advance opens this test on a printer that does not measure pressure advance
itself. One flat sheet of up to 21 Vs, each at its own K, on `LabeledTestOverlay`, the base it
shares with the max flow and wall speed tests ([WALL_SPEED_TEST.md](WALL_SPEED_TEST.md)).

| File | Role |
|---|---|
| `include/pa_pattern_test.h`, `src/calibration/pa_pattern_test.cpp` | The values, the layout, the print file. Pure |
| `include/ui_pa_pattern_overlay.h`, `src/ui/calibration/ui_pa_pattern_overlay.cpp`, `ui_xml/pa_pattern_overlay.xml` | The screen; publishes `pa_test_*` |
| `include/ui_pa_pattern.h`, `src/ui/calibration/ui_pa_pattern.cpp`, `ui_xml/components/pa_tip_samples.xml` | `<pa_pattern>`, the row to tap, and `<pa_tip>`, the close-ups of a tip |

Tests: `tests/unit/test_pa_pattern_test.cpp` (`[pa_pattern]`).

- **The layout** is the one OrcaSlicer and Andrew Ellis's generator use: 90 degree corners, three
  walls, four layers, a frame around them. The code is our own: Orca's is AGPL, which the app store
  permission in `LICENSE-EXCEPTIONS.md` does not cover.
- **The range** starts at 0 to 0.05 in steps of 0.0025, or 0 to 1.0 when the printer's own K is a
  Bowden tube's. Every fourth V carries a number on a post.
- **Speed and acceleration** come from the outer walls of the newest sliced file in the job history
  (`src/ui/calibration/ui_pa_pattern_overlay.cpp#find_walls` reads the end of the file), since the
  best K depends on speed. The filament's max flow caps the speed.
- **The file sets each V's K** and puts the printer's own back at its end. A canceled print never
  gets there, so the run stores the K and its extruder, and `LabeledTestOverlay` sends it, only while
  the live K is still one of the test's.
- **What to look for:** K too high opens thin slits beside the tip. The pick is the last V filled to
  its tip.
- **Where Save goes:** the lane and the spool's Spoolman filament when they hold the printed
  material, else that material (`material_pa`), else `printer.cfg`. See
  [Which value applies](#which-value-applies).
- **Refused** on an extruder running a nonlinear model, whose offset a plain `ADVANCE=` would keep.

The tower below is reached through the **Nonlinear model** button, shown when the extruder can run
one (`ExtruderPaModel::selectable()`); the nonlinear tuner starts from its setup.

## Key files

| File | Role |
|------|------|
| `include/pa_tuning.h`, `src/printer/pa_tuning.cpp` | Pure logic: tower geometry, gcode generator, ramp, `TuningSession` (the shared session with layers as positions and K as the value), Moonraker record merge |
| `include/banded_tuning.h`, `src/printer/banded_tuning.cpp` | The banded session every by-eye tuner shares (also the First-Layer Coach): states, ramp versus manual, `BandLog`, `fit_bands`, pick, abandon restores the original |
| `include/tuning_test_print.h`, `src/printer/tuning_test_print.cpp` | Test-print plumbing with no K in it: start and end macros, printable area, machine ready and finish lines, flow hold, and `open_test_print()`, which writes the start of every test print's file, prime line included, `is_tuner_print` |
| `include/ui_overlay_pa_tuning.h`, `src/ui/calibration/ui_overlay_pa_tuning.cpp`, `ui_xml/pa_tuning_overlay.xml` | The tuner: setup, running dial, band picker, result |
| `src/print/tune_controller.cpp#set_pressure_advance` | The one send path, shared by the tuner, the Tune overlay row and spool activation |
| `ui_xml/components/tune_pa_controls.xml`, `ui_xml/components/tune_pa_line.xml` | Live K while printing: its own screen, and the line on Print Tuning that opens it |
| `src/printer/printer_temperature_state.cpp` | Parses `extruder*.pressure_advance` / `smooth_time`; `extruder_pressure_advance` subject (K x 10000, -1 unknown) |
| `src/api/moonraker_spoolman_api.cpp#set_spoolman_filament_extra_number` | Writes the Spoolman filament extra field, defining it first |
| `src/printer/lane_pa_applier.cpp#on_lanes_changed` | Applies a lane's K (else its filament's) when the lane starts feeding an extruder, and for Spoolman's active spool (`on_spoolman_spool`) |
| `src/printer/lane_pressure_advance.cpp#decide_activation` | The one decision: lane K, else filament K, and why nothing applies |
| `src/application/spool_tag_service.cpp` | `spool_tags_owns_pa`: a tag reader's PA override applies its own stored K and reads neither the lane's nor the Spoolman filament's, so both result screens hide Save to Spool and say why |

## How a run works

1. Calibration > Pressure advance > Nonlinear model. Pick tool (multi-tool printers), material
   preset (nozzle and bed temperature come from `presets::slot_temps()`, or from the loaded
   spool when the chip names its material), extruder kind
   (direct drive sweeps 0 to 0.1, bowden 0 to 1.0) and edit the start and end K.
2. `pa::generate_test_gcode()` writes a 40 mm hollow square tower centered on the bed
   (`toolhead.axis_minimum/maximum` in gcode space): two walls at 100 mm/s (lowered to fit
   the material's max volumetric flow, [MAX_VOLUMETRIC_FLOW.md](MAX_VOLUMETRIC_FLOW.md)), 0.2 mm
   layers (line width from `[extruder] nozzle_diameter`), a 1 mm base, ten 3 mm bands, a
   brim and a prime line (skipped when the start macro already purges, per
   `MacroParamCache::macro_purges()`, unless the file changes tool and the macro takes none). It starts through the printer's own start macro, found by
   `pa::pick_machine_macros()` among `PrintStartAnalyzer::kMacroNames` in the discovered
   macro set, passing bed and nozzle temperatures and the first tool under the parameter
   names that macro takes (`BED_TEMP`/`BED`/..., `EXTRUDER_TEMP`/`EXTRUDER`/...); a printer
   entry's own commands come first ([PRINTER_MANAGER.md](PRINTER_MANAGER.md) § "Test Print
   Commands"). A macro that does not
   take both temperatures is called after the file has started the heaters; with no
   start macro the file starts the heaters and homes itself. Either way the file then
   waits for bed and nozzle with `TEMPERATURE_WAIT` and sets `M220`/`M221` to 100%. It ends
   through the matching end macro (`kEndMacroNames`) or a short Z lift, and turns the
   heaters off after either. It reports layers with `SET_PRINT_STATS_INFO` and sets no K
   until the end, where it puts the original back. It is uploaded
   to the gcodes root as `helix_pa_tuning.gcode` (one fixed name, overwritten each run)
   and started.
3. HelixScreen drives K: when `print_stats.info.current_layer` enters a new band it sends
   `SET_PRESSURE_ADVANCE EXTRUDER=<tuned extruder> ADVANCE=<k>`. Driving it from the
   host rather than a `TUNING_TOWER` command in the file is what lets the user take over
   at any moment.
4. The tuner raises itself over the auto-opened Print Status and lists the bands printed
   so far (newest first) under the K readout. A -/+ tap (step 0.001,
   0.005, 0.01 or 0.05) stops the ramp for the rest of the print, so the value the user
   is judging is not moved away under them.
5. Each layer records the K the printer **reported** (`extruder*.pressure_advance`, the one
field added to the extruder subscription),
   whoever changed it, so the log is the truth even when a console command or a macro
   interfered.
6. When the print ends by any route (completion, End Test, error) the picker shows the
   log merged into bands (height range -> K). Pick one or keep the current value. The K
   the run started with is put back the moment the print ends, so a canceled tower never
   leaves a test K live; only an accepted band changes it. A run that printed no layer,
   or one the user discards, also restores the K it started with.
7. The result is applied live and shown with a note to turn pressure advance off in the slicer's
   filament profile. Save for <material> stores it per material (below). Save to Config writes `pressure_advance` into the extruder's section and applies it live
   (`settings_apply`, `rules::pressure_advance`, the route the nonlinear tuner also uses: no
   Klipper restart, the value is read back from the extruder's status). Save to Spool writes it to the tool's lane, its spool's Spoolman filament, or
   both ([Spoolman](#spoolman)). Keep for Now saves nothing more. It is always
   published to Moonraker's database (below).

The run belongs to the overlay object, not its widget tree: backing out to Print Status
keeps the ramp going, and the Tune overlay shows a Tuner button while a run is active.

## Rules the run keeps

- **Heads, not tools.** The tool chips are `ToolState::heated_heads()`; lanes feeding one
  hotend are one head. A tool is selected (`T<n>`, the head's representative tool, so
  sparse numbering works) only with `has_multiple_extruders()`. The nozzle is heated by
  heater name (`SET_HEATER_TEMPERATURE` / `TEMPERATURE_WAIT`) and is hot before any
  `T<n>`.
- **Original K.** The run records the extruder's reported K at start (unknown stays
  unknown: no restore). The end gcode reports a layer past the last, which the session
  treats as the end of logging, then sets the original K back before the end macro;
  Keep current re-sends the K the tower ended on. Both usually arrive in one status
  frame, and PrinterState parses the extruder before print_stats, so the restore can be
  seen while the top layer is still current: an unasked report of the original K on the
  top layer ends logging the same way.
- **The file is spent.** When the tower's print ends by any route, or fails to start,
  `helix_pa_tuning.gcode` is deleted from the printer; history then marks the job's
  file as gone and offers no reprint, which would restore a stale K.
- **One question before a tower.** Both tuners ask "Print the test tower?" and nothing
  else (`confirm_tower_print()`, `include/pa_tower_start.h`), naming the macros the
  tower runs; Start marks the bed cleared. With **Confirm test prints** off, only a print
  still on the bed asks.
  An empty toolhead refuses the tower first (`refuse_empty_toolhead()`, from the head's own
  `head_has_filament()` or the toolhead sensors) and offers the Filament panel; an unknown
  state never blocks.
- **Other refusals** come back to the setup screen with a reason: a print already running, a
  nozzle the filament system will not heat, a nozzle that shares its extruder motor with
  others, a head that cannot be picked up, or a start macro that needs a parameter no test
  print can fill.
- **No K before layer 1.** The start macro is still heating until the first layer reports,
  and a `SET_PRESSURE_ADVANCE` sent earlier waits behind its `M190` and times out. The
  ramp's first K goes out with layer 1.
- **A nonlinear extruder refuses the classic tower**: a bare `ADVANCE=` replaces only
  `linear_advance` and keeps the tuned offset. The setup steers to the Nonlinear tuner.
- **Done** leaves the tower's Print Status page off the stack, so it returns to where the
  tuner was opened and no Reprint of the tower stays reachable.
- **Foreign prints.** Outside the run's own print, nothing sends K while
  `job_holds_machine()`: a pick, a discard or a restore never lands in another job.
- **Printable area.** `pa::printable_area()`: the `[bed_mesh]` plate within the axes, so
  a negative `position_min` for a purge bucket never carries the prime line off the plate;
  on a delta the square inscribed in the reachable circle.
- **Start.** The uploaded file starts through `PrintStartController::initiate_reprint()`,
  the path any file already on the printer takes, with an explicit identity routing for
  the tuned tool (`initiate_reprint_with_routing()`), so a U1's pre-print send puts the
  tower on the head that was heated rather than the last job's crossover; a cooldown
  follows the end macro. Known gap: it does not go through
  `PrintPreparationManager::start_print()`, so that path's file scan, pre-print options,
  AMS remap and spools-on-bed checks do not run for the tower.
- **Bands.** More bands than rows are merged pairwise where K differs least
  (`pa::fit_bands()`), so late nudges stay pickable.

## Persistence

### Which value applies

Five sources can set an extruder's pressure advance. The higher one wins whenever both apply. The
app's decision is `src/printer/lane_pressure_advance.cpp#decide_activation`, the job's table is
`src/printer/lane_pressure_advance.cpp#build_table`, sent by
`src/printer/lane_pa_applier.cpp#send_table`; the Klipper side is the `helix_lane_pa` companion,
copied into Klipper's extras by the plugin (`docs/devel/HELIXPRINT_PLUGIN.md` § Klipper Companions).

| # | Source | Stored in | Written by | Applied | Blocked by |
|---|---|---|---|---|---|
| 1 | Print file | the G-code (`SET_PRESSURE_ADVANCE ... ADVANCE=`; analysis field `sets_pressure_advance`) | the slicer (Orca: filament `enable_pressure_advance`) | where the file says, usually after the start G-code and at each filament change | nothing: it owns PA for the whole job once it sets it anywhere |
| 2 | Lane K | lane record `pressure_advance`, `pressure_advance_nozzle_mm`, `pressure_advance_source` (`lane_data`, or the extras namespace on AFC / Happy Hare / IFS) | Save to Spool in both tuners and the gauge panel; Edit Spool > Lane Settings | idle: when the lane starts feeding; at print start: `_HELIX_MATERIAL_PA` applies the loaded lane's row, whatever the material switch says; mid-print: `helix_lane_pa` at each lane change, on the backends listed below | rule 1; a print in progress (app); a nonlinear model; a spool tag reader that owns PA; a nozzle of another size (falls to 3) |
| 3 | Spoolman filament K | filament extra `pressure_advance` | Save to Spool (with Spoolman) | as 2, for a lane with no K of its own; with no lane, when Spoolman's active spool changes | as 2 |
| 4 | Material default | `[save_variables]` `helix_pa_<material>_*`, switch `helix_material_pa_enabled` | Save for <material> in both tuners | print start, by `HELIX_MATERIAL_OFFSET` -> `_HELIX_MATERIAL_PA`; mid-print, as a table row for a lane with neither 2 nor 3 (linear entries only) | rules 1-3; more than one extruder; switch off |
| 5 | Config | `[extruder] pressure_advance` in printer.cfg | Save to Config | Klipper start; as the table's last fallback | everything above |

A print in progress stops only the app. Mid-print changes are made in Klipper, at the change
command, so they take effect before the new color's first move. The table is built from what the
file sets, the Spoolman filament Ks and the configured Ks. The plugin's analysis (feature
`file_analysis`) says what the file sets; where that feature is not Ready, or has no ready record
for the file yet, the screen reads the
last 64 KB of the file (`src/rendering/gcode_footer_summary.cpp#parse_gcode_footer_summary`), and
only an OrcaSlicer-style config block with pressure advance off and no `SET_PRESSURE_ADVANCE
ADVANCE=` or `M900` (the machine start template is not looked at) gets a table, and only once the first 64 KB of moves (from metadata's
`gcode_start_byte`; a calibration print writes its values there) hold neither command either,
all within the start's 4 seconds. G-code added by post-processing is not seen there. The table
holds a row for every present lane with a K source, not only the lanes feeding the file's
tools, so a runout or endless-spool backup has one. It is sent when a print starts from the
screen or begins elsewhere, as one script (CLEAR and rows together, so no lane change lands
between them), and a K saved while the job runs resends only its row. A row that arrives for the
lane the job has loaded applies at once, once per lane and K. A print the screen starts waits for the table's acknowledgment
(at most 4 seconds) before it sends the start, so `PRINT_START` sees the rows; it applies the
loaded lane's row there whether or not the material-PA switch is on, which governs only the
material fallback (rung 4). A job started elsewhere (Mainsail, Orca, a macro) loads its table once it
begins, usually after `PRINT_START`. A lane change that ran before the table came, such as the
file's opening `T0`, gets its row when the table arrives; with no change command in the file, lanes
apply at the first lane change.

Mid-print, the companion applies a row on a lane change through the backend's change command
(`CHANGE_TOOL`, `MMU_CHANGE_TOOL`, `SELECT_TOOL`, `ACE_CHANGE_TOOL`), and its job watch applies
it within about 2 seconds of any other change of the loaded lane: a runout or endless-spool
swap, a load by hand while paused, a box that loads by itself. Backends with a mid-print apply:
AFC, Happy Hare, klipper-toolchanger, ACE, and the community CFS firmware (its status names
`loaded_slot`). Stock Creality CFS, IFS and ZMOD have none: their lanes get the start's K only.

Examples:

- *Orca file with PA on, four lanes.* The file sends its K after the start and at each change.
  HelixScreen loads no table.
- *Orca file with PA off, lanes 1 and 3; lane 1 has K 0.032, lane 3 none, lane 3's filament has
  0.041 in Spoolman.* At the change to lane 3 the companion sends 0.041; back to lane 1, 0.032.
- *No Spoolman, lane 2 has no K, PLA has a material entry 0.045.* Idle: nothing is sent. Changes
  to lane 2 apply 0.045 from the material entry.
- *A job started from Mainsail, lane 2 has K 0.032, PLA has a material entry 0.045.* The table
  loads after `PRINT_START` ran, so the start applies the material entry's 0.045 to the first
  lane, until the file's `T` command or the first lane change applies each lane's own K.
- *A lane with no K, no Spoolman K, no material entry.* The config's `pressure_advance`.

The Tune PA row says which source set the K now running (`src/printer/pa_source.cpp#classify`):
a source claims the line only when its K equals the live K within 5e-5, otherwise it reads
"Set by hand".

### Per material

`helix::material_pa` (`include/material_pa.h`, tests `tests/unit/test_material_pa.cpp` tag
`[material_pa]` and `tests/python/test_material_pa_macro.py`) is what both tuners' **Save for
<material>** writes, through `MaterialZOffsetState::save_pa()`: `SAVE_VARIABLE` lines into
`[save_variables]`, then `helix_material_pa_enabled` 1. Nothing restarts.

| Variable | Linear entry | Nonlinear entry |
|---|---|---|
| `helix_pa_<key>_model` | `"linear"` | `"tanh"` / `"recipr"` |
| `helix_pa_<key>_advance` | K | `linear_advance` |
| `_offset`, `_velocity`, `_time_offset`, `_smooth_time` | not written | written |

The key is the Z offset macro's (`material_zoffset::helix_key()`), since `HELIX_MATERIAL_OFFSET`
builds both and passes it as `_HELIX_MATERIAL_PA KEY="<key>"`. With the switch off the PA macro
sends only a loaded lane's row, so without one the off path sends nothing. The macro drops `" ' \ # ; *` from the material and turns a tab
into a space first: Klipper's parser cuts arguments at `#`, `;` and `*`, and a tab splits one. An
empty material has no entry. A save clears the model (`""`) first and writes it last, and the
macro uses an entry only with a model it can run, so a save that stops partway is never used.

`_HELIX_MATERIAL_PA` (`assets/config/helix_macros.cfg`) sends one `SET_PRESSURE_ADVANCE EXTRUDER=
<active extruder>` naming every parameter the firmware has: `MODEL`, `ADVANCE`, `OFFSET`,
`VELOCITY`, `TIME_OFFSET`, `SMOOTH_TIME` under a nonlinear model; `MODEL=linear ADVANCE
TIME_OFFSET SMOOTH_TIME` on firmware that reports `pressure_advance_model`; `ADVANCE SMOOTH_TIME`
on classic firmware. Every parameter must be named because Kalico's `cmd_SET_PRESSURE_ADVANCE`
builds a fresh model on a model change and `PANonLinearModel.update` keeps any one left out. A
parameter the entry does not carry (all but `advance` for a linear entry) comes from
`configfile.settings[<extruder>]`, so a linear entry never picks up a nonlinear entry's leftovers.
A material with no entry gets the config's values, not the live ones a slicer left behind. So
does an entry whose model the firmware cannot run (unknown, empty, or nonlinear on firmware
without models), with a console line: sending nothing would leave the previous print's material
value live. `applied` records the entry used, or `CONFIG`.

Offered (`material_pa_ready`) only where the HelixScreen macro row of Z offset by material
matches, the printer has `[save_variables]`, and the pack defines `_HELIX_MATERIAL_PA`
(`material_zoffset::pressure_advance_ready()`); the pack's version rung for 2.4.0 is that macro.
The per-printer setting `material_pa/enabled` is off by default, a Save turns it on, and the
Settings row **Pressure advance by material** turns it off; `reconcile()` corrects the printer's
switch to match when Settings opens.

**Never on more than one extruder.** `pressure_advance_ready()` is false when the printer has an
`extruder1`, and the macro does nothing when `configfile.settings` has one. The slicer's
material is the initial tool's, `PRINT_START` usually runs before that tool's `T<n>`, and neither
tuner records which extruder it tuned, so a per-material value would land on whichever tool was
active. Per tool needs the entry to carry the extruder and the macro to run at tool pickup.

The nonlinear tuner's procedure and its saved session belong to one head, extruder kind and
material (`PaNonlinearOverlay::start`, `saved_session`): opening it for another material starts a
fresh procedure, so Save for <material> never stores one material's passes under another's name.
The classic tuner's Save for <material> follows `pa_tune_can_save_material`, 0 whenever the
extruder runs a nonlinear model (the result is then a `linear_advance`, and a linear entry would
switch the extruder to `MODEL=linear` at print start).

Limits: the time offset is stored per material, though it may be a property of the machine. Firmware that owns the Z offset (ZMOD,
Forge-X, Helper-Script) and printers on the `_START_PRINT_VARS` row get no per-material pressure
advance: neither calls HelixScreen's macro.

### Spoolman

Filament extra field `pressure_advance` (`kSpoolmanPaExtraKey`), one per filament: K
belongs to the material and the extruder, not to a single spool. Spoolman refuses an
extra key with no field definition, so the first save defines it as a `float` field
named "Pressure advance" (`POST /v1/field/filament/pressure_advance`). A field the user
already defined is written in its own type (a `text` field gets a quoted string). Older
Spoolman (0.22 among them) replaces a filament's whole `extra` dict on `PATCH`, newer
releases merge per key; the write reads the filament first and sends the merged dict, so
both keep the user's other extra fields. The mock replaces, the stricter behavior.

Save to Spool writes to the tuned tool's lane when a lane feeds it, and to Spoolman's filament
when the lane holds a Spoolman spool (or Spoolman's active spool when tools carry no lane). How
those values are applied is in [Which value applies](#which-value-applies).

### Moonraker database

Namespace `helix-screen`, key `pressure_advance`. Readable by any client with
`GET /server/database/item?namespace=helix-screen&key=pressure_advance`:

```json
{
  "version": 1,
  "last":      { "k": 0.0421, "extruder": "extruder", "material": "PLA", "nozzle_temp": 210,
                 "spool_id": 3, "filament_id": 7, "filament_name": "Polymaker Jet Black PLA",
                 "updated": "2026-10-16T20:00:00Z" },
  "extruders": { "extruder": { "...same shape..." } },
  "filaments": { "7": { "...same shape..." } }
}
```

`last` is the latest result, `extruders` the latest per Klipper extruder, `filaments`
the latest per Spoolman filament id (only results taken with an active spool). Entries
for other extruders and filaments are kept on every write.

## OrcaSlicer

What OrcaSlicer reads today (checked against `OrcaSlicer/OrcaSlicer` main, 2026-10):

- No Spoolman integration in the slicer itself (the only implementation, PR #4771, is
  still open and carries PA only inside its own serialized preset blob). A Spoolman extra
  field does not reach Orca on its own.
- The path that works today is [spoolman2slicer](https://github.com/bofh69/spoolman2slicer),
  which turns Spoolman filaments into Orca filament presets. Its default templates already
  read a filament-level extra field named `pressure_advance`, which is why HelixScreen
  writes exactly that key.
- Orca's Moonraker printer agent (`MoonrakerPrinterAgent::fetch_moonraker_filament_data`)
  reads the Moonraker database namespace `lane_data` (`color`, `material`, `bed_temp`,
  `nozzle_temp` per lane). No pressure advance.
- Filament settings `enable_pressure_advance` (default off) and `pressure_advance`. When
  enabled, Orca emits `SET_PRESSURE_ADVANCE ADVANCE=<k> EXTRUDER=...` at print start and
  on tool changes, overriding whatever the printer had. HelixScreen's activation apply runs
  before the print and never during one, so what the slicer sends wins for that print (see
  [Which value applies](#which-value-applies)).
- Python plugins (checked in 2.5.5) can edit the active filament, process and printer presets, left unsaved for the
  user, and can add presets through a local bundle. Network access goes through a per-plugin permission
  prompt. `docs/devel/printer-research/PRINTER_MEASURED_PROFILE_TUNING.md` § "What Orca allows".

No HelixScreen plugin exists yet. To carry K into Orca one needs: the printer's
Moonraker URL from the physical printer preset, one `GET` of the key, a match from the
selected filament preset to `filaments[<id>]` (by Spoolman filament id if the preset
records one) or `extruders[<name>]` / `last`, and a write of `pressure_advance` with
`enable_pressure_advance = true` into that preset.

## Nonlinear models (Kalico bleeding-edge-v2)

Kalico's `bleeding-edge-v2` branch adds selectable models (Kalico's extruder module,
`PATanhModel` / `PAReciprModel`); Kalico main and mainline Klipper have none. The capability is
read from the `extruder` status object, behind `pa_model` (`include/pa_model.h`), so no
generic code names the firmware:

| Key | Classic | `linear` | `tanh` / `recipr` |
|---|---|---|---|
| `pressure_advance_model` | absent | `"linear"` | `"tanh"` / `"recipr"` |
| `pressure_advance` | K | K | absent |
| `linear_advance`, `nonlinear_offset`, `linearization_velocity` | absent | absent | present |
| `time_offset`, `smooth_time` | `smooth_time` only | present | present |

- `PaModel::primary_value()` is what `SET_PRESSURE_ADVANCE ADVANCE=` sets: K, or
  `linear_advance`. `PrinterTemperatureState` keeps a model per extruder; the
  `extruder_pressure_advance` subject carries the primary value and `extruder_pa_nonlinear`
  relabels the Tune row.
- Under a nonlinear model a classic result is never saved to a spool, published, or
  auto-applied on spool activation (`lane_pa::decide_activation`).
- `SET_PRESSURE_ADVANCE MODEL=` switches models at runtime. The firmware keeps any parameter a
  command leaves out, so `pa::restore_model_gcode` names every one.

### The guided tuner

`PaNonlinearOverlay` (`src/ui/calibration/ui_overlay_pa_nonlinear.cpp`) runs
`pa::NonlinearProcedure` (`include/pa_nonlinear_tuning.h`), Kalico's documented direct-drive
and Bowden orders, on the firmware's own tower (`[pa_test]`, `PRINT_PA_TOWER`). Each pass sends
`pa::machine_ready_lines` (shared with the classic tower), the model switch, `TUNING_TOWER
COMMAND=SET_PRESSURE_ADVANCE PARAMETER=<p> START=0 FACTOR=<f>` and `PRINT_PA_TOWER NOZZLE=
TARGET_TEMP=`. The tower prints through `virtual_sdcard` as print_stats file `PA tower`. Where
the material's max volumetric flow is known, the command also carries `SLOW_VELOCITY`,
`MEDIUM_VELOCITY` and `FAST_VELOCITY` chosen to fit it, and the setup screen shows the
resulting time and a warning when the printer's own `[pa_test]` speeds are over it
([MAX_VOLUMETRIC_FLOW.md](MAX_VOLUMETRIC_FLOW.md#pressure-advance-towers)).

Firmware behavior the overlay is built around:

- **A sweep outlives the tower.** `TUNING_TOWER` has no end command: it stays armed until the
  next `TUNING_TOWER` or an extrusion more than 2 mm below the last height. Every exit sends
  `pa::disarm_tuning_tower_gcode()`, a constant zero dwell that runs once and never again.
- **The temperature check runs late.** `PRINT_PA_TOWER` returns before the tower's generator
  checks `TARGET_TEMP`, so a refusal is a print that ends in error, possibly with no
  `printing` frame. After the command returns, a terminal state for `PA tower` ends
  PREPARING, and a tower not printing within `kTowerStartTimeoutMs` gives up.
- **Save** writes `pa::nonlinear_config_keys` into the extruder's section through
  `settings_apply` (`rules::nonlinear_pressure_advance`) and comments out `pressure_advance`,
  which Klipper refuses once nothing reads it. The model's `SET_PRESSURE_ADVANCE_MODEL`
  command applies the values live, with no restart. Every other copy of
  `pressure_advance` (an include, or a repeat in the same file) is commented out too; one the
  SAVE_CONFIG block holds refuses the save.

Not yet verified on hardware. The fleet's V0 runs `tanh` (`linear_advance` 0.0183, `nonlinear_offset` 0.0988), so it can be.

## Mock

`--test` handles `SET_PRESSURE_ADVANCE` per extruder (`MoonrakerClientMock::
pressure_advance_for`), reports `pressure_advance`/`smooth_time` in status, keeps an
uploaded gcode file on disk so the print reads its own layer count and estimate, and its
Spoolman serves `/v1/field/filament` and filament extra values. The seeded mock spools
carry no filament id, so Save to Spool stays disabled there unless a spool with one is
active.

`HELIX_MOCK_PA_MODEL=linear|tanh|recipr` makes the mock a model-aware firmware, and
`HELIX_MOCK_PA_TEST=1` adds `[pa_test]` with `TUNING_TOWER` and a simulated `PRINT_PA_TOWER`
(`src/mock/moonraker_client_mock_pa.cpp`; `docs/devel/MOCK_ENVIRONMENT_VARIABLES.md`). The mock
serves no config files, so the tuner's Save fails there with "Section [extruder] not found".
