# Happy Hare Filament Backend

Happy Hare is a Klipper add-on for ERCF, Tradrack, and other selector-based
multi-filament systems (MMUs) - one shared extruder, fed one gate at a time.
Topology is `PathTopology::LINEAR` with a moving selector (ERCF, Tradrack) and
`PathTopology::HUB` with `selector_type: VirtualSelector` (Box Turtle, 3MS, Night Owl), per unit;
slot count is the gate count from `[mmu_machine]` (multi-unit EMU rigs appear as multiple units).

**Reviewed against Happy Hare v4.2.0** (tag `v4.2.0`), plus the development-branch fields named
below as such. Behavior that changed in 4.2 is gated on the parsed version
(`MachineLayout::since()`), so 4.0, 4.1 and v3 keep their own; a development-only field is gated
on its presence.

| Since | What changes |
|-------|--------------|
| 4.2 | Gate weights in the gate map; empty `form_tip_macro` means no tip step; shared-heater and gear-driven spool rotation while drying |
| development | `printer.mmu.drying` (dryer time left); `endless_spool_auto_groups` (groups read-only); extra pause-dialog buttons (`MMU_ERROR_DIALOG BUTTONS=`) |
| every version | Slot menu **Mark Available** (`MMU_GATE_MAP AVAILABLE=1`) |

## Happy Hare (MMU)

Happy Hare is a Klipper add-on for ERCF, Tradrack, and other selector-based multi-filament systems.

### Detection

Klipper object `mmu` in `printer.objects.list` sets `AmsType::HAPPY_HARE`.

### Moonraker Variables

