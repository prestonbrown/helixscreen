# Developer Quick Reference

Quick patterns and cheat sheets for developers working on the HelixScreen codebase. For system design and architectural rationale, see [ARCHITECTURE.md](ARCHITECTURE.md). For comprehensive XML syntax, see [LVGL9_XML_GUIDE.md](LVGL9_XML_GUIDE.md). For driving a running instance — navigate, click, set values, capture screenshots, or an interactive REPL via `helix-screen ctl`/`repl` — see [HELIXCTL.md](HELIXCTL.md).

---

## Class Patterns

HelixScreen uses class-based patterns for all new code. For architectural rationale, see [chapter 08 — Panels, overlays & modals](architecture/08-panels-navigation.md).

### Panel Pattern

**Canonical example:** `include/ui_panel_filament.h` + `src/ui/filament/ui_panel_filament.cpp`

```cpp
class ExamplePanel : public PanelBase {
  public:
    ExamplePanel(helix::PrinterState& printer_state, helix::IMoonrakerAPI* api);
    ~ExamplePanel() override;

    void init_subjects() override;                       // BEFORE the XML is created
    void setup(lv_obj_t* panel, lv_obj_t* parent_screen) override;  // cache widgets, wire observers
    const char* get_name() const override { return "Example"; }
    const char* get_xml_component_name() const override { return "example_panel"; }

  private:
    SubjectManager subjects_;      // registers the subjects, resets them on destruction
    helix::Subject my_subject_;    // include/core/subject.h
    char buf_[128]{};              // backing storage for a string subject
    ObserverGuard temp_observer_;  // one guard per observed subject
};
```

**Note:** `PanelBase` (`include/ui_panel_base.h`) pairs `init_subjects()` / `setup()` with a `SubjectManager subjects_;` member for subject cleanup and `ObserverGuard` members for observer cleanup.

### Manager Pattern (Backend)

**Canonical example:** `include/wifi_manager.h` + `src/network/wifi_manager.cpp`

```cpp
class WiFiManager {
public:
    // No ::instance() — global access is a free function returning shared_ptr:
    //   std::shared_ptr<WiFiManager> get_wifi_manager();

    explicit WiFiManager(bool silent = false);  // Backend auto-selected per platform
    ~WiFiManager();

    // Async operations with callbacks
    std::vector<WiFiNetwork> scan_once();  // Single synchronous scan
    void start_scan(std::function<void(const std::vector<WiFiNetwork>&)> on_networks_updated);
    void stop_scan();
    void connect(const std::string& ssid, const std::string& password,
                 std::function<void(bool success, const std::string& error)> on_complete);

private:
    std::unique_ptr<WifiBackend> backend_;  // Pluggable implementation
};
```

### Modal Pattern

**Canonical example:** `include/ui_info_qr_modal.h` + `src/ui/components/ui_info_qr_modal.cpp`

```cpp
class ConfirmDialog : public Modal {
  public:
    const char* get_name() const override { return "Confirm"; }
    const char* component_name() const override { return "confirm_dialog"; }

  protected:
    void on_ok() override;      // primary button
    void on_cancel() override;  // secondary button, backdrop, ESC
};
```

See `docs/devel/MODAL_SYSTEM.md`; a plain component modal needs no subclass (`helix::ui::ComponentModal::show_owned("component_name")`).

### Domain State Pattern

**Canonical example:** `include/printer_temperature_state.h` + `src/printer/printer_temperature_state.cpp`

PrinterState is composed of 16 focused domain classes. Each owns its LVGL subjects:

```cpp
class PrinterTemperatureState {
public:
    void init_subjects();       // Initialize all subjects
    void deinit_subjects();     // Shutdown cleanup

    lv_subject_t* get_active_extruder_temp_subject();  // Accessor for binding
    void set_active_extruder(const std::string& name); // Update via helix::ui::queue_update

private:
    helix::Subject nozzle_temp_;
    bool initialized_ = false;
};
```

**Domain classes:** `printer_*_state.h` — Temperature, Motion, Fan, Print, Calibration, Capabilities, ExcludedObjects, Network, Versions, Profile, HardwareValidation, PluginStatus, CompositeVisibility, Timelapse, LightIdle, plus `ChamberAirState` (`include/chamber_air_state.h`)

