# Multi-Printer Management (Developer Guide)

How the multi-printer system works internally -- config schema, soft restart lifecycle, UI components, and how to extend it.

---

## Overview

Multi-printer management allows users to configure, switch between, add, and delete multiple Klipper printers from a single HelixScreen device. Each printer has its own connection settings (Moonraker host/port), hardware configuration, macros, filament settings, and panel widgets.

Key properties:

- **Opt-in via a user setting** -- the navbar printer badge is gated on the `show_printer_switcher` setting (Settings > Connection > Printers). Printer count does not gate the badge on its own: `show_printer_switcher` is the single source of truth, and a config migration defaults it off for single-printer setups.
- **Config schema v4** -- per-printer data lives under `/printers/{id}/`, with `df()` routing dynamically to the active printer
- **Soft restart** -- switching printers tears down and reinitializes the entire printer state without restarting the application or LVGL display

### Key Files

| File | Purpose |
|------|---------|
| `include/config.h` | Config class: `df()`, CRUD methods, `slugify()`, `kCurrentConfigVersion` |
| `src/settings/config.cpp` | Config v4 schema, multi-printer CRUD |
| `src/settings/config_migrations.cpp` | `normalize_versionless_document()` |
| `include/printer_switch_flow.h` | `PrinterSwitchFlow`: switching, adding through the wizard, canceling it, and the restart re-entrancy guard |
| `src/application/printer_switch_flow.cpp` | What the config says and in which order the restart steps run |
| `include/printer_session.h` | `PrinterSession`: owns the flow and supplies its teardown and rebuild steps |
| `src/application/printer_session.cpp` | Soft restart lifecycle: `PrinterSession::tear_down_printer_state()`, `PrinterSession::rebuild()` |
| `include/ui_printer_switch_menu.h` | `PrinterSwitchMenu` context menu (extends `ContextMenu`) |
| `src/ui/printers/ui_printer_switch_menu.cpp` | Navbar badge popup: printer list, checkmark active, add button |
| `include/ui_printer_list_overlay.h` | `PrinterListOverlay` (extends `OverlayBase`) |
| `src/ui/printers/ui_printer_list_overlay.cpp` | Settings management: switch, add, delete with confirmation |
| `src/ui/printers/ui_printer_manager_overlay.cpp` | "Manage Printers" button in Printer Manager overlay |
| `src/ui/settings/ui_panel_settings.cpp` | "Printers" row in Settings panel |
| `src/ui/ui_nav_manager.cpp` | Printer badge click handler, switch/add callbacks, `PrinterSwitchMenu` ownership |
| `include/printer_state.h` | `active_printer_name_` subject |
| `src/printer/printer_state.cpp` | Subject initialization and setters |
| `include/wizard_config_paths.h` | Per-printer vs device-level config path constants |
| `ui_xml/printer_switch_menu.xml` | Context menu layout (backdrop, printer list, add button) |
| `ui_xml/printer_list_overlay.xml` | Overlay layout (overlay_panel, list container, add button) |
| `ui_xml/printer_list_item.xml` | Reusable row component (name, check icon, delete button, active state) |
| `ui_xml/navigation_bar.xml` | Navbar badge (`nav_printer_badge`) gated on the `show_printer_switcher` subject |
| `ui_xml/printer_manager_overlay.xml` | "Manage Printers" header action button |

---

## Architecture

```
Config (v4 schema)
  |  /printers/{id}/ per-printer data
  |  /active_printer_id → current printer slug
  |  df() → "/printers/{active_id}/"
  |
PrinterSwitchFlow (soft restart orchestrator, owned by PrinterSession)
  |  switch_printer() → tear_down + rebuild
  |  add_printer_via_wizard() → create entry + wizard + cancel recovery
  |
NavigationManager (callback bridge)
  |  set_printer_callbacks(switch_cb, add_cb)
  |  trigger_printer_switch(), trigger_add_printer()
  |  on_printer_badge_clicked() → PrinterSwitchMenu
  |
  +-- PrinterSwitchMenu (context menu, navbar badge)
  |     Popup near badge: lists printers with checkmark, add button
  |     Actions dispatched via queue_update() to avoid re-entrancy
  |
  +-- PrinterListOverlay (settings overlay)
  |     Full overlay: switch, add, delete (with confirmation modal)
  |     Also reachable from Settings > Connection > Printers
  |
  +-- PrinterManagerOverlay (Section 4)
        "Manage Printers" button → opens PrinterListOverlay
```

