# Bondtech INDX Filament Backend

Bondtech INDX is a tool changer built around one **Smart Head** on the gantry and up to 64
**passive tools** parked in a dock (prestonbrown/helixscreen#1333). A passive tool is a
nozzle and a filament path, nothing else: the Smart Head carries the only extruder (the DX
drive), the only heater (an induction coil read by an IR sensor) and a load cell. Each tool
carries its own filament from its own spool, and no purge is needed between tools.

To the UI it is a tool changer: `AmsType::INDX`, `is_tool_changer()` true, one slot per
tool, a change is a swap, each tool owns its filament and spool. To Klipper it is a printer
with one `[extruder]`: `heater_pin: indx:heater`, `sensor_type: indx`.

| Piece | Where |
|---|---|
| Macro contract (what is read and sent) | `include/indx_contract.h`, `src/printer/indx_contract.cpp` |
| Backend | `include/ams_backend_indx.h`, `src/printer/ams_backend_indx.cpp` (derives `AmsBackendToolChanger`) |
| Detection | `src/printer/printer_discovery_parse.cpp#parse_objects`, `#parse_config_keys` |
| Shared heater in ToolState | `ToolTopology::heads_share_heater`, `include/tool_state.h#ToolState/names_mounted_nozzle` |
| Heat gate | `AmsBackend::nozzle_heat_blocked_reason()`, enforced in `src/temperature/temperature_controller.cpp#"void TemperatureController::set_target(HeaterType type"` |
| Mock | `HELIX_MOCK_AMS=indx`, `src/mock/moonraker_client_mock_indx.cpp` |

## The macro contract

INDX publishes no tool-changer status object. Tool state lives in `save_variables` and in
variables of Bondtech's upstream macros ([BondtechAB/INDX](https://github.com/BondtechAB/INDX)
`macros/indx.cfg`, `macros/indx-tc-macros.cfg`, `macros/indx-cal.cfg`). Those macros are the
contract. Nothing outside these two tables is read or sent.

### Read

