# Tool Abstraction Layer

Physical tool management for multi-tool printers (tool changers, IDEX). Maps Klipper tool objects to a unified `ToolInfo` model with reactive LVGL subjects.

**Related docs:** [FILAMENT_MANAGEMENT.md](FILAMENT_MANAGEMENT.md) (AMS/filament backends), [MULTI_EXTRUDER_TEMPERATURE.md](MULTI_EXTRUDER_TEMPERATURE.md) (per-extruder temps)

---

## Overview

The tool abstraction layer models physical print heads (tools) independently from filament systems. A tool changer printer has multiple tools, each with its own extruder, heater, fan, and gcode offsets. A printer without tool objects gets one tool per extruder heater, so a single-extruder printer gets an implicit T0.

```
                    ┌──────────────┐
                    │  ToolState   │  Singleton
                    │ (tool_state) │  Reactive subjects
                    └──────┬───────┘
                           │
              init_tools() │ update_from_status()
                           │
        ┌──────────────────┼──────────────────┐
        ▼                  ▼                   ▼
   ┌─────────┐       ┌─────────┐         ┌─────────┐
   │ToolInfo │       │ToolInfo │   ...   │ToolInfo │
   │  T0     │       │  T1     │         │  TN     │
   │extruder │       │extruder1│         │extruderN│
   │fan      │       │fan1     │         │fanN    │
   └─────────┘       └─────────┘         └─────────┘
        │                  │
        │ backend_index    │ backend_index
        ▼                  ▼
   ┌─────────┐       ┌─────────┐
   │AmsState │       │AmsState │
   │backend 0│       │backend 0│
   └─────────┘       └─────────┘
```

---

## Key Types

### DetectState Enum

Physical presence detection for dockable tools:

```cpp
enum class DetectState {
    PRESENT = 0,      // Tool is on the carriage
    ABSENT = 1,       // Tool is docked / not mounted
    UNAVAILABLE = 2,  // No detection hardware (default)
};
```

### ToolInfo Struct

Represents one physical tool (print head):

```cpp
struct ToolInfo {
    int index = 0;                                    // Tool index (0, 1, 2, ...)
    std::string name = "T0";                          // Klipper tool name ("T0", "T1", or a configured "Left")
    std::string display_label;                        // 1-based label ("Tool 1"); empty where tools are lanes
    std::optional<std::string> extruder_name = "extruder"; // Nozzle temperature name (see motor())
    std::optional<std::string> heater_name;           // Explicit heater override (nullopt = use extruder)
    std::optional<std::string> shared_motor;          // Extruder shared with other tools (nozzle-only swaps)
    std::optional<std::string> fan_name;              // Part cooling fan ("fan", "fan_generic fan1")
    std::array<ToolAxisOffset, 3> gcode_offsets{};   // The tool's own X/Y/Z offsets, by axis_index()
                                                     //   each: mm, known, saved_mm, dirty()
    bool active = false;                              // Klipper "active" state
    bool mounted = false;                             // Physically mounted on carriage
    DetectState detect_state = DetectState::UNAVAILABLE; // Physical presence detection
    int backend_index = -1;                           // AMS backend feeding this tool (-1 = direct drive)
    int backend_slot = -1;                            // Fixed slot in that backend (-1 = any/dynamic)
    bool lane_seated = false;                         // This tool's lane is the one seated in its head
};
```

