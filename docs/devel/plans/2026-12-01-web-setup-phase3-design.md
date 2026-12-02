# Web Setup phase 3: structured settings

Issues: #1604. Status: slice 1 in progress. Parent design:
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