### Subject Bindings

| Subject | Type | Description |
|---------|------|-------------|
| `active_printer_name` | string | Human-readable name of the active printer, bound to navbar badge label |
| `show_printer_switcher` | int (0/1) | User setting (Settings > Connection > Printers). Controls navbar badge visibility. |

The navbar badge is gated on the `show_printer_switcher` setting:

```xml
<ui_button name="nav_printer_badge" hidden="true">
  <bind_flag_if_eq subject="show_printer_switcher" flag="hidden" ref_value="0"/>
</ui_button>
```

The badge appears when `show_printer_switcher` is non-zero.

---

## Config Schema (v4)

### Structure

<!-- config_version 4 below is illustrative of the v3->v4 migration that introduced
     the /printers/{id}/ structure, not the current schema head (see kCurrentConfigVersion
     in config.h). -->

```json
{
  "config_version": 4,
  "active_printer_id": "voron-2-4",
  "printers": {
    "voron-2-4": {
      "printer_name": "Voron 2.4",
      "type": "Voron 2.4 350mm",
      "wizard_completed": true,
      "moonraker_host": "192.168.1.100",
      "moonraker_port": 7125,
      "moonraker_api_key": false,
      "heaters": { "bed": "heater_bed", "hotend": "extruder" },
      "temp_sensors": { "bed": "heater_bed", "hotend": "extruder" },
      "fans": { "part": "fan", "hotend": "heater_fan hotend_fan" },
      "leds": { "strip": "", "selected": [] },
      "default_macros": { ... },
      "hardware": { "inventory": {} },
      "filament": { ... },
      "panel_widgets": { ... },
      "printer_image": "shipped:voron-v2"
    },
    "ender-3-pro": {
      "printer_name": "Ender 3 Pro",
      "wizard_completed": true,
      "moonraker_host": "192.168.1.101",
      "moonraker_port": 7125,
      ...
    }
  },
  "display": { ... },
  "input": { ... },
  "language": "en",
  "beta_features": true,
  ...
}
```

### df() Dynamic Routing

The `Config::df()` method returns the JSON pointer prefix for the active printer:

```cpp
std::string Config::df() {
    return "/printers/" + active_printer_id_ + "/";
}
```

All per-printer reads and writes use `df()` as a prefix:

```cpp
// Read printer's Moonraker host
std::string host = cfg->get<std::string>(cfg->df() + "moonraker_host", "127.0.0.1");

// Write printer's name
cfg->set<std::string>(cfg->df() + "printer_name", "My Voron");
cfg->save();
```

When `set_active_printer()` is called, `df()` immediately routes to the new printer's section. All existing code that uses `df()` transparently works with multi-printer -- no code changes needed for per-printer settings.

### Per-Printer vs Device-Level Paths

`wizard_config_paths.h` documents the distinction:

| Category | Path Style | Example |
|----------|-----------|---------|
| **Per-printer** (suffix) | `config->df() + path` | `config->df() + "moonraker_host"` → `/printers/voron/moonraker_host` |
| **Device-level** (absolute) | Direct path | `"/wifi/ssid"`, `"/display/sleep_sec"`, `"/language"` |

Per-printer settings include: connection (host, port, API key), heaters, fans, LEDs, sensors, macros, hardware capabilities, filament config, panel widgets, printer image.

Device-level settings include: WiFi, display, input/touch calibration, language, theme, brightness, sounds, beta_features.

### Migration v3 to v4

`normalize_versionless_document()` restructures versionless single-printer configs (the shipped presets):

1. Reads the old `/printer` object
2. Generates a slug ID from the printer name (e.g., "Voron 2.4" becomes "voron-2-4") via `Config::slugify()`
3. Moves root-level `/filament` and `/panel_widgets` into the printer entry
4. Copies root-level `wizard_completed` into the printer entry
5. Migrates `/display/printer_image` to per-printer path
6. Creates `/printers/{slug}` map and sets `active_printer_id`
7. Removes the old `/printer` key

