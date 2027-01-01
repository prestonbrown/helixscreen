# Calibration Subsystem: Catalog, Calibration Screen and Guided Run

HelixScreen knows which calibrations a printer has, how much each matters on that printer, what
each last measured, and how to run several of them in one sitting with a single save at the end.
Four layers carry that:

- **The catalog** decides which calibration steps the connected printer has, in what order, at
  what tier, and what each needs from the owner. It is pure data in, data out.
- **The Calibration screen** (Advanced > Calibration) shows one tile per step the catalog found,
  with the last result from the history, or the value the Klipper config already holds.
- **The guided run** takes a few of those steps one after another, stages every result in
  Klipper without saving, and ends with one Save all or one Discard all.
- **The save contract** (`SaveConfigWatch`) sends that one `SAVE_CONFIG` and reports its real
  outcome, including on Kalico, where a save can skip the Klipper restart.

The individual calibration screens (Z offset, heaters, bed mesh, input shaper, belt balance and
the rest) predate this subsystem and keep their own docs. The guided run wraps them rather than
reimplementing them: [INPUT_SHAPER.md](INPUT_SHAPER.md), [BELT_TENSION.md](BELT_TENSION.md),
[PRESSURE_ADVANCE_TUNING.md](PRESSURE_ADVANCE_TUNING.md),
[MOTOR_RIPPLE_CHECK.md](MOTOR_RIPPLE_CHECK.md) and [MATERIAL_Z_OFFSET.md](MATERIAL_Z_OFFSET.md)
cover those, and [MAX_VOLUMETRIC_FLOW.md](MAX_VOLUMETRIC_FLOW.md) and
[WALL_SPEED_TEST.md](WALL_SPEED_TEST.md) cover the two test prints this doc only lists. Rotation
distance, skew and shrinkage and the test cube have sections below. The end-user view is [docs/user/guide/calibration.md](../user/guide/calibration.md).

---

## Key Files

| File | Purpose |
|------|---------|
| `include/calibration_catalog.h`, `src/printer/calibration_catalog.cpp` | The step catalog: `StepKind`, `Tier`, `Prereq`, `StepInfo`, `CatalogInputs`, `applicable_steps()`. No LVGL |
| `include/calibration_routines.h`, `src/printer/calibration_routines.cpp` | Firmware routines as data: `RoutineInfo` per routine, a provider table of firmwares, each routine's `RoutineVariant`s and `RoutineAction`s. No LVGL |
| `include/scripted_step.h`, `src/ui/calibration/scripted_step.cpp` | `ScriptedStep`: runs any routine as a `CalibrationStep` through a `RoutineHost`; `PowerCycleLatch` |
| `include/ui_calibration_routine_overlay.h`, `src/ui/calibration/ui_calibration_routine_overlay.cpp`, `ui_xml/calibration_routine_overlay.xml` | The one screen every routine runs on, and the resume after a power cycle |
| `include/calibration_catalog_inputs.h`, `src/printer/calibration_catalog_inputs.cpp` | `catalog_inputs_from()`: fills `CatalogInputs` from the live `PrinterState` and the printer database |
| `include/calibration_step.h` | The step interface the run drives: `CalibrationStep`, `StepContext`, `StepOutcome`, `StepProgress`, `StepResult` |
| `include/calibration_run.h`, `src/calibration/calibration_run.cpp` | The run engine: `guided_run_steps()`, `picked_by_default()`, `prereq_lines()`, `CalibrationRun`, `RunFinisher`. No LVGL |
| `include/calibration_run_steps.h`, `src/ui/calibration/calibration_run_steps.cpp` | The four real steps (Z offset, heaters, bed mesh, input shaper) and `MoonrakerRunFinisher` |
| `include/calibration_history_store.h`, `src/calibration/calibration_history_store.cpp` | `CalibrationHistory`: each step's last result in the Moonraker database |
| `include/calibration_config_results.h`, `src/calibration/calibration_config_results.cpp` | The In-config readers, and the one spelling of every measured value (`format_z_offset()`, `join_shaper_axes()`, ...) |
| `include/ui_calibration_hub_overlay.h`, `src/ui/calibration/ui_calibration_hub_overlay.cpp`, `ui_xml/calibration_hub_overlay.xml` | The Calibration screen: tiles and the Guided calibration banner |
| `include/ui_calibration_run_overlay.h`, `src/ui/calibration/ui_calibration_run_overlay.cpp`, `ui_xml/calibration_run_overlay.xml` | The guided run's four pages: Pick, Before you start, Running, Results |
| `include/ui_wizard_calibration.h`, `src/ui/wizard/ui_wizard_calibration.cpp`, `ui_xml/wizard_calibration.xml` | Setup's last page: Calibrate now or Skip for now |
| `include/save_config_restart.h`, `src/ui/calibration/save_config_restart.cpp` | `SaveConfigWatch`: one `SAVE_CONFIG` and its real outcome; `query_restarts()` |
| `include/save_config_live.h`, `src/printer/save_config_live.cpp` | `save_config::restart_required()`: whether a Kalico save may skip the restart |
| `include/pid_calibrate_tolerance.h`, `src/api/pid_calibrate_tolerance.cpp` | Kalico's PID `TOLERANCE`: 0.15 for a bed, 0.02 for everything else |
| `include/hardware_object_table.h`, `src/printer/hardware_object_table.cpp` | `hw::is_fallback_probe_section()`: a K2's `[prtouch]` is the Z probe only when no other probe is configured |
| `assets/config/printer_database.json` | Per-printer tiers under `calibration.steps` |
| `include/tip_forming.h`, `src/printer/tip_forming.cpp` | The tip forming tuner's model: `TipFormValues`, hotend profiles and zones, `suggest()`, `adjust()`, `set_command()`, `config_lines()`. No LVGL |
| `include/tip_forming_flow.h`, `src/printer/tip_forming_flow.cpp` | `TipFormFlow`: the tuner's passes as events in, actions out. No LVGL |
| `include/ams_tip_forming.h` | `ITipForming`: the capability a filament system offers for it (AFC: `src/printer/ams_backend_afc_tip_forming.cpp`) |
| `include/tip_forming_runner.h`, `src/ui/calibration/tip_forming_runner.cpp` | `TipFormRunner`: applies the flow's actions, owns the tune's heat, publishes `tip_form_*` |
| `include/ui_tip_forming_overlay.h`, `src/ui/calibration/ui_tip_forming_overlay.cpp`, `ui_xml/tip_forming_overlay.xml`, `src/ui/calibration/ui_tip_forming_sketch.cpp` | Calibration -> Tip Forming, with `<hotend_side_view>` and `<tip_shape_sketch>` |
| `include/rotation_distance.h`, `src/calibration/rotation_distance.cpp` | Rotation distance: the drive as the config reports it, the measure-and-trim formula and its verdicts, the known-extruder table. No LVGL |
| `include/rotation_distance_flow.h`, `src/calibration/rotation_distance_flow.cpp` | `rotation_distance::Flow`: events in, actions out |
| `include/rotation_distance_runner.h`, `src/ui/calibration/rotation_distance_runner.cpp` | `RotationDistanceRunner`: applies the flow's actions, owns the heat and the save, publishes `rot_dist_*` |
| `include/ui_rotation_distance_overlay.h`, `src/ui/calibration/ui_rotation_distance_overlay.cpp`, `ui_xml/rotation_distance_overlay.xml`, `src/ui/calibration/ui_rotation_distance_sketch.cpp` | Calibration -> Rotation distance |
| `include/load_cell_calibration.h`, `src/calibration/load_cell_session.cpp` | `load_cell::LoadCellSession`: one run as events in, actions out, for any firmware |
| `src/printer/load_cell_providers.cpp` | One row per firmware that calibrates a load cell: its status object and the weight to fetch |
| `include/load_cell_klipper.h`, `src/calibration/load_cell_klipper.cpp` | `KlipperSession`: Klipper's commands, its two console answers, and the direct write |
| `include/load_cell_runner.h`, `src/ui/calibration/load_cell_runner.cpp`, `src/ui/calibration/ui_load_cell_overlay.cpp`, `ui_xml/load_cell_overlay.xml` | Calibration -> Load cell |
| `include/skew_ring.h`, `src/calibration/skew_ring.cpp` | Skew ring: the ring's geometry and the arithmetic from eight lengths to skew, shrinkage and wall offset. No LVGL |
| `include/skew_ring_session.h`, `src/calibration/skew_ring_session.cpp` | The readings: which spot is next, the third reading, what to measure again. Stored as they are typed |
| `include/toolpath_print.h`, `src/calibration/toolpath_print.cpp` | A shipped toolpath (`toolpath::Model`) adapted to this printer. No LVGL |
| `include/toolpath_printer.h`, `src/ui/calibration/toolpath_printer.cpp` | `ToolpathPrinter`: the filament, the refusals, and one print from file to finish. The ring and the cube each own one |
| `include/skew_ring_print.h`, `include/test_cube_print.h` | Which toolpaths the ring and the cube ship |
| `include/ui_test_cube_overlay.h`, `src/ui/calibration/ui_test_cube_overlay.cpp`, `ui_xml/test_cube_overlay.xml` | Calibration -> Test cube; publishes `test_cube_*` |
| `include/skew_save.h`, `src/calibration/skew_save.cpp` | The config edits that save or remove a skew, as a plan to show first. Macro reading, `MacroEdit` and `managed_by_firmware()` are `include/macro_edit.h`; the config reader and preview wording are `include/macro_edit_ui.h` |
| `include/skew_ring_runner.h`, `src/ui/calibration/skew_ring_runner.cpp`, `src/ui/calibration/skew_save_runner.cpp` | The run and the save; publish `skew_ring_*` |
| `src/ui/calibration/ui_skew_ring_overlay.cpp`, `ui_xml/skew_ring_overlay.xml`, `src/ui/calibration/ui_skew_ring_sketch.cpp` | Calibration -> Skew and shrinkage |

Tests: `tests/unit/test_calibration_catalog.cpp` (`[calibration_catalog]`),
`tests/unit/test_calibration_routines.cpp` (`[calibration_routines]`),
`tests/unit/test_calibration_run.cpp` and `tests/unit/test_calibration_run_finish.cpp`
(`[calibration_run]`), `tests/unit/test_calibration_history.cpp` (`[calibration_history]`,
`[calibration_hub]`), `tests/unit/test_save_config.cpp` (`[save_config]`, `[save_config_policy]`),
`tests/unit/test_pid_calibrate_collector.cpp` (`[pid_calibrate]`),
`tests/unit/test_z_offset_calibration_send.cpp`, and the tip forming tuner's
`tests/unit/test_tip_forming.cpp` (`[tip_forming]`), `test_tip_forming_flow.cpp`
(`[tip_forming_flow]`), `test_tip_forming_runner.cpp` (`[tip_forming_runner]`) and
`test_afc_tip_forming.cpp` (`[afc_tip_forming]`).

