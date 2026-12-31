# Web Setup

HelixScreen's own setup page in a browser (#775, #1604): the home layout, settings, and files
and support, edited from a computer with the device as the only authority. It rides the
built-in screen server (`REMOTE_SCREEN.md`): turning on Screen Sharing turns it on, and it
runs nowhere the screen server does not. User-facing description:
`docs/user/guide/settings/connection.md` § "Screen Sharing".

The layout editor's interaction design comes from DIEHARDave's
[helixscreen-layout-editor](https://github.com/DIEHARDave/helixscreen-layout-editor) (GPL-3.0);
the page footer and the user guide credit him.

## Key files

| File | Role |
|---|---|
| `include/remote_screen_http_server.h` | `SetupRoute`, `SetupReply`, the route table and `setup_route_changes_state` |
| `src/application/remote_screen_service.cpp#answer_web_setup` | The dispatch: the PIN gate, then the route's endpoint, on the UI thread |
| `include/web_setup_layout.h` | `RequestHandoff`: hand the work to the UI thread, wait, answer 503 and abandon on timeout; and the home layout |
| `include/web_setup_pin.h` | `PinGate`: the screen-lock PIN in front of every route |
| `include/web_setup_settings.h` | The settings engine: the XML scan, `setting_actions()`, `excluded_rows()`, `sub_pages()` |
| `include/web_setup_materials.h`, `web_setup_zoffset.h`, `web_setup_themes.h`, `web_setup_devices.h`, `web_setup_leds.h`, `web_setup_labels.h` | One endpoint per record-shaped area |
| `include/web_setup_files.h`, `web_setup_plugins.h`, `web_setup_sounds.h`, `web_setup_icons.h`, `web_setup_history.h` | The Files tab |
| `assets/web/setup/` | The page: static HTML/JS/CSS, no build step, `tabs.js` the tab bar |

## Rules every area keeps

- **The browser runs the screen's functions.** A browser change runs exactly what the
  touchscreen row's callback runs, on the UI thread, never a stored value directly. Where a
  callback did more than call a setter, that body is one named function both call:
  `apply_dark_mode`, `apply_quick_button_pick`, `save_material_edit`, `save_zoffset_mm`,
  `save_and_apply_theme`, `apply_sensor_role`, `apply_macro_devices`,
  `apply_label_size`, `apply_scanner_keymap` and the like. A rule the screen checks (a bound,
  a refusal) is one function both sides call, so the two cannot drift.
- **One source.** Labels, options, bounds and structure come from the device's XML and its
  managers; the page holds no catalog, range or table of its own. A dropdown the browser
  shares is declarative: its list is a published subject the row binds (`bind_options`,
  `bind_selected`), filled by one publish function the page and the browser both run.
- **A setting that is one toggle, slider, choice or number is a settings row** (below); an
  area gets its own endpoint only for records and lists the row engine cannot express.
- **Checked whole, then stored.** Every POST is checked against what the screen offers before
  anything is stored; one bad value refuses the whole request with 400 naming it. Values from
  the browser are rebuilt from known fields; unknown keys are dropped or refused, never stored.
- **One-deep revert.** Each area keeps what its last POST replaced and puts it back through
  the same functions. Per printer where the setting is (409 `printer_changed` after a switch,
  and the revert is dropped). A value the screen changed after the POST is newer than the
  revert: it is left as it is and listed in `changed_on_device`; a row gone since is listed in
  `skipped`. The pending reverts are dropped when the server stops or the paired browsers are
  forgotten.
- **ESP32:** every Web Setup source is on
  `firmware/helixscreen-esp32/components/helixapp/app_srcs_excluded.txt`, and `assets/web/setup/`
  never enters the K-Touch asset manifest. Subjects an area adds to a source the K-Touch
  compiles are created on first use.

**Never offered:** touch calibration (it needs the glass), Wi-Fi and IPv4 (a bad change cuts
off the browser making it), security (PIN, lock, pairing, Screen Sharing itself), safety
limits, and the printer manager (names, Moonraker addresses, API keys: the browser rides that
connection). Neither are actions that need the device in hand: Bluetooth scan and pairing,
label printer discovery, Test Print, the Z offset helper install.

## Requests

Paths are relative to the screen server's mount (`/helixscreen/screen/` behind nginx, `/` on
the LAN port); the page uses relative URLs only. `GET setup/` serves the page and
`GET setup/<file>` its files (`.js`, `.css`, `.svg`, `..` refused); `setup/fonts/icons.ttf` is
the app's icon set as one subset face (`scripts/build_web_icon_font.py`, written by
`make regen-fonts`, checked by `scripts/validate_icon_fonts.sh`).

