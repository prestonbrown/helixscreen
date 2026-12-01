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