**For architectural rationale, see [chapter 05 — Printer state & singletons](architecture/05-printer-state.md).**

---

### Singleton Subject Cleanup Pattern

**Canonical example:** `src/printer/ams_state.cpp`, `src/settings/settings_manager.cpp`

Singletons with LVGL subjects must register cleanup to avoid Static Destruction Order Fiasco:

```cpp
// In init_subjects():
void MySingleton::init_subjects() {
    if (initialized_) return;
    my_subject_.init_int(0);
    initialized_ = true;
}

// deinit_subjects() - required for LVGL subject cleanup
void MySingleton::deinit_subjects() {
    if (!initialized_) return;
    spdlog::debug("[MySingleton] Deinitializing subjects");
    my_subject_.reset();  // frees its observers, keeps its address for the next init
    initialized_ = false;
}

// Self-registration (last line of init_subjects()) — never from SubjectInitializer
StaticSubjectRegistry::instance().register_deinit(
    "MySingleton", []() { MySingleton::instance().deinit_subjects(); });

// Subjects created once at boot, whose init a printer switch does not re-run:
StaticSubjectRegistry::instance().register_deinit(
    "MyComponent", deinit_my_component_subjects, StaticSubjectRegistry::Lifetime::Process);
```

**See [chapter 11 — Startup & shutdown](architecture/11-startup-shutdown.md) for full pattern.**

---

## Observer Factory (CRITICAL)

Use `core/observer_factory.h` for type-safe, auto-cleaned observers. **Never use raw `lv_subject_add_observer_*` in panels.**

```cpp
#include "core/observer_factory.h"

// Members: ObserverGuard temp_observer_, filename_observer_;
// In setup():
// Integer observer; the handler runs deferred on the UI thread
temp_observer_ = observe<int>(
    get_printer_state().temperature_state().get_active_extruder_temp_subject(),
    this,
    [](MyPanel* self, int32_t temp) {
        self->update_temp_display(temp);
    },
    get_printer_state().get_subjects_lifetime());

// String observer
filename_observer_ = observe<const char*>(
    get_printer_state().print_state().get_print_filename_subject(),
    this,
    [](MyPanel* self, const char* name) {
        lv_label_set_text(self->filename_label_, name);
    },
    get_printer_state().get_subjects_lifetime());
```

**Key patterns:**
- `observe<int>()` / `observe<const char*>()` - int and string subjects; the handler is deferred through the UpdateQueue by default
- `Dispatch::Immediate` (last argument) - handler runs inside the subject notification; only when it cannot touch observer lifecycle
- The 4th argument is the subject owner's lifetime token (`subject_never_freed()` only for subjects that outlive the process)

---

## RAII Guards

### ObserverGuard

Auto-removes LVGL observer on destruction. Safe during shutdown (checks `lv_is_initialized()`).

```cpp
class MyPanel {
    std::vector<ObserverGuard> observers_;

    void add_observer(lv_observer_t* obs) {
        observers_.emplace_back(obs);
    }
    // Observers auto-cleaned when panel destroyed
};
```

### SubscriptionGuard

Auto-unsubscribes from Moonraker client notification subscriptions:

```cpp
SubscriptionGuard sub_;

void setup(helix::IMoonrakerClient* client) {
    sub_ = SubscriptionGuard(client, client->register_notify_update(
        [this](const json& notification) { handle_response(notification); }));
}
// Auto-unsubscribes on destruction
```

### LvglTimerGuard

Auto-deletes LVGL timers:

```cpp
helix::ui::LvglTimerGuard timer_;

void start_polling() {
    timer_.reset(lv_timer_create(poll_cb, 1000, this));
}
// Timer auto-deleted on destruction
```

---

## Threading Model

**WebSocket callbacks run on background thread.** Never call `lv_subject_set_*()` directly!

