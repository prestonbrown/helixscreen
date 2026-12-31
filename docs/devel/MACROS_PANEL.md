# Macros Panel (Developer Guide)

The Macros Panel system: full-screen overlay for browsing and executing Klipper macros, parameter detection and input, home panel widgets, and standard macro slot resolution.

**Key files**: `include/ui_panel_macros.h`, `src/ui/controls/ui_panel_macros.cpp`, `ui_xml/macro_panel.xml`, `ui_xml/macro_card.xml`

---

## Architecture Overview

The Macros Panel is an overlay that lists all discovered Klipper macros, handles dangerous-macro confirmation, detects parameters, and dispatches execution. Two home panel widgets provide quick access (both default to 1x1, can be resized, and can be placed more than once).

```
Home Panel
├── MacrosWidget (1x1) ──────────→ Opens MacrosPanel overlay
├── FavoriteMacroWidget (1x1) ──→ Executes a single configured macro
│   └── fetch_and_execute()
│       ├── Dangerous? → modal_confirm()   (always, ignores the toggle)
│       ├── require_confirmation off → execute_macro_gcode() with the saved
│       │                                values, no dialog
│       └── require_confirmation on  → same three knowledge levels as the panel,
│                                      with the Safety confirm on KNOWN_NO_PARAMS
│
MacrosPanel (overlay)
├── macro_panel.xml ──→ overlay_panel with title "Macros"
│   ├── status_message ──→ bound to "macros_status" subject
│   ├── macro_list (scrollable) ──→ populated by C++
│   │   └── macro_card.xml × N ──→ one per visible macro
│   └── empty_state ──→ shown when no macros
│
├── populate_macro_list()
│   └── MoonrakerAPI::hardware().macros() → sorted → filtered → create_macro_card()
│
├── on_macro_row_clicked (XML event callback)
│   └── fetch_params_and_execute()
│       ├── Dangerous? → modal_confirm() → fetch_params_and_run()
│       ├── A print holds the machine? → modal_confirm() → fetch_params_and_run(held)
│       └── Safe? → fetch_params_and_run()
│           ├── KNOWN_NO_PARAMS → execute_macro()
│           ├── KNOWN_PARAMS → MacroParamOverlay → execute_with_params()
│           └── UNKNOWN → MacroParamOverlay (freeform) → execute_with_params()
│
└── execute_with_params()
    ├── SET_GCODE_VARIABLE for variable overrides
    └── MACRO_NAME KEY=VALUE... via api->execute_gcode()
```

### Key Files

| File | Purpose |
|------|---------|
| `include/ui_panel_macros.h` | MacrosPanel class (extends OverlayBase) |
| `src/ui/controls/ui_panel_macros.cpp` | Implementation -- macro list, click handling, execution |
| `ui_xml/macro_panel.xml` | Layout: overlay_panel with scrollable macro_list + empty_state |
| `ui_xml/macro_card.xml` | Reusable card component: icon + name + chevron, clicked callback |
| `include/macro_param_cache.h` | Pre-parsed macro parameters (populated during discovery) |
| `include/macro_param_defaults.h` | Saved per-macro parameter defaults + the Ask toggle |
| `include/macro_executor.h` | `decide_macro_run()`: the one run decision every surface shares |
| `include/macro_param_overlay.h` | The run prompt for a macro's parameters: a dialog for one or two fields, else a slide-in panel |
| `include/standard_macros.h` | 13 standard macro slots with auto-detection |
| `include/macro_manager.h` | HelixScreen helper macro (helix_macros.cfg) install/update |
| `include/ui_settings_macro_buttons.h` | Settings overlay for quick buttons, paused-print macros and standard macro slots |
| `include/favorite_macro_widget.h` | Home panel widget (Macro Button) that runs one configured macro |
| `include/favorite_macro_config.h` | Per-instance widget config (macro, icon, color, `require_confirmation`) |
| `include/favorite_macro_overlay.h` | The widget's Macro / Appearance / Options settings panel |
| `ui_xml/favorite_macro_overlay.xml` | Layout for that panel, including the Options tab |
| `src/ui/panel_widgets/macros_widget.h` | Home panel widget that opens the Macros overlay |
| `ui_xml/components/panel_widget_macros.xml` | XML for macros home panel widget |
| `ui_xml/components/panel_widget_favorite_macro.xml` | XML for favorite macro home widget |

---

## Macro Discovery and Display

Macros come from `MoonrakerAPI::hardware().macros()`, populated during printer discovery. The panel sorts them alphabetically.

A long-press on a row enters edit mode, which lists every macro with a visibility checkbox; the header Save keeps the choice, and Back discards it. Until a choice has been saved, macros prefixed with `_` are the hidden ones (`include/macro_edit_logic.h`).

