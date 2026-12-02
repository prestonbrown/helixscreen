# Web Setup phase 4: files and support

Parent design: `docs/devel/plans/2026-11-30-web-setup-design.md` ("Phase 4", the threat check,
the lock PIN). This doc holds the per-slice threat answers, written before each slice's code.
Status: slices 1 to 4 built on feature/web-setup-files; no plugin install from a browser (decision in Slice 2).

## Streaming answers (shared by every download)

A Web Setup reply can carry a download instead of a JSON body (`SetupReply::download`). The
screen server then answers `200` with `Transfer-Encoding: chunked` and `Connection: close`,
and pulls the body from the source one piece at a time:

- The source's `next()` runs on `HttpExecutor::fast()`, never on the UI thread or the server's
  one libhv loop, so reading and redacting a file never stalls snapshots, touch or the API.
- Each piece is posted to the loop that took the request (the same loop rule stream.mjpg
  follows: every writer call on that loop). The next piece is asked for only once the socket
  has taken the last one (`onwrite` + `isWriteComplete`), so at most one piece per download is
  in memory: a slow or stalled browser holds one piece, not the file.
- A client that disconnects ends the download at the next piece. A source that fails mid-way
  closes the connection without the terminating chunk, so the browser sees a broken transfer,
  never a short file that looks whole.
- At most `kMaxDownloads` (2) at once; a third answers 503. `stop()` posts nothing after it has
  begun and closes every open download on its loop.

## Slice 1: the log and the debug bundle

Routes (all under `setup/api/`, through `ScreenHttpServer::setup_api` and
`RemoteScreenService::answer_web_setup`):