The migration is idempotent -- if `/printers` already exists, it is skipped.

### Config CRUD

```cpp
// List all printer IDs
std::vector<std::string> ids = cfg->get_printer_ids();

// Add a new printer
json printer_data = {{"wizard_completed", false}};
cfg->add_printer("new-printer", printer_data);

// Switch active printer (updates df() routing)
cfg->set_active_printer("new-printer");

// Remove a printer (refuses if it's the last one)
cfg->remove_printer("old-printer");

// Generate slug from name
std::string slug = Config::slugify("My Voron 2.4");  // "my-voron-2-4"
```

`remove_printer()` prevents removing the last printer and auto-selects the first remaining printer if the active one is removed.

---

## Soft Restart Lifecycle

Switching printers performs a "soft restart" -- the LVGL display stays alive, but all printer state, subjects, UI panels, Moonraker connections, and plugins are torn down and rebuilt.

### tear_down_printer_state()

It runs `teardown_printer_scope()` (`src/application/printer_session.cpp`), which process exit
shares. For a switch, in order:

```
 - Clear the wizard cancel callback and the discovery session state
 - Freeze UpdateQueue (ScopedFreeze - blocks background enqueue)
 - Let AMS, light hold and subject owners send their last commands
 - Disconnect the WebSocket (no more producers)
 - Clear app_globals (manager, API, client, history and other state pointers)
 - helix::nav::shutdown(), close camera fullscreen, stop page scroll buttons
 - Stop UpdateChecker auto-check timer
 - Unload plugins
 - Release history managers, detach services that hold the client
 - Unregister G-code and notification handlers
 - Clear AMS backends (subscription guards hold raw client pointers)
 - update_queue_shutdown() (discard buffered callbacks)
 - Deinit LED auto state and controller
 - Delete all LVGL animations
 - Release PanelFactory + SubjectInitializer, clear ModalStack
 - StaticPanelRegistry::destroy_all()
 - Release global observer guards (notification, active print media)
 - StaticSubjectRegistry::deinit_all(Scope::PrinterSwitch) (LIFO; Process entries stay live,
   ProcessRunOnSwitch entries run and stay registered), then destroy_all() again
 - Destroy JobQueueState, bed occupancy and light hold state
 - ObserverGuard::invalidate_all() (mark all guards as stale)
 - Release MoonrakerManager
 - Reset KeyboardManager
 - Delete LVGL widget tree (app_layout)
```

### PrinterSession::rebuild() (Steps 1-10)

```
 1. Reinitialize UpdateQueue (before moonraker - background threads need the queue)
 2. Init core subjects (PrinterState, AmsState, etc.)
 2b. Seed active_printer_name from config
 3. Init Moonraker (creates client + API + history managers)
 4. Init panel subjects (with API injection + post-init)
 5. Recreate UI (app_layout from XML, wire navigation + printer callbacks)
 6. Run wizard if needed (new printer with wizard_completed=false)
 7. Create overlay panels (if not in wizard)
 8. Reload plugins
 9. Connect to new printer's Moonraker
10. Force full screen refresh
```

### Key Safety Mechanisms

**ScopedFreeze**: During teardown, the update queue is frozen to prevent the WebSocket background thread from enqueuing new callbacks between `drain()` and widget destruction. The freeze thaws when it goes out of scope.

**ObserverGuard invalidation**: Near the end of teardown, `ObserverGuard::invalidate_all()` bumps an epoch that marks every existing guard as stale. During init, when old guards are reassigned (`guard = observe_*()`), the move-assignment safely releases instead of calling `lv_observer_delete()` on freed observer pointers. Guards created after the bump are removed normally, so init needs no closing step.

**Re-entrancy guard**: `m_soft_restart_in_progress` (in `PrinterSwitchFlow`) prevents `switch_printer()`, `add_printer_via_wizard()`, and `cancel_add_printer_wizard()` from running during an active soft restart.