```cpp
// ❌ WRONG - called from WebSocket thread
void on_ws_message(const json& data) {
    lv_subject_set_int(&temp_subject_, data["temp"]);  // CRASH!
}

// ✅ CORRECT - queue to LVGL thread (helix::ui::queue_update)
void on_ws_message(const json& data) {
    int temp = data["temp"];
    helix::ui::queue_update([this, temp]() {
        lv_subject_set_int(&temp_subject_, temp);
    });
}

// The tagged overload names the work for logging/telemetry:
void on_ws_message(const json& data) {
    helix::ui::queue_update("Panel::on_ws_message", [this, data]() {
        lv_subject_set_int(&temp_subject_, data["temp"]);
        lv_subject_set_int(&bed_subject_, data["bed"]);
    });
}
```

**Pattern:** See `printer_state.cpp` `set_*_internal()` methods.

---

## Component Names (CRITICAL)

**Always add explicit `name` on component tags** - internal view names don't propagate:

```xml
<controls_panel name="controls_panel"/>  <!-- ✅ Findable -->
<controls_panel/>                        <!-- ❌ lv_obj_find_by_name returns NULL -->
```

---

## Icon Component

Font-based MDI icons (~50KB total vs ~4.6MB for images).

```xml
<icon src="home" size="lg" variant="accent"/>
<icon src="wifi" size="sm" color="#warning_color"/>
```

| Property | Values |
|----------|--------|
| `src` | Icon name (see `include/ui_icon_codepoints.h`) |
| `size` | `xs`=16px, `sm`=24px, `md`=32px, `lg`=48px, `xl`=64px (default) |
| `variant` | `primary`, `secondary`, `accent`, `disabled`, `warning` |
| `color` | Hex override (e.g., `"#FF0000"`) - overrides variant |

**C++ API:**
```cpp
helix::ui::icon::set_source(icon, "wifi_strength_4");
helix::ui::icon::set_size(icon, "lg");
helix::ui::icon::set_variant(icon, "accent");
```

**Adding icons:** canonical path in [DEVELOPMENT.md](DEVELOPMENT.md) § "Icon & Font Workflow" (header edit + `make regen-fonts`).

---

## ui_switch Component

Screen-responsive switch with semantic sizes:

```xml
<ui_switch size="medium" checked="true"/>
```

The preset tier comes from the narrow axis, `min(width, height)`, not the height.

| Size | MICRO (≤300) | TINY/SMALL (301-460) | MEDIUM (461-550) | LARGE+ (>550) |
|------|--------------|----------------------|------------------|---------------|
| `tiny` | 24×12px | 32×16px | 48×24px | 64×32px |
| `small` | 32×16px | 40×20px | 64×32px | 88×40px |
| `medium` | 40×20px | 48×24px | 80×40px | 112×48px |
| `large` | 48×24px | 56×28px | 88×44px | 128×56px |

Only four preset tiers exist for seven breakpoints, deliberately: Tiny and Small share one preset (switches are too small to benefit from separate tiers), and Large, XLarge and XXLarge all share the widest one. See `ui_switch_init_size_presets()` in `src/ui/components/ui_switch.cpp`.

---

## Step Progress Widget

```cpp
#include "ui_step_progress.h"

ui_step_t steps[] = {
    {"Step 1", helix::StepState::Completed},
    {"Step 2", helix::StepState::Active},
    {"Step 3", helix::StepState::Pending}
};
lv_obj_t* progress = ui_step_progress_create(parent, steps, 3, false);  // false=vertical
ui_step_progress_set_current(progress, 2);  // Advance to step 3
```

A horizontal row centers each step's dot in its share of the width, so the dots and their
connectors stand centered in the row for any step count, and puts a label under every step. Where the row is too narrow for that,
`ui_step_progress_set_current_label_only(progress, true)` hides the per-step labels and
shows one caption centered under the row, naming the step `ui_step_progress_caption_step()`
picks: the active one, else the last completed, else the first. The caption follows
`set_current()`, `set_completed()` and `set_label()`. The AMS operation sidebar turns it on
for its horizontal stepper (a narrow portrait screen).

Each step's state is an int subject the bar owns (0 pending, 1 active, 2 done, 3 failed),
and its label a string subject; the step components bind them, so the setters only write
subjects. A list XML already drives, like the guided calibration run's
(`calibration_run_step_row`), uses the same `step_progress_step_v` row and
`step_progress_dot` with its own subjects: no number, no connector, a ring while pending.

