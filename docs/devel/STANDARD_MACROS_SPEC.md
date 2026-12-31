# Standard Macros System - Technical Specification

The `StandardMacros` class lives in `src/printer/standard_macros.cpp` (header
`include/standard_macros.h`) and is initialized from discovery
(`src/printer/printer_discovery.cpp#init_subsystems_from_hardware`).

## Overview

The Standard Macros system provides a unified registry that maps semantic operations (Load Filament, Pause, Clean Nozzle, etc.) to printer-specific G-code macros. It supports auto-detection from Moonraker, fallback to HELIX_* helper macros, and user configuration via the Settings UI.

## Goals

1. **Consistent macro handling** - All panels use the same macro resolution logic
2. **Auto-detection** - Automatically find common macros by naming patterns
3. **Fallback support** - Use HELIX_* macros when printer doesn't have its own
4. **Graceful degradation** - Empty slots disable functionality cleanly
5. **User configurability** - Override any slot via Settings overlay

---

## Standard Macro Slots

| Slot | Purpose | Auto-Detect Patterns | HELIX Fallback |
|------|---------|---------------------|----------------|
| `load_filament` | Load filament | LOAD_FILAMENT, M701 | - |
| `unload_filament` | Unload filament | UNLOAD_FILAMENT, M702, **HELIX_UNLOAD_FILAMENT**, QUIT_MATERIAL | HELIX_UNLOAD_FILAMENT |

> **Unload ordering note:** `QUIT_MATERIAL` (Creality K1 family) is matched
> LAST and deliberately below `HELIX_UNLOAD_FILAMENT`: the stock macro purges
> ~100mm forward and retracts only ~62mm - it clears the melt zone for
> manually-cut filament rather than unloading. A printer's own
> `UNLOAD_FILAMENT`/`UNLOAD_MATERIAL`/`M702` always outrank the override.
| `purge` | Purge/prime | PURGE, PURGE_LINE, PRIME_LINE, PURGE_FILAMENT, LINE_PURGE | - |
| `pause` | Pause print | PAUSE, M601 | - |
| `resume` | Resume print | RESUME, M602 | - |
| `cancel` | Cancel print | CANCEL_PRINT | - |
| `bed_mesh` | Bed mesh calibration | BED_MESH_CALIBRATE, G29 | HELIX_BED_MESH_IF_NEEDED |
| `bed_level` | Physical bed leveling | QUAD_GANTRY_LEVEL, QGL, Z_TILT_ADJUST | - |
| `screws_tilt` | Bed screw adjustment | SCREWS_TILT_CALCULATE, BED_LEVEL_SCREWS_TUNE | - |
| `clean_nozzle` | Nozzle cleaning | CLEAN_NOZZLE, NOZZLE_WIPE, WIPE_NOZZLE, CLEAR_NOZZLE, PURGE_NOZZLE, NOZZLE_CLEAN; then a NOZZLE_CLEAN or BOX_NOZZLE_CLEAN command a Klipper extra registers (`printer.gcode.help`) | HELIX_CLEAN_NOZZLE, only with `variable_brush_x` and `variable_brush_y` set |
| `heat_soak` | Chamber/bed soak | HEAT_SOAK, CHAMBER_SOAK, SOAK | - |
| `park_toolhead` | Park the toolhead | PARK, PARK_TOOLHEAD, TOOLHEAD_PARK | HELIX_PARK_TOOLHEAD (not shipped) |
| `nozzle_offset_cal` | Nozzle offset calibration | none (user picks it in Settings > Printing > Filament, shown with 2+ tools) | none; the Controls Nozzle Offset tile stays hidden until it is set |

