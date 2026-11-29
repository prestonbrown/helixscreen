# Hardware inventory (#2184)

One per-printer record of every discovered object and the state the user gave it. It
replaces `hardware/expected`, `hardware/optional`, the last-session snapshot diff and the
reconfig-wizard path for missing role hardware. Decisions: the issue's 2026-11-28 comment.

## Data model

`include/hardware_inventory.h`, `src/printer/hardware_inventory.cpp` (pure, no LVGL).

```cpp
namespace helix::inventory {
enum class Kind { Heater, Extruder, TemperatureSensor, Fan, Led, FilamentSensor, FilamentSystem };
enum class Stored { New, Acknowledged, Ignored, NotATool };        // persisted
enum class State  { InUse, New, Acknowledged, Ignored, NotATool }; // shown

struct Item {
    std::string name;       // Klipper object name, or a filament system's expected-hardware name
    Kind kind;
    State state;
    bool present;           // in this discovery
    bool missing_warns;     // !present && (InUse || Acknowledged || NotATool)
};

struct Inventory {
    std::map<std::string, Stored> entries;   // persisted part
    static Inventory load(const Config&);    // reads <df>/hardware/inventory
    void save(Config&) const;
};

// The one classification. In use is derived, never stored: a fan role, a selected
// LED strip, a saved filament sensor, the hotend/bed heater role, a detected filament
// system the wizard recorded, an extruder that is a tool.
std::vector<Item> classify(const Inventory&, const PrinterDiscovery&, const Config&);

// What a discovery changes in the persisted part: a never-seen object that is not in
// use is recorded New (and counted for the one notice); an in-use object is recorded
// Acknowledged silently, so dropping its role later does not make it New.
struct DiscoveryDelta { std::vector<std::string> newly_recorded; };
DiscoveryDelta record_discovery(Inventory&, const PrinterDiscovery&, const Config&);

std::vector<std::string> non_tool_extruders(const Inventory&);
}
```

Storage, per printer: `printers/<id>/hardware/inventory` = `{ "<object>": "new" | "acknowledged" | "ignored" | "not_a_tool" }`.
Unknown values read as New. `Not a tool` is offered only on an `Extruder` row and also
counts as seen-and-accepted, so a missing one warns like Acknowledged.

Kinds come from `hw::classify_object()` (`src/printer/hardware_object_table.cpp`), never a
second name parser. Backend filament sensors (`PrinterHardware::is_ams_sensor`) stay out,
as today.

## Rules

| Event | Behavior |
|---|---|
| Object never recorded, not in use | Recorded New. All such objects of one discovery make ONE notice, "N new items found" (plural via `tr_plural`), action View opens Hardware Health. A New entry is never re-noticed. |
| Object never recorded, in use | Recorded Acknowledged, no notice. |
| In use / Acknowledged / Not a tool, absent | One quiet WARNING notice per boot per printer ("N items not found"), until it comes back, its role is re-pointed, or it is set to Ignored. A process-lifetime set (keyed printer id) gates it, so reconnects do not repeat it. |
| New, absent | Dropped from the list silently (never accepted). |
| Ignored | Never warns, present or absent. |
| Critical (no extruder) | Unchanged: `validate_critical_hardware`, error notice, unless the extruder is Ignored. |
| Role names hardware this printer never reported (preset stock name) | Settled to "" quietly, as `guided_reconfig_steps()` does today; "reported" is now "has an inventory entry". |

Nothing pops up mid-use: no wizard launches from discovery for missing role hardware.

## Not a tool

The list must reach discovery's parse, which runs on the WebSocket thread.

- `PrinterDiscovery` gains `set_non_tool_extruders(std::vector<std::string>)`, a member
  that `clear()` keeps, and `tool_extruder_names()`: heaters passing `is_extruder_name()`
  minus that list. Both the #1350 count in `PrinterDiscovery::parse_objects`
  (`src/printer/printer_discovery_parse.cpp`, `count_extruder_names(heaters_)`) and
  `ToolState::init_tools` (`src/printer/tool_state.cpp`, the `discovered_extruders_` loop)
  read `tool_extruder_names()`: one predicate, so the tool count, the TOOL_CHANGER backend
  (`register_detected_ams_systems`), the Tool Switcher, per-tool tiles and the tool map all
  follow.
- `IMoonrakerClient::set_non_tool_extruders()` stores the list under the sequence's
  `hardware_mutex_` (`src/api/moonraker_discovery_sequence.cpp#parse_objects`) and the mock's
  `modify_hardware` path (`src/mock/moonraker_client_mock_discovery.cpp`). `PrinterSession`
  sets it from the inventory on the main thread before each `discover_printer`.
- The heater keeps its place in `heaters()`, so temperature surfaces still show it.
- Marking takes effect at the next discovery. The row says "Tool changes and per-tool
  filament won't include this extruder" and the change offers Restart now
  (`app_request_restart_service()`), since a live re-init of ToolState and the AMS backend
  is out of scope. **Decision for the lead:** restart prompt (proposed) vs live rediscovery.
- Telemetry `extruder_count` and `PrinterDetector` keep the raw heater count: they describe
  the machine, not the tools.

## Hardware Health

`ui_xml/hardware_health_overlay.xml`, `src/ui/settings/ui_settings_hardware_health.cpp`.

- Sections: Critical, Not found, New, then All hardware grouped by kind. The "Changed from
  last session" section and its subject go.