**Names and labels.** `name` is the G-code identity. On klipper-toolchanger it is the
`[tool <name>]` section name from the printer's Klipper config, so `[tool Left]` gives
`"Left"`; everywhere else it is generated as `"T<n>"` (`tool_label()`). HelixScreen has no
setting of its own for it: renaming a tool means renaming its Klipper section.
`display_label` is generated from the backend's noun (`active_tool_noun()`) and the
printer's tool number style, keeping a configured name.
UI text goes through `include/display_numbering.h` rather than either field directly:
`tool_label_in_form()` renders a generated name as "Tool 1 (T0)" (`Full`), "1" (`Short`,
the number in the printer's tool number style below) or "T0" (`Code`), and a configured one
as "Left (T0)", "T0" or "T0"; `tool_name_label()` gives the friendly half alone ("Tool 1",
"Left"), and `is_generated_tool_name()` tells the two kinds apart. A surface that shrinks a
label to fit (the Home tool switcher, the head chips, the tool offset rows) falls back to
`Short`, never `Code`: on a machine labeled from 1 a lone "T0" would count the same head two
ways across screens. `Code` is only ever the second half of a two-part label.

**Tool number style.** Where a tool's number stands alone (the nozzle badge, the other-tools
chip, "Nozzle 2", the extruder names, the nozzle temps number rung) it is spelled by
`ToolNumberStyle`: `Physical` is the 1-based position ("1", "Tool 2"), `Gcode` is the G-code
name the machine is labeled with ("T0"; `Full` then collapses to "T0" rather than "T0 (T0)").
`tool_number_text()` and `tool_badge_label()` decide the text; every surface calls them, or
`active_tool_badge_label()` / `active_tool_label()`, and none formats a number itself. The
style comes from `active_tool_number_style()`: the per-printer setting
(`SettingsManager::get_tool_number_style_setting()`, Settings > Appearance > Tool Numbers:
Auto / "1, 2, 3" / "T0, T1, T2") resolved by `resolve_tool_number_style()` against the
active backend's `tool_number_style()` trait. Only the tool-changer backend answers `Gcode`,
on a plain klipper-toolchanger rig whose `[tool]` sections are all `T<n>`
(`helix::toolchanger_addon::tool_number_style()`); every other backend, and a printer with
none, is `Physical`. A change of the setting re-runs `helix::ui::refresh_display_texts()`,
the same refresh a language switch runs, which bumps `tools_version`. Lane labels
(`fed_lane_tool_label()`) have no style: a lane is not a tool number. The exception is a
position that is itself a tool (`LaneNoun::Tool` on a tool changer, `Toolhead`):
`tool_lane_label()` spells it "T0" in `Gcode` style, and screens call
`active_tool_lane_label()` where they would call `lane_label()`. A backend's own messages use
`AmsBackend::display_tool_number_style()`, its trait with the per-printer setting applied
(`tool_number_style_with_setting()`), so a forced setting reaches them too.

**`effective_heater()` helper:** Returns the heater responsible for this tool. Prefers explicit `heater_name`, falls back to `extruder_name`, then `"extruder"`.

**`motor()` helper:** The Klipper extruder that pushes filament, which a command taking `EXTRUDER=` names. Where tools share one motor and each has its own heater (Sovol M1D, `include/tool_heaters.h`), it is `shared_motor` and `extruder_name` is the tool's own heater; otherwise it is `extruder_name`.

### ToolState Singleton

Manages tool discovery, status tracking, and reactive subjects:

```cpp
class ToolState {
public:
    static ToolState& instance();

    void init_subjects(bool register_xml = true);
    void deinit_subjects();

    void init_tools(const PrinterDiscovery& hardware);
    void update_from_status(const nlohmann::json& status);

    const std::vector<ToolInfo>& tools() const;
    const ToolInfo* active_tool() const;       // nullptr if index out of range
    int active_tool_index() const;
    int tool_count() const;

    lv_subject_t* get_active_tool_subject();   // Current tool index (int)
    lv_subject_t* get_tool_count_subject();    // Number of tools (int)
    lv_subject_t* get_tools_version_subject(); // Bumped on any tool data change (int)
};
```

**Fixed toolheads:** a machine that ships a set number of toolheads and publishes no
`tool T<n>` objects declares them in one provider table,
`src/printer/fixed_tool_topology.cpp` (`include/fixed_tool_topology.h`): each head's
extruder, heater and part fan. `init_tools()` builds `ToolInfo` from
`helix::tool_topology::fixed_toolheads()` when it is non-empty and never names the machine.
Adding a machine of that kind is one row in that table.

---

## Lifecycle

```
Application startup
        │
        ▼
  init_subjects()          Register active_tool, tool_count, tools_version
        │                  subjects with LVGL XML system
        ▼
  PrinterDiscovery         Klipper objects parsed (tool T*, toolchanger,
  ::parse_objects()        extruder, extruder1, ...)
        │
        ▼
  init_tools(discovery)    Create ToolInfo vector from discovery data
        │                  Set tool_count and tools_version subjects
        ▼
  update_from_status()     Called on every Moonraker status update
        │                  Parses toolchanger + per-tool JSON keys
        │                  Bumps tools_version on any change
        ▼
  deinit_subjects()        Clears tools, resets subjects
```