Every `setup/api/*` request, in this order:

1. **Size at the headers.** A body over 32 KB (`kMaxRequestBodyBytes`), a chunked body, or a
   POST without a length is refused before libhv stores it. Only the upload paths
   (`is_setup_upload_route`) take a larger ceiling, 1 MB.
2. **A paired browser** (`X-Helix-Pair` token), reads included, in both modes, whatever
   Screen Sharing's "pairing required" says. Behind nginx a DNS-rebound host name passes the
   Origin check, and a request reaching the localhost bind through nginx counts as
   authenticated; a pairing token held in the page's storage does not travel with a rebound
   origin. Pairing needs the 6-digit code read off the screen (REMOTE_SCREEN.md § "Security
   model").
3. **Cross-site rules on every route that changes state** (`setup_route_changes_state`):
   `Content-Type: application/json` and `X-Helix-Touch: 1` (a forced CORS preflight the server
   never answers), and an Origin matching Host. Control need not be on.
4. **The lock PIN** (below), on the UI thread, before the route runs.
5. **The UI-thread handoff.** The handler parses on the libhv thread, hands the work to the UI
   thread and waits. A timeout before the UI thread starts answers 503 and the work is
   abandoned, so a 503 means nothing changed; work already started is waited for.

The server holds at most 24 connections, and one that sends and receives nothing for 10 s is
closed. Known limit: there is no per-address cap, so one LAN host dripping bytes on 24 sockets
can hold every slot until it stops; a cap would need a libhv patch and could not tell clients
apart behind nginx anyway.

### The lock PIN

A paired browser's token does not expire, and pairing proves only that someone once read
the code. When the device has a screen-lock PIN (`LockManager::has_pin()`), every route but the
unlock also needs a live unlock (`PinGate::check`); without one it answers 401
`{"reason":"pin_required"}` and the page asks for the PIN. A test walks every `SetupRoute` to
hold that.

- `POST setup/api/unlock {"pin":"<digits>"}` is checked with `LockManager::attempt_pin` as
  `PinSource::Remote`. The unlock is keyed by the pair token and held in memory only.
- It lasts 15 minutes without a request (`kUnlockIdle`), 2 hours at most (`kUnlockMax`), and
  ends at once when the PIN changes or is removed (`LockManager::pin_epoch()`), when browsers
  are forgotten, and when the server stops.
- Guessing: from a source's fifth miss, each miss starts a wait (30 s, doubling, at most 15
  minutes) in which that source's PINs are not checked (429 with `retry_after`). The browser
  and the touchscreen count apart, so a browser guessing never holds up the owner at the
  screen; a right PIN clears both, and the counts survive a restart. A token's tenth wrong PIN
  since its last right one unpairs it (`PairingStore::revoke`). A body that is not a PIN
  (not a string, empty, over 16 characters, not digits) is 400 and uncounted.
- The PIN is never logged, put in a URL or answered back. It is stored as PBKDF2-HMAC-SHA512
  under a random salt and compared in constant time (`helix::secret_equal`).
- Known limits: where Moonraker serves the config directory, someone who can read
  `settings.json` can search the 10^6 PINs offline in seconds on a desktop GPU. With remote
  control on, a paired browser can tap the device's own Settings whenever the screen is not
  locked; the PIN gates Web Setup's API, not taps.

## Layout

| Route | Does |
|---|---|
| `GET setup/api/layout` | The screen size and grid (`grid_signature()`), the content box and navbar width, the widget catalog (built-in and Lua plugin widgets: id, name, icon codepoint, sizes and steps, whether this printer can show it), the pages in the `home_layout::build_payload` shape, `edit_session_open`, `apply_pending`, `can_revert` |
| `POST setup/api/layout` | A layout in the same shape (an exported file and the Moonraker-published layout use it too): `home_layout::parse_payload`, then `PanelWidgetConfig::import_layout`, save, rebuild home. 200 with the resulting pages and the widgets `moved`, `resized` and `dropped`; 409 `editing` while the touchscreen editor is open; 202 `pending` while a rebuild would close something open on home |
| `POST setup/api/layout/revert` | Puts back the stored home node the last apply replaced, 404 when there is none |