**No restart inside an UpdateQueue drain**: panel code calls `UpdateQueue::drain()` from its own methods, so a restart run by a drain would destroy the panel still on the stack. A switch or add requested during a drain moves to the next LVGL timer tick.

---

## Switch Printer Flow

```
User taps navbar printer badge
  → NavigationManager::on_printer_badge_clicked()
  → PrinterSwitchMenu::show() (context menu near badge)
  → User taps a printer row
  → handle_printer_selected() → dispatch via queue_update()
  → NavigationManager callback → PrinterSwitchFlow::request_switch(printer_id)
    - current printer printing: confirm first ("... The print keeps running after you switch.")
  → PrinterSwitchFlow::switch_printer(printer_id)
    1. Set re-entrancy guard
    2. Config::set_active_printer(printer_id) + save (an unsaved switch does not happen)
    3. Invalidate every per-printer cache (PrinterCacheRegistry)
    4. Paint the "Switching to {name}" card
    5. tear_down_printer_state()
    6. PrinterSession::rebuild()
    7. Navigate to Home panel
    8. The card stays until the connection succeeds or fails, at most 30 s
```

Alternate path: Settings > Connection > Printers > PrinterListOverlay > tap row:

```
PrinterListOverlay::handle_switch_printer()
  → queue_update: NavigationManager::go_back() + trigger_printer_switch()
  → Same PrinterSwitchFlow::request_switch() path
```

---

## Printers Dashboard