---

## Discovery

### Tool Changer Printers

When `PrinterDiscovery::tool_names()` is non-empty (from `tool <name>` objects, or from the extruder enumeration on a changer whose extra does the swapping itself), `init_tools()` creates one `ToolInfo` per discovered tool name, in Klipper's tool-number order: a tool's index is its tool number (see **Tool order** in `FILAMENT_BACKEND_TOOLCHANGER.md`). It is not gated on a `toolchanger` object; when one exists (`has_tool_changer()`), no tool is active until `toolchanger.tool_number` names one, since the carriage may hold nothing.

Extruder mapping is by index: discovered extruder names (sorted alphabetically) are paired with tools in order. If there are fewer extruders than tools, extra tools get `extruder_name = nullopt`.

```
Klipper objects:                    ToolInfo result:
  toolchanger                       ┌──────────────────────┐
  tool T0             ───────────>  │ index=0, name="T0"   │
  tool T1                           │ extruder="extruder"  │
  extruder                          ├──────────────────────┤
  extruder1           ───────────>  │ index=1, name="T1"   │
                                    │ extruder="extruder1" │
                                    └──────────────────────┘
```

### No Tool Objects

With no fixed toolheads and no tool names, `init_tools()` makes one tool per discovered extruder heater (sorted), named `tool_label(i)` (`"T0"`, `"T1"`, ...), or a single `T0` on `"extruder"` when none was discovered. T0 starts active and, on every branch that did not name it, gets Klipper's `[fan]` as its part fan.

---

## Status Updates

`update_from_status()` is called with the Moonraker status JSON on every subscription update. It parses two types of keys:

### Toolchanger Object

```json
{
    "toolchanger": {
        "tool_number": 1
    }
}
```

Updates `active_tool_index_` and the `active_tool` subject.

### The Empty Carriage

Whether `-1` is a real active-tool value depends on the topology. When an AMS
backend owns the tool list, `build_ams_topology()`
(`src/printer/ams_state_tool_mapping.cpp#"build_ams_topology(AmsBackend* backend,"`) fills
`ToolTopology::allows_empty_carriage` from `AmsBackend::carriage_can_be_empty()`
(`include/ams_backend.h#AmsBackend/carriage_can_be_empty`). It defaults to false; a
backend whose heads dock answers true, so the carriage can also hold nothing, as on a tool
changer like the FlashForge Creator 5.
`ToolState::set_ams_topology()` (`src/printer/tool_state.cpp#set_ams_topology`) then
publishes `active_tool` = -1 and the UI shows no head as active. Lane-based systems
(AFC, AMS) leave the flag false and keep the fallback: an out-of-range report maps to
T0, because a lane feeder always has a tool behind it. An AFC install on a toolchanger
is the exception: `AmsBackendAfc` answers true once it has an `AFC_Toolchanger` unit or
a carriage has reported its mount state (`toolchanger.tool_number`, or `on_shuttle` on a
multi-extruder machine), and an empty carriage clears its current tool, so every head
parked reads -1 (`src/printer/ams_backend_afc_status.cpp#apply_mount_state`).
The tool switcher and the target-tool rows mark the unmounted heads faulted only when
the backend says the current ERROR is the changer's
(`src/ui/filament/tool_heads_model.cpp#changer_fault`): `carriage_can_be_empty()`, unless
it implements `ILaneFaults::fault_concerns_carriage()` (`include/ams_lane_faults.h`). AFC answers true only while `toolchanger.status` reads
`error`, so a lane fault on an AFC toolchanger leaves the heads alone.