- Spans and positions on the wire are tracks (half cells, `kTracksPerCell`). A page removes a
  widget by sending it with `enabled: false`; an entry a page omits is appended from the
  registry. Screen-scoped widgets stay, since a web apply is this screen's own layout.
- What the browser may store: page id; widget id, enabled, col, row, colspan, rowspan. At most
  the page cap, 64 widgets a page, ids of 1 to 64 characters from `[A-Za-z0-9_:.-]`,
  coordinates in -1..64. Each widget keeps the device's own `config` by id; the browser's
  `config` and unknown keys are dropped.
- The wait (202): `src/ui/home/ui_panel_home.cpp#rebuild_would_close_ui` (a modal, a context
  menu or picker, or a home widget's own overlay is open). The held apply runs from the
  server's housekeeping tick once that clears, and is dropped if the touchscreen editor opened
  meanwhile or the server stops. Applying mid-print is allowed: only home is rebuilt.
- Revert keeps one slot per printer, persisted beside the layout
  (`/printers/<id>/home_layout_revert`, `web_setup::kRevertKey`): the whole home node
  (pages, parked grids, default block), restored byte for byte.

## Settings

The Settings tab offers every setting outside the excluded group, read from the device's own
XML at request time.

- **The structure is the XML's.** The endpoint reads the Settings hub
  (`ui_xml/settings_panel.xml`) and the pages it opens, in order, and from each
  `setting_toggle_row`, `setting_slider_row`, `setting_dropdown_row` and `setting_value_row`
  (or a component extending one, `$prop`s resolved) takes the label, description, kind,
  bounds, unit and options (`options_tag`/`options`, or the `bind_options` subject). The page
  title is the section, the hub's `setting_group` the group. Pages listed in `sub_pages()`
  (Macro Buttons, Print Cost) are followed from the hub page that opens them.
- **Rows hidden on this screen are hidden here.** Every `bind_flag_if*` hiding a row, its
  containers or the hub row that opens its page is evaluated with the XML engine's own
  `lv_xml_expr` against the live subjects; one that cannot be evaluated hides the row.
- **C++ holds only what XML cannot say:** `setting_actions()` (row → wire key and the
  callback's function; a `NumberAction` for a keypad's bounds, decimals and setter;
  `set_option`/`get_option` for a choice whose callback acts on the option's text) and
  `excluded_rows()` (a row or page, with its reason). A coverage test scans the real pages:
  every setting row is acted on or excluded, never both; every action and exclusion names a
  row or page that exists; no other control sits on those pages.
- **Wire.** `GET setup/api/settings` →
  `{"groups":[{"id","name","sections":[{"name","settings":[{"key","label","description","kind",
  "value","min","max","step","unit" | "options":[{"value","label"}]}]}]}],"can_revert"}`,
  labels translated. Keys are the setting's json path (`/display/sleep_sec`); a key without a
  leading `/` is relative to the active printer's node. `POST setup/api/settings
  {"values":{"<key>": value}}`, at most 64 keys: each key a row offered now, each value its
  kind's (bool, an integer or number in its bounds, an option index), else 400 naming it and
  nothing runs. A choice bound to a list (screensavers, sound themes, output devices) answers
  409 when the list changed since this server's last GET. The answer reads each value back.
- **Revert** puts back what the POST replaced: the value read through `get`, or for rows
  whose shown value does not say it (`SettingAction::save`) the thing itself (the saver
  type, theme name, output device, dim and sleep in raw seconds). Each entry is checked again
  as a POST is; one no longer offered is listed in `skipped`.

## Materials

`GET/POST setup/api/materials`, `POST setup/api/materials/revert`: Material Temperatures.

- `GET` → `{"materials":[{"name","shipped","overridden","value":{nozzle_min,nozzle_max,bed,
  chamber,max_flow|null,macro,macro_heats},"default":{...}}],"macros","chamber","limits",
  "labels","can_revert"}`, in the screen's order, temperatures in °C.
- `POST {"materials":{"<name>": <record> | null}}`, at most 32; `null` resets a shipped
  material. A record is rebuilt from its seven fields; the name is canonicalized at the door
  (one material twice is refused); `check_material_edit` holds the screen's bounds and order;
  the macro is one `preheat_macro_choices()` lists or the one the material has now.
- Revert puts back each changed material's whole override (or none). The override file is
  global, so this revert survives a printer switch.

## Z offset by material

`GET/POST setup/api/zoffset`, `POST setup/api/zoffset/revert` (MATERIAL_Z_OFFSET.md).

- A save is `MaterialZOffsetState::save_offset`, the keypad's own (`save_zoffset_mm`). It
  writes the printer's own state, moves nothing and restarts nothing, so it is allowed while
  printing, as on the screen.
- Each value is a JSON number within ±1 mm (`kMaterialZOffsetMaxMm`, the keypad's bound),
  kept to three decimals, never clamped: a typo of -15 is refused, not turned into -1. A
  stored value outside the bound is never rewritten; the screen and the page mark it out of
  range, and only a new save must pass.
- 409 `not_ready` until the printer can store offsets and its table has been read since it
  connected. The browser never runs the helper install or update: both restart Klipper and
  ask for a confirmation on the screen.
- `POST` queues the saves and answers 202 `{"pending":n}`; the page polls `GET` until it is 0
  and shows each save's message. A POST while one is pending is 409 `busy`. A reconnect
  answers every save it drops.
- Revert writes each offset back through the same save, only while the printer still holds
  what the browser wrote; a material that had no entry is `skipped`, since the screen can set
  an entry but not remove one.

## Themes

`GET/POST setup/api/themes`, `POST setup/api/themes/revert`: the theme editor.

- A theme travels as its file (`theme_to_json` / `parse_theme_json`): GET returns each theme
  as its file, Export downloads it, Import reads any theme file. `POST {"theme", "filename"?}`
  saves over a listed theme, or without a filename as a new one named by the editor's own
  sanitizer (`new_theme_filename`, never a shipped name).
- The theme is rebuilt from the file format's fields: a name of 1 to 48 code points with no
  control, direction or invisible characters (`is_display_name`, which also needs one visible
  character); all 16 roles as `#RRGGBB` in each palette; the four properties inside the
  editor sliders' XML bounds; then `ThemeData::is_valid`.
- **Readable text, browser only.** A browser save is applied with no one looking at the
  screen, so a palette whose `text` or `text_muted` falls under 3:1 contrast against a
  background, in either mode, is refused naming the pair. Only pairs the edit changed are
  checked, so shipped themes whose own pairs sit lower save unchanged.
- 409 `editing` while the editor is open on the screen. Files are written whole
  (`write_file_atomic`). Revert restores the user file's bytes (or its absence) and the active
  theme; after the screen saved over it or picked another theme it is 409
  `changed_on_screen`.

## Fans and sensors

`GET/POST setup/api/devices`, `POST setup/api/devices/revert`. Allowed any time, printing or
not, as on the screen.

- `POST {"fans":{object: name}, "sensors":{"roles":{sensor: option},"toggles":{sensor: bool},
  "monitoring": bool, "door_check": bool}}`, at most 64 changes, through `apply_fan_name`,
  `apply_sensor_role`, `apply_sensor_toggle`, `apply_filament_monitoring`, `apply_door_check`.
- A fan the printer reports, a sensor a Sensors section lists, a role inside the row's
  offered roles (`sensor_row`'s `role_options`), a switch the row has. Fan names follow
  `is_display_name`, or empty for the fan's own name.
- Revert puts roles back holders-of-nothing first, so exclusive roles land where they were.

## LED settings

`GET/POST setup/api/leds`, `POST setup/api/leds/revert`: startup, Automatic LED Control and
macro devices, through `apply_led_*` and `apply_macro_devices` (`include/ui_settings_led.h`).

- A state's action is a type the page offers now; color `#RRGGBB`; brightness and WLED preset
  inside `led_auto_state_row.xml`'s slider bounds; an effect the printer has; a state's macro
  one of the stored devices' G-code. "Applies to" names devices the page lists, each once. A
  macro device passes the editor's `check_macro_device`. At most 32 devices, 32 presets a
  device, 64 targets; each name and macro field one line of at most 63 characters.
- **G-code from a browser waits for the printer.** A browser may write any G-code line as a
  macro device's On, Off, Toggle or preset macro, but it takes effect only after someone taps
  Save on the printer's screen. A POST whose device list holds a G-code line the stored list
  does not is held whole: the printer shows a confirmation listing exactly those lines
  (`modal_confirm`, with `on_dismiss`), and only Save stores the POST, checked again then.
  Cancel or dismissal stores nothing, and until Save nothing of it runs: no light button, no
  state action, no startup preference. The POST answers 202 `confirm_pending` with the lines;
  GET reports `confirm` (`waiting`, `confirmed`, `declined`, `refused`); a POST or revert
  while one waits is 409 `confirm_pending`. "Stored" means the saved list, never a pending or
  declined POST. A state change that names only stored devices needs no confirmation.
- A state macro runs each time the printer enters that state, so a macro that heats from
  `idle` moves the printer to `heating` and runs that state's action too. The confirmation is
  where the person at the printer sees those lines.
- While the screen's macro editor is open, a POST or revert touching macro devices answers
  409 `editing_on_device`: the editor saves by list index. GET and every revert snapshot read
  `saved_macro_devices()`, never the editor's unsaved draft.
- A POST or revert stores every part, then evaluates Automatic LED Control once, so a toggle
  macro for the current state runs once.
- A device the list drops leaves Automatic LED Control's targets, as the screen's Delete
  does; a revert puts the targets back too.

## Label printer and barcode scanner

`GET/POST setup/api/labels`, `POST setup/api/labels/revert`: what Label Printer and Barcode
Scanner settings store (both opened from Spoolman). A POST carries any of `type`, `address`,
`port`, `size`, `preset`, `label_count`, `keymap`.

- Settings only. The saved USB or Bluetooth printer and the saved scanner show read only:
  picking one needs the device's own discovery and, for Bluetooth, pairing with the device in
  hand.
- One rule each, shared by printing, the page and the browser: `label_sizes_for` (the sizes a
  printer takes), `label_size_detected` (Brother PT tape), `label_size_forces_qr` (a label too
  small for text takes QR Only), `label_printer_address_ok` (an IPv4 address or a hostname of
  letters, digits, `.` and `-` of at most 253 characters, or an IPv6 address as `inet_pton`
  parses it; brackets and zones are a URL's, not an address) and `label_printer_port_ok`
  (`include/label_printer_utils.h`). The screen refuses what the browser refuses.
- A POST is checked against what the page would offer once its own type change lands: a type
  resets the protocol and size as the Type row does, the sizes are that printer's, labels per
  sheet only for an IPP printer, an address and port only for a network printer.
- A stored type the device no longer offers (Bluetooth without Bluetooth) is saved as network
  by the page and by a browser save (`normalize_label_printer_type`). A stored address the
  check refuses is never rewritten: both sides mark it invalid, and only a new save must pass.
- The page's lists, selections and flags are process-lifetime subjects
  (`publish_label_printer_choices`), published by every row's apply.
- **Accepted risk: label output redirect.** A paired, unlocked browser can point label output
  at any host the screen could, and output starts without a Print press: a spool new to
  Spoolman gets its label printed as soon as the printer counts as configured
  (`ui_ams_edit_overlay`'s new-spool path). Setting an address contacts nothing by itself.
  Every print's toast names the host it goes to (`printing_label_message`).
- The keymap revert restores the layout as the settings file held it
  (`stored_scanner_keymap`), even one the dropdown does not list.

## Files tab

### Downloads

A reply can carry a download instead of a JSON body (`SetupReply::download`): `200`,
`Transfer-Encoding: chunked`, `Connection: close`. The source's `next()` runs on
`HttpExecutor::fast()`; each piece is posted to the loop that took the request, and the next is
asked for only once the socket took the last, so one piece per download is in memory. A source
that fails closes the connection without the last chunk, so a broken transfer never looks
whole. At most two at once (`kMaxDownloads`); `stop()` closes them all. The page fetches with
the token header and saves the blob: a link cannot carry the header, and a token in a URL would
land in proxy logs.

### Log and debug bundle

| Route | Does |
|---|---|
| `GET log?lines=N` | The newest N lines (1..2000, default 500), redacted, `text/plain` |
| `GET log/download` | The log file (`logging::effective_log_file_path()`), redacted line by line, read up to its size when the download began; the in-memory ring where the device logs to the journal |
| `POST bundle` | Starts a debug bundle: 202 `working`; 409 while one is being made; a ready one under 5 minutes old is answered as ready; 429 with `retry_after` within a minute of the last start |
| `GET bundle` | `{"state":"idle"|"working"|"ready"|"failed","size","created","error"}`, plus `"send":{"state":"sending"|"sent"|"failed","share_code","text"}` once one was sent |
| `POST bundle/send` | Makes a bundle and uploads it: 202 `sending`; 409 while one is being sent, 429 with `retry_after` within 3 minutes of the last sent (20 s after a failed one), 403 where uploads are off, each with `text` |
| `GET bundle/download` | The last bundle, `application/gzip`; 404 when there is none |

- Log lines go through `DebugBundleCollector::sanitize_value`, the redaction a bundle's
  `log_tail` gets. The bundle is made by the code Settings > Help & About > Upload Debug Bundle uses
  (`prepare_options`, `build_compressed`), redacted the same way; pairing secrets never reach
  either.
- One bundle at a time, written only after `statvfs` shows its size plus 1 MB free, into
  `<config dir>/web_setup/` (never `/tmp`) under a temp name and renamed when complete. It is
  deleted when the server stops or browsers are forgotten. A download to the owner's browser
  is not a diagnostic upload, so `diag::uploads_enabled()` does not gate it.
- `bundle/send` is `DebugBundleCollector::upload_async`, gate, redaction and spacing
  (`BundleSendLimiter`) included. It goes to the bundle server only and stores nothing on the printer.
  Like every route it needs the UI thread; for a frozen screen there is the
  [console command](CRASH_REPORTER.md#asking-for-a-bundle-from-the-console).

### Plugins

| Route | Does |
|---|---|
| `GET plugins` | Each installed plugin: identity, status, `enabled`, `action` (what turning it on takes, `PluginHost::enable_plan`: `consent`, `direct`, `on`, `none`), the consent text and permissions, and for a loaded plugin its settings rows |
| `POST plugins/enable` | `{"id","permissions"}`: the names must be exactly the set the consent dialog would approve (`approving_permissions`), else 409 `consent_changed`; then `PluginHost::enable` |
| `POST plugins/disable` | `{"id"}` |
| `POST plugins/setting` | `{"id","key","value"}` through `PluginHost::set_setting`, the rule `helix.settings.set` applies; 409 `not_loaded` |
| `GET plugins/log?id=&lines=N` | The plugin's own output, redacted |

Enabling can grant `gcode` or `moonraker_write`, so the browser shows the device's own consent
text and sends back the exact set it approved; a plugin updated in between answers 409 and the
page asks again. A paired, unlocked browser is trusted with the same choice the touchscreen's
consent dialog offers. Installing a plugin is not offered: it is a code upload, and stays with
Mainsail's or Fluidd's file manager. Each change is one action whose inverse is one request, so
no snapshot is kept. A plugin's string settings may hold its API key and are served as the
touchscreen shows them.

### Sound themes

| Route | Does |
|---|---|
| `GET sounds` | `{"themes":[{"name","user","active"}],"max_bytes"}` |
| `POST upload/sound?name=` | The theme file as the raw body, at most 64 KB. 201; 400 `bad_name`/`invalid_theme`; 409 `exists`/`shipped_name`; 413; 507 no space |
| `GET sounds/file?name=` | A user theme's file |
| `POST sounds/delete` | `{"name"}`; 409 `in_use` for the active theme |

The upload is a libhv state handler. At the headers it runs the usual auth, then asks the app on
the UI thread (PIN gate first) for a `SetupUpload`, which checks the name (`[a-z0-9_-]{1,32}`),
the limit and free space (the length plus 1 MB) before accepting, and opens `<name>.json.part`
in `sounds/` beside the config, never `/tmp`. A refusal is answered at once and the body never
read. Chunks are appended as they arrive; a body past its declared length, a disconnect or a
write error removes the temp file. At the end the file is parsed as the app loads a theme and
must hold a sound; only then is it renamed into place. Nothing the device has is overwritten,
and the active theme cannot be deleted. One upload at a time.

### Custom icons

The user's icon folder (`helix::writable_path("icons")`, prestonbrown/helixscreen#939): the
pictures every icon picker offers under "Your icons" (`include/user_icons.h`,
`include/ui_user_icons.h`).

| Route | Does |
|---|---|
| `GET icons` | `{"icons":[{"name","file","status","style","used_by"}],"max_bytes","max_side","max_icons"}`; `style` is `mono` (takes the tile's color) or `color` (keeps its own), present once the icon is converted; `used_by` names each tile showing the icon, on any printer, as "Printer: Tile". One request converts at most four new files; the rest are `pending` until a later one |
| `POST upload/icon?name=` | The picture as the raw body, at most 512 KB. 201; 400 `bad_name`/`empty`/`not_image`/`too_many_pixels`/`undecodable`/`blank`; 409 `exists`/`limit`; 413; 507 `no_space`/`write_failed` |
| `GET icons/file?name=` | An icon's source file, typed by its magic bytes and named `<name>.<png\|jpg\|bmp>`, never by the folder's file name |
| `POST icons/delete` | `{"name"}`; 409 `in_use` with `used_by` while a tile shows it |
| `POST icons/revert` | Undoes the last upload (409 `in_use` once a tile took it; 409 `changed_on_device` unless the file is still the one placed, same name, inode, size and mtime) or delete (409 `exists` once the name is back); 404 `nothing_to_revert` |

The upload is the sound-theme state machine (`FileUpload::open_checked`), so it passes the
same gates: a paired browser, the cross-site rules, the lock PIN, the header-stage size cap,
free space for the length plus 1 MB, one upload at a time and the 60 s deadline. The name
comes from the query only and must be `[a-z0-9_-]{1,32}`, so it never forms a path; the
body lands in `<name>.part` (`O_EXCL | O_NOFOLLOW`). At the end the bytes are sniffed
(PNG, JPEG or BMP magic, never the extension, so no other stb loader sees them), their
declared size checked (512 x 512 at most) and the whole picture decoded and converted to
the cache; only then is it renamed to `<name>.<png|jpg|bmp>` with `rename_no_replace`. A
name the folder already has, under any extension, is refused, and 64 icons is the limit.
The decode runs under a memory ceiling sized from the declared dimensions
(`include/stb_alloc_budget.h`): stb_image inflates a PNG until its stream ends, so a
small file could otherwise ask for hundreds of megabytes. A conversion that fails in a
way the same bytes always would (not an image, too many pixels, undecodable, blank), or
never finishes, leaves `<name>.<key>.failed` beside the cache, so the file is not decoded
again until it changes, across restarts too; a full disk or a vanished file leaves none. Every file this area serves or keeps is
opened `O_NOFOLLOW | O_NONBLOCK` and must be a regular file, and the server writes no
`Content-Disposition` filename it cannot quote (`is_safe_attachment_name`).
A delete keeps the file's bytes (at most 512 KB) as its revert; both reverts are dropped
when the server stops or the paired browsers are forgotten. Every change asks the UI
thread to reread the folder, so a replaced icon redraws and a deleted one is withdrawn.
Files put in the folder by hand get the same checks when the folder is read.

### History

`GET setup/api/history`: each calibration step's last result from `CalibrationHistory` (the
active printer's, in catalog order, named by the catalog), and the last hardware validation as
Hardware Health shows it. Read only: the touchscreen's actions on these rows are not offered.

## Tests

| Tag | Covers |
|---|---|
| `[web_setup]` | Every Web Setup case below, and the route walk that holds the PIN gate in front of every route |
| `[web_settings]` | The XML scan, coverage of every settings row, conditions, kinds, revert |
| `[web_materials]`, `[web_zoffset]`, `[web_themes]`, `[web_devices]`, `[web_leds]`, `[web_labels]` | One area each: checks, refusals, revert, `changed_on_device` |
| `[web_setup][files]`, `[plugins]`, `[sounds]`, `[icons]`, `[history]` | The Files tab, downloads and the upload state machine |
| `[remote_screen][http]` | Routes, size caps, the state-changing set |