---

## The Step Catalog

### What a step is

The catalog knows `kStepCount` steps: the firmware routines first, one row per
`RoutineInfo` of `src/printer/calibration_routines.cpp` (see "Firmware routines" below), then
the catalog's own steps, each a row of `kBuiltin` in
`src/printer/calibration_catalog.cpp#helix::calibration`. `steps_table()` joins the two. A row
holds the facts a step has on a printer with no database tier for it: its stable id (also its
history key), its untranslated name, its default tier, its time in minutes, whether it heats, is
loud, moves the machine, needs the owner's hands or a power cycle, and its prerequisites. **Row
order is the run order**; `StepInfo::order` records it.

```cpp
constexpr std::array<StepRow, kBuiltinCount> kBuiltin{{
    {StepKind::ZOffset, "z_offset", TR_NOOP("Z offset"), Tier::Recommended, 5,
     false, false, true, false, kPrereqBedClear | kPrereqBuildPlate},
    {StepKind::Heaters, "heaters", TR_NOOP("Heaters"), Tier::Recommended, 10,
     true, false, false, false, kPrereqBuildPlate},
    // ... bed_mesh, input_shaper, pressure_advance, belt_compare, bed_screws,
    // tool_offsets, vertical_artifact, pa_tuning, first_layer_coach, vibration_check,
    // tip_forming
}};
```

| Id | Name | Default tier | Shown when |
|----|------|--------------|------------|
| `motor_calibration` | Motor calibration | OnRequest | the firmware offers the routine (`CatalogInputs::routines`) |
| `extruder_calibration` | Extruder motor calibration | OnRequest | the same |
| `belt_tension` | Belt tension | Recommended | the same |
| `cutter` | Cutter position | Recommended | the same |
| `probe_scan_calibration` | Probe scan calibration | Recommended | the same |
| `load_cell` | Load cell | Required while uncalibrated, else OnRequest | `load_cell_probe` reports `is_calibrated` |
| `z_offset` | Z offset | Recommended | a probe or an endstop calibrated with `Z_ENDSTOP_CALIBRATE`, the offset would hold (`z_offset_cal_refused()`: not re-applied per head, not dropped by the firmware at the next print), it is not a console-only calibration, the firmware does not set the nozzle height from the probe, and the tool offset calibration does not already set the reference tool's Z |
| `heaters` | Heaters | Recommended | a tunable nozzle, or a heated bed that can be tuned |
| `bed_mesh` | Bed mesh | Recommended | `HasBedMesh` |
| `input_shaper` | Input shaper | Recommended | `HasAccelerometer`; where `firmware_measures_shapers()`, the firmware offers the routine, and the step is a `StepKind::Firmware` one |
| `pressure_advance` | Pressure advance | Optional | `HasPaCal` (a printer that measures pressure advance itself) |
| `belt_compare` | Belt balance | Optional | an accelerometer and `SupportsBeltCompare` |
| `bed_screws` | Bed screws | Optional | `HasScrewsTilt` |
| `tool_offsets` | Tool offsets | Recommended | `HasToolOffsetCal` |
| `vertical_artifact` | Vertical artifact compensation | OnRequest | `HasStepperResonanceCal` |
| `pa_tuning` | Pressure advance tuning | OnRequest | always |
| `first_layer_coach` | First-layer coach | OnRequest | always; the screen refuses to start without a reported Z offset or `[respond]`, and where the firmware stores each step per head |
| `vibration_check` | Vertical artifact check | OnRequest | `SupportsRippleCheck` (never where `firmware_measures_shapers()`: its carriages change with the tool) |
| `tip_forming` | Tip forming | OnRequest | the filament system forms tips the screen can tune |
| `rotation_distance` | Rotation distance | OnRequest | the config gives the active extruder a `rotation_distance` |
| `skew_ring` | Skew and shrinkage | Optional | a shipped ring fits the bed (`skew_ring_fits`) |
| `test_cube` | Test cube | OnRequest | the cube fits the bed (`test_cube_fits`) |
| `max_flow` | Max flow | OnRequest | its patches fit the bed (`max_flow_test_fits`); [MAX_VOLUMETRIC_FLOW.md](MAX_VOLUMETRIC_FLOW.md) |
| `wall_speed` | Wall speed | OnRequest | its part fits the bed (`wall_speed_test_fits`); [WALL_SPEED_TEST.md](WALL_SPEED_TEST.md) |

The "Shown when" column is `applies()` (`src/printer/calibration_catalog.cpp#applies`), which
mirrors the capability conditions the Advanced panel's old calibration rows used.

### applicable_steps()

`applicable_steps(const CatalogInputs&)` walks `steps_table()`, keeps the rows `applies()` accepts, and
adjusts each kept row for this printer:

- **The Z offset step becomes hands-on** with a paper prerequisite when it is a paper test: the
  strategy is not `FIRMWARE_MANAGED` and the Z probe does not measure with the nozzle itself
  (`z_offset_is_paper_test()`).
