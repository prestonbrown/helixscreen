# Web Setup: HelixScreen configuration from a browser

Issues: #775 (layout editing from a browser), #1604 (web config UI). Status: design, not started.

Credit: the layout editor's interaction design comes from DIEHARDave's
[helixscreen-layout-editor](https://github.com/DIEHARDave/helixscreen-layout-editor)
(GPL-3.0). The page footer, the user guide and the first commit body credit him.

## Intent

The touchscreen is a poor place for precise or text-heavy work: arranging home widgets on
a 480x272 grid, typing macro names, picking theme colors, entering Moonraker URLs. The
screen-sharing page already lets a browser tap the screen remotely, but it is the same
small UI at a few frames per second. Web Setup gives the browser its own editor for what
HelixScreen owns and Mainsail/Fluidd do not, with the device as the only authority.

## Goals

- Edit the home layout (every page, add/remove/move/resize widgets, main page) with a mouse,
  apply it to the running screen without a restart, revert it, and export/import it as a file.
- Edit HelixScreen's settings from the browser, all of them except the excluded group below.
- Each HelixScreen serves its own setup page, so a remote screen edits its own settings and grid.

## Non-goals

- Anything Mainsail/Fluidd cover: printer control, files, console, Klipper config,
  Spoolman, webcams, Moonraker's update manager.
- A multi-printer hub page. Each screen serves itself; the printer manager is a setting.
- Remote access beyond the LAN and the existing nginx route.

## Anti-goals (failure even if it works)

- **A second copy of any rule.** The page holds no widget catalog, grid table, size
  porter or settings ranges of its own. Everything it needs comes from the device.
- **A restart or a rewrite of `settings.json` from outside the app** to apply anything.
- **Resident cost when unused.** Nothing loads while the server is off; the page is a file.
- **Weaker security than screen sharing.** Same opt-in, same auth, same CSRF rules.

## Excluded settings

Never editable from the browser: touch calibration (must happen on the glass), Wi-Fi and
IPv4 (one bad change cuts off the browser making it), security (PIN, lock, pairing,
forget-browsers) and safety limits. The page may show security and safety read-only.

## Decisions (Preston, 2026-11-30)

1. **One switch.** Turning on Screen Sharing turns on Web Setup. No separate toggle.
2. **Apply mid-print is allowed.** A layout apply only rebuilds the home panel.
3. **Settings scope is everything outside the excluded group**, phased below.
4. **Compiled out of the ESP32 (K-Touch) firmware.** No source, no metadata, no page assets
   in that build. See "ESP32" below.
5. **Our design, Dave's best ideas.** Not adopted as-is: his apply path stops the service and
   rewrites `settings.json`, and his page carries hand-copied tables from our source.

## Architecture

### Host: the screen server

`ScreenHttpServer` (`include/remote_screen_http_server.h`, REMOTE_SCREEN.md) already has
what this needs: localhost bind behind nginx with Moonraker `auth_request`, LAN pairing
with an HttpOnly cookie, the preflight-forcing CSRF check (`check_touch_request`), and the
"hand to the UI thread, wait" model `apply_touch` uses. A Moonraker-plugin route was
measured and rejected for the screen server (REMOTE_SCREEN.md § "Why nginx") and is
rejected here for the same reason.

New routes live **inside the existing mount** (`/helixscreen/screen/setup/...` behind nginx,
`/setup/...` on the LAN port), so the installer's nginx route and its auth cover them with no
installer change.

### Threat check

Web Setup is network-facing: any LAN host, and any website open in a LAN browser, can reach it.
Every phase answers these five before it is built; phase 1's answers:

| Question | Phase 1 |
|---|---|
| Who may call it, and how is that authenticated? | Every `setup/api/*` route, GET included, needs a paired browser (`X-Helix-Pair` token) in **both** modes, LAN and nginx. Pairing needs the 6-digit code, and `POST pair` accepts a code only while the Pairing Code row is on the device's screen, so pairing needs someone at the printer. Code and token compare in constant time; 5 wrong codes per minute, then 429; 50 rotate the code. A settings read that would return a secret (printer API keys, phase 3) returns it masked; secrets are write-only. |
| Origin and DNS rebinding? | Rebinding defeats Origin-vs-Host and Moonraker's address-based `trusted_clients`, which is why nginx mode no longer counts as authenticated for setup: a rebound page has no pair token. State-changing routes also need `Content-Type: application/json` and `X-Helix-Touch: 1` (forced CORS preflight the server never answers) and an Origin matching Host. |
| Size and depth limits? | At the headers, before libhv stores a body: any request with `Content-Length` over 32 KB or a chunked body is refused, on every route and method; a POST must carry a length. In the route: the page cap, 64 widgets per page, ids 1 to 64 chars from `[A-Za-z0-9_:.-]`, positions and spans in -1..64. No browser JSON is kept as-is, so depth never reaches storage. |
| Validation before anything is stored? | Entries are rebuilt from the contract's fields only (page id; widget id, enabled, col, row, colspan, rowspan). Each widget keeps the device's own `config` by id; the browser's `config`, `retained` and unknown keys are dropped. The import runs the same validation and fitting as an on-screen edit. |
| Exact revert? | Before an apply the whole stored home node (parked grids and default block included) is snapshotted per printer; Revert writes it back verbatim, byte-identical. One level deep. |

Phase 4 uploads add their own answers (see that section): a streaming route with its own
limit, free-space check, and validation before the file is moved into place.

### Threading

Handlers parse JSON on the libhv thread, hand the work to the UI thread with
`helix::ui::queue_update`, and wait with a timeout (same pattern as `apply_touch`). The UI
thread does all reads of `PanelWidgetConfig` and the settings managers. A timeout before the
UI thread starts the work answers 503 and abandons it (`web_setup::RequestHandoff`), so a 503
means nothing changed; work already started is waited for.

### Page

Static HTML/JS/CSS, no build step and no framework, installed on disk with the app
(`assets/web/setup/`) and served from file. Strings English in phase 1; translation is a
follow-up. Icons come from the device's icon font served next to the page plus codepoints in
the schema, so tiles show the same glyphs the screen does.

Taken from Dave's editor: drag to move, corner-drag to resize, add-widget sidebar,
selected-widget panel, pages and main page, the navbar drawn in the preview, scale-to-window,
red tiles where the device would move or shrink a widget, Undo next to Apply, export/import.

Added: the real screen (`snapshot.jpg`) beside the editor, refreshed after each apply.

### ESP32

The K-Touch firmware already leaves the screen server out (`app_srcs_excluded.txt`; only the
settings manager compiles). Web Setup follows it:

- Every new source file goes in `firmware/helixscreen-esp32/components/helixapp/app_srcs_excluded.txt`.
- `assets/web/setup/` never enters the ESP32 asset manifest.
- The settings metadata phase 2 adds (labels, groups, enum option labels) costs flash if it
  sits on the `PersistedSetting` rows, which ESP32 compiles. Keep it in a separate table,
  keyed by json path, in a file on the excluded list. A test checks every row of every
  manager has a metadata entry or is in the excluded group, so the two tables cannot drift.

## API (phase 1: layout)

| Route | Does |
|---|---|
| `GET setup/` | The page |
| `GET setup/api/layout` | Schema and current layout, below |
| `POST setup/api/layout` | Apply a layout |
| `POST setup/api/layout/revert` | Restore the layout replaced by the last apply |

**`GET setup/api/layout`** returns: the screen size and grid (`grid_signature()`); the widget
catalog from `get_all_widget_defs()` plus runtime (Lua plugin) defs, each with id, name,
icon codepoint, allowed sizes, snap steps, requirements, and whether this printer can show
it; the current pages in the `home_layout::build_payload` shape; `edit_session_open`.

**`POST setup/api/layout`** takes the `home_layout` payload shape (schema `kSchema`), so an
exported file, the Moonraker-published layout and the API all use one format. It runs
`home_layout::parse_payload`, then `PanelWidgetConfig::import_layout` on the UI thread
(which already ports another grid's layout to this one), saves, rebuilds home, and answers
with the resulting pages plus the widgets that were moved, shrunk or dropped. It answers 409
while an on-screen edit session is open (`edit_session_open()`).

### Phase 1 wire contract

Paths are relative to the screen server's mount (`/` on the LAN port, `/helixscreen/screen/`
behind nginx); the page uses relative URLs only (`api/layout`, never `/setup/api/layout`).
Spans and positions on the wire are always **tracks** (half cells, `kTracksPerCell`), for
built-in and runtime widgets alike.

Auth on every `setup/api/*` route: `request_paired(req)` true, else 401. State-changing
routes also pass `check_touch_request`'s cross-site rules with header `X-Helix-Touch: 1`,
else 403; they do **not** need `control_allowed`. Pairing reuses `POST pair` and
`kPairHeaderName`; the page does what `assets/remote_screen/index.html` does.

`GET setup/` serves `assets/web/setup/index.html`; `GET setup/<file>` serves files from
`assets/web/setup/` (`.js`, `.css`, `.svg`; reject `..` and anything else). `GET setup/fonts/icons.ttf`
serves `assets/web/setup/icons.ttf`, the app's icon set (MDI and the custom block) as one subset
face that `make regen-fonts` writes with the LVGL faces.

`GET setup/api/layout` → 200:

```json
{
  "schema": 1,
  "app_version": "1.2.0-alpha.4",
  "screen": {"w": 800, "h": 480, "content": {"x": 102, "y": 8, "w": 690, "h": 464}, "nav_w": 94},
  "grid": {"cols": 12, "rows": 8},
  "edit_session_open": false,
  "printing": false,
  "categories": [{"id": "print_status", "name": "Print", "icon": "printer_3d"}],
  "widgets": [{
    "id": "temperature", "name": "Nozzle", "description": "...", "category": "temperature",
    "icon": "thermometer", "codepoint": "F",
    "colspan": 2, "rowspan": 2, "min_colspan": 2, "min_rowspan": 2,
    "max_colspan": 4, "max_rowspan": 4, "col_step": 1, "row_step": 2,
    "multi_instance": false, "default_enabled": true, "scope": "printer",
    "available": true, "unavailable_hint": ""
  }],
  "layout": {"main_page_index": 0, "pages": [ /* serialize_pages() pages, unchanged */ ]},
  "can_revert": false
}
```

`screen.content` is the home widget grid's content box in screen pixels; `nav_w` is the width
of a side navbar, 0 when the navbar is hidden or at the bottom.

`POST setup/api/layout` body `{"grid": {"cols": C, "rows": R}, "main_page_index": N, "pages": [...]}`
in the same page shape `GET` returned. 200 `{"applied": true, "layout": {...}, "moved": [ids],
"resized": [ids], "dropped": [ids]}`; 400 malformed or no placeable widget; 409
`{"reason": "editing"}` while the touchscreen editor is open; 202 `{"pending": true}` when it must
wait (see mid-print below), then the page polls `GET` until `layout` matches.

`POST setup/api/layout/revert` → 200 with the same shape as an apply, or 404 when there is nothing
to revert.

**Screen-scoped widgets stay.** `import_layout` strips screen-scoped widgets because a seed comes
from another screen. A web apply is this screen's own layout, so the apply path keeps them:
extend `import_layout` with a parameter, never a second import.

**Revert** keeps one slot: the whole stored home panel node the last web apply replaced
(pages, parked grids, default block), persisted next to the home layout so it survives a
restart, and restored verbatim.

**What the browser may store:** only the contract's fields (page id; widget id, enabled, col,
row, colspan, rowspan), capped (32 KB body, the page cap, 64 widgets a page, 64-character ids of
`[A-Za-z0-9_:.-]`, coordinates in -1..64). Per-widget config stays the device's, kept by id.