The Snapmaker U1 docks every head too: `AmsBackendSnapmaker` answers
`carriage_can_be_empty()` true, because `PARK_EXTRUDER` leaves the carriage empty. The U1's backend owns no tool table, so no
topology is built and `ToolState` keeps the tools it enumerated from the extruders. The
active tool cannot come from the status frame either: `toolhead.extruder` and
`toolchanger.tool_number` keep naming the last head used after it is parked. So
`AmsState::sync_tool_topology()` (`src/printer/ams_state.cpp#sync_tool_topology`)
hands the decision to the backend with `ToolState::set_backend_active_tool()`
(`src/printer/tool_state.cpp#set_backend_active_tool`), passing
`get_current_tool()`. While the backend owns it, `update_from_status()` stops deriving
the active tool from the frame, and an index naming no listed tool reads as -1. A
PARKED head is therefore not the active tool: after Park, `active_tool` reads -1 and the
home tool switcher's face reads "Choose head" ("None" where that does not fit), with its
Park cell disabled. `clear_backend_active_tool()` hands the active tool back to the
frame whenever the backend builds a topology, cannot empty its carriage, or is gone, and
maps a held -1 to T0.

### Parking the Active Tool

`IToolPark::park_active_tool()` (`include/ams_tool_park.h`; callers reach it through
`helix::usable_tool_park()`) goes through `AmsSubscriptionBackend::run_park_active_tool()`, the same gated path as a tool change
(`FilamentOp::ParkTool` in `AmsSubscriptionBackend::run_filament_op`), with a stricter
gate: a paused job refuses it too, on every backend, because a print resumed with its
tool docked prints nothing. The refusal lives in the shared gate so any caller meets it,
and the UI entry point `helix::ui::request_tool_park()` (`include/tool_change_request.h`),
which the tool switcher, the Filament panel and the AMS sidebar call, refuses it up front with
a toast; the switcher's Park cell is also disabled while `job_holds_machine()`.