- Rows reuse `hardware_issue_row` (extended with a `state` prop instead of a fork) and
  `setting_dropdown_row` for the state picker. New rows get "Set up", which opens the kind's
  existing overlay: Fan -> `get_fan_settings_overlay()`, Led -> `get_led_settings_overlay()`,
  FilamentSensor / TemperatureSensor / Heater -> `get_sensor_settings_overlay()`, Extruder ->
  a `modal_confirm` "Is this a tool?" (Tool = Acknowledged, Not a tool = NotATool). Any
  action on a New row also moves it off New.
- The untranslated Save dialog goes away with Save; every new string is `lv_tr` and lands in
  every locale.
- `PrinterHardwareValidationState` (`include/printer_hardware_validation_state.h`) drops the
  session count and holds the classified list.

## Consumers to change

| File | Change |
|---|---|
| `include/hardware_validator.h`, `src/printer/hardware_validator.cpp` | validate() = critical + `inventory::classify`; drop snapshot, expected/optional helpers, `validate_session_changes`, `load_seen_hardware`; notify_user takes the delta and the per-boot gate |
| `include/hardware_role_registry.h`, `src/printer/hardware_role_registry.cpp` | `guided_reconfig_steps`/`SeenHardware` become a "settle never-reported roles" helper reading the inventory; `unresolved_guided_steps`, `decline_unresolved_guided_roles`, `settle_targeted_reconfig` lose discovery callers (kept only if the wizard still uses them) |
| `include/hardware_setup_prompter.h`, `src/application/hardware_setup_prompter.cpp` | drop `HardwarePrompt::Reconfig`, `launch_reconfig_wizard`, `reconfig_shown`, `begin_discovery_cycle`; deferred offer and type mismatch stay |
| `src/application/discovery_steps.cpp` | `acknowledge_deferred_hardware` acknowledges all discovered into the inventory; `validate_hardware` records + notifies; `save_validation_snapshot` step removed |
| `src/ui/wizard/ui_wizard.cpp#ui_wizard_record_expected_hardware` | records Acknowledged entries |
| `src/application/application_startup.cpp` (`--wizard`) | clears `hardware/inventory` instead of the three keys |
| `src/system/config.cpp` (defaults + ensure) | `hardware: {inventory: {}}` |
| `src/system/config_migrations.cpp`, `include/config.h` | v36->v37 |
| `src/printer/printer_discovery_parse.cpp`, `include/printer_discovery.h`, `src/printer/tool_state.cpp` | Not a tool, above |
| `include/i_moonraker_client.h`, discovery sequence, mock client, `src/application/printer_session.cpp` | pass the list |
| `ui_xml/hardware_health_overlay.xml`, `ui_xml/hardware_issue_row.xml`, `src/ui/settings/ui_settings_hardware_health.cpp`, `include/printer_hardware_validation_state.h` + its .cpp | UI above |
| `docs/devel/CONFIG_MIGRATION.md`, `docs/devel/MOCK_ENVIRONMENT_VARIABLES.md`, `docs/devel/architecture/06-discovery-capabilities.md` | describe the inventory |
| `firmware/.../app_srcs*.txt` | add `hardware_inventory.cpp` |

## Migration v36 -> v37

`fix/1888-switch-saves` takes v36; this branch uses v37 and its migration commit is rebased
onto main after that lands (the `kMigrations` static_assert needs the v36 row). Per printer:
`hardware/optional` -> Ignored (wins); `hardware/expected` -> Acknowledged; names in
`hardware/last_snapshot`, `seen_fans`, `seen_heaters` not otherwise listed -> New (already
seen, so no notice). Then the five old keys are removed. The 28 presets keep their old
`hardware/expected` block; version-0 documents run the chain, so v37 converts them at load
(`tests/unit/test_config.cpp` loads every preset). Test: `tests/unit/test_config_migration_v37.cpp`.

## Commits (each builds and passes its tags)

1. `hardware_inventory` model: load/save, classify, record_discovery (+ tests `[inventory]`).
2. Not a tool in discovery + ToolState (+ tests `[inventory][tool-state]`, `[printer_discovery]`).
3. Client plumbing: set_non_tool_extruders through sequence, mock, PrinterSession.
4. Validator on the inventory; notices (new once, missing per boot); remove snapshot diff
   (`[hardware][validator]`, `[hwvalidate][roles]`, `[discovery_steps]`).
5. Remove the reconfig path from HardwareSetupPrompter; role settle reads the inventory
   (`[hardware_prompt]`, `[hwrole]`).
6. Wizard + `--wizard` + defaults write the inventory (`[wizard][hardware][deferred]`).
7. Hardware Health UI, translations (`[hardware_health]`, `make translations` check).
8. Migration v37 (after fix/1888 lands) + docs; final commit with `HELIX_QC_ALL_AT_COMMIT=1`.

## Tests (behavior, each broken once to see red)

- States persist: set Acknowledged/Ignored/Not a tool, reload Config, same states.
- New: a new fan on discovery records New and yields one notice; the next discovery and
  next boot yield none; acting on it removes it from New.
- Missing: an Acknowledged LED absent warns at first discovery, not on a reconnect in the
  same boot, again after a simulated boot (gate reset), never once Ignored, never once
  back.
- Role re-point: a part-fan role naming an absent fan warns; re-pointing it to a present
  fan clears the warning.
- Not a tool: two extruders plus `extruder1` marked: discovery has no tool names, no
  TOOL_CHANGER system, ToolState builds one tool, `heaters()` still lists `extruder1`.
- Migration: expected/optional/snapshot fixtures map to the table above; old keys gone.
- Screenshots of Hardware Health at 800x480 and the smallest breakpoint at the end.