| What | Where | Meaning |
|---|---|---|
| Tool on the head | `save_variables.variables.active_tool` | `0..N-1`, `-1` empty head. Absent until `INIT_STATE` runs: no news, not "empty" |
| Half-seated fault | `save_variables.variables.seat_suspect` | `>= 0` names a tool that may be half on the head; changes, parks and `G28 Z` refuse until `MANUAL_TOOL_REMOVE` / `MANUAL_TOOL_SEAT` clear it |
| Toolchange count | `save_variables.variables.toolchange_count` | Diagnostic |
| Latch | `gcode_macro _TOOLCHANGE_VARS.toolhead_state` | `0` locked, `2` open; diagnostic |
| Speed mode | `gcode_macro _TOOLCHANGE_VARS.mode` | `stealth`, `normal`, `sport` in any case; any other value selects nothing in the Speed dropdown |
| Tool offsets | `save_variables.variables.t<n>_offset_x\|y\|z`, `.global_z_offset` | Millimeters, written by INDX's own calibration. Read-only here (the `INDX save_variables` row of `src/printer/tool_offsets.cpp`): absence is no news, never zero |
| Tool count | `gcode_macro TOOL_POSITIONS.tool_count` | Slot count. `indx::config_tool_count()` also reads `variable_tool_count` from the macro's config (`CachedMacroInfo::variables`) so the slots exist before the first frame. An `active_tool` past the count is treated as unknown. Held at 64 (`indx::kMaxTools`), the most the Suite counts; 12 on the ESP32, whose heap holds no 64 slot widgets. More tools than fit at a usable size scroll sideways on the AMS panel (FILAMENT_PATH_CANVAS.md § "A lane row that scrolls") |
| Tools with no hotend | `gcode_macro TOOL_POSITIONS.no_heat_tools` | A pen or cutter: never heated, no filament ops |
| Docks measured | `indx_api.screen.docks_calibrated` (the INDX Suite, `api_minor` 2 and later) | `False` refuses every change and park. Unknown refuses nothing: INDX Macros' docking macros refuse on their own (`_INDX_CHECK_DOCKS`) and their `!!` line reaches the user. `TOOL_POSITIONS.docks_calibrated` is never read: on the Suite it only says whether to trust `indx.cfg`'s dock positions (prestonbrown/helixscreen#2228). `indx_api` is subscribed whether or not it is listed; Klipper answers only for objects that exist |
| Load presets | `gcode_macro LOAD_FILAMENT.filament_presets` | `TYPE=` names for Load, sent as the printer spells them |
| Per-tool spool | `gcode_macro T<n>.spool_id` | Not upstream: read where a macro set declares it, filed as the firmware's link for the lane, so a macro or another client changing it wins over the `T<n>` record. `None`, 0 and a negative id read as no spool. An edit that moves the link makes the two writes Mainsail's spool dialog makes for a tool, `SET_GCODE_VARIABLE MACRO=T<n> VARIABLE=spool_id VALUE=<id>` and `SAVE_VARIABLE VARIABLE=t<n>__spool_id VALUE=<id>` (`None` to unlink), only for a tool whose variable has been seen (`src/printer/ams_backend_indx.cpp#spool_link_gcode_locked`) |

Status keys are matched case-insensitively and subscribed under the configured case
(`PrinterDiscovery::macro_config_name`).

### Send

| Command | Used for |
|---|---|
| `T<n>` when `gcode_macro T<n>` exists, else `CHANGE_TOOL TOOL=<n>` | Change tool. `T<n>` runs a user's wrapper exactly as a slicer change does. The macro homes an unhomed printer, turns the coil off before docking and `M109`s the new tool to the outgoing target |
| `PARK_TOOL` | Park, leaving the head empty |
| `LOAD_FILAMENT TOOL=<n> TYPE=<preset>`, or `TEMP=<c>` when the material names no preset (`helix::match_material`: case, then filament family) or is unsafe on a gcode line; INDX Macros only, the Suite's lines are below | Load: picks the tool up, sets the heater's filament model, heats, feeds and primes. Leaves the tool mounted and hot; the delayed cooldown turns the heater off, after an unload too |
| The same, one line per tool, as one script | Batch Load, in the order chosen; the last tool stays mounted and hot. The rpc timeout is one operation's per tool |
| `MODE_STEALTH`, `MODE_NORMAL`, `MODE_SPORT` | Speed dropdown |
| `TC_CYCLE_ALL` | Cycle every tool: each is picked up and parked; the head ends empty |
| `MANUAL_TOOL_SEAT TOOL=<n>` | Seat a tool held on the head by hand (seat-fault recovery, and seat by hand for a first Z home) |
| `MANUAL_TOOL_REMOVE` | Open the latch so the half-seated tool can be taken off (seat-fault recovery) |
| `INDX_CALIBRATE`, `INDX_FAN_CALIBRATE` | The heater and part-fan fits. `[indx]` module commands with no `desc=`, so they cannot be probed and are offered whenever the contract is recognized |
| `SET_TOOL_FILAMENT TOOL=<n> DENSITY=<d> HEAT_CAPACITY=<hc>` | The heater-model update offered after a material edit |
| `SAVE_CONFIG` | After a calibration, through `helix::ui::SaveConfigWatch` only |

Optional macros are used only when listed: `MODE_*` (all three), `TC_CYCLE_ALL`,
`MANUAL_TOOL_SEAT` with `MANUAL_TOOL_REMOVE`, `SET_TOOL_FILAMENT` (`indx::Contract::has_*`).

A tool change is sent without a G28 in front of it, and HelixScreen never refuses one because
the printer is unhomed (`include/ams_backend_indx.h#delegates_homing_to_printer`): the stock
`CHANGE_TOOL` homes an unhomed printer itself. A custom `CHANGE_TOOL` that refuses instead,
for example one that never homes inside a tool change and raises "CHANGE_TOOL refused: XYZ is
not homed. Inspect the printer and run G28 deliberately before changing tools.", is supported
by showing its error: the `!!` line reaches the user whole, through `GcodeErrorRouter`, so
the macro's own instruction is what the user reads.

### Recognized, or not

Required in `printer.objects.list`: `save_variables`, `gcode_macro TOOL_POSITIONS`,
`gcode_macro _TOOLCHANGE_VARS`, `gcode_macro CHANGE_TOOL`, `gcode_macro PARK_TOOL`. On the
INDX Suite (`indx_api` listed) `CHANGE_TOOL` is a command its Python module registers, so the
macro is not required there. With any missing, the backend still registers but reports **INDX macros not recognized**: no slots, a
`current_error()` naming what is missing, every operation refused, nothing sent.
`LOAD_FILAMENT` is optional; without it Load is Manual.

The #1333 reporter's macros also define `INDX_LOCK`, `INDX_UNLOCK`, `INDX_FORCE_STATE`,
`VERIFY_TOOL_PRESENT` and `T<n>.spool_id`. None of them exists in the upstream repository.
Only `T<n>.spool_id` is used, where a macro set declares it (above). `T<n>.active` (for Mainsail/Fluidd's tool buttons) is recent upstream and
missing on older installs, so `active_tool` is the only source of the mounted tool.

## The INDX Suite's screen API

The full INDX Suite install (it needs Kalico) publishes `printer.indx_api`. From `api` 1,
`api_minor` 2, its `screen` key names the command for each action a screen offers and hints
whether it would run now. With it, HelixScreen sends INDX's lines instead of the macro
contract's; INDX Macros (on Klipper or Kalico) has no `indx_api`, so there the tables above
are all there is. `indx::screen_api()` is the switch, `indx::Op` names the actions read.

| Read | Meaning |
|---|---|
| `indx_api.api`, `.api_minor` | `api` changes only when something is removed or changes meaning; `api_minor` when something is added. Only `api` 1 with `api_minor` 2 or later is read as the screen API |
| `screen.actions.<name>` | `cmd` (placeholders `{tool}`, `{type}`, `{temp}`, `{mode}`), `confirmed` (the line for a screen that asked the user itself; null when INDX has none), `allowed`/`why` hints, `tools` (only the tools whose hint differs, keyed by tool number as a string), `modes` for `speed`. An action this install cannot run is left out, and that holds while Klipper runs |
| `screen.seat_suspect`, `.latch`, `.speed_mode`, `.speed_modes`, `.toolchange_count`, `.docks_calibrated` | Read in place of the macro variables they replace; within one frame the screen value wins. Null is no news |
| `screen.offsets[n].x\|y\|z`, `screen.global_z_offset` | The tool offsets save_variables carries, read first by the `INDX save_variables` row of `src/printer/tool_offsets.cpp` (`indx::screen_tool_offset`). Null is never saved, not zero: the same frame's save_variables answers, or nothing does, and the Tool Offsets rows drop the value they held. A frame stating `api` other than 1 or `api_minor` below 2 is not read |
| `save_variables.variables.t<n>_spool` | The spool `INDX_SET_SPOOL` recorded for tool n, 0 for none |
| `indx_api.tools[n]` | INDX's record of tool n: `material` (null when recorded empty) and `color` (six hex digits). Filed as the firmware's reading for the lane together with its spool, so the tool shows what INDX holds; a tool recorded empty states no material and the lane record shows. `state` is read for faults (below). Klipper sends the list whole |
| `indx_api.stop` | The last stop since Klipper started: `reason` (INDX's sentence), `source` (`indx` or the extension whose hook stopped it), `check`, `tool`, `time`. Null for none |
| `indx_api.last_pickup`, `.last_park` | The last load-cell check of a pickup (`tool`, `ok`, `reason`, forces) and of a park (`tool`, `ok`, `change_g`). Logged with a stop; a passing pickup retires a standing stop |
| `screen.printing` | A print is running or paused; its edges retire a standing stop |

Every field above is defined in the INDX Suite package itself (beta 12.1): the status header and `_status()` of its indx_api.py for `tools`, `stop`, `last_pickup` and `last_park`; § 1.2 of its extension-api-changes.md for `screen`; its saved-variables.md and the `INDX_SET_MATERIAL` macro in indx_setup.cfg for the material record.

| Op | Action | Line sent |
|---|---|---|
| Change | `change` | `cmd`, per-tool hint |
| Park | `park` | `cmd` |
| Load | `load` | Every Suite load states `TYPE` (the Suite being there once `indx_api.tools` or the screen API is read): the preset or upper-cased word of the lane's material, else INDX's record, with ` TEMP=` added for a material without a preset. INDX models the tool's heater from it, so with neither naming one nothing is sent: a UI load opens the filament picker first (`ILoadMaterial::load_needs_material()`), records the pick on the lane alone (`name_load_material()`, no `INDX_SET_MATERIAL`) and then loads; closing the picker sends nothing, and the backend refuses any other caller, a batch included. For a tool with no material in `tools`: `confirmed` (the user chose Load), else `LOAD_FILAMENT`. With a material recorded, `LOAD_FILAMENT` is refused (a load is for an empty tool), so the line is `cmd`: INDX asks "Unload first" or "Load anyway" in its own dialog and acts on the answer. `allowed` stays true for such a tool. A batch load refuses it, since each question would wait on the last. The question returns at once, so telemetry counts it as a finished load, and the load INDX runs on the answer is not tracked. Every Suite load line carries the lane's `COLOR=`: INDX records a color left out as none |
| Load and Measure | (macro) | `LOAD_FILAMENT ... MEASURE=1`, through `load_filament_measured()` and the same refusals as Load. Not refused for a recorded tool. INDX records the measured heat capacity for the tool, and the line's `TYPE` as its material. Not in the screen API, so `indx::measured_load()` offers it when the template of `_INDX_FIL_LOAD` (the Suite's inner load) reads `MEASURE`. Not offered on INDX Macros, whose measurement applies to the printer and is dropped at the next pickup |
| Unload | `unload` | `confirmed` (the user chose Unload), as the tracked operation: INDX's `cmd` only asks and returns, so the screen would go idle before INDX moves. With the action, Unload is Automatic and `unload_is_manual()` false; an external-spool slot is not INDX's |
| Seat by hand (device flow, seat fault button) | `seat_by_hand` | `confirmed`, else `cmd` (INDX has none: what it asks depends on the latch) |
| Remove tool (seat fault button) | `release_by_hand` | `confirmed`: the button asked |
| Cycle every tool | `test_all_tools` | `confirmed`: the guided flow asked |
| Heater and fan calibration | `heater_cal`, `fan_cal` | `cmd`, from a plain button with no guided flow of ours: INDX's step may fetch a tool or drive to the purge lane, and its own dialogs say so, run it and offer the save. Only the hint gates them |
| Speed | `speed` | `cmd` with the mode as INDX names it; the dropdown lists `speed_modes` (race too), and race brings INDX's own question |
| Nozzle target above 0 | `heat` | `confirmed` where INDX publishes it, else `cmd` (the user already chose the target; whether INDX's `cmd` asks a question of its own is pending Bondtech's confirmation), with `{temp}` rounded to whole degrees (and `{tool}` the mounted tool, should INDX add it), through `INozzleHeatCommand` (`include/ams_nozzle_heat_command.h`), which `TemperatureController::set_target()` asks before `SET_HEATER_TEMPERATURE`. A target that rounds to 0, a line that names no `{temp}`, the bed and any other heater stay `SET_HEATER_TEMPERATURE`, which nothing refuses. A template that cannot be filled sends nothing. Every route first passes the heater's limits (`moonraker_internal::reject_unsafe_temperature`, the gate `set_temperature` uses), and INDX's `!!` refusal reaches the caller's error callback |
| Heat gate | `heat` | Its refusal first (for the mounted tool where `tools` names it), then the macro contract's rule (no tool on the head, a no-hotend tool): the hint is silent while INDX does not know the mounted tool |
| Setup, support bundle, status | `setup`, `support_bundle`, `status` | `cmd`, from a plain button (Run INDX setup, Save a support bundle, Report INDX status): INDX's own dialogs ask and run the rest. The hint gates them; setup and the support bundle are also refused while a print holds the printer, the status report never is |
| Spool edit | (macro) | `INDX_SET_SPOOL TOOL=<n> ID=<id>` where the macro exists, for any tool, since INDX holds the record |
| Material or color edit | (macro) | `INDX_SET_MATERIAL TOOL=<n> TYPE=<t> [COLOR=rrggbb] [TEMP=<c>]` where the macro exists, in one script with the spool link, so a refusal of either line undoes the whole edit. `TYPE` is the preset the material names (`helix::match_material`), which sets the load temperature itself; any other material goes upper-cased with the spool's print temperature, and one that is not a single word safe on a G-code line is left out: the rest of the edit saves and the result is the partial `material_not_sendable` (one-word advice). `MODEL=1` is never sent: INDX keeps a measured heater model, and the edit follow-up below still offers `SET_TOOL_FILAMENT`. An edit that clears the material sends nothing: `TYPE=NONE` changes how INDX closes the latch on that tool, which stays `INDX_UNLOAD`'s and the user's at the printer |

The hints replace the macro contract's own motion rules (half-seated tool, docks), and a
refused hint refuses with INDX's sentence. A hint can be wrong: the command checks for itself
and its `!!` refusal reaches the user. A template with a placeholder this module does not
know, a value that is not safe on a G-code line, or an unclosed brace sends nothing.

## Detection

Either signal registers `AmsType::INDX`:

- `indx` in `printer.objects.list` (the mainline `indx_klipper` module has a `get_status`);
- an `indx` section in `configfile.config` (Kalico's module may not list as an object).
  `parse_config_keys()` runs after `parse_objects()` registered the filament systems, so it
  registers them again when it is the one that finds INDX.

The INDX arm sits after Snapmaker and before the generic tool-changer arm; a real MMU still
wins. Macros alone never detect INDX.

## One heater, several nozzles

Every tool prints through the one `extruder`, so the backend answers
`heads_share_heater()` true and `build_ams_topology()` carries it into `ToolState`:

- `physical_heads()` is one head per tool (the tool switcher and printer chips see six), while
  `heated_heads()` is one entry, standing for the mounted tool. `extruder_count()` is 1.
  `head_reads_heater()` is the one rule both use: only the mounted nozzle shows the heater's
  temperature, so the tool picker's docked cells show material only.
- `names_mounted_nozzle()` is true, so the label is the tool changer one: "Nozzle 3" while T2
  is mounted (or the tool's own name), plain "Nozzle" with the head empty. It drives
  `nozzle_label()`, the nozzle icon badge, the print status tool label and the nozzle temps
  widget's row name. The print status nozzle picker stays on `has_multiple_extruders()`:
  one heater, nothing to pin. The temp graph series stays "Nozzle": it is the heater's
  history across every change.
- `nozzle_heat_blocked_reason()` is "No tool on the head" or "Tool 4 (T3) has no hotend".
  On INDX Macros, and on a Suite without the `heat` action, HelixScreen heats with
  `SET_HEATER_TEMPERATURE`, which bypasses INDX's own `M104` guard; on the Suite it sends
  INDX's `heat` line, whose rules refuse for themselves. Either way
  `TemperatureController::set_target()` refuses a nozzle target above 0 while it is set
  and toasts the reason. `ams_nozzle_heat_blocked` dims the nozzle presets and Custom button
  (`styles.heat_blocked`), on the temperature overlay and the filament panel; a tap still
  reaches the controller, which says why. PA tuning and extruder PID/MPC calibration, which
  heat by name too, refuse to start with the same reason.
- `slot_for_extruder()` answers nothing, so filament usage is charged to the mounted slot.
- A change of mounted tool clears the swap preheat latch: the next nozzle is a different melt
  zone, so the previous tool's temperature has nothing to purge.

## Filament operations

| Op | Support |
|---|---|
| Load | Automatic through `LOAD_FILAMENT` (the backend auto-heats, the UI never preheats). Manual without the macro; Unavailable on a `no_heat_tools` tool |
| Unload | Manual: "Pick up the tool, heat it, and pull the filament out". INDX Macros has no unload macro; the Suite's `unload` action makes it Automatic (above) |
| Change, park | `T<n>` / `CHANGE_TOOL`, `PARK_TOOL`; refused on an unrecognized contract, a half-seated tool, uncalibrated docks, or a paused print (resuming would print with another nozzle). Loading the mounted tool while paused is allowed; loading a docked one is a swap and is refused |

Batch Load sends one `LOAD_FILAMENT` per tool when the macro exists
(`max_heads_per_filament_op()` is the tool count). Every tool passes the single Load's checks
first (`AmsBackendIndx::load_refusal_locked`): one refusal, a no-hotend tool or a docked tool
under a paused print, refuses the whole batch, naming the reason, and nothing is sent. Unload
is never a batch.

No operation homes from here: the macros do. After a load or unload that worked, the delayed
cooldown turns the heater off; after a failure nothing is sent. Cancel is never offered.

### Faults

| Fault | Source | Shown as |
|---|---|---|
| Half-seated tool | `seat_suspect` (screen or save_variables) | The ERROR action, "Tool may be half seated", with the buttons below |
| A tool INDX marks `attention` without a seat suspect | `indx_api.tools[n].state`: on the head when a restart cut its change off | The ERROR action, "Check the tool on the head", in INDX's words (the `change` action's `why`, "A tool change was cut off: check the head first.") or ours naming the tool, with the same buttons for that tool |
| A stop | `indx_api.stop`, a new record (by its `time`) | `current_error()` "INDX stopped" with INDX's `reason` (an extension's name first), `raw_detail` the reason. No ERROR action of its own: INDX's `!!` line is already a toast, and the standing-fault dialog presents the stop while the print is paused. It stands until the tool on the head changes, a pickup passes its check, or a print starts or ends; a stop already recorded on connect stands only while the print is paused, judged when the fault is read, and retires on the first later frame read unpaused. The standing-fault dialog also re-checks when backend data lands, so a stop read after the pause still shows |

`frozen` is not a fault: INDX's beta notes call frozen pickups normal (beta-known-issues.md § "Frozen Pickups Are Normal" in the package), and INDX unfreezes the tool itself before it probes.

A half-seated tool shows as an error with the macro's own instructions. With the `MANUAL_*`
macros it carries two recovery buttons, each behind a confirm
(`RecoveryAction::confirm_message`, see FILAMENT_MANAGEMENT.md): **Tool is seated** sends
`MANUAL_TOOL_SEAT TOOL=<n>` ("Hold Tool 3 (T2) fully on the head..."), **Remove tool** sends
`MANUAL_TOOL_REMOVE` ("The latch opens and Tool 3 (T2) can drop. Hold it..."). Without them the
dialog has OK alone.

## Device actions

Five sections on the device operations overlay, each listed only when it holds an action, and
nothing at all on an unrecognized contract:

| Section | Actions | Gates |
|---|---|---|
| Speed | Tool change speed dropdown (`MODE_*`) | Any time, printing included. An unknown `mode` selects nothing and sends nothing |
| Setup | Run INDX setup (the Suite's `setup`) | INDX's hint; refused printing or paused |
| Calibration | Calibrate heater, Calibrate part fan (guided flows), Seat a tool by hand | Calibrations move the machine (refused printing or paused) and need a mounted tool with a hotend; the heater fit also a nozzle target of 0 ("Turn the nozzle heater off first"). Seat by hand is never grayed by a seat fault, uncalibrated docks or an empty head: it is how those get unstuck |
| Maintenance | Cycle every tool (guided flow); on the Suite, Save a support bundle and Report INDX status | The cycle is refused printing or paused, and grayed by a seat fault or uncalibrated docks; the support bundle is refused while a print holds the printer; both it and the status report are grayed by INDX's hint |
| Tool Offsets | One read-only row per tool ("X 0.120  Y -0.045  Z 0.030 mm", an unknown axis `-`), and the global Z offset | None |

The flows live in `src/ui/filament/ui_indx_device_flows.cpp`: each asks first, then runs through
`run_device_action()` and keeps one status line under the section's buttons
(`ui_xml/components/indx_flow_status.xml`) from "Calibrating..." to the result. A calibration
that succeeds offers **Save & Restart** / **Later**; one that times out says the printer may
still be calibrating and offers no save. A dropped connection reads the same way and clears the
backend's busy state, though Klipper may still be calibrating.

The Tool Offsets entry (Controls calibration tile, Advanced row, printer manager chip) opens
the seat-by-hand flow on an INDX with `MANUAL_TOOL_SEAT`
(`src/printer/tool_offset_calibration.cpp#resolve_procedure`): pick the tool you are holding, confirm,
`MANUAL_TOOL_SEAT`. The Advanced row's description comes from `entry_description()`.

After a material edit on the mounted tool, or with the head empty, a material that names a
different preset offers **Update heater model?**, which sends `SET_TOOL_FILAMENT`. Never while
printing, never for a no-hotend tool, never for a docked tool while another is mounted:
`SET_TOOL_FILAMENT` loads the values into the live heater model, which belongs to the mounted
tool.

## Spoolman

`manages_active_spool()` is true when a `T<n>` or `CHANGE_TOOL` template calls
`SET_ACTIVE_SPOOL` or `spoolman_set_active_spool` (`CachedMacroInfo::sets_active_spool`).
Stock Bondtech macros do not, so HelixScreen posts the mounted tool's spool on each mount;
a macro set that does keeps it.

The one extruder never changes, so `feed_slot_signals()` names
`save_variables.variables.active_tool` (value `N` is slot `N`) as the field that says which
tool feeds. The HelixPrint plugin follows it to switch the active spool at every tool change,
including ones made while no screen is connected (`HELIXPRINT_PLUGIN.md`, filament
accounting).

## Mock

`HELIX_MOCK_AMS=indx` is mock hardware with the real backend (it implies `--real-ams`). The
mock publishes the objects and macro state above, only when they change; a change publishes
its park and its pickup before the gcode acks, as the real macro does; heat is refused with no
tool on the head or on a no-hotend tool, so a missing gate shows as a target that never moves.
In Suite mode it also publishes `indx_api.tools` (four seeded records; the pen and later tools empty), `stop`, and answers `INDX_SET_MATERIAL`. It lists the phase-3 macros, publishes `mode` and per-tool offsets, and answers
`INDX_CALIBRATE`, `INDX_FAN_CALIBRATE` and `TC_CYCLE_ALL` a sim-speed-scaled minute later, so
the status line is visible at `--sim-speed 6`. Knobs in
`docs/devel/MOCK_ENVIRONMENT_VARIABLES.md`.

## Not yet hardware-verified

No INDX is in the test fleet; verification goes through the #1333 reporter. Open:

- Whether Kalico's `[indx]` lists as an object. Detection handles both.
- How the head engages a docked tool's filament, and whether a retract can unload one. Unload
  stays Manual until the reporter confirms; a built-in mount, heat and retract waits on that.
- What the induction heater does with no tool on the head. It is treated as unsafe because
  upstream refuses it.
- Where the reporter's `INDX_FORCE_STATE`, `VERIFY_TOOL_PRESENT` and `spool_id` macros come
  from, and whether `spool_id` survives a restart there. An edit writes both the variable and its
  `save_variables` copy, as Mainsail does.
- Whether a user's own `T<n>` without `variable_active` behaves differently from upstream's.
  Nothing here reads `active`.

Part of the filament system: see [FILAMENT_MANAGEMENT.md](FILAMENT_MANAGEMENT.md) and the
base this backend extends, [FILAMENT_BACKEND_TOOLCHANGER.md](FILAMENT_BACKEND_TOOLCHANGER.md).
