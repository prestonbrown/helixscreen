# Web Setup phase 3: structured settings

Issues: #1604. Status: slices 1 and 2 built; Z offset by material open. Parent design:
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
| Validation before anything is stored? | A record is rebuilt from its seven known fields (unknown keys dropped); the material must be in the table; `check_material_edit` (the screen's bounds and order); the macro is one `preheat_macro_choices()` lists or the one the material has now; every record is checked before any is saved. Print Cost values: a number in `[min, max]`, rounded by the same function the keypad's confirm runs; a currency only as an option the XML lists. |
| Exact revert? | Materials: the whole override each changed material had (or none) is put back verbatim, by name. Print Cost: the numbers as they were, and the currency by its code. One deep. Materials are not per printer, so their revert is not dropped on a printer switch; it is dropped when the server stops or the browsers are forgotten. |

### Open

- Z Offset by Material from a browser: it writes the printer (save_variables, or a line in
  the user's config file) through an async queue, behind an install flow. Offer the
  per-material values (and the two switches) as phase 2 rows answered when the queue
  finishes, or keep it screen-only?
