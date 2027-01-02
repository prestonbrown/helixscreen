# Tool Changer Filament Backend

viesturz/klipper-toolchanger swaps complete toolheads on the carriage - each "slot" is a
toolhead with its own extruder, not a filament lane. Topology is
`PathTopology::PARALLEL` (each tool is its own path; no hub or selector); the slot count
is the number of discovered `tool T*` Klipper objects.

## Tool Changer (viesturz/klipper-toolchanger)

Physical tool changers have multiple complete toolheads that are swapped on the carriage, fundamentally different from filament-switching systems.

### Detection

Tool counts come from three sources, in descending authority
(`src/printer/printer_discovery_parse.cpp#parse_objects`):

1. **`tool T*` objects** - created by klipper-toolchanger, and authoritative: a
   klipper-toolchanger name is arbitrary and `ASSIGN_TOOL` can remap it, so real objects
   are never overwritten by anything below.
2. **The changer extra's own count** - for a changer running *without*
   klipper-toolchanger. Only MedusaHC exposes one today
   (`docs/devel/FILAMENT_BACKEND_MEDUSAHC.md`).
3. **Extruder heaters** - the fallback for a machine presenting one heater and one
   extruder motor per tool. Names become the G-code tool numbers `T0`, `T1`, ... Counted
   through `helix::is_extruder_name()`, so `extruder_stepper` sections do not inflate it
   and a Chimera/cyclops mixing hotend stays one tool.

`AmsType::TOOL_CHANGER` is registered whenever the printer has tools and either the
`toolchanger` object or more than one of them - a multi-extruder machine with no filament
system is a parallel-topology multi-tool printer whether or not anything calls itself a
changer, and registering it is what gives it slots, per-tool spool identity and the
filament panel's tool selector (prestonbrown/helixscreen#1350). A real MMU always wins:
the tool-changer arm is last in the detection chain.

Swap commands follow from the same fact. `SELECT_TOOL`/`UNSELECT_TOOL` exist only where
klipper-toolchanger does; without it the swap is plain `T<n>`, which Klipper maps to
`ACTIVATE_EXTRUDER` and a changer extra overrides with its own. `toolchanger_addon::
resolve_tool_commands()` answers this, and the provider table only has to name what
differs - the unmount, which a machine whose tools are plain extruders does not have, or a
`SELECT_TOOL` that takes other arguments than klipper-toolchanger's (Reforge, below).

