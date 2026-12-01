# Web Setup phase 4: files and support

Parent design: `docs/devel/plans/2026-11-30-web-setup-design.md` ("Phase 4", the threat check,
the lock PIN). This doc holds the per-slice threat answers, written before each slice's code.
Status: slice 1 in progress.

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

Installing a plugin from the browser is not built: plugins install by copying a folder into
the printer's Moonraker config (Mainsail and Fluidd do that, a non-goal here), and the app
validates a plugin when it syncs and loads it (`plugin_source.h` limits, manifest and XML
checks), not at an install step a browser upload could call. A browser install would need its
own validated install path first: a product decision.