---

## Sensor Framework

One singleton manager per sensor category, each deriving `SensorManager` (`include/sensor_manager.h`) and called directly (`Manager::instance()`). Headers live flat in `include/` (`*_sensor_manager.h`).

**Available managers:**
- `AccelSensorManager` - ADXL345, LIS2DW, LIS3DH, MPU9250, ICM20948
- `FilamentSensorManager` - Runout detection
- `ProbeSensorManager` - Z-probe tracking
- `WidthSensorManager` - Filament diameter
- `HumiditySensorManager` - Chamber humidity
- `InputSensorManager` - `gcode_button` on/off inputs (doors, buttons) with Door/Other roles
- `TemperatureSensorManager` - `temperature_sensor` / `temperature_fan` objects

**Wiring:** discovery calls each manager's `discover()` then `load_settings()` from `src/printer/printer_discovery.cpp#init_subsystems_from_hardware`, and `rediscover_from_config()` runs `discover()` again on the managers that read config sections once `configfile.config` arrives; status frames reach every manager from `dispatch_status_frame()` (`src/printer/status_dispatch.cpp#dispatch_status_frame`). Every walk goes through `sensor_managers()`, so a new manager is one registry line. A new Klipper object of an existing kind is one row in `src/printer/hardware_object_table.cpp`. Full guide: `SENSOR_MANAGEMENT.md`.

**Accessing state:** Sensors expose LVGL subjects for reactive binding.

---

## Responsive Design Tokens

See **[UI Contributor Guide](UI_CONTRIBUTOR_GUIDE.md)** for the complete responsive token reference (breakpoints, spacing, fonts, component tokens, colors, and how to add new tokens).

**C++ access patterns:**
```cpp
// Spacing
int padding = theme_manager_get_spacing("space_lg");

// Colors — token lookup (handles light/dark)
lv_color_t bg = theme_manager_get_color("card_bg");

// Colors — hex parsing only (NOT for tokens)
lv_color_t c = theme_manager_parse_hex_color("#FF0000");

// Fonts
const lv_font_t* font = theme_manager_get_font("font_body");
```

---

## Subjects & Bindings

### Initialization (BEFORE lv_xml_create!)

```cpp
helix::Subject subj;   // a member; &subj is the lv_subject_t* LVGL calls take

// String (the buffer must outlive the Subject)
static char buf[128];
subj.init_string(buf, "init");
lv_xml_register_subject(nullptr, "my_text", &subj);

// Integer
subj.init_int(0);

// Color
subj.init_color(lv_color_hex(0xFF0000));
```

In panel code use the managed macros instead (`UI_MANAGED_SUBJECT_INT` and friends,
`include/subject_managed_panel.h`): they init, publish to XML and register for cleanup in one
line. Ownership rules: `docs/devel/THREADING.md` § "Subject ownership".

### XML Bindings

| Widget | Binding | Subject Type |
|--------|---------|--------------|
| `lv_label` | `bind_text="name"` | String |
| `lv_slider` | `bind_value="name"` | Integer |
| `lv_arc` | `bind_value="name"` | Integer |

---

## Registration Order (CRITICAL)

Subjects must be initialized BEFORE creating XML to ensure bindings find initialized values. For detailed rationale, see [chapter 02 — Subjects & data flow](architecture/02-subjects-dataflow.md).

```cpp
lv_xml_register_font(...);                    // 1. Fonts
lv_xml_register_image(...);                   // 2. Images
lv_xml_register_component_from_file(...);     // 3. Components (globals first!)
subject.init_*(...);                          // 4. Init subjects (helix::Subject)
lv_xml_register_subject(...);                 // 5. Register subjects
lv_xml_create(...);                           // 6. Create UI
```

---

## Style Properties

⚠️ In `<styles>`: bare names (`bg_color`). On widgets: `style_` prefix (`style_bg_color`).

A `<styles>` block is file-local. A style two files share goes in `ui_xml/styles.xml` and is borrowed as `<style name="styles.press_wash"/>` (see `LVGL9_XML_GUIDE.md` § "Defining Styles").

