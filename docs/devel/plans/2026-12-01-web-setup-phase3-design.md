# Web Setup phase 3: structured settings

Issues: #1604. Status: slices 1, 2, 2b, 3, 5a, 5b and 6 built. Parent design:
`docs/devel/plans/2026-11-30-web-setup-design.md` (intent, anti-goals, the phase 1 and 2
threat checks, the PIN gate). Everything here inherits those: the same `setup/api` mount,
pairing, cross-site rules, PIN gate, 32 KB header cap and UI-thread handoff.

## Rules every slice keeps

- **Same path as the touchscreen.** A browser change runs the function the screen's
  callback runs. Where the callback did its work against the widget (read a dropdown's
  text, say), that work becomes one named function both call.
- **Single source.** Labels, options and structure come from the device's XML and its
  managers. A dropdown a slice touches becomes declarative (a published options subject and
  `bind_options`), per #1140.
- **Reuse phase 2's engine where a row is a row.** A setting that is one choice, toggle or
  number is a phase 2 row (`include/web_setup_settings.h`): offered from the XML, checked,
  all-or-nothing, one-deep revert. A slice adds an endpoint of its own only for records and
  lists phase 2 cannot express.
- **ESP32**: new sources go on `app_srcs_excluded.txt`; subjects a slice adds to a source the
  K-Touch compiles are created lazily, only when a page that binds them is opened.

## Out of scope

- **The printer manager** (names, Moonraker addresses, API keys, adding and removing
  printers; Preston, 2026-12-01): its connection settings are the route the browser itself
  rides, so a change made from the browser can cut it off.

## Slice 1: macro buttons

### What the device has