**Fixed heads.** Several extruders with no changer of any kind (IDEX, several hot ends on one
carriage) are heads that never leave the machine. `toolchanger_addon::fixed_head_extruders()`
names them in slot order; it is empty for klipper-toolchanger, for every provider in
`toolchanger_addon.cpp`, and for a printer with `tool` objects of its own, whose heads may
dock. The backend then seats the tool `toolhead.extruder` names, answers `heads_are_fixed()`
true and `carriage_can_be_empty()` false, so nothing offers Pick up or Park. The backend has no
feed for these heads (`head_filament_ops()` answers Manual): a Load or Unload runs the macro the
user chose in Standard Macros, and without one the screen says to do it by hand and sends nothing.
The Filament panel sends another head's `T<n>` before an operation aimed at it. IDEX copy and mirror modes still read
as one active head (prestonbrown/helixscreen#1201), so a runout sensor on either head counts
while a print is paused, and bed drying does not take the active head as loaded. A home-built changer with real docks and
no Klipper tool objects counts as fixed heads too, so T0 reads as active after a boot with
every tool docked.

### Key Differences from Filament Systems

- Each "slot" is a complete toolhead with its own extruder
- No hub/selector -- path topology is `PARALLEL`
- Mounting a tool (Pick up, a slot select) is a tool change. Load moves filament, and only where
  the firmware publishes a feed or the machine feeds through the mounted tool (MedusaHC);
  elsewhere Load and Unload are done by hand
- No bypass mode (each tool IS the path)
- A slot is always the same physical tool; only the G-code number that selects it can move

### Klipper Objects

**Global** (`toolchanger`):

| Variable | Type | Description |
|----------|------|-------------|
| `status` | string | "ready", "changing", "error", "uninitialized", "initializing" |
| `tool` | string | Current tool name ("T0") or null |
| `tool_number` | int | Current tool number (-1 if none) |
| `tool_numbers` | int[] | All tool numbers, ascending [0, 1, 2] |
| `tool_names` | string[] | Each tool's config section, in `tool_numbers` order ["tool T0", "tool T1", "tool T2"]. Discovery orders the slots by it (below) |

**Tool order.** Slots follow the Klipper tool numbers in order, and a slot is selected by
the name of its `[tool ...]` object, `SELECT_TOOL TOOL="tool <name>"`. The objects list names the tools but not their numbers, so discovery
sorts them naturally (T2 before T10) and then, once the subscription's first status
arrives, puts them in `toolchanger.tool_names` order
(`PrinterDiscovery::order_tools_by_number`). `[tool Right]` numbered 0 therefore takes
slot 0 ahead of `[tool Left]` numbered 1. Tools with no `tool_number` follow the numbered
ones. Numbers with gaps (0, 1, 5) still map slot by position: slot 2 mounts the third tool,
and is labeled with that tool's own number, `T5`, where labels are T numbers (below).

**Tool number style.** A rig whose `[tool]` sections are all named `T<n>` is labeled that way
on its docks, so the backend answers `ToolNumberStyle::Gcode` and the nozzle badge, the
other-tools chip and "Nozzle T1" spell the tool "T0", "T1" instead of "1", "2"
(`helix::toolchanger_addon::tool_number_style()`, stored by `set_discovery()` into
`traits().tool_number_style`). It takes `has_tool_changer()`: discovery invents `T<n>` names
for a multi-extruder printer with no `[tool]` sections, and those say nothing about the
machine. One configured name (`[tool Left]`) keeps the whole rig 1-based, as does any machine
a provider in `toolchanger_addon.cpp` claims (MedusaHC, the Z-Mod Creator 5, among others),
whose labeling is not known to be `T<n>`. A provider row that sets `labeled_by_gcode` (the
Sovol M1D) is the exception. The per-printer Tool Numbers setting overrides the answer
(`docs/devel/TOOL_ABSTRACTION.md` § "Names and labels").

**Per-tool** (`tool T{n}`):

| Variable | Type | Description |
|----------|------|-------------|
| `active` | bool | Is this tool selected? |
| `mounted` | bool | Is this tool mounted on carriage? |
| `gcode_x_offset` | float | X offset — settable at runtime with `SET_TOOL_PARAMETER T=<n> PARAMETER=gcode_x_offset VALUE=<mm>`, persisted with `SAVE_TOOL_PARAMETER T=<n> PARAMETER=gcode_x_offset` + `SAVE_CONFIG` (see `include/tool_offsets.h`) |
| `gcode_y_offset` | float | Y offset — same, `PARAMETER=gcode_y_offset` |
| `gcode_z_offset` | float | Z offset — same, `PARAMETER=gcode_z_offset` |
| `extruder` | string | Associated extruder name |
| `fan` | string | Associated fan name |

### G-code Commands

| Command | Action |
|---------|--------|
| `SELECT_TOOL TOOL="tool <name>"` | Mount the slot's physical tool (what a slot tap sends). `TOOL=` takes the full object name, quoted for its space. `SELECT_TOOL T=<n>` would look `n` up in the table `ASSIGN_TOOL` writes, so a remap left from a mapped print would mount another hot end |
| `ASSIGN_TOOL TOOL="tool <name>" N=<n>` | Make G-code `T<n>` mount that physical tool (a remap). Keyed on the same full object name. klipper-toolchanger deletes the lookup entry under the tool's previous number whichever tool holds it, so a number held by another tool is taken as a swap through a spare number (`plan_tool_assignment_locked()`): the holder parks on the spare, the tool takes `n`, the holder takes the tool's old number (a tool with no number has none to give, so its holder stays on the spare). A single `ASSIGN_TOOL` there leaves a number unassigned while the listing still shows it, and the next pickup's `VERIFY_TOOL_DETECTED T={tool.tool_number}` fails with "Tool #n is not assigned" (#2297). Each plan, and a whole reset, goes out as one newline-joined script so nothing runs between its lines. The spare is 1000 or more (`kSpareToolNumberBase`), past any slicer's tool numbers: Klipper keeps the `T<spare>` command it registers until a restart, and that command selects no tool, so it would dock the mounted one. The tool map, home numbers and remap targets ignore numbers from 1000 up, and a holder left parked (the tool taking its number had none to give) moves later plans past its spare |
| `UNSELECT_TOOL` | Park the current tool (`park_active_tool()`) |
| `T{n}` | Tool change macro |

### Initialization states

`initialize_on` (klipper-toolchanger config) decides what a cold boot does, and the two
non-settled states are easy to get wrong:

- `uninitialized` -> `AmsAction::RESETTING`, which `is_busy()`, so the precondition gate
  refuses a tool tap until Home or Recover in Device Operations sends `INITIALIZE_TOOLCHANGER`. With `initialize_on: manual`
  (what MedusaHC ships) Klipper would reject the select anyway; with the default `first-use`
  the select would have initialized the changer by itself. A machine whose homing runs
  `INITIALIZE_TOOLCHANGER` (`ToolCommands::homing_initializes`) reads idle until every axis is
  homed, since a tool change homes first; uninitialized after that is a failed swap.
- `initializing` -> `AmsAction::RESETTING`. It homes and moves the carriage.

### Who says what is running

The filament engine (`include/ams_engine_backend.h`) owns an operation of ours from the tap
until Klipper answers its script: one at a time, and a refusal ends in an error with the
printer's words. `AmsBackendToolChanger::plan_job_locked()` only says what to send. A mount of
the tool already on the carriage moves no status field, so that answer is its only end.

What the changer says of itself is kept beside it (`report_changer_locked()`): the status
word, the dock sensors, the console markers, the afclite fault. `show_operation_locked()` lays
it over our job, so a fault shows at once. A changer that says when it is done
(`toolchanger.status`, or a phase word from a source that has said `idle`) is believed over the
answer: a swap it still reports goes on after the script has ended, or was refused because
another client's swap runs. A mount-to-feed run is a sequence of its own and shows its own
action over both.

**What an operation does around its command.** A mount, park, load or unload homes an unhomed
printer first (`G28`, no question asked); `INITIALIZE_TOOLCHANGER` does not. A mount and a park are
refused while the dock sensors cannot name the mounted tool, and a park also while a print is
paused. A load or unload that worked starts the delayed cooldown of that head's own heater. A mount, a park
and a failure start none, and a mount-to-feed run turns its heaters off itself.
Cancel is offered only for a mount-to-feed run: a swap is not stopped part way.

An edit of the tool number is sent as `ASSIGN_TOOL` once the rest of the edit is accepted.
Where the firmware holds color and type (Z-Mod), an edit it refuses, or that cannot be sent, goes
back whole.

### Path Topology

`PathTopology::PARALLEL` -- Each slot has its own independent path to a separate toolhead. No converging path visualization needed.

### Capabilities

| Feature | Supported | Editable |
|---------|-----------|----------|
| Endless Spool | Z-Mod Creator 5 only | `Available` / `FirmwareManaged` / `ReadOnly`, provider `"zmod"` (see the Z-Mod section below); `Unsupported` on every other tool changer |
| Tool Mapping | Yes | With klipper-toolchanger: `RemapStrategy::Native` - `set_tool_mapping()` emits `ASSIGN_TOOL TOOL="tool T{n}" N={tool}` (three in one script when the number is another tool's: a swap through a spare number), so a G-code T-number can point at any physical tool. `parse_toolchanger_state()` resolves `tool_number` back through the forward map. Without it (`tool_commands_.present`, the machine swaps with its own `T<n>` commands): `RemapStrategy::GcodeRewrite` - the job file is rewritten before printing, which needs the HelixPrint plugin. See [the remapper](FILAMENT_MANAGEMENT.md#gcode-tool-remapper) for what that rewrite does and does not move. With `ASSIGN_TOOL` each toolhead answers to one number (`lane_answers_to_one_tool()`), so the print start refuses a map that puts two of the file's tools on one toolhead, by pick or by leaving a used tool on the toolhead another was moved to (`gate_shared_lane_remap`). The gate reads each tool's lane from `print_start_lane_sent()`, the rule the sender uses, and does not run for a reprint, which writes no table |
| Bypass Mode | No | Not applicable - each tool is its own path. [The force override](FILAMENT_MANAGEMENT.md#bypass-visibility-and-the-force-override) shows the external spool for tracking only |
| Spoolman | Fields only | `spoolman_id`/`spoolman_vendor_id` persist in slot overrides; no toolchanger-specific Spoolman wiring exists in the backend |
| Slot metadata | Yes | The `lane_data` record `T<n>` (writer `helixscreen`) is the tool's identity: material, color, brand, spool id, weights and nozzle/bed temps. The firmware supplies none of it (Z-Mod's `zmod_color` aside, below), so the record is the sole source, read at connect, after each write and on the 10 s poll. A Mainsail `T<n>` record with no `writer` is read and replaced on the next edit. `initialize_tools()` and every status frame paint the slots through the lane resolver (`apply_resolved_lane`) - see [FILAMENT_SLOT_METADATA.md](FILAMENT_SLOT_METADATA.md#tool-changer-is-the-odd-one-out). MedusaHC and INDX inherit this |
| Auto-Heat on Load | Machine-dependent | Yes where the firmware or a mount-to-feed run does the load (Z-Mod with its AFC objects, WonderMaker ZR with the marker macro, MedusaHC); a plain changer has no load to heat for |
| Dryer | No | -- |
| Device Actions | Machine-dependent | None by default. A tool changer with an add-on feeder exposes `open_feeder`/`close_feeder`, and one with a nozzle-clean command `clean_nozzle` - see [FILAMENT_BACKEND_MEDUSAHC.md](FILAMENT_BACKEND_MEDUSAHC.md) |
| Operation step bar | Machine-dependent | Suppressed unless the machine reports phases. A plain klipper-toolchanger has only `toolchanger.status == "changing"`, which is not a sequence, so it renders no step bar rather than the legacy Heat/Feed/Purge one - nothing heats, feeds or purges when the whole hot end is swapped. A changer with an add-on phase source gets a real bar; see [FILAMENT_BACKEND_MEDUSAHC.md](FILAMENT_BACKEND_MEDUSAHC.md) § "The operation step bar" |

### Discovery Sequence

Tool names must be provided via `set_discovered_tools()` before calling `start()`. `set_discovery()` does that from `PrinterDiscovery::tool_names()` when `AmsState::init_backend_from_hardware()` hands it the discovery snapshot.

---

Hotend changers (MedusaHC) run on this backend with add-ons layered on top - see
[FILAMENT_BACKEND_MEDUSAHC.md](FILAMENT_BACKEND_MEDUSAHC.md). A MedusaHC swaps with its own
`T<n>` / `DROP_TOOL` and maps tools by rewriting the file even where klipper-toolchanger
runs beside its controller: klipper-toolchanger only mirrors the docks' tool there.

## Z-Mod on the Creator 5 Pro

A Creator 5 Pro on Z-Mod firmware ([ghzserg/z_c5pro](https://github.com/ghzserg/z_c5pro))
is the same backend speaking a different dialect: FlashForge's own Klipper fork, no
klipper-toolchanger, and Z-Mod's `zmod_color` extra driving the changer. From the UI it is
a 4-tool changer like any other; the row in `src/printer/toolchanger_addon.cpp#providers`
is what supplies everything below.

### Detection

`zmod_color` **and** `gcode_button extruder_grab1` in `printer.objects.list`
(`src/printer/toolchanger_addon.cpp#zmod_c5_detect`, exported as `zmod_c5_present`). Both
halves are required: the AD5X Z-Mod also publishes `zmod_color` but has no carriage grab
buttons, so it cannot match, and `zmod_color` alone would not say which machine this is.
Reforge, the other C5 Pro firmware, has its own provider row, described in
[Reforge on the Creator 5 Pro](#reforge-on-the-creator-5-pro) below. Reforge's master runs AFC
over that changer (`ff-afc.cfg`: one `AFC_Toolchanger Tools` unit, a standalone lane `e<n>` per
head), so there the AFC backend takes the heads instead, as an MMU wins over the tool changer
([Detection](#detection) above); its tagged releases run no AFC and stay on this backend. The
`creator5_afc` mock persona models the first, `creator5` the second. Its tool offsets have their
own row in `helix::tool_offsets`; see [Reforge](#reforge) under automatic tool offset calibration.

### Tool reading

`zmod_color.active_tool_id` maps one-to-one onto `ToolReading::current_tool`
(`include/toolchanger_addon.h#ToolReading`): 0..3 mounted, -1 nothing on the carriage, -2
dock and carriage buttons disagree. A frame without the field is no news, never a clear
(Moonraker republishes only what changed). The -2 rules are the shared ones: the last
known tool is held, the unit shows a sensor error, and the fault is withdrawn by the next
agreeing frame (`src/printer/ams_backend_toolchanger.cpp#apply_tool_sensor_locked`; a -2
mid-swap is transitional, per `sensor_error_is_fault()`).

Z-Mod only recomputes `active_tool_id` inside its own commands. On a release without
[ghzserg/z_c5pro#1](https://github.com/ghzserg/z_c5pro/pull/1) the field reads a stale -2
after every restart, so the unit boots showing a dock sensor error until the first
`_T_IN` / `_T_OUT` / `GET_ZCOLOR` runs. Accepted as-is: the fix is upstream (the PR
computes the field live from the dock and carriage buttons), not a second copy of Z-Mod's
button rule here.

### Commands

| Action | G-code |
|--------|--------|
| Mount | `_T_IN T=<n>` (0-based tool number; the provider's `select_prefix`) |
| Unmount | `_T_OUT` |

Completion is the gcode ack plus the next `active_tool_id`, as for MedusaHC. A refused
`_T_IN` / `_T_OUT` (Z-Mod raises `gcmd.error`) surfaces like a failed `SELECT_TOOL`; tool
state does not move because `active_tool_id` does not.

### Swap phases from console markers

Z-Mod publishes no phase word on a status object; its macros narrate the swap through
respond_info lines instead. The backend subscribes `notify_gcode_response` for this row
alone and classifies the lines (`toolchanger_addon::parse_zmod_marker`, marker text
field-verified in bundle `5WSPTZBL`):

| Marker | Phase word |
|--------|------------|
| `Grab attempt for T<n>: i of N...` | `picking` |
| `X/Y/Z-Offset: ... _T_IN` | `picking` |
| `Unload attempt for T<n>: i of N...` | `dropping` |
| `X/Y/Z-Offset: ... _T_OUT` | `dropping` |

Each maps onto the same picking/dropping vocabulary the MedusaHC controllers publish, so
the action, the direction latch and the step bar ride the existing machinery: a mount is
[Pick up tool], an unmount is [Dock tool], a change is [Dock tool, Pick up tool]. The
direction capability is latched from the provider row itself (`set_tool_sensor`), not
from a first marker, because the step bar snapshots the latch when it is built and a bar
built before the macro's first marker would otherwise pin a
suppressed sequence forever. A firmware build that stops echoing the markers degrades to
no step bar, never a wrong one; the marker text on a live swap is the one piece still
pending hardware verification (prestonbrown/helixscreen#1714).

No marker says a swap has ended. A swap the screen dispatched ends on its gcode ack; one
it did not (an `_T_IN` from the console, the pick a print's start sequence makes) ends
when Klipper's `idle_timeout.state` leaves `Printing` after the marker opened it, since
the swap macro is one G-code command
(`src/printer/ams_backend_toolchanger.cpp#end_marker_swap_on_idle_locked`). A swap
Klipper never reports running (a macro that makes no motion, or a Printing that starts
and ends inside one status batch) ends after `kMarkerSwapQuietGrace` with Klipper not
reading `Printing`; a dropped connection restarts that grace rather than ending the swap.
Mid-print the end is the end of the print, which the tool-change gate refuses anyway
(prestonbrown/helixscreen#2278).

### The afclite shim's status, and what is acted on

Z-Mod 1.7.4+ publishes `zmod_afclite` (aliased `AFC`), and the provider row subscribes
it; on the built-in emulation it subscribes `AFC`, which carries the same fields
(`toolchanger_addon::read_afc_state` reads either). Of its fields, exactly two are acted on, both with semantics a boolean or the
firmware's own string fixes:

| Field | Treatment |
|-------|-----------|
| `error_state` + `message` | A fault the firmware itself reports: raises the ERROR action and surfaces through `current_error()` with the firmware's own wording; clears when the flag clears |
| `current_state` | **Logged, not acted on.** The vocabulary beyond "idle" is unverified on this firmware; the log line is what a field capture during a real load/unload reads, and the mapping that follows is written against that evidence |
| `lanes[].map` (via the `AFC_lane` objects) | Logged when it is not identity — a `SET_MAP` remap is exactly what a bundle should show. Nothing acts on it until a capture says what lane→tool means for head indices |

### T_INFO: the read-only carriage query

`T_INFO` answers where every tool sits and moves nothing (zmod's own doc). The backend
sends it once per edge of `klippy_state` into READY (`AmsBackend::on_klippy_ready()`, the
connect and every restart), or at start when Klipper already reads ready, so a start
ahead of READY never sends a query Klipper refuses (#2091). It parses its rows through
the same console listener as the swap markers: `T<n>: HEAD` names the carriage tool,
`T<n>: home` seats a dock, `ERROR (both)` is the disagreeing-sensors fault, and the
trailing `Offset:` row closes the block — the only place "nothing is on the carriage"
can be stated, which is what clears the stale boot reading on firmware whose
`active_tool_id` only recomputes inside its own commands (the pre-1.7.4 condition).

### Per-head filament presence (Z-Mod 1.7.4+)

`zmod_color.slots[].hasFilament` says whether each head physically holds filament. It
stamps the slot EMPTY only in the docked arm — a docked head whose slot says no filament
reads Empty — and deliberately cannot outrank the carriage (a mounted head that ran dry
is the runout flow's question) or a dock-reported vacancy (the head itself is out of the
machine). `slot_status_tracks_filament()` stays false: the per-head `fd_ex` sensors keep
driving pre-print checks as before.

### Firmware material source

Z-Mod stores each head's material and color in firmwareRes/config/filament.json on the
printer and exports them through `zmod_color.get_status()`. `read_materials()`
(`src/printer/toolchanger_addon.cpp#read_materials`, parsing in
`include/zmod_color_status.h`) turns a frame into per-slot material/hex readings plus
`valid_types` and `palette`; `apply_material_reading_locked()` files each as an
`ObservationSource::Firmware` observation through `helix::ams::ingest()`, which outranks
the lane record and Spoolman's details.

Once a frame has carried both `slots` and `palette`, a user edit that moves color or
material also sends the writer's gcode
(`src/printer/ams_backend_toolchanger.cpp#plan_edit_locked`), and the record is saved once Klipper
has run it. The lane shows the edit as
pending until an echo matches it or 30 s pass; the firmware's reading then wins. As on
AD5X IFS and the U1, the `T<n>` record takes the edit's other fields and copies color and
material from the firmware on each frame for a head that states both and is not reported
empty (`apply_material_reading_locked`, `firmware_holds_identity_locked`), so OrcaSlicer
reads what the head holds. Before the first such frame (a Z-Mod build without
ghzserg/z_c5pro#1) the edit goes to the record alone, as on any tool changer.

- **Types:** `zmod_color.valid_types` becomes `get_supported_materials()`, so the edit
  dropdown offers only those. `AmsBackend::normalize_material()` maps anything else by
  compat group before sending, and a type the firmware lists but that is unsafe on a
  gcode line (`IMoonrakerAPI::is_safe_material_param()`) is refused with an error and
  never sent.
- **Colors:** filament.json stores a color as an index into Z-Mod's 24-entry
  `COLOR_MAPPING`; a hex outside it is saved as index 0, white. The writer snaps the
  picked color to the nearest palette entry (squared RGB distance,
  `include/color_utils.h#nearest_palette_key`, the same rule QIDI Box uses) before
  sending.
- **Clear:** the firmware cannot store or report "nothing": `CHANGE_ZCOLOR TYPE=?` is stored as
  PLA, and a stored `?` is reported as PLA. So a Clear sends no `CHANGE_ZCOLOR`
  (`toolchanger_addon::MaterialSource::clear_gcode` is null); the lane record is rebuilt empty
  and its `helix_cleared_over` names the type and color the head stated at the Clear
  (`FilamentSlotOverride::cleared_over`). The lane reads unset while the head states exactly
  that pair, across restarts (`AmsBackendToolChanger::head_reads_unset_locked`). Any other
  pair the firmware states, or a user edit of the lane, ends it. The Clear's record drop
  (`clear_slot_override`) keeps that record.
- **SILENT=1:** `CHANGE_ZCOLOR` with `HEX` and `TYPE` runs `GET_ZCOLOR` on the same
  command, which opens a Mainsail/Fluidd prompt unless `SILENT=1` is set. The command
  needs both `HEX` and `TYPE` to write without a prompt, so a color-only edit sends the
  slot's current type and a material-only edit sends its current (snapped) color.

### Filament feed and unload

Z-Mod's own Load for a head is `CHANGE_TOOL LANE=E<n>`: with the afclite shim present
(Z-Mod 1.7.4+, `zmod_afclite`) that command heats only the selected head and feeds it,
verified on a Creator 5 Pro by a contributor (prestonbrown/helixscreen#1779). The Z-Mod
row builds exactly that command through `toolchanger_addon::resolve_tool_feed()`, and
`AmsBackendToolChanger::plan_job_locked()` plans it. The shim runs `_T_IN_ZCOLOR` itself;
HelixScreen never calls `_T_IN_ZCOLOR` directly, because its `SLOT` base and `NAPR`
polarity are not confirmed for the C5 (the plugin is not published, and the AD5X source
reads the opposite way).

The head-to-lane relation is the **lane name**: head `n` is the shim's `AFC_lane E<n>`,
and the built-in emulation's `AFC_lane lane<n+1>`, which Z-Mod runs as
`_T_IN_ZCOLOR SLOT=<n+1>`.
Discovery does not read any field that ties a lane to a head (the `lanes[].map` word is
logged only), so the name is the whole basis. A lane the shim did not publish yields no
command and the Load is refused; a lane name is never constructed for an object the
printer lacks.

Without either (Z-Mod older than 1.7.4, or Z-Mod with `AFC=0`) there is no feed:
`head_filament_ops()` answers Load Manual, and Load refuses with that reason and sends
nothing.

With the feed present the backend answers capability questions the generic code asks:
`head_filament_ops()` (Load Automatic for every head the shim published a lane for),
`load_feeds_filament()` (Load is a feed, so a head that reads loaded still accepts it and
the planner does not swap another in first) and `supports_auto_heat_on_load()` (the shim
heats the right head, so the UI does not preheat, which would heat the active head).
Mounting a tool is never a filament op: it is the toolhead tap and the sidebar's Mount,
which send `_T_IN T=<n>` like every other tool change. Busy and printing refusals are
unchanged.

There is **no automatic unload** on the Creator 5: the user cuts the filament at the head
and pulls it out. The row answers `AmsBackend::unload_is_manual()` true, so
`head_filament_ops()` answers Unload Manual with that reason, and every UI control that
means "take the filament out" disables or, through `notify_if_filament_op_unavailable()`,
shows one info toast and sends nothing, heating included. **Park** (`park_active_tool()`)
is a tool operation: it still sends `_T_OUT`.

### Mock

`HELIX_MOCK_PRINTER=creator5_zmod` exercises this path against mock hardware: the persona
publishes Z-Mod's objects and status (1.7.4 shape, afclite shim included; the built-in
AFC emulation's objects instead under `HELIX_MOCK_ZMOD_AFC=1`), answers
`_T_IN` / `_T_OUT` by narrating the swap markers, and implies `--real-ams`, so real
discovery builds this backend under `--test` (see
`docs/devel/MOCK_ENVIRONMENT_VARIABLES.md`). Hardware verification on a real Z-Mod C5 is
tracked as prestonbrown/helixscreen#1714 follow-up work.

### Endless spool

Z-Mod's C5 firmware switches to the next head whose color AND type both match on runout
(its docs call this "endless spool mode"), always on with no flag to write. The backend
reports it exactly as the AD5X IFS backend reports stock zMod: Available /
FirmwareManaged / ReadOnly, provider `"zmod"` (`get_endless_spool_capabilities`, gated on
this provider row). Every other tool changer keeps the base default (Unsupported).

Part of the filament system - see [FILAMENT_MANAGEMENT.md](FILAMENT_MANAGEMENT.md) for the shared architecture, slot metadata, and endless spool model.

## Sovol M1D

One fixed head (T0) on the first carriage, and six nozzles in a dock (T1-T6) that the second
carriage picks up. T1-T6 share one motor, `[flexible_extruder]`, and each heats with its own
`[heater_generic Nozzle_<n>]`, also while docked. It runs the stock Pi build: everything below
switches on from the Klipper object list, and no other printer matches.

| Question | Where | Detected by |
|----------|-------|-------------|
| Swap commands | the M1D row in `src/printer/toolchanger_addon.cpp#providers` | `is_sovol_m1d()` + `toolchanger` + macro `_T_INNER` |
| Each tool's heater and fan | the M1D row in `src/printer/tool_heaters.cpp#m1d_tool` | `is_sovol_m1d()`: `nozzle_changer` + `flexible_extruder` + `heater_generic Nozzle_1` |
| Filament feeder | `lane_feed_object` / `read_lane_feed` of the same row | `auxiliary_feed` |
| Printer model | `sovol_m1d` and `sovol_m1d_advanced` in `assets/config/printer_database.json` | `nozzle_changer`, `flexible_extruder`; `heater_generic chamber_temp` |

- **Tools show as T0 to T6**, the names Sovol and its slicer profile use
  (`labeled_by_gcode` in the same row).
- **Mount is `_T_INNER MAP=0 T=<n>`.** `T<n>` calls `_T_INNER` too, but goes through Sovol's nozzle
  map (`map_nozzles`, set per print) and its runout redirect, so `T3` can pick up nozzle 5.
  `MAP=0` names the nozzle itself; firmware without a map ignores it. Our own test prints select
  their nozzle the same way (`remaps_tool_gcode`), since they heat it by name. `SELECT_TOOL` alone
  only moves klipper-toolchanger's bookkeeping and leaves the old nozzle on the carriage; Sovol's
  macro homes, parks and picks up, then calls it. There is no unmount and no `ASSIGN_TOOL` remap.
- **What the printer reports is the physical nozzle:** `toolchanger.tool_number`,
  `nozzle_changer.current_nozzle_id` and `flexible_extruder.bound_heater` all name the one on the
  carriage, whatever number the print asked for.
- **Part fans take `MAP=0` too.** Newer firmware wraps `SET_FAN_SPEED` in a macro that swaps
  `fan0` and `fan1` while the map crosses the two heads
  (`src/printer/tool_heaters.cpp#fan_command`).
- **A cold start takes a tool change.** `[toolchanger]` is `initialize_on: manual`, and Sovol's
  `[homing_override]` initializes it, so an unhomed printer is ready for one.
- **A nozzle is known by its heater.** `helix::tool_heaters` gives T1-T6 the key
  `heater_generic Nozzle_<n>` in `ToolState` and `PrinterTemperatureState`, so each is a head with
  its own label, reading and target.
- **Key, heater and motor are three questions.** `ToolInfo::extruder_name` is the nozzle's key,
  `ToolInfo::effective_heater()` its heater, `ToolInfo::motor()` the Klipper extruder that pushes
  its filament (`flexible_extruder` for T1-T6, the key itself on every other printer).
  `ToolState::head_number_for_nozzle()` turns a key into a tool number and answers nothing when no
  tool holds it: a caller refuses then, and never stands in T0.
- **`HEATER=` takes the short name** (`heater_short_name()`: `Nozzle_3`), `TEMPERATURE_WAIT SENSOR=`
  the whole section name in quotes (`heat_wait_line()`).
- **The active nozzle** is `toolhead.extruder`, except where that names the shared extruder: then
  it is the heater in `flexible_extruder.bound_heater`. A frame with an empty binding leaves the
  last nozzle standing. When none was known, on connecting with nothing bound,
  `active_extruder_name()` is empty: "no nozzle is mounted", and nothing that heats the active
  nozzle runs.
- **A swap is not announced.** Sovol's macro moves the nozzles itself and calls `SELECT_TOOL` last,
  so `toolchanger.status` stays `ready` throughout.
- **Pressure advance** belongs to the shared motor, so the lane applier leaves T1-T6 alone and the
  tuner refuses them: a nozzle's status reports no value to read back, and a saved value would
  change all six.
- **Input shaping** runs Sovol's `_INPUT_SHAPER`, then saves and restarts Klipper. Each carriage has
  its own `lis2dw` and its own keys (`shaper_type_x`, `shaper_type_x_flexible_extruder`), and every
  tool change re-applies them from the config Klipper loaded. A plain `SHAPER_CALIBRATE` always
  listens to T0's sensor. See `CALIBRATION.md` § "Firmware Routines".
- **Z offset** is not calibrated or saved by hand: `START_PRINT` touches the bed with the nozzle,
  zeroes the offset and rebuilds the probe's height map. The database says so
  (`firmware_managed`, `z_offset_persists: false`), so Tune calls an adjustment temporary.
- **`G28` on a printer whose eddy probe was never calibrated** runs Sovol's probe calibration and
  `SAVE_CONFIG`, so Klipper restarts after that first home.
- **Extrusion minimum** is never under 170 C: the stock config sets `min_extrude_temp: 0`, so the
  row in `src/printer/tool_heaters.cpp` supplies the floor `extrusion_floor_c()` applies.
- **The heated chamber** is `heater_generic chamber_temp`, on an optional board: the Essential has
  neither it nor `M141`/`M191`. The database tells the two models apart by it.
- **The feeder serves T1-T6**, one channel each, through `auxiliary_feed`. `nozzle_to_channel` says
  which channel feeds which nozzle and `switch_states` whether that channel has filament. The
  switches sit at the feeder, so a docked nozzle with an empty channel reads Empty, while the
  mounted one stays Loaded: filament can still be in its tube. T0 has no channel and no reading.
  The reading is filed as the lane's `present`, beside `tool_docked`. A lane forgets its spool only
  after 5 s empty (`kLaneFeedEmptySettleMs`), so a switch that blinks costs nothing.
- **Feeder activity** is `loading` / `unloading` for the lane on `current_channel`, whoever started
  it. It shows as Loading or Unloading and holds off a tool change. The short feed after a spool is
  inserted (`prefeeding`) is not shown. HelixScreen sends the feeder no commands.

## Reforge on the Creator 5 Pro

Reforge ([Klipper4FlashForge/firmware](https://github.com/Klipper4FlashForge/firmware))
swaps heads with its own `[ff_toolchange]` extra, which publishes `toolchanger` and
`tool T<n>` as read-only views shaped like klipper-toolchanger's, so discovery sees a plain
tool changer. Its `SELECT_TOOL` and `UNSELECT_TOOL` are not klipper-toolchanger's, though:
Reforge's argument parser takes a tool number only (`T=<n>` or `TOOL=T<n>`) and rejects
the quoted object name the table above sends with "TOOL must be T0..T3"
(prestonbrown/helixscreen#2027). The Reforge row in
`src/printer/toolchanger_addon.cpp#providers`, keyed on the `ff_toolchange` object, sends:

| Action | Command |
|--------|---------|
| Mount | `SELECT_TOOL T=<n>` (the physical head number; Reforge has no `ASSIGN_TOOL`, so there is no remap for `T=` to follow) |
| Unmount | `UNSELECT_TOOL` (bare: docks whatever is mounted) |

The row reads no sensor object of its own: `toolchanger.tool_number` is already derived
from Reforge's dock and grab sensors. Reforge has no `INITIALIZE_TOOLCHANGER`, so the
backend offers no reset (`initialize_available` is false), and a tool remap from the slot editor
is refused as on Z-Mod. A Reforge build that runs AFC over its changer publishes AFC objects and is
driven by the AFC backend, which this row does not touch.

Z-Mod 1.7.4 additionally publishes an **AFC shim** (`zmod_afclite` registering `AFC`,
`AFC_lane E0..E3`, `AFC_unit C5`) so Fluidd and Mainsail draw their AFC panel for the C5's
heads. Discovery keys on the bare `AFC` object, so `PrinterDiscovery::parse_objects`
yields that claim to this row whenever the shim's own object and the changer fingerprint
coexist — the same carve-out shape as the PAXX AFC-Lite rule, and for the same reason:
the shim reports no extruders and no hubs, so an AFC backend would infer a hub topology
for heads that are each their own path, and its op macros (`AFC_RESET`,
`AFC_LANE_RESET`, `SET_SPOOL_ID`, ...) do not exist on this firmware.

Current Z-Mod replaces the shim with a **built-in AFC emulation**, switched on by the mod
setting `AFC=1`: `AFC`, `AFC_IFS <unit>` and `AFC_lane lane1..4`, lane N on head N-1, and
no `zmod_afclite` object. `PrinterDiscovery::has_zmod_afc()` names it (`AFC` beside
`zmod_color`, no afclite object), and the same carve-out yields its claim to this row.

Where Z-Mod's Moonraker reads `tools` (`helix::print_start::takes_tool_slots()`),
`print_start_params()` answers the print's map as `printer.print.start`'s `tools`, each head
as its 1-based slot (`helix::print_start`), so Z-Mod's color prompt does not open for a
print HelixScreen starts. Z-Mod passes `tools` on to `SET_ZCOLOR` as `T<i>=<slot>` whatever
its `AFC` setting, so this holds with the built-in AFC on or off. The remap strategy is then
Native, not GcodeRewrite: a pick is stored locally (Z-Mod has no `ASSIGN_TOOL`) and Print
carries it in `tools`, and the job is never rewritten, since Z-Mod routes each `T<n>` itself
and a rewrite would map every tool twice. A Creator 5 with the afclite plugin
(`toolchanger_addon::firmware_picks_lanes_at_print()`) opens that plugin's own lane picker at
print start, so it keeps the GcodeRewrite remap and is sent no map.

## WonderMaker ZR Ultra

The WonderMaker ZR Ultra / ZR Ultra-S is a four-head tool changer on Makerbase's Klipper
(host `TM-T1`, an RK3308 board with an 800x480 panel). It has no klipper-toolchanger and no
`[toolchanger]` object: its own `T<n>` macros swap the heads (slot n, through the firmware's
`box_modify_t<n>` slot mapping) and `PARK_CURRENT_TOOL` docks the mounted one. Each head has its
own tool board with a heater, an extruder driver and two switches, `filament_switch_sensor
docked<n>` (head in its dock) and `filament_switch_sensor filament<n>` (filament in the head).
The row in `src/printer/toolchanger_addon.cpp#providers` (`kZrProviderName`) is keyed on the
`custom_hall` carriage sensor, `save_variables` and `docked0`:

| Action / reading | Source |
|--------|---------|
| Mount | `T<n>` |
| Unmount | `PARK_CURRENT_TOOL` |
| Mounted head | `save_variables.variables.current_extruder` (99 = none) |
| Docks | `docked<n>.filament_detected` |
| Filament in a head | `filament<n>.filament_detected` (`ToolReading::head_filament`) |
| Nozzle clean | `WIPE_NOZZLE` |
| Load / Unload a head | `LOAD_FILAMENT T=<n>` / `UNLOAD_FILAMENT T=<n>`, only with the marker macro `_ZR_LOAD_UNLOAD_MOUNTS_TOOL` |

The stock `LOAD_FILAMENT`/`UNLOAD_FILAMENT T=<n>` heat head n and move its filament wherever the
head stands, in its dock or over the plate. A config whose macros mount a docked head, purge and
unload beside the bed and put the carriage back declares that with `_ZR_LOAD_UNLOAD_MOUNTS_TOOL`
([wondermaker-zr-ultra-s-fixes](https://github.com/GHswitt/wondermaker-zr-ultra-s-fixes), fixes
12 and 13); only then does the row fill `ToolFeed::head_gcode` and `head_unload_gcode`. The
firmware owns those operations whole (mount, heat, move, wipe, restore the carriage), so the
backend's traits are `kTraitsWithFeedAndUnload`: the UI preheats neither way. They also say
`filament_ops_mount_head`: a load or unload of a docked head is a tool change inside the op, so a
paused print refuses it, while a plain swap (`T<n>`, from Pick up or the Home tool switcher) gets the paused-swap
confirmation, since nothing homes. A head whose
`filament<n>` switch reads filament is an Unload target
(`AmsBackendToolChanger::slot_has_filament_at_toolhead()`).

`read_tool(status, provider_name)` routes the frame to this row's reader only for this row:
`save_variables` and plain `filament_switch_sensor` objects are not unique to the machine.

Tool offsets: the printer measures each head against T0 on its load-cell post
(`[probe_air]`, `[tools_calibrate]`) and keeps them in `save_variables` `t<n>_offset` = `[x, y, z]`
mm; its tool change applies them with `SET_GCODE_OFFSET`. The `helix::tool_offsets` row "WonderMaker
ZR save_variables" reads them (read-only) and names T0 as the probe's reference tool: the bed
probe (`[probe]` on the main board) is T0's, Z homing always mounts T0. The database entry sets
`tool_change_resets_z_offset` and `z_offset_calibration_strategy: probe_calibrate`. The manual Z
calibration stays available there (`PrinterProfileState::z_offset_cal_refused()` refuses only the
`firmware_managed` strategy, whose result is an absolute `SET_GCODE_OFFSET`); its mounted-tool
question asks for T0.

The Tool Offsets entry needs the macro `ZR_CALIBRATE_TOOL_OFFSETS`
([wondermaker-zr-ultra-s-fixes](https://github.com/GHswitt/wondermaker-zr-ultra-s-fixes)). It opens
an action:prompt; Start homes the printer and measures every head, then a second prompt lists the
new offsets with their changes and saves them only on Save. The measurement runs from a
`delayed_gcode`, so the Start button's rpc answers at once. The Calibration screen counts the
step as done when the console shows the macro's `Tool offsets: X, Y and Z of all tools saved`,
whoever started the run. The stock
`CALIBRATE_OFFSET_ALL_RAPID_MODE` / `_FINE_MODE` do not bring up the entry: they accept samples
0.5 mm apart and save head by head without asking, so a false trigger of the load cell can end up
in the stored offsets.

## Automatic tool offset calibration

klipper-toolchanger's example config (`examples/calibrate-offsets.cfg`) defines a
`CALIBRATE_TOOL_OFFSETS` macro that measures every tool on a nozzle-contact sensor and writes
the result with `SET_TOOL_PARAMETER` + `SAVE_TOOL_PARAMETER` on `gcode_x/y/z_offset`. HelixScreen
runs that macro and follows it; it does not drive the individual `TOOL_LOCATE_SENSOR` /
`TOOL_CALIBRATE_TOOL_OFFSET` steps itself, and it makes no assumption about which tool the
macro measures against, how it heats, or where the sensor is — all of that is the macro's.

| Piece | Where |
|-------|-------|
| Capability, gcode | `include/tool_offset_calibration.h` (`helix::tool_offset_calibration`) — capability is `has_tool_changer()` + the macro; the only gcode is the bare macro |
| Capability subject for XML | `printer_has_tool_offset_cal` (`PrinterCapabilitiesState`) |
| Screen | `include/ui_panel_calibration_tool_offset.h` — Controls ▸ Tool Offsets, and the Advanced row |
| Results | never parsed off the console: the macro's `SET_TOOL_PARAMETER` writes land on the `tool T<n>` objects and reach `ToolState` through `helix::tool_offsets`, exactly as a manual adjustment would |
| Progress | the rpc's completion only: `printer.gcode.script` answers when the macro finishes. The rows fill in as the macro writes, since `ToolState` publishes every offset change, but no row says which tool is under the probe: `toolchanger.tool_number` says which tool is mounted, and the tool the macro measures the others against is mounted without being probed, so mounted and probed differ. Per-tool progress needs the macro to report it |
| Save | the macro persists nothing; `SAVE_TOOL_PARAMETER` only stages. The panel's Save is the shared `save_dirty_offsets()` path (`src/ui/calibration/z_offset_utils.cpp`): re-send SET+SAVE for every dirty axis the model can write, then one `SAVE_CONFIG` through `SaveConfigWatch`. A tool is dirty when `ToolState` follows the axis (`ToolState::follows_axis()`: one the UI may edit, or one `tool_offsets::firmware_stages_axis()` says the printer's calibration staged) and its value moved since connect or the last save |
| Stop | the macro blocks Klipper's gcode queue, so Stop is M112 + `FIRMWARE_RESTART` with the disconnect suppressed as expected; the restart discards the offsets measured so far |
| Timeout | the rpc ceiling is the panel's own `kCalibrationTimeoutMs` (15 min; ~30 s to measure plus heating from cold, per tool, sequentially). Moonraker never times out `printer.gcode.script`, so an expiry while `idle_timeout` still reads Printing is a macro that is still running: the run completes on the busy→idle edge, with one more ceiling as the backstop - `PrintPreparationManager`'s rule for a pre-start macro that outlives its ceiling |
| Mock | `HELIX_MOCK_AMS=toolchanger` advertises the macro and simulates the run (see `docs/devel/MOCK_ENVIRONMENT_VARIABLES.md`) |

### Which procedure the entry runs

`tool_offset_calibration::resolve_procedure(hw)` is the one question
(`include/tool_offset_calibration.h`). It walks a table in
`src/printer/tool_offset_calibration.cpp`, first match wins, and returns
`Procedure { kind, name, gcode, flow_id, entry_description }`:

| Row | Detects | Kind | Runs |
|-----|---------|------|------|
| Snapmaker nozzle offset (builds with `HELIX_HAS_SNAPMAKER` only) | `snapmaker::nozzle_offset::supported` | `GuidedFlow` | the U1's guided flow |
| INDX seat by hand | `indx::supports_seat_by_hand` | `GuidedFlow` | the seat-by-hand flow |
| WonderMaker ZR | `toolchanger_addon::wondermaker_zr_present()` + `ZR_CALIBRATE_TOOL_OFFSETS` | `PrinterPrompt` | the macro alone |
| klipper-toolchanger | `has_tool_changer()` + `CALIBRATE_TOOL_OFFSETS` | `Panel` | the panel above |
| Changer firmware offset wizard | a tool changer in any dialect, or an `AFC_Toolchanger` unit, + `C5_CALIBRATE_OFFSETS` | `PrinterPrompt` | the macro alone (OpenCreator's wizard) |
| Changer firmware prompt | a tool changer in any dialect (`has_tool_changer()` or `toolchanger_addon::present()`) + `CALIBRATE_EXTRUDERS` | `PrinterPrompt` | the macro alone |

`supported(hw)` is `kind != None`; `printer_has_tool_offset_cal` and the Advanced row's
description come from the same struct. `open_tool_offset_cal_panel()`
(`src/ui/calibration/ui_panel_calibration_tool_offset.cpp#open_tool_offset_cal_panel`) switches on the
kind: a guided flow starts, the panel shows, and a `PrinterPrompt` goes through
`start_calibration_gcode()` (`src/printer/macro_executor.cpp#start_calibration_gcode`), which
refuses while `machine_motion_blocked` is set and reports failure the way every macro send
does.

**The printer prompt.** Z-Mod on the Creator 5 ships `CALIBRATE_EXTRUDERS`, which only opens
an action:prompt asking the user to remove the build plate; the prompt's OK runs
`_T_CALIBRATE_EXTRUDERS` with the same parameters. `T0` to `T3` each default to 1, and
`_T_CALIBRATE_EXTRUDERS` skips a head flagged 0, so the row sets `subset_heads = 4` and
`subset_gcode(procedure, heads)` (`src/printer/tool_offset_calibration.cpp#subset_gcode`)
builds `CALIBRATE_EXTRUDERS T0=1 T1=0 T2=1 T3=1` for a chosen subset, the bare macro when
every head is chosen. No other row takes a head list: OpenCreator's wizard picks its own
tool. Its rpc answers before anything moves, so the
panel cannot follow it: its completion and result rows would claim a finish that has not
happened. The entry first opens the head picker (`HeadPickerOverlay` with
`HeadPickOp::CalibrateOffsets`: every head enabled and ticked) when the procedure has
`subset_heads` and a filament backend supplies the heads, and sends the picked subset;
otherwise it sends the bare macro. `ActionPromptManager` renders the printer's prompt, and
the firmware keeps its own measurements.

**Reading the results back.** Z-Mod keeps each head's measured position in extruder.json, in the
printer's firmwareRes/config directory, which no Moonraker root serves, and the
`zmod_color` object publishes none of it. What a client can read is the console: after
`Calibration complete.` `_T_CALIBRATE_EXTRUDERS` echoes `// T0: X= Y= Z=` through
`// T3:`, every head's position as the file now holds it, a skipped head's included.
`toolchanger_addon::parse_changer_calibration_line` classifies those as `Stored`, and
`report_progress_line` takes them only right after a completion that ended a run, in order
from T0, within 30 seconds; on the last it sends one `ProgressEvent::Kind::Results`: each
head's position minus head 0's (`toolchanger_addon::changer_calibration_offsets`), head 0 marked
as the reference and a head marked skipped only when the run's own `Skipped` line said so, so
a line the screen missed marks nothing. A summary line out of order or unreadable, any other
line inside the summary, or the window running out ends it with nothing shown and a warning.
The Tool Offsets entry shows the results in one alert, which stands in for the completion
toast; the toast shows only when no results follow within two seconds.
`tests/fixtures/c5_zmod_calibrate_extruders_console.txt` is the run as the console prints it,
with a Creator 5 Pro's positions.

### Reforge

Reforge (`Klipper4FlashForge/firmware`) on the Creator 5 defines `CALIBRATE_TOOL_OFFSETS`
over its own `TOOL_LOCATE_SENSOR` and `TOOL_CALIBRATE_TOOL_OFFSET` (`ff-tool-offset.cfg`), so
the klipper-toolchanger row above runs the panel. What differs is the offset model, which is
the "Reforge ff_toolchange" row in `src/printer/tool_offsets.cpp#providers`, detected on the
`ff_toolchange` object and placed ahead of klipper-toolchanger:

- **No writes.** `SET_TOOL_PARAMETER` and `SAVE_TOOL_PARAMETER` are not registered
  ([Reforge toolchange.md](https://github.com/Klipper4FlashForge/firmware/blob/eda86c1fa19fd47c9efa77c8ee1d9638dc124450/docs/toolchange.md)). The `gcode_x/y/z_offset` on `tool T<n>` are derived by
  `ff_toolchange._derive_offsets()`: X and Y are each tool's measured nozzle position minus
  the base tool's, Z is the nozzle-to-station gap plus the tool's `z_adjust`. X and Y have
  no setter, and Z's only one, `TOOL_Z_ADJUST`, edits `z_adjust` rather than the published
  offset, so `supports_axis()` is false on every axis, the tune panel and the Z-offset widget
  keep the machine-wide babystep, and nothing is written per tool by value.
- **Save stages live Z, then `SAVE_CONFIG`.** `TOOL_CALIBRATE_TOOL_OFFSET` stages the measured
  `nozzle_x/y/z` into `[ff_tool <n>]` with `configfile.set()` and applies them live
  ([ff_tool.py](https://github.com/Klipper4FlashForge/firmware/blob/eda86c1fa19fd47c9efa77c8ee1d9638dc124450/pkgs/klipper/payload/klipper/klippy/extras/ff_tool.py) `set_nozzle`); Reforge's [calibration.md](https://github.com/Klipper4FlashForge/firmware/blob/eda86c1fa19fd47c9efa77c8ee1d9638dc124450/docs/calibration.md) persists a run with
  `SAVE_CONFIG`. `firmware_stages_axis()` is true, so `ToolState` follows the derived offsets, the
  rows fill in, and the moved values make the tools dirty. A run stages what it moved
  (`set_nozzle`, and `set_station` for `TOOL_LOCATE_SENSOR`), but Reforge's per-tool Z
  correction `TOOL_Z_ADJUST TOOL=<n> ADJUST=|VALUE=` moves Z live and stages `z_adjust` only
  with `SAVE=1` ([ff_toolchange.py](https://github.com/Klipper4FlashForge/firmware/blob/eda86c1fa19fd47c9efa77c8ee1d9638dc124450/pkgs/klipper/payload/klipper/klippy/extras/ff_toolchange.py) `cmd_TOOL_Z_ADJUST`,
  `set_z_adjust` in ff_tool.py). So for every dirty Z, `save_dirty_offsets()` sends
  `tool_offsets::stage_live_offset_gcode()`, `TOOL_Z_ADJUST TOOL=<n> ADJUST=0 SAVE=1`, which
  stages the live `z_adjust` unchanged, and then one `SAVE_CONFIG`. X and Y need nothing
  before it.

No HelixScreen control sends `TOOL_Z_ADJUST` to change a value; a tune made from the console
or Mainsail is what Save persists this way. Reforge's Klipper fork (`creator5` at `b722a4c8`)
marks the config pending on every `configfile.set()`, and its `SAVE_CONFIG` returns without a
restart only when the autosave block is empty, which `SaveConfigWatch` takes as success on the
ack.
The `creator5` mock persona refuses both tool-parameter commands with Klipper's
unknown-command error.

Tests: `[tool_offset_cal]` in `tests/unit/test_tool_offset_calibration.cpp`, including one
case that walks every row in precedence order. Adding a firmware is one row in that table.