| Variable | Type | Description |
|----------|------|-------------|
| `printer.mmu.gate` | int | Current gate (-1=none, -2=bypass) |
| `printer.mmu.tool` | int | Current tool number |
| `printer.mmu.filament` | string | "Loaded" or "Unloaded" |
| `printer.mmu.action` | string | "Idle", "Loading", "Unloading", "Forming Tip", etc. (`ams_action_from_string()` knows every word `_get_action_string()` publishes; "Preload" is `AmsAction::PRELOADING`, busy but no load step bar). "Preload" and "Checking" drive the selected gate toward the gate sensor on their own: `SlotInfo::motion` of that gate, toward the hub, when it is not empty |
| `printer.mmu.gate_status` | int[] | Per-gate: -1=unknown, 0=empty, 1=available, 2=from_buffer |
| `printer.mmu.gate_color_rgb` | int[] | Per-gate RGB colors (0xRRGGBB) |
| `printer.mmu.gate_material` | string[] | Per-gate material names |
| `printer.mmu.filament_pos` | int | Happy Hare's 0-10 path state (-1 unknown); the path canvas reads it through `path_segment_from_happy_hare_pos()`, below |
| `printer.mmu.bowden_progress` | int | 0-100 share of the bowden holding filament during a bowden move, else -1; counts down on an unload. With the gate's calibrated bowden length it gives `AmsSystemInfo::bowden_travel`, appended to the status line's move label ("Load filament  412 / 550 mm"); the path canvas draws the filament's tip that far down the bowden |
| `printer.mmu.enabled` | bool | `MMU ENABLE=0` turns the MMU off and Happy Hare refuses nearly every command. The backend's `IUnitLink::link_refusal()` then answers "Filament system disabled", which grays every lane action, and `unit_enable_offered()` puts the sidebar's **Enable** (`MMU ENABLE=1`) in Check Slots' cell. ENABLE=1 reinitializes the MMU and runs its bootup tasks (recover the filament position, home, select a gate), so Enable grays and both the sidebar and `enable_unit()` refuse it while a job holds the machine, paused included |
| `printer.mmu.is_homed` | bool | Selector homed. `AmsSystemInfo::selector_homed`; false puts "Selector not homed" on the idle status line (not while the MMU is disabled). Selecting a gate homes it on its own, so nothing is refused. A VirtualSelector always reads homed |
| `printer.mmu.next_tool` | int | The tool the change under way is loading, -1 between changes (set as a `T<n>` or `MMU_CHANGE_TOOL` starts, cleared when it completes; after a change fails outside a print it stays set until the next print starts). Published while `print_state` names a job (`started`, `printing`, `pause_locked`, `paused`), where Happy Hare clears it itself, so the target stands through the park and the Idle between a change's phases; outside a print only while `action` is a filament move or a gate selection, so a marker a failed change leaves shows nothing while the MMU sits idle. Becomes `AmsSystemInfo::pending_target_tool`, and through `ttg_map` `pending_target_slot`: the print status toolchange count then shows an arrow, that gate's color and this tool ("2 / 5 -> (color) T3"), the tool Happy Hare named even where several tools share the gate. With no slicer total the target shows alone in the count's place. A target the sidebar sets (a load it starts) goes through the same `AmsState::publish_pending_target()`, and a lane no tool maps to hides the arrow and dot with the label |
| `printer.mmu.drying` | (dict \| null)[] | Development builds (798f83a6): per unit, the running cycle `{temp, time, humidity_target, start_time, end_time}` or null. Times are Klipper's reactor clock; `get_dryer_info()` reads the time left through the backend's `ReactorClock` (`include/reactor_clock.h`), and falls back to the end HelixScreen computed at its own start when the field is absent, the unit's entry is null or `end_time` is null (a queued gate) |
| `printer.mmu.drying_state` | string[] | Per gate: `"active"`, `"queued"`, `"complete"`, `"cancelled"` or `""`. Every released version (3.x, 4.x) publishes this and nothing else about a drying cycle |
| MMU_HEATER console report | text | Released Happy Hare states a cycle's length, time left, temperature and humidity target only in `MMU_HEATER`'s report ("Cycle time: 5 hours (remaining: 4 hours 59 minutes)", "Target humidity: 15.0%", "Drying temp: 35.0°C"; per-gate heaters print one "Gate N: ..., 2 hours remaining" line each). It reaches every client whoever ran the command, so `happy_hare::parse_drying_report()` reads it from `notify_gcode_response`. Only the exact wording is read; any other wording leaves that value unknown. A cycle that shows up in `drying_state` with no report (started before HelixScreen connected) gets one bare `MMU_HEATER` to print it: with no `STOP`, `TEMP` or `DRY` the command only reports, on 3.x and 4.x. It goes to each unit drying undescribed (with that unit's `UNIT=` or `GATES=` target, still read-only), once per cycle with one retry if the send fails, never while a print job holds the machine (it waits for the print to end), and never on a Happy Hare that publishes `drying`. A value a report lacks falls back to the cycle HelixScreen started, if it did; a report with nothing readable past its opening line describes nothing. `get_dryer_info()` takes `drying` first, then the report, then the end HelixScreen computed at its own start. A cycle's values are forgotten on Happy Hare's end-of-cycle lines (`happy_hare::parse_drying_cycle_ended()`: "Cancelled drying cycle", "Drying cycle terminated because humidity goal ...", "Drying cycle complete ...", "Filament drying stopped", "Drying cycle stopped (all selected gates cancelled)") and once `drying_state` shows its gates done. An end line names no unit: with one unit drying it ends that cycle; with several it forgets every report and asks again about the units still drying once `drying_state` has moved on. For 10 seconds after HelixScreen starts a cycle (its own stop-and-start), end lines and the frame between the two commands are not taken as the new cycle ending |
| `printer.mmu.gate_remaining_weight` / `gate_initial_weight` | int[] | 4.2+: per-gate net grams, -1 unknown. Filed as the lane's `Firmware` weights (see [Lane identity and edits](#lane-identity-and-edits)) |
| `printer.mmu.sensors` | dict | Every sensor on the selected gate's path: `mmu_entry`, `mmu_exit`, `mmu_shared_exit`, `extruder`, `toolhead` (v4; v3 names `mmu_pre_gate_N`, `mmu_gear_N`, `mmu_gate`), true/false, null while disabled. With no gate selected it carries the unit's suffixed names (`mmu_entry_N`). Read into `IPathSensors` (below) |
| `printer.mmu.homing` | dict \| null | 4.3: `{endstops, triggered}` while a homing move runs; `endstops` names the sensors it seeks (`unit0:mmu_shared_exit`). A ring pulses around that sensor's band |
| `printer.mmu.hotend_off_time` / `idle_timeout_time` | float \| null | 4.3: a pause's deadlines on the reactor clock. `hotend_off_time` is set on an MMU pause and cleared by `MMU_UNLOCK` or once the heater is off; `idle_timeout_time` is set only while the MMU is paused and Klipper's idle timeout is counting. `get_pause_countdown()` (`IPauseDeadlines`) reads both through `ReactorClock`. 4.2 publishes neither, so its pauses show no countdown |
| `save_variables.variables` `mmu_statistics_swaps`, `mmu_statistics_counters`, `mmu_<unit>_statistics_gate_<n>` | dict | Lifetime statistics, the only place either 4.2 or 4.3 keeps them (`printer.mmu` has none). The backend keeps only the `mmu_*statistics*` keys; `happy_hare::read_statistics()` turns them into `AmsStatistics` (`IAmsStatistics`). A gate key is per unit, with the unit's local gate number (`mmu_statistics_gate_<n>` for an unnamed unit). Klipper's save_variables lowercases every key, so a unit published as `ERCF` saves under `mmu_ercf_`; `happy_hare::save_variables_unit_prefix()` builds that prefix for these keys and the bowden lengths. Slip needs an encoder; `quality` -1 is unmeasured. Counters are over their limit at `count > limit`. Job and last-swap figures are never persisted, so none are shown. Happy Hare rewrites the whole dict on each flush: about 5 to 9 per toolchange, not one per move |
| `printer.mmu.sync_feedback_bias_modelled` | float | -1 (tight) to +1 (loose); `AmsSystemInfo::sync_feedback_bias`, the one buffer reading Happy Hare gives (`sync_feedback_bias_raw` is the raw sensor value). `helix::buffer_reading()` draws it as the "Sync" buffer on every buffer surface |

Happy Hare has both a buffer reading (sync feedback, above) and clog detection: the
encoder (`clog_detection` 1 or 2) and FlowGuard (`flowguard.enabled`) feed the
`clog_meter_*` subjects. The two stay separate; see
[Filament buffer reading](FILAMENT_MANAGEMENT.md#filament-buffer-reading).

### G-code Commands

| Command | Action |
|---------|--------|
| `MMU_LOAD` | Load the gate the selector is on. It reads no `GATE`, so any other gate loads with the `T{n}` of a tool mapped to it, and a gate no tool maps to is refused (`src/printer/ams_backend_happy_hare_jobs.cpp#load_command_locked`) |
| `MMU_UNLOAD` | Unload current filament |
| `MMU_EJECT GATE={n}` | Eject a parked gate. `FORCE=1` is added for the loaded gate, which Happy Hare unloads first |
| `MMU_PAUSE` | Cancel, while Happy Hare is busy with something HelixScreen has no script running for |
| `MMU_SELECT GATE={n}` | Select gate without loading |
| `T{n}` | Tool change (unload + load) |
| `MMU_HOME` | Home the selector (reset). Unloads first unless already unloaded — see Reset vs Recover |
| `MMU_RECOVER [GATE=g \| BYPASS=1] [LOADED=0\|1]` | Re-sync HH's tracked state; only what the user asserted is named, and never `TOOL` - see Reset vs Recover |
| `MMU_PRELOAD GATE={n}` | Park a gate's filament ready for a later load (slot menu **Preload**). HH refuses it while printing, and so does `preload_lane()`. HH also refuses it while any filament is loaded, reporting only to its console, so the menu row is disabled then |
| `MMU_LOAD EXTRUDER_ONLY=1` / `MMU_UNLOAD EXTRUDER_ONLY=1` | Load / unload only the extruder (Maintenance **Load Extruder** / **Unload Extruder**). HH heats the nozzle itself but has no print check on either, so the backend refuses them while a print owns the toolhead |
| `MMU_MOTORS_ON` / `MMU_MOTORS_OFF` | Maintenance **Motors** toggle. Present in v3 and v4 |
| `MMU_SPOOLMAN REFRESH=1` | Accessories **Refresh Spoolman**. Disabled while `printer.mmu.spoolman_support` is `off`, which HH refuses outright |
| `MMU_CHECK_GATE [GATE={n}]` | Probe every gate sensor (sidebar **Check slots**), or one gate's (slot menu). Physical: parks the toolhead and unloads/reloads each gate, and Happy Hare does not refuse it mid-print, so the sidebar gates it |
| `MMU_TTG_MAP TOOL={n} GATE={g}` | Set tool-to-gate mapping |
| `MMU_GATE_MAP GATE={n} [COLOR=..] [MATERIAL=..] [VENDOR=..] [NAME=..] [TEMP=..] [SPOOLID=..]` | Write a slot edit to the gate map (`mmu_vars.cfg`). Omitted params keep their current value, so a field is only cleared by naming it with an explicit empty value. `VENDOR` is v4-only; `TEMP` is the new value when the edit moves it, else `TEMP=0`, which keeps the gate's. In Spoolman pull mode an edit is refused - see [Lane identity and edits](#lane-identity-and-edits) |
| `MMU_GATE_MAP GATE={n} MATERIAL= COLOR= NAME= VENDOR= SPOOLID=-1 TEMP={default} QUIET=1` | **Clear Spool**: wipe every field the gate map holds for one gate and return its temperature to `default_extruder_temp` - see [Clear Spool](#clear-spool) |
| `MMU_GATE_MAP GATE={n} AVAILABLE=1 TEMP=0 QUIET=1` | Slot menu **Mark Available**, offered while `gate_status` is 0 (empty): Happy Hare's failed-pickup error names this as the recovery, and from 65e3656d (after 4.2.0) the gate keeps its attributes then. `TEMP=0` keeps the gate's temperature. Refused while printing, allowed while paused; pull mode accepts it, since gate status stays local there. Every version takes `AVAILABLE=` |
| `MMU_SELECT_BYPASS` | Select bypass position |
| `MMU_SYNC_FEEDBACK ENABLE=0\|1` / `AUTOTUNE=0\|1` / `RESET=1` / `ADJUST_TENSION=1` [`UNIT=n`] | v4 Accessories **Sync Feedback**, **Save Autotuned Rotation**, **Reset Sync Feedback**, **Neutralize Tension** - see [Sync feedback and fan controls](#sync-feedback-and-fan-controls) |
| `MMU_HEATER DRY=1 ... ROTATE=1` [`GATES=`] | Dryer **Rotate**. Before 4.2: only with per-gate heaters, an explicit `GATES=` list and an eSpooler. From 4.2 (Happy Hare's MMU_HEATER command, 3e0b82ae era): a unit whose gear turns its spool (`[mmu_unit] gear_rotates_spool`, default on for vendors `VVD` and `QIDI`, `MachineUnit::gear_rotates_spool`) counts too, and a shared heater takes `ROTATE=1` with no `GATES=` (Happy Hare rotates every empty gate); per-gate heaters still need `GATES=` |
| `MMU_STATS COUNTER=<name> RESET=1` | Statistics screen **Reset** on one counter (`counter_reset_gcode()`; an id that is not one bare word is refused). Happy Hare resets only a counter that exists |
| `MMU_FAN ENABLE=0\|1` / `FAN_FORCED=0\|1\|2` [`UNIT=<name>`] | v4.1 Accessories **Fan Control** and **Fan Mode** (Off / On / Auto), one pair per unit in `printer.mmu.fans` |
| `MMU_CALIBRATE_BOWDEN` / `_ENCODER` / `_GEAR` / `_GATES` | Device Operations calibration buttons. On v4 the gate calibration is `MMU_CALIBRATE_GATE ALL=1` |
| `MMU_TEST_GRIP` / `MMU_TEST_LOAD` / `MMU_TEST_MOVE`, `MMU_SERVO [POS=up\|move\|down]` | Device Operations test and servo buttons |
| `MMU_LED EXIT_EFFECT=<mode>`, `MMU_ESPOOLER OPERATION=<mode>`, `MMU_SYNC_GEAR_MOTOR SYNC=0\|1` | Device Operations LED Mode, eSpooler Mode and gear sync rows |

### Path sensors

`AmsBackendHappyHare` is an `IPathSensors` (`include/ams_path_sensors.h`). It merges the
`sensors` dict with the `filament_switch_sensor` objects Happy Hare registers (`mmu_entry_N`,
`mmu_exit_N`, `unit0:mmu_shared_exit`, `extruder`, `toolhead`; `parse_path_sensor_objects()`),
classifying each name with `happy_hare::classify_sensor_name()`. A sensor on the selected
gate's route carries Happy Hare's own expectation from `filament_pos`: the shared exit reads
filament from `HOMED_GATE` (1), the extruder entry from `HOMED_ENTRY` (5), the toolhead
sensor from `HOMED_TS` (8). On v4 each sensor can be switched with
`MMU_SENSORS SENSOR=<name> [UNIT=<u>] ENABLE=0|1` (persisted by Happy Hare): per-gate sensors
by their suffixed name, the shared exit as `<unit name>:mmu_shared_exit` (`UNIT=` when the unit
has no name), extruder and toolhead with `UNIT=`. v3 has no such
command, so its rows are read-only.

### Path Topology

`PathTopology::LINEAR` -- Selector picks one input from multiple gates; `PathTopology::HUB` for a unit with a `VirtualSelector` (`AmsBackendHappyHare::update_unit_topologies`). Filament path: `SPOOL -> PREP -> LANE -> HUB (selector) -> OUTPUT (bowden) -> TOOLHEAD -> NOZZLE`.

Happy Hare's `filament_pos` maps to `PathSegment` via `path_segment_from_happy_hare_pos()`
(the same scale in v3 and v4, Happy Hare's mmu_constants.py). A canvas span fills once the sensor at its
far end reads filament, so each segment names the furthest point the filament has reached:

| `filament_pos` | Happy Hare's name | `PathSegment` |
|---|---|---|
| 0 | `FILAMENT_POS_UNLOADED` (parked at the gate) | `SPOOL` |
| 1 | `HOMED_GATE` (past the gate / MMU exit) | `OUTPUT` |
| 2, 3, 4 | `START_BOWDEN`, `IN_BOWDEN`, `END_BOWDEN` | `OUTPUT` (the bowden tip moves with `bowden_progress`) |
| 5, 6, 7 | `HOMED_ENTRY`, `HOMED_EXTRUDER`, `EXTRUDER_ENTRY` | `TOOLHEAD` |
| 8, 9 | `HOMED_TS` (toolhead sensor), `IN_EXTRUDER` | `TOOLHEAD` |
| 10 | `FILAMENT_POS_LOADED` | `NOZZLE` |
| -1, anything else | unknown | `NONE` |

The calibrated bowden lengths come from `save_variables` at connect and again each time
its `variables` arrive, since `MMU_CALIBRATE_BOWDEN` and the automatic adjust rewrite them
(`happy_hare::read_bowden_lengths()`): v4 keeps `mmu_<unit>_bowden_lengths` per unit, indexed
by the unit's own gates; v3 keeps one `mmu_calibration_bowden_lengths`. A gate never
calibrated reads -1 and gets no travel readout.

### Capabilities

| Feature | Supported | Editable |
|---------|-----------|----------|
| Endless Spool | `Available` | `ReadOnly` + `GroupsFollowSlots` when `[mmu_parameters] endless_spool_auto_groups` is on (development builds, 1c178141: groups are rebuilt from gate material and color and `GROUPS=` is ignored; `ENABLE=` still works, so the switch stays); else `Group`, on one unit or several; `ReadOnly` + `NotReady` before the gate registry initializes (see [Endless Spool](FILAMENT_MANAGEMENT.md#endless-spool-shared-model)) |
| Tool Mapping | Yes | Yes (via `MMU_TTG_MAP`) |
| Bypass Mode | Yes | Yes (selector position -2), when `[mmu_machine] has_bypass` is set (v4: any unit's `has_bypass`). `has_bypass: 0` hides the UI but `MMU_SELECT_BYPASS` still works - see [the force override](FILAMENT_MANAGEMENT.md#bypass-visibility-and-the-force-override) |
| Spoolman | Yes | -- (pull mode: the gate map is Spoolman's, and an edit that moves a gate-map field is refused) |
| Auto-Heat on Load | No | UI manages preheat |
| Dryer | Yes | `MMU_HEATER` (see [Happy Hare Specifics](FILAMENT_MANAGEMENT.md#happy-hare-specifics)) |
| Lane Eject | Yes | `supports_lane_eject()` + `eject_lane()` |

Happy Hare's endless spool is group-based and settable at runtime, not a config-file
read: `apply_endless_spool_backup()` builds a full `GROUPS=` array (one non-negative group
id per gate) and sends `MMU_ENDLESS_SPOOL QUIET=1 GROUPS=<csv>`.
`MMU_ENDLESS_SPOOL` is machine-wide: `GROUPS=` takes one id per gate of
`mmu_machine.num_gates` (every unit's gates) and neither it nor `ENABLE=` names a unit, so a
multi-unit (EMU) rig edits and switches exactly like one unit. v3 ignores `GROUPS=` while
endless spool is off, so an edit there is refused until it is on; v4 stores it either way. `get_endless_spool_config()` returns the gate group as one unordered
`EndlessSpoolGroup` per group id; flattening it to per-slot arrows is the renderer's job
(see [Endless Spool](FILAMENT_MANAGEMENT.md#endless-spool-shared-model)).

**Tool Map editor.** `apply_tool_mapping_batch()` sends the whole draft as one
`MMU_TTG_MAP MAP=<csv> QUIET=1` (one gate per tool; Happy Hare has as many tools as gates),
and `apply_endless_spool_batch()` one `MMU_ENDLESS_SPOOL QUIET=1 GROUPS=<csv>`.
`tool_map_defaults()` reads the configured map and groups: `tool_to_gate_map` and
`endless_spool_groups` in v3's `[mmu]`, `default_ttg_map` and `default_endless_spool_groups`
in v4's `[mmu_parameters]`. It falls back to identity and one group per gate when a list is
missing or the wrong length (see
[the editor](FILAMENT_MANAGEMENT.md#the-tool-map-editor-ui_ams_tool_map_overlay)).

The device-operations Endless Spool switch sends `MMU_ENDLESS_SPOOL ENABLE=0|1 QUIET=1`
(`apply_endless_spool_enabled()`); it is `switchable` on every rig, since the command is
machine-wide like the groups.

**`ENABLE=` on edit vs on reset.** An edit sends **no** `ENABLE=`. On v3,
`cmd_MMU_ENDLESS_SPOOL` ignores `GROUPS` while the feature is off, so the backend reports
`EndlessSpoolCapabilities::edits_need_enabled` there and the base refuses the edit with
`WRONG_STATE` rather than let it fail silently; v4 stores `GROUPS` either way. An unconditional `ENABLE=1` is not the
fix - it turns the feature **on**, persistently via `mmu_state_enable_endless_spool`, as a
side effect of setting one backup gate. `reset_endless_spool()` does keep
`MMU_ENDLESS_SPOOL ENABLE=1 RESET=1 QUIET=1`, because the handler early-returns before
honoring `RESET` while disabled, and `_reset_endless_spool()` then assigns *and* persists
`default_endless_spool_enabled` over the momentary enable - so there it is not a lasting
side effect.

`endless_spool_enabled` is in the `mmu` subscription field list
(`src/printer/ams_backend_happy_hare.cpp#required_status_objects`) alongside `endless_spool_groups`. Happy Hare
publishes the bit under two keys, `endless_spool_enabled` and `endless_spool`, both tagged
DEPRECATED in mmu.py's `get_status()` with no replacement shipped, so the parse reads the
newer spelling and falls back to the older one; if a future Happy Hare drops both, the flag
keeps its last value instead of silently flipping to off. It lands in
`AmsSystemInfo::endless_spool_enabled`, which is what `caps.enabled` is derived from. Before
the first frame the flag is still false, which is why the uninitialized-registry branch
reports `Unknown` + `NotReady` rather than `Off`.

`recovers_filament_on_resume()` is left at its `kTraits` default (`false`), so a Happy
Hare runout gets the dialog with manual **Load** kept prominent, because Resume alone does not
re-feed. `supports_per_tool_spool_assignment()` is not overridden either; it falls through
to `is_tool_changer(get_type())`, which is false for an MMU.

### Clear Spool

Clear Spool empties everything the printer remembers about the gate, not just the
spool link. Happy Hare keeps omitted `MMU_GATE_MAP` params at their current value, so
`plan_edit_locked()` detects the funnel's all-blank `SlotInfo` (and a gate that held
something) and sends one wipe:

```
MMU_GATE_MAP GATE={n} MATERIAL= COLOR= NAME= VENDOR= SPOOLID=-1 TEMP={default} QUIET=1
```

Every writable field is named with an explicit empty value; v2/v3 ignore params they do
not fetch, and `VENDOR` is v4-only. `TEMP` names `default_extruder_temp`, read at connect
from configfile (`[mmu]` on v3, `[mmu_parameters]` on v4) into
`ConfigDefaults::default_extruder_temp`. Happy Hare up to v4.2.0 reads an omitted `TEMP`
as that default, but from upstream 65e3656d (#1509) an omitted `TEMP` keeps the gate's
own, so only the explicit value resets the gate on every version. Before the configfile
query answers there is no default to name, and the wipe leaves `TEMP` off. From 4.2 the
wipe also names `WEIGHT=-1 INITIAL_WEIGHT=-1`: the gate map keeps an omitted weight, and
`SPOOLID=-1` clears the weights only when the gate had a spool id to change. Three params
are permanently off this command:

- `RESET=1` - on v2/v3 it ignores `GATE` and wipes **every** gate.
- `TEMP=0` - falsy values mean "keep the current value".
- `AVAILABLE=0` - that marks the gate EMPTY, not unknown.

Two gates on the send itself:

- **Spoolman pull mode**: refused before the wipe, like any edit (below).
- **Mid-print backstop.** The print UI refuses clears while a job holds the machine. If
  one reaches the backend anyway for the gate the job is printing from, the firmware
  write is skipped with a warning and a partial failure; HelixScreen's own layer is
  still cleared.

The wipe only fires when the gate held something. An all-blank edit on an already-blank
gate (a tool-map-only save) sends no `MMU_GATE_MAP` at all, so an ordinary edit on an
empty gate stays silent.

### Lane identity and edits

The gate map holds a gate's spool id, material, color, name, temperature and (v4) vendor,
and Happy Hare writes `lane_data` itself, so HelixScreen never writes `lane_data` here. The
lane shows the gate map, filed as the lane's `Firmware` source.

- **Edits** (`src/printer/ams_backend_happy_hare_edits.cpp#plan_edit_locked`) are one `MMU_GATE_MAP` naming each moved
  field (`COLOR`, `MATERIAL`, `VENDOR` on v4, `NAME`, `SPOOLID`), plus `MMU_TTG_MAP` for a tool
  remap. Every edit names `TEMP`: the new value when it moved, else `TEMP=0`. Happy Hare up to
  v4.2.0 reads an omitted `TEMP` as `default_extruder_temp` and overwrites the gate's own, and every
  version reads `TEMP=0` as "keep" (Happy Hare v4 commands/mmu_gate_map.py, v3 mmu.py
  cmd_MMU_GATE_MAP). Clear Spool names `TEMP={default_extruder_temp}`, so a cleared gate returns
  to the default temperature whether the firmware keeps or resets an omitted `TEMP`.
  The edit shows and HelixScreen's own record is saved at once; the engine puts the previous
  filament and record back when the command is refused, and keeps an edit nothing answered.
- **Fields the gate map cannot hold** (brand before v4, total and remaining weight before 4.2,
  color name, catalog pick) go to HelixScreen's extras namespace `helix-screen-hh-overrides`,
  read by the same 10 s poll as every lane record.
- **Weights from 4.2** (`MachineLayout::since(kGateWeightsSince)`): the gate map holds
  `gate_remaining_weight` and `gate_initial_weight`, so an edit that moves either names both as
  `WEIGHT=` / `INITIAL_WEIGHT=` (whole grams, -1 unknown) and the extras record keeps neither
  (`ExtrasFields::remaining_weight` / `total_weight` off). A metered weight
  (`persist_slot_weight`) is sent as `MMU_GATE_MAP GATE=n WEIGHT=.. INITIAL_WEIGHT=.. TEMP=0
  QUIET=1`, except on a gate linked to a Spoolman spool (Spoolman's weight wins on the lane) and in
  pull mode. In pull mode Happy Hare refuses weights, so a weight edit is refused like any other
  gate-map edit. Happy Hare cannot see the weights a pre-4.2 extras record kept, so once 4.2, a
  weights frame and a record read are all in, `migrate_record_weights_locked()` sends each one
  once (`MMU_GATE_MAP GATE=n WEIGHT=.. INITIAL_WEIGHT=.. TEMP=0 QUIET=1`, naming only the weights
  the gate map reports as -1) and saves the record without them. Each gate is decided once, at
  first sight: a Spoolman-linked gate, or any gate in pull mode, sends nothing but still has its
  record saved without the weights, so they cannot reach a spool the gate holds later. The name, and the vendor on v4, are the gate map's alone,
  so another client clearing them shows as cleared.
- **Spoolman pull mode** (`printer.mmu.spoolman_support == "pull"`, parsed into
  `AmsSystemInfo::spoolman_mode`): Happy Hare refuses local writes to material, color, name,
  vendor and spool id, and only logs the refusal. An edit that moves any of those is refused
  whole before anything is written, so the spool editor stays open saying the gates come from
  Spoolman; HelixScreen keeps no copy. A tool-remap-only save still goes out.

### Happy Hare 4

The connect-time query reads `configfile.settings` and the live `mmu_machine` object
together, and `happy_hare::read_machine_layout()` (`include/happy_hare_status_parse.h`)
decides which layout they describe. v4 is recognized by `happy_hare_version` on
`mmu_machine` (the live object, else configfile's `[mmu_machine]`); v3 never publishes it
there. The version lands in `AmsSystemInfo::version`, and its number picks the parameter names
`happy_hare::param_name()` hands out (`MachineLayout::version_number`). Every v3/v4 difference
below asks that one layout; a status frame carrying `tangle_prevention`, which only v4
publishes, sets its v4 flag before the query answers.

| What | v3 | v4 |
|------|----|----|
| Machine fields (selector type, heaters, env sensors) | live `mmu_machine.unit_N` on v3.4, else `configfile.settings.mmu_machine` | live `mmu_machine.unit_N` |
| Version (`AmsSystemInfo::version`) | `[mmu] happy_hare_version` (a number such as 3.42) | `mmu_machine.happy_hare_version` |
| Tip method (`apply_tip_method_config`) | `form_tip_macro` naming `cut` is a cutter, else tip forming | the same, except an empty `form_tip_macro` on 4.2+ is `TipMethod::NONE` (Happy Hare skips tip forming; before 4.2 the unload failed looking for the macro) |
| Tunables (tip macro, speeds, toolhead distances, `heater_max_temp`, `sync_to_extruder`) | `[mmu]` | `[mmu_parameters]`, `[mmu_unit_parameters <unit>]`, `[mmu_toolhead <toolhead of that unit>]`; `happy_hare::find_config_param()` owns which |
| `MMU_TEST_CONFIG` gear speeds | `GEAR_FROM_SPOOL_SPEED`, `GEAR_FROM_BUFFER_SPEED`; `GEAR_UNLOAD_SPEED` from 3.10 | `GEAR_LOAD_SPEED`, `GEAR_FROM_FILAMENT_BUFFER_SPEED`, `GEAR_UNLOAD_SPEED` |
| Bypass support | `printer.mmu.has_bypass` | any `mmu_machine.unit_N.has_bypass` (`printer.mmu.has_bypass` is a constant true) |
| Per-gate pre-gate sensors | `printer.mmu.sensors.mmu_pre_gate_N` | `filament_switch_sensor mmu_entry_N` objects; `printer.mmu.sensors` covers only the selected gate |
| eSpooler | `espooler_active` | per-gate `espooler` list, the selected gate's entry shown |
| Calibrate gates | `MMU_CALIBRATE_GATES` | `MMU_CALIBRATE_GATE ALL=1` |
| Clog detection mode (0 off, 1 manual, 2 auto) | read from `clog_detection_enabled`; written as `ENABLE_CLOG_DETECTION` (+ `MMU_CALIBRATION_CLOG_LENGTH` in manual) before 3.42, `FLOWGUARD_ENCODER_MODE` (+ `FLOWGUARD_ENCODER_MAX_MOTION`) on 3.42 | read from `flowguard.encoder_mode` only (`clog_detection_enabled` is a constant false; `encoder.detection_mode` is runtime state); written as `flowguard_encoder_mode` (+ `flowguard_encoder_max_motion`) on a unit with an encoder |

**`UNIT=` on a multi-unit v4.** v4 refuses its per-unit commands without `UNIT=` once
`mmu_machine.num_units` is above 1. `unit_suffix_locked()` builds it, and only there:
`MMU_HOME` and `MMU_MOTORS_ON/OFF` take `UNIT=ALL`. `MMU_HEATER` takes the unit being dried,
never `ALL`, which stops at the first unit without a heater. `MMU_SERVO`, `MMU_TEST_GRIP`,
`MMU_CALIBRATE_GATE ALL=1` and unit-scoped `MMU_TEST_CONFIG` parameters take the selected unit
(`printer.mmu.unit`), or, when it lacks the hardware, the first unit that has it. v3's
`MMU_TEST_CONFIG` rejects an unknown `UNIT`, so it is never sent there.

**Per-unit guards.** v4 applies the parameters a unit takes and answers the rest of an
`MMU_TEST_CONFIG` with an error, and v3 refuses the whole command over any name that is not
one of its own attributes, so `happy_hare::unit_supports()` answers, from `mmu_machine.unit_N` and
the unit's `[mmu_unit <name>] encoder`: `MMU_SERVO` needs a servo selector,
`selector_move_speed` a moving selector, the encoder mode and gate calibration an encoder,
`sync_to_extruder` a unit that does not keep its filament gripped, and
`gear_from_filament_buffer_speed` a filament buffer. The two toolhead distances tuned against a
sensor need it fitted and enabled (its key in `printer.mmu.sensors`, not null). On v3 only the
servo, selector speed and encoder actions are filtered, off on a `VirtualSelector` unit. A device action no
unit takes is disabled, and the override reapply sends one `MMU_TEST_CONFIG` per parameter on
every version, leaving out any no unit takes, so one refusal cannot sink the rest.

**Tuning values.** The Device settings sliders and toggles write the MMU with
`MMU_TEST_CONFIG`, which lasts until Klipper restarts; the configfile holds the value the MMU
starts with. Where `printer.mmu` reports a value, that is what the row shows and nothing is
kept here: clog detection reads the encoder's mode (`flowguard_encoder_mode` /
`clog_detection_enabled`), falling back to the configfile before the first frame. Happy Hare
reports none of the others, so their last setting is kept in Moonraker, where every screen on
the printer reads the same values: namespace `helix-screen`, key `hh_tuning`, one object of
`<key>: {value, config_default}`. It is read at connect (`load_persisted_overrides()`, then
`adopt_hh_tuning()`), written once Happy Hare has accepted a change (`send_override()`; a refused
value goes back to the old one), and re-applied (`reapply_overrides()`); an
entry whose saved `config_default` no longer matches the printer's configfile is dropped, and
one saved against the built-in default is re-pointed at the printer's. The kept keys: `gear_from_buffer_speed`,
`gear_from_spool_speed`, `gear_unload_speed`, `selector_move_speed`, `extruder_load_speed`,
`extruder_unload_speed`, `toolhead_sensor_to_nozzle`, `toolhead_extruder_to_nozzle`,
`toolhead_entry_to_extruder`, `toolhead_ooze_reduction`, `sync_to_extruder`. A record left in the
local config's `/hh_overrides` moves to Moonraker once, when Moonraker holds none.

**Units.** `happy_hare::read_machine_units()` returns every `mmu_machine.unit_N` (v3.4 and v4
both publish them; an older v3 falls back to configfile's `[mmu_machine]` as one unit). Each
unit's `num_gates` sets the slot split in preference to `printer.mmu`'s counts or an even
split; when it arrives after the first `gate_status` frame, `initialize_slots()` re-splits
the registry with `SlotRegistry::reorganize()` and keeps every gate's state. Each unit gets
its own topology from its `selector_type` (a mixed ERCF + Box Turtle rig is LINEAR then HUB)
and its `display_name` (v4) as its name. Enclosure heaters and sensors stay one shared name
when every unit uses the same one, else become one entry per gate across all units
(`happy_hare::collect_unit_objects()`). `mmu_machine.unit_N.is_homed` is a boot-time snapshot
on v4 and is never read.

v4 sends `encoder`, `flowguard`, `tangle_prevention` and the `sync_feedback_*` fields as
JSON null while the selected unit lacks that hardware. A null `sync_feedback_bias_*` returns
the bias to the -2 "unavailable" sentinel, and a null `flowguard` or `encoder` clears
`flowguard_info.enabled` / `encoder_info.enabled`; other fields keep their last value. An
encoder-only unit publishes `flowguard` as `{active, enabled, encoder_mode}`, which is the
encoder's detection rather than buffer FlowGuard, so `flowguard_info.enabled` follows only a
`flowguard` carrying `level`, `trigger` or `max_clog`. Until the units are known, v4's constant
`has_bypass` shows no bypass, and a v4 `espooler` list is read per gate (v3's covers only the
gates fitted with one, so it is read per gate only when it covers every gate).

The clog config modal asks `IClogDetectionConfig::clog_detection_mode_gcode()` (`include/ams_clog_detection.h`) for its command and
pre-fills its length from `clog_detection_length_setting()`: the configured
`flowguard_encoder_max_motion` from 3.42 on, else the live encoder length. Save sends the
length only when the user moved it. Golden payloads: `tests/fixtures/happy_hare_v4_*.json`.

FlowGuard reports `max_clog` and `max_tangle`, the furthest the level has reached toward
each end since it was last reset: high-water marks, not trip points (it trips at ±1.0, the
bar's ends). The clog bar draws one peak tick per end, `clog_meter_peak_pct` for clog and
`clog_meter_peak_lo_pct` for tangle. A clog or tangle FlowGuard raised carries
`\nFlowGuard trip reason: <why>` in its pause reason (mmu_controller.py); the recovery
popup puts that on a line of its own and offers Clog Settings
(`helix::kClogSettingsFlowId`), which opens the Accessories section with the FlowGuard switch in view.

### Sync feedback and fan controls

v4 only; v3's `MMU_SYNC_FEEDBACK` takes `SYNC_FEEDBACK_ENABLED=` instead, and v3 has no
`MMU_FAN`. The rows are added to Accessories by
`src/printer/ams_backend_happy_hare_device.cpp#append_v4_controls_locked` only when the status
says the hardware is there, so a printer without it lists nothing and the base refuses the ids.

- **Sync feedback** shows while `printer.mmu.sync_feedback_enabled` is a bool. v4 publishes it for
  the selected unit (`mmu_controller.mmu_unit()`), null when that unit has no buffer.
  `MMU_SYNC_FEEDBACK` infers its unit from the selected gate and refuses on a multi-unit machine
  when none is selected, so the command names the selected unit (`unit_suffix_locked`). Reset is
  disabled while sync feedback is off, since Happy Hare ignores `RESET` then. Neutralize Tension
  moves the gear motor, needs filament loaded, and is `moves_machine` (refused during a print).
  `AUTOTUNE` is not in the status: the row shows the last value sent, else
  `[mmu_unit_parameters] autotune_rotation_distance`, and forgets the sent value when Klipper
  restarts. Release Buffer Spring sends `RELEASE=1`
  (4.1+) and shows only when the unit's buffer can take it: `[mmu_unit <name>] buffer:` names
  an `[mmu_buffer <name>]` section with an `analog_pin` (a proportional sensor) and a
  `buffer_spring_state` other than `none`. It moves the gear and needs filament loaded.
- **FlowGuard** shows while `printer.mmu.sync_feedback.flowguard` is an object and sends
  `MMU_FLOWGUARD ENABLE=` with the unit's `UNIT=`. Happy Hare refuses it unless sync feedback
  is on or the unit has an encoder (`flowguard.encoder_mode` present), so the row is disabled
  then. The value is `flowguard.enabled`.
- **Sync feedback state** (`sync_feedback_state`) is shown in the Buffer Status modal in the
  buffer words the other backends use (`helix::BufferFeedback`, `buffer_feedback_text()`):
  `tension` reads Expanded, `compressed` Compressed, `neutral` Neutral, `inactive` (enabled,
  not synced to the extruder) Inactive, `disabled` Off, and `unavailable` hides the row.
- **Fans** come from `printer.mmu.fans` (4.1+, extras/mmu/unit/mmu_fan_manager.py `get_status`):
  one `{unit, first_gate, per_gate, enabled, modes}` per unit with managed fans. Fan Control sends
  `ENABLE=`; Fan Mode sends `FAN_FORCED=` for every fan of the unit, and shows unknown when
  per-gate fans disagree. `MMU_FAN` is per-unit and needs `UNIT=` once more than one unit is
  fitted; the unit's name from the `fans` entry is passed, and on a multi-unit machine each row's
  description is the unit's `display_name`. Per-gate `GATE=`, `SOURCE=` and `ON_TEMP`/`OFF_TEMP`
  have no control.

### Operations

Loads, unloads, tool changes, the eject of the loaded gate, the bypass, Reset, Recover and Cancel
are jobs of the filament engine (`include/ams_engine_backend.h`), one at a time
(`src/printer/ams_backend_happy_hare_jobs.cpp#plan_job_locked`). The first four show busy from the
moment they are sent, home an unhomed printer first without asking, are refused while printing, and
end in an error that stands when Klipper refuses them. The nozzle stays hot after a failure;
a success starts the delayed cooldown. Batch loads and parking a tool are not offered. What
is Happy Hare's own:

- **Refused before sending**: a load of an empty gate or of one that feeds no tool, an unload with
  nothing loaded, and bypass on while `filament_pos` is anything but unloaded or unknown.
- **Gate commands** (Select, Check, Preload, Mark Available, and Eject of a gate that is not loaded)
  are sent directly, not as jobs. Eject needs an idle system; Preload and the eject of the loaded
  gate also need no print.
- **Bypass** on is `MMU_SELECT_BYPASS` and needs an idle system; off is `MMU_HOME`.
- **Cancel** is `MMU_PAUSE`. It is not offered while a script of ours runs. On an operation that
  ended in an error it only dismisses the error, since `MMU_PAUSE` would raise a pause.

- `printer.mmu.action` goes Idle between the phases of one command, and homes, selects and checks
  inside it, so the last filament phase stands through those until the answer.
- Happy Hare answers *ok* to a command it ignores (paused, disabled, bypass selected). One that
  showed no action before its answer is reported as not started.
- Outside a print, a load that moved and then failed also answers *ok*, with the reason on the
  console only, so it reads as finished; the console line raises the fault.

### Drying

`MMU_HEATER` goes through the engine's dryer (`EngineDryer`), one cycle per unit; what Happy Hare
adds is in `src/printer/ams_backend_happy_hare_dryer.cpp`.

- **Start** is `MMU_HEATER DRY=1 TEMP= TIMER=`, plus `HUMIDITY=` on v4 when a target is set, and
  **stop** is `MMU_HEATER STOP=1`. Neither waits for an idle system or for a print to end.
- **On or off** is `drying_state`, one word per gate. A stop that is refused or never answered
  changes nothing, so the dryer still reads as on.
- **Time left** comes from the unit's entry in `drying` where Happy Hare publishes one, else from
  its console report, else from the cycle HelixScreen started, counted from when Klipper ran it.
- **Gates.** `GATES=` picks some of a unit's gates, on version 4 with a heater per gate.
  `ROTATE=1` turns their spools; from 4.2 also the spools of empty gates on a shared heater. A stop can name gates; the rest keep drying.
- **A new temperature** (`MMU_HEATER TEMP=`) switches on every heater it names and no timer ends
  that. It is refused when `drying_state` shows no gate of the unit drying or queued, and on v4 with
  a heater per gate it names only those gates. A new length needs a stop and a start.

### Reset vs Recover

- **Reset** (`reset()`) sends `MMU_HOME` to home the selector. It needs an idle system, and the
  button reads **Home**.
  It is not state-only: bare `MMU_HOME` carries no `FORCE_UNLOAD`, and Happy Hare's selector
  `home()` runs its unload sequence whenever `filament_pos` is not `UNLOADED` before homing.
  Happy Hare's own `check_if_printing()` guard is on `MMU_PRELOAD` alone, so the firmware
  accepts this mid-print. Happy Hare is therefore the one backend answering
  `reset_moves_filament()` true, which is what lets the AMS sidebar gray its Reset button
  while a job owns the machine (`include/filament_op_slot_resolver.h#compute_machine_op_gating`).
- **Recover** (`recover()`) sends `MMU_RECOVER` to attempt error recovery without full re-homing.
- **Recover with state** (`recover_with_state(request)`) is what the Recover buttons in Device
  Operations and the selector menu open: `AmsRecoverStateModal` asks for the true gate (or
  bypass), pre-filled from live state, and the filament position, which starts at "Detect
  automatically". `AmsBackendHappyHare::build_recover_command()` names only what the user
  set: "Keep current" omits `GATE`, `BYPASS=1` replaces it (HH forces tool and gate to
  bypass), and "Detect automatically" omits `LOADED` so HH reads its sensors. It never names
  `TOOL`: HH's tool branch remaps the tool onto the gate and rewrites the gate's status, and
  with `LOADED=0` wipes that gate's material, color and spool id. Tool remapping is the tool
  map's job. The error popup's Recover action is bare `MMU_RECOVER`: our loaded flag reads
  false for every position HH reports as Unknown, so asserting it would tell HH "unloaded"
  about filament stuck mid-bowden.
- **Clear fault** (`clear_fault(slot_index)`) is a third, gate-scoped door onto the same command.
  It dismisses a failure of ours as the engine's `clear_fault()` does, then `slot_index >= 0` sends
  `MMU_RECOVER GATE=<n>`, and `slot_index < 0` (what the sidebar's Reset passes when no gate is
  selected or on bypass) drops the parameter and sends bare `MMU_RECOVER`, re-syncing the whole
  selector.

---

### The pause dialog

Happy Hare raises its own Mainsail/Fluidd pause dialog for a fault the recovery popup also
shows, so `duplicates_firmware_prompt()` claims it by title and the presenter
(`src/ui/notify/recovery_modal_presenter.cpp#present`) closes it. Print-start macros can add
buttons to that dialog (`MMU_ERROR_DIALOG BUTTONS=` on development builds, 59234df5; the v4.2
dialog, f5f251f4, adds ABORT); a prompt carrying any button other than `RESUME`, `MMU_UNLOCK` or
`CANCEL_PRINT` (`firmware_prompt_button_is_own()`) is left up, since closing it would take that
action away.

---

Part of the filament system - see [FILAMENT_MANAGEMENT.md](FILAMENT_MANAGEMENT.md) for the shared architecture, slot metadata, and endless spool model.

### Next spool and TD-1

`MMU_GATE_MAP NEXT_SPOOLID=<id>` assigns a Spoolman spool to whichever gate loads next;
`NEXT_SPOOLID=0` cancels it. Happy Hare refuses it in Spoolman pull mode, so the Spoolman
menu's Use for Next Load is disabled there with that reason (`next_spool_refusal()`).
`pending_spool_id` is the spool waiting; 4.3 adds `pending_spool_id_timeout`, the reactor
time it lapses, which the clock anchor turns into `AmsSystemInfo::pending_spool_expires_at`
for the sidebar's countdown. Both go through `helix::INextSpoolAssign`
(`include/ams_next_spool.h`), which AFC also implements.

`gate_td` (float or null) and `gate_td1_color` (`RRGGBB`, `""` when unmeasured) are a TD-1
scan per gate. They fill `SlotInfo::scanned_td` and `scanned_color_rgb`, never `color_rgb`;
the spool editor's Measured row shows them and stages the color on a tap. `MMU_TD1 GATE=n
SET_COLOR=1` is Happy Hare's own adopt command and is not sent.
