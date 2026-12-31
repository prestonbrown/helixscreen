# Z Offset and Bed Mesh by Material

**One Z offset, and optionally one stored bed mesh, per material, applied by the
print-start macro and saved per material from the screen** (prestonbrown/helixscreen#2142).

Module: `include/material_z_offset.h` + `src/printer/material_z_offset.cpp` (the provider
table and every pure rule), `include/material_z_offset_state.h` +
`src/printer/material_z_offset_state.cpp` (the live table, the setting, the writes).
Tests: `tests/unit/test_material_z_offset.cpp`, `test_material_z_offset_config_edit.cpp`,
`test_material_z_offset_state.cpp` (tag `[material_zoffset]`).

---

## The signal

A heated bed expands with temperature, so a first layer tuned at PLA's 60°C is wrong at
PETG's 80°C or ABS's 110°C. People already keep one offset per material in their start
macro: Jacobean's K2 Plus Kalico ships a `[gcode_macro _START_PRINT_VARS]` with
`variable_offset_<MAT>` lines, and AD5M and Voron owners write the same by hand. The key
is the material name the slicer passes, not the bed temperature; the Settings rows show
each material's usual bed temperature only to explain its value.

**The value is the gcode offset for that material.** The start macro applies it with an
absolute `SET_GCODE_OFFSET Z=` on top of the probe's own `z_offset`. Nothing here folds it
into the probe: no `Z_OFFSET_APPLY_PROBE`, no `SAVE_CONFIG`
(`tests/unit/test_material_z_offset.cpp` pins it for every row). Folding it would double
it at the next print, the hazard [Z_OFFSET_PERSISTENCE.md](Z_OFFSET_PERSISTENCE.md)
records as #1401.

---

## Rows

One provider row per storage scheme, in the `z_offset_persistence` shape
(`.claude/rules/vendor-abstraction.md`). Row order is match priority.

| Row | Detected by | Reads | Writes | Mesh |
|-----|-------------|-------|--------|------|
| `_START_PRINT_VARS` (K2 Kalico, hand-made copies) | `gcode_macro _START_PRINT_VARS` | `offset_<mat>` from the macro's status; `offset_default` is DEFAULT, `offset_probe` is not a material | `SET_GCODE_VARIABLE MACRO=_START_PRINT_VARS VARIABLE=offset_<mat>` for now, plus one line in the file that defines the section | no |
| HelixScreen's macro | `gcode_macro HELIX_MATERIAL_OFFSET` | `helix_zoffset_<key>` from `save_variables`, `bed_mesh.profiles` named `helix_<key>`, `_HELIX_MATERIAL.applied` / `apply_count` | `SAVE_VARIABLE VARIABLE=helix_zoffset_<key>`, which persists at once | yes |

No row matches on a printer a `z_offset_persistence` provider matches (ZMOD, Forge-X,
QIDI, Helper-Script): that firmware already owns the gcode offset and re-applies its own.

**`_START_PRINT_VARS` first.** A printer whose own start macro keeps the table applies it
on every print; HelixScreen's macro is in the helper pack on every printer that installs
it, so it comes second.

**Keys.** Klipper lower-cases option names, so `variable_offset_PETG` reads back as
`offset_petg`. The vendor macro looks up `"offset_" + MATERIAL|lower` verbatim, so its key
is the lower-cased name (letters, digits, `_ + . -`). HelixScreen's macro maps `-`, ` `,
`+` and `.` to `_` (Jinja has no regex), so its key is `[a-z0-9_]`; `helix_key()` and the
macro's chain of `replace` filters are the same rule. A material neither can store is
refused, not mangled.

**A material the vendor macro does not declare yet.** `SET_GCODE_VARIABLE` refuses an
undeclared variable, so a new material is a file edit only and applies after the next
Klipper restart; the save message says so. HelixScreen never restarts Klipper for it.

---

## The config edit

`edit_config_text()` is the only thing that writes a user's config file, so it is pure and
tested hard: replace the value of exactly one `variable_offset_<MAT>:` line inside exactly
one `[gcode_macro _START_PRINT_VARS]`, keeping the key's spelling, the separator, the
spacing and any inline comment, or insert a new line after the section's last `variable_`
option (after any continuation lines of that option). Every other byte is kept, CRLF and a
missing final newline included. It refuses when the section is not there exactly once,
when the material's line appears twice, or when its value continues onto the next line.

**Which file.** `locate_config_file()` walks `printer.cfg` and everything it includes, so a
backup copy nothing loads (`printer-20261118_101500.cfg`) never counts as a second definition.
Include patterns follow Klipper's glob (`*`, `?` and `[...]` classes, `[!...]` negated)
against the config root's file list; absolute includes are outside the config root and are
not followed. Exactly one holder is required. The search refuses rather than guess when it
cannot be complete: a loaded file over 1 MB (`printer.cfg` and literal includes included,
judged by the listing's size or by what was read), or the 64-file cap reached with files
still unread. The path is cached for the session.

**A printer switch.** `reset_printer_scope()` runs from `on_discovery()` and from
`PrinterSession::teardown_printer_scope()`: it invalidates the state's lifetime guard, so
every pending callback for the old printer is skipped, drops queued saves, clears the
in-flight flag, the cached file path and the table. The shared HTTP executors are not
stopped on a switch (`HttpExecutor::stop_all()` runs only at app shutdown), so an old
printer's answer can still arrive afterwards; the expired guard is what makes it run nothing.
No step keeps the api it started with: each resolves `get_moonraker_api()` when it runs and
stops if there is none, because the switch destroys the old one.

**Writing.** Saves run one at a time, whichever surface asked (`save_offset()` queues them),
so a print Save and a Settings edit of the same file cannot upload each other's line away.
Each write reads the file, edits it, and reads it again just before uploading: Moonraker has
no conditional upload, so a file another writer changed in between is edited again from the
new content, once, and the save refuses with "kept changing while saving" if it changes a
second time.

---

## The printer-side switch

HelixScreen's macro applies nothing unless `helix_material_offset_enabled` is 1 in
`[save_variables]`. `MaterialZOffsetState::set_enabled()` writes it with the setting
(`enable_gcode()`), and `reconcile()` (when Settings opens) writes the setting's value wherever the printer disagrees,
either way, so a send that never landed is corrected. The row is `active()` only once the switch reads on, so a value is
never saved per material while the macro ignores the table. The vendor row has no switch:
its start macro applies the table on every print.

**Where the start macro applies offsets on its own** (`start_macro_applies()`: always for the
vendor row, while the switch is on for HelixScreen's) **and the setting is off, a Save folds
only the user's adjustment.** The live gcode offset is what the macro applied at print start
plus whatever the user stepped, and the macro re-applies its own absolute offset on top of
the probe at the next print. Folding the whole live offset would count the material's offset
twice (#1401). The adjustment is the pending delta, the Z steps made in HelixScreen since the
last save or print start, the same rule as a toolchanger that re-applies each head's offset
(`folds_adjustment_only()`). The Save is the machine-wide save (restart confirm, `SAVE_CONFIG`,
refused during a print) with the live offset first set to the adjustment:

```
SET_GCODE_OFFSET Z=<pending delta>
Z_OFFSET_APPLY_PROBE
```

`Z_OFFSET_APPLY_PROBE` folds the current gcode Z offset into the probe's `z_offset`, so every
material then shifts by the adjustment. Which material the macro applied is never needed, so a
material the slicer did not pass, or one no variable can name, saves the same way. An apply that
fails puts the live offset back, and a successful one spends the delta, so neither a retry nor
a failed `SAVE_CONFIG` folds anything twice. Steps made elsewhere (a console's
`SET_GCODE_OFFSET Z_ADJUST`) are not in the delta and offer no Save. The setting and the
printer's switch are never touched by a Save, so a printer switch that disagrees with the
setting saves in one tap too.

With the setting on, nothing changes: the Save is the print's material entry, and the fold
is never the answer. `save_dirty_offsets()` decides the fold itself (`folds_global()` is the
same rule for callers that ask first), so no caller (header and Controls save, tool-offset
calibration panel, a later one) can fold a material's own offset into the probe. It also
refuses anything ending in `SAVE_CONFIG` while a job holds the machine.

## Which material a Save writes

`MaterialZOffsetState::save_target()`:

- **Feature off, or no row ready:** nullopt. The machine-wide save is what it was, except that
  where the start macro applies offsets anyway only the adjustment is folded (above).
- **HelixScreen's macro:** what the macro last applied (`_HELIX_MATERIAL.applied`), once it
  has run since Klipper started (`apply_count > 0`). Before then the material is unknown
  and **no save is offered** (`save_withheld()`): with the feature on, the machine-wide
  save is never the fallback, because the start macro would re-apply on top of the fold.
- **`_START_PRINT_VARS`:** the `MATERIAL=` on the current or last print's own start call, read
  from the head of the file (`ActivePrintMediaManager::note_start_material()`,
  `gcode::print_start_param()`). The metadata's filament list names every filament of the project,
  printed or not, so its first entry is only the fallback: for a file with no `START_PRINT` or
  `PRINT_START` call, and a `.3mf` archive. Until the read answers, no save is offered. The
  read is a window around Moonraker's `gcode_start_byte`, past any thumbnails; when the metadata
  fails or has no start byte it is the first 200 KB. A read that fails twice, or a first 200 KB
  that ends before a start call, leaves the material unknown (`material_unreadable()`): Save stays offered for
  the user's own Z steps, writes nothing, never folds into the probe, and says which value to
  enter by hand in the Settings overlay.
- **An empty material** (the slicer passed none) is DEFAULT, for applying and for saving.

`current_save_availability()` asks the same target: with the feature on, the offset is
dirty when the live offset differs from what the macro applies for that material, not when
it is non-zero.

**Tool offsets stay out of it.** The per-material Save writes only the material's entry. A
dirty tool offset keeps its own Save (the tool-offset panel), because saving one may end in
`SAVE_CONFIG`, which the per-material Save never sends.

**During a print.** `helix::zoffset::save_route()` is the one decision: nothing to save,
per-material, machine-wide, or refused (machine-wide while `machine_motion_blocked`). The
machine-wide save restarts Klipper, so a job holding the machine refuses it, in
`save_dirty_offsets_shared()` as well as at the button; a per-material save moves nothing and
restarts nothing, so it goes through. Every Save button (header, Controls, both home-widget
sizes) is one button guarded by `z_offset_save_motion_blocked`, published beside
`z_offset_save_available` and 1 only while the route would be refused. The toolhead census
counts that binding as a guard (`DERIVED` in `scripts/check_toolhead_census.py`),
so the buttons stay classified exactly as they were with `moves_machine="true"`.

Why not `moves_machine`: that attribute binds the button to `machine_motion_blocked`
unconditionally, so it would gray a per-material Save during the very print it exists for.
Two buttons (one guarded, one not) would fork the UI and leave an unguarded path. The derived
subject keeps one button whose guard is exactly the route's answer, and the census allowlist
(`DERIVED`, which names the exact buttons) keeps that form from becoming a
general escape hatch.

**Primary material for a print the screen starts:** the tool that prints the most by
weight (`primary_material_for_file()`, reusing `print_cost::file_tool_grams()` and the
footer's per-tool grams), else the first filament. HelixScreen's macro takes it through
`_HELIX_MATERIAL.next`, set just before the start and cleared by the macro (or by the
screen when the start does not go ahead). The hint names its file in
`_HELIX_MATERIAL.next_file`, and the macro uses it only when that matches
`print_stats.filename`, so a hint a canceled start left behind never reaches another job.
Every screen start sends it, the clearing form when the feature is off, there is no material,
or the file name cannot travel in a G-code parameter (`' " \ # ;` or a control character).
The vendor macro has no such input, so on that row a multi-material file uses the slicer's
first filament.

---

## Meshes

HelixScreen's macro loads `helix_<key>` when that profile exists, before the user's own
mesh step, so an adaptive `BED_MESH_CALIBRATE` later in PRINT_START replaces it, which is
the right order. After a calibration on a heated bed, the Bed Mesh panel offers "Save as
<material> mesh?" for the material whose usual bed temperature is closest to the bed's
target (`mesh_offer()`); a cold-bed mesh is offered to none. Klipper keeps profiles in
`printer.cfg`, so this one ends in the panel's usual SAVE_CONFIG prompt.

---

## Setup

The helper pack (`assets/config/helix_macros.cfg`) defines `HELIX_MATERIAL_OFFSET`,
`_HELIX_MATERIAL` and `_HELIX_MATERIAL_PA`, which applies pressure advance per material
([PRESSURE_ADVANCE_TUNING.md](PRESSURE_ADVANCE_TUNING.md#per-material)). `MacroManager` adds a `[save_variables]` section
(`helix_variables.cfg` beside `printer.cfg`, path from `printer.info`) to the staged file
on a printer that has none, and an update keeps a section the installed file carries. A
printer with its own `[save_variables]` keeps it. User steps:
[PRINT_START_INTEGRATION.md](PRINT_START_INTEGRATION.md#z-offset-and-bed-mesh-by-material).

**The start macro line.** Step 2 is decided from the printer's config files, not from the
analyzer: `material_zoffset::start_macro::plan()` (`src/printer/material_z_offset_start_macro.cpp`)
reads macros through `macro_edit` (`include/macro_edit.h`, shared with `skew_save`) and returns
one of four kinds. `Calls`: the macro already reaches `HELIX_MATERIAL_OFFSET`, directly or
through a macro it calls (the page then drops step 2, and adding twice is impossible). `Add`:
the line can be written. `Managed`: `macro_edit::managed_by_firmware()` says the macro's file is
kept by the firmware, from the config alone (a `*-readonly` folder, or a leading `#` or `;` comment
saying edits are lost or the file is read-only; never printer.cfg); the app never edits it and
steps 2 and 3 merge into one slicer line placed after the `PRINT_START` line. That line runs after
the firmware's own start, so a stored material mesh replaces the printer's fresh mesh, and an
offset outlives its print until the next one sets one (older files need slicing again, or a
`SET_GCODE_OFFSET Z=0` ahead of `PRINT_START`). `ByHand`: no macro, a definition outside the config folder, a read-only
file (or a firmware that refuses config writes), staged `SAVE_CONFIG` values, a start macro that
sets a Z offset of its own (`OwnZOffset`: any `Z=` that is not a literal zero, `Z_ADJUST=`, or a
command that stores its result as the offset (`CALIBRATE_Z`, `AUTO_OFFSET_Z`, names with `TAP`,
`TOUCH`, `Z_OFFSET_APPLY`), in the macro or a macro it calls, checked before `Managed` too), or no certain place.

The place is at the top level of the start macro (never inside a Jinja block), after the last
unit that homes, levels or probes (`G28`, `QUAD_GANTRY_LEVEL`, `Z_TILT_ADJUST`, `PROBE`), a
`BED_MESH_CLEAR` or a stored-mesh load, and ahead of a mesh the macro measures, so a fresh
mesh still replaces the material's stored one while a stored load is replaced by it. It gives
up (`NoSafePlace`) when a unit both measures a mesh and levels or loads one, when anything levels
or loads a mesh after the measured one, when the macro sets the Z offset after the spot, when
it prints before the spot, when no homing is found, when it only wraps another macro, and when
its Jinja is unbalanced. After the spot only commands known not to touch homing, probing or the
Z offset may run: a name containing HOME, HOMING, G28, TOUCH, PROBE, TAP, TILT, LEVEL, CALIBRATE, BEACON,
CARTOGRAPHER or Z_OFFSET (bar the `BED_MESH` commands), a tool change whose `T<n>` macro sets a Z
offset, a macro Klipper loaded but no read file defines, and a `RESTORE_GCODE_STATE` of a state
saved before the spot all refuse. The macro edited is the last definition Klipper reads. The edit runs
through `settings_apply::SettingApplier` (backup, RESTART through the expected-restart
announcement, READY check, restore), preceded by `macro_edit_ui.h`'s `when_restart_is_safe()`;
the panel is `ui_settings_zoffset_start_macro.cpp`. The K-Touch firmware compiles none of this
and keeps step 2 as text.

Web Setup serves the same switch, rows and setup steps to a browser through
`src/application/web_setup_zoffset.cpp` ([WEB_SETUP.md](WEB_SETUP.md)).

The Settings overlay (`ui_settings_material_z_offset.cpp`) shows the setup when no row
matches (`material_zoffset_status` 0), an update prompt when the macro is there without
`[save_variables]` (1), and the toggle and rows when ready (2). The setting is per printer,
`material_z_offset/enabled` under the printer's config node.

---

## Limitations

Each one is a decision or a gap a reader will otherwise rediscover:

- **The last absolute `SET_GCODE_OFFSET Z=` wins.** Nothing stops a later macro (a toolchanger
  pickup, a probe touch routine such as `CARTOGRAPHER_TOUCH_HOME`) from replacing the material's
  offset. HelixScreen cannot see the start sequence's order; the user doc says to call
  `HELIX_MATERIAL_OFFSET` last.
- **The vendor row takes the slicer's material only.** `_START_PRINT_VARS` has no input for
  the screen's most-by-weight pick, so on a multi-material file a screen start applies and
  saves the material the slicer passed. Passing it would mean rewriting the file's `START_PRINT` line.
- **HelixScreen's row needs the macro to have run since Klipper started.** Before
  `apply_count` moves, the material is unknown and the save is withheld; a `PRINT_START` that
  never calls the macro never offers a save while the feature is on.
- **A file the walk cannot find reads but does not persist.** Absolute includes, a section
  in two loaded files, or a walk the 64-file cap stops with files unread: the live `SET_GCODE_VARIABLE` lands, the edit
  is refused, and the user sees "Applied for this session only". No backup is written before
  an edit, deliberately, so a save per print does not litter the config directory.
- **A new vendor-row material is file-only** until the next Klipper restart (`live_now`).
- **Settings lists DEFAULT, the seven common materials** (`MaterialZOffsetOverlay::kMaterials`)
  **and every other key the table holds** (`zoffset_row_materials()`), each a
  `setting_value_row` created in C++. "Add material" asks for a name, then the keypad. A
  vendor-row key written to the file but not yet read back by Klipper is kept in
  `MaterialZOffsetState::restart_pending()` so its row stays, marked as applying after the restart.
- **Key collisions.** HelixScreen's row folds `-`, ` `, `+` and `.` to `_`, so `PETG-CF` and
  `PETG CF` share an entry; any other non-alphanumeric character makes the material
  unstorable, and that print uses DEFAULT.
- **A per-material mesh needs `SAVE_CONFIG`.** Klipper keeps profiles in `printer.cfg`; only
  the offsets avoid a restart. The offer appears only for a heated-bed calibration, and only
  for the seven listed materials.
- **Job Queue starts** (`QueuedJobStarter`) do not send the most-by-weight hint; only the file
  view's Print does (`PrintStartController::execute_print_start`).
- **A rewritten copy loses the hint.** `modify_and_print` starts a copy under another name, so
  `next_file` does not match `print_stats.filename` and the slicer's material applies.
- **A material name a G-code value cannot hold.** `HELIX_MATERIAL_OFFSET` drops `" ' \ # ; *`
  from the slicer's material before using it (free-text filament types in PrusaSlicer can
  carry them) and says so on the console, so a name never aborts PRINT_START; `PLA "Silk"`
  becomes `PLA SILK`.
- **No row on firmware that owns the offset.** ZMOD, Forge-X, QIDI and Helper-Script re-apply their
  own stored value at print start, so a second per-material value would be overwritten or
  doubled. `match()` checks only for those providers: a toolchanger that sets each head's
  offset at pickup can still match a row, and its pickup is then a later absolute
  `SET_GCODE_OFFSET` as above.

## Adding a row

One entry in `providers()` in `src/printer/material_z_offset.cpp`: detect macro, status
objects, `ready`, the key rule, the merge, the write, whether the macro reports each
application, and optionally the config section, a hint macro, a mesh prefix, an enable
save variable and a pressure advance macro. Nothing else names a storage scheme.

## Mock

`HELIX_MOCK_MATERIAL_ZOFFSET=start_print_vars|helix_macro`
([MOCK_ENVIRONMENT_VARIABLES.md](MOCK_ENVIRONMENT_VARIABLES.md)) runs each row end to end.
