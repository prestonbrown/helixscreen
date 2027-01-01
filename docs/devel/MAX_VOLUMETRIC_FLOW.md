# Max Volumetric Flow

**The most a hotend can melt of a material, in mm³/s, per material and optionally capped per
head** (prestonbrown/helixscreen#2178). The pressure advance towers use it to pick their
speeds, and every purge or prime extrusion HelixScreen writes itself runs within it.

Module: `include/max_flow.h` + `src/printer/max_flow.cpp` (the resolution rule, the flow
formula, the field text, the per-head cap). Towers: `include/pa_tower_plan.h` +
`src/printer/pa_tower_plan.cpp` (the firmware tower), `pa::hold_to_flow_limit()` in
`src/printer/pa_tuning.cpp` (the classic tower). Tests: `tests/unit/test_max_flow.cpp`
(`[max_flow]`), `tests/unit/test_pa_tower.cpp` (`[pa_tower_plan]`), the
`[material_temps][max_flow]` case in `tests/unit/test_material_temps_edit.cpp`, and the
importer's cases in `tests/python/test_import_orca_filaments.py`.

---

## The signal

A hotend melts filament at a finite rate. Past it the extruder skips, or the line comes out
thin, and a pressure advance tower printed there judges wrong. Klipper has no such setting,
and no firmware reports one. Slicers carry it per filament: OrcaSlicer and PrusaSlicer's
`filament_max_volumetric_speed`. The value depends on the material, the hotend (a CHT or a
volcano melts more) and the temperature; HelixScreen takes the stored number as it is and
does not scale it with temperature.

## Flow

```
flow (mm³/s) = speed (mm/s) x layer height (mm) x line width (mm)
```

`max_flow::volumetric_flow()`. The line is a rectangle, the model OrcaSlicer's volumetric
limit uses. The line width is each tower generator's own:

| Tower | Line width | Source |
|---|---|---|
| Firmware tower (`PRINT_PA_TOWER`) | the nozzle diameter | Kalico's `pa_test` module (klippy/extras/pa_test.py in the Kalico repository), `gen_tower()`: `line_width = nozzle` (a band step widens it by `0.6 x nozzle / perimeters`; HelixScreen sends no `STEP_HEIGHT`) |
| Classic tower (HelixScreen's gcode) | 1.125 x the nozzle diameter | `src/printer/pa_tuning.cpp#line_width` |

The nozzle diameter is `nozzle_size::head_nozzle()` for the tuned head. The issue's Voron 0
tower, 80 mm/s at 0.2 mm on a 0.4 mm nozzle, is 6.4 mm³/s.

## Where the limit comes from

`max_flow::limit_for(material, catalog_id, extruder_index)`. The material's limit is the
first source that states one (`material_limit()`):

| Order | Source | Where it lives |
|---|---|---|
| 1 | The user's value for the material | the overlay's `types` entry, key `max_volumetric_speed` (`MaterialOverride::max_flow_mm3_s`), edited in Settings > Material Temperatures |
| 2 | The picked catalog product's own | `assets/filaments.json` product `max_volumetric_speed`, from the product's Orca profile; written only where it differs from its type's (`FilamentCatalog::product_max_flow()`) |
| 3 | The material type's | the shipped `types` row's `max_volumetric_speed`: Orca's generic profile for that type |
| 4 | The family's | the first shipped type of the material's `compat_group` (PLA for the PLA family, PETG, ABS, PA, TPU, ...) |

Then the head's cap (`max_flow::hotend_cap()`, Settings > Toolhead, one per extruder) lowers
it when lower, and stands in when no material source states one (`resolve()`, source
`Hotend`). With neither, the limit is unknown and nothing changes speed.

The picked product is the pressure advance setup's material chip's branded filament
(`MaterialSettingsManager::get_preset_filament()`), and a product of another material is
ignored, as for `product_nozzle_temp()`.

### The shipped defaults

`scripts/import_orca_filaments.py` writes them at `make regen-filaments`, from the pinned
OrcaSlicer tag (`ORCA_TAG`, v2.4.1): for each type row, `type_numbers()` takes the
OrcaFilamentLibrary's `Generic <type> @System` profile, else a base template that declares
that `filament_type` (`fdm_filament_pps` for PPS), trying each Orca spelling of the type
(`ORCA_TYPE_OVERRIDES`, `TYPE_MAP`: "Silk PLA" is Orca's "PLA Silk"). A type neither covers
carries none and falls back to its family at run time. No number is HelixScreen's own.
`printer_flow_limits` beside the types holds what the printer packs say per model, from their
generic profiles for a 0.4 mm nozzle at `ORCA_ID_TAG`; only where it differs from the type's.
A model Orca names differently is mapped in `ORCA_MODEL_FOR_PRINTER`.
Examples at v2.4.1: PLA 12, PETG 10, ABS 12, PA 8, TPU 3.2, PHA 6, PPS 4.

PEEK, PEI, PSU and PPSU have no Orca profile and their family's first type (PEEK) has none,
so they have no default.

## Settings

- **Material Temperatures** (`ui_settings_material_temps.cpp`): a Max Flow column beside the
  temperatures. Empty uses the default, which the placeholder shows (`default_max_flow()`:
  type, else family). A value equal to the default stores nothing. Range 0.5 to 100 mm³/s
  (`kMinSettableMm3S`, `kMaxSettableMm3S`), one decimal.
- **Toolhead** (`ui_settings_toolhead.cpp`): a Max flow row on each head's card, opening the
  keypad. 0 clears the cap. Stored per printer at `<printer>/nozzle/max_flow_<N>`.

## Pressure advance towers

### Firmware tower

`pa::plan_tower(config, nozzle, limit, max_velocity)` from the printer's `[pa_test]`
(`PrinterDiscovery::pa_test_config()`, the firmware's defaults filling what the section
leaves out):

- **FAST_VELOCITY** becomes the speed the limit allows at the config's layer height, in whole
  mm/s rounded down, capped at the toolhead's `max_velocity`. It goes up as well as down:
  the nonlinear model is fitted at the tower's fast speed, so the highest flow the hotend
  takes measures it best (Kalico's nonlinear pressure advance guide sets `fast_velocity` to
  the printer's speed).
- Where that is not above the config's medium velocity, **MEDIUM_VELOCITY** and
  **SLOW_VELOCITY** scale down with it, keeping the config's ratios, because the firmware
  checks `slow < medium < fast`.
- **LAYER_HEIGHT and PERIMETERS stay the config's.** A thicker layer cuts layers but not
  flow-limited time, and changes what the user's config tuned.
- The command carries all three velocities (`pa::tower_velocity_params()`), or none when
  nothing changed or the limit is unknown.

`pa::tower_seconds()` is the print time from the generator's own path (brim, every
perimeter's segments at each speed, the two 40 ms dwells per perimeter), moves at commanded
speed, acceleration ignored. The defaults come to about 29 minutes, against 31.7 measured on
a Voron 0. The setup screen's walk-away time and the tuner's time-left estimate use it,
plus `kPaTowerHeatHomeMinutes`.

### Classic tower

`pa::hold_to_flow_limit()` lowers the wall speed (100 mm/s) and the first-layer speed to fit
the limit; it never raises them.

### The note

The setup screen shows one line under the settings (`pa_tune_flow_note`,
`pa_tune_flow_state`): a warning when the printer's own speeds are over the limit (the
firmware tower's configured fast velocity, the classic tower's 100 mm/s walls), naming the
flow they need, the limit and whose it is (the material, or the hotend's cap), and the speed
the tower prints at instead; a muted line when the firmware tower runs faster than
configured. The smallest screens get a short form.

## Purges and primes

Every extrusion HelixScreen generates that lays no tower line is held to the limit, so a
low-flow material (PLA at 12 mm³/s) is not purged at a speed that suits ABS. A material with
no known limit keeps the speed it always had. Printer-side macros HelixScreen only calls
(`PURGE_LINE`, `LOAD_FILAMENT`, the start macro's purge) are not touched.

| Extrusion | Where | Held how |
|---|---|---|
| Prime line of every test print | `tuning::prime_line_lines()` | 20 mm/s lowered, in whole mm/s, until a 1.5 x line-width line at the first-layer height fits (`hold_speed_to_flow()`) |
| Filament panel Purge without a purge macro | `ui::filament_purge_fallback_gcode()` | 10 mm/s lowered through the strand's cross-section (`max_flow::hold_feed_rate_mm_min()`), for the loaded material on the active head |
| Mount-to-feed load's feed and purge on a toolchanger | `mount_feed::feed_or_retract_gcode()` | 5 mm/s lowered the same way, per head, from that tool's lane material |
| AD5X runout recovery Purge without the zMod bin macros | `AmsBackendAd5xIfs::runout_purge_gcode()` | 10 mm/s lowered the same way, from the lane that ran out |

A purge has no layer or line, so its flow is the strand's cross-section times the feed speed
(`max_flow::feed_speed_for_flow()`), not `volumetric_flow()`'s rectangle. The filament
diameter is the printer's `[extruder] filament_diameter`.

Not capped: the Extrude button (the user's own speed setting), the generic load fallback's
slow push (`filament_load_fallback_gcode()`, 5 mm/s into the melt zone, not a purge).

## Measuring it: the max flow test

Calibration > Max flow prints up to eight labeled patches, each at one steady flow, and the user
taps the highest one whose lines are still joined. Saving writes the material's limit, the first source in the
table above.

| File | Role |
|---|---|
| `include/max_flow_test.h`, `src/calibration/max_flow_test.cpp` | The flows, the layout and the print file. Pure |
| `include/ui_max_flow_test_overlay.h`, `src/ui/calibration/ui_max_flow_test_overlay.cpp`, `ui_xml/max_flow_test_overlay.xml`, `ui_xml/components/flow_test_patch.xml`, `ui_xml/components/flow_test_samples.xml` | The screen; publishes `flow_test_*` |
| `include/generated_test_print.h`, `include/ui_labeled_test_overlay.h`, `ui_xml/components/labeled_test_setup.xml` | What it shares with the wall speed test: the file's opening, numbers and closing; choosing, printing, following and keeping the print; the setup page. `WALL_SPEED_TEST.md` |
| `ToolpathPrinter::Request::generate` | Uploads, starts and follows the generated file like any test print |

- **The range** (`flow_test::Range`): the user sets its lowest and highest flow. Until then it goes
  around the limit in use, from the limit / 1.2 to 2.5 times it (`range_around()`): stock limits are
  careful. That stops at 30 mm³/s, about the most a hotend not built for high flow melts;
  a limit already near or above that goes to 1.4 times itself. Where the material's type is all that is known, OrcaSlicer's own profiles for this
  printer model come first (`filament::printer_max_flow()`): 25 mm³/s for PLA on an Adventurer 5M,
  against 12 for PLA in general. They only place the range; no print is held to them.
  They are for a 0.4 mm nozzle, so a finer one keeps the type's range.
  Around a limit the user saved or a head's own cap it stops at 1.4 times. A saved limit that was
  the last patch of the kept run starts the range instead, up to 1.5 times it (`range_above()`). An unlimited
  material gets a range around 8 mm³/s. `flows_over()` spaces the eight patches by one factor.
- **The V0 that set the reach**: OrcaSlicer says 12 mm³/s for ASA; its patches were clean at 21
  and had gaps at 22. A range to five times the limit spent half the plate on flows no such hotend
  reaches.
- **Finer steps**: the same print between the picked patch and the next one up. **Print again**
  after picking the highest patch starts a range at that patch.
- **Lowest flow first.** A skipping extruder spoils nothing before it, and the user can stop there.
  Lines are as tall as the nozzle and 2.25 times as wide, which keeps the speed moderate at a high
  flow.
- **Each patch's number prints right before it**, at a safe flow, on the bare plate at the patch's
  front edge (`label_strokes()`): strokes of one color on the patch cannot be seen. Each digit hangs
  on the patch by a short leg, twice as wide as its strokes on a 0.4 mm nozzle, so both peel off as one
  piece. Digits left open in a solid tag do not work: ASA strings the openings shut.
  A two-second rest follows, so every
  patch starts from the same melt and a canceled print keeps its numbers. The pick screen shows the
  patches where they lie on the bed, lowest at the back left.
- **A patch's first lines, on the left, do not count.** They come from what melted during the rest,
  so they look full at any flow; the lines after them show what the hotend keeps up with.
- **Too much flow looks one of two ways**, and the pick screen shows both beside a good patch
  (`flow_test_samples`). An extruder that skips leaves pieces missing (the V0). One that keeps
  gripping lays thinner lines with dark slits between them that pull apart when peeled: a K2 Plus
  with a 0.6 nozzle held together at 33 mm³/s of PLA, came apart at 36, and looked clean from
  straight above even at 45.
- **Pressure advance is left alone.** A print cut short would leave a changed value behind.
  Acceleration is changed, and `ToolpathAccelLimit` puts it back after a cancel too.
- **No more than the printer can show**: the range stops at the flow its `max_velocity`, its
  acceleration and the shortest patch reach (`flow_ceiling()`), so a label never promises more than was printed.
- **A picked lane is changed to after the start macro**, and the file ends with the per-tool usage a
  filament box reads (`toolpath::tool_usage()`).
- **The run counts once its first patch is down**: `first_patch_seconds()` have passed since the
  first extrusion and the file has reached the second patch's label. The time alone also runs through
  a start macro's purge and a filament change. A print that ended before
  that leaves nothing to pick: the run before it went when its job started.
- **Which print is offered, a changed factor, a restart or a lost connection**: `WALL_SPEED_TEST.md`
  § "The pick".
- **What was printed is stored** in the printer's Moonraker database (`helix-screen` /
  `max_flow_test`), so the pick can wait, or happen after a restart of the app.
- A head's own cap still wins over a higher saved limit; saving then says so.

## Limitations

- The limit does not depend on temperature.
- The catalog product is the material chip's branded filament, not the loaded lane's own
  pick.
- The time estimate ignores acceleration, so it runs short on a slow-accelerating printer.
- One cap per head, whatever nozzle is fitted; a nozzle swap keeps it.