**Mid-print apply:** Klipper is untouched. The builder must check one case: a modal or
overlay opened from a home widget (temp keypad and the like) while home is rebuilt. If
`populate_widgets` can destroy the widget that owns it, the apply waits until it closes and
the API says so (202 with a status the page polls), rather than rebuilding under it.

## Settings (phases 2 and 3)

**Phase 2: every int/bool setting, generically.**

The touchscreen never writes a setting's stored value directly: it calls the owning manager's
public setter, and many setters do more than store (`DisplaySettingsManager::set_brightness`
drives the backlight, `InputSettingsManager::set_scroll_throw` re-applies to the pointers).
So a browser change runs **exactly what the touchscreen row's XML callback runs**, on the
UI thread, never `PersistedSettings::set`. Where a callback does only the manager setter, the
row's action calls that setter; where it does more (re-applies the theme, beeps, cancels a
countdown), that body is one named function the callback and the web row both call
(`apply_dark_mode`, `apply_sounds_enabled`, `commit_volume`, ...), so the two paths cannot
drift. A row whose in-app flow needs an on-screen confirmation or a restart prompt is excluded
with that reason (phase 3 can add a browser-side confirm).

**The structure comes from the device's own XML.** At request time the endpoint reads the
Settings hub (`ui_xml/settings_panel.xml`) and the pages it opens, in the hub's order, and takes
from each `setting_toggle_row` / `setting_slider_row` / `setting_dropdown_row` (or a component
whose view extends one, `$prop`s resolved): label, description, the bound subject, the kind,
slider min/max and unit (from `value_format`), dropdown options (`options_tag`/`options`, or the
`bind_options` subject); the page title is the section and the hub's `setting_group` the group.
Rows the page hides on this screen are hidden from the browser too: every `bind_flag_if*` with
`flag="hidden"` on the row, a container or component around it, or the hub row that opens its
page (with `invert` `"true"` or `"1"`, `$prop`s resolved), and a static `hidden="true"` with no
binding, is evaluated with the XML engine's own `lv_xml_expr` against the live subjects; one
that cannot be evaluated hides the row (a test compiles every condition of an offered row
against the subjects the app registers). Labels are translated at answer time with `lv_tr`.