### Display Name Prettification

`prettify_macro_name()` converts raw Klipper macro names to human-readable form:

It calls `get_display_name()` (`src/printer/device_display_name.cpp`), which turns underscores into spaces, drops a leading underscore or `HELIX_` prefix, and keeps all-uppercase words as they are. Discovery stores macro names in uppercase, so:

- `CLEAN_NOZZLE` becomes "CLEAN NOZZLE"
- `HELIX_CLEAN_NOZZLE` becomes "CLEAN NOZZLE"

---

## Dangerous Macro Protection

These macros show a confirmation dialog before execution:

- `SAVE_CONFIG`
- `FIRMWARE_RESTART`
- `RESTART`
- `SHUTDOWN`
- `M112`
- `EMERGENCY_STOP`

So does a macro whose body restarts the host (`PrinterDiscovery::macro_restarts_host()`).

The confirmation uses `modal_confirm()` with appropriate severity level.

Dangerous macros are the one gate nothing can turn off. The Macro Button widget's
per-instance "Require Confirmation?" opt-out (below) is checked *after* this
branch has already returned, so opting out cannot arm a one-tap `EMERGENCY_STOP`
(#925).

## A print on the bed

While a print holds the machine (printing or paused, `job_holds_machine()`), every
surface that runs a user macro asks "Run Macro During Print?" once
(`ui::confirm_macro_during_print`) before it runs or opens its parameter panel: the
Macros panel, the Favorite Macro and Toolhead widgets (`run_home_macro`, whose
"Require Confirmation?" opt-out cannot disarm it), and the macro-slot buttons
(`run_macro_button`: the Controls quick buttons and the Filament panel's Clean). Any macro may move the toolhead, and which ones do
cannot be told from the name: a nozzle-clean macro run on a paused print crossed the
bed at Z 5 through a 41 mm part (bundle 4DVFM577). It is one tap of friction, never a
refusal. A macro that controls the job itself skips it
(`StandardMacros::is_print_control_macro`: CANCEL_PRINT, PAUSE, RESUME, and whatever the
Cancel, Pause and Resume slots run on this printer). While a print is paused, More on the print status
panel also offers Load, Unload, Purge and up to two macros picked in Settings > Macro Buttons. A dangerous macro keeps its own dialog instead, and an accepted dialog is
never followed by the Safety setting's "Run X?". The Controls quick buttons are also
grayed out during a print (`moves_machine`); the dialog backs them up for the
remote-control server.

---

## Macro Button: per-widget confirmation

Each Macro Button widget instance carries its own `require_confirmation` flag
(`FavoriteMacroConfig`, default `true`), edited on the Options tab of the widget's
settings panel. It governs both prompts a run can raise:

| `require_confirmation` | Tapping the widget |
|------------------------|--------------------|
| `true` (default) | `KNOWN_PARAMS` / `UNKNOWN` → `MacroParamOverlay` (prefilled with the saved defaults when a record exists). `KNOWN_NO_PARAMS` → the Settings → Safety & Alerts "Confirm before running macros" dialog, when that setting is on. |
| `false` | `execute_macro_gcode()` with no dialog. The saved defaults' values ride along; with no record the macro runs bare, as before. |

The two prompts collapse into one switch because they answer the same question:
for a macro with parameters the param panel *is* the confirmation step, so a
widget that wants one-tap execution has to suppress both. Note the asymmetry with
the global Safety setting - that one only ever gated `KNOWN_NO_PARAMS` runs, and
still does; `require_confirmation` sits in front of it.

`UNKNOWN` is worth calling out: macros registered through Klipper's
`register_command` have no `gcode_macro` template to parse, so they land there and
would otherwise raise the freeform param panel on every tap regardless of whether
they take arguments. Turning confirmation off is how a user says "this one takes
nothing, just run it".

**Interaction with saved defaults.** The saved record carries its own
`ask_for_params` toggle (below). On the widget the two switches multiply: the
param panel appears only when `require_confirmation && ask_for_params`. Turning
either off suppresses it - `require_confirmation` off because the whole widget is
one-tap by design, `ask_for_params` off because the user saved these values
precisely to stop retyping them. In both cases the saved values still go with the
run; only the form disappears.

**Storage.** `require_confirmation` is written into the widget's `config` object
under `panel_widgets/<panel>/pages[]/widgets[]`, and omitted when `true` to keep
the JSON minimal. Before config v23 the same switch was stored inverted as
`skip_param_prompt`, which suppressed only the param panel. `migrate_v22_to_v23()`
(`src/settings/config.cpp`) rewrites it in place;
`favorite_macro_config_from_json()` also reads the legacy key, for configs the
migration cannot reach (preset assets, hand-edited files).

---

## Parameter Handling

MacroParamCache pre-parses parameters during macro discovery and classifies each macro into one of three knowledge levels:

| Level | Behavior |
|-------|----------|
| **KNOWN_NO_PARAMS** | Execute immediately, no panel |
| **KNOWN_PARAMS** | Show MacroParamOverlay with detected fields and defaults |
| **UNKNOWN** | Show MacroParamOverlay with freeform parameter input |

### Parameter Flavors

Parameters come in two types, handled differently at execution time:

| Type | Source | Execution |
|------|--------|-----------|
| **Variables** | `variable_*` in Klipper macro config | `SET_GCODE_VARIABLE` commands sent before macro call |
| **Params** | Jinja2 `params.*` references | Appended as `KEY=VALUE` to the macro call |

### Saved parameter defaults

`MacroParamDefaults` (`include/macro_param_defaults.h`) keeps one record per
macro - a `values` map plus an `ask_for_params` toggle that defaults on - under
the active printer's config subtree, keyed by lowercased macro name exactly like
MacroParamCache. A record with no values and ask still on is removed, so a macro
whose fields were all cleared costs nothing. There is no config migration: the
key simply appears the first time a record is saved.

The run decision is `decide_macro_run()` (`include/macro_executor.h`), one pure
function every surface calls - panel, favorite-macro widget, filament router,
quick buttons. Its rules, which the header comment states in full:

- **Saved values never complete a run on their own.** A `KNOWN_PARAMS` macro
  runs without a prompt only when the caller's `known_values` cover every
  declared parameter; a fully-saved record still prompts, because a saved value
  is what the user last typed, not what they chose for this run. What skips the
  prompt is `ask_for_params` off (or the surface's own policy suppressing it).
- **Prefill is saved overlaid by known.** When the modal does open, it shows
  the saved values with `known_values` (e.g. a quick button's preset) winning
  on any parameter both supply.
- A run that raises no modal carries the saved values overlaid by the caller's
  known_values - a filament load's computed nozzle temp wins over a saved TEMP
  on the same name - both filtered to the macro's declared names. A
  `Suppress`-policy surface passes no known values, so it sends only the saved
  record's values and the tool. Dangerous-macro
  confirmation is decided before any of this and cannot be disarmed by it.

- **The tool is a known value.** Load, Unload, Purge and Clean Nozzle set
  `MacroRunRequest::tool_number` on a printer with several toolheads, and it goes out
  under every parameter that `selects_tool()` (`include/macro_params.h`): `T`, `TOOL`,
  `TOOLHEAD`, `HEAD` or `EXTRUDER` with a literal default of `0`, the macros that act on
  the first tool when it is left out. It applies under every policy and beats a saved
  value. With no tool known (an empty carriage) the parameter
  dialog requires the number, and a surface that raises no dialog refuses with a toast
  (`MacroRunAction::NeedsTool`): the bare macro would act on the first tool. Where the tools are lanes
  (`ToolState::tool_numbers_pick_heads()` is false) a macro's `T` may be a lane or a head,
  so nothing is filled in or asked and the macro runs as written. The Macros panel, Favorite Macro and Toolhead widgets run a macro the user
  picked by name, so they do not set it.

Each surface builds the same `MacroRunRequest`: `prompt_for_params` is the
conjunction of its own policy and the record's `ask_for_params` - the panel
passes ask as-is, the widget `require_confirmation && ask`, the filament router
`(policy != Suppress) && ask` - and `saved_values` carries the record's values.

**Editing a record.** Two entry points, both `KNOWN_PARAMS` macros only: the
Macros panel's edit mode shows a tune action on those rows, and the widget
settings panel's Options tab shows a "Default Parameters" action row (hidden
otherwise, via the `fav_macro_has_param_defaults` subject recomputed per macro).
Both open `MacroParamOverlay::show_for_defaults()` - the same parameter fields
prefilled from the record, retitled "Default Parameters", with Save at the foot and
the "Ask for parameters" toggle under the fields.

---

## Standard Macros System

13 semantic slots provide consistent access to common operations:

- LoadFilament, UnloadFilament, Purge, Pause, Resume, Cancel
- BedMesh, BedLevel, ScrewsTilt, CleanNozzle, HeatSoak
- ParkToolhead, NozzleOffsetCal (never auto-detected)

### Resolution Priority

1. User configured (via Settings) - verified to exist on the printer before it is trusted
2. Shipped (a macro or script from the printer database)
3. Auto-detected (pattern matching against discovered macros)
4. HELIX fallback (built-in helper macros from `helix_macros.cfg`)
5. Empty (slot not available)

A configured name the printer does not define is demoted at init and the slot
resolves as though unconfigured. In the Controls panel a demoted slot keeps its
button in place but grays it out - a button that disappears reads as a bug in
the screen, while a disabled one points at the assignment that needs fixing -
rather than sending a command Klipper would reject with "Unknown command".

See `STANDARD_MACROS_SPEC.md` for the full specification.

---

## Home Panel Integration

Two widget types appear on the home panel:

| Widget | Default size | Behavior |
|--------|--------------|----------|
| **MacrosWidget** | 1x1 | Opens the full MacrosPanel overlay |
| **FavoriteMacroWidget** | 1x1 | Executes a single configured macro directly |

### Macro Settings

`MacroButtonsOverlay` (Settings > Macro Buttons) provides:

- Quick button configuration (the four buttons on the Controls panel)
- The two macros in the paused print's More menu
- Standard macro slot overrides (override auto-detection per slot)

---

## Key Patterns

### Global Singleton Access

MacrosPanel uses the global panel pattern for static callback access:

```cpp
MacrosPanel& get_global_macros_panel() {
    return helix::lazy_global<MacrosPanel>("MacrosPanel");
}

// XML event callback "on_macro_row_clicked"
[](lv_event_t* e) {
    auto& self = get_global_macros_panel();
    if (auto i = helix::ui::event_user_int(e))
        self.handle_row_clicked(self.item_in_slot(static_cast<size_t>(*i)));
}
```

### Overlay Navigation

Opening the MacrosPanel from any widget or panel:

```cpp
get_global_macros_panel().show(parent_screen_);
```

### Async Safety

WebSocket callbacks capture copies of data, never references:

```cpp
std::string macro_copy = macro_name;
api->execute_gcode(gcode,
    [macro_copy]() { spdlog::info("Executed {}", macro_copy); },
    [macro_copy](const MoonrakerError& err) { ... });
```

### Parameter Panel

`MacroParamOverlay` has two shapes over one set of fields (`ui_xml/macro_param_fields.xml`).
A run prompt with one or two fields is a dialog (`ui_xml/macro_param_modal.xml`), lifted so that
its fields and buttons stay above the keyboard. More fields, save mode, and every prompt on the
micro and tiny tiers, where half a screen cannot hold the dialog, are the slide-in page
(`ui_xml/macro_param_overlay.xml`). `MacroParamOverlay::fits_dialog()` decides; both are titled
"Run <macro>".

The page covers the Macros panel. Run answers after the Macros panel was deactivated, so the callback holds an `object_lifetime_` token,
which survives navigation and expires with the panel:

```cpp
auto token = object_lifetime_.token();
param_panel_.show_for_macro(screen, name, params,
    [this, token, name](const MacroParamResult& result) {
        if (token.expired()) return;  // Macros panel destroyed while covered
        execute_with_params(name, result);
    });
```

Opening the defaults editor from edit mode is not leaving: `defaults_editor_covering_` makes
that one deactivation keep the unsaved edit.

---

## XML Components

### macro_panel.xml

Extends `overlay_panel` with:

- Title "Macros" (translatable)
- Status message bound to `macros_status` subject
- Scrollable `macro_list` container (a virtual list: XML builds a screenful of rows, C++ binds macros to them)
- Header Save action, shown in edit mode
- Empty state with icon + message (hidden by default, shown when no macros match)
- Disabled state bound to `nav_buttons_enabled` subject

### macro_card.xml

Extends `lv_button`. A pooled row: its API props name subjects (`name_subject`, `desc_subject`,
`visible_subject`, `desc_hidden_subject`, `chevron_hidden_subject`, `defaults_hidden_subject`,
`slot_hidden_subject`) plus `row_index`, so C++ rebinds a row by writing subjects, never widgets.

- Leading slot: `code_tags` icon, or a visibility checkbox while `macro_edit_mode` is 1
- Click callback: `on_macro_row_clicked` (toggles visibility in edit mode, otherwise runs the macro)
- Long-press: `on_macro_card_long_press` (enters edit mode)
- Defaults button: `on_macro_defaults_clicked`

---

## Testing

| Test File | Coverage |
|-----------|----------|
| `test_helix_macro_manager.cpp` | Helper macro install/update |
| `test_macro_params.cpp` | Parameter caching; Saved-defaults store: set/get/clear, per-printer isolation; Save-mode modal: prefill, toggle, Save hands back the record; Jinja2 parameter parsing |
| `test_macro_run_decision.cpp` | `decide_macro_run()`: saved values never complete a run |
| `test_standard_macros.cpp` | Slot resolution and auto-detection |
| `test_macro_buttons.cpp` | Settings UI |
| `test_led_devices.cpp` | LED integration |

---

## Related Docs

- `STANDARD_MACROS_SPEC.md` -- Full spec for the standard macro slots
- `MODAL_SYSTEM.md` -- Modal architecture used by confirmation dialogs