- **Z offset is absent** when the printer's firmware sets the nozzle height from its probe
  (`probe_sets_nozzle_height()`: Creality's PRTouch on the K1 and K2 series), or from a probe set
  up to touch the bed (`ProbeSensorManager::z_probe_sets_z_by_touch()`: a Cartographer with a touch
  model, a Beacon with `home_method: contact`), or from a nozzle touch the firmware runs itself
  (`touch_z::firmware_touch_sets_z()`: Jacobean's K2 `[prtouch]`, whose `PRTOUCH_HOME` sets Z at
  every `START_PRINT` while a Cartographer does the scanning). Nothing is left to calibrate there,
  so neither the Calibration screen nor the guided run offers it.
- **A database tier replaces the default tier** for any step the printer's entry names.

`CatalogInputs` is plain data so the catalog is testable without a printer.
`catalog_inputs_from()` (`src/printer/calibration_catalog_inputs.cpp#catalog_inputs_from`) fills
it from the capability subjects, the profile state (Z offset strategy, per-head offsets), the
enabled Z probe's type (`probe_contacts_nozzle()`, `probe_sets_nozzle_height()`), and the
database tiers.
`current_printer_steps(state)` is `applicable_steps(catalog_inputs_from(state))`, which is what
the Calibration screen, the guided run and the setup page all call.

### Tiers

A tier says how much a step matters on this printer. `Tier` is ordered by significance:
`Required`, `Recommended`, `Optional`, `OnRequest`.

| Tier | Calibration screen tile with no result | Guided run |
|------|----------------------------------------|------------|
| Required | "Never run · required", due color | offered, ticked and locked on |
| Recommended | "Never run", due color | offered, ticked |
| Optional | "Never run · optional" | offered, unticked |
| OnRequest | "Run when needed" | never offered |

A printer's database entry overrides tiers in a `calibration.steps` object of step id to tier
spelling (`required`, `recommended`, `optional`, `on_request`). Today one entry carries one,
Jacobean's K2 Plus:

```json
"calibration": {
  "steps": {
    "cutter": "required",
    "heaters": "required",
    "bed_mesh": "required",
    "z_offset": "recommended",
    "belt_tension": "recommended",
    "input_shaper": "recommended",
    "pressure_advance": "optional"
  }
}
```

`PrinterDetector::get_calibration_step_tiers()`
(`src/printer/printer_detector.cpp#get_calibration_step_tiers`) returns the raw pairs, and
`tier_overrides_from()` drops any entry whose step id or tier the catalog does not know, so a typo
in the database is ignored rather than inventing a step. A tier never makes a step appear: a step
the printer lacks stays hidden whatever its tier says.

### Heaters: tuned heaters and the bed

`applicable_steps()` decides two things about the Heaters step from `CatalogInputs`'
`has_heated_bed`, `nozzle_tuned` and `bed_tuned`, which `catalog_inputs_from()` reads from
`PrinterDiscovery::heater_controls_in_config()`: the active extruder and `heater_bed` running
`pid` or `pid_v` (Klipper requires the gains), or Kalico's `mpc` with the model `MPC_CALIBRATE`
saves (`block_heat_capacity`, `sensor_responsiveness`, `ambient_transfer`; Kalico runs an MPC
heater only with all three). A vendor's shipped values count.

| Config | Heaters tier | `StepInfo::bed` |
|--------|--------------|-----------------|
| Every heater it tunes has tuning | `Optional`, over any database tier | `BedTuning::Optional` (`None` with no heated bed) |
| The bed has none | its tier as above (the K2 Plus: Required) | `BedTuning::Required` |
| Only the nozzle has none | its tier as above | `BedTuning::Optional` |

So a tuned printer is never told Heaters is due, and a run tunes the nozzle only unless the owner
picks the bed, whose cycles can take most of an hour on a large bed. `StepInfo::tunes_bed` says
whether this pick tunes it (set for a Required bed), and `price_heaters_step()` keeps the bed's
share in `bed_minutes`, counted in `minutes` only while `tunes_bed` is set.

**Hotend wattage data.** `assets/config/printer_database.json` carries, for some printers,
`heater_power: {"extruder": {"watts": 60, "source": "<url>", "confidence": "high"}}`
(`confidence` is `high` or `medium`). The app does not read it: the MPC power prompt starts at
a fixed default and offers fixed choices. The data is hotend only, because several AC beds use
one fixed element whose power depends on mains voltage.

---

## Firmware Routines

Some calibrations are the firmware's own: a motor calibration, motorized belt tensioning, the
cutter's position, a probe's scan model. HelixScreen only has to know whether the printer offers
one and what to send. `calibration_routines.cpp` holds that as data, and one runner, `ScriptedStep`,
runs any of it.

- **`RoutineInfo`** (one per routine, `routine_infos()`): its catalog id, name, description,
  warning, tier, minutes, flags and prerequisites. These rows become the catalog's first steps,
  `StepKind::Firmware`.
- **The provider table**: one `Provider` per firmware, recognized by a detection predicate, with a
  `RoutineRow` per routine it runs. A row's `available` predicate reads only what the printer
  exposes (config sections, `gcode_macro` objects); its `variants` builds the ways the routine runs
  on this printer ("X belt", "Y belt"), each a list of `RoutineAction`s: `Gcode`,
  `PositionedGcode`, `Prompt` (art, text, button), `PowerCycle` (what the owner does, and
  what the screen says once the printer is back) and `SaveConfig` (`SaveConfigWatch`: done once
  Klipper is back from the restart). A `PositionedGcode` follows the firmware's
  own console reply (`firmware_reply_begins()`, Klipper's `// ` set aside): its `waits_reply`
  sends the command once more at once, since the owner positioned the machine beforehand; it is
  done only on its `done_reply`. Any `!!` line during a command, an unrelated reply or none
  fails it. A row cites the documentation its sequence comes from.
- **`available_routines(hw)` / `find_routine(hw, id)`** answer for the connected printer;
  `catalog_inputs_from()` fills `CatalogInputs::routines` from `available_routine_ids()`.

| Firmware | Routine | Sequence |
|----------|---------|----------|
| Kalico K2 port | `motor_calibration` | per motor (X, Y; Z and Z1 with a `stepper_z1`): `M84`, the hands-on prompt (printhead to the middle, bed to the bottom), `MOTOR_CALIBRATE AXIS=<m>`, and the same again at once when the firmware answers "Calibration should be run with the printhead in the middle and the bed at the bottom."; done on "MOTOR_CALIBRATE: completed" |
| | `extruder_calibration` | `MOTOR_CALIBRATE AXIS=E STAGE=encoder`, a power cycle, Continue, `MOTOR_CALIBRATE AXIS=E STAGE=offset` |
| | `belt_tension` | `BELT_TENSION`, or `BELT_TENSION AXES=X` / `AXES=Y` |
| | `cutter` | `CALIBRATE_CUT_POS`; its bar follows the firmware's `Cut calibration: probing X=<x>` lines between `[box] pre_cut_cal_pos_x` and `check_cut_pos_x_min` (fallbacks -5.0 and -9.5), 100% on `Cut calibration complete` |
| | `probe_scan_calibration` | mixed probe mode (`[prtouch]` and `[cartographer]`): `G28`, `PRTOUCH_SCAN_CALIBRATE` |
| Sovol M1D | `input_shaper` | `_INPUT_SHAPER`, then `SaveConfig` |

**The input shaper as a routine.** A provider with `measures_shapers` set has heads on separate
carriages, each with its own accelerometer and saved shapers. The Input shaper panel's X/Y test and
`[input_shaper]` save would mix them up, so `open_input_shaper_panel()` opens the routine there, the
guided run leaves the step out, and without the routine there is no step.

**Progress inside one command.** A `RoutineAction` may carry a `ProgressSource` (its console-line
prefix, its done prefix, and the config keys holding the two ends of the range it counts across).
`ScriptedStep` then reports `(finished actions + fraction of this one) / actions`, with the matched
line as `StepProgress::detail`; the fraction never moves backward. An action with none, every other
routine and any firmware row without one, counts finished actions only.

**Running one.** Every routine tile on the Calibration screen calls `on_firmware_routine_clicked`
with its step id. `CalibrationRoutineOverlay` shows the routine's intro (`calibration_intro`: what
it does, its warning, its variants as chips, its badges), then runs a `ScriptedStep` over the
chosen variant. The overlay is the step's `RoutineHost`: it shows a prompt's art and button and
answers when it is tapped, keeps the resume point, and watches for the printer coming back. Stop
aborts the step; while a command runs in Klipper that is `M112` and a firmware restart, so the
overlay asks first. A firmware already waiting when the routine starts (a first run from the
console, or before this app restarted) calibrates on the first command, which by then comes after
the hand move. A run that fails while the firmware waits for positioning (`firmware_armed()`)
offers a Klipper `RESTART` on its Done, the only thing that clears that wait.

**Overdue commands.** A command that passes its timeout is not taken as finished: Klipper's idle
state reads Ready through a long Python command. The step sends `M400`, which Klipper answers only
once the command before it has finished, and repeats it until it is answered; Stop and the holds
stay up meanwhile, and the console listener stays, so a `!!` line still fails the command even
when the `M400` answers. A connection lost mid-command is treated the same way once it is back
(`RoutineHost::when_reconnected()`), and keeps the resume point.

**Power cycles.** At a `PowerCycle` action the step stores a `ResumePoint` (routine, variant, next
action) in the calibration history document (`"resume"`, beside `"steps"`) and waits until the
Moonraker connection drops and comes back with Klipper reporting ready live in the new session
(`PowerCycleLatch`), and then Moonraker's `machine.proc_stats` `system_uptime` is shorter than the
time since the request (`rebooted_since_request()`): a Klipper restart, a WiFi drop or a Moonraker
restart does not count, and the screen says the printer has not restarted yet. Once the printer is
back the owner taps Continue before the next command goes out. Where HelixScreen itself restarts
with the printer, the history read after the reconnect brings the point back. The overlay opens on
"The printer is back" by itself at most once per app session, and only when no print holds the
machine, no dialog is up and setup is done (`resume_opens_itself()`); otherwise one notice says a
calibration is waiting, and the routine's tile reads "Waiting to continue" and opens the same page.
Continue runs the rest from the stored action, Back gives the routine up. Ending the routine any
way drops the point.

Routines stay off the guided run: their results are the firmware's own, written without the
run's one save, and a power cycle inside a run would drop every result the run had staged.

## The Calibration Screen

`CalibrationHubOverlay` (`src/ui/calibration/ui_calibration_hub_overlay.cpp`) is opened by the
Advanced panel's Calibration row. `ui_xml/calibration_hub_overlay.xml` declares one
`calibration_hub_tile` per catalog step, in catalog order, each with the callback that opens that
step's own screen (the same callback the Advanced panel's row for it used). The overlay publishes
three subjects per step id, `cal_shown_<id>`, `cal_tone_<id>` and `cal_status_<id>`, and the XML
binds to them; it never builds tiles in C++.

`refresh()` runs on every show, on every return from a step's screen (`on_activate()`), and
whenever the history's version subject changes, since the history loads asynchronously and a
guided run records into it while the screen may be open. For each step it asks `tile_status()`:

```cpp
TileStatus tile_status(const calibration::StepInfo& step, const calibration::HistoryEntry* last,
                       const std::string* in_config) {
    if (last) {
        // "Done Nov 21 · 0.125 mm", the done color
    }
    if (in_config) {
        // Both axes' shapers fill a half-width tile at 800x480 on their own;
        // they only ever come from the config, so they need no label.
        if (std::strcmp(step.id, "input_shaper") == 0) {
            return {*in_config, TileTone::Idle};
        }
        return {fmt::format(lv_tr("In config · {}"), *in_config), TileTone::Idle};
    }
    // otherwise the tier's line
}
```

The precedence is the history's last result, then the value the Klipper config holds, then the
tier. A Done line carries the history's summary only where `tile_shows_reading()` says the step's
result is one short reading (Z offset, heaters, bed mesh, pressure advance and its printed tuning,
the first-layer coach, max flow, wall speed, a firmware routine);
a result per axis, belt, screw, tool or band, input shaping among them, reads "Done Nov 21" alone
and leaves the detail to the step's own screen. `TileTone` values (`Idle`, `Due`, `Done`) are the ones `calibration_hub_tile.xml` maps to
colors.

The pressure advance tile shows the more recent of the measured and the printed result, and a
routine stopped for a power cycle reads "Waiting to continue".

**The Guided calibration banner** sits above the tiles. It shows when the run would have at least
one step ticked by default, and says how many of those never ran and how long the run takes
(`guided_banner_text()`): "1 step due · about 10 min", "2 steps due · about 20 min", or
"Nothing due · about 25 min" once all have a result. That line follows the banner's lead sentence
and drops to its own line when both do not fit, so the step count and minutes are never cut. The
ESP32 firmware leaves the guided run out of its build, so the banner never shows there.

### In config: results the printer already holds

A printer tuned before HelixScreen kept any history still has its tuning in `printer.cfg`.
`results_in_config()` (`src/calibration/calibration_config_results.cpp#results_in_config`) reads
`configfile.settings` once at discovery and returns a short summary per step; `PrinterDiscovery`
keeps it as `calibration_in_config()`. A value that is unset, or at the value a stock config
starts from, is absent, so the tile falls back to its tier line.

| Step | Read from |
|------|-----------|
| `z_offset` | A Beacon proximity model's `model_offset`, else a Cartographer touch model's then scan model's `z_offset`, else the first probe-type section with a nonzero `z_offset`. Zero counts as untuned |
| `heaters` | The `[extruder]` `control` when it is `pid`, `pid_v` or `mpc` ("PID", "MPC"). A vendor's shipped values count |
| `bed_mesh` | A saved `[bed_mesh <name>]` profile, `default` preferred ("profile default") |
| `probe_scan_calibration` | A saved `[cartographer scan_model <name>]`, `default` preferred ("model default"): what Jacobean's `PRTOUCH_SCAN_CALIBRATE` saves |
| `input_shaper` | `shaper_type_<axis>` and `shaper_freq_<axis>` for each axis with a frequency above 0 ("X: MZV 36.7 · Y: EI 47.6") |

**The fallback probe rule.** Jacobean's K2 firmware keeps a Creality `[prtouch]` section beside a
Cartographer. Klipper allows one Z probe, so when another probe is configured that one is the Z
probe and the `[prtouch]` offset is not the printer's Z offset. `hw::is_fallback_probe_section()`
(`src/printer/hardware_object_table.cpp#is_fallback_probe_section`) names those sections, and the
Z offset reader skips them whenever any other probe section exists:

```cpp
bool other_probe = false;
for (const auto& [name, body] : settings.items()) {
    other_probe = other_probe || (is_probe(name) && !hw::is_fallback_probe_section(name));
}
for (const auto& [name, body] : settings.items()) {
    // ...
    if (!body.is_object() || !is_probe(name) || modeled ||
        (other_probe && hw::is_fallback_probe_section(name))) {
        continue;
    }
    // first nonzero z_offset wins
}
```

On a K2 with only `[prtouch]`, its `z_offset` shows as In config.

**One spelling per value.** The same file holds the formatters the guided run's results use
(`format_z_offset()`, `format_shaper_axis()`, `join_shaper_axes()`, `format_pid()`,
`format_mpc()`, `format_mesh_range()`), so a tile reads the same before and after a run. It also
holds `staged_z_offset()`, which reads the value a Z offset calibration left in
`configfile.save_config_pending_items`.

---

## The Calibration History

`CalibrationHistory` (`include/calibration_history_store.h`) keeps each step's last result in the
printer's Moonraker database, namespace `helix-screen`, key `calibration_history`:

```json
{
  "version": 1,
  "steps": {
    "z_offset": {"date": "2026-11-21", "summary": "-1.245 mm", "values": {"z_offset": -1.245}},
    "heaters": {"date": "2026-11-21", "summary": "Nozzle 22.1 / 1.08 / 113 · Bed ...",
                "values": {"extruder": {"control": "pid", "temp": 210, "kp": 22.1, "...": 0}}}
  }
}
```

- `summary` is ready to show; `values` keeps the numbers for later steps to estimate from.
- **A save writes only what changed**, as a dotted key (`calibration_history.steps.<id>`,
  `calibration_history.resume`), so two screens do not drop each other's steps. It reads the
  document first: a failed read or a document this version cannot read is left as it is.
- **Both the step screens and the guided run write.** A calibration's own screen records its
  result through `CalibrationHistory::record()`; in a guided run `MoonrakerRunFinisher::record()`
  records each finished step once its Save all is known to have happened.
- **It belongs to one printer.** Session wiring clears and reloads it after every discovery
  (`src/application/session_wiring.cpp`), so a printer switch or a reconnect reads the new
  printer's history.
- **A history that will not load is never overwritten.** A result recorded before a load answers
  waits in `pending_` and is merged into the loaded history, then written. A load that fails for
  any reason but "not found", or returns a document of another schema version, leaves both the
  stored value and the pending results alone until the next load.
- `version_subject()` bumps on every change, which is what the Calibration screen observes.

---

## The Guided Run

### Which steps a run offers

`guided_run_steps()` (`src/calibration/calibration_run.cpp#guided_run_steps`) filters the
applicable steps to the four a run can drive, Z offset, Heaters, Bed mesh and Input shaper,
drops any whose tier is `OnRequest`, and sorts them hands-on first:

```cpp
/// Hands-on first, then the order the catalog already ranks them in.
int run_rank(StepKind kind) {
    switch (kind) {
    case StepKind::ZOffset:
        return 0;
    case StepKind::Heaters:
        return 1;
    case StepKind::BedMesh:
        return 2;
    default:
        return 3;
    }
}
```

The Z offset goes first because it is the step that may need the owner at the printer; after it
the owner can walk away.
`picked_by_default()` ticks Required and Recommended steps; the run overlay locks Required ones on.
The Heaters card's **Bed** chip (`calibration_run_option_chip`, the Z offset's warm-up
chip's component) sets `RunOptions::heaters_bed`, offered where `StepInfo::bed` is not `None` and
shown only while Heaters is ticked; `with_run_options()` then sets `tunes_bed` and adds
`bed_minutes`, so the card, the Pick totals and the Running estimate follow the choice. A Required
bed shows the chip on with a lock and disabled, and `toggle_heaters_bed()` ignores it too.
In a step row (`calibration_run_pick_row`) the name line holds the name, the tier badge, the
step's chip and the last result. The badge and the chip keep their width; the last result takes
what is left and ends in dots first, then the name does, so a long translation never pushes the
chip out of the tile.

**Type.** The calibration screens and the first-run wizard's header and footer take their sizes
from the `cal_font_*` tokens in `ui_xml/calibration_wizard_tokens.xml`. At 800x480 (medium) they
match the app's own ladder: titles bold 24, subtitles and detail lines 16 (`font_small`), names
and buttons 18 (`font_body`), badges 14, the results table's mono 16. Large and xlarge step up
from there; small and below keep tighter sizes. A text that no longer fits at these sizes is cut
to fewer words, or wraps where the layout has room, rather than ending in dots.

### The four pages

`CalibrationRunOverlay` (`src/ui/calibration/ui_calibration_run_overlay.cpp`) owns the run, not
the view: closing the screen mid-run leaves the run going, and `open()` reopens at the page the
run is on. Every page binds to subjects the overlay publishes; the subject names are in
`init_subjects()`.

1. **Pick.** One full-width row per offered step, in a single column at every size, with its
   time, whether it needs the owner, a paper test, heat or noise, and its tile line. The guided
   run offers at most four steps (`in_guided_run()`), which fit at 800x480 with room to spare; the
   list scrolls should it ever hold more. The summary reads "3 steps · about 20 min" and the line
   under it says how much of that is hands-on; that the rest runs on its own is in the header.
2. **Before you start.** `prereq_lines()` lists every prerequisite of the picked steps once, in
   `kPrereqOrder`, with the steps that need it ("For: Z offset, Bed mesh"). The owner ticks each
   one; an accelerometer is pre-ticked, since the run only offers input shaping where discovery
   found one. Start is enabled once nothing is left to check. Coming back to this page clears the
   ticks.