The navbar printer badge opens the Printers dashboard (`PrinterDashboardOverlay`, `src/ui/printers/ui_printer_dashboard_overlay.cpp`) on every build but ESP32, which keeps the switcher menu. It shows each configured printer as a tile (camera frame, or the printer's picture) or a row, attention-first, and a tap switches to that printer.

- **Watching:** while the overlay is active, each printer has a `PrinterPeek` (`src/printer/printer_peek.cpp`) over its own watch-only client (`MoonrakerManager::create_watch_client`). A watch-only client writes nothing global: no PrinterState, telemetry connection state or lost-connection notice. Deactivating the overlay destroys every peek, so a printer switch starts with no peer connections open.
- **Model:** `include/printer_dashboard_model.h` holds the pure rules: status deltas, tile state, order, grid fit and tile text. Its cases are `[printer-dashboard]`; the peek's are `[printer-peek]`.
- **Cameras:** one `CameraView::start_feed` per visible tile, at most 10 fps, paused while the display sleeps, and retried 30 s after a stream gives up.
- **Saved state:** `/dashboard/view` (tiles or rows), `/printers/<id>/dashboard_last_seen` (written when the overlay closes), and the `start_on_dashboard` setting, which opens the dashboard at startup when more than one printer is set up.
- **Dev:** `HELIX_MOCK_DASHBOARD_REAL=1` watches the configured real printers from a `--test` session (`MOCK_ENVIRONMENT_VARIABLES.md`).

## Add Printer Flow

```
User taps "+ Add Printer" (in PrinterSwitchMenu or PrinterListOverlay)
  → PrinterSwitchFlow::add_printer_via_wizard()
    1. Set re-entrancy guard
    2. Generate unique ID ("printer-N", loop to avoid collisions)
    3. Store previous printer ID for cancel recovery
    4. Create empty printer entry with wizard_completed=false
    5. Set as active printer, save config
    6. tear_down_printer_state()
    7. Register cancel callback (cancel_add_printer_wizard)
    8. PrinterSession::rebuild()
       └── is_wizard_required() returns true → wizard launches
    9. Clear re-entrancy guard
```

After the wizard completes and the connection comes up, a screen reaching a remote Moonraker
that runs HelixScreen on its own display seeds the new printer's home layout from the layout
that screen published (`include/home_layout_sync.h#HomeLayoutSync`). The new entry has
no saved home layout, so the seed applies at the first default resolution, and the user can
pull it again from the widget catalog. Details in "Layouts shared by the printer's own
screen" in `LAYOUT_SYSTEM.md`.

### Cancel Recovery

If the user cancels the wizard:

```
cancel_add_printer_wizard()
  1. Remove the incomplete printer entry from config
  2. Restore previous active printer ID
  3. Save config, clear recovery state
  4. Defer via queue_update (inside click handler):
     a. Clear wizard state
     b. tear_down_printer_state()
     c. PrinterSession::rebuild()
     d. Navigate to Home
```

The cancel callback is deferred via `queue_update()` because it is called from a wizard button click handler -- the wizard container must survive until the event callback returns.

### Crash Recovery

At startup (Phase 11b in `application.cpp`), the app detects stale incomplete printer entries:

1. If `is_wizard_required()` is true for the active printer
2. Search for another printer with `wizard_completed=true`
3. If found: remove the stale entry, switch to the completed printer, save config
4. If not found: the normal wizard flow runs for the remaining printer

---

## Delete Printer Flow

```
PrinterListOverlay → user taps delete icon on a row
  → handle_delete_printer()
  → modal_confirm("Remove Printer", ..., ModalSeverity::Error)
  → User confirms
  → on_delete_confirm_cb()
    1. Close the confirmation modal
    2. Config::remove_printer(printer_id) + save
    3. If deleted printer was active:
       queue_update → go_back() + trigger_printer_switch(remaining.front())
    4. If deleted printer was inactive:
       queue_update → repopulate list
```

`Config::remove_printer()` refuses to delete the last printer. It counts the printer
objects under `/printers`, not the map's entries, which also hold plain settings keys
such as `show_printer_switcher`.

---

## Entry-Point Visibility

Visibility is driven by the `show_printer_switcher` user setting (toggled from
Settings > Connection > Printers). Entry points:
- **Navbar printer badge** (`nav_printer_badge`) -- gated on the `show_printer_switcher` subject
- **Printer Manager > Manage Printers** header button (`btn_manage_printers`) -- always present in the Printer Manager overlay

The `show_printer_switcher` setting persists to `/printers/show_printer_switcher` in config
(default false) and is mirrored into an LVGL subject by `SettingsManager`.

---

## Threading & Safety

### Deferred Actions

All UI actions that trigger a soft restart must be deferred via `queue_update()`:

```cpp
// PrinterSwitchMenu dispatches via queue_update to avoid re-entrancy
void PrinterSwitchMenu::dispatch_switch_action(MenuAction action,
                                                const std::string& printer_id) {
    auto callback = switch_callback_;
    s_active_instance_ = nullptr;
    hide();
    if (callback) {
        helix::ui::queue_update([callback, action, printer_id]() {
            callback(action, printer_id);
        });
    }
}
```

This ensures the menu widget is fully cleaned up before the soft restart tears down the widget tree.

### ScopedFreeze During Teardown

`tear_down_printer_state()` freezes the update queue first:

```cpp
auto queue_freeze = helix::ui::UpdateQueue::instance().scoped_freeze();
```

This prevents the WebSocket background thread from enqueuing new callbacks between `update_queue_shutdown()` and widget destruction. The freeze remains active through widget tree deletion and thaws when the local variable goes out of scope.

### Re-entrancy Guard

```cpp
bool m_soft_restart_in_progress = false;  // PrinterSwitchFlow
```

Checked at the top of `switch_printer()`, `add_printer_via_wizard()`, and `cancel_add_printer_wizard()`. If true, the call is logged and ignored.

### ObserverGuard Lifecycle

During soft restart, observer guards in surviving singletons (not destroyed by `StaticPanelRegistry`) hold freed observer pointers. The invalidation epoch handles this:

1. `ObserverGuard::invalidate_all()` near the end of teardown
2. During init, when guards are reassigned (`guard = observe_*()`), `reset()` safely releases instead of calling `lv_observer_delete()` on freed memory

---

## Developer Extension Guide

### Adding Per-Printer Config Settings

Use the `df()` prefix for any setting that should be per-printer:

```cpp
// Read
int threshold = cfg->get<int>(cfg->df() + "my_feature/threshold", 50);

// Write
cfg->set<int>(cfg->df() + "my_feature/threshold", new_value);
cfg->save();
```

If adding a constant path suffix used by wizard screens, declare it in `wizard_config_paths.h`:

```cpp
namespace helix::wizard {
constexpr const char* MY_FEATURE_THRESHOLD = "my_feature/threshold";
}
// Usage: cfg->get<int>(cfg->df() + wizard::MY_FEATURE_THRESHOLD, 50)
```

Device-level settings (display, WiFi, language) use absolute paths and do NOT get the `df()` prefix.

### Handling Soft Restart in New Singletons

If you create a singleton that manages LVGL subjects:

1. **Register with StaticSubjectRegistry** inside `init_subjects()`:

```cpp
void MySingleton::init_subjects() {
    if (subjects_initialized_) return;
    // ... create subjects ...
    subjects_initialized_ = true;
    StaticSubjectRegistry::instance().register_deinit(
        "MySingleton", []() { MySingleton::instance().deinit_subjects(); });
}
```

2. **Implement `deinit_subjects()`** to `reset()` each `helix::Subject` (a `SubjectManager`'s
   `deinit_all()` does it for every subject registered with it).

   Pick the entry's `StaticSubjectRegistry::Lifetime` by where its init runs. The default,
   `Printer`, is right when `init_subjects()` runs again on the rebuild path (SubjectInitializer,
   a widget's `init_subjects` hook, a lazy `ensure_*()` on first use). Subjects created once at boot
   (component registration in `xml_registration.cpp`, a process-once guard) take `Process`, or a
   switch removes them for good and every binding to them goes dead. Only XML bindings and C++
   setters may observe a `Process` subject. Process-once cleanup of per-widget state that observes
   printer subjects takes `ProcessRunOnSwitch`.

3. If your singleton creates ObserverGuards, they will be safely handled by the `invalidate_all()` epoch during soft restart.

4. If your singleton is a panel/overlay, register with `StaticPanelRegistry` so it is destroyed during teardown.

### Testing Multi-Printer

In `--test` mode (SDL desktop build), press the **P** key:

- **First press**: Creates a test printer ("Voron 2.4" with ID "voron-24"). The navbar badge appears only if `show_printer_switcher` is on
- **Subsequent presses**: Cycles through configured printers, triggering a full soft restart each time

This exercises the entire switch_printer flow without needing real hardware.

---

## UI Components

### PrinterSwitchMenu (Navbar Badge)

A `ContextMenu` subclass that appears near the navbar printer badge when tapped.

```
┌──────────────────┐
│ Switch Printer    │
│──────────────────│
│ ✓ Voron 2.4      │  ← active printer (checkmark)
│   Ender 3 Pro    │  ← tap to switch
│──────────────────│
│ + Add Printer     │  ← launches wizard
└──────────────────┘
```

The printer list is populated imperatively (not XML-bound) because it is dynamic and short-lived. Rows are created with `lv_obj_create()` + `lv_label_create()` in `populate_printer_list()`.

### PrinterListOverlay (Settings Management)

An `OverlayBase` subclass accessed from Settings > Connection > Printers or Printer Manager > Manage Printers.

```
┌──────────────────────────┐
│ ← Manage Printers        │
│──────────────────────────│
│ ┃ ✓ Voron 2.4     ● 🗑  │  ← checked state = active, green dot, delete
│   Ender 3 Pro      ● 🗑  │  ← tap row to switch, tap 🗑 to delete
│                          │
│ [ + Add Printer        ] │
└──────────────────────────┘
```

Each row is created from the `printer_list_item` XML component, which provides:
- `LV_STATE_CHECKED` styling (left accent border) for the active printer
- Check icon with conditional opacity
- Connection status dot
- Delete button (hidden when only one printer configured)

The list is repopulated on every `on_activate()` to reflect config changes.

### PrinterManagerOverlay (Manage Printers Button)

The Printer Manager overlay's header bar carries a "Manage Printers" action button (`btn_manage_printers`, a `header_action` calling `pm_manage_printers_clicked` that folds to its icon on small and narrow portrait screens). Clicking it opens the `PrinterListOverlay`.

---

## Testing

```bash
# Run in test mode with multi-printer testing
./build/bin/helix-screen --test -vv
# Press P to create test printer and cycle between printers

# Config migration tests
./build/bin/helix-tests "[config]"
```