Settings > Printing > Macro Buttons (`ui_xml/macro_buttons_overlay.xml`): four Quick Button
pickers (a standard macro slot, the light, or empty) and eleven standard macro pickers (a
printer macro, or the automatic entry that resolves through `StandardMacroInfo`'s tiers).
Settings > Printing also holds the Nozzle Offset Calibration picker (the same kind of
picker, for `StandardMacroSlot::NozzleOffsetCal`). The device stores no per-macro labels or
default parameters anywhere (`StandardMacros` keeps a name per slot; the favorite-macro home
widget keeps macro, icon, color and confirm per widget), so the browser offers none.

### Design

Every picker is a dropdown row, so slice 1 is phase 2 rows, not a new endpoint:

1. **Declarative pickers.** The lists move into subjects (`ui_settings_macro_buttons.cpp`):
   `macro_quick_options` (one list for the four quick pickers), `macro_quick_<n>_selected`,
   and per standard slot `macro_slot_<slot>_options` / `macro_slot_<slot>_selected`. The
   rows bind them (`bind_options`, `bind_selected`). `publish_macro_choices()` fills them
   from `StandardMacros` and the printer's macro list, setting only what changed; the
   overlays call it on activate (as they populated before) and the web refresh calls it
   before a read.
2. **One function per pick.** `apply_quick_button_pick(button, index)` and
   `apply_standard_macro_pick(slot, index)` are what the XML callbacks run and what the
   browser's row actions run. A standard pick maps the index through the list last
   published, never the dropdown's text.
3. **Phase 2 reads sub-pages.** The scan follows a hub page's `setting_action_row` into the
   page it opens when that page is listed in `sub_pages()` (only `macro_buttons_overlay`
   now), as a section after its parent page, with the action row's hide conditions. The
   coverage test covers sub-pages as it covers hub pages.
4. **Keys:** the settings path: `/standard_macros/quick_button_<n>`,
   `/standard_macros/<slot_name>`.

### Threat check

| Question | Slice 1 |
|---|---|
| Who may call it, and how is that authenticated? | The phase 2 routes, unchanged: `GET/POST setup/api/settings`, paired browser, PIN gate when a PIN is set. |
| Origin and DNS rebinding? | Unchanged: the phase 1 cross-site rules on the POST. |
| Size and depth limits? | Unchanged: 32 KB, 64 keys, integer values only. The lists are the device's own (at most what the options buffer holds; a list longer than it drops whole names from its end, and the index map drops the same ones). |
| Validation before anything is stored? | An index must be inside the list served to this browser; a list that changed since its GET answers 409 (phase 2's bound-list rule). Only names the printer reported can be stored: the index picks from that list, a string from the browser is never stored. |
| Exact revert? | By identity, not index: a standard slot restores the macro name it had (skipped when the printer no longer lists it), a quick button its stored value, or removes the key when it was never set so the default (and the light's fill) comes back. One deep, per printer, as phase 2. |

## Slice 2: per-material data

### What the device has

- **Material Temperatures** (`material_temps_overlay`): one record per material in the
  material table (shipped rows and types the user defined): nozzle min and max, bed, chamber,
  max flow, preheat macro and whether the macro does the heating. Stored sparse against the
  shipped row by `MaterialSettingsManager` (`user_filaments.json`).
- **Print Cost** (`print_cost_overlay`): a currency (a static code list in the XML), a price
  per kg for "any other material" and seven named materials, the printer's watts and the
  price per kWh, each edited with a keypad.
- **Z Offset by Material** (`material_z_offset_overlay`): not in this slice. Its Save writes
  the printer (`SAVE_VARIABLE`, or an edit of the file that defines `_START_PRINT_VARS`)
  through an async queue. Offering that to a browser is a product decision: see "Open".

### Design

1. **Material Temperatures is a record list, so it gets its own routes.** `GET/POST
   setup/api/materials`, `POST setup/api/materials/revert`
   (`include/web_setup_materials.h`). The screen's Save is split into the functions both
   call (`include/ui_settings_material_temps.h`): `material_edit_now`,
   `material_edit_defaults`, `check_material_edit`, `material_edit_refusal`,
   `save_material_edit`, `preheat_macro_choices`. The screen's macro picker binds
   `material_macro_options` / `material_macro_selected`.
2. **Print Cost is rows, so it is phase 2.** The scan follows `row_print_cost` as a sub-page.
   Phase 2 gains a `Number` kind (`setting_value_row`) whose bounds, decimals and setter are a
   `NumberAction` (the keypad's), and choice rows whose callback acts on the option's text
   (`set_option` / `get_option`), so the currency list stays the XML's. The keypad confirms
   and the currency pick call `apply_cost_price` / `apply_cost_watts` / `apply_cost_kwh` /
   `apply_cost_currency`, as the browser does.

Wire, materials:

- `GET` → `{"materials":[{"name","shipped","overridden","value":{nozzle_min,nozzle_max,bed,
  chamber,max_flow|null,macro,macro_heats},"default":{nozzle_min,nozzle_max,bed,chamber,
  max_flow|null}}], "macros":[...], "chamber":bool, "limits":{...}, "labels":{...},
  "can_revert":bool}`, in the screen's order. Temperatures in degrees C. Labels are the
  screen's strings through `lv_tr`.
- `POST {"materials":{"<name>": <record> | null}}`, at most 32. `null` resets a shipped
  material (Reset to Default); a type the user defined has no default, so it is refused.
  200 `{"materials":{<name>: value now}}`; 400 `{"error","material"}` and nothing saved.
- `POST revert` → 200 with the restored values, 404 `nothing_to_revert`.

### Threat check

| Question | Slice 2 |
|---|---|
| Who may call it, and how is that authenticated? | Every route through `setup_api`: paired browser, PIN gate (`answer_web_setup` asks the gate before every route but the unlock; the gate test walks every `SetupRoute`). The POSTs pass the cross-site rules; `GET setup/api/materials` is a read like the other two. |
| Origin and DNS rebinding? | Unchanged: the phase 1 rules. |
| Size and depth limits? | 32 KB body; at most 32 materials a POST; macro names at most 64 chars; integers bounded before conversion. Print Cost: the 64-key cap, numbers inside the keypad's bounds. |
| Validation before anything is stored? | A record is rebuilt from its seven known fields (unknown keys dropped); the material must be in the table; `check_material_edit` (the screen's bounds and order; refusals state degrees C, the wire's unit); max flow is bounded as a double before it narrows; the macro is one `preheat_macro_choices()` lists or the one the material has now; every record is checked before any is saved. Print Cost values: a number in `[min, max]`, rounded by the same function the keypad's confirm runs; a currency only as an option the XML lists. |
| Exact revert? | Materials: the whole override each changed material had (or none) is put back verbatim, by the table's own name (a POST names a material in any case or alias; it is canonicalized at the door, and one material twice is refused); a type deleted since is left deleted and listed in `skipped`. The override file is global, not per printer. Print Cost: the numbers as they were, and the currency by its code. One deep. Materials are not per printer, so their revert is not dropped on a printer switch; it is dropped when the server stops or the browsers are forgotten. |

## Slice 2b: Z offset by material

Preston, 2026-12-01: editable from the browser.

### What the device has

Settings > Printing > Z Offset by Material (`material_z_offset_overlay`, MATERIAL_Z_OFFSET.md):
one offset per material for DEFAULT and seven materials, a keypad of -5 to 5 mm in three
decimals, and two switches (Z offset by material; pressure advance by material, shown only
where the macro can apply it). A save is `MaterialZOffsetState::save_offset`: one at a time,
whichever surface asked, `SAVE_VARIABLE` for HelixScreen's macro or `SET_GCODE_VARIABLE`
plus an edit of the file that defines `_START_PRINT_VARS`. It moves nothing and restarts
nothing, so the screen allows it during a print. Before the printer can store offsets the
page shows setup steps instead of the rows: install the helper macros, or update them, each
behind a confirmation that restarts Klipper.

### Design

- **The keypad's confirm, shared.** `save_zoffset_mm`, `zoffset_stored_microns`,
  `zoffset_row_note` (`include/ui_settings_material_z_offset.h`) are what the screen's
  keypad and rows run and what the browser runs. The switches call the state's own
  `set_enabled` / `set_pa_enabled`, as their callbacks do.
- **The bound and stored values outside it (migration).** The bound was 5 mm either way
  before; it is 1 mm now, for the material offset only (the machine-wide Z offset keeps
  its own bounds; nothing else read the old constant). A value stored outside it is never
  rewritten or clamped: the start macro keeps applying it, the screen marks it
  "(out of range)" (`zoffset_value_text`) and the page shows it flagged (`out_of_range`),
  so the user enters it again; a new save must be inside the bound.
- **Answered when the queue finishes.** `POST setup/api/zoffset` checks every value, then
  queues the saves and answers 202 `{"pending":n}`; the page polls `GET` until `pending` is 0
  and shows each save's own message from `results`. A POST while a browser save is still
  pending is 409 `busy`.
- **The screen's words.** Row labels and the switches' labels come from the page's XML
  (`scan_page_rows`); the setup step shown in place of the rows is the page's own text
  (`xml_node_text` on `step_install` or `update_card`). The browser never runs the install or
  the update: both ask for a confirmation on the screen and restart Klipper. The page says to
  finish the setup on the printer's screen.

### Threat check

| Question | Slice 2b |
|---|---|
| Who may call it, and how is that authenticated? | `setup_api`: a paired browser, and with a lock PIN set, a live unlock (PinGate before every route); the POSTs pass the cross-site rules. This writes the printer's own state (save_variables, or its config file), so it is never reachable unpaired, in either mode. |
| Origin and DNS rebinding? | Unchanged: the phase 1 rules. |
| Size and depth limits? | 32 KB body; `offsets` at most the page's eight materials, each named exactly as the page lists it; booleans for the switches. |
| Validation before anything is stored? | Each value a JSON number within -1 to 1 mm (`kMaterialZOffsetMaxMm`, the screen keypad's bound too; Preston, 2026-12-01), read without throwing and checked as a double, then kept to its three decimals, before any save is queued; all or nothing. Never clamped, in the page or the server: a typo of -15 for -0.15 is refused, not turned into -1. Refused (409 `not_ready`) unless the printer can store offsets, as the screen shows no rows then, and until its table has been read since it connected. Pressure advance only where the screen shows its switch. Not refused during a print, because the screen's per-material save is not: it moves nothing and restarts nothing. |
| Exact revert? | One deep, for the printer it was made on (409 `printer_changed` after a switch; a printer switch also forgets saves in flight). Each offset is written back through the same save, only while the printer still holds what the browser wrote (else listed in `changed_on_device`: the screen saved since, or had a save queued first); a material that had no entry is listed in `skipped`, since the screen can set an entry but not remove one. An empty POST keeps the pending revert. A reconnect answers every save it drops (`reset_printer_scope`), so `pending` always reaches 0. The switches go back to what they were. |

## Slice 3: theme editor

### What the device has

Themes are JSON files: the shipped defaults (`assets/config/themes/defaults/`) and the user
themes directory (`config/themes/`), where a file with a default's name replaces it. The
editor (Settings > Appearance > Theme Colors > Edit) edits the 16 color roles of one palette
at a time and four properties (border radius, border width, border opacity, shadow) with
sliders, then Save writes the user file under the theme's filename and makes it active,
or Save As New writes a new file named from the name the user typed.

### Design

- **One format.** A theme travels as the theme file (`theme_to_json`, what
  `save_theme_to_file` writes and `parse_theme_json` reads), so GET returns each theme as
  its file, Export downloads it unchanged and Import reads any theme file.
- **The editor's save, shared.** `save_and_apply_theme`, `new_theme_filename` and
  `apply_as_active_theme` (`include/ui_theme_editor_overlay.h`) are what the editor's Save,
  Save As and the browser run.
- **The editor's bounds, from its XML.** `scan_page_rows` (phase 2's scanner, on one page)
  reads the four slider rows of `theme_editor_overlay.xml`: label, description, min, max. C++
  maps each row to its file key (`kPropertyRows`).
- **The page.** A card on the Settings tab: the theme picker, its name, "Save as a new
  theme", Export and Import, each role's dark and light color with a real color picker and
  its hex, and the property sliders. The tab's Apply saves, its Revert reverts.

Wire:

- `GET setup/api/themes` → `{"title","max_name","themes":[{"filename","shipped","user_file",
  "theme":<file>}],"active","dark_mode","tokens":[{"key","label"}],"properties":[{"key",
  "label","description","min","max"}],"editing","can_revert"}`.
- `POST setup/api/themes {"theme": <file>, "filename"?: <a listed theme>}`: with a filename,
  saved over that theme (the editor's Save); without, saved as a new theme named from
  `theme.name` (Save As New; Import). 200 `{"filename","theme","active"}`; 400 `{"error"}`;
  409 `{"reason":"editing"}` while the editor is open on the screen.
- `POST setup/api/themes/revert` → 200 `{"active"}`, 404, 409 as above.

### Threat check

| Question | Slice 3 |
|---|---|
| Who may call it, and how is that authenticated? | `setup_api`: paired browser, PIN gate, cross-site rules on the POSTs. |
| Origin and DNS rebinding? | Unchanged. |
| Size and depth limits? | 32 KB body (a theme file is about 1.3 KB); the page refuses an import over 16 KB before reading it. Name at most 48 characters, no control characters. Nothing nested is kept. |
| Validation before anything is stored? | The theme is rebuilt from the file format's fields only: name (1 to 48 characters, counted as code points; no control characters, DEL or direction marks and overrides); each palette given must have all 16 roles as `#RRGGBB`, and at least one palette; the four editor properties inside the editor sliders' XML bounds; `shadow_opa` 0 to 255 and `shadow_offset_y` -64 to 64 (no slider); `handle_style`/`handle_color` lower-case words of at most 16 characters (the renderer falls back on any it does not know). Then `parse_theme_json` and `ThemeData::is_valid`. **Readable text, browser only:** a save from the browser is applied with no one looking at the screen, so a palette whose `text` or `text_muted` is under 3:1 contrast (`helix::contrast_ratio`) against `screen_bg`, `overlay_bg`, `card_bg` or `elevated_bg`, in either mode, is refused naming the pair. Only pairs the edit changed are checked (`unreadable_text_pair`): against the theme the edit started from (`base`), or for an import, any theme the device has, so shipped themes whose own pairs sit under 3:1 (chatgpt, cupertino, midnight) save unchanged; an unreadable screen could only be recovered over SSH. The screen's editor shows its result live and keeps no such rule. A new theme's filename never takes a shipped theme's name (`new_theme_filename`, for the editor's Save As too), so an import never hides a shipped theme. A save over a theme names one `discover_themes` lists, so no path comes from the browser; a new theme's filename is the editor's sanitizer (`[a-z0-9_]`, 32 characters, unique). Refused while the editor is open, so neither overwrites the other. |
| Exact revert? | One deep: the user file's bytes before the save (or its absence, so a new theme is removed and a replaced default shows again) and the active theme's name, put back and applied. Theme files are written whole (`write_file_atomic`). A save over a file that exists but cannot be read is refused, since it could not be put back. A revert after the screen saved over the file or picked another theme is refused (409 `changed_on_screen`) and dropped; a revert whose write fails is kept for the next try. |

## Slice 5a: fans and sensors

Preston, 2026-12-01: editable any time, printing or not.

### What the device has

Settings > Devices > Fans lists every fan with its name, and a tap renames it
(`PrinterFanState::rename_fan`, per printer; an empty name returns the role or generated
name). Settings > Devices > Sensors lists every sensor manager's rows: a role dropdown
whose labels the page declares (`sensor_row`'s `role_options`), an Enabled or Invert switch,
and per section a switch above the rows (Enable Monitoring for switch sensors, "Warn if a
door is open" for inputs). Not in this slice: the chamber heater and sensor assignment
dropdowns (filled in C++; they become declarative in a follow-up) and Fans' chamber air
targets.

### Design

- **The pages' functions, shared.** `apply_fan_name`, `apply_sensor_role`,
  `apply_sensor_toggle`, `apply_filament_monitoring`, `apply_door_check` are what the rows'
  callbacks run and what the browser runs.
- **The pages' words.** Section titles and role labels from `sensors_overlay.xml`
  (`xml_nodes` on `sensor_row`), the two switches' labels by name (`xml_node_text`), the
  page titles from their views.
- **Routes:** `GET/POST setup/api/devices`, `POST setup/api/devices/revert`. A POST is
  `{"fans": {object: name}, "sensors": {"roles": {sensor: option}, "toggles": {sensor: bool},
  "monitoring": bool, "door_check": bool}}`.

### Threat check

| Question | Slice 5a |
|---|---|
| Who may call it, and how is that authenticated? | `setup_api`: paired browser, PIN gate, cross-site rules on the POSTs. Roles decide what a runout does, so they are never reachable unpaired. |
| Origin and DNS rebinding? | Unchanged. |
| Size and depth limits? | 32 KB body; at most 64 changes a POST; fan names 1 to 48 code points (`is_display_name`), or empty for the fan's own name. |
| Validation before anything is stored? | Every change is checked before any runs: a fan the printer reports, a sensor a Sensors section lists, a role option inside the row's offered roles, a switch the row has, booleans for switches. Allowed while printing, as on the screen. |
| Exact revert? | One deep, per printer (409 `printer_changed`). Fan names go back to the custom name each had (or none). A role change keeps every row of that manager, since an exclusive role taken from another sensor is that sensor's change too; the revert puts roles back holders-of-nothing first, so exclusive roles land where they were. Switches go back. A sensor or fan gone since is listed in `skipped`. The `role_user_set` flag a pick sets stays set: a revert is a user choice too. |

## Slice 5b: LED settings

Preston, 2026-12-01: all of it editable from the browser, macro devices' G-code included.

### What the device has

Settings > Devices > LED Settings: LED on at Start and Startup Brightness; Automatic LED
Control (on or off, the devices it applies to, and one action per printer state: off,
brightness, color, effect, WLED preset or a macro device, the types offered depending on
what the devices can do); and macro devices (a name and a type: On/Off with two macros,
Toggle with one, Presets with a list), whose macro fields the user types.

### Design

- **The page's functions, shared.** `apply_led_on_at_start`, `apply_startup_brightness`,
  `apply_led_auto_enabled`, `apply_led_auto_strips`, `apply_led_auto_mapping`,
  `apply_macro_devices`, and the editor's check `check_macro_device` (the name trimmed and
  required, On and Off different), plus what the page offers: `led_state_rows`,
  `led_action_types`, `led_action_label`, `led_auto_macro_choices`
  (`include/ui_settings_led.h`). The page refreshes when a change comes from elsewhere,
  unless a macro form is open.
- **The page's bounds.** Startup brightness from `row_startup_brightness`; a state's
  brightness and WLED preset from `led_auto_state_row.xml`'s sliders.
- **Routes:** `GET/POST setup/api/leds`, `POST setup/api/leds/revert`. A POST carries any of
  `startup`, `auto` (`enabled`, `strips`, `states`), `macro_devices` (the whole list, as the
  editor saves it).

### Threat check

| Question | Slice 5b |
|---|---|
| Who may call it, and how is that authenticated? | `setup_api`: paired browser, PIN gate, cross-site rules on the POSTs. A macro device stores G-code the printer runs when its light is switched, and a state's macro runs on a print state change, so this is never reachable unpaired. |
| Origin and DNS rebinding? | Unchanged. |
| Size and depth limits? | 32 KB body; at most 32 macro devices, 32 presets a device, 64 devices in "Applies to"; each macro field and name one line of at most 63 characters, the page's own field size (`is_display_name`: no control characters, so no second line of G-code). |
| G-code from a browser? | A browser may write any G-code line as a macro device's On, Off, Toggle or preset macro (Preston, 2026-12-01), but it takes effect only after someone taps OK on the printer's screen. A POST whose device list holds a G-code line the stored list does not is held whole: the printer shows a confirmation listing exactly those lines, and only OK stores the POST (checked again then). Decline or dismissal stores nothing. Until OK nothing of it runs: no light button, no Automatic LED Control state, no startup preference. The POST answers 202 `confirm_pending`; GET reports the outcome (`waiting`, `confirmed`, `declined`, `refused`). One held POST at a time (409 `confirm_pending`). A state change that only names a device already stored needs no confirmation. A state macro runs each time the printer enters that state, so a macro that heats from `idle` moves the printer to `heating` and runs that state's action: the confirmation is where the person at the printer sees those lines. |
| Editing on the printer? | While the screen's macro editor is open, a POST or revert that touches macro devices answers 409 `editing_on_device`: the editor saves by list index, and its unsaved draft is not a device. GET and every revert snapshot read the stored list, never the editor's draft. |
| One evaluation? | A POST or revert stores every part first and evaluates Automatic LED Control once, so a toggle macro for the current state runs once. |
| Validation before anything is stored? | All or nothing. A state's action must be a type the page offers now; color `#RRGGBB`; brightness and WLED preset inside the sliders' bounds; an effect the printer has; a state's macro one of the configured devices the page lists (not free text). "Applies to" names devices the page lists, each once. A macro device passes the editor's `check_macro_device`; its macro text is what the editor accepts (typed text is stored as typed). |
| Exact revert? | One deep, per printer (409 `printer_changed`): the startup values, enabled, the device list, each changed state's action and the whole macro device list as they were, through the same functions. A part the screen changed after the POST stays as the screen set it and is listed in `changed_on_device`. A device the list drops leaves Automatic LED Control's targets, as the screen's Delete does, and a revert puts the targets back too. |

## Slice 6: label printer and barcode scanner

### What the device has

- **Label Printer** (`label_printer_settings.xml`, opened from Spoolman): the connection type
  (Network, USB, and Bluetooth where the device has it), a network printer's address and
  port (typed, or filled by picking a discovered printer, which also sets raw or IPP), the
  USB or Bluetooth printer picked from what the device finds, the label size (the sizes the
  chosen printer takes; Brother PT tape is detected, so no choice), the preset (Standard,
  Compact, QR Only; a small square label is QR Only), and labels per sheet (IPP sheets
  only). Actions: network discovery, USB detection, Bluetooth scan, connect and forget, Test
  Print. Stored by `LabelPrinterSettingsManager` (`/label_printer/*`).
- **Barcode Scanner** (`barcode_scanner_settings.xml`, opened from Spoolman): the keyboard
  layout (US, German, French), and the scanner picked from USB devices or paired over
  Bluetooth. Actions: Refresh, Bluetooth scan, pair and forget.

### Design

- **Settings, not actions** (proposal A, 2026-12-01). The browser edits connection type,
  address and port, label size, preset, labels per sheet and the keyboard layout. The saved
  USB or Bluetooth printer and the saved scanner show read only: picking one needs the
  device's own discovery and, for Bluetooth, pairing with the device in hand, so it stays on
  the screen with Test Print.
- **The page's rules, shared.** One function decides the sizes a printer takes
  (`label_sizes_for`, `src/label_printer/label_printer_utils.cpp`), used by printing, the page
  and the browser; one decides whether the size is detected and whether a size forces QR
  Only; one checks an address (`label_printer_address_ok`: an IPv4 or IPv6 address, or a
  hostname of letters, digits, `.` and `-`, at most 253 characters; an IPv6 address as
  `inet_pton` parses it) and a port (1 to
  65535), and the screen refuses what it refuses. The page's callbacks run one `apply_*`
  each (`include/ui_settings_label_printer.h`) that the browser runs too.
- **Declarative dropdowns.** Type, label size, preset and labels per sheet bind published
  options, selection and disabled subjects (`bind_options`, `bind_selected`); the page and
  a browser change republish them. Discovery lists stay imperative: the browser does not
  touch them.
- **Imperative debt left for #1140:** the label printer page's three discovery dropdowns
  (`row_discovered_printers`, `row_usb_printers`, `row_bt_printers`) are still filled from
  C++. The browser does not share them.
- **A stored address that fails the check** is never rewritten: both sides show it marked
  invalid, and only a new save must pass. Bracketed IPv6 (`[fe80::1]`) is refused: the
  address field holds an address, and the brackets belong to a URL.
- **Routes:** `GET/POST setup/api/labels`, `POST setup/api/labels/revert`. A POST carries any
  of `type`, `address`, `port`, `size`, `preset`, `label_count`, `keymap`.

### Threat check

| Question | Slice 6 |
|---|---|
| Who may call it, and how is that authenticated? | `setup_api`: paired browser, PIN gate, cross-site rules on the POSTs. |
| Origin and DNS rebinding? | Unchanged. |
| Size and depth limits? | 32 KB body; a flat object of at most seven known keys; an address of at most 253 characters; every other value an index or integer. |
| Validation before anything is stored? | All or nothing. A type the device offers now (no Bluetooth where it has none); an address `label_printer_address_ok` passes, or empty; a port 1 to 65535; a size index inside the sizes the resulting printer takes, refused where it is detected; a preset of the three, only QR Only for a size that forces it; labels per sheet inside the sheet's count, only for an IPP printer; a keyboard layout of the page's three. Setting an address contacts nothing: the address is used when someone prints a label. A paired, unlocked browser can point label output at any host the screen could. Output starts without a Print press too: a spool new to Spoolman gets its label printed as soon as the printer counts as configured (`ui_ams_edit_overlay`'s new-spool path), so a browser that sets an address turns network label output on. Every print's toast names the host it goes to (`printing_label_message`). |
| Exact revert? | One deep, per printer (409 `printer_changed`): each touched value as it was, protocol and IPP resource path included (a new address clears the path), through the same functions. A value the screen changed after the POST stays and is listed in `changed_on_device`. |