A tool change is the opposite case: it is allowed while paused (behind a confirmation,
see [Requesting a Tool Change from the UI](#requesting-a-tool-change-from-the-ui)) unless
`filament_ops_self_home()` is true. `filament_ops_mount_head()` (loads that mount a head) does
not refuse it: only those loads and unloads are refused while paused. While `T<n>` is in flight the
U1 never reads an empty carriage: the old head docks before the new one reports, so the
backend holds the previous `current_tool` while a `T<n>` it sent has not landed (bounded
by `kToolChangeWindow`), a head is in its `activating_move`, or the action is `SELECTING`.

### Per-Tool Objects

Each tool's status is keyed as `"tool <name>"`:

```json
{
    "tool T0": {
        "active": true,
        "mounted": true,
        "detect_state": "present",
        "gcode_x_offset": 0.0,
        "gcode_y_offset": 0.0,
        "gcode_z_offset": 0.0,
        "extruder": "extruder",
        "fan": "fan"
    }
}
```

| Field | Type | Description |
|-------|------|-------------|
| `active` | bool | Klipper's active state for this tool |
| `mounted` | bool | Physically mounted on carriage |
| `detect_state` | string | `"present"`, `"absent"`, or absent key = UNAVAILABLE |
| `gcode_x_offset` | float | Tool X offset (mm), see below |
| `gcode_y_offset` | float | Tool Y offset (mm), see below |
| `gcode_z_offset` | float | Tool Z offset (mm), see below |
| `extruder` | string | Extruder assignment (can change at runtime) |
| `fan` | string | Fan assignment |

Any change bumps `tools_version` subject to trigger UI rebuilds.

klipper-toolchanger reports `fan` as its config value: an object name, or a bare
`fan_generic` name it looks up as `fan_generic <name>`. `ToolState::own_part_fan_for_extruder()`
hands the active tool's part fan to `PrinterFanState::set_active_tool_fans()` once per status
frame (`src/printer/status_dispatch.cpp#dispatch_status_frame`), with the active extruder the
nozzle reading follows. The primary part fan, the main fan speed and the primary hotend fan
(the one `[heater_fan]` whose `heater` is that extruder, `include/fan_heaters.h`) then follow the
tool that is printing. A printer whose tools name no part fans of their own keeps the role-based
pick.
The same frame hands over every tool's own part fan and, with more than one extruder, every
tool's extruder (`PrinterFanState::set_tool_fans()`), so the aux slot never shows a parked tool's
part fan or a `[heater_fan]` on a tool's extruder. `include/tool_fan_names.h` is the one name
lookup for a tool's `fan`, shared with the MPC `cooling_fan` the PID calibration writes.

The three offsets are **not** parsed in the generic per-tool loop. Which store is
authoritative for a tool's offset is a per-firmware question (`include/tool_offsets.h`):
klipper-toolchanger keeps all three on the `tool T{n}` object and edits them with
`SET_TOOL_PARAMETER`, while a MedusaHC-style machine keeps Z on a macro and never reads the
tool object's copy. `ToolState::init_tools()` resolves that model once from discovery
(`helix::tool_offsets::resolve_reader()`), and `ToolState::update_from_status()` hands the
result to `read_tool_offset_microns()` per tool and per axis (each read a direct key lookup
into the frame, never a scan of it), and only for the axes `supports_axis()` says the
firmware keeps. `ToolInfo::gcode_offset(Axis)` returns the
value with its `known` / `saved_mm` bookkeeping; the per-tool subjects
(`per_tool_{x,y,z}_supported`, `any_tool_offset_dirty`) follow from it, and the values
themselves are read through the `tool_offset_*()` accessors rather than subjects.

---

## Backend Integration

`ToolInfo.backend_index` and `ToolInfo.backend_slot` map tools to AMS filament system backends:

| Field | Value | Meaning |
|-------|-------|---------|
| `backend_index` | `-1` | Direct drive (no filament system) |
| `backend_index` | `0` | The printer's filament system |
| `backend_slot` | `-1` | Dynamic / any slot |
| `backend_slot` | `0+` | Fixed slot assignment |

A printer has one filament system ([FILAMENT_MANAGEMENT.md](FILAMENT_MANAGEMENT.md#one-filament-system-per-printer)), so a tool is fed by it or is direct drive.

`ToolState::has_multiple_toolheads()` is true for a tool changer or more than one hotend and false for AMS slots feeding one hotend (`physical_heads().size() > 1`). Ask it instead of combining `is_multi_tool()` with `has_multiple_extruders()` and `ams_topology_active()`. Callers include the Controls nozzle row and the Filament panel's target tool (`src/ui/controls/ui_panel_controls.cpp`, `src/ui/filament/ui_panel_filament.cpp`), print start and the belt settling laps' central-half inset (`src/ui/calibration/ui_panel_belt_tension.cpp`, `BeltSettleInputs::tool_count`).

`ToolInfo.lane_seated` comes from `ToolTopology::tool_seated`, which `build_ams_topology()` fills from each lane's `slot_is_actively_loaded()` on every push. Where a hub feeds several lanes into one head, it names the lane the head holds, mounted or parked, and `PhysicalHead::representative_tool()` sends that lane when the head is selected rather than the head's lowest (prestonbrown/helixscreen#1811).

**What a head is called.** Every surface that labels a head (the home tool switcher, the tool picker, the Filament and temperature graph target rows, the calibration head pickers, the preheat target and the print status chip for the other heads) asks `helix::head_identity()` (`include/tool_state.h`) and spells the answer with the `head_*_label()` family in `include/display_numbering.h`. Where every tool is a head (a tool changer, a U1, MedusaHC, INDX), the head is labeled as its representative tool. Where the backend's tool numbers name lanes (`AmsBackend::tool_numbers_name_lanes()`, carried as `ToolTopology::tools_are_lanes`), `T<n>` loads the lane mapped `T<n>` wherever it feeds, even with one lane per head, so no head is called by a T number, not even one a klipper-toolchanger `tool T<n>` sits on. Those heads are ordered by extruder, as they stand on the machine, and each goes by its extruder: `E<n>` in the G-code style ("E0", or "E1" counting from one), its number in the Physical style ("1", "Tool 1", "Tool 1 (E1)"). The lane it holds is `HeadIdentity::lane_code`, which the switcher shows on a head's second line and detail row. A head label too wide for its cell (a switcher segment or face, a head chip, a tool offset row) takes `ToolLabelForm::Short`: the head's number in the printer's style ("1" on a Creator 5, "T0" on a T<n>-labeled klipper-toolchanger, "E1" on a lane rig in G-code style), never a G-code name on a machine counted from 1. The toolhead badges on the AMS tray and the overview (`head_toolhead_badge_label()`) take that form too, except a lane rig's head, which stays `E<n>` in either style: the same tray numbers its lanes from 1, so a bare number under a toolhead would read as a lane. A surface that knows a head by its G-code tool (the AMS sidebar's mounted line, the Z offset and toolhead tiles, tool offset progress) names it with `active_head_name_label_for_tool()` or `active_head_label_for_tool()`, which ask `ToolState::head_identity_for_tool()`. A surface that knows it by a backend's head or slot index (the head pickers, the runout-onto-another-head dialog, the tool changer's slot header) uses `active_backend_head_name_label()` or `active_slot_head_name_label()`, which find the head by its extruder, since an `ASSIGN_TOOL` remap gives a backend's head N another tool's number. The stepper resonance tool list has one row per physical head and sends the tool that head holds. The mounted-nozzle badge, `nozzle_label()`, the per-extruder labels (`display_label_for_extruder()`, `tool_name_for_extruder()`), the target tool and the tool-change confirmation name the head the same way (`ToolState::head_identity_for_tool()` / `head_identity_for_extruder()`).

---

## Subject Bindings

| Subject Name | Type | Description |
|--------------|------|-------------|
| `active_tool` | int | Index of the currently active tool; -1 = empty carriage (only where the carriage can be empty, see [The Empty Carriage](#the-empty-carriage)) |
| `tool_count` | int | Total number of tools |
| `tools_version` | int | Monotonically increasing counter, bumped on any tool data change |

**XML binding example:**

```xml
<!-- Show the active tool's badge only on multi-tool printers -->
<lv_obj>
    <bind_flag_if_eq subject="show_tool_badge" flag="hidden" ref_value="0"/>
    <text_small bind_text="tool_badge_text"/>
</lv_obj>
```

**C++ access:**

```cpp
auto& ts = helix::ToolState::instance();
const auto* tool = ts.active_tool();
if (tool) {
    spdlog::info("Active: {} (extruder: {})",
        tool->name, tool->extruder_name.value_or("none"));
}
```

---

## UI Patterns

### Active Tool Badge

On multi-tool printers the nozzle icon carries the active tool's badge as a bold subscript beside the glyph (`ui_xml/components/nozzle_icon.xml`, bound to `show_tool_badge` and `tool_badge_text`). The text comes from `active_tool_badge_label()` (`include/display_numbering.h`) in the printer's tool number style: "1", "T0", or a configured name such as "Left". The temperature overlay passes its own picked-tool subject through the component's `badge_text_subject` prop.

Per-tool temperature displays (print status tiles, controls, temperature overlay) are listed in [MULTI_EXTRUDER_TEMPERATURE.md](MULTI_EXTRUDER_TEMPERATURE.md#ui-integration); the print status tiles observe `tools_version` alongside `extruder_version`.

### Requesting a Tool Change from the UI

Every surface that mounts another tool on a tap asks one function, so a tap refused on one
is refused on all of them with the same words: the home tool switcher
(`src/ui/panel_widgets/tool_switcher_widget.cpp#handle_tool_selected`), a toolhead on the
AMS panel's PARALLEL path (`src/ui/filament/ui_panel_ams.cpp#on_path_toolhead_clicked`) and the
filament panel's Pick up button (`src/ui/filament/ui_panel_filament.cpp#with_target_mounted`).

- **The decision** is the pure `decide_tool_change()` (`include/tool_change_request.h`) over
  `ToolChangeInputs`, which `tool_change_inputs()` reads from live state. In order: the
  mounted tool is `AlreadyActive`; spools on the bed refuse (`spools_on_bed_refusal()`); a
  print that blocks filament ops refuses with the backend's own copy
  (`tool_change_print_refusal()` over `print_blocks_filament_op()`); a backend in
  `AmsAction::PAUSED` refuses with "The filament system needs attention"; any other action
  that holds the system (`ams_action_holds_system()`) is `Busy` and ignored silently; a
  paused job is `ConfirmPaused` whatever the setting; then `ConfirmSetting` or `Immediate`
  from the "Confirm tool changes" setting.
- **The dispatch** is `offer_tool_change()`: refusals raise a warning toast, a confirm
  verdict shows a `modal_confirm`, and the change goes through
  `ToolState::request_tool_change()`. The dialog's primary button decides again from live
  inputs, because a print can start or the filament system can pause while it is open: a
  second verdict that does not dispatch reports itself as the tap would have (the refusal
  toast, or nothing for Busy and AlreadyActive) and runs `on_declined`. A print paused since
  the dialog opened turns `ConfirmSetting` into `ConfirmPaused`: the change is not sent but
  offered again once the dialog has closed, so the user answers the paused warning. `ToolChangeHooks` reports back: `on_success`,
  `on_failed` (after the shared "Tool change failed" toast, possibly off the main thread),
  and `on_declined` for every path that requested nothing, a dialog dismissal included.
  `owner_token` gates the dialog's callbacks, and `resolve_api` is asked when the change is
  sent, so a dialog left open across a reconnect never holds a stale API.
- **The setting** is `SafetySettingsManager::get_tool_change_require_confirmation()`
  (`/safety/tool_change_require_confirmation`, global, default on, subject
  `settings_tool_change_confirm`). Its Settings > Printing row is hidden while
  `tool_count` is below 2.
- **Labels.** The confirmation names the tool with `active_tool_label()`
  (`include/display_numbering.h`), the same text the switcher and its picker show
  ("Toolhead 2 (T1)" on a U1).

### The Target Tool (Filament panel, Controls temperature card, temperature overlay)

A surface that heats, loads or extrudes aims at a **target tool**, which need not be the
mounted one: a toolchanger owner heats or loads a docked tool without picking it up.
There is one target for every such surface: `helix::ui::TargetTool` (`include/target_tool.h`),
a singleton the Controls temperature card, the Filament panel and the temperature graph
all read, so a pick on any of them aims all of them. It holds one `TargetToolSelection`
(`include/target_tool_selection.h`), the rule: until something is chosen it is the mounted
tool; a tool change anywhere moves it to the mounted tool; an empty carriage keeps the
user's pick; reopening a surface never resets it; a pick past a shrunk tool list falls back
to T0. Subscribing replays the mounted tool, which is not a change, so a surface may
`attach()` its PrinterState on every setup.

`TargetTool` publishes what the surfaces bind: `target_tool`,
`target_tool_multi_head` (`ToolState::has_multiple_toolheads()`, never `is_multi_tool()`,
which counts lanes a hub feeds into one head), `target_tool_name` ("Tool 2" or a configured
name), `target_tool_number` ("2", empty with one head), `target_nozzle_label` ("Nozzle 2"),
all in the display numbering so a chip, a segment and a row never disagree, and the target
nozzle's `target_nozzle_temp`, `target_nozzle_target`, `target_nozzle_status_state` and
`target_nozzle_status` (`classify_heater_status()`, the classifier every heater row uses).

**Choosing it.** The Filament panel's head strip (`ui_xml/components/filament_head_strip.xml`,
across the top of the panel in every layout) and the temperature graph's nozzle card
show `ui_xml/components/tool_target_row.xml`: one `tool_switcher_segment` per head, the
Home switcher's own cell, highlighting `_target_state` and calling `tool_target_segment_cb`.
The Controls card's header chip opens the Home switcher's picker in Target mode
(`helix::ui::open_target_tool_picker()`, `include/tool_picker.h`): the target's head is
highlighted, Park and the feeder are hidden, no cell disables, and a pick only aims.
The per-head data all of them draw (filament band, temperature, mounted and target looks,
the row labels) comes from `helix::ui::ToolHeadsModel` (`include/tool_heads_model.h`),
which exists whenever the printer has several heads, with or without a Home widget.
The strip's cells are tabs (`tab` on `tool_switcher_segment`): the target's color runs round
its band into the line under the strip, and a dot marks the mounted head. The model sizes them
(`tool_strip_*`, `ToolHeadsModel::fit_strip()`): from the medium breakpoint tall enough for the
material's name, below it one touch target with a plain color strip. A second line shows the
target beside the reading while the heater is on where it fits (`head_temp_fit()`), in the
heater's color. Heads past what fits scroll sideways inside the strip.

- **Selecting never moves the machine.** Every chooser above only aims. The Filament
  panel's Pick up / Park button at the end of the strip (`decide_target_tool_action()`)
  does the change; Park only where `supports_tool_park()`.
- **Mounted means tool index**, never extruder name: after a park Klipper still names the
  last tool's extruder active. With one head the target is always mounted.
- **Temperatures follow the target.** `TargetTool` reads the target's nozzle through
  `TargetNozzleObservers` (`include/target_nozzle_observers.h`), which watches the mounted
  tool through the active-extruder mirror and a docked one through its own extruder's
  subjects; the surfaces bind the mirrors it publishes. Sends name a
  docked tool's extruder (`set_target(name)`) and the mounted one by `HeaterType::Nozzle`;
  both reach the same nozzle guards. A preset aimed at a docked tool skips a configured
  heating macro, which heats the mounted tool. The Filament panel's mini graph charts the
  target through `TemperatureService::set_mini_graph_extruder()`, leaving the shared
  active extruder alone.
- **Moves that need the carriage pick up first.** Extrude, Retract and Purge (and Load and
  Unload with no filament system, whose macros feed the mounted extruder) call
  `with_target_mounted()`: `offer_tool_change()`, then `ToolArrivalWait` until ToolState
  reports the tool, then the handler runs again and re-checks. The wait drops its step on a
  timeout (`kToolArrivalTimeoutMs`), another tool settling on the carriage, the panel
  leaving the screen, Klipper leaving READY or a filament-system error. A `G1 E` never
  reaches the previous nozzle.

---

## Nozzle size

`helix::nozzle_size` (`include/nozzle_size.h`, `src/printer/nozzle_size.cpp`) is the one
module that knows how a firmware reports and changes a head's nozzle. A head is a physical
extruder, not a T number. Consumers ask `head_nozzle()`: a live `extruderN.nozzle_diameter`
wins over `[extruderN] nozzle_diameter` in the config. The user changes it in the Toolhead
settings overlay (`src/ui/settings/ui_settings_toolhead.cpp`).

Mainline Klipper reads the value once at startup, reports no live field and has no command to
change it. `head_mechanism` in `nozzle_capability()` picks the first row that matches, by
capability and never by board name:

| Signal | Mechanism | What a change does |
|--------|-----------|--------------------|
| Snapmaker U1 reports a per-head nozzle record | `VendorRpc` | The firmware's own call; its own list of sizes; idle only |
| `SET_NOZZLE_DIAMETER` not probed yet, or U1 records pending | `None` | Read-only until known |
| A persisting `SET_NOZZLE_DIAMETER` (Creality K2), first extruder | `KlipperCommand` | `SET_NOZZLE_DIAMETER VALUE=<mm>`, live, no config edit |
| A runtime-only command (Kalico) and an editable config section | `ConfigAndCommand` | Write the config, then `SET_NOZZLE_DIAMETER EXTRUDER= DIAMETER=`; no restart |
| A live value and no command | `None` | The firmware sets it |
| Firmware-supervised config, or no `[extruderN]` section | `None` | Read-only |
| Otherwise | `ConfigEdit` | Edit `[extruderN]`, then restart Klipper |

Flow type (Standard / High Flow) is written by the firmware on a U1. Elsewhere, unless the
extruder reports one, it is the user's statement, kept in the `nozzle/flow_set_heads` and
`nozzle/high_flow_heads` settings.

---

## Key Files

| File | Purpose |
|------|---------|
| `include/tool_state.h` | ToolInfo struct, DetectState enum, ToolState singleton |
| `src/printer/tool_state.cpp` | Discovery, status parsing, subject management |
| `include/printer_discovery.h` | Hardware detection: `tool_names()`, `has_tool_changer()` |
| `include/ams_state.h` | The printer's filament system (linked via backend_index) |
| `include/tool_change_request.h`, `src/ui/filament/tool_change_request.cpp` | The one tool-change decision and dispatch every UI surface uses |

---

## See Also

- **[FILAMENT_MANAGEMENT.md](FILAMENT_MANAGEMENT.md)** -- AMS backend architecture, slot management
- **[MULTI_EXTRUDER_TEMPERATURE.md](MULTI_EXTRUDER_TEMPERATURE.md)** -- Per-extruder temperature subjects
- **[MOONRAKER_ARCHITECTURE.md](MOONRAKER_ARCHITECTURE.md)** -- PrinterDiscovery and status subscriptions
