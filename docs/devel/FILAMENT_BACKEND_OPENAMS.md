# OpenAMS Filament Backend

`AmsBackendOpenAms` drives [klipper_openams](https://github.com/OpenAMSOrg/klipper_openams)
through the versioned status contract its `oams_manager` publishes
([UI_API.md](https://github.com/OpenAMSOrg/klipper_openams/blob/master/docs/UI_API.md)). It reads no AFC object and sends no AFC command. AFC's own OpenAMS
support is a separate, fully supported path: `AFC_OpenAMS` units belong to the AFC backend
([FILAMENT_BACKEND_AFC.md](FILAMENT_BACKEND_AFC.md)), which does not use `oams_manager`.

The contract's constants and its "supported" test live in one place,
`include/openams_api.h`, shared by discovery and the backend, so the printer is claimed
exactly when the backend can read it.

The backend sits on `AmsEngineBackend` (`include/ams_engine_backend.h`): it plans commands and
reads status, and the engine sends, shows, ends and takes back.

## Discovery and precedence

`printer.objects.list` carries names, not status, and a manager that predates the API still
registers `oams_manager` (it publishes only `current_group`). So the name decides nothing
on its own:

1. `PrinterDiscovery::parse_objects()` records that `oams_manager` exists and claims
   nothing.
2. `claim_status_query()` then names `oams_manager.api_version` and `schema`, but only
   when no other filament system claimed the printer. **Any other MMU wins**, AFC
   included, whatever the object-list order, so a leftover `[oams_manager]` section
   never takes over a working AFC setup. A settled claim is an MMU claim like AFC's, so
   it also outranks the multi-extruder and toolchanger backends on the same printer.
3. `MoonrakerDiscoverySequence` sends that query before the early hardware callback and
   hands the reply to `settle_status_claims()`, which claims `AmsType::OPENAMS` only for
   `api_version == 1` with schema `openams.manager`. A missing or newer version, or a
   failed query, leaves the printer unclaimed, as if OpenAMS were absent. The query
   reaches Klippy ahead of every later discovery request, so its reply also precedes the
   subscription.

Printers with no `oams_manager` take the unchanged path: the callback fires at once.

The subscription, from `AmsBackendOpenAms::required_status_objects()`, asks for
`api_version schema ready commands lanes units groups devices lanes_by_fps`. Those
arrays arrive whole on every change, so topology and state never land half-applied.

## Status model

- `lanes[]`: independently operated filament paths (one FPS each). A lane's `state`
  (`loading`, `unloading`, `loaded`, ...) drives `AmsAction`; its `current_slot` marks
  the loaded slot.
- `units[]`: feeders on a lane. `topology` (`hub`, `linear`, `parallel`, `mixed`)
  shapes the drawing; rendering never branches on `kind`. An unfamiliar topology draws
  as a hub, because slots are addressed by id and still load and unload correctly.
- `units[].slots[]`: manager slot ids, unique in the snapshot, with `ready` and
  `loaded`. Commands address these ids, never array positions.
- `groups[]`: the slots that can satisfy a tool or material request. A `T<n>` group is
  tool n.

The backend flattens every unit's slots into HelixScreen's global slot index and keeps
each slot's manager id and group for dispatch. Moonraker sends only changed fields, so
updates merge over the last snapshot. With several lanes loaded, no single current slot
or tool is reported: independent lanes are not folded into one value.

A status without a supported API (for example, after a downgrade) presents nothing: no
units, no action and no error.

## Filament pressure sensor

Each lane may carry `pressure` and `set_point` (klipper_openams
[UI_API.md](https://github.com/OpenAMSOrg/klipper_openams/blob/master/docs/UI_API.md)).
`pressure` is the lane's FPS reading, 0.0 (no pressure) to 1.0 (fully compressed).
The sensor has one spring: it measures compression and never tension, so a reading
below the target is less compression, not filament pulling tight. `set_point` is the
compression the feeding unit's hub motor regulates to (often 0.5).

The backend puts the reading on every unit of that lane as its `BufferHealth`
(`fps_value`, `fps_set_point`, `fps_reported`) and sets two capability flags:
`compression_only` (the sensor is one-sided) and `filament_loaded` (the lane's
`current_slot` resolved to a slot). It writes no `sync_feedback_bias`: that field is
Happy Hare's, and a compression-only sensor never reaches `BufferHealth::fps_to_bias()`
or `AmsSystemInfo::pressure_sensor_bias()`. Everything draws through
`helix::buffer_reading()` (`include/buffer_reading.h`), which turns a
`compression_only` sensor into a **fill** reading (`BufferGauge::Fill`) and leaves AFC
`FPS_PSF` and Happy Hare as two-ended **bias** readings; generic code asks the gauge
kind, never which backend produced it. So:

- a fill reading is drawn as a one-sided upright gauge, filled from the bottom (0%) up to
  the pressure, with a tick at the set point; the 60 s trace beside it plots the same
  0..100 axis with the set point as a dashed line;
- it is worded against the target: "At target" within 5 points either way
  (`kPressureTargetDeadbandPct`), otherwise "Above target" or "Below target";
- color appears only at the rails (`include/clog_meter_geometry.h`): 90% and up warns,
  as does 10% and under while the lane has filament loaded (the feed is not engaging).
  Regulating anywhere else, however far from the target, is neutral, and the reading
  alone never shows danger;
- the Filament Buffer widget, the loaded-spool card and the Buffer Status modal read
  the lane feeding the current slot, else the first unit with a sensor (with several
  lanes loaded there is no current slot); the path canvas draws the unit's own lane;
- the path canvas draws the buffer's tension control on the trunk, its thumb placing the
  pressure against the set point (`buffer_position()`): empty fully expanded, the set point
  centered, full fully compressed;
- tapping it opens the Buffer Status modal: the gauge, "FPS 62%" and "target 50%",
  the word against the target and the last minute as a trace line.

OpenAMS has a buffer reading and no clog detection: klipper_openams publishes none, so
the Clog Detection widget has nothing to show. See
[Filament buffer reading](FILAMENT_MANAGEMENT.md#filament-buffer-reading).

A lane with no `set_point` has no target to place the reading against, so the gauge
draws with no tick, the pressure reads "Pressure: N%" with no word beside it, and only
the rails tint. A manager that publishes no `pressure` gets no tension control.

## Operations

Every action uses the command the manager advertises in `commands`. **A missing command
disables only its own action**; status and the other actions keep working.

| Action | Command (v1) | Without the command |
|--------|--------------|---------------------|
| Load slot | `<commands.load> GROUP=<group> SLOT=<id>` | Load and tool change refuse with NOT_SUPPORTED |
| Unload | `<commands.unload> FPS=<lane id>` | `can_unload_from_toolhead()` answers false, so Unload is not offered |
| Cancel | `<commands.cancel>` (`OAMSM_LOAD_FILAMENT_CANCEL`) | refuses with NOT_SUPPORTED; Abort is disabled |
| Reset / recover | `<commands.reset>` (`OAMSM_CLEAR_ERRORS`), after any unit fault's own clear (§ Unit faults) | refuses with NOT_SUPPORTED when no unit fault can be cleared either |

The command names are the manager's to choose: klipper_openams advertises
`OPENAMS_LOAD` / `OPENAMS_UNLOAD` (its macros accept and ignore `FPS`), the openams plugin
advertises `OAMSM_LOAD_TO_TOOLHEAD` / `OAMSM_UNLOAD_FROM_TOOLHEAD`. The parameters are the
same for both: `SLOT` is the global slot id and `FPS` is `lanes[].id`. A manager that
advertises no load or unload command shows status and can reset, but cannot load or
unload. While `ready` is false, load, unload and tool change are refused; Reset is not.

- **Tool change** resolves group `T<n>` to a slot: the member already loaded, otherwise
  the first member with a spool ready. A group with no ready member is refused before
  anything is sent, rather than failing in `OAMSM_VALIDATE_LOAD`.
- **Load and unload** stay pending until Moonraker completes the macro call. Completion
  emits `kEventLoadComplete` or `kEventUnloadComplete`. A command Klipper rejects, a Reset
  included, puts the system in `AmsAction::ERROR` with Klipper's words in `operation_detail`
  until the next action, a Reset that runs, or `clear_fault()`. A lost printer or a Klipper
  restart ends the action idle with `operation_stopped` set and no reason. An answer that
  times out ends nothing: the action stays pending until Klipper has finished the script
  (`wait_out_script()`), then ends with neither event nor reason. The macro's own error also
  reaches the user through the G-code error stream (`caller_surfaces_errors=false`).
- **Unload** names the lane the loaded slot sits on (`FPS=<lane id>`), so it empties the
  lane the user acted on even with several lanes loaded. A caller naming no loaded slot
  gets the current slot, else the one lane that is loaded.
- **Load over a loaded lane** is a swap. The manager's load does not clear a lane that
  already holds another slot, so the backend sends `<unload> FPS=<lane>` and the load as
  one two-line script, and the action reads as one LOADING operation. A load into an empty
  lane, or of the slot already loaded, is the single load line. `needs_unload_before_load()`
  answers per lane for the same rule, so slots on other lanes never plan an unload.
- **Cancel** reaches only a load the manager is running on its own, such as a runout
  reload. `OAMSM_LOAD_FILAMENT_CANCEL` is ordinary G-code: while a load started from the
  screen runs, `OPENAMS_LOAD` holds Klipper's G-code queue, and the cancel could not run
  until nothing was left to cancel. That case is refused as busy, and the backend's own
  record of the load is left alone. `can_cancel_operation()` answers false in that case,
  so Device Operations shows Abort disabled rather than offering one that fails. It answers
  false too while no lane reads `loading`, since the command would reach nothing. The
  manager's `openams/cancel_load` webhook can interrupt a load, but Moonraker does not
  expose it.
- **Homing** is the macro's job, so none is added (`JobPlan::home_first` stays off).
- **The nozzle** is the macro's to heat. After a load, unload or change that worked, the delayed
  cooldown turns off the one that slot feeds; after a failure it stays hot for the retry.

## Unit faults

The openams plugin publishes `oams_manager.devices.<unit>.faults[]` (severity, code, text,
bay, actions); klipper_openams publishes no `devices`, so it never raises one. The
subscription asks for `devices` and ignores it when absent. A `stop` or `pause` fault
puts the system in `AmsAction::ERROR`, marks the unit's slots (the one bay for a bay
fault) with a `SlotError`, and fills `operation_detail`, so the overview shows the unit's
error dot and the sidebar text. `current_error()` (channel B of the AMS error model)
turns it into the recovery dialog with one **Reset** action, or OK alone when there is nothing
to send. Codes read in plain
words (`motor_drive_fault`, `motion_timeout`); any other code reads as the unit's own text.

Reset, the recovery dialog and `clear_fault()` send one script: `OAMS_CLEAR_FAULT
OAMS=<unit id>` for each unit that has a fault advertising `clear_fault`, in unit order,
then `commands.reset`. A firmware fault is not cleared by `OAMSM_CLEAR_ERRORS`, and while
it is latched the unit refuses all motion. With no unit fault the script is `commands.reset`
alone. `clear_fault()` also drops a failed operation's ERROR; with no unit fault latched it
sends nothing.

## Shared hub

`units[].lane` is the unit's hub: units naming the same lane feed one hub, one FPS and one
toolhead. The backend copies it to `AmsUnit::hub_id`, and `compute_system_tool_layout()`
folds units with the same non-empty `hub_id` onto one nozzle, so the overview draws the
overview model: unit columns merging into one **Hub**, the lane's **FPS** box
(`ui_system_path_canvas_set_buffer()` / `ui_system_path_canvas_set_unit_hub()`) and one toolhead per lane. Groups
`T<n>` are filament groups and never toolheads. Units on different lanes are different hubs on
different toolheads, so two lanes draw two chains. The openams plugin's `lanes_by_fps[<lane>].extruder`
becomes each slot's `extruder_name`, so the toolhead is badged by its extruder; without it
the badge is the toolhead's position. Only `units[].lane`, `groups[].lane` and `lanes[]` are
needed for the drawing, so klipper_openams (which publishes nothing else) draws the same.

The overview's unit view pages through the units: those units are consecutive pages of one
hub group, and paging swaps the unit and its lanes while the hub, the lane's FPS box and the
toolhead stay where they are. The group's other units show as chips on either side of the hub
("+N units", with a dryer glyph when one is drying); a tap on one pages to them. See "The unit view" in
`FILAMENT_MANAGEMENT.md` for the page model.

## Slot identity

OpenAMS reports no color, material or spool identity, so a lane's identity is its
`lane_data` record (`laneN`, 1-based), read at start, after each write of ours and on the
10 s poll like every lane record (`AmsSubscriptionBackend::refresh_lane_records`):

- **Writer, without `[openams_spoolman]`.** HelixScreen writes the record: `apply_user_edit()`
  goes through `persist_user_record_locked()`, metered
  weights and Spoolman's details through the shared persist helpers. The record's temperatures
  are laid on the slot every frame (`apply_record_temps_locked()`). A record whose `writer`
  names another producer is never overwritten (the store's writer rule).
- **With `[openams_spoolman]`** (the openams Moonraker component, `moonraker/openams_spoolman/`
  in OpenAMSOrg/openams): it registers `lane_data` as a Moonraker local namespace, which clients
  can read but not write, and its records there are one per tool for slicers (`laneN`,
  N = tool + 1), carry no `writer`, and do not describe bays. The backend learns the component is
  loaded from `server.openams_spoolman.status` at start or from `notify_openams_spoolman_status`
  (`spoolman_component_`). Until that query is answered (a status, or an error from a server
  without the component) the backend files no record onto a bay and reports its lane records not
  ready, so the editor waits; a server without the component then has its records read again and
  filed. With the component it:
  - **reads each bay from the component's status**, not from `lane_data`
    (`lane_records_describe_slots()` is false, so the poll's read files nothing onto the slots):
    `bays["<unit>-<bay>"]` gives the linked `spool_id` and the cached Spoolman summary
    (`material`, `color_hex`, `vendor`, `remaining_g`, `initial_g`), filed as the slot's
    `Firmware` source (`adopt_component_status()`). The notification carries the same status
    object, so a link or edit made anywhere shows at once; Spoolman's own fetch for the linked
    id fills the rest;
  - **edits** go to `server.openams_spoolman.edit` with `unit` (the manager's unit name, its
    `devices` key), `bay` (0-based) and the fields that moved: `material`, `color_hex`
    (`rrggbb`), `vendor`, `remaining_weight`, `initial_weight`. A material, color or vendor
    change moves that one spool to a matching filament (found or created,
    the component's edit.py, _retarget); the filament other spools share is never edited. The component writes Spoolman
    (creating and linking a spool for an unlinked bay) and notifies its new status, which is
    the echo; its answer acknowledges whatever that summary does not restate
    (`acknowledge_pending()`). Its error (409 no spool, 503 Spoolman offline, a validation
    message) withdraws the edit with that message, which the spool editor shows inline. An
    answer that times out withdraws nothing: the edit stands until the status confirms it or
    the pending edit expires;
  - a name, color name, catalog pick or link change is refused before anything is sent, since
    the component has nowhere to keep it;
  - **Clear Spool is the component's**: `clear_spool_refusal()` answers "OpenAMS manages this
    spool's link", so the slot menu grays Clear with that reason, the editor hides its Clear,
    and the dispatch and `clear_slot_override()` refuse it;
  - metered weights and Spoolman amends are not written: the component owns both.
- **Clear.** "Clear slot metadata" deletes the record and empties the live slot.
- **Insert.** A spool inserted into a slot last seen empty is, under the insert rule
  (`docs/specs/filament_slots.md` §6), always "no evidence": the record stays and the "same
  spool?" notice offers Clear. The first frame after start is a baseline, and a frame from an
  offline unit or a manager that is not `ready` neither raises the notice nor moves the
  baseline, since those bays have not been read.

## Capabilities

| Capability | Behavior |
|------------|-----------|
| Per-slot loaded authority | Yes, from `slots[].loaded` |
| Tool mapping | Read-only `T<n>` groups; `owns_tool_mapping_table()` is true, edits are NOT_SUPPORTED |
| Bypass | No |
| Endless spool | Read-only once the manager is ready: each group of two or more slots is a runout-backup group (`FirmwareManaged`, `src/printer/ams_backend_openams.cpp#get_endless_spool_capabilities`) |
| Runout surface | No runout report of its own, so the generic runout modal and toast remain (`src/settings/runtime_config.cpp#runout_modal_gate`) |
| Environment sensors | Per unit from `devices.<unit>.environment` (`temp_c`, `rh_pct`), into `AmsUnit::environment`; openams only |
| Unit hardware | `devices.<unit>.family` (or `capabilities.family`: `ams1`, `ams2`, `ams_ht`, a klipper-mmu device id) into `AmsUnit::model`, which picks the unit art; openams only |
| Dryer | Per unit, see below; openams only |
| Filament pressure | Per lane, from `lanes[].pressure` and `set_point`; drawn as the FPS box with the buffer's tension control |

## Dryer

A unit offers drying when `devices.<unit>.capabilities.dryer` is true and
`supported_actions` holds `dryer_start` or `dryer_stop` (a running cycle withdraws
`dryer_start`). Start without `dryer_start` is refused with "Dryer already running", stop without
`dryer_stop` with "Dryer is not running". `get_dryer_info(unit)`
reports the unit's range (`dryer_target_min_c` / `dryer_target_max_c`), whether it is running
(any `dryer.state` other than off, idle or fault), its target, the time left, the chamber
temperature (`telemetry.dryer.chamber_c`) and the fan. The generic environment indicator and
overlay drive it per unit. Start refuses a target outside the unit's range or a duration
outside 1 minute - 7 days, sending nothing, and otherwise sends `OAMS_DRYER_START OAMS=<units[].id> TARGET=<C> DURATION=<s>`; stop sends
`OAMS_DRYER_STOP OAMS=<units[].id>`. The unit reports only the time left, so the length of a cycle is
what a start of ours asked for, once Klipper has run it, else the most time left seen since the
cycle began. A stop drops that only once it has run: refused or timed out, the dryer still reads
as on. A unit with `dryer_requires_unloaded` (the AMS 2 Pro) refuses
to start while any of its bays is loaded. klipper_openams publishes no `devices`, so it shows
no climate readout and no dryer.

## Tests

`tests/unit/test_ams_backend_openams.cpp` and `tests/unit/test_ams_backend_openams_2.cpp`
(`[openams]`, one file split in its own order; both take their fixtures from
`tests/test_helpers/ams_backend_openams_fixtures.h`) cover the discovery claim (a
supported API claims the printer; a pre-API manager, unknown version or failed query does
not; AFC keeps it in either object order), the snapshot model, partial updates, and the
public `load_filament()` / `change_tool()` / `unload_filament()` entry points. It checks
the commands sent, each missing command, `ready=false`, a multi-slot group,
cancel in each state, weight persistence with slot-metadata clearing, and the
insert notice. How an operation, an edit or a dryer cycle ends is the engine's:
`tests/unit/test_ams_engine_backend.cpp` (`[ams_engine]`). `tests/unit/test_discovery_klippy_gate.cpp` drives the real discovery
sequence through the claim query, and `tests/unit/test_moonraker_subscription_fields.cpp`
pins the subscribed fields.