C++ holds only what XML cannot say (`include/web_setup_settings.h`): `setting_actions()`, row
name → {wire key, the callback's function, and for a row bound to no subject how to read its
value}, and `excluded_rows()`, a row or a whole page with its reason. Coverage is enforced: a
test scans the real pages and requires every setting row to be acted on or excluded (never
both), every action and exclusion to name a row or page that exists, every hub row to map to a
known page, and no other control (a `setting_state_row`, a bare switch, slider, dropdown,
checkbox, roller or text area) on those pages. The boundary: the scan reads the hub's pages,
the components on them and the pages `sub_pages()` lists (Macro Buttons, phase 3), not any
other page a `setting_action_row` on them opens (Printing's machine limits, retraction and the
like); a setting on such a page is not offered and not checked. A page that must never be offered is excluded by name ahead of any path to it
(`settings_screen_sharing_overlay`).

**Excluded from the browser** (the list the coverage test reads): everything in
`SafetySettingsManager` and the security settings (PIN, lock), Screen Sharing itself
(`RemoteScreenSettingsManager`: turning it off would cut off the browser making the change),
Wi-Fi (`/wifi_enabled`, country), touch calibration, and anything that needs a restart to
apply until the page can say so (the builder lists those with the reason).

Wire contract:

- `GET setup/api/settings` → `{"groups":[{"id","name","sections":[{"name","settings":[{"key",
  "label","description","kind","value", "min","max","step","unit" | "options":[{"value","label"}]}]}]}],
  "can_revert": bool}`. Names and labels already translated. A choice's values are its option
  indexes (what the device's dropdown hands its callback). Rows hidden on this screen are left out.
- `POST setup/api/settings` body `{"values": {"<key>": <int|bool>, ...}}`, at most 64 keys.
  Every key must be a row offered now; every value must match its kind (bool for toggle,
  integer in [min, max] for range, an option index for choice), else 400 naming the
  key, and **nothing** is applied. Valid: on the UI thread, each value through its row's
  setter, in the order sent. Answer `{"values": {<key>: <value read back through get>}}`.
  A choice row whose options are a bound list (screensavers, sound themes, output devices)
  answers 409 when the list changed since this server's last GET: the index would name
  another entry. An empty `values` changes nothing and keeps the pending revert.
- `POST setup/api/settings/revert`: puts back what the last POST replaced, one deep, 404 when
  there is nothing to revert, 409 `printer_changed` when another printer is active now (the
  revert is dropped). What it puts back is saved before the POST: for most rows the value read
  through `get`; for rows whose shown value does not say it (`SettingAction::save`), the thing
  itself: the saver type, theme name or output device PCM (skipped when its list no longer has
  it), dim and sleep in raw seconds, and the dim and sleep a screensaver change can seed. Each
  entry is checked again as a POST is: a row no longer offered, or a value outside it, is left
  alone and listed in `skipped`. The pending revert is also dropped when the server stops, the
  printer changes, or Forget Paired Browsers runs.
- Same handoff, timeout and abandon rules as the layout routes; settings changes are not held
  for open dialogs (they do not rebuild home).

Threat check, phase 2: same pairing and cross-site rules as phase 1; the 32 KB header cap
plus the 64-key cap; only allowlisted keys, typed and range-checked before anything runs, all
or nothing; values reach storage only through the managers' own setters, which clamp again;
exact one-deep revert of the keys changed, scoped to the printer it was made on; no secrets
among int/bool settings.

The page gets a **Settings** tab beside **Layout**: the three groups, each section a card,
toggles, sliders with the unit, dropdowns. Changes batch locally and go out on **Apply**,
with **Revert** beside it, the same pattern as the layout editor.

**The lock PIN.** A paired browser keeps its token for a year, and pairing proves only that
someone once read the code off the screen. When the device has a screen-lock PIN
(`LockManager::has_pin()`), every `setup/api` route, reads included, also needs the PIN:
`src/application/web_setup_pin.cpp#PinGate` answers 401 `{"reason":"pin_required"}` unless the
request's pair token holds a live unlock. `POST setup/api/unlock` `{"pin":"<digits>"}` grants
one, checked with `LockManager::attempt_pin` on the UI thread through the same handoff as every
other route. The page shows a PIN prompt on `pin_required` (both tabs) and retries. No PIN
set: nothing changes.

Threat check, the lock PIN:
- Who may call: only a paired browser (the token check in `setup_api` runs first) passing the
  POST cross-site rules, so a DNS-rebound or cross-site page reaches neither the unlock nor
  the routes behind it. The unlock is keyed by that pair token and held in memory only.
- How long: 15 minutes with no request (`kUnlockIdle`), 2 hours at most (`kUnlockMax`): one
  editing session, not the year a token lives. Ended at once by a changed or removed PIN
  (`LockManager::pin_epoch()` moves on every `set_pin` and `remove_pin`, and the unlock holds
  only while it is the one it was granted under), Forget Paired Browsers, and the server
  stopping.
- Guessing: every PIN goes to `LockManager::attempt_pin` as `PinSource::Remote`, the count
  of wrong PINs the device keeps for browser input (Web Setup, and a remote tap on the lock
  screen or in Settings); the touchscreen has a count of its own. From a source's fifth miss
  on, each miss starts a wait (30 s, doubling, capped at 15 minutes) in which no PIN from
  that source is checked: the unlock answers 429 with `retry_after` and the PIN unchecked. A
  right PIN from either source clears both counts, and the counts are saved, so a restart
  re-arms their waits rather than clearing them. A browser guessing never holds up the owner
  at the touchscreen. A token's 10th wrong PIN since its last right one
  unpairs it (`PairingStore::revoke`, saved as Forget saves): further guesses need the code
  read off the screen again. What the gate counts for a token goes when it is no longer
  paired, and a refused try is not counted. A body that is not a PIN (not a string, empty,
  over `kMaxPinChars` = 16, not digits) is 400 and uncounted; the 32 KB body cap applies as on
  every route.
- Leaks: the PIN is never logged, put in a URL (a POST body only) or answered back; the logs
  say only that a paired browser gave a wrong or right PIN. The stored PIN is
  PBKDF2-HMAC-SHA512 under a random salt, compared with `helix::secret_equal`
  (`include/core/secret_compare.h`), no early exit.
- Every route is gated: `RemoteScreenService::answer_web_setup` asks the gate before either
  endpoint for every route but the unlock, and a test walks every `SetupRoute` to hold that.
- Known limits, out of scope:
  - The stored PIN lives in `settings.json`. Salt and stretching make an offline search of
    the 10^6 PINs cost hours of a device's CPU rather than a moment, but a desktop GPU still
    finishes it in seconds; where Moonraker serves the config directory, a 4-6 digit PIN
    cannot be kept from someone who can read the file.
  - With remote control on, a paired browser drives the device's own touchscreen, Settings
    included, whenever the screen is not locked; the PIN gates Web Setup's API, not taps.

**Phase 3: structured settings**, one endpoint each, each reusing its manager's own
load/validate/save: macro buttons, theme editor (themes as shareable files), material temps
and Z offset by material, print cost, printer manager (API keys write-only), hardware role
mapping (fans, LEDs, sensors, toolhead), label printer templates, barcode scanner.

**Phase 4: files and support:** HelixScreen's log and debug bundle download, Lua plugin
management, uploaded sounds and images, read-only calibration and hardware-health history.

Uploads never use the in-memory body. The header-stage size cap stays the default on every
route; an upload is its own route that opts out of it and streams the body to a file chunk by
chunk as it arrives, with a per-route limit sized to what it accepts. It checks free space
before accepting, writes to real storage beside the config dir (never `/tmp`, which is
RAM-backed on the K1 and AD5M), and moves the file into place only once it is complete and
validated.

## Left to the builder

- Exact JSON field names for the catalog and the apply result: as in the contract above.
  `codepoint` is the glyph itself (UTF-8), `""` when the icon has no mapping. GET also
  reports `apply_pending` (a 202 apply or revert still waiting); the page polls until it
  is false. A page removes a widget by sending it back with `enabled: false`: an entry a
  page omits is appended from the registry, enabled when the widget is default-enabled.
- Revert slot: `/printers/<id>/home_layout_revert` (`web_setup::kRevertKey`, beside
  `panel_widgets`), `{"node": <panel_widgets/home before the apply>}`. A revert empties it.
- Icon font: a subset (`assets/web/setup/icons.ttf`, about 34 KB) holding exactly the
  codepoints `scripts/mdi_icon_codepoints.py` lists, built by `scripts/build_web_icon_font.py`
  from `make regen-fonts` with a pinned fontTools in `build/tools/fonttools-venv`, and
  committed. `scripts/validate_icon_fonts.sh` fails when it lacks a codepoint, as it does for
  the `.c` faces. Release archives strip `assets/fonts/*.ttf`, never `assets/web/`.
- The wait (202): `src/ui/home/ui_panel_home.cpp#rebuild_would_close_ui`: a
  modal, a context menu or picker, or a home widget's own overlay is open. Home widgets
  close what they opened in `detach()`, which a rebuild calls on every widget, so a
  rebuild never frees a dialog under the user but does shut it. The held change runs from
  the screen server's housekeeping tick once that clears, and is dropped if the
  touchscreen editor opened meanwhile or the server stops.
- Page layout and styling, within the existing screen page's look.
- Phase 2 wire keys: the setting's json path where it has one (`/display/sleep_sec`,
  `/dark_mode`, `/log_level`); two rows that edit one setting share its key and only one is
  shown at a time (dim / screensaver-after, the two automatic-update rows). The chamber light
  override has no settings path and uses `capabilities/chamber_light`. A key without a leading
  `/` (`appearance/toolhead_style`, `enclosure_style`, `filament/auto_cooldown`) is a
  per-printer setting: its path is relative to the active printer's node, as the manager
  stores it.

## Open

- Page translation: which phase, and whether the page reads the device's own strings.