| Route | Does |
|---|---|
| `GET log?lines=N` | The newest N lines (default 500, at most 2000) of HelixScreen's log, redacted, `text/plain` |
| `GET log/download` | The whole log file the app writes (`logging::effective_log_file_path()`), redacted line by line, as an attachment. A device logging to the journal or syslog has no file: it gets the in-memory ring (the same text a bundle's `log_tail` carries) |
| `POST bundle` | Starts a debug bundle: 202 `{"state":"working"}`; 409 while one is being made |
| `GET bundle` | `{"state":"idle"|"working"|"ready"|"failed","size":bytes,"created":unix,"error":""}` |
| `GET bundle/download` | The last bundle made, `application/gzip`, as an attachment; 404 when there is none |

Threat check:

| Question | Slice 1 |
|---|---|
| Who may call it, and how is that authenticated? | A paired browser (`X-Helix-Pair`), in both modes, as every `setup/api` route; with a lock PIN set, a live unlock (`PinGate::check`, the same call every other route makes, on the UI thread before the route runs). `POST bundle` also passes touch's cross-site rules (JSON content type, `X-Helix-Touch: 1`, Origin matching Host). The page fetches downloads with the token header and saves the blob: a plain link cannot carry the header, and a token in a URL would land in proxy logs. |
| Origin and DNS rebinding? | As every route: a rebound page holds no pair token, so it gets 401 before anything is read. The GET downloads change nothing; the one state change (`POST bundle`) takes the forced-preflight rules. |
| Size and depth limits? | No request bodies beyond the existing header-stage 32 KB cap (the routes read none). `lines` is clamped to 1..2000. A download holds one piece (64 KB of file) in memory at a time; the log file is read only up to its size when the download began, so a log that keeps growing cannot make a download endless. Two downloads at once at most. One bundle at a time; a bundle is written only after `statvfs` shows its size plus 1 MB free. |
| Validation before anything is stored? | Nothing from the browser is stored. The one file this slice writes is the bundle, built by the device from its own state (below), into `<config dir>/web_setup/` (real storage beside `settings.json`, never `/tmp`), written to a temp name and renamed into place once complete. |
| Exact revert? | Does not apply: nothing the user owns changes. The bundle file is the app's own scratch; it is deleted when the server stops and when paired browsers are forgotten, and replaced by the next bundle. |
| Secrets in what is served? | The log lines go through `DebugBundleCollector::sanitize_value` one line at a time, the same redaction a bundle's `log_tail` gets (`sanitize_text_block`): tokens, API keys, passwords, bearer strings, MACs, emails and webhook URLs. SSIDs are kept out of the log at the call site (`include/core/log_redact.h`), as for bundles. The bundle is `DebugBundleCollector::collect` itself, so it carries exactly what an uploaded bundle carries, redacted the same way. The pairing code and tokens never reach either (`pairing secrets never reach a debug bundle`). |

**Same path as the touchscreen.** The bundle is made by the code Settings > Help's upload
uses: `DebugBundleCollector::prepare_options` (the main-thread snapshot of printer state and UI
perf) and `DebugBundleCollector::build_compressed` (collect + gzip on `HttpExecutor::slow()`),
both extracted from `upload_async`, which now calls them too. The browser's bundle includes the
Klipper and Moonraker logs, as the touchscreen's "include logs" switch does when on.

**Diagnostic-upload gate.** `diag::uploads_enabled()` guards shipping data to our ingest
service. A bundle downloaded to the owner's browser never reaches it, so the local download is
not gated; the upload stays gated where it was.

## Slice 2: Lua plugins

Routes (all under `setup/api/`, UI thread through the handoff, `PluginHost` main thread only):

| Route | Does |
|---|---|
| `GET plugins` | `{"available", "plugins":[{"id","name","version","author","description","status","reason","enabled","action","consent":{"message","permissions"},"permissions","settings"}]}`. `action` is what turning it on takes (`PluginHost::enable_plan`, the decision Settings > Plugins acts on): `consent`, `direct` (re-enable after a fault), `on` (loaded), `none` (invalid or incompatible). `settings` only for a loaded plugin: its `bool`/`int`/`float`/`enum`/`string` rows with the value `helix.settings.get` would read |
| `POST plugins/enable` | `{"id","permissions":[names]}`. For `consent` the names must be exactly the set the consent dialog would approve (`approving_permissions`, the growth on an update), else 409 `consent_changed` and nothing changes; then `PluginHost::enable`, as the dialog's Enable does |
| `POST plugins/disable` | `{"id"}`: `PluginHost::disable` |
| `POST plugins/setting` | `{"id","key","value"}`: one value through `PluginHost::set_setting`, the rule `helix.settings.set` and the generated settings screen write through (declared key, type, min/max, enum membership, string size); 400 naming the key when it refuses, 409 `not_loaded` |
| `GET plugins/log?id=<id>&lines=N` | The plugin's own output: the newest N lines (1..2000) of the in-memory log tagged `[plugin <id>]`, redacted like the log route |

Threat check:

| Question | Slice 2 |
|---|---|
| Who may call it, and how is that authenticated? | As every `setup/api` route: a paired browser, the PIN gate when a PIN is set, and the touch cross-site rules on the three POSTs. Enabling a plugin can grant `gcode` (full printer control) or `moonraker_write`: the browser must show the device's own consent text (`consent_message`) and send back the exact permission set it approved; a plugin updated in between (a different set) answers 409 and the page asks again. |
| Origin and DNS rebinding? | Same as every route: no token, no answer; POSTs need the forced preflight. |
| Size and depth limits? | The 32 KB body cap; `id` must pass `is_valid_plugin_id`; one setting per request; the value is checked by the plugin's own declaration (strings at most 1024 bytes as `helix.settings.set` enforces). Log lines clamp to 1..2000 and are read off the UI thread by the download worker. |
| Validation before anything is stored? | Nothing from the browser reaches storage but a setting value, and only through `set_plugin_setting`, which refuses an undeclared key, an `action`/`info` row, or a value its declaration rejects, with nothing stored. Enable/disable store only the enable entry `PluginHost` writes itself. |
| Exact revert? | Each change is one action whose inverse is one request: disable undoes enable (the granted permissions stay recorded exactly as the touchscreen leaves them), enable undoes disable, and a setting change answers with the value it replaced so the page can send it back. No batch, so no one-deep snapshot is needed. |
| Secrets in what is served? | Settings of type `string` may hold a plugin's API key; they are served as stored, as the touchscreen's settings screen shows them, to a paired and PIN-unlocked browser only. Plugin output is redacted per line like the app log. |

**Decision (Preston, 2026-12-01): enabling a plugin from the browser stays as built.**
The browser shows the device's own consent text (`consent_message`) and must send back exactly
the permission set that consent approves (`approving_permissions`); a plugin that changed in
between answers 409 and the page asks again. A paired, PIN-unlocked browser is trusted with the
same choice the touchscreen's consent dialog offers.

**Decision (Preston, 2026-12-01): no plugin install from the browser.** Web Setup manages
the plugins already installed; installing one stays with Mainsail's or Fluidd's file manager,
which copies its folder into the printer's Moonraker config. Why: an install is a code upload,
and Web Setup would then need a path that takes Lua and XML from a browser and secures it; the
app validates a plugin only when it syncs and loads it (`plugin_source.h` limits, manifest and
XML checks), and there is no install step a browser upload could call.

## Slice 3: uploads (sound themes)

What the app can take from a user today: sound themes, JSON files in the writable
`sounds/` directory beside the config (`helix::writable_path("sounds")`, SOUND_SYSTEM.md "User
drop-in themes"), picked up by `SoundManager::get_available_themes`. Neither the screensavers
nor the splash take a user's image, so there is no image upload. (Printer pictures under
`custom_images/` are a Printer Manager feature outside this brief.)

Routes:

| Route | Does |
|---|---|
| `GET sounds` | `{"themes":[{"name","user","active"}],"max_bytes"}` |
| `POST upload/sound?name=<name>` | The theme file as the raw body (`Content-Length` required, at most `kMaxSoundThemeBytes` = 64 KB). 201 `{"name"}`; 400 `bad_name`/`invalid_theme`; 409 `exists` or `shipped_name`; 413 too large; 507 no space |
| `GET sounds/file?name=<name>` | A user theme's file, as an attachment |
| `POST sounds/delete` | `{"name"}`: removes a user theme; 409 `in_use` for the active one, 404 for a shipped or unknown one |

**The upload route.** The header-stage cap stays on every route. `request_body_allowed` takes
the route's own ceiling, and only the upload paths (`is_setup_upload_path`) get
`kMaxUploadBytes` (1 MB) there; a chunked body or one without a length is refused on them as
everywhere. The route is a libhv state handler: at the headers it runs the usual auth (pair
token, touch cross-site rules), then asks the app on the UI thread (the same handoff, so the
PIN gate runs first) for a `SetupUpload`, handing it the declared length. The app checks the
name, the per-route limit and free space (`statvfs`, the length plus 1 MB spare) before it
accepts, and opens `<dest>.part` in the destination directory: real storage beside the config,
never `/tmp`. A refusal is answered at once and the connection closed, so the body is never
read. Each body chunk is appended to the temp file as it arrives (`HP_BODY`, a buffered write
of what one socket read delivered: libhv hands the chunks to the loop, so they are written
there, and a theme is 64 KB at most). At the end the temp file is parsed exactly as the app
loads a theme (`SoundThemeParser::load_from_file`) and must hold at least one sound; only then
is it renamed into place. A disconnect mid-upload (`HP_ERROR`), a write error, a body longer
than declared or a theme that does not parse removes the temp file: the `SetupUpload`
destructor removes it unless the move succeeded, so no path leaves a partial file. One upload
at a time; a second answers 503.

Threat check:

| Question | Slice 3 |
|---|---|
| Who may call it, and how is that authenticated? | A paired browser and the PIN gate, as every route; the upload and delete pass touch's cross-site rules (`application/json` is required on delete; the upload carries `Content-Type: application/json` and `X-Helix-Touch: 1`, so a form post cannot reach it without the preflight the server never answers). |
| Origin and DNS rebinding? | As every route: no token, no answer. |
| Size and depth limits? | 1 MB at the headers for upload paths only, 64 KB for a theme, checked against `Content-Length` before a byte is read and again as bytes arrive (a body past its declared length is refused). Names `[a-z0-9_-]{1,32}`, so no path can be formed from one. JSON depth is the parser's own; nothing from the file is kept but the file itself, which the app parses on every load anyway. |
| Validation before anything is stored? | The file is parsed with the app's own theme parser and must contain a sound before it is moved into `sounds/`; until then it is only `<name>.json.part`, which the theme scan ignores (it lists `*.json`). A name that would shadow a shipped theme, or replace a user theme, is refused: nothing the device has is overwritten. |
| Exact revert? | An upload adds a file that did not exist: deleting it is the exact revert. A delete is reverted by uploading the same file again; the page offers the file's download before it deletes, and the active theme cannot be deleted, so a delete never changes what the device plays. |

**Connections, and a known limit.** The server holds at most 24 connections
(`setMaxWorkerConnectionNum`), so a flood of them pins at most 24 bodies at their header-stage
caps, and a connection that sends and receives nothing for 10 s is closed (libhv's keep-alive
timer, `ScreenServerConfig::idle_timeout_ms`): an idle keep-alive socket, or a client gone
silent mid-headers or mid-body, gives its slot back within that. `stream.mjpg` is exempt, since a
still screen writes nothing to it.

Known limit, out of scope: there is no per-address cap. A client that keeps dripping a byte
every few seconds resets the idle timer, and 24 such sockets from one host can hold every slot,
locking out stream viewers, `/touch`, `/pair` and Web Setup until it stops. A per-address cap
needs a libhv patch: `on_accept` is the only place a connection is seen before a request, and it
has no hook. It would apply on the LAN port only: behind nginx every connection comes from
127.0.0.1, so a per-address cap there would cap everyone together (nginx's own limits are the
place for it). Decision (2026-12-01): no libhv patch; the 24-connection cap and the idle
timeout are the mitigation, and an attacker must already be on the LAN.

## Slice 4: read-only history

`GET setup/api/history` answers, from the UI thread:

- `calibration`: `{"loaded", "steps":[{"id","name","date","summary"}]}`, each step's last result
  from `CalibrationHistory` (the active printer's, the same entries the Calibration screen's
  tiles read), in catalog run order, named by the catalog (`calibration::step_name`,
  translated). `loaded` is false until the history has answered from Moonraker.
- `hardware`: the last hardware validation, as Hardware Health shows it: `critical`,
  `missing` and `new` issues `{"name","kind","message"}`, and `items` (`{"name","kind","state",
  "label","present"}`) for the rows not already listed as an issue
  (`inventory::listed_as_issue`, the overlay's own filter). Messages and state labels are the
  overlay's strings, translated.

Threat check:

| Question | Slice 4 |
|---|---|
| Who may call it, and how is that authenticated? | A paired browser and the PIN gate, as every route. A GET. |
| Origin and DNS rebinding? | As every route: no token, no answer. |
| Size and depth limits? | No body. The answer is bounded by the catalog (13 steps) and the printer's hardware objects. |
| Validation before anything is stored? | Nothing is stored. |
| Exact revert? | Does not apply: nothing changes. The touchscreen's own actions on these rows (Ignore, Set up, Not a tool, a calibration run) are not offered. |
| Secrets in what is served? | Hardware object names and calibration numbers; no credentials live in either. |