```xml
<styles>
    <style name="my_style" bg_color="#ff0000"/>  <!-- NO prefix -->
</styles>
<lv_obj style_bg_color="#card_bg"/>              <!-- WITH prefix -->

<!-- Part selectors -->
<lv_spinner style_arc_width:indicator="3"/>
<lv_slider style_bg_color:knob="#ffffff"/>
```

**Parts:** `main`, `indicator`, `knob`, `items`, `selected`, `cursor`, `scrollbar`

**Common properties:**
```xml
width="100" height="200" align="center"
flex_flow="row|column" flex_grow="1"
style_bg_color="#hex" style_bg_opa="50%"
style_pad_all="#space_md" style_radius="8"
style_flex_main_place="space_evenly"
style_flex_cross_place="center"
```

---

## Common Gotchas

| ❌ Wrong | ✅ Correct | See Also |
|----------|-----------|----------|
| `char buf[128];` (stack) | `static char buf[128];` (static/heap) | [ch. 02 — Subjects & data flow](architecture/02-subjects-dataflow.md) |
| `flex_align="..."` | `style_flex_main_place` + `style_flex_cross_place` | [LVGL9_XML_GUIDE.md](LVGL9_XML_GUIDE.md) |
| Register subjects after `lv_xml_create` | Register subjects BEFORE | [ch. 02 — Subjects & data flow](architecture/02-subjects-dataflow.md) |
| `style_img_recolor` | `style_image_recolor` (full word) | |
| `style_pad_row` + `style_flex_track_place="space_evenly"` | Use one or the other (track_place overrides pad_row) | |
| `<lv_label><lv_label-bind_text subject="x"/></lv_label>` | `<lv_label bind_text="x"/>` (attribute, not child) | |
| `lv_obj_add_event_cb()` in C++ | XML `<event_cb trigger="clicked" callback="name"/>` | [ch. 01 — Declarative UI](architecture/01-declarative-ui.md) |
| `lv_label_set_text()` for reactive data | `bind_text` subject binding | [ch. 01 — Declarative UI](architecture/01-declarative-ui.md) |
| Hardcoded colors in C++ | `theme_manager_get_color("card_bg")` | [Responsive Design Tokens](#responsive-design-tokens) |
| `lv_subject_set_*()` from WebSocket | `helix::ui::queue_update()` | [Threading Model](#threading-model) |
| Raw `lv_subject_add_observer_*()` | `observe<int>()` from factory | [Observer Factory](#observer-factory-critical) |

---

## modal_button_row Component

Standard Ok/Cancel button row for modals. Used at the bottom of modal XML layouts.

```xml
<modal_button_row
    primary_text="Save"
    secondary_text="Cancel"
    primary_callback="on_save_clicked"
    secondary_callback="on_cancel_clicked"
    show_secondary="true"/>
```

| Prop | Type | Default | Description |
|------|------|---------|-------------|
| `primary_text` | string | `"OK"` | Right button label |
| `secondary_text` | string | `"Cancel"` | Left button label |
| `primary_callback` | string | — | XML event callback name for primary |
| `secondary_callback` | string | — | XML event callback name for secondary |
| `primary_variant` | string | `"primary"` | Button variant — `"danger"` for destructive actions |
| `tertiary_text`/`tertiary_callback`/… | string | `""` | Optional leading (tertiary) action, e.g. "Reset to defaults"; hidden unless `hide_tertiary="false"` |
| `show_secondary` | string | `"true"` | Declared but not wired in the component template — currently a no-op |

**Note:** `show_secondary` is declared but not referenced in the component view (no-op). There is no `primary_bg_color` prop — use `primary_variant` for the destructive look.

Renders a horizontal divider + two equal-width buttons. See any `*_modal.xml` for usage examples.

---

## ui_markdown Widget

Theme-aware markdown viewer registered as an XML custom widget. Wraps `lv_markdown`.

```xml
<!-- Bind to a subject (reactive updates) -->
<ui_markdown bind_text="release_notes_subject" width="100%"/>

<!-- Static text -->
<ui_markdown text="# Title\nSome **bold** text" width="100%"/>
```

- Uses `LV_SIZE_CONTENT` for height (grows to fit). Wrap in a scrollable container for long content.
- Theme-aware: colors pulled from design tokens automatically.
- Initialize with `ui_markdown_init()` after `lv_xml_init()` and theme init.

**Header:** `include/ui_markdown.h` | **Source:** `src/ui/components/ui_markdown.cpp`

---

## Shaper CSV Parser

Parses Klipper input shaper calibration CSV files for frequency response charting.

```cpp
#include "shaper_csv_parser.h"

auto data = helix::calibration::parse_shaper_csv("/tmp/calibration_data_x.csv", 'X');

// data.frequencies    - frequency bins (Hz)
// data.raw_psd        - raw PSD for requested axis
// data.shaper_curves  - per-shaper filtered responses (name, freq, values)
```

**Header:** `include/shaper_csv_parser.h` | **Tests:** `tests/unit/test_shaper_data.cpp`

---

## Layout System / LayoutManager

Auto-detects screen aspect ratio and loads alternative XML layouts. Themes control colors; layouts control structure.

```cpp
auto& lm = helix::LayoutManager::instance();
lm.init(display_width, display_height);      // Auto-detect
lm.set_override("ultrawide");                // Force layout
bool portrait = helix::is_portrait_layout(lm.type());  // what ui_is_portrait publishes
```

| Layout | Detection | Example Screens |
|--------|-----------|-----------------|
| `standard` | 4:3 to ~16:9 | 800x480, 1024x600 |
| `ultrawide` | ratio > 2.5:1 | 1920x480 |
| `portrait` | ratio < 0.8:1 | 480x800 |
| `micro` | max dim <= 480, min dim <= 272, landscape | 480x272 |
| `micro_portrait` | max dim <= 480, min dim <= 272, portrait | 272x480 |
| `tiny` | max dim <= 480, landscape | 480x320 |
| `tiny_portrait` | max dim <= 480, portrait | 320x480 |

CLI: `--layout ultrawide` | Config: `display.layout` in settings.json

**Full docs:** [LAYOUT_SYSTEM.md](LAYOUT_SYSTEM.md) | **Header:** `include/layout_manager.h`

---

## Config Migration Pattern

Versioned migration system for upgrading existing user configs on update.

**Adding a migration:**
1. Bump `kCurrentConfigVersion` in `include/config.h`
2. Write `migrate_vN_to_vM(json& config, const std::string& config_path)` in `src/settings/config_migrations.cpp` (anonymous namespace)
3. Add `{M, migrate_vN_to_vM},` to the end of `kMigrations`
4. Update `get_default_config()` if the new key needs a default for fresh installs
5. Write tests in `tests/unit/test_config.cpp` with tags `[config][migration][versioning]`

**Rules:** Migrations are append-only, idempotent, never overwrite user data, and log what they do.

**Full docs:** [CONFIG_MIGRATION.md](CONFIG_MIGRATION.md) | **Key files:** `include/config.h`, `src/settings/config_migrations.cpp`

---

## Modal System

Unified modal system with RAII lifecycle, backdrop, stacking, and animations.

```cpp
// Simple modal (no subclass):
lv_obj_t* dialog = helix::ui::ComponentModal::show_owned("print_cancel_confirm_modal");
Modal::hide(dialog);

// Confirmation dialog helper (helix::ui):
helix::ui::ConfirmOptions opts;   // on_cancel, cancel_text, on_dismiss, owner_token
opts.on_cancel = on_cancel_cb;
modal_confirm("Delete?", "Cannot undo.",
    ModalSeverity::Warning, "Delete", on_confirm_cb, opts);

// Alert (single OK button):
modal_alert("Done", "Operation complete.");

// Subclassed modal:
class MyModal : public Modal {
    const char* get_name() const override { return "My Modal"; }
    const char* component_name() const override { return "my_modal"; }
    void on_ok() override { save(); Modal::on_ok(); }
};
```

**Header:** `include/ui_modal.h` | **Source:** `src/ui/ui_modal.cpp`

---

## Multi-Extruder & Multi-Tool Access

Quick patterns for working with the multi-extruder and tool abstraction systems.

### Accessing Multi-Extruder Temperatures

```cpp
#include "printer_state.h"

auto& ps = get_printer_state();
auto& pts = ps.temperature_state();

// Active extruder (decidegrees, tracks set_active_extruder)
lv_subject_t* temp = pts.get_active_extruder_temp_subject();
lv_subject_t* target = pts.get_active_extruder_target_subject();

// Per-extruder by Klipper name
lv_subject_t* t1_temp = pts.get_extruder_temp_subject("extruder1");
if (t1_temp) {
    int deci = lv_subject_get_int(t1_temp);   // 2053 = 205.3C
    float degrees = helix::temperature_rules::deci_to_degrees_f(deci);
}

// Enumerate all extruders
for (const auto& [name, info] : pts.extruders()) {
    spdlog::info("{}: {:.1f}/{:.1f}C",
        info.display_name, info.temperature, info.target);
}

// React to extruder list changes
add_observer(observe<int>(
    pts.get_extruder_version_subject(), this,
    [](MyPanel* self, int32_t) { self->rebuild_temp_display(); },
    get_printer_state().get_subjects_lifetime()
));
```

### Getting Active Tool Info

```cpp
#include "tool_state.h"

auto& ts = helix::ToolState::instance();
const auto* tool = ts.active_tool();
if (tool) {
    spdlog::info("Tool: {} extruder: {} fan: {}",
        tool->name,
        tool->extruder_name.value_or("none"),
        tool->fan_name.value_or("none"));

    // Get temperature for this tool's extruder
    if (tool->extruder_name) {
        auto* temp = ps.temperature_state().get_extruder_temp_subject(*tool->extruder_name);
    }
}
```

### Enumerating Tools

```cpp
auto& ts = helix::ToolState::instance();

for (const auto& tool : ts.tools()) {
    spdlog::info("T{}: mounted={} active={} detect={}",
        tool.index, tool.mounted, tool.active,
        static_cast<int>(tool.detect_state));
}

// Observe tool changes
add_observer(observe<int>(
    ts.get_tools_version_subject(), this,
    [](MyPanel* self, int32_t) { self->rebuild_tool_list(); },
    get_printer_state().get_subjects_lifetime()
));

// Hide UI element on single-tool printers (XML)
// <bind_flag_if_eq subject="tool_count" flag="hidden" ref_value="1"/>
```

### AMS Backend Access

```cpp
#include "ams_state.h"

auto& ams = AmsState::instance();

// The printer's filament system, or nullptr when it has none
AmsBackend* backend = ams.get_backend();

// Per-slot subjects; the token'd form hands out the lifetime observers must hold
lv_subject_t* color = ams.get_slot_color_subject(/*slot=*/0);
SubjectLifetime lt;
lv_subject_t* status = ams.get_slot_status_subject(/*slot=*/0, lt);
```

A printer has one filament system (FILAMENT_MANAGEMENT.md § "One Filament System per Printer").

**Full docs:** [TOOL_ABSTRACTION.md](TOOL_ABSTRACTION.md), [MULTI_EXTRUDER_TEMPERATURE.md](MULTI_EXTRUDER_TEMPERATURE.md), [FILAMENT_MANAGEMENT.md](FILAMENT_MANAGEMENT.md)

---

## See Also

- **[ARCHITECTURE.md](ARCHITECTURE.md)** - System design, patterns, architectural decisions
- **[LVGL9_XML_GUIDE.md](LVGL9_XML_GUIDE.md)** - Complete XML syntax reference
- **[DEVELOPMENT.md](DEVELOPMENT.md)** - Build system and daily workflow
- **[MOONRAKER_ARCHITECTURE.md](MOONRAKER_ARCHITECTURE.md)** - WebSocket API integration
- **[TESTING.md](TESTING.md)** - Test infrastructure and Catch2 usage
- **[TRANSLATION_SYSTEM.md](TRANSLATION_SYSTEM.md)** - i18n system, YAML workflow, adding translations
- **[plans/](plans/)** - Active implementation plans and technical debt tracker