> **Park fallback note:** `HELIX_PARK_TOOLHEAD` is a reserved name with no
> definition in `assets/config/helix_macros.cfg`, so the fallback tier never
> resolves for this slot - an undetected, unconfigured `park_toolhead` answers
> **Empty**. The Motion screen's Park button then falls back to its own move:
> Z up 10mm (or to the plate's lift floor when a print may still be on the bed), then over
> the rear of the plate (`src/ui/home/bed_plate_context.cpp#park_over_plate_target`,
> `helix::plate_rear_park()`). Park is disabled until every axis is homed and never homes by
> itself. The home Toolhead widget's Park slot takes the same path. Detection is exact-name like every other slot, so underscore-prefixed
> or suffixed variants (`_PARK`, `PARK_2`, ...) never match; a printer wanting
> detection must expose one of the three names verbatim. Config key:
> `standard_macros/park_toolhead` (per-printer prefix applies); the settings row
> is the **Park** row in Macro Buttons.

### Slot States

Each slot can be in one of five states:
- **Configured**: User explicitly selected a macro via Settings
- **Shipped**: The printer database ships a sequence for this printer
- **Auto-detected**: System found a matching macro on the printer
- **Fallback**: Using HELIX_* macro (installed by HelixScreen)
- **Empty**: No macro available; functionality is disabled

A **Configured** entry is verified against the printer's macro list at
`init()` (`StandardMacros::validate_configured()`). A name the printer does not
define - a preset that seeded a template machine's macros, or a Klipper config
change that retired one - is **demoted**: the name moves out of
`configured_macro` into `missing_macro`, and the slot answers as though it were
unconfigured. Dispatch then falls through to the detected macro, the HELIX
fallback, or the caller's own fallback path, instead of sending a command
Klipper will reject. The name is kept rather than dropped - `save_to_config()`
round-trips what the user asked for (the printer may just be mid-restart), and
`requested_macro()` still reports it so Settings can show "you configured this
and it is broken" as distinct from "nothing is assigned here".

### Adaptive bed mesh: `ADAPTIVE` parameter forwarding

`HELIX_START_PRINT` (in `assets/config/helix_macros.cfg`) accepts an optional
`ADAPTIVE` parameter and forwards it into its `BED_MESH_CALIBRATE` call:

```gcode
{% set adaptive = params.ADAPTIVE|default(0)|int %}
...
{% if perform_bed_mesh == 1 %}
    {% if adaptive == 1 %}
        BED_MESH_CALIBRATE ADAPTIVE=1
    {% else %}
        BED_MESH_CALIBRATE
    {% endif %}
{% endif %}
```

This is the forwarding contract behind the adaptive bed mesh behavior. It is a
property of the **single** Bed Mesh pre-print toggle - there is no separate
sub-row. When the printer's `pre_print_options.bed_mesh` entry declares an
`adaptive_param`, the firmware exposes `[exclude_object]`, and there is no custom
`calibration.bed_mesh_gcode` template, `PrinterProfileState::apply_dynamic_options()`
sets `PrePrintOption::adaptive_active` on the bed_mesh option. That single flag:

- **relabels** the toggle from "Auto Bed Mesh" to **"Adaptive Bed Mesh"**
  (`PrePrintOptionsRenderer::label_for`), and
- when the toggle is **ENABLED**, makes the print-start emit BOTH the enable
  param and the adaptive token, e.g. `SKIP_LEVELING=0 ADAPTIVE=1`.

The param name is per-printer (`ADAPTIVE`, `ADAPTIVE_MESH`, …; see
`pre_print_option.h` → `PrePrintStrategyMacroParam::adaptive_param`); the
HelixScreen standard macro uses `ADAPTIVE`. Printers whose `START_PRINT` does NOT
forward such a param simply omit `adaptive_param`, so the toggle stays "Auto Bed
Mesh" with unchanged behavior - adaptive can never be a silent no-op.

---

## Architecture

### Core Class: `StandardMacros`

```cpp
// include/standard_macros.h

enum class StandardMacroSlot {
    LoadFilament, UnloadFilament, Purge,
    Pause, Resume, Cancel,
    BedMesh, BedLevel, ScrewsTilt, CleanNozzle, HeatSoak, ParkToolhead,
    COUNT
};

struct StandardMacroInfo {
    std::string slot_name;        // "load_filament"
    std::string display_name;     // "Load Filament"
    std::string configured_macro; // User override (or empty)
    std::string shipped_macro;    // Sequence the printer database ships (or empty)
    bool shipped_self_prepares;   // That sequence heats, homes and prepares itself
    std::string detected_macro;   // Auto-detected (or empty)
    std::string fallback_macro;   // HELIX_* fallback (or empty)

    bool is_empty() const;        // No macro available
    // Returns first non-empty: configured > shipped > detected > fallback
    std::string get_macro() const;
};

The shipped tier carries a whole sequence rather than a macro name, so a printer
that needs pre-probe housekeeping expresses it as data in `printer_database.json`
instead of a branch in the panel that runs the operation. `resolve_macro_script()`
turns a slot into something runnable: it substitutes `{profile_arg}` (the bed mesh
profile argument with its leading space, empty for the firmware's `default` profile),
`{bed_temp}` (the whole-degree bed temperature to probe at) and `{screws_tilt_builtin}`
(Klipper's SCREWS_TILT_CALCULATE under the name a `[gcode_macro SCREWS_TILT_CALCULATE]`
wrapper's `rename_existing` gave it, from `PrinterDiscovery::screws_tilt_builtin()`; a
shipped sequence naming it on a printer with no such wrapper gives way to the next tier,
so the stock command runs), reports whether the
script marks a place for the profile argument, whether the winner is the shipped tier
(whose commands are all meant to exist), whether it brings its own preparation (only
a shipped sequence whose entry sets `calibration.bed_mesh_self_prepares` or
`calibration.screws_tilt_self_prepares`), and
can be told to refuse the `HELIX_*` fallback - those are "if needed" macros that
return without acting, which is wrong for a button that means "do it now".

class StandardMacros {
public:
    static StandardMacros& instance();

    // Initialize with printer hardware discovery (call after discovery)
    void init(const helix::PrinterDiscovery& hardware, const std::string& printer_type = "");

    // Get info for a slot
    const StandardMacroInfo& get(StandardMacroSlot slot) const;

    // Get all slots (for UI listing)
    const std::vector<StandardMacroInfo>& all() const;

    // Configure a slot (user override)
    void set_macro(StandardMacroSlot slot, const std::string& macro);

    // Execute macro for slot (with empty check)
    bool execute(StandardMacroSlot slot, MoonrakerAPI* api,
                 std::function<void()> on_success,
                 std::function<void(const MoonrakerError&)> on_error);

    // Load/save from config
    void load_from_config();
    void save_to_config();

private:
    std::vector<StandardMacroInfo> slots_;
    void auto_detect(const PrinterDiscovery& discovery);
};
```

### Resolution Order

When executing a macro, the system checks in order:
1. **User configured** - Explicit selection in Settings (verified to exist on the printer; a name that fails verification is demoted to `missing_macro` and skipped here)
2. **Shipped** - The sequence the printer database ships for this printer
3. **Auto-detected** - Found on printer via pattern matching
4. **HELIX fallback** - HelixScreen's helper macro (if available)
5. **Empty** - No macro; `execute()` returns false, caller should disable UI

---

## Configuration

### Config Schema

```json
{
  "standard_macros": {
    "quick_button_1": "clean_nozzle",
    "quick_button_2": "bed_level",
    "quick_button_3": "",
    "quick_button_4": "",
    "load_filament": "",
    "unload_filament": "",
    "purge": "",
    "pause": "",
    "resume": "",
    "cancel": "",
    "bed_mesh": "",
    "bed_level": "",
    "clean_nozzle": "",
    "heat_soak": "",
    "park_toolhead": ""
  }
}
```

- **Empty string** (`""`) = Use auto-detection (or disabled if nothing found)
- **Macro name** = Explicit override

### Quick Buttons

The Controls Panel has up to 4 quick-action macro buttons. Each is configured as a slot name, for
example:
- `quick_button_1`: References a slot name (e.g., `"clean_nozzle"`)
- `quick_button_2`: References a slot name (e.g., `"bed_level"`)

A button never set shows its default, unless a button the user set already runs
that action: then it is empty.

---

## UI Integration

### Settings Overlay

Path: Settings > Printing > Macro Buttons

Layout:
```
┌─────────────────────────────────────┐
│ ← Macro Buttons                     │
├─────────────────────────────────────┤
│                                     │
│ Quick Button 1     [Dropdown ▼]     │
│ Select macro for first button       │
│                                     │
│ Quick Button 2     [Dropdown ▼]     │
│ Select macro for second button      │
│ ... Quick Buttons 3 and 4 ...       │
│ Paused Menu Macro 1 and 2           │
│                                     │
│ ─────────────────────────────────── │
│                                     │
│ Standard Macros                     │
│ Configure macros for operations     │
│                                     │
│ Load Filament      [Dropdown ▼]     │
│ Unload Filament    [Dropdown ▼]     │
│ Purge              [Dropdown ▼]     │
│ ... etc ...                         │
│                                     │
│ ℹ️ Empty slots disable functionality │
└─────────────────────────────────────┘
```

### Dropdown Options

Each standard macro dropdown shows:
1. `(Auto: DETECTED_NAME)` - if auto-detected, shows what was found
2. `(Empty)` - explicitly disable functionality
3. All discovered printer macros (alphabetically sorted)

---

## Panel Integration

### FilamentPanel
```cpp
void FilamentPanel::execute_load() {
    if (!StandardMacros::instance().execute(
            StandardMacroSlot::LoadFilament, api_,
            []() { NOTIFY_SUCCESS("Loading filament..."); },
            [](auto& err) { NOTIFY_ERROR("Load failed: {}", err.user_message()); })) {
        NOTIFY_WARNING("Load filament macro not configured");
    }
}
```

### ControlsPanel
- Quick buttons execute the configured slot
- If slot is empty, button is hidden
- `refresh_macro_buttons()` updates labels after config change

### PrintStatusPanel
- Pause/Resume/Cancel use StandardMacros
- Buttons disabled (grayed) if slot is empty

---

## Related Files

- `include/standard_macros.h`, `src/printer/standard_macros.cpp` - The registry
- `include/printer_discovery.h` - Macro discovery (`has_macro()`, `macros()`), via `IMoonrakerAPI::hardware()`
- `assets/config/helix_macros.cfg` - HELIX_* macro definitions; `src/printer/macro_manager.cpp` installs and updates them
- `include/ui_settings_macro_buttons.h`, `src/ui/settings/ui_settings_macro_buttons.cpp`, `ui_xml/macro_buttons_overlay.xml` - The Macro Buttons settings overlay
- `include/config.h` - `MacroConfig` struct, `get_macro()` method
- `ui_xml/settings_display_overlay.xml` - Reference overlay pattern
