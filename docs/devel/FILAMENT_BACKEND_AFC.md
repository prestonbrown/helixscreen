# AFC (Armored Turtle / Box Turtle) Filament Backend

AFC-Klipper-Add-On drives Box Turtle, OpenAMS, and Toolchanger hardware, mixable within
one installation. Topology is per unit - `PathTopology::HUB` when a unit's lanes share one
extruder, `PARALLEL` when each lane feeds its own toolhead - inferred from the unit's extruder
count. Box Turtle and OpenAMS units carry 4 lanes each; the roster comes from the unit objects.

## AFC (Armored Turtle / Box Turtle)

AFC-Klipper-Add-On supports multiple hardware types (Box Turtle, OpenAMS) with different topologies. A single AFC installation can mix hardware types — e.g., a Box Turtle feeding 4 toolheads alongside two OpenAMS units each feeding 1 toolhead.

### Hardware Types and Klipper Objects

AFC hardware types register as different Klipper object prefixes:

| Hardware | Klipper Object Prefix | Lane Object | Hub Object | Topology |
|----------|----------------------|-------------|------------|----------|
| Box Turtle | `AFC_BoxTurtle {name}` | `AFC_stepper lane{N}` | `AFC_hub {name}` or none | HUB (standard) or PARALLEL (toolchanger) |
| OpenAMS | `AFC_OpenAMS {name}` | `AFC_lane lane{N}` | `AFC_hub Hub_{N}` | HUB (always) |
| Toolchanger | `AFC_Toolchanger {name}` | — | — | Container only |
| ACE / ACE 2 (Anycubic ACE Pro) | `AFC_ACE {name}` / `AFC_ACE2 {name}` | `AFC_lane lane{N}` | `AFC_hub {name}` | From the unit's lanes and extruders |
| CFS (Creality) | `AFC_CFS {name}` | `AFC_lane lane{N}` | `AFC_hub {name}` | From the unit's lanes and extruders |
| HTLF, ViViD, Claymore | `AFC_HTLF {name}`, `AFC_vivid {name}`, `AFC_Claymore {name}` | `AFC_lane lane{N}` (the unit's own drive and selector are `AFC_stepper`) | `AFC_hub {name}` | From the unit's lanes and extruders |
| NightOwl, QuattroBox, EMU | `AFC_NightOwl {name}`, `AFC_QuattroBox {name}`, `AFC_EMU {name}` | `AFC_stepper lane{N}` | `AFC_hub {name}` | From the unit's lanes and extruders |
| Elegoo CANVAS (COSMOS's AFC fork) | `AFC_canvas CANVAS_1` | `AFC_canvas_lane CANVAS_{N}`, also `AFC_lane` and `AFC_stepper` | `AFC_hub toolhead_4way_hub` | HUB; see [Elegoo CANVAS](#elegoo-canvas-afc_canvas-name) |

The rows after Toolchanger are read from the unit templates on AFC's DEV branch; ACE, ACE 2
and CFS are not in v1.2.0. HelixScreen needs no per-type code for them: every AFC object that
is not a lane, hub, buffer, extruder, LED or filament switch is subscribed as a unit and read for its `lanes`,
`extruders`, `hubs` and `buffers` arrays (`src/printer/ams_backend_afc.cpp#"required_status_objects(const std::vector<std::string>& afc_objects)"`).

**Critical: OpenAMS uses `AFC_lane`, not `AFC_stepper`.** Both have the same JSON schema and are parsed through the same `apply_lane_status()` function. We subscribe to both object types.

### Unit Object Structure (Real Production Data)

Each unit-type object provides lane/extruder/hub/buffer membership. This data comes from Klipper, not from individual lane queries.

**Box Turtle in toolchanger mode** (`AFC_BoxTurtle Turtle_1`):
```json
{
    "lanes": ["lane0", "lane1", "lane2", "lane3"],
    "extruders": ["extruder", "extruder1", "extruder2", "extruder3"],
    "hubs": [],
    "buffers": ["TN", "TN1", "TN2", "TN3"]
}
```
- 4 extruders → PARALLEL topology (each lane feeds its own toolhead)
- No hubs (lanes use `hub: "direct_load"` — direct connection to extruder)
- TurtleNeck buffers per lane

**OpenAMS** (`AFC_OpenAMS AMS_1`):
```json
{
    "lanes": ["lane4", "lane5", "lane6", "lane7"],
    "extruders": ["extruder4"],
    "hubs": ["Hub_1", "Hub_2", "Hub_3", "Hub_4"],
    "buffers": []
}
```
- 1 extruder → HUB topology (all 4 lanes converge to 1 toolhead)
- Per-lane hubs: each lane has its own hub (Hub_1 for lane4, Hub_2 for lane5, etc.)
- Hub names do NOT match unit names (Hub_1 ≠ AMS_1)
- No buffers (no TurtleNeck needed)

### Topology Determination

AFC topology is inferred from the extruder count per unit:
- **1 extruder** → `PathTopology::HUB` (all lanes merge to one toolhead)
- **N extruders (N == lane count)** → `PathTopology::PARALLEL` (1:1 lane-to-tool mapping)

This is stored per-unit in `unit_topologies_[]` and queried via `get_unit_topology(unit_index)`.

`get_topology()` reduces those units to the one answer the filament path canvas renders from:
the units' shared topology where they agree, `MIXED` where they do not, and `HUB` before any
unit object has been parsed (lane-only frames arrive first, and the object-format unit path
never populates the roster). A single Box Turtle in toolchanger mode therefore reports
`PARALLEL` system-wide and draws four toolheads rather than one nozzle behind a hub.

### Units that join at runtime

`AFC.units` can grow while Klipper runs: BridgeBox keeps pooled spare bays (an
`AFC_BambuAMS` object and its `AFC_lane` objects from startup, in neither `AFC.units` nor
`AFC.lanes`) and fills one when a unit is plugged in. A lane no unit lists is not a slot,
so a spare's lanes stay off screen until its unit claims them. When `AFC.units` changes,
each unit keeps the lanes, extruders, hubs and buffers its object last sent, since
Moonraker never resends an unchanged object. A unit that joins, or a unit object that
brings in new lanes, makes `schedule_roster_refresh_locked()` query every AFC object once
the frame is done: the joined unit's object may have landed before `AFC.units` named it,
and its lanes' state before they were slots.

**A lane keeps its slot number while the app is connected.** Edits, waiting loads and open
dialogs hold slot numbers, so `reorganize_slots()` never moves a lane once the numbers are set.

- Until AFC has listed its units and every one of them has sent its lanes, the numbers are
  provisional: one slot per discovered lane, spares included. That first complete list sets
  them, units ordered by their lowest lane number (`lane_order_`). An empty `units` beside an
  empty `lanes` counts too: no slots.
- A unit that joins later goes after the existing ones, wherever its lanes would sort.
- A unit that leaves keeps its slots and is marked `AmsUnit::absent`, as a missing CFS box is:
  its bays read EMPTY, carry no tool, and take no commands. Back again, it has its old numbers.
  AFC wipes a released lane's spool; those frames are skipped (`lane_released_locked()`), so
  they are not read as an eject.
- The next connect, or a Klipper restart (`AmsBackendAfc::on_klipper_restarted`), numbers the
  slots anew from the units' lists, in lane order. So a unit or lane removed from the config
  goes away at the restart that applies the change.
- Only a lane that moves to another unit, or a unit other than the last that gains lanes, still
  numbers the slots anew. BridgeBox does neither: a bay's lanes are fixed.

### The `map` Field Problem

AFC assigns each lane a virtual tool number via the `map` field (e.g., `"T4"`). **For HUB units, AFC gives each lane a unique map value even though all lanes physically feed the same extruder.**

Real production data from a 6-toolhead mixed system:

| Lane | Unit | Hub | Extruder | map | Physical Tool |
|------|------|-----|----------|-----|---------------|
| lane0 | Turtle_1 | direct_load | extruder | T0 | T0 |
| lane1 | Turtle_1 | direct_load | extruder1 | T1 | T1 |
| lane2 | Turtle_1 | direct_load | extruder2 | T2 | T2 |
| lane3 | Turtle_1 | direct_load | extruder3 | T3 | T3 |
| lane4 | AMS_1 | Hub_1 | extruder4 | T4 | T4 |
| lane5 | AMS_1 | Hub_2 | extruder4 | T5 | **T4** (same physical nozzle) |
| lane6 | AMS_1 | Hub_3 | extruder4 | T6 | **T4** (same physical nozzle) |
| lane7 | AMS_1 | Hub_4 | extruder4 | T7 | **T4** (same physical nozzle) |
| lane8 | AMS_2 | Hub_5 | extruder5 | T8 | T5 |
| lane9 | AMS_2 | Hub_6 | extruder5 | T9 | **T5** (same physical nozzle) |
| lane10 | AMS_2 | Hub_7 | extruder5 | T10 | **T5** (same physical nozzle) |
| lane11 | AMS_2 | Hub_8 | extruder5 | T11 | **T5** (same physical nozzle) |

**The `map` field represents virtual tool numbers for AFC's internal routing, not physical toolheads.** The UI must use topology to determine physical tool count for drawing nozzles:
- PARALLEL: `tool_count = max_tool - min_tool + 1` (each map value = different nozzle)
- HUB: `tool_count = 1` (all map values = same nozzle)

**A lane can carry several tools** (AFC's virtual-tools firmware). `map` then lists them and
`current_map` names the one in use. The slot resolves tool changes through one of them, the
`current_map` tool, else the lowest listed, and keeps the whole list in `SlotInfo::lane_tools`
for display (`src/printer/ams_backend_afc_status.cpp#apply_lane_status`).

**Multiple tool mapping refuses remaps here.** AFC's `enable_multiple_mapping` (turned on
with `AFC_ENABLE_MULTIPLE_MAPPING`, published as the `multiple_tool_mapping` value on the
`AFC` object) changes `SET_MAP`: it removes the tool from the lane that had it and adds it
to the target lane, leaving the target's own tools and `current_map` in place (`cmd_SET_MAP` in
AFC_spool.py on AFC's DEV branch). The target lane then keeps showing its old tool, so
the edit looks like it did nothing. While the value is true,
`AmsBackendAfc::can_set_tool_mapping_locked()` refuses every remap with a reason, the lane
editor's Assigned Tool row reads disabled with that reason
(`src/ui/filament/ui_ams_lane_settings.cpp#tool_row_refusal`), and a slot edit sends no `SET_MAP`.
The tool is never moved on the user's behalf: `AFC_REMOVE_MAPPING` deletes the tool's
`T` macro from Klipper.

### Hub Sensor Propagation

Standard Box Turtle: hub name matches unit name (e.g., hub "Turtle_1" for unit "Turtle_1"), so `hub_name == unit.name` works.

OpenAMS: hub names are per-lane (Hub_1, Hub_2, ..., Hub_8) and do NOT match the unit name (AMS_1, AMS_2). Hub sensor state must be propagated by looking up which unit owns the hub via the `unit_infos_` hub membership lists.

The code uses a two-strategy approach:
1. Check `unit_infos_[].hubs` to find the parent unit (handles OpenAMS)
2. Fallback: direct `hub_name == unit.name` match (handles standard Box Turtle)

If ANY hub in a unit is triggered, `unit.hub_sensor_triggered = true`.

### AFC Lane Status Values

Status values observed in production and their mapping to `SlotStatus`:

| AFC Status | `tool_loaded` | Meaning | SlotStatus |
|------------|---------------|---------|------------|
| `"Tooled"` | any | Actively loaded in toolhead (OpenAMS) | LOADED |
| `"Loaded"` | true | Filament loaded to toolhead | LOADED |
| `"Loaded"` | false | Filament loaded to hub (not toolhead) | AVAILABLE |
| `"Tool Loaded"` | any | Filament past the pre-extruder sensor | LOADED |
| `"None"` | false | No filament, no sensors | EMPTY |
| `"Error"` | false | Lane error, reported separately as a SlotError | AVAILABLE with prep or load set, else EMPTY |
| `""` (empty) | false | No data yet | EMPTY |

**Critical**: AFC's `"Loaded"` status means hub-loaded, NOT toolhead-loaded. The `tool_loaded` boolean is the authoritative indicator of toolhead presence. Only `tool_loaded: true`, `"Tooled"` or `"Tool Loaded"` maps to `SlotStatus::LOADED`. The `"Loaded"` status string alone (with `tool_loaded: false`) maps to `AVAILABLE`.

### Lane motion outside a load

`SlotInfo::motion` is a lane whose filament the unit moves on its own, outside a full load or
unload. `afc::lane_drive()` reads it from the lane and `lane_motion_for()` (ams_types.h) drops
it on a lane that holds no filament:

| Signal | Units | Drive |
|--------|-------|-------|
| status `HUB Loading` | lane-motor units (`AFC_stepper` lanes: Box Turtle and the like) | toward the hub |
| status `Ejecting` (`LANE_UNLOAD`) | all | back toward the unit |
| `prep` rising while `load` stays false, under 20 s (`kPrepStagingWindow`), status not `Error` | lane-motor units | toward the hub: AFC's prep callback stages the spool to the hub inlet (`prep_load`) and publishes no status while it does |
| `ace_action` on the lane's slot (below) | ACE | either way |

The `prep` inference is the only signal a Box Turtle gives for auto-prep; a one-shot timer
re-reads the lanes when the window closes, so a spool that never reaches the load sensor stops
moving there.

### Other AFC Lane Fields

Fields present in production `AFC_lane` data but not in `AFC_stepper`:
- `buffer: null` and `buffer_status: null` (OpenAMS has no buffers)
- `dist_hub: 60` (OpenAMS, short distance) vs `1940-2230` (Box Turtle, long bowden)
- `td1_td`, `td1_color`, `td1_scan_time` — the TD-1 inline scanner. `td1_color` lands on `SlotInfo::scanned_color_rgb`, never on `color_rgb` and never in `tag_reading()`: the spool editor's Measured row offers it (Use Measured Color)

### Detection

Klipper object `AFC` in `printer.objects.list` sets `AmsType::AFC`. Lane names come from `AFC_stepper lane*` and `AFC_lane lane*` objects, hub names from `AFC_hub *` objects. Unit-type objects (`AFC_BoxTurtle`, `AFC_OpenAMS`) provide the lane/extruder/hub/buffer membership that determines per-unit topology.

**The sensors AFC owns.** `AmsBackendAfc::owns_filament_sensor()` claims every filament sensor AFC
registers, so none of them is offered as a standalone runout switch in sensor settings or the
setup wizard: the bare `tool_start` / `tool_end`, `quiet_mode`, each lane's `<lane>_prep`,
`<lane>_load` and `<lane>_selector`, each hub's `<hub>_Hub`, each buffer's `<buffer>_expanded` /
`<buffer>_compressed`, every `*_home_pin`, and each `[AFC_extruder <name>]`'s `<name>_tool_start` /
`<name>_tool_end`. On a CANVAS whose config has removed the stock `filament_sensor` switch or `filament_motion` sensor (COSMOS's `canvas.cfg` removes both), it also claims that name.
The per-extruder names are matched against `PrinterDiscovery::afc_extruder_names()`, collected
from the `AFC_extruder <name>` objects. Claiming them is a safety matter, not tidiness: AFC DEV's
`pin_tool_start: virtual` sensor is a software switch whose `ENABLE` sets AFC's toolhead load
state, so toggling it from our sensor UI would mark a tool loaded or unloaded.

### Data Sources

AFC state comes from multiple Klipper objects. Each is read by a pure parser in
`include/afc_status_parse.h` (`afc::parse_state`, `afc::parse_lane_status`,
`afc::parse_lane_data`, `afc::parse_buffer`, ...) into a struct whose fields are
`std::optional`, or `afc::Clearable` where AFC publishes null as a deliberate clear;
`AmsBackendAfc::apply_*` overlays the result under its lock. Both lane surfaces
(`AFC_stepper` and the `lane_data` namespace) read spool identity through one
reader, `afc::read_lane_identity`, and apply it through one step,
`AmsBackendAfc::apply_lane_identity`.

**Per-lane state** (`AFC_stepper lane{N}` or `AFC_lane lane{N}`):

| Field | Type | Description |
|-------|------|-------------|
| `prep` | bool | Prep sensor triggered |
| `load` | bool | Load sensor triggered (AFC calls this `raw_load_state` internally) |
| `loaded_to_hub` | bool | **DO NOT USE — see "Fields that do not mean what they say"** |
| `tool_loaded` | bool | Filament loaded to toolhead |
| `status` | string | "Loaded", "Tooled", "Tool Loaded", "None", "Error" |
| `color` | string | Filament color hex (`#RRGGBB`) |
| `material` | string | Material type from Spoolman |
| `spool_id` | int | Spoolman spool ID |
| `weight` | float | Remaining weight in grams |
| `buffer_status` | string | What the buffer's motor is doing: "Advancing" (buffer expanded), "Trailing" (buffer compressed) |
| `filament_status` | string | Readiness (e.g., "Ready", "Not Ready") |
| `dist_hub` | float | Distance to hub in mm |

**Hub state** (`AFC_hub {name}`):

| Field | Type | Description |
|-------|------|-------------|
| `state` | bool | Hub sensor triggered. **One sensor per UNIT, shared by every lane on it** — it cannot say whose filament tripped it. Trustworthy, unlike `loaded_to_hub`. |
| `afc_bowden_length` | float | Bowden tube length from hub to toolhead (mm) |

**Extruder state** (`AFC_extruder extruder`):

| Field | Type | Description |
|-------|------|-------------|
| `tool_start_status` | bool | Toolhead entry sensor |
| `tool_end_status` | bool | Toolhead exit/nozzle sensor |
| `lane_loaded` | string | Currently loaded lane name |

**Global state** (`AFC`):

| Field | Type | Description |
|-------|------|-------------|
| `current_lane` | string | `AFC.current_loading`: the lane a load or unload is working (or null). Set at the top of TOOL_LOAD / TOOL_UNLOAD and cleared only on success, so a failed load leaves it set. Feeds recovery attribution only, never "loaded". Null after a crash-interrupted toolchange — see below. |
| `current_load` | string | `AFC.current`: the lane seated in the toolhead (or null). The sole source of `current_slot`, `current_tool` and `filament_loaded`. |
| `current_state` | string | "Idle", "Loading", "Unloading", "Error", etc. |
| `error_state` | bool | **Not the error signal.** Measured `false` for an entire session while an error was queued. Use `message.type == "error"`. |
| `message` | object | `{message, type}` — **the HEAD of a FIFO queue, not a scalar.** See below. |
| `lanes[]` | string[] | List of lane names |
| `quiet_mode` | bool | Quiet mode state |
| `led_state` | bool | LED strip on/off |

**Statistics** (Moonraker database namespace `afc_stats`, no push): AFC writes it as it
works, so `refresh_statistics()` fetches the whole namespace when the backend starts, when the
Statistics screen opens, after a blade reset and once when each print ends. `afc::read_statistics()`
(`include/afc_statistics.h`) reads:

- per extruder, `<extruder>.cut.cut_total_since_changed`: the blade counter, limit
  `[AFC] tool_cut_threshold` (default 10000) from `configfile.settings`, approaching from
  1000 cuts before it and over at it, as AFC warns. **Reset** sends
  `AFC_CHANGE_BLADE EXTRUDER=<extruder>`. AFC answers before its database writer thread
  stores the zero, so the counter reads 0 at once and stays there until a fetch reads
  less than the count it cleared (`afc::hold_pending_resets`);
- toolchange counts: `extruder.change_count.{total, tool_load, tool_unload}` for the first
  extruder, `<extruder>.cut.{total, ...}` for the others (AFC_extruder.py files them there),
  the top-level `cut` / `toolchange_count` on an AFC that has not moved them yet;
- `error_stats.{changes_without_error, total_load_errors, total_unload_errors}`;
- `average_time.{tool_load, tool_unload, tool_change}`: running totals averaged over their
  counts when `new_average_calc` is 1, running averages otherwise;
- `<lane>.load_count` per lane.

eSpooler motor runtime (`<espooler>.n20_runtime_fwd/rwd`) is not read.

### Lane identity and edits

AFC holds a lane's spool id, material, color, weight, temps, vendor and name, and writes
`lane_data` itself (it deletes and republishes the namespace at every boot), so HelixScreen never
writes `lane_data` on AFC. The lane shows what AFC reports (`AFC_stepper` / `AFC_lane`, plus the
`lane_data` snapshot), filed as the lane's `Firmware` source.

- **Edits** (`AmsBackendAfc::apply_user_edit`) go to AFC as `SET_SPOOL_ID` (first: both of AFC's
  `set_spoolID()` branches rewrite the lane), `SET_COLOR`, `SET_MATERIAL`, `SET_WEIGHT` and
  `SET_MAP`, plus `AFC_SET_SPOOL_TEMP` and `SET_FILAMENT_INFO` on an unlinked lane when AFC
  registers them ([Lane temperatures, vendor and filament name](#lane-temperatures-vendor-and-filament-name)).
  They go out as one script, and a refusal takes the whole edit back on our side, the tool mapping
  included. A command AFC itself rejects still answers OK, and then only the echo tells. An edit
  Klipper has not answered by the timeout is kept. What HelixScreen records itself (the extras
  below) is saved at once and put back on a refusal: only a backend that owns the public
  `lane_data` record waits for the answer (`AmsEngineBackend::hold_record_save_locked`).
- **Vendor and filament name** are held by AFC itself on DEV, which has
  `SET_FILAMENT_INFO LANE=<lane> VENDOR=<vendor> NAME=<name>` (AFC #893) and keeps them across
  restarts; a Spoolman-linked lane takes both from Spoolman. On v1.2.0, and for a value
  `SET_FILAMENT_INFO` cannot carry, they stay in HelixScreen's record below.
- **Orca filament id** goes out as `SET_FILAMENT_ID LANE=<lane> FILAMENT_ID=<id>` only when AFC
  registers that command (`printer.gcode.help`); no AFC release has it today. The id is the linked
  spool's `orca_filament_id`, else the catalog product's; a family's Generic preset is never sent.
  It goes out when the edit changes it, and again after a spool fetch or unlink rewrites the lane;
  an empty id clears it. HelixScreen never writes `lane_data`: AFC publishes the id itself.
- **Fields AFC cannot hold** (color name, catalog pick, total weight, and the vendor and name
  above where AFC cannot take them) go to HelixScreen's extras namespace
  `helix-screen-afc-overrides`, one record per lane name (`docs/devel/FILAMENT_SLOT_METADATA.md`),
  read by the same 10 s poll as every lane record; a spool id,
  material or color found there is ignored.
- **No Spoolman on AFC** (its status `spoolman` is `false` or null): `SET_SPOOL_ID` does nothing
  and still answers OK (in AFC's AFC_spool.py, cmd_SET_SPOOL_ID runs only with Spoolman configured), so a
  link is refused in the editor ("AFC has no Spoolman. Set it up in Moonraker, then restart Klipper") before anything is sent. With
  Spoolman, AFC also answers OK on a bad id or lane, so the echo, not the reply, is the success.
- **An unlink** is `SET_SPOOL_ID LANE=x SPOOL_ID=` (empty). A lane with `remember_spool` keeps
  its id through it (prestonbrown/helixscreen#1717); the lane then shows the id AFC still holds
  once the pending unlink times out.
- **Vendor** reads `spool_vendor` (get_status) or `vendor_name` (`lane_data`). An empty value is
  AFC stating no vendor and clears the brand; a missing key leaves it.

### Fields that do not mean what they say

Established by measurement on a live BoxTurtle (2026-07-27) and by reading
`AFC-Klipper-Add-On` v1.2.0. Every one of these cost real debugging time; do not re-derive them.

**`AFC_stepper.<lane>.loaded_to_hub` is latched and inert.** It is set once at prep and never
updated. On a 4-lane unit it reads `true` on **all four lanes simultaneously** while the shared
hub sensor reads clear — physically impossible for one hub. It does not change when filament
actually transits the hub. Verified by pushing a lane 250 mm past the hub and retracting it:
`AFC_hub.state` tracked the move exactly, `loaded_to_hub` never moved.

*Use `AFC_hub.<hub>.state` for hub occupancy.* Resolve a lane's hub through the per-lane `hub`
field (`"Turtle_1"`, or the literal `"direct"` meaning no hub in that lane's path).

**`AFC.message` is a FIFO queue head.** Each `AFC_CLEAR_MESSAGE` pops exactly one entry;
Klipper's own help string reads *"clear error and warning message from AFC message queue"*. A
new error raised while an older one is unacknowledged is enqueued **behind** it and cannot
display until the earlier entry is popped. Observed depth 4 during one real failure, with a
slicer-deprecation warning at the head hiding the actionable load error behind it. Clearing an
already-empty queue is a harmless no-op.

*The queue only ever grows on its own.* One entry per `AFC_logger.error()` / `.warning()`
call — **not** one per line; the per-line loop in AFC_logger.py writes the log file, and the
`message_queue.append((message, ...))` that follows it sits outside that loop, so a five-line
`TOOL_LOAD` diagnostic is a single entry carrying embedded newlines. Nothing pops entries
implicitly: `reset_failure()` (AFC_error.py) and `AFC_RESUME` both leave `message_queue`
untouched, so entries accumulate across a whole session and anything left behind resurfaces as
the next session's stale error. (Verified against the add-on source on a live BoxTurtle,
2026-07-29.)

*The stale head must not re-toast on every HelixScreen start.* Because the latch survives our
restarts and a fresh process has no prior text to dedup against, the backend seeds its error
dedup from `AfcMessageDedup` (`include/system/afc_message_dedup.h`): the last error text a previous
session surfaced, persisted in the config dir. An unchanged text raises no toast and no
`kEventError`; a text the store has never seen — including a live, non-pausing fault enqueued
by `AFC_logger.error()` with `error_state` still false — toasts normally. The seed clears with
the message field, so a recurrence toasts again.

*A single clear is not enough.* `AmsBackendAfc::clear_fault()` drains **until the queue reports
empty**, bounded by a wall-clock deadline and by `kMessageDrainMaxClears` as a runaway guard
(not as the expected stopping point); see `message_drain_budget_` / `message_drain_deadline_`.

**`AFC.error_state` is not the *detection* signal.** It stayed `false` for a whole session while
`message` held an error, so `message.type == "error"` is what tells you a fault exists. But
`error_state_` is far from inert: besides `error_segment_` and the `classify_error` catch-all, it
is the entire gate on `AmsBackendAfc::current_error()`, which returns `nullopt` unless it is set.
That is the whole status-driven fault channel for AFC; see
§ [Two error channels](FILAMENT_MANAGEMENT.md#two-error-channels).

**The hub sensor cannot attribute a strand to a lane.** One sensor per unit, shared. When a
strand is stuck past the hub, every lane on that unit looks identical — during a live failure
lanes 1 and 4 both read `prep=True load=True loaded_to_hub=True` and only lane 4's filament was
actually in the hub. `AFC.current_lane` is the only attribution signal, and it is null after a
Klipper crash mid-toolchange. **Software cannot determine this from sensors.** See
`active_load_lane_` and `can_recover_lane_position()`.

This is not a signal that is merely unwired. It does not exist. The full measured state during
that failure:

```
lane1  prep=True  load=True  loaded_to_hub=True
lane4  prep=True  load=True  loaded_to_hub=True
AFC_hub Turtle_1.state = True   (one sensor, shared by all four lanes)
AFC.current_lane = None
```

Console history pointed at lanes 1 and 2. The answer was lane 4, and only looking at the machine
established it. Anything that claims to pick the stranded lane out of sensor data is guessing,
and it will be wrong three times in four on a 4-lane unit.

**A failed `AFC_LANE_RESET` names the wrong lane, it does not report a failure.**
`cmd_AFC_LANE_RESET` retracts the named lane until the hub clears, bailing if *that lane's* own
switch opens first:

```
"'{lane}' failed to reset to hub, load switch became false during reset"   → wrong lane
"'{lane}' failed to reset to hub, prep switch became false during reset"   → wrong lane
"'{lane}' failed to reset to hub"  (no switch named)                       → nothing owns it
```

The first two also mean **that lane has now been retracted past its own switch** and will fail
its next load with "LOAD TRIGGER NOT TRIGGERED" until advanced forward again. The third means
the retract ran the full bowden without clearing — most likely a snapped fragment in the hub,
which no lane reset can ever clear.

**A wrong lane guess is destructive, not free.** The retract loop runs until *that lane's* own
switch opens, so the guess always ends with the lane pulled back behind its load sensor. In the
observed instance a guess at lane 1 left it `load=False`; a forward lane move of 20 mm restored
the switch (driven that night through BoxTurtle's `BT_LANE_MOVE` wrapper; the portable command
is `LANE_MOVE`), after which `T0` loaded normally. Until that forward move the lane is unusable,
and tapping the lane reset again only drags it further back.

*Automatic sequential retry is therefore rejected, deliberately.* Walking the roster on the
user's behalf leaves every lane it eliminates de-seated: four lanes tried, three working lanes
broken, to reach an answer a person standing at the machine can read off it directly. Do not add
it later as a convenience. The only defensible way to spend a guess is one at a time, with the
resulting de-seat undone before the next.

**When every lane on a hub has been eliminated, the hub holds a broken fragment.** Each
wrong-lane diagnostic rules out one candidate. Once the whole roster routed to that hub has
returned it, nothing on that unit owns the obstruction, no lane reset can ever clear it, and it
comes out by hand. AFC reaches the same conclusion on the load path: AFC.py raises *"Hub not
clear when trying to load. Please check that hub does not contain broken filament and is
clear"*. This case is not exotic; it occurred twice in one evening on the `.112` rig. A recovery
flow modeled only on "which lane is it" never terminates here.

**`AFC_LANE_RESET`'s toolhead guard does not actually stop it.** In v1.2.0 (`a06f14d`) the
hub-clear guard has a `return`; the toolhead guard does not:

```python
if not CUR_HUB.state:
    ...AFC_error("Hub is already clear while trying to reset '{lane}'")
    return                                  # returns

if (tool_load := self.get_current_lane_obj()) is not None:
    ...AFC_error("Toolhead is loaded with '{name}'...")
                                            # NO return — falls through and moves filament
```

So AFC logs the refusal and then retracts the lane anyway, while the extruder still grips the
filament. Reported as [AFCProject/AFC-Klipper-Add-On#803](https://github.com/AFCProject/AFC-Klipper-Add-On/issues/803)
and fixed on AFC's DEV branch by AFC #814 (`6437efb`), which returns after the toolhead
refusal. v1.2.0, the latest release, still falls through.

*`can_recover_lane_position()`'s `filament_loaded` check is therefore load-bearing safety for
every v1.2.0 install, not a politeness mirror of an upstream guard.* Do not remove it as
redundant.

**`lane_data`'s `weight` is never read.** v1.1.x does not send it. v1.2.0 sends a stale one:
`SET_WEIGHT` updates the lane without publishing it, and a cleared lane keeps its old weight there.
Later AFC (AFCProject/AFC-Klipper-Add-On#805) sends a good one that looks just the same, and no
version it reports can tell them apart. `AFC_stepper` has the live `weight` on every version.

**No reported version can be trusted.** `AFC_VERSION` is bumped by hand and stood at 1.1.37 through
the whole v1.2.0 release, and AFC stopped writing the `afc-install` namespace in its #451, so a value
there is as old as the install. Capabilities are detected from the data and from `printer.gcode.help`.

**`AFC_LANE_RESET` starts with a 50 mm retract** (its `DISTANCE` default) and tests the lane's load
switch only after it. On a lane already behind its switch, which is how a failed reset leaves it, every
further try drags the filament out of its gears (#1187). So a lane is offered only with that switch
triggered.

**A filament swap resets lane identity when `remember_spool` is false.** AFC re-applies
`[afc] default_material_type` and `full_weight`, discarding material, color and weight. Lanes
carrying a Spoolman `spool_id` survive; lanes without one silently revert. HelixScreen follows
AFC: a lane whose `remember_spool` is `false` that empties drops HelixScreen's extras record and
lane sources too (`forget_lane_spool_locked`), and the Keep Spool Info switch writes
`AFC_SET_REMEMBER_SPOOL`. Turning `remember_spool` off with `AFC_SET_REMEMBER_SPOOL` also wipes
the identity of a lane that is unloaded at that moment, not only at its next swap.

**Moonraker database** (AFC namespace, `lane_data` key -- v1.0.32+; outer keys
are `T(n)` per mapping on the virtual-tools firmware, `laneN` before):

```json
{
  "T0": {"color": "FF0000", "material": "PLA", "loaded": false},
  "T1": {"color": "00FF00", "material": "PETG", "loaded": true}
}
```

### Operations

Planned in `src/printer/ams_backend_afc_jobs.cpp#plan_job_locked` and run by `AmsEngineBackend`.
Load, unload, tool change and park home an unhomed printer first (see Homing delegation below)
and are refused while AFC or another command of ours is busy, and while printing.

| Operation | Sent | Refused or not offered |
|-----------|------|------------------------|
| Load | `CHANGE_TOOL LANE=<lane>` | Lane empty; bypass on |
| Unload | `TOOL_UNLOAD`, or `TOOL_UNLOAD LANE=<lane>` for a named lane | Nothing loaded |
| Tool change | `T<n>`; on a toolchanger `AFC_SELECT_TOOL TOOL=<extruder>`, which mounts without loading | Tool not registered; bypass on, except on a toolchanger |
| Park the tool | `AFC_UNSELECT_TOOL` | Toolchanger units only; no tool mounted; also refused while paused |
| Eject a lane | `LANE_UNLOAD LANE=<lane>`, without homing. Several wait their turn and go out one at a time | Busy or printing |
| Recover, Reset | `AFC_RESET`, AFC's lane picker | Reset while busy. Recover is not |
| Reset a lane | `AFC_LANE_RESET LANE=<lane>` | Busy; hub not triggered |
| Cancel | `RESET_FAILURE`. It also drops the ejects still waiting | Not offered while a script of ours runs. With nothing under way it sends nothing |
| Bypass on, off | `SET_FILAMENT_SENSOR SENSOR=<bypass sensor> ENABLE=1`, `0` | On: busy, or filament in the toolhead. Off: a strand the toolhead sensor sees |

Selecting a lane without loading it, and loading or unloading several heads at once, are not
offered. A command Klipper refuses shows as an error with Klipper's words until the next
operation, a Recover or Reset that ran, or a fault clear. AFC reports most of its own failures
in `message` and answers OK, so those come from AFC's status. A command with no answer at its
timeout is waited out with `M400`, then dropped without an error. An action AFC goes on
reporting past its budget turns into an error: 5 minutes for selecting or heating, 4 for
purging, 3 for loading or unloading, 2 for the rest (`AmsBackendAfc::action_budget`).

### Tool change hold

One `CHANGE_TOOL` reports `Idle` between its steps: after the unload, through a heater wait, between
a dock and a pickup. `next_lane` is set for all of it. So while a change is in progress an `Idle`
keeps the action the change was in (`AmsBackendAfc::report_afc_state_locked`), for at most the
heating budget of 5 minutes. Before v1.2.0 a `CHANGE_TOOL` that failed, or found its lane already
loaded, left `next_lane` set, so only a lane newly named, and not the one in the toolhead, starts a
change, and `error_state` ends it.

### Order of a tool change

`CHANGE_TOOL` is `TOOL_UNLOAD` of the old lane, then `TOOL_LOAD` of the new one (AFC.py, the same in
v1.1.0 and v1.2.0):

- The unload cuts (`tool_cut`), then forms the tip (`form_tip`), then retracts
  (`do_tool_cut_tip_form()`). A hub cut comes after the retract and prints nothing.
- The load feeds, and then `do_poop_kick_wipe()` runs poop, wipe, kick, wipe. The poop pushes the
  old color out through the new filament, so it cannot come before the feed. The wipe is one macro
  that runs twice; the step bar only advances, so its phases stand in the order they first occur.

### Heat

`CHANGE_TOOL` and `TOOL_UNLOAD` set the nozzle's target and do not turn it off when they fail. Only
`restore_extruder_temp_on_load_or_unload` (off by default, never in a print) puts the earlier target
back. A real failure (`handle_lane_failure`) sets `error_state`, pauses and still answers OK; a simple
refusal ("already loaded") leaves `Idle` and answers OK. HelixScreen leaves the
nozzle hot after a failure too, for the retry. After a load, an unload or a filament-swapping tool
change that worked, the delayed cooldown turns off the nozzle that lane feeds
(`src/printer/ams_backend_afc_jobs.cpp#cool_lane_nozzle_locked`). A tool change that only mounts a
head, and a park, start none.

### G-code Commands

Verified against `AFC-Klipper-Add-On` v1.2.0. Two kinds exist and the distinction matters:
**Python** commands are registered by AFC's extras modules and are always present; **config
macro** entries ship in AFC's `config/` templates and can be absent, renamed or edited on a
given machine. `BT_*` macros are BoxTurtle-specific and do not exist on other unit types.

| Command | Kind | Action |
|---------|------|--------|
| `CHANGE_TOOL LANE={name}` / `T{n}` | Python | Tool change (unload + load) |
| `TOOL_LOAD LANE={name}` | Python | Load a lane into the toolhead |
| `TOOL_UNLOAD` | Python | Unload the toolhead |
| `LANE_UNLOAD LANE={name}` | Python | Eject a lane's filament back to the spool. On an ACE unit it stops in staging and the lane's spring-loaded feeder keeps the strand, so the backend marks ACE units `AmsUnit::unload_leaves_strand_gripped` and an eject from the lane menu that finishes with the strand still in the slot offers "Remove filament" (nothing while it runs, after a failure, or once the slot reads empty): a prompt to press the lane's lever and pull the strand out, done once the lane reads empty (#2188) |
| `LANE_MOVE LANE={name} DISTANCE={float}` | Python | Manual lane move. Negative retracts. **Refuses while printing** unless `FORCE=1`. Zero distance is an error. See the note below on `DISTANCE`'s type. |
| `HUB_LOAD LANE={name}` | Python | Advance a lane to its hub |
| `AFC_LANE_RESET LANE={name}` | Python | Retract a lane from the bowden back to its hub. Requires hub occupied + toolhead free. |
| `AFC_RESET` | Python | **Opens a lane-picker prompt**, not a system reset. Lists lanes with `raw_load_state` true and dispatches `AFC_LANE_RESET` for the chosen one. With no candidates: *"No lanes are loaded, a lane must be loaded to be reset"*. |
| `RESET_FAILURE` | Python | Clear AFC's failure state |
| `AFC_CLEAR_MESSAGE` | Python | Pop **one** entry from the message queue |
| `SET_LANE_LOADED LANE={name}` | Python | Mark a lane as toolhead-loaded without moving filament |
| `UNSET_LANE_LOADED` | Python | Clear the toolhead-loaded marker |
| `SET_MAP LANE={name} MAP=T{n}` | Python | Set lane-to-tool mapping |
| `SET_MATERIAL LANE={name} MATERIAL={type}` | Python | Set a lane's material |
| `SET_COLOR LANE={name} COLOR={hex}` | Python | Set a lane's color |
| `SET_WEIGHT LANE={name} WEIGHT={g}` | Python | Set a lane's remaining weight |
| `SET_SPOOL_ID LANE={name} SPOOL_ID={id}` | Python | Link a lane to a Spoolman spool |
| `SET_BOWDEN_LENGTH HUB={hub} LENGTH={mm}` | Python | Set bowden length (mux keyed on `HUB`) |
| `SET_RUNOUT LANE={name} RUNOUT={backup_lane}` | Python | Set endless spool backup |
| `RESET_AFC_MAPPING RUNOUT=no` | Python | Reset tool mappings only. **Renamed `AFC_RESET_MAPPING` by the virtual-tools firmware (Klipper-Add-On #832), which deregistered the old name**; HelixScreen sends neither |
| `AFC_CALIBRATION` | Python | Run calibration wizard |
| `AFC_TOOLHEAD_CALIBRATION` | Python | Guided calibration of `tool_stn`, `tool_stn_unload` and the cutter retract, run through AFC's own action prompts. **AFC DEV only**, and `AFC_VERSION` did not change with it, so the backend asks `printer.gcode.help` once at start (`AmsBackendAfc::detect_afc_commands`) and adds the **Calibrate Toolhead** button at the head of the Toolhead section only when the command is registered. Older AFC answers it with `Unknown command` |
| `AFC_RESET_MOTOR_TIME LANE={name}` | Python | Reset motor run-time counter |
| `AFC_QUIET_MODE ENABLE={0\|1}` | Python | Set quiet mode. Without `ENABLE` it keeps the value it has |
| `TURN_ON_AFC_LED` / `TURN_OFF_AFC_LED` | Python | Toggle LED strip |
| `AFC_CUT` / `AFC_PARK` / `AFC_BRUSH` / `AFC_POOP` / `AFC_KICK` | config macro | Toolhead servicing. Ship in AFC's config templates; may be absent or edited. |
| `BT_LANE_MOVE` / `BT_LANE_EJECT` / `BT_TOOL_UNLOAD` / `BT_CHANGE_TOOL` / `BT_PREP` | config macro | **BoxTurtle only.** Thin wrappers over the Python commands above — prefer the Python command. |

**`LANE_MOVE`'s `DISTANCE` is a float, and AFC's own metadata says otherwise.** The
`cmd_LANE_MOVE_options` dict (extras/AFC.py:1010) labels it `{"type": "int"}`, but nothing
consumes that dict for parsing — the command body does `gcmd.get_float('DISTANCE', 0)`. Read the
function body, not the options metadata, when documenting any AFC command; the metadata is
descriptive and can be wrong about its own command.

`LANE_MOVE` also returns early with *"Cannot move lane while printer is printing"* unless
`FORCE=1`, and rejects a zero distance. Anything automating a lane move during a paused print
needs to account for both.

**Commands that do NOT exist.** These are absent from both AFC's Python registrations and its
shipped config macros. Do not send or document them:

| Fiction | Use instead |
|---------|-------------|
| `AFC_HOME` | Nothing homes AFC. `AFC_RESET` opens a lane picker; `reset()`/`recover()` both send `AFC_RESET`. |
| `AFC_LOAD` | `TOOL_LOAD LANE={name}` or `CHANGE_TOOL LANE={name}` |
| `AFC_UNLOAD` | `TOOL_UNLOAD` (toolhead) or `LANE_UNLOAD LANE={name}` (lane to spool) |
| `AFC_LANE_MOVE` | `LANE_MOVE` — the `AFC_` prefix is not real |

### AFC console response contract

AFC narrates its operations over `notify_gcode_response`, and the toolchange step bar is driven
entirely by matching those strings — there is no structured field for "which phase am I in". This
is the undocumented string contract of #1153; the shapes below were captured verbatim from a live
12-toolchange print on the BoxTurtle rig via `server/gcode_store`
(`N` = a digit run; the verbatim strings live in `tests/unit/test_afc_fixture_contract.cpp`). Tests drive the exact
strings: `tests/unit/test_afc_fixture_contract.cpp`.

**AFC emits narration on two different channels, and they need different matchers.**

#### Channel 1 — bare lines (no `//`, no `!!`)

`AmsBackendAfc::match_bare_narration_phase()`. These carry the *semantically important* half of a
toolchange. Klipper's `respond_raw` gives them no prefix at all, so a `//`-only filter would
discard every one of them and the step bar could only advance on the decorative cut/brush lines.

| Shape | Phase | Source |
|-------|-------|--------|
| `Loading laneN` | `feed` | AFC.py `TOOL_LOAD` |
| `Unloading laneN` | `cut` with `tool_cut` on, else `form_tip` with `form_tip` on, else `unload` | AFC.py `TOOL_UNLOAD` |
| `AFC-TIP-FORM: <step>` | `form_tip` | AFC_form_tip.py, every step including the cooldown wait |
| `AFC-TIP-FORM: Done` | `unload` | tip forming over; TOOL_UNLOAD retracts next |
| `laneN is now loaded in toolhead t:N` | `load` | load complete (`t:N` absent on pre-toolchanger builds) |
| `Lane laneN unload done t:N` | `unload` | unload complete |
| `Setting extruder temperature to N and waiting for extruder to reach temperature` | `heat` | AFC.py `_check_extruder_temp()`, a cold nozzle. The form without the wait (a lowered target) has no phase |
| `Tool Change - laneN -> laneN`, `Tool Change - None -> laneN` | *(none)* | toolchange banner — no phase in the template |
| `Total change time: t:N` | *(none)* | toolchange end — no phase in the template |
| `laneN already loaded` | *(none)* | CHANGE_TOOL no-op (#1183). Must **not** read as a completed load |

**Bare lines are matched by anchored shape, never by substring.** The unprefixed channel is the
printer's open console: the same stream carries `B:N /N TN:N /N` temperature reports, `echo:` output
from user macros, `Rotation distance reset : N`, an HTML `<span class=warning--text>…</span>`
deprecation notice — and `File opened: <name>.gcode Size: N`, where the filename is
**user-controlled**. A loose `has("cut")` needle turns anyone's `haircut.gcode` into a Cut-tip step.
So each shape is pinned on fixed words in fixed positions plus a token count: `Loading laneN` matches
only as exactly two whitespace-separated tokens, and the load-complete line needs all five of
`is now loaded in toolhead` in sequence.

**The unload names the lane before the tip.** `TOOL_UNLOAD` prints `Unloading laneN`, then
`unload_sequence()` heats if needed and runs `do_tool_cut_tip_form()`: the toolhead cut
(`tool_cut_cmd`, then the park) and then tip forming (the park, then `AFC_form_tip`), each when its
flag is on, both together when both are. It then retracts out of the toolhead and back to the hub,
clears the hub, and only then cuts at the hub (`AFC_hub.hub_cut()`, or the hub's `cut_cmd`) when
the hub's `cut` is on. The lane line lights the first toolhead step that runs. Tip forming ends on
its own `Done`, which moves the bar to the retract.

**Two cut ends AFC does not narrate.** `AFC_CUT` prints nothing when the cut finishes, and the
retract after it narrates nothing, so with `tool_cut` on and `form_tip` off the bar holds Cut tip
until `Lane laneN unload done`. `hub_cut()` prints nothing at all, so the hub cut has no step: one
could never light. Both would need a console line upstream: a `logger.info` in AFC.py
`unload_sequence()` before the toolhead retract (after `do_tool_cut_tip_form()`), and one inside
`if cur_hub.cut:` before the cut command, which would let a hub cut step follow the retract.

**The lane is named before the heat wait.** `TOOL_LOAD` and `TOOL_UNLOAD` print `Loading laneN` /
`Unloading laneN` first and only then heat, so on a cold nozzle the bar would sit on Feed (or Unload)
for the whole wait. The heat line puts it back on Heat, and `AmsState::apply_narration_phase_id()`
holds it there until the active extruder is within `kPreheatMarginC` of the named temperature, then returns it
to the phase the wait interrupted. Any phase narrated during the wait ends the hold. A hot nozzle
prints no heat line, so the lane's phase stands. The hold waits for the temperature the line names,
read from the **active** extruder: a tool changer heating the tool it is about to pick up heats an
extruder that is not active yet, and the hold does not track it. A dropped connection, a Klipper that
is not ready and a backend change all end the hold without resuming anything.

> **Residual exposure.** `Loading <one-word>` is the weakest shape — a user macro doing
> `M118 Loading mesh` during an active toolchange would advance the bar one step. Tightening it
> further would mean validating the second token against the configured lane names, which the
> matcher deliberately avoids: it is a pure function today, and reading the lane registry would put
> a lock into a per-console-line path for a cosmetic-only gain.

#### Channel 2 — `//` lines

`AmsBackendAfc::match_narration_phase()`. A `//` body came from a macro's own `respond_info`, so
upstream owns the wording and the matcher is deliberately loose: it normalizes to lowercase words
and substring-matches, so `AFC_Brush: Clean Nozzle`, `AFC Brush - Clean nozzle` and
`[AFC_Brush] Clean Nozzle!` all land on `brush`.

| Shape | Phase |
|-------|-------|
| `// AFC_Cut: …` (`Cut Filament`, `Moving to cutter pin`, `Retract Filament for Cut`, `Performing Quick Tip Form`, `Cut Move…`, `Final Cut…`, `Push cut tip back into hotend`, `Clear Pin …`), `// Cut Servo Extended`, `// Cut Servo Retracted` | `cut`; an `AFC_Cut:` line is the cut even when it names a tip form |
| `// AFC_Brush: …` (`Clean Nozzle`, `Move to Brush.`, `Y Brush Moves`, `X Brush Moves`) | `brush` |
| `// AFC_Poop: …` (`Starting poop`, `Move To Purge Location`) | `poop` |
| `// AFC_Kick: …` | `kick` |
| `// AFC_Park: Park Toolhead` | *(none)* — AFC's park has no step in the template, so it stays unmatched rather than borrowing a neighbor. Adding it would mean adding a real phase. |
| `// Smart Park location: N,N.`, `// Moving filament tip N.Nmms`, `// DESCRIBE_COLOR: …`, `// TOOLCHANGE: filament …`, `// Run Current: …`, `// pressure_advance: N`, `//      Change N out of N` | *(none)* |

`// KAMP purge is not using firmware retraction…` does match `poop` via the loose `purg` needle.
That is accepted: KAMP's advisory only appears around the purge anyway, so the phase it lands on is
the right one.

#### `// Unknown command:"X"` — an aborted macro that still returns `ok`

Klipper reports a macro referencing an undefined command through `respond_info` as
`// Unknown command:"STATUS_PURGING"` — **not** `!!` — and Moonraker still returns `ok` for the
enclosing script. Nothing else in the stack can distinguish "the macro ran" from "the macro died on
line 4", so the operation's success callback fires and the button shows a green checkmark for a
macro that did nothing. (Observed four times in the captured window: a `purge_filament` macro
aborting because the user's LED config has no `STATUS_PURGING`.)

`GcodeNarrationRouter` claims the line before either matcher sees it — `parse_unknown_command()`,
anchored at the start of the body — and hands the command name to
`FilamentPanel::fail_op_on_unknown_command()`, which fails the visibly-running operation and names
the missing command in the toast. Claiming it early also stops the error message itself from driving
the step bar: `has("purg")` reads `STATUS_PURGING` as a real purge phase.

**Correlation is best-effort.** Klipper does not tie a response line to the RPC that provoked it, so
the only handle is "an operation is showing its spinner". An unknown-command line raised by another
client while a filament op happens to be running will fail that op. That is the lesser harm — a
checkmark for a macro that never ran is what sends users hunting the wrong problem.

#### Drift hints

When neither matcher claims a line, `INarrationMatcher::is_narration_drift_candidate()` decides whether it
is worth a deduped `debug` log. AFC's answer is deliberately looser than its matchers (any line
naming `afc` or a `lane` — the hint exists to catch *rewording*, which by definition no matcher
recognizes) minus the lines it emits every toolchange that have no phase by design (`tool change`,
`toolchange`, `already loaded`, `total change time`, `rotation distance reset`). Grep `[GcodeNarration] no phase
matched` after an AFC upgrade.

#### Channel 3 — `!!` lane faults, and the position diagram welded to them

Five AFC error sites append a monospace position diagram to their sentence. Verbatim, exhaustively
(read off a live BoxTurtle, #1184):

```python
AFC.py:1294  'filament did not trigger hub sensor, CHECK FILAMENT PATH\n||=====||==>--||-----||\nTRG   LOAD   HUB   TOOL.'
AFC.py:1345  'filament failed to trigger pre extruder gear toolhead sensor, CHECK FILAMENT PATH\n||=====||====||==>--||\nTRG   LOAD   HUB   TOOL'
AFC.py:1370  'filament failed to trigger post extruder gear toolhead sensor, CHECK FILAMENT PATH\n||=====||====||==>--||\nTRG   LOAD   HUB   TOOL'
AFC.py:1469  'Current lane not loaded, LOAD TRIGGER NOT TRIGGERED\n||==>--||----||-----||\nTRG   LOAD   HUB   TOOL'
AFC_BoxTurtle.py:527  ' FAILED TO LOAD, CHECK FILAMENT AT TRIGGER\n||==>--||----||------||\nTRG   LOAD   HUB    TOOL'
```

**The art is a hardcoded literal per error site, not a rendering of live sensor state**, so
parsing it buys nothing and costs precision: AFC.py line 1345 (**pre** extruder gear) and
line 1370 (**post** extruder gear) emit byte-identical bars for two faults with different
remedies, and AFC_BoxTurtle.py writes `||------||` where AFC.py writes `||-----||`. We therefore map the
**message text**, and strip the art.

`helix::afc::afc_fault_position()` (`include/afc_fault_position.h`) — a pure function, no LVGL, no
printer state. It is AFC's row in the generic fault-path provider table, `helix::faultpath`
(`include/fault_path_position.h`); the graphic and the modals ask that module, never AFC:

| Message fragment | Filament reached | `PathSegment` |
|---|---|---|
| `LOAD TRIGGER NOT TRIGGERED` | short of the lane trigger | `SPOOL` |
| `CHECK FILAMENT AT TRIGGER` | short of the lane trigger | `SPOOL` |
| `did not trigger hub sensor` | past lane, short of the hub | `HUB` |
| `pre extruder gear toolhead sensor` | past hub, short of the toolhead | `OUTPUT` |
| `post extruder gear toolhead sensor` | at toolhead, short of the extruder gears | `TOOLHEAD` |

Separately, `afc_fault_lane_sensor()` places a lane fault at one of the lane's own sensors, which
the unit art tints (`SlotError::sensor`, `docs/devel/UNIT_ART.md`): the two load messages above are
the load sensor, and `Runout triggered for lane <name> and runout lane is not setup to switch to
another lane.` (AFC upstream lane module, `_perform_pause_runout`, the prep switch opening mid-print) is the
prep sensor. Happy Hare's `Runout detected on T0 (gate 0) by mmu_entry_0` (Happy Hare 3:
`Runout detected on mmu_pre_gate_0`) is its prep sensor, read by `helix::happy_hare`
(`include/happy_hare_fault_position.h`).

Matching is case-insensitive and **anchored on word boundaries** — the same open-console hazard as
Channel 1 applies, and `File opened: check filament at triggering.gcode` must not resolve to a
position. Anything else returns `std::nullopt`, and `afc_strip_position_diagram()` is gated on that
optional: an unrecognized message is returned byte-for-byte, so upstream rewording degrades to the
plain-text rendering we had before rather than mangling the sentence. Tests drive the exact strings:
`tests/unit/test_afc_fault_position.cpp`.

**Where it surfaces.** Both modals that can show an AFC lane fault route their text through
`helix::ui::fault_path_apply()` (`include/ui_fault_path.h`), which publishes the stop point
to the int subject `fault_path_segment` and returns the stripped text:

| Path | Modal | Call site |
|---|---|---|
| `!!` -> `GcodeErrorRouter` -> `RecoveryModalPresenter` | `ActionPromptModal` | `recovery_modal_presenter.cpp` `present()` |
| `AmsAction::ERROR` rising edge -> `AmsErrorBridge` -> `backend->current_error()` -> `RecoveryModalPresenter` | `ActionPromptModal` | same call site as the row above, reached with no `!!` line involved |
| `printer.AFC.message` -> `AmsAction::ERROR` -> `AmsPanel` | `AmsLoadingErrorModal` | `ui_panel_ams.cpp` `show_loading_error_modal()` |

All three can fire for the same fault. The graphic itself is `ui_xml/components/fault_path.xml` —
four labeled checkpoints joined by the three **gaps** between them, all bound to
`fault_path_segment` alone; 0 (`PathSegment::NONE`) hides the whole component.

**The gap, not the checkpoint, is what gets marked**, and that is not cosmetic. AFC's own art is
three sections under four labels (`Spool`→`Lane`, `Lane`→`Hub`, `Hub`→`Toolhead`), which is why it
is so often misread as being off by one. The source settles it: `did not trigger hub sensor` fires
*after* `cur_lane.loaded_to_hub = True`, and `pre extruder gear toolhead sensor` fires while homing
down the bowden past an already-cleared hub. Both are failures *between* checkpoints. Coloring the
checkpoint red would tell the user the hub failed, about a hub the filament passed cleanly. The one
exception is `post extruder gear toolhead sensor`, which genuinely fails *at* the toolhead — the
filament cleared the sensor and jammed in the extruder gears — so `TOOLHEAD` marks the node itself.

Position alone is not enough on its own, though: it says which element differs from its
neighbors, not that the difference means failure, and red-against-green is precisely the pair a
colorblind user cannot separate (#1196). So the label row names the failure in words: *Stopped*
sits under the failing gap, between the two checkpoint names that bound it, and for `TOOLHEAD`
*Jammed* takes the toolhead's own label, since that fault happens at a node rather than in a gap.
Each word is bound to one segment value, so exactly one shows and the strip stays two rows tall.

Every caller must go through `fault_path_apply()` even when the message is not AFC's, or a
previous fault's marker stays on screen. `ActionPromptModal` also re-publishes from its own text
(`fault_path_publish()`) before it builds, so any action:prompt, including a firmware one such
as `AFC_CALIBRATION`'s unit picker, shows the strip only for the fault its text names. The subject
backs a component registered once at boot, so it is a `Lifetime::Process` registry entry: it stays
registered and live across a printer switch and is torn down only at exit. A modal built while it
is unregistered would bind nothing and show the strip with every caption at once, so publishing
also creates it if it does not exist yet.

#### Maintaining the contract across AFC versions

Everything above is a contract with a project that never agreed to one. AFC's console wording is
not an API, is not versioned, and moves when a maintainer improves a sentence. Neither side breaks
loudly when it does: the step bar simply stops advancing, or a lane fault renders as plain text.
This subsection is the maintenance half of #1153 — what we depend on, where it lives on our side,
and what to do on an AFC version bump.

**What the narration actually drives.** A matched phase id goes to
`AmsState::apply_narration_phase_id()`, which looks it up in the *active operation's* phase template
(`AmsBackendAfc::toolchange_phase_template()`) and advances the step bar to that index. A phase id
the active template does not contain moves nothing, but it is held: when the operation changes,
`set_active_step_operation()` re-resolves the held id against the new template. That matters for
an operation started outside HelixScreen (a macro, the console, another client), which narrates
before its action reaches us, so its first phases arrive while no template or the wrong one is
active. The sidebar keeps a phase narrated that way when it builds the step bar, and seeds step 0
only when there is none. The narration ends with the operation: every write of the action goes
through `AmsState::publish_action()`, which clears the label, the phase index and the high-water
latch when the action reaches IDLE, so an operation a backend sync ends leaves nothing behind to
swallow the next one's early phases. An operation the UI starts clears the narration before it
begins. A needle is still only as useful as the template it feeds:

| Operation | Phase ids, in order (opt = optional: stays Pending when never narrated) |
|---|---|
| `LOAD_SWAP` (toolchange) | `heat`, `cut` (opt), `form_tip` (opt), `unload`, `feed`, `poop` (opt), `brush` (opt), `kick` (opt), `load` |
| `LOAD_FRESH` | `heat`, `feed`, `poop` (opt), `brush` (opt), `kick` (opt), `load` |
| `UNLOAD` | `heat`, `cut` (opt), `form_tip` (opt), `unload` |

`poop`, `brush` and `kick` follow AFC.cfg's `[AFC]` `poop`, `wipe` and `kick` flags (AFC runs each macro only
when its flag is on), the way `cut` follows `tool_cut` and `form_tip` follows `form_tip`: a flag that is off drops its
step, a key AFC.cfg omits counts as off (AFC's default), and until AFC.cfg has loaded the steps show.

There is no `park` and no `clean` distinct from `brush` — AFC has exactly one purge macro and one
wipe macro, so adding either needle without first adding the phase would be dead code.

**Our whole side of the contract is four matchers, in two files.** Nothing else needs touching
when upstream rewords:

| File | Owns |
|---|---|
| `src/printer/ams_backend_afc_narration.cpp` `match_narration_phase()` | Channel 2 needles — loose, normalized substring |
| `src/printer/ams_backend_afc_narration.cpp` `match_bare_narration_phase()` | Channel 1 shapes — anchored words plus token count |
| `include/afc_fault_position.h` (impl in `src/printer/afc_fault_position.cpp`) | Channel 3 fault-position fragments |
| `src/printer/ams_backend_afc_narration.cpp` `is_narration_drift_candidate()` | which unmatched lines are worth a drift hint |

The literals to grep upstream for, exhaustively. Channel 2 is matched after collapsing everything
non-alphanumeric to single spaces and lowercasing, so grep case-insensitively and ignore
punctuation:

| Needle(s) | Phase | Emitted by |
|---|---|---|
| `is now loaded in toolhead`, `load complete`, `loaded in toolhead` | `load` | extras/AFC.py |
| `unload` | `unload` | extras/AFC.py |
| `clean nozzle`, `cleaning nozzle`, `brush` | `brush` | `config/macros/Brush.cfg` (`AFC_BRUSH`) |
| `purg`, `poop` | `poop` | `AFC_POOP`, in AFC's shipped `config/macros/` |
| `kick` | `kick` | `AFC_KICK`, same |
| `cut`, a line starting `afc cut ` | `cut` | `AFC_CUT`, same |
| `tip form` | `form_tip` | extras/AFC_form_tip.py |
| `retract` | `unload` | `AFC_CUT`'s retract step (#1046) |
| `to hub`, `feed`, `loading lane` | `feed` | extras/AFC_functions.py, extras/AFC_BoxTurtle.py |
| `heat` | `heat` | toolhead heat-up narration |

**Order is load-bearing in both matchers** and is not an implementation detail: `unload` must be
tested before the `feed` needles, because normalized `unloading lane1` contains `loading lane`;
`cut` must be tested before `retract`, because `AFC_Cut` says *Retract Filament for Cut*. Reordering
the `if` chain silently reassigns phases.

**Channel 2's sources are config macros, not Python.** `AFC_BRUSH`, `AFC_POOP`, `AFC_CUT` and
`AFC_KICK` ship as templates under AFC's `config/macros/` and the user's copy is theirs to edit. A user who
renames a `RESPOND` in their own macro breaks their own step bar and no upstream release is
involved. That is also why Channel 2 is deliberately loose while Channel 1, which runs on the open
console, is anchored.

**On an AFC version bump:**

1. Grep the new AFC tree for each literal in the table above. Anything that has moved needs the
   needle updated *and* the verbatim new string added to `tests/unit/test_afc_fixture_contract.cpp`.
2. Re-check Channel 3's five error sites in extras/AFC.py and extras/AFC_BoxTurtle.py; those
   are matched on message text, not on the position art, so a reworded *sentence* is what breaks
   them, not a redrawn bar.
3. Run `./build/bin/helix-tests "[afc][narration][corpus]" "[narration][router]" "[afc][fault]"`.
4. Drive a real toolchange with `-vv` and grep the log for `[GcodeNarration] no phase matched`.
   That line is deduped and is the only automatic signal that a string moved; a *silent* log with
   a stalled step bar means the wording changed to something `is_narration_drift_candidate()`
   does not recognize as AFC's either, which is the worst case and needs the hint widened too.

**The permanent fix is upstream, not here.** AFC's macros already know which step they are on —
they are the ones emitting the `RESPOND` — so publishing that step as a status field would let
every UI drop string scraping. Until then, this section is load-bearing: four separate features
(step bar, terminating responses #1183, position art #1184, failure classification #1182) all
scrape the same console because there is no structured channel to read.

### Path Topology

`PathTopology::HUB` -- Multiple lanes merge into a common hub/merger. Sensor-based position inference, furthest first:

```
tool_end sensor   -> NOZZLE
tool_start sensor -> TOOLHEAD
hub sensor        -> OUTPUT (past the hub, heading to the toolhead)
load sensor       -> LANE (between prep and hub)
prep sensor       -> PREP (past the spool)
no sensor         -> SPOOL or NONE, by slot status
```

`PathSegment::HUB` is not reported: AFC's per-lane `loaded_to_hub` latches at prep. See
`` `src/printer/ams_backend_afc.cpp#compute_filament_segment_unlocked` ``.

### AFC-Specific Features

#### Hub Bowden Length

The bowden tube length from hub to toolhead is read from `AFC_hub.afc_bowden_length` and exposed as a slider in the device actions UI. Adjustable via `SET_BOWDEN_LENGTH HUB={hub} LENGTH={mm}` G-code. The generic `bowden_length` slider in the Setup section is advertised only when a hub has been discovered (`AFC.hubs` non-empty or an `AFC_hub` object seen): `SET_BOWDEN_LENGTH` is HUB-keyed, so a hub-less topology (PARALLEL / direct_load) has nothing it can address.

#### Hub-blocked load (#2186)

AFC's `TOOL_LOAD` refuses a lane with `"<lane> Hub not clear when trying to load."` while the
hub sensor reads filament, and pauses a print for it. The lane it names is the one that could
not load, never the one in the hub. `AmsBackendAfc::hub_blocked_event_locked` rewords it from the
status ("lane1 couldn't load: lane0's filament is still in the hub.") and fills
`ErrorEvent::hub_blocked`. The lane in the hub (`hub_lane_blocking_locked`) comes from the other
lanes routed through the same hub, live status first: the one lane AFC holds in the toolhead or
whose status word places it on the shared path (`Tooled`, `Tool Loaded`, `Tool Loading`,
`Tool Unloading`, `HUB Loading`). Two such lanes contradict each other and name none. With no
live answer, the lane `current_load` last let go of (a toolchange unloads it back through the
hub); any load that finishes clears that. Otherwise it names none, and the dialog drops the jog
and the Eject. Per-lane `loaded_to_hub` is no evidence: it is latched (see below).

The recovery is two steps, because a load AFC fails it reports and pauses on without raising,
so a `RESUME` queued behind the load would resume with nothing loaded:

1. **Load T<n>** (`T<n>`, AFC's own instruction in the fault text, offered into a paused print
   only) waits in the dialog until `ILaneMove::hub_holds_filament()` reads the loading lane's
   hub clear. A hub with no reading holds it too.
2. Once `ILaneMove::load_completed()` reads the lane loaded (`current_load` names it, AFC is
   idle, the lane is not in `Error`), RecoveryModalPresenter offers **Resume** (`RESUME`). AFC's
   `error_state` is no signal here: it stays set through the pause until `AFC_RESUME`. A load
   that fails raises the fault again, and it shows again.

Beside the load: Eject the lane in the hub (`LANE_UNLOAD`) and Recover (`AFC_RESET`). The card
(`RecoveryHubBlock`) jogs the lane in the hub through `ILaneMove::move_lane()` (`LANE_MOVE
LANE=<lane> DISTANCE=<mm>`, allowed while paused, refused while printing, so the card shows only
during a pause): one move at a time, no Feed while the hub reads filament, no Retract once it
reads clear, and the net travel within `jog_travel_limit_mm()`, AFC_hub's `hub_clear_move_dis`
default (65 mm, which AFC's status does not publish) plus 15 mm. `LANE_MOVE` reports
`current_state` Moving, then Idle, which takes the action out of ERROR while AFC still holds the
fault; AmsErrorBridge keeps the dialog up while the fault it shows still stands, and closes it
on the first sync after that fault clears.

#### Per-Lane Stepper Fields

Each `AFC_stepper` object provides sensor states (`prep`, `load`, `loaded_to_hub`), buffer state (`buffer_status`), filament readiness (`filament_status`), and distance to hub (`dist_hub`). These are cached in an `AfcLaneSensors` per lane, keyed by lane name (`include/ams_backend_afc.h#AfcLaneSensors`).

#### Buffer Objects

Each lane's `AFC_stepper`/`AFC_lane` object carries a `buffer_status` string naming the
current buffer operation. AFC's words name the motor's response, not the buffer's shape:
"Advancing" feeds faster because the buffer is expanded, "Trailing" feeds slower because it
is compressed; `afc::buffer_motion()` maps them onto `BufferMotion::Expanded` and
`BufferMotion::Compressed`. The buffer's own health lives on separate
`AFC_buffer {name}` objects, discovered from the Klipper object list.

**Buffer health is per buffer, attributed to a unit.** `apply_buffer()` accumulates
each frame into `buffer_health_[buffer_name]` - Moonraker forwards only changed keys, so
absent fields must leave the previous reading alone - and `apply_buffer_health_to_units()`
then derives `AmsUnit::buffer_health` from `buffer_health_` plus `buffer_lane_names_`,
resolving the first lane that maps to a unit. Two invariants make that work:

- **Unit objects must be parsed before anything that resolves a lane to a unit.**
  `handle_status()` runs `AFC_BoxTurtle`/`AFC_OpenAMS`/`AFC_vivid` first, then
  `AFC_buffer`. Those unit objects are what build the multi-unit layout
  (`apply_unit_object` → `rebuild_unit_map_from_klipper` → `reorganize_slots`). With
  buffers parsed first, every buffer in the first frame resolved against the synthetic
  single unit `initialize_slots()` creates, and a five-unit rig put all five buffers on
  unit 0, each read-modify-writing the previous one's fields (bundle XGVDYEB5).
- **`reorganize_slots()` preserves nothing.** It clears `system_info_.units` and rebuilds
  every `AmsUnit` from scratch, so any field not re-derived in or after that function is
  gone. Sensors and topology are re-derived inside the loop; buffer health is re-derived
  after it by calling `apply_buffer_health_to_units()` again. A field whose only writer is
  a status-delta parser can never be "preserved" across a rebuild, because that parser may
  not run again for minutes - which is exactly why the reading can go blank and stay
  blank until AFC happened to push a changed buffer field.

Attribution is logged only when it **changes** (`buffer_unit_attribution_`).
`apply_buffer_health_to_units()` runs on every frame carrying a buffer or a unit object, so
an unconditional line there is per-buffer-per-unit spam that pushes the incident window out
of the debug-bundle ring - and this is precisely the line that has to survive in a bundle,
since a buffer landing on the wrong unit is what it exists to show.

**An `FPS_PSF` buffer is a buffer reading; a switched one is clog detection only.** An
`AFC_buffer` configured `type: FPS_PSF` (AFC v1.2.0+) carries an analog filament-pressure
sensor where the stock TurtleNeck carries a mechanical switch: `get_status()` publishes
`fps_value`, `smoothed_fps` and `set_point`, and `BufferHealth::has_fps()` /
`fps_to_bias()` (`include/ams_types.h`) normalize `smoothed_fps` - the value AFC's own
advance/trailing triggers compare - onto the `-1..+1` bias around the set point. The
sensor stays on the unit's `AmsUnit::buffer_health`; the backend writes no
`sync_feedback_bias` (that is Happy Hare's field). `helix::buffer_reading()` reads the
unit's own sensor, or for the system level the unit feeding the current slot, else the
first unit with a sensor, so the Filament Buffer widget, the loaded-spool card, the
Buffer Status modal and the path canvas's tension control all draw it. The fault distance
(`fault_detection_enabled`) is the separate clog-detection source and feeds the
`clog_meter_*` subjects. A switched TurtleNeck reports no pressure; its state alone is its
reading (`BufferSource::Switch`): neutral at center, advancing compressed and trailing
expanded, each short of the end stops, so the card's meter and the canvas's thumb snap to three
places.
The pressure rail is 0..1 by declaration but a voltage divider in real hardware, so `has_fps()` keys on
`fps_reported && fps_set_point > 0` rather than on the value: a reading slightly below zero
is max tension, the one reading a value-based sentinel would blank exactly. Not yet
verified on hardware. See
[Filament buffer reading](FILAMENT_MANAGEMENT.md#filament-buffer-reading).

#### Global State

The `AFC` Klipper object provides global state: `current_lane`, `current_state`, `error_state`, `quiet_mode`, and `led_state`. These drive the UI status display and device action toggles.

#### Maintenance Mode

The device operations overlay exposes AFC maintenance actions:

| Action | G-code | Description |
|--------|--------|-------------|
| Test All Lanes | `AFC_TEST_LANES` | Run test sequence on all lanes |
| Change Blade | `AFC_CHANGE_BLADE` | Initiate blade change procedure |
| Park | `AFC_PARK` | Park the AFC system |
| Clean Brush | `AFC_BRUSH` | Run nozzle cleaning brush cycle |
| Reset Motor Timer | `AFC_RESET_MOTOR_TIME LANE={name}` | Reset motor run-time counter. The command is **per-lane**, so `execute_device_action("reset_motor")` sends one script with an `AFC_RESET_MOTOR_TIME LANE=<name>` line for every configured lane. No lanes configured is a `not_supported` error, not a silent success |

#### LED Toggle

The LED toggle sends `TURN_ON_AFC_LED` or `TURN_OFF_AFC_LED` based on the current `afc_led_state_`. The button label and icon dynamically reflect the current state.

#### Quiet Mode

Quiet mode reduces motor noise at the cost of speed. Set with `AFC_QUIET_MODE ENABLE=0` or `ENABLE=1`. The current state is tracked via `afc_quiet_mode_` from the `AFC.quiet_mode` printer object field.

#### Fault Clear vs Lane-Position Recovery

AFC does not have a genuine per-lane reset. The backend offers two unrelated operations instead:

- **Fault clear** (`clear_fault(slot_index)`) is bookkeeping only — it never moves
  filament. AFC has no per-lane fault clear, so `slot_index` is ignored. When the only fault
  shown is a command of ours that Klipper refused, it dismisses that and sends nothing. For a
  fault AFC holds (`error_state`, a queued message, a lane in error, a stuck action) it sends
  `RESET_FAILURE` followed by `AFC_CLEAR_MESSAGE` and arms a drain of
  `printer.AFC.message`, which is a FIFO queue — a second queued error is not visible
  until the first is popped, so a single clear only pops one entry. The drain runs until
  the queue empties rather than for a fixed count — nothing but `AFC_CLEAR_MESSAGE` ever
  pops an entry, so depth is a function of the whole session, not of the current fault. It
  gives up after 5 seconds or `kMessageDrainMaxClears` clears. Ejects still waiting their
  turn are dropped.
- **Lane-position recovery** (`recover_lane_position(slot_index)`) is a physical
  retract: it sends `AFC_LANE_RESET LANE={name}` to pull filament stranded in the
  bowden back to its lane. AFC's firmware refuses this unless that lane's hub sensor
  is actually triggered, so `can_recover_lane_position(slot_index)` gates the UI on
  the live `AFC_hub.<hub>.state` field — **not** `AFC_stepper.<lane>.loaded_to_hub`,
  which is latched once at prep time and never updated afterward, so it cannot be
  used as a hub-occupancy signal.
- **A successful lane reset ends with a fault clear.** `AFC_LANE_RESET` leaves
  `error_state`, `current_state: Error` and the lane's `status: Error` in place, so with
  the error dialog already closed nothing would clear them (prestonbrown/helixscreen#2049).
  Success and failure both return the script normally; the verdict is the console line
  `// <lane> reset to hub, take necessary action` (Klipper's `respond_info` adds the `// `,
  which Mainsail and Fluidd hide; failures arrive as `!! '<lane>' failed to reset to hub`).
  `recover_lane_position()` watches `notify_gcode_response` while the reset runs, and on
  that line, if AFC still reports `error_state` with `current_lane` naming the reset lane,
  calls `clear_fault()`. A stepperless unit delegates the reset to its own command and
  prints no such line, so it never auto-clears; Clear Error covers it.
- **RESET_FAILURE leaves the lane's `status: Error`.** Only a later load, unload or sensor
  change moves the lane off it. `error_state` alone cannot retire that status: a load that
  fails outside a print marks the lane Error without ever raising `error_state`, and that is
  a live fault. So once AFC accepts the `RESET_FAILURE`, `clear_fault()` acknowledges every
  lane error it cleared (`acknowledged_lane_errors_`). An acknowledged lane shows no error
  until AFC publishes another status for it, `error_state` rises again, or a new AFC error
  message arrives: a lane that fails again outside a print stays at `Error` with no delta and
  no `error_state`, so the message is its only trace. A message whose first token names a
  lane brings back that lane; one naming no lane brings back every acknowledged lane.
- **Clear Error on the lane menu.** `has_clearable_fault(slot_index)` is true while the
  lane shows an error, or `error_state` is set and `current_lane` names the lane, and no
  lane reset is in flight. The lane context menu then offers Clear Error, which calls
  `clear_fault()`. The clear is system-wide, since AFC has no per-lane one.

Separately, **Reset** (`reset()`) and **Recover** (`recover()`) both send `AFC_RESET`
today — `reset()` after the usual busy-state preconditions, `recover()` skipping them
so it still works while the system is stuck. Neither homes the system; `AFC_HOME` is
not sent by either.

`can_recover_lane_position()` ends with `lane_name == active_load_lane_ &&
recovery_attribution_valid_unlocked()`, so the targeted per-lane action is offered only when AFC
itself names the lane. There is no all-lanes fallback: an unattributed strand deliberately offers
nothing per lane, and the route out is the sidebar Reset, which dispatches `AFC_RESET` and lets
AFC's own picker list the candidates. That picker's list is built from the firmware's view of its
hardware and is a better answer than anything derivable from a shared hub sensor.

**Known gaps in wrong-lane handling.** The wrong-lane diagnostic described under "Fields that do
not mean what they say" is understood but only partly acted on. Each of the following is verified
absent from `src/` and `include/`, and is recorded here so the reasoning is not re-derived:

- **The diagnostic is not classified.** `AmsBackendAfc::classify_error()` has three
  AFC-owned branches: a toolhead-jam match, the hub-blocked load, and a `ctx.is_paused && error_state_` catch-all
  titled "Filament System Error". `"'<lane>' failed to reset to hub, load switch became false
  during reset"` matches neither on its own. It therefore renders as the generic title when the
  print happens to be paused and AFC is in an error state, and otherwise falls through to the
  generic classifier untouched, since AFC raises it with `pause=False`. The one useful fact in
  the line, the name of a lane now ruled out and de-seated, never reaches the user.
- **There is no elimination set.** Nothing records which lanes have already returned the
  diagnostic for the strand currently in a hub, so the broken-fragment conclusion cannot be
  drawn and the UI keeps inviting another guess. Any such set has to be keyed per hub, because a
  multi-unit machine has independent hubs, and it has to clear when that hub's sensor goes false
  or one session's eliminations permanently suppress recovery for later strands.
- **There is no re-seat action.** Nothing undoes the retract that a wrong guess causes.
  `AmsBackend::clear_fault()` is bookkeeping and moves no filament, and
  `recover_lane_position()` sends `AFC_LANE_RESET`, which retracts *toward* the hub, the opposite
  direction from what a de-seated lane needs. The user is left to work the forward `LANE_MOVE`
  out themselves. A re-seat would have to advance in bounded steps and stop the moment
  `raw_load_state` returns true, never move a fixed distance, since overshoot pushes filament
  back at a hub that is still blocked. `LANE_MOVE`'s printing guard is not an obstacle for the
  common case: AFC_functions.py's `is_printing()` compares `print_stats.state` against
  `"printing"` only, so a paused print does not trip it and no `FORCE=1` is needed.

### Capabilities

| Feature | Supported | Editable |
|---------|-----------|----------|
| Endless Spool | `Available`, always `On` | `PerSlot` via `SET_RUNOUT` (see [Endless Spool](FILAMENT_MANAGEMENT.md#endless-spool-shared-model)) |
| Tool Mapping | Yes | Yes (via `SET_MAP`); none behind Z-Mod's `zmod_afclite` shim, whose `SET_MAP` raises by design because Z-Mod maps tools per print in its own material prompt |
| Bypass Mode | Yes | Hardware sensor (auto-detect on Box Turtle) |
| Spoolman | Yes | -- |
| Auto-Heat on Load | Yes | AFC uses `default_material_temps` from config |
| Dryer | ACE and Bambu AMS units | `AFC_ACE_DRY` / `AFC_ACE_DRY_STOP` on AFC's DEV branch (AFC #879; see [ACE Pro units](#ace-pro-units-afc_ace-name-afc_ace2-name)); `AFC_BAMBU_HEATER_START` / `AFC_BAMBU_HEATER_STOP` (see [Bambu AMS units](#bambu-ams-units-afc_bambuams-name)) |
| Device Actions | Yes | Setup, Speed, Toolhead, Maintenance, Hub & Cutter, Purge & Wipe, Print Behavior (see [Device Operations Overlay](FILAMENT_MANAGEMENT.md#device-operations-overlay)) |
| Tip forming tuning | `ITipForming`, with `[AFC_form_tip]` and `form_tip_cmd: AFC` | `SET_TIP_FORMING` at runtime, `AFC_TOGGLE_MACRO FORM_TIP=` for unloads, AFC.cfg written on Save (`src/printer/ams_backend_afc_tip_forming.cpp`; the tuner is in [CALIBRATION.md](CALIBRATION.md#the-tip-forming-tuner)) |
| Hub & Cutter settings | `cut`, `cut_dist`, `afc_bowden_length`, `assisted_retract` of the hub the bowden slider sets (`bowden_hub_unlocked`) | Read from and saved, one key at a time, to the file holding that hub's `[AFC_hub <name>]`: AFC.cfg, else any other `AFC/*.cfg`. AFC's installer puts it in the unit's own `AFC/AFC_<unit>.cfg` (templates/AFC_Turtle_1.cfg), reached through printer.cfg's `[include AFC/*.cfg]`, so HelixScreen lists `AFC/` rather than following AFC.cfg's includes (`src/printer/ams_backend_afc_config_files.cpp`) |
| Config-backed settings | The hub settings above and `[AFC_poop] purge_length` in AFC.cfg | Each edit is written at once with `AfcConfigManager::write_key` (`AmsBackendAfc::write_config_setting`): the file is fetched again, only that key changes, and that is written back, so edits made in a web editor since connect stay. A file that no longer has the section, or the key the screen's copy had, is not written. Writes to one file run one at a time; a value the file already holds writes nothing. AFC reads these at startup, so a toast says the change applies after the next Klipper restart; only `afc_bowden_length` also goes live, through `SET_BOWDEN_LENGTH HUB=<hub> LENGTH=<mm>`. A failed or refused write shows an error toast and the copy returns to the file's value. The hub `cut` flag of any of these files also sets the tip method (`any_config_hub_cuts`) |
| Tip forming values | `ramming_volume`, `unloading_speed_start`, `cooling_tube_length` and the rest | AFC reads them from `[AFC_form_tip]` in AFC.cfg, and the tip forming tuner edits them there (row above). AFC_Macro_Vars.cfg holds only macro variables and is not read |

**Bypass: virtual switch or automatic hardware sensor.** AFC looks up
`[filament_switch_sensor bypass]` at startup (AFC.py, where it sets `self.bypass`). With none
configured it creates `filament_switch_sensor virtual_bypass`, a switch the user flips and AFC
saves across restarts; AFC never turns it on by itself. The hardware form is an automatic
bypass: a 2-into-1 hub whose switch sits on the bypass input only, so it triggers when a
hand-fed bypass filament goes in and never for the filament system's own input. Either way,
with bypass on AFC refuses lane loads ("Filament loaded in bypass, not doing tool load") and
turns its unload into the printer's stock `UNLOAD_FILAMENT`. That refusal raises no G-code
error, so `load_filament()` and a non-toolchanger `change_tool()` refuse first with
`WRONG_STATE` (`src/printer/ams_backend_afc_jobs.cpp#lane_load_refusal_locked`). A virtual switch
with no filament seen at the toolhead gets "Turn off bypass mode to load from a lane"; a
hardware switch, which the screen cannot turn off, or a strand the toolhead sensor sees gets
"Remove the bypass spool". `can_load_lane()` answers in advance so `plan_load()` refuses
before any preheat or homing, except for a strand the toolhead sensor sees, which it leaves
to the planner's own BypassLoaded refusal. `disable_bypass()` refuses while that strand is
there, since the next lane tap would feed into it. Only a single-extruder machine can confirm a
strand: a toolchanger's toolhead reading is whichever head reported last, so it is treated like a
machine with no toolhead sensor. A stuck toolhead sensor therefore blocks turning bypass off from
the screen; `SET_FILAMENT_SENSOR SENSOR=virtual_bypass ENABLE=0` at the console still does it. With bypass off, filament at the
toolhead sensor and no lane loaded, AFC only logs it at PREP and carries on, which leaves the
UI with a toolhead that reads full and a unit that reads empty.

**An engaged bypass is the selected path; the toolhead sensor says whether it is fed.** While
`bypass_state` is true, `AmsBackendAfc::apply_bypass_to_system_info()`
(`src/printer/ams_backend_afc_status.cpp#apply_bypass_to_system_info`) sets `current_slot` to -2, and
`filament_loaded` from the toolhead sensor (`tool_start_status` or `tool_end_status`) when
configfile shows an `AFC_extruder` with one wired, or true when none is. `bypass_state` is a
mode switch, not a sensor: it stays on after the spool is pulled out, so an empty toolhead
sensor always wins. The AMS panels draw bypass filament to the nozzle only when
`helix::ui::bypass_filament_at_toolhead()` (`include/ui_bypass_spool_widget.h`) agrees, and
redraw on `ams_filament_loaded` while the slot stays -2. It runs after every writer that
derives those two from the lanes (`apply_afc_state()`, `apply_lane_data()`, and before
`apply_mount_state()` in `handle_status()`), because AFC keeps sending lane-only frames
while bypass is on and each of them would otherwise put the system back on "no lane, nothing
loaded". That state is what enables **Unload** for the external spool: with the nozzle hot,
the tap sends AFC's `TOOL_UNLOAD`, which AFC turns into the stock unload ("Bypass detected,
calling manual unload filament routine"). Disengaging releases the slot: a frame whose
`bypass_state` goes from true to false, even a lone delta carrying nothing else, sets
`current_slot` back to -1 and `filament_loaded` to false when the bypass was the one holding
them, and the next lane frame states what is really loaded.

`recovers_filament_on_resume()` is left at its `kTraits` default (`false`), so an AFC runout
gets the dialog with manual **Load** kept prominent, because Resume alone does not re-feed.
`supports_per_tool_spool_assignment()` is not overridden either; it falls through to
`is_tool_changer(get_type())`, which is false for AFC.

**Homing delegation.** With `[AFC] auto_home: True` in AFC.cfg, AFC's
macros home-if-needed themselves. `AmsBackendAfc` surfaces this via
`AmsBackend::delegates_homing_to_printer()` (false until AFC.cfg has
loaded), and `AmsSubscriptionBackend::ensure_homed_then()` then sends no G28 of its own.
With it off, an unhomed printer gets a `G28` before the command, without asking: the tap is
the consent. Distinct from `filament_ops_self_home()`, which governs
paused-print refusal.

### AFC DEV unit and lane fields

AFC's DEV branch adds unit types and lane commands that v1.2.0 lacks. Each one below is
read or sent only where the firmware shows it has it, so a v1.2.0 install sees no change:
a status field counts once its key is published, a command once `printer.gcode.help`
lists it (`AmsBackendAfc::detect_afc_commands`).

#### ACE Pro units (`AFC_ACE <name>`, `AFC_ACE2 <name>`)

An ACE Pro run through AFC (AFC_ACE.py, AFC DEV c2103dc) is a unit of type `ACE` or `ACE2`
whose lanes are `AFC_lane` objects. Its unit object adds the hub's own readings on top of
the usual `lanes` / `extruders` / `hubs` / `buffers`:

| Field | Meaning | Lands on |
|-------|---------|----------|
| `ace_dryer` | Dryer status word. `""`, `stop`, `stopped`, `stopping`, `idle`, `off` and `none` mean no cycle (AFC_ACE.py `_DRYER_IDLE`) | `DryerInfo::active`; its presence makes `DryerInfo::supported` |
| `ace_dryer_target` | Setpoint, °C | `DryerInfo::target_temp_c` |
| `ace_dryer_duration` / `ace_dryer_remain` | Cycle length and time left as the firmware states them: time left in seconds, length in minutes on the ACE Pro and seconds on the ACE 2 Pro (`src/printer/ace_slot_parse.cpp#dryer_duration_minutes`) | `DryerInfo::duration_min` / `remaining_min` |
| `ace_temp` | The box's temperature | `AmsUnit::environment` and `DryerInfo::current_temp_c` |
| `ace_humidity` | Relative humidity (the ACE 2 always; the ACE Pro when its status carries it) | `AmsUnit::environment` |
| `ace_status` / `ace_action` | `busy` while the ACE moves filament, and what it does: `feeding(slot N)`, `preloading`, `rollback(slot N)`, `unwinding` (AFC_ACE.py `_derive_action`) | `SlotInfo::motion` of the lane drawing from slot N, through `afc::lane_drive` and `lane_motion_for`: feeding or preloading a lane that holds filament moves it toward the hub, rollback or unwinding moves it back; a lane whose status is `Ejecting` moves back whatever the ACE does. The firmware's periodic rewind of an empty slot moves no lane. A lane `Ejecting` while AFC is busy is also the operation's working lane |

`afc::parse_unit_object` reads them into `afc::AceUnitDelta`, and
`AmsBackendAfc::apply_ace_unit` keeps them per unit across deltas and reorganizes. The
backend is an `IDryer`: `get_dryer_info(unit)` answers for the ACE units that have published
`ace_dryer` and reports no dryer for every other unit. Its limits are the ACE Pro's
(`helix::ace::ace_pro_dryer_info`); AFC also caps `TEMP` at the unit's `max_dryer_temperature`
(55 °C by default).

| Action | Command |
|--------|---------|
| Start | `AFC_ACE_DRY UNIT=<name> TEMP=<°C> DURATION=<minutes>`. Refused while anything is under way (`src/printer/ams_backend_afc_jobs.cpp#dryer_start_gcode_locked`); a stop is not. `FAN` is left at AFC's default: the ACE Pro firmware ignores it and runs its fan at 7000 rpm. `ROTATE=1` with the overlay's Rotate on, offered where the unit publishes `ace_dry_rotate` |
| Stop | `AFC_ACE_DRY_STOP UNIT=<name>` |
| Change temp or time | Stop, then start again with what is left (`src/ui/filament/ui_ams_environment_overlay.cpp#restart_cycle`) |

AFC also registers a `temperature_ace` sensor type for `[temperature_sensor]` sections; such
a sensor is an ordinary Klipper temperature sensor and needs nothing AFC-specific.

#### Bambu AMS units (`AFC_BambuAMS <name>`)

A Bambu AMS run through AFC by a BridgeBox (AFC_BambuAMS.py on the `BridgeBox`
branch of [J0eB0l/AFC-Klipper-Add-On](https://github.com/J0eB0l/AFC-Klipper-Add-On)) is a
unit of type `BambuAMS` whose lanes are `AFC_lane` objects. Its unit object adds the AMS's
dryer and climate:

| Field | Meaning | Lands on |
|-------|---------|----------|
| `has_heater` | Whether the unit can dry: true on an AMS 2 Pro or AMS HT, false on an AMS or AMS lite. Its key is what makes the unit read as a Bambu AMS | `DryerInfo::supported`, with `dry_max_temp` above 0 |
| `dry_max_temp` | The hottest it dries at, °C: 65 on an AMS 2 Pro, 85 on an AMS HT | `DryerInfo::max_temp_c` |
| `drying` | A cycle runs | `DryerInfo::active` |
| `dry_target` | The cycle's setpoint, °C; null with no cycle | `DryerInfo::target_temp_c` |
| `dry_remaining` / `dry_minutes` | Time left in seconds, rounded up to minutes, and the cycle's length in minutes; null with no cycle | `DryerInfo::remaining_min` / `duration_min` |
| `dry_rotate` | 1 while the cycle turns the spools | `DryerInfo::rotating`: the overlay shows Rotate on, so a cycle it restarts still turns them |
| `temperature` / `humidity` | The box's readings | `AmsUnit::environment`; the temperature is also `DryerInfo::current_temp_c` |
| `ams_model` | The hardware: `ams1`, `ams2`, `ht`, `lite`, or `boxed` for an AMS of unknown generation | `AmsUnit::model`, which picks the unit's drawing |
| `fw_version` / `fw_model` | The firmware the unit reports; null until it answers. A BMCU runs as an `ams1`, but its firmware is `AMS08` at version 10 or later, or at 00.00.00.00 (`afc::is_bmcu_firmware`) | `AmsUnit::model` reads `bmcu` |

`afc::parse_unit_object` reads them into `afc::BambuUnitDelta`, and
`AmsBackendAfc::apply_bambu_unit` keeps them per unit. A unit with no heater still
publishes its climate, so it shows as a passive box. A null `temperature` or `humidity` drops
the reading. The dryer takes 35 °C up to `dry_max_temp` and up to 24 hours: AFC refuses a `TIME`
over 1440 minutes, while the 35 °C floor is HelixScreen's own (AFC takes any `TEMP` from 0).

| Action | Command |
|--------|---------|
| Start | `AFC_BAMBU_HEATER_START UNIT=<name> TEMP=<°C> TIME=<minutes>`, and `ROTATE=1` with the overlay's Rotate on. The unit turns every spool free to spin (AFC drops the flag while a lane has filament in the feeder), so the dryer reports `supports_rotation` without `supports_gate_selection` and the overlay offers Rotate with no lane chips |
| Stop | `AFC_BAMBU_HEATER_STOP UNIT=<name>` |
| Change temp or time | The overlay stops the cycle and starts it again with what it shows |

#### Filament switches (`AFC_BridgeBox_switch <name>`)

A filament switch (AFC_BridgeBox_switch.py on the `BridgeBox-Switch` branch of the
same fork) routes the lanes of the units on its two inlets to either of two extruders, its
outlets. It is not a unit: `required_status_objects()` subscribes it for `answering`,
`calibrated`, `outlets` (outlet letter to AFC extruder) and `lanes` (lane to the AFC
extruder it loads into now), which `afc::parse_switch` reads.

Through `ILoadHeadChoice`, `AmsBackendAfc::load_heads_for_slot()` offers a lane on a switch that answers and is
calibrated both outlets' heads, the one the lane feeds now first. It offers nothing where an
outlet is on no head the backend knows. With two heads offered, the AMS panel's Load
(`AmsOperationSidebar::handle_load_with_preheat`) asks which before anything moves, and
`load_into_head()` runs that one load with the pick in its `JobRequest`, so nothing of it is left
for a later load, refused or not. Picking the other head sends two scripts:

```
AFC_BRIDGEBOX_SWITCH_ASSIGN LANE=<lane> EXTRUDER=<extruder> UNLOAD=1
CHANGE_TOOL LANE=<lane>
```

The assign moves the lane to that extruder, unloading it first where it is loaded, and AFC
keeps the choice outside a print. Outside a print a refused assign raises, which ends the load.
In a paused print AFC reports the refusal as its own error and still answers ok
(AFC_BridgeBox_switch.py `_refuse`), so Klipper's answer proves nothing: `AmsBackendAfc::send_job()`
sends the assign alone, waits with `M400` until Klipper's queue is through, asks for the switch's
`lanes` and `pause_resume`, and sends the `CHANGE_TOOL` only when they show the lane on the picked
head's extruder. Otherwise the load ends in ERROR and nothing is loaded. The assign can take
minutes, so the print is checked again: a load asked for in a paused print ends the same way once
the print is no longer paused (a Resume from any screen), as does any load while a print runs, and
an assign that outlasts its command timeout, once Klipper is through it. Picking the head the lane
feeds now sends the load alone.

#### Spool tags from ACE and CFS units

Two DEV unit types read RFID tags themselves and publish what they read on the unit object:

| Unit | Field | Read as |
|------|-------|---------|
| ACE (`AFC_ACE`) | `ace_slots[]`: `index`, `rfid`, `material`, `color` (`[r,g,b]`), `sku`, `uid` | A slot whose `rfid` is `2` (identified) states its material and color, read with the ACE backend's own slot readers (`helix::ace::read_tag_state`, `read_slot_material`, `parse_slot_color`). Any other `rfid` is no reading. The lane is matched to its slot by `AFC_lane.lane`, its 1-based position in the unit (AFC_ACE.py `_build_slot_map`) |
| CFS (`AFC_CFS`, 1e400e2) | `cfs.lanes.<lane>.tag`: `material`, `color` (bare hex), `weight` (g), `spool_id`, or null | Material, color, weight as the spool's total, and a Spoolman spool id above 1. A null tag (the last read found none) clears the lane's reading |

`AmsBackendAfc::tag_reading()` returns that tag and nothing else, so the spool editor's tag
view and Reset to tag work as on the native ACE and CFS backends. A TD-1 scan is the slot's
measurement (`scanned_color_rgb`), shown on the editor's own Measured row. AFC applies a tag itself (`SET_COLOR` / `SET_MATERIAL` /
`SET_SPOOL_ID`), so nothing here writes one back.

#### Scanning a tag on request (`AFC_RFID_scan`)

The `AFC_RFID_scan` object's `lanes` names every lane with a tag reader, each true while a read
can run. The backend answers `IRfidScan` (`include/ams_rfid_scan.h`) from it: **Scan Spool Tag**
in the slot menu shows on those lanes and sends `AFC_RFID_SCAN LANE=<lane>`. What it reads
arrives as the lane's ordinary spool data.

#### Unit drawings

The `kShellRows` table in `src/ui/filament/ams_unit_shell.cpp` matches AFC's type token at the
start of the unit's name: an `ACE <name>` or `ACE2 <name>` unit draws as the ACE Pro (one
drawing serves the ACE Pro and the ACE Pro 2), and a `CFS <name>` unit as the CFS. A
`Claymore <name>` unit (the HTLF 2) has its own drawing, and `AFC_BambuAMS` and BMCU units
draw as the model AFC reports. A `canvas <name>` unit draws as the Elegoo CANVAS.

#### Elegoo CANVAS (`AFC_canvas <name>`)

[OpenCentauri COSMOS](https://github.com/OpenCentauri/cosmos) runs the CANVAS, the four-lane
unit of the Centauri Carbon 2 Combo (also fitted to the Centauri Carbon), through a fork of
AFC: `suchmememanyskill/AFC-Klipper-Add-On` branch `DEV`, pinned by COSMOS's
`meta-opencentauri/recipes-data/klipper-afc-addon/afc_0.1.bb` (SRCREV
`b1e8e18ba0a155440f5903b6e1a7c07dd4ba7bc4` as read). The fork adds AFC_canvas.py
(`afcCanvas(afcUnit)`, type `canvas`) and AFC_canvas_lane.py
(`AFCCanvasLane(AFCLane)`, a DC motor per lane with a hall odometer, white and red LEDs).
COSMOS includes `canvas.cfg` (per model, under `klipper-afc-addon/files/centauri-carbon-{1,2}/`)
when `elegoo_canvas = True` in `cosmos.conf`; it keeps AFC's config read-only in
`/etc/klipper/config/extras-readonly/`, so there is no `AFC/AFC.cfg`. On any AFC install, a
config-backed device action whose file the printer answers is not there (`AfcConfigManager`
`LoadState::Missing`), or whose hub's `[AFC_hub]` section no AFC file holds, is dropped. A fetch
(or the listing of `AFC/`) that fails for another reason is retried once, and then its actions stay, disabled with "Could not
read the AFC config"; while a fetch is pending they read "Loading configuration...".

| Object | What it is |
|--------|------------|
| `AFC_canvas CANVAS_1` | The unit: AFC_unit's `lanes`, `extruders`, `hubs`, `buffers` |
| `AFC_canvas_lane CANVAS_1`..`_4` | The lanes (T0-T3, `dist_hub` 1200, a prep sensor, no load sensor). Each registers itself again as `AFC_lane <name>` and `AFC_stepper <name>` (`_register_frontend_compat_aliases`): one Python object under three names. Its status adds `canvas_motor`, `odometer_count`, `odometer_distance` |
| `AFC_hub toolhead_4way_hub` | The combiner, at the toolhead: its switch is the toolhead's pre-gear sensor (`hotend:PB1` on the CC2), `afc_bowden_length` 8 mm |
| `AFC_extruder extruder` | `pin_tool_start` on the same pin, no `tool_end` |
| `canvas_rfid CANVAS_1` | The unit's one RFID reader (COSMOS's canvas_rfid.py) |

What HelixScreen does with it:

- **Each lane once.** `afc::is_unit_lane_class_object` keeps `AFC_<type>_lane <name>` out of
  the unit objects in discovery, and `afc::distinct_status_objects` subscribes each lane under
  `AFC_lane` only (`src/printer/afc_status_parse.cpp#distinct_status_objects`).
- **Lanes numbered 1-4.** The unit prints 1-4 over its lanes and names them `CANVAS_1`..`_4`,
  so an all-CANVAS system sets `AmsSystemInfo::lanes_count_from_zero` false over AFC's
  count-from-0 default (the user's own choice still wins). One row of `kAfcUnitTypeRows` in
  `src/printer/ams_backend_afc.cpp` holds what a unit type differs in.
- **No calibration.** AFC_canvas answers `UNIT_CALIBRATION`, lane, bowden and TD-1
  calibration with "Canvas does not support calibration", so the calibration wizard is
  disabled when every unit is a CANVAS (the same row).
- **No bowden length sent.** The 8 mm hub-to-gears length lies below the bowden slider's
  100-2000 mm range, and CANVAS co-feeds that length past the toolhead sensor on every load.
  On any AFC unit, a slider whose value is outside its range stays, disabled, with its value
  and why ("Set to 8 mm in the config, outside this control's range"), and the backend's
  `bowden_length_` is unset until a hub's status states it, so the bowden sliders sit disabled
  and `SET_BOWDEN_LENGTH` is refused until then. A disabled action is refused by
  `device_action_refusal`, so neither path can send a value.
- **No Reset Motor Timer.** AFC registers `AFC_RESET_MOTOR_TIME` only for a lane with an
  espooler motor (AFC_assist.py); CANVAS lanes have none, so an all-CANVAS system drops the action.
- **RFID.** COSMOS's `canvas_rfid.cfg` applies a scan to the next lane loaded within 120 s
  (`AFC_POST_PREP`), or to the lane picked in its action prompt, with `SET_COLOR`,
  `SET_MATERIAL`, `SET_WEIGHT` and `AFC_SET_SPOOL_TEMP`: the lane fields above carry it, and
  nothing reads `canvas_rfid` directly.
- **Cold unload.** COSMOS's `afc.cfg` renames `TOOL_UNLOAD` and adds `COLD_UNLOAD=1` when the
  printer is idle and the nozzle cold (`supports_cold_unload: True`); the backend sends
  `TOOL_UNLOAD` without preheating, so this needs nothing from it.
- **Load and unload.** `canvas_tool_load` / `canvas_tool_unload` run behind the usual
  `CHANGE_TOOL` / `TOOL_LOAD` / `TOOL_UNLOAD` / `LANE_UNLOAD`; `[AFC] tool_cut` is on with
  `CUT_FILAMENT`.

None of this has run against a real CANVAS: `tests/fixtures/afc_canvas_cc2.json` is built from
the configs and `get_status()` methods above, and `HELIX_MOCK_AMS=canvas` (the `cc2` persona's
default) publishes the same objects.

#### Lane temperatures, vendor and filament name

`AmsBackendAfc::apply_user_edit` sends two more lane commands when `printer.gcode.help`
lists them. Both are LANE-keyed mux commands, which Klipper lists once under the bare name.

| Command | Since | Sent when |
|---------|-------|-----------|
| `AFC_SET_SPOOL_TEMP LANE=<lane> EXTRUDER_TEMP=<°C> BED_TEMP=<°C>` | v1.2.0 (b11084e) | An edit changes a stated temperature. AFC holds one nozzle temperature, so it gets the middle of the slot's range, the value the UI preheats to; a temperature the edit does not state is left out. AFC heats to it on load (AFC.py `_get_default_material_temps`), before its material default |
| `SET_FILAMENT_INFO LANE=<lane> VENDOR="<vendor>" NAME="<name>"` | DEV (a7828f3) | An edit changes the vendor or name, or HelixScreen's record still holds one AFC was never sent. NAME is the catalog product the edit picked, else the lane's own filament name; AFC reports it back as `filament_name`. Values are always quoted (an unquoted apostrophe opens a quote for Klipper's tokenizer) and must pass `IMoonrakerAPI::is_safe_text_param`; an empty value clears the field on AFC |

Neither goes out for a Spoolman-linked lane: AFC's `set_spoolID` fills temperatures,
vendor and name from Spoolman, and that fetch lands after anything sent with the edit.
An unlink sends both again whether or not the edit changed them: its empty `SET_SPOOL_ID`
runs AFC's `clear_values()`, which wipes the temperatures, vendor and name the editor keeps
(a lane with `remember_spool` keeps them, and the resend is harmless there).
When `SET_FILAMENT_INFO` is sent, the lane's `helix-screen-afc-overrides` record no longer
keeps the vendor and name; AFC publishes them (`spool_vendor`, `filament_name`) and clears
them with the rest of the spool on a swap. A vendor or name the command cannot carry (a `#`,
a quote, non-ASCII) stays in the record as before.

#### AFC's own prompts

An `AFC.message` toast is held back (it goes to the notification list only) while one of
AFC's action prompts is on screen, since the prompt already tells the user. AFC's prompts
carry nothing that marks their origin: AFC_respond.py writes plain
`// action:prompt_begin <title>` lines. So `afc::is_afc_prompt_title` decides by title: a
title naming AFC, any calibration or TD-1 title (`Toolhead Calibration`,
`tool_stn Calibration`, `Cutter Retract Calibration`, `<unit> Calibration`, ...), or one
of the fixed toolhead-load titles (`Loading Lane`, `Unloading Lane`, `Checking toolhead
temperature`, `Moving extruder`, `Iteration Count`). A new AFC prompt title outside those
shapes toasts until it is added there.

### AFC Version Reporting

`afc_version_` is **display and diagnostics only. Never gate behavior on it.** AFC has no
trustworthy version signal:

- The `afc-install` database namespace has been an orphan since AFC's `7d20db7` (mid-2025),
  so `detect_afc_version()` finds nothing on any current install.
- `AFC_VERSION` is a hand-bumped literal that sat at `1.1.37` through the whole v1.2.0 release.
- v1.2.0's own `get_status()` publishes no version key at all. AFC's DEV branch publishes
  `version` on the `AFC` object (and in `system`) since AFC #804 (`bfe7ba2`), 1.2.14 at the
  time of writing. It is still the same hand-bumped literal, so it stays display-only.
- A live BoxTurtle reported `"1.0.0"` while running v1.1.0.

Capabilities therefore come from **feature detection**, not comparison:

| Hook | What it inspects |
|------|------------------|
| `AmsBackendAfc::status_has_modern_fields()` | `filament_name` / `multi_color_hexes` / `initial_weight` on a lane status. All three ship from one `if not save_to_file:` block in `AFC_lane.get_status()`, so any one proves the whole block. Only meaningful on a **complete** status object, the subscription's first baseline frame; every later frame is a delta where an absent key means "unchanged". |
| `AmsBackendAfc::probe_feature_level()` | Queries one lane object directly (never a status frame) to obtain that baseline. |

**What a pre-v1.2.0 install actually loses depends on Spoolman, and the advisory says so.**
Only one of the three missing capabilities is unavailable by any other route:

| | pre-1.2.0 **with** Spoolman | pre-1.2.0 **without** |
|---|---|---|
| Filament name / vendor | **Available** — `SpoolmanManager::find_identity()` resolves them from the lane's `spool_id`, and `resolve_filament_label()` (`ams_state.cpp`) already consumes it. Bundle L53W5PKG rendered "LDO Industry Blue" on a pre-1.2.0 lane. | Needs the upgrade |
| Weights | Available — the Spoolman poll updates slot weights directly | Needs the upgrade |
| Multi-color swatch | **Needs the upgrade.** The automatic lane sync only ever takes `multi_color_hexes` from `lane_data`; `apply_spool_to_slot()`, the one path that copies Spoolman's copy of it, serves manual external-spool assignment rather than the AFC lane refresh. | Needs the upgrade |

So the toast leads with multi-color and qualifies names as needing Spoolman otherwise. It is
deliberately **not** branched on `is_spoolman_available()`: the feature probe and Spoolman
discovery both land during startup with no ordering guarantee, and the notice is latched to
fire once ever, so a mis-timed read would pin the wrong variant permanently.

The `AFC` / `lane_data` database query follows the same rule: `on_started()` calls
`query_lane_data()` **unconditionally**, because there is no reliable flag to gate on.
AFC's `lane_data_enabled` reports whether Moonraker has the (now unused) `[lane_data]`
section, not whether the namespace holds data; `send_lane_data()` writes regardless. A
live BoxTurtle on 2026-07-26 had `lane_data_enabled=false` with a fully populated
namespace. Lanes are initialized from `PrinterCapabilities` discovery first, so the query
only ever supplements colors / materials / spool ids; a missing namespace just errors and
the probe stays silent.

---

Part of the filament system - see [FILAMENT_MANAGEMENT.md](FILAMENT_MANAGEMENT.md) for the shared architecture, slot metadata, and endless spool model.