3. **Running.** The current step's name, its phase line and a progress bar (or an indeterminate
   one while the step reports `percent = -1`), a safety line per step ("Do not touch the nozzle or
   the bed."), live temperatures during the heater step, and "Step 2 of 4 · about 15 min left".
   Once the steps end, the page says how they came out (`run_tally()`, `run_end_title()`):
   "Calibration finished" with a DONE badge only when every step finished, else "2 of 3 steps
   didn't finish" or "No step finished" in the warning tone, and the Results page takes the same
   title with its amber lead.

   **The screen.** The Before you start page tells the owner they can leave. The overlay wakes the
   display (`request_display_wake()`) when `calls_for_owner()` says the change matters: the steps
   ended, a step did not finish, or a step that needs the owner started. While the steps run it
   holds the screen up (`DisplayAwakeToken`) only when **Sleep while printing** is off, the same
   rule a print follows; with it on (the default) the screen may sleep and is woken as above.
4. **Results.** Per step, the value before the run (its history summary, else its In-config
   value, captured when the run started) beside what the run measured. There is no per-step keep
   column: a run saves everything `saves()` accepts or nothing. The primary button is
   `results_primary_label()`: **Save and restart Klipper**, **Save** when the save is known not to
   restart (Kalico), or **Done** when nothing is saved. Only a save needs the printer
   (`primary_needs_printer="cal_run_offers_save eq 1"`), so **See results** on the Running page and
   **Done** stay live while the printer is unreachable. **Discard all** shows while
   `CalibrationRun::can_discard()` holds: something to save, or a finished step with
   `restores_on_discard()` (a firmware-stored Z offset) even when nothing else is staged.

**Setup's last page.** The setup wizard ends on a Calibration page (`WizardCalibrationStep`)
that lists the steps a run would tick and how long they take. **Calibrate now** finishes setup
first (`complete_then()`) and then opens the run on Home; the footer's Finish reads **Skip for
now** and only finishes. The page is skipped when there is no printer connection. While Calibrate
now's run is open the first-run tour waits; the run releases it in `on_dismissed()`.

### CalibrationRun, StepContext and the step contract

`CalibrationRun` (`include/calibration_run.h`) is LVGL-free and runs a vector of
`CalibrationStep`s in order. It gives each step a `StepContext` that lives as long as the run:

```cpp
struct StepContext {
    IMoonrakerAPI& api;
    std::function<void(const StepProgress&)> progress;
    std::function<void(StepOutcome)> done;
    /// Stop the whole run, as its Stop button does: this step's abort() is
    /// called and later steps do not run.
    std::function<void()> stop_run;
};
```

A step's contract (`include/calibration_step.h`):

- `start()` begins the step on the main thread and **never sends `SAVE_CONFIG`**: its result
  stays pending in Klipper until the run saves everything at once.
- `done()` is called exactly once per `start()`, with one of `Finished`, `Failed`, `Skipped` or
  `Aborted`. A step may call it from inside its own `start()`; `CalibrationRun::advance()` loops
  instead of nesting.
- `StepOutcome::failed_after(why, partial)` reports a failure after part of the result was
  staged (one heater tuned before the next failed, X shaped before Y failed). The results line
  then reads "Failed: ... Saves ...", and Save all writes that part with the rest.
- `abort()` stops the step at any point. `abort_restarts_firmware()` says whether that takes an
  emergency stop and restart, which drops everything the run had staged.
- `restores_on_discard()` and `restore()` are for a result the firmware persisted itself, outside
  Klipper's pending config (below).

A failed or skipped step does not stop the run; the next one starts. A step can fail while the
command it sent is still running in Klipper (a calibration that outlived the app's wait), and
whatever the next step sends would only queue behind it and time out there. So after a failed
step the run asks its `PrinterBusyWatch` (`make_printer_busy_watch()`, over `idle_timeout`, which
reads "Printing" while any command runs) and, while the printer is busy, waits: `current()` is -1,
`waiting_on()` names the failed entry, and the Running page reads "Waiting for the printer to
finish" with a WAITING badge. The watch reads the flag once a second, so one timer also covers
the wait's ceiling (`wait_ceiling_ms()`: twice the step's priced minutes and half an hour more) and
a printer switch that frees the subject; either ends the run with an `EndNote` the Results page
words. On the printer's first idle report the step gets `recheck_after_wait()`: the Heaters step
reads the gains a late `PID_CALIBRATE` staged (`staged_pid()`) and turns its failure into a finish,
so the results and the history match what Klipper will save. The next step then starts.

Klipper leaving READY while the steps run is latched: the run never starts another step, it ends
with `EndNote::KlipperStopped` at once during a wait, or when the running step reports, since the
restart may follow a heater fault. The watch counts an idle reading only from a READY Klipper,
because a klippy transition zeroes the busy flag before the run hears of it. Past the ceiling the
run ends but keeps watching, without a ceiling, so Save opens once the printer is idle. The late
recheck takes only gains that were not already pending when the step started (`newly_staged_pid()`). Stop while waiting (`StopEffect::PrinterFinishes`)
ends the run without aborting anything and never sends `M112`; its confirmation says the printer
finishes its command first. Until the printer is idle, `printer_finishing()` keeps Save and
Discard shut, since a `SAVE_CONFIG` would queue behind the command. The run's phases are
`Ready`, `Running`, `Results`, `Saving`, `Saved`, `SaveFailed`, `Discarding` and `Discarded`, and
every status or progress change calls the overlay's `on_change`, which republishes.

`klippy_restarted()` handles a Klipper shutdown or restart the run did not ask for: anything
staged is gone, so `results_lost()` turns true, each finished row reads "Dropped when the printer
restarted", and `can_save()` is false. The run's own save and discard restarts are excluded.

### The four steps

`make_run_step()` (`src/ui/calibration/calibration_run_steps.cpp#make_run_step`) returns the step
for a `StepInfo`, or nullptr for a step a run does not drive. Each wraps the code its own screen
already runs:

| Step | What it runs | Its result |
|------|--------------|------------|
| `ZOffsetStep` | The Z offset panel opened in run mode (`ZOffsetCalibrationPanel::open_for_run()`) | The value `ACCEPT` staged, read back from the pending items (`staged_z_offset()`); "Accepted at Z ..." when the firmware reports none |
| `HeatersStep` | `get_heater_control_type()` per heater, then `MPC_CALIBRATE` where the heater already runs MPC, else `PID_CALIBRATE`: the active extruder at 210 °C, then the bed at 60 °C when the pick tunes it (`StepInfo::tunes_bed`; `kRunNozzleTempC`, `kRunBedTempC`) | Each heater's gains or model, joined |
| `BedMeshStep` | The bed mesh panel's own calibration into the default profile, without its questions, toasts or save prompt (`BedMeshPanel::calibrate_for_run()`) | The stored mesh's range, or its profile name |
| `InputShaperStep` | `InputShaperCalibrator::run_both_axes()`: the accelerometer noise check, then X, then Y | Both axes' shaper and frequency |

### Z offset run mode

In run mode the Z offset panel behaves differently in four ways:

- **No intro and no bed-clear question.** The run's Before you start page already had the bed
  cleared and the paper ready, so the panel homes and probes on the activation its
  `open_for_run()` queued and opens on the tape screen. Retry starts over the same way. The
  intro never shows in a run: Abort cancels the warm-up or the paper test and closes the panel,
  so the run asks its "Z offset not set" question as for leaving unaccepted (below), and so do a
  manual probe ended outside the screen and a declined mounted-tool question. The chip shows
  only while the Z offset card is ticked, and keeps its value when hidden. The
  panel's Warm Bed switch does not apply: the Pick page's **Warm the bed first** chip on the Z
  offset card does (`RunOptions::zoffset_warm_bed`, offered where there is a heated bed), and
  the panel then warms the bed through the same path its switch uses before probing.
  The overlay prices the warm-up with the shared thermal model
  (`ThermalRateManager::estimate_heating_seconds("heater_bed", ...)`, from the bed's temperature
  now to `zoffset_cal::warm_bed_target_c()`), and `with_run_options()` adds those minutes to the step,
  so the card, the Pick totals, the hands-on minutes and the Running estimate all include it.
- **Accept only stages.** It sends `ACCEPT` and no `SAVE_CONFIG`; the completion state says the
  value is saved with the other results, and its Done button becomes **Continue**, which returns
  to the run. A firmware-managed printer applies the offset at once instead
  (`SET_GCODE_OFFSET` and the firmware's own save), and the step reports it as finished with
  nothing staged.
- **Leaving without Accept asks.** Closing the panel without an accepted result calls the run's
  callback with `accepted = false`. The steps after this one heat and move the printer, so going
  on is the owner's choice:

```cpp
/// The screen closed without Accept. The steps after this one heat and
/// move the printer, so going on to them is the owner's choice; anything
/// but Continue stops the run.
void ask_continue() {
    helix::ui::ConfirmOptions options;
    options.cancel_text = lv_tr("Stop calibration");
    options.on_cancel = [this, alive = std::weak_ptr<int>(alive_)]() {
        if (!alive.expired() && ctx_) {
            ctx_->stop_run();
        }
    };
    options.on_dismiss = options.on_cancel;
    helix::ui::modal_confirm(
        lv_tr("Z offset not set"),
        lv_tr("Continue with the remaining steps, or stop the calibration?"),
        ModalSeverity::Warning, lv_tr("Continue"),
        /* Continue: done(StepOutcome::skipped()) */, options);
}
```

Continue skips the step; Stop calibration, a backdrop tap or any other dismissal stops the run
through `StepContext::stop_run`.

### Heater calibration on Kalico: TOLERANCE and per-cycle progress

Mainline Klipper's `PID_CALIBRATE` runs a fixed five cycles. Kalico's repeats cycles until the
last ones agree within `TOLERANCE`, 0.02 by default, and a bed's cycles take minutes each, so a
bed could run for most of an hour at the default. Discovery marks Kalico from `printer.info`'s
`app` field, which sets `PrinterDiscovery::pid_calibrate_takes_tolerance()` (and
`save_config_takes_restart_param()`, below). `helix::pid::calibrate_tolerance()` then picks:

```cpp
// Kalico's own default (pid_calibrate.py TUNE_PID_TOL).
constexpr double kHotendTolerance = 0.02;
// Kalico's docs: noisy readings need 0.03 or more. A bed's cycles run for
// minutes each, and a large bed's spread falls to 0.15 in about six of them
// where 0.05 takes about nine, so it settles for the looser fit.
constexpr double kBedTolerance = 0.15;
```

`calibrate_command()` appends `TOLERANCE=0.15` for `heater_bed` and `TOLERANCE=0.02` for any other
heater on Kalico, and nothing on mainline. `MoonrakerAdvancedAPI::start_pid_calibrate()` builds
its command through it, so the Heaters screen and the guided run send the same thing.

The PID progress collector parses each `sample:N pwm:... asymmetry:... tolerance:...` line
(asymmetry may be negative). The heater step turns it into progress
(`HeatersStep::report_pid_cycle()`): with a tolerance target the bar follows how close the cycles
are on a log scale, and the phase line reads "Bed: PID at 60°C · cycle 4, 0.70 (needs 0.15)";
without one it counts cycles out of `PidProgressTracker::kExpectedCycles`. Each heater's share of
the step's bar is its share of the step's priced time (below), so the bed's hour is not half the bar.

A bed under Kalico's tolerance runs for longer than any fixed wait: the RPC's 20-minute ceiling
expires and the collector's idle backstop arms. Each `sample:N` line, like each MPC phase, restarts
that backstop (`CalibrationCollectorCore::note_progress()`) for at least three of the longest gaps
between reports, timed on the main thread's tick, so a calibration that keeps reporting is never
cut off, and one that stops reporting still fails a window after its last cycle. Mainline's fixed
cycles print no progress lines, so the run passes the heater's priced time to
`start_pid_calibrate()` (`expected_ms`), and both waits stretch to 1.5 times it when that is longer
than `kPidTimeoutMs`.

**What the step costs.** `heaters_step_minutes()` (`include/calibration_catalog.h`) prices the
Heaters step from each heater's `HeaterPricing`: the thermal model's heating seconds to the
calibration temperature, plus the cycles a PID calibration runs times a cycle length that scales
with the heater's whole-climb rate (`ThermalRateModel::climb_rate()`), slower for a bed's mass.
Mainline runs five cycles; Kalico's tolerance mode is priced at six: a large bed's spread roughly
halves each cycle (0.70 at the fourth sample, 0.30 at the fifth), so it meets 0.15 around the
sixth. A heater already on MPC is priced as heating plus a fixed measurement.
`current_printer_steps()` applies it through `price_heaters_step()`, so the Pick page, the
Calibration screen's banner, setup's last page and the Running page's countdown all read the same
number.

### Stopping: the least destructive stop

Stop asks first, then calls `CalibrationRun::stop()`, which marks the running step Aborted and the
rest Not run before calling the step's `abort()`. A Klipper command that is already running can
only be stopped with `M112` and a firmware restart, and that restart drops everything the run had
staged. So each step sends `M112` only when its command is actually running:

| Step | Stop while waiting | Stop while its command runs |
|------|--------------------|-----------------------------|
| Z offset | nothing is sent | a manual probe ends with `ABORT`; no restart |
| Heaters | the control-type query is dropped | `M112` and a firmware restart |
| Bed mesh | the panel's preparation is canceled and the heaters it turned on go off | `M112` and a firmware restart, once `BED_MESH_CALIBRATE` was sent |
| Input shaper | homing or the noise check: dropping the calibrator ends its chain | `M112` and a firmware restart during either axis's test |

When the abort restarted the firmware and something was staged, `results_lost()` turns true and
the Results page says nothing can be saved. Stop before the run starts marks every step Not run.

### Save all and Discard all

**Save all** (`CalibrationRun::save_all()`) is enabled when some entry `saves()`: it finished or
failed after staging part of its result, and its result is not one the firmware persisted. It
calls `RunFinisher::save_all()`, which in `MoonrakerRunFinisher` is one
`SaveConfigWatch::begin()`. Only once the watch reports the save happened does the run record
each finished step into the history and move to `Saved`. A failed save moves to `SaveFailed`
with its reason, where the owner can save again or discard.

**Discard all** (`CalibrationRun::discard_all()`) works in two passes:

1. **Restore** each finished step with `restores_on_discard()`, one at a time. Today that is a
   firmware-managed Z offset: the firmware stored it the moment it was set, so no restart undoes
   it. `ZOffsetStep::restore()` sends the offset from before the step through the same
   `zoffset::firmware_managed_offset_gcode()` the step used, and the results row reads "Restored
   to -1.245 mm" or "Could not restore: ...".
2. **Ask Klipper** whether anything is pending (`RunFinisher::read_pending()`, an unreadable
   answer counts as pending). Nothing pending finishes the discard with no restart. Otherwise
   `discard_all()` restarts Klipper through the expected-restart contract, which drops every
   pending item. The decision is what Klipper holds, not what the steps reported, because a failed
   step can have staged part of its result.

A failed restart returns to Results with the reason, since the results are still pending.

---

## Saving: SaveConfigWatch

Klipper's `SAVE_CONFIG` writes `printer.cfg` and restarts as its last act, so it never
acknowledges the command: the rpc fails with "Klippy Disconnected" for a save that worked. Every
caller that sends it holds a `SaveConfigWatch` (`include/save_config_restart.h`), which owns the
whole contract: arm the expected-restart suppressions, send the save, absorb the dropped rpc, and
report success when Klipper is back READY. It still reports a real failure, an rpc error with no
restart in sight.

### Kalico: SAVE_CONFIG RESTART=0

Kalico's `SAVE_CONFIG` takes `RESTART=0`: it writes the file and stays up. Writing the file
changes nothing in the running Klipper, though, so a value Klipper reads once at startup keeps
its old value until a restart. Skipping the restart is safe only when every pending item is
already in effect, because the command that staged it also applied it.
`save_config::restart_required()` (`src/printer/save_config_live.cpp#restart_required`) decides:

```cpp
bool restart_required(const PrinterDiscovery& hw, const nlohmann::json& pending_items) {
    if (!hw.save_config_takes_restart_param() || !pending_items.is_object()) {
        return true;
    }
    for (const auto& [section, options] : pending_items.items()) {
        if (!item_live(section, options, hw)) {
            return true;
        }
    }
    return false;
}
```

`item_live()` accepts an item when one of the live rows does, each citing the Klipper code that
applies its value as it stages it:

| Row | Pending item | Live because |
|-----|--------------|--------------|
| `bed_mesh_profile_live` | `[bed_mesh <name>]`, saved or removed | the profile manager copies the mesh into its profiles as it stages it |
| `heater_pid_live` | a heater section's PID options, with `control` absent or a PID kind | `PID_CALIBRATE` switches the heater to the tuned control before staging it. MPC does not qualify: `MPC_CALIBRATE` restores the old control when it ends |
| `input_shaper_live` | `[input_shaper]` shaper types and frequencies, when an `[input_shaper]` is configured | `SHAPER_CALIBRATE` applies the shaper before staging it |
| `tool_offset_live` | `[tool <name>]` `gcode_{x,y,z}_offset` | `SET_TOOL_PARAMETER` applied it; `SAVE_TOOL_PARAMETER` only stages it |

Anything else restarts, including a probe's `z_offset` and `[stepper_z] position_endstop`: both
are only written to the config, and the running Klipper read the old value at startup. So on
Kalico a guided run of heaters (PID), bed mesh and input shaper saves without a restart, while a
run that staged a probe Z offset or an MPC model still restarts. On mainline Klipper every save
restarts.

### How begin() decides, and why each save carries a number

`begin()` reads `configfile.save_config_pending_items` first on a firmware that takes
`RESTART=0`, and branches:

- **Restarts:** `begin_with_restart()` watches the klippy state subject, arms the
  expected-restart suppressions, and sends `SAVE_CONFIG`. Klipper returning READY settles it.
- **Stays up:** `begin_without_restart()` sends `SAVE_CONFIG RESTART=0`. No suppressions are
  armed and the rpc's own reply is the outcome.

A pending-items read that fails assumes a restart. Each `begin()` takes a new number (`save_`),
and every callback that save sends checks `current(save)`, so a late reply or READY from an ended
save can neither settle the next save nor start a `SAVE_CONFIG` for it.

### query_restarts(): wording a confirmation

A confirmation before a save should say whether Klipper restarts. `query_restarts()` answers by
the same rule `begin()` uses, without saving:

```cpp
/// Whether a SAVE_CONFIG sent now would restart Klipper, decided as begin()
/// decides it. @p on_answer runs once, on the main thread, unless this watch
/// is destroyed first. A firmware that always restarts answers true without
/// asking; so does a pending-items read that fails.
void query_restarts(IMoonrakerAPI* api, helix::SharedCallback<void(bool)> on_answer);
```

The Z offset screen's Save and the INDX heater save ask it before confirming, so on Kalico a
save that skips the restart no longer warns of one. `begin()` asks again when it runs, so a change
staged between the question and the save still gets the restart it needs.

---

## Adding a Step

### A step the catalog and the Calibration screen know

1. **Add the kind and the row.** A `StepKind` value in `include/calibration_catalog.h`, a row in
   `kBuiltin` at its place in the run order, and bump `kStepCount`. The id is permanent: it is the
   history key and the subject suffix.
2. **Say when it applies.** A case in `applies()`, from a `CatalogInputs` field. A new field is
   filled in `catalog_inputs_from()` from a capability subject, never by asking the printer
   directly, so the catalog stays testable.
3. **Add its tile.** A `calibration_hub_tile` in `ui_xml/calibration_hub_overlay.xml` with
   `step="<id>"`, its label (sentence case), icon and the callback that opens its screen. Mark
   the name with `TR_NOOP` and add the strings to every locale.
4. **Optionally, an In-config reader.** A function in `results_in_config()` that returns a short
   summary when the config holds a tuned value, built from the shared formatters.
5. **Optionally, a database tier.** A `calibration.steps` entry for the printers where its tier
   differs from the default.
6. **Tests.** `[calibration_catalog]` cases for `applies()` and the tier, and
   `[calibration_history]` for any reader.

### A firmware routine

1. **Another firmware's version of a routine the table knows**: a `Provider` row with its
   detection predicate, and a `RoutineRow` per routine, in `calibration_routines.cpp`. Nothing
   else changes.
2. **A new kind of routine**: a `RoutineInfo` row at its place in the run order, bump
   `kRoutineCount` (`include/calibration_catalog.h`), and add its tile to
   `ui_xml/calibration_hub_overlay.xml` with `callback="on_firmware_routine_clicked"`.
3. **Ground every predicate** in what the printer exposes, and cite the documentation or source
   each sequence comes from beside the row.
4. **Tests.** `[calibration_routines]`: which printers offer it, and exactly what it sends.

### A step the guided run drives

1. **Wrap the code that already runs it.** Subclass `CalibrationStep` in
   `src/ui/calibration/calibration_run_steps.cpp`: call the API, calibrator or panel its screen
   uses, report `StepProgress`, and call `done()` exactly once. Never send `SAVE_CONFIG`; give a
   panel a run mode, as the Z offset and bed mesh panels have, when it would.
2. **Make abort least destructive.** Send `M112` (`stop_with_firmware_restart()`) only while a
   Klipper command is running, and return true from `abort_restarts_firmware()` only then.
3. **Report partial results** with `StepOutcome::failed_after()` when a failure leaves part of the
   result pending.
4. **Persisted results restore.** If the firmware stores the result itself, implement
   `restores_on_discard()` and `restore()`.
5. **Offer it.** Add its kind to `in_guided_run()` and `run_rank()` in `calibration_run.cpp`, a
   case in `make_run_step()`, its id to `kRunStepIds` in `include/ui_calibration_run_overlay.h`,
   rows in `ui_xml/calibration_run_overlay.xml`, and a safety line in `warning_for()` if it heats
   or moves.
6. **Check the save.** If its result is applied live when staged, add a row to `kLiveRows` in
   `save_config_live.cpp` citing the firmware code that applies it; otherwise a Kalico save that
   includes it restarts, which is the safe default.
7. **Tests.** `[calibration_run]` cases with a fake step and a fake `RunFinisher` cover ordering,
   stop, save and discard without a printer; follow the existing ones in
   `tests/unit/test_calibration_run.cpp`.

## The Tip Forming Tuner

Calibration -> Tip Forming tunes the tip a filament system forms when it unloads
(#2187). The tile shows when the connected backend implements `ITipForming`
(`CatalogInputs::has_tip_forming_tuning`); today that is AFC with its own routine
(`[AFC] form_tip_cmd: AFC`). The firmware build leaves the tuner out.

**What the firmware does.** AFC's `tip_form()` pulls 15 mm at `unloading_speed_start`,
pulls the rest of `cooling_tube_position + cooling_tube_length` at `unloading_speed`,
**then** waits for `toolchange_temp`, then strokes `cooling_moves` times between depth
`position` and `position + length`, then the optional skinny dip. So the cool-down only
reaches the cooling strokes: the separation pull always runs at the print temperature.
`SET_TIP_FORMING` changes the running values only, and AFC has no save of its own, so
the tuner writes `[AFC_form_tip]` in `AFC/AFC.cfg` through the backend's `AfcConfigManager`.
AFC heats to the lane's own temperature on load and unload, so the screen shows that
temperature and does not set it.

**Setup** picks the lane, and the hotend: the TZ V6 2.0 profile or three measurements
(nozzle tip to block top, block top to heatsink top, heatsink height), kept per printer
under `tip_forming/` in the settings. `suggest()` puts the cooling band at the heatsink's
bottom, rounded up, with a stroke of 0.65 of the heatsink, and suggests a cool-down 30 °C
under the print temperature (never under the material's floor), no ramming, 80/40 mm/s
pulls and 8 strokes: for a TZ V6 2.0 with PLA at 220 °C that is the V0's tuned
27 / 12, 190 °C.

**A pass** is Confirm (every heat and move listed: the other lane's unload when one is in
the toolhead, the heat, load, form and unload, eject), then the lane operations through
`ITipForming::run_tip_forming_step()`. The trial values go to the firmware just before
the load, with `form_tip` switched on for every pass while it was off (a firmware restart
puts it back off). A refused `SET_TIP_FORMING` or `AFC_TOGGLE_MACRO` stops the pass. A confirm the printer is no longer ready for goes back with
the reason on screen; on a later pass that is usually the strand not back in its lane. A step counts done
once the firmware answers and the toolhead shows the lane in (or out), within
`TipFormRunner::kSettleTimeoutMs`.

**Judge** matches the strand's end to four pictures. `adjust()` decides the next pass:

| Tip | Change |
|---|---|
| Clean taper | none: save |
| Long hair | skinny dip on, back to 2 mm past the block top, 30 / 70 mm/s |
| Fat and ribbed | ramming down 5 while above 0, else the band up 2 mm (never past the heatsink top) |
| Blob | 2 more strokes (up to 12) and the cool-down 5 °C lower (first 10 under print), not under the floor |

**Save** writes the values the pass ran, and asks first ("Tip forming is off. Turn it on
too?") when `form_tip` is off. It sends them with `SET_TIP_FORMING` too, and reads AFC.cfg
fresh before editing it, writing each value that differs from what the file holds now (or that the file holds
no readable value for), so edits made in a web editor since connect stay and nothing else
the screen holds unsaved goes with it; a failed save leaves nothing staged. With no
`[AFC_form_tip]` section in AFC.cfg the save fails with the lines to add by hand. AFC is
tunable only with `form_tip_cmd: AFC`: left out, the option reads None. `tool_cut` and
`form_tip` come from `configfile.settings`, so a failed AFC.cfg download cannot hide a
cutter.

**Safety.** Nothing starts while a print holds the printer, and the confirm checks
everything Start did again; the runner looks once more right before each lane operation.
A print starting at any point of a live tune puts the firmware's own values and
`form_tip` back at once and stops a pass under way (`TipFormFlow::interrupted()`); Klipper
restarting stops it with nothing to send back. A dropped link stops it too and owes the
restore to the reconnect: once the printer answers again, after
`TipFormRunner::kOwedSettleMs`, the runner reads the firmware's values again and sends
them, and the configured `form_tip`, once. `AmsBackendAfc::on_klippy_ready()` reads the
config again on every READY and forgets any runtime `form_tip` switch. A pass confirmed or a save made
before the restore lands cancels it, since each sends its own values, and a link that drops
mid-save owes nothing. Start, and a READY while no tune runs, read the firmware's values
again, so Setup and the tune's exit use what Klipper runs now. Every ending but Saved puts them back
too (`TipFormFlow::exit_actions()`); leaving mid-operation or mid-save waits for that to
answer first, and only a save that lands is recorded. The nozzle is turned off at the end only when it was off at the start.

---

## Rotation Distance

Calibration -> Rotation distance is Klipper's measure-and-trim procedure
(Klipper's own Rotation Distance page), guided. The user marks hand-fed filament, types the
caliper's reading from a fixed point to the mark, the printer extrudes, and the user types what
is left. The new value is `old * actual / requested`.

**Length.** 100 mm when the mark is at least 110 mm out. Nearer marks feed less, in 10 mm steps
down to 50 mm at 60 mm (`extrude_length_for()`), so a slightly long result still leaves a mark. It
goes out at 1 mm/s in 10 mm commands (less when
`max_extrude_only_distance` is smaller), each with relative E and flow at 100% inside
`SAVE_GCODE_STATE`. Stop acts between commands.

**Which value it scales.** Klipper's status does not report `rotation_distance`, and
`configfile.settings` keeps the startup value after a live change. The runner sends
`SET_EXTRUDER_ROTATION_DISTANCE` without `DISTANCE` and reads the console answer
(`parse_live_reply()`), falling back to the config.

**When a save is live.** Klipper answers an unknown command with an info line, not an error, so a
Klipper without `SET_EXTRUDER_ROTATION_DISTANCE` (before 2022-01-29) would seem to accept the save.
Only an answer to the query above proves the command (`Flow::live_command_known()`). Without one
the value is saved for the next restart, the screen says so, and it does not offer Run again:
the old value still runs.

**Verdicts** (`rotation_distance::evaluate()`):

| Off by | Verdict | Offers |
|--------|---------|--------|
| up to 0.5% | Accurate | nothing to save: a caliper cannot tell |
| up to 10% | Trim | Run again, or Save, live when the command is known, through `rules::rotation_distance()` |
| more | GearSuspect | the known extruders that fit, or Run again. With no fit, or after "None of these", Save anyway (the distance alone, as for Trim) once a second pass lands within 5% of the first (`Flow::far_off_repeated()`): a mistyped distance looks the same as a wrong gear |
| hardly moved | NoFeed | what to check |
| mark went inside | MarkGone | a 20 mm pass, which only rules a gear error in or out |

**Correcting a distance.** The result keeps both typed distances, and `Flow::correct_mark()` and
`Flow::measured()` work it out again from a new one without another extrusion.

**The drawing.** `<rotation_distance_sketch>` follows the stage: a caliper from the tube's rim to
the mark, the strand moving while the printer feeds, and on the result the gap between where the
mark stopped and where it should have. Klipper reports nothing while it extrudes, so the position
comes from the time and the commanded speed (`Flow::extruding_mm()`), held at the end of each
command until its reply. Its parts (strand, PTFE tube, caliper, shapes, text) are
`include/illustration_kit.h`, for any drawn instruction. `HELIX_MOCK_EXTRUDE_REALTIME=1` makes the
mock take as long as the printer does.

**A wrong gear ratio.** The formula hides one behind an odd `rotation_distance`, so a result
over 10% off is compared as filament per motor turn (`rotation_distance / gear_ratio`, scaled by
what was measured) with `known_extruders()`. That number does not identify an extruder by itself
(Clockwork 2 and Orbiter 2 are 2% apart), so the screen lists the fits and the user picks.
Extruders geared as the config already says are left out. `rules::extruder_gearing()` writes
`gear_ratio` and the measured `rotation_distance` together and restarts Klipper, and the screen
asks for a second measurement.

A new row in `known_extruders()` needs the maker's own published Klipper values, not a user's
config.

**What it refuses.** A job, a pending preheat, an extruder with no `rotation_distance`, and a
lane seated in the toolhead (`AmsState::lane_seated()`): a filament system's filament cannot be
marked and fed by hand. A tool change during the run ends it, since `G1 E` moves the active
extruder.

Each extruder section is measured on its own. The firmware (ESP32) build leaves the screen out.

## Load Cell

Calibration -> Load cell teaches a `[load_cell_probe]` what a weight reads: `TARE` on an empty
bed, then `CALIBRATE GRAMS=n` with a known weight. Klipper refuses to home Z until it has.
Nothing on the screen moves an axis or heats.

**Firmwares.** Only Klipper's and Kalico's `[load_cell_probe]` has a row today. Another one is a
`Provider` row plus a `LoadCellSession` subclass; the runner, the screen, homing and the catalog ask
`load_cell::` and never name a firmware. FlashForge's AD5M and AD5X have no row: their load cell
sits behind its own controller (`H1` tares it, and `H2 S500` calibrates it with a fixed 500 g over
the AD5X's serial line), and the AD5M mods (Forge-X, zmod) show no command that sends the second from Klipper.

**The guided run** does not run it. While the step is Required, `guided_run_steps()` marks every
step with `kPrereqLoadCell`: "Before you start" shows a row nobody can tick, which opens this
screen, so no run starts before the load cell is calibrated.

**An empty bed.** A reading that moves the printed percentage by less than 0.05
(`kMinPercentChange`) is never saved: noise alone prints a positive counts per gram.

**Saving.** An accepted value goes through `ACCEPT` and the normal save with restart. Klipper
refuses a weight that moves the reading less than 1% of the sensor's range, which on a 300 kg
cell is about 3 kg, though the counts per gram it prints are good far below that. When that is
the only refusal, the screen reads the weight twice (within 2%) and writes `counts_per_gram` and
`reference_tare_counts` to the config itself. A sensor with one tare count per channel cannot be
written from the console's single number, so there the screen names the weight needed.

## The First-Layer Coach

Calibration -> First-layer coach (#1840) tunes the Z offset by eye and touch on a test
print. It is the second user of the banded session the pressure advance tuner runs on
([PRESSURE_ADVANCE_TUNING.md](PRESSURE_ADVANCE_TUNING.md)), with strips instead of layers
as its positions and the Z offset instead of K as its value. Pure logic:
`include/first_layer_coach.h`; the screen: `FirstLayerCoachOverlay`
(`ui_xml/first_layer_coach_overlay.xml`). Offered on every printer
(`StepKind::FirstLayerCoach`, OnRequest); the firmware build shows the tile and leaves the
screen out, as it does for the PA tuner.

**The shared banded session.** `tuning::BandedSession` (`include/banded_tuning.h`) owns the
states (Idle, Starting, Printing, Picking, Done), ramp versus manual, the band log of what
the printer *reported* per position, `fit_bands`, picking, and abandon restoring the
original. A routine supplies a `BandPlan` (positions, the planned value per position, its
extent) and `ValueRules` (the clamp, and whether the first value goes out when the print
starts). `pa::TuningSession` derives from it; `coach::Session` owns one and adapts it to
microns. The test-print plumbing with no K in it (start and end macros, printable area,
ready and finish lines, the flow hold, the prime line, `is_tuner_print`) is
`include/tuning_test_print.h`.

**The pass.** The one question picks it, relative to the offset in effect, highest strip
first so the riskiest prints last. The table: About right +0.050 to -0.075 in 0.025 steps,
Too high 0 to -0.250, Too low +0.250 to 0 (0.05 steps), Not sure +0.200 to -0.200 (0.08).
How far a pass may reach below the start follows the strip's layer height
(`drop_limit_microns()`, the one rule): a strip lower than its own height under a good
first layer drives the nozzle into the bed. About right and Not sure reach at most 0.75
layer; Too high, where the user has said the nozzle is too high, up to 0.25 mm but no more
than 1.25 layer; Too low never goes below the start. A pass that would reach further is
scaled down whole, steps and all, so it keeps six strips:

| Layer (nozzle) | About right | Not sure | Too high |
|---|---|---|---|
| 0.2 mm (0.4) | +0.050 to -0.075, 0.025 | +0.150 to -0.150, 0.06 | 0 to -0.250, 0.05 |
| 0.1 mm (0.2) | +0.050 to -0.075, 0.025 | +0.075 to -0.075, 0.03 | 0 to -0.125, 0.025 |
| 0.3 mm (0.6) | the table | the table | the table |

A shift down after a pick at the bottom reaches no further than Too high's limit.
`clamp_pass()` keeps every strip no more than 0.25 mm under the start and inside the Z
axis (`offset_limits()`: the first layer stays above `position_min`, the travels under
`position_max`); strips the clamp lands on one offset print once, so a pass can have fewer
than six. `refine()` offers the next pass: a fine one (the About right shape around the
pick) after a coarse pass, the same steps shifted up or down when the pick was an end strip.

**The print.** `fit_strips()` lays six strips front to back across a centered square about
2/3 of the printable area's narrower side (strip 0, the highest, at the back), 2 layers each
at half the nozzle, shortened until `estimate_print_seconds()` fits 13 minutes; both speeds
are held to the material's flow limit. The file sets no Z offset. Its upload name starts
`helix_first_layer_coach`, which `tuning::is_tuner_print()` recognizes, so the ordinary
completion alert stays out.

**The marker protocol.** Each strip has two markers, and the last strip is followed by
a third: `RESPOND MSG=helix_coach:strip=<n>/<count>` (send strip n's offset now),
`RESPOND MSG=helix_coach:print=<n>/<count>` (strip n starts extruding) and
`RESPOND MSG=helix_coach:done`. Klipper echoes them with its `[respond]` prefix (`echo:` by
default), and `coach::parse_marker()` finds `helix_coach:` wherever it starts a word, so a
custom `default_prefix` works. Klipper reads the file up to about 2 s ahead of the nozzle,
and an `M400` holds the reader until the toolhead is idle, so each marker follows one:

```
M400                                  ; strip n-1 has finished
RESPOND MSG=helix_coach:strip=n/6     ; HelixScreen sends strip n's offset
G1 Z2 / travel / G4 P1000 / M400      ; the offset lands before the strip extrudes
RESPOND MSG=helix_coach:print=n/6     ; strip n starts: the map lights it
G1 Z0.2 / extrusion ...
```

Between `strip=n` and `print=n` (the lift, travel and dwell, 2 to 3 s) the strip the user
is watching is still n-1, so a back-off then counts against strip n-1 and goes to the strip
before it (`Session::printing_strip()`); a strip whose offset went out but which never
started is not a strip that printed.

**`[respond]` is required.** Without it Klipper answers "Unknown command" to each marker and
keeps printing, so every strip would print at the start height. Discovery records
`PrinterDiscovery::has_respond()` from `configfile.settings`; the setup refuses a printer
without it and names the line to add. A printer whose settings have not arrived is not
refused. The setup also refuses until the printer has reported `gcode_move.homing_origin`
(`PrinterMotionState::z_offset_reported()`), and always on firmware that stores every relative step
for the mounted head (`zoffset::firmware_applies_z_offset_per_head()`, a Creator 5 on Z-Mod): the
file's own restore is absolute, so the last strip's height would stay stored for that head.

**Sending the offset.** The session sends relative deltas from the offset it last *asked*
for, so a marker that arrives before the previous change's report still lands right, and
never an absolute Z of its own. The screen sends them through `zoffset::adjust()` (the
pending delta a save folds in, MOVE=1 when homed); during the print the base is the
session's. After it the target goes out as an absolute `Z=`, since a step the printer refused
leaves the displayed offset wrong as a base; only firmware that stores each head's steps
(`firmware_applies_z_offset_per_head()`) still gets a relative one. Before the run has
sent anything, a different reported offset (a start macro or material offset setting it)
becomes the run's start.

**Safety.** The highest strip prints first. **Back up one step** goes to the previous strip's
offset (one step above what is asked when there is none) and **Back to start height** to the
start, never lower than what is printing (a pass from above holds instead); both act at once
and stop the descent, and the strips after print at that height ("Held at" on the map).
The strip backed off on is the too-low witness and cannot be picked; the strip before it is
the lowest candidate. Leaving the screen mid-print holds the start height. When the print
ends the start offset goes back (`Session::restore_start()`) until a strip is picked;
Discard leaves it there. Klipper has already queued 1 to 2 s of moves, so any change lands
after that, as babystepping does anywhere; the strips print at 25 and 40 mm/s to keep that
short.

**What the screen shows.** The big number is the offset the printer last reported
(`PrinterMotionState::get_reported_z_offset_subject()`), since that is what is printing;
the run's asked value shows only until the first report. When the report has disagreed
with what the run asked for longer than 3 s (`kUnconfirmedMs`, checked by a timer the
overlay cancels in `cleanup()` and its destructor), a warning says the printer has not
confirmed the change and points at the emergency stop.

**Known limit.** A print canceled from another client, or one that stops before the done
marker while HelixScreen is down, never reaches the file's restore line, so the last strip's
offset stays live until the next restart or offset change.

**The file's restore and a rebased start.** The file writes back the offset read before the
print. When a start macro changed it, the session's start follows the macro, so the restore
is not the run's start; the screen, when it is there, puts the run's start back after the
print. Its report can arrive before the done marker's echo: once the last strip has started,
a report of that value the run did not ask for ends the test instead of counting against the
last strip.

**The unsaved adjustment.** Where the firmware sets part of the live offset itself, a save
folds in the pending delta, not the live offset. The strips' steps do not add up to it (the
file's restore is no step), so once the print is over `settle_adjustment()` sets it: the delta
from before the run, plus the pick's distance from the run's start. When the printer replaced
the offset at the print's start, a pick counts from that offset alone.

**Saving.** The pick is applied at once. Save asks `zoffset::current_save_route()` and
`zoffset::save_timing()`: a machine-wide save runs Z_OFFSET_APPLY_* and SAVE_CONFIG, which
restarts the firmware, so it never runs while a print holds the machine; it waits on
`job_holds_machine` and then asks through `save_dirty_offsets_shared()` with the usual restart
notice. A firmware that keeps the offset itself has nothing to save; a per-material save runs
at once.

---

## Mock and Debugging

- `./build/bin/helix-screen --test -vv`, then Advanced > Calibration, drives the screen and the
  run against the mock printer. `HELIX_MOCK_AMS=afc` adds the Tip forming tile: the mock rig
  serves `AFC/AFC.cfg` and `[AFC_form_tip]` as AFC ships them.
- The mock's extruder is a Clockwork 2 (22.679, 50:10) and answers
  `SET_EXTRUDER_ROTATION_DISTANCE`. The result follows the distances you type: 120 then 23 is a
  trim, 120 then 42 is a gear mismatch with two fits.
- `HELIX_MOCK_KALICO=1` makes the mock report Kalico: MPC heater control, and `SAVE_CONFIG
  RESTART=0` that writes without restarting
  ([MOCK_ENVIRONMENT_VARIABLES.md](MOCK_ENVIRONMENT_VARIABLES.md#helix_mock_kalico)).
- The run logs every step start, outcome, stop, save and discard under `[CalibrationRun]`;
  `SaveConfigWatch` logs whether a save restarts and why under `[SaveConfigWatch]`, including the
  pending items that forced a restart.
- The First-Layer Coach runs whole against the mock: it echoes every `RESPOND` line of the file
  (strip, print and done markers alike)
  as the simulated print passes them and moves `homing_origin` on `SET_GCODE_OFFSET`; with
  `--sim-speed 30` a pass takes under a minute. The screen logs each offset change under
  `[First-Layer Coach]`.
- Screenshot recipes: `calibration`, `pid`, `input-shaper` and `zoffset` in
  `scripts/screenshot-recipes.sh`.

---

## Skew and Shrinkage

Calibration -> Skew and shrinkage prints a flat ring, takes caliper readings and saves an XY
skew. Skew belongs to the printer, shrinkage to the filament.

**What is measured.** The ring has flats in four directions, 112 mm outside and 88 inside (92
and 68 on small beds). Outsides grow with over-extrusion and insides shrink, so their mean is
free of it, and half their difference is the wall offset. Skew is the difference of the two
diagonals, with the sign of Klipper's `xy_skew`; shrinkage is common to all four. A scale error
common to X and Y cannot be told from shrinkage: the belts are trusted. XZ, YZ and Z need an
upright piece and are not measured.

**Doubtful readings.** Two readings more than 0.10 mm apart ask for a third and the middle one
counts. A length far from the expected one is refused with the likely reason (inches, wrong
jaws, the other ring). A direction whose walls are odd, or four spots that contradict each
other, are asked for once more; after that the result is marked uneven. Save is offered only
for a skew clear of its uncertainty.

**The print.** Shipped OrcaSlicer toolpaths for 0.4 and 0.6 mm nozzles, 1.75 mm filament, moved
to the bed's center and given this printer's start macro, temperatures and limits. The markings change color once, near the top, so a filament
system swaps once. The ring is printed with `SET_SKEW CLEAR=1`, sent again at each layer because
a firmware's `RESUME` may load a profile, so its result is the whole skew and replaces the saved
one. A printer that loads skew only when Klipper starts stays without it
until the next restart; the start dialog says so.

**Saving** (`skew_save::plan()`). A named profile, `helixscreen`, because a bare `SET_SKEW` has no
name and AFC restores by name. The start macro loads it after everything that homes, levels or
heats; the end and cancel macros clear it before they move. An end macro covers a cancel macro
that calls it only when it carries the clear itself. Every edit is shown first, marked with
`# HelixScreen skew correction`, and undone by Remove. A cancel macro in a read-only file
(`mainsail.cfg`, `fluidd.cfg`), or one its firmware resets at updates (`managed_by_firmware()`),
is left to the user, with the lines to add. Lines typed in by hand count as saved.

**A firmware with skew macros of its own** gets no line. `kFirmwareProfiles` in
`src/calibration/skew_save.cpp` has one row per firmware: the macro its start macro calls to load
a profile, the one its end macro calls to clear it, and the profile's name. It counts only while
the printer's macros still make those calls, themselves or through a print macro they wrap; a
call that names another profile (`PROFILE=`) is the user's own correction and refuses the save. COSMOS (Centauri Carbon) is the one row, with
`my_skew_profile`. With AFC nothing is saved there: AFC loads the last profile again by name, and
the firmware's `SET_SKEW CLEAR=1` leaves the name in place. Remove sets `xy_skew` to 0 in a
profile Klipper saved or the user typed in, since the firmware would go on loading it.
Remove also writes `xy_skew: 0` when the SAVE_CONFIG block holds the profile without that option:
Klipper drops an option from its block when printer.cfg sets it too, and does not start on a
profile that lacks one.

**Filament systems** answer through `ISkewSupport`, since correction bends cutter and bin strokes:

| Answer | Who | What saving does |
|---|---|---|
| Corrects its own moves | CFS with an `extended_zone_transform` object and box `api_revision` 6 or higher | nothing more |
| Turns skew off and on | AFC | sets `variable_disable_skew_correction: True`; the end and cancel lines load an all-zero `helixscreen_off` profile |
| Needs a margin | Happy Hare's Blobifier, without a toolhead cutter | sets the margin from the measured skew, up to 0.5 mm |
| Unknown | everything else | shows the result and saves nothing |

Klipper reports a profile name after `SET_SKEW CLEAR=1` too, so the name alone does not say that
correction is on. Not in the ESP32 image.

## Test Cube

Calibration -> Test cube prints the HelixScreen cube: 25.00 mm on every side, the ribbon mark on
the front, the axis letters, and marks at 5, 10, 15 and 20 mm on the Z side. Two upright edges are
sharp: the front left one shows pressure advance and stays clear of cuts and seams, and the back
right one holds the seam (`SHARP`, `SEAM_OUT` in `model.py`). It measures nothing
itself and changes no calibration: an XY skew the printer has loaded stays on, unlike for the ring.

**The confirmation** is every test print's own, `confirm_test_print()` (`include/pa_tower_start.h`):
whose commands the printer will follow (`test_print_source()`), then the clear bed. Settings ->
Safety & Alerts -> Confirm test prints turns it off, and then only a print still on the bed asks. How a test print
starts on each printer: `docs/devel/PRINTER_MANAGER.md` § "Test Print Commands".

**Slice it yourself** shows a QR code for `docs/images/user/test-cube.stl` on main (`kModelLink`,
`include/test_cube_print.h`), so moving the file breaks the code on every installed screen. It is
the 0.4 mm cube from `model.py --small`, and 847 KB, and no package carries it. The ring has no such button: its
print turns skew correction off, and a ring sliced elsewhere would be measured with it on.

**The toolpaths.** `assets/test_cube/` has one per nozzle (0.2, 0.4, 0.6, 0.8 mm), sliced by
`scripts/gen_test_cube_toolpaths.py` from `tools/test_cube/model.py`, whose ribbon and letters are
sized to each nozzle's line. `tools/test_cube/preview.py` draws a toolpath at its real line width:
look at it before shipping a new one. OrcaSlicer's output differs from run to run, so a
regenerated file is never byte-identical. `model.py --parts` writes the cube as four parts for a
multicolor print from a slicer; the screen prints one color.

**The print** goes through `ToolpathPrinter`, as the ring's does. `helix_test_cube.gcode` is not a
tuner print (`is_tuner_print()`), so the usual completion message shows, and the file stays on the
printer for a reprint. The next cube replaces it. A finished cube is dated in the calibration
history.

A print file made from a toolpath lowers the acceleration limit and puts the printer's own back in
its last lines. `ToolpathAccelLimit` (`include/toolpath_printer.h`) covers the prints that never
get there: it follows every print of the cube's or the ring's file, whoever started it, and restores
the limit when that print is cut short. It takes the limit only while no job runs, since homing and
start macros lower it for themselves; without one it restores the configured `max_accel`.

Not in the ESP32 image: its flash has no room for the toolpaths.
