# Built-in Screen Server

HelixScreen serves its own UI as a Mainsail/Fluidd webcam and accepts taps and drags back from a browser (prestonbrown/helixscreen#1825). It runs only where the firmware ships no screen server of its own. User-facing description: `docs/user/guide/settings/connection.md` § "Screen Sharing".

## Key files

| File | Role |
|---|---|
| `include/remote_screen_sink.h` | `RemoteScreenFrame` (one flushed dirty rect) and the `RemoteScreenSink` interface |
| `include/remote_screen_manager.h` | `RemoteScreenManager`: hands each flushed rect to the sinks `DisplayManager` holds |
| `include/remote_screen_fb0_sink.h` | The Snapmaker U1's sink: mirrors the screen into `/dev/fb0` for the firmware's own screen server |
| `include/remote_screen_blit.h` | `blit_remote_frame`: the one dirty-rect copy every sink uses, with both bounds guards |
| `include/remote_screen_server_sink.h` | `ScreenFrameStore` (shadow frame, generation, JPEG cache, viewer gating) and `ScreenServerSink` |
| `include/jpeg_encode.h` | RGB888 conversion and the vendored `lib/stb/stb_image_write.h` encoder |
| `include/remote_screen_http_server.h` | `ScreenHttpServer`: the libhv routes |
| `include/remote_screen_control.h` | Touch parsing, the request gate, `PairingStore`, `TouchSession` |
| `include/remote_screen_service.h` | `RemoteScreenService`: owns the server for the app's lifetime, the hooks into LVGL |
| `include/remote_screen_settings_manager.h` | The settings and the subjects the Screen Sharing page binds to |
| `include/ui_settings_screen_sharing.h` | The Screen Sharing page under Settings > Connection: the toggles and the pairing rows |
| `include/remote_screen_webcam.h` | The Moonraker webcam entry and its sync |
| `include/screen_secrets.h` | The widgets that show a secret, and whether one is on the display |
| `include/bitmap_font_5x7.h` | The font the placeholder frame is drawn with |
| `include/remote_pointer.h` | The synthetic LVGL pointer shared with `helix-screen ctl` |
| `assets/remote_screen/index.html` | The page: polls snapshots, sends pointer events, pairs |
| `scripts/lib/installer/remote_screen.sh` | The nginx route and its removal |

## Data path

```
flush_cb hook (main)          ScreenFrameStore                 ScreenHttpServer (libhv thread)
DisplayManager::install_ ──▶  shadow frame (logical size) ──▶  GET snapshot.jpg / stream.mjpg
color_transform_hook          generation++                     RGB888 under the lock, encode outside
                                                               JPEG cached by generation, rate-capped
```

- **Frames are logical.** The hook wraps the backend's `flush_cb`, and the fbdev driver rotates inside that callback (`lib/lvgl/src/drivers/display/fb/lv_linux_fbdev.c#"Not all framebuffer kernel drivers support hardware rotation"`), so the hook sees what the user sees. The shadow is `disp_w × disp_h` and the served image is upright.
- **No viewer, no work.** `ScreenFrameStore::wants_frames()` is true only within `kViewerIdleMs` (10 s) of a request or while a stream is open. The shadow is allocated by the first frame after a request and freed by the housekeeping tick once the viewer is gone. The first request after idle asks the UI for a full repaint (`request_full_redraw`) and waits up to `kFirstFrameWaitMs`; with nothing captured it answers 503 `Retry-After: 1`.
- **Rate caps** (`snapshot_rate_cap`): 5 fps idle; while printing 2 fps, or 1 fps on a constrained host (`MemoryInfo::is_constrained_device()` or one core). A static screen costs one encode in total: the cache is keyed on the frame generation.
- **The generation moves only for a new picture.** The blit compares each rect with the shadow as it copies (`BlitTarget::compare`, stopping at the first difference), and `ScreenFrameStore::on_frame` advances the generation for a refresh that changed a pixel, delivered the first frame or a requested full repaint, or switched between the screen and the placeholder. LVGL repaints widgets that were set to what they already showed; those refreshes cost no encode and send no stream part. The compare costs at most one more read of the dirty area (about 10 µs for a whole 800x480 screen on a desktop, against 6 ms for the encode it saves).
- **Unchanged frames are not resent.** `snapshot.jpg` carries an `ETag`, a quoted FNV-1a digest of the JPEG's bytes (`snapshot_etag`). A request whose `If-None-Match` lists it (`snapshot_not_modified`: at most `kMaxIfNoneMatchBytes`, comma-separated, `W/` accepted, `*` never matches) gets `304` with no body. The page sends back the tag of the frame it shows, so a still screen costs headers only.
- **Memory while watched:** shadow `W×H×bpp` + RGB888 `W×H×3` + one JPEG. About 2.8 MB at 800×480×32.

## Idle: a watched display never sleeps

A sleeping panel serves a black image (software overlay) or a frozen one (panel power-off swaps the flush for a no-op, so the capture hook stops seeing frames; `DisplaySleepController::suppress_flush_for_sleep`). Hardware blank (`FBIOBLANK`) keeps rendering, so the image stays live while the panel is dark. Dim only lowers the backlight and changes nothing served; the screensaver is drawn by LVGL, so a viewer sees it.

**Who counts as a viewer.** Only the HelixScreen page (`assets/remote_screen/index.html`, also what Mainsail and Fluidd embed as an `iframe` with control on) marks its snapshot polls with `?viewer=1` (`kViewerPageParam`), and only that marker feeds `ScreenFrameStore::note_page_view` and `page_viewer_present`. Every other request (an unmarked `snapshot.jpg`, `stream.mjpg`, `POST touch`) feeds only `note_request` / `wants_frames`, which decides whether frames are captured and nothing else. The screen is published as a Moonraker webcam, so Obico, OctoEverywhere, Home Assistant camera entities, moonraker-timelapse and a view-only `mjpegstreamer` tab all poll it unattended; counting them would keep the display from ever sleeping and wake it (into the PIN lock) whenever they resume. A touch never counts, so it cannot race the wake latch as an arrival.

While `RemoteScreenService::viewer_active` is true (the server is up and the page polled within `kViewerIdleMs`), `decide_idle`'s `remote_viewer` input caps idle at the dim stage: a due sleep becomes a dim or screensaver start, and an already dimmed display stays there. The page polls every 200 ms while visible (1 s on errors), sending the tag of the frame it shows, and stops when hidden, so 10 s covers a slow poll and releases a closed or hidden tab within ten seconds. Its `info` poll keeps running in a hidden tab and is unmarked. When the viewer goes, an overdue sleep happens on the next tick. A viewer arriving (`remote_viewer_arrived`, the tick `viewer_active` turns true) wakes a sleeping display the way a touch does, auto-lock included; a viewer that stays never wakes it again. The controller logs at info when the hold engages and releases, and when a held sleep dims or starts the screensaver.

## A watched screen holds still

While `RemoteScreenService::viewer_active` is true, its housekeeping tick (500 ms) mirrors it into a subject on `RemoteScreenSettingsManager` (`subject_viewer_watching`, `viewer_watching()` reads it), which code built without the service (the K-Touch) can ask too; stopping the server clears it at once. Two things then keep still, because each repaint costs the viewer a new picture:

- **Fan icons stop spinning.** `fan_spin_anim_cb` holds the icon upright and sets nothing while it is already there; the animation keeps running, so the spin resumes when the viewer leaves.
- **Temperature readouts hold through jitter.** `ui::temperature::displayed_reading_deci` keeps the shown value until the reading moves more than `kWatchedReadingHoldDeci` (0.3 °C) from it, per subject, so every readout of one heater agrees: the temp display, the heater icon beside it, the home callouts, the nozzle temps widget and the print status chips. The held value lives on the subject as a marker observer whose user data LVGL frees with it, added only while a viewer watches.
- **Leaving.** Each readout that holds also observes the watching subject, bound to its own widget (`rerender_when_viewer_leaves` re-runs the widget's own reading observers on their subjects; `on_viewer_leaves` calls a pull readout's refresh). When the last viewer leaves they read again with the hold already off, so each shows its reading at once, including one bound to a widget's own copy of a reading that only changes when the reading does. No reading subject is notified, so graphs, history, plugins and other observers of a reading hear nothing. A new readout that calls `displayed_reading_deci` registers one of the two, or it keeps a held value until its subject next notifies.

With nobody watching, both behave as they always have. Measured on the mock with ±0.15 °C jitter at 250 ms, heaters at target and animations on: 27.6 refreshes a second (the stream at its 5 fps cap, 183 KiB/s) became 0.5 (14 KiB/s).

## Routes

All relative to the mount (`/helixscreen/screen/` behind nginx, `/` on the LAN port).

| Route | Purpose |
|---|---|
| `GET snapshot.jpg` | One JPEG, query string ignored, `Cache-Control: no-store`, `ETag` of its bytes; `304` with no body when `If-None-Match` names that tag |
| `GET stream.mjpg` | `multipart/x-mixed-replace; boundary=helixframe`, one part per new frame. One joinable thread encodes the frames and posts each to the server's event loop, which writes it to every open stream (libhv's channels are touched only on their loop); at most 4 |
| `GET info` | `{w, h, control, paired}`, plus `reason: "host_not_allowed"` when pairing is off and `Host` is refused |
| `GET /` | The page |
| `POST touch` | `{type: down|move|up, x, y}` in image pixels; a refused `Host` with pairing not required is 403 `{"reason":"host_not_allowed","message":...}` |
| `POST pair` | `{code}` → the pairing token; works with control off, only while the code is on the display (403 `{"reason":"code_not_shown"}` otherwise) |
| `GET setup/`, `setup/api/*` | Web Setup (`WEB_SETUP.md`): page files public; every API route needs a pair token in both modes, and with a screen-lock PIN set a live unlock (`web_setup::PinGate`); state-changing routes pass the touch cross-site checks without needing control; a body over 32 KB is 413, except on the two upload routes (sound themes and icons), which stream to a file and have their own limits, at most 1 MiB. Downloads are streamed (`WEB_SETUP.md` § "Downloads") |

## Control

`POST touch` is handed to the UI thread (`helix::ui::queue_update`), which wakes the display and calls `RemotePointer::set_logical_state`. The HTTP thread then waits for two indev samples (`RemotePointer::wait_for_samples`), so a fast press/release pair is never coalesced away. LVGL rotates every pointer indev from physical to logical, so `set_logical_state` applies the inverse rotation (`remote_image_to_indev_point`); `ctl`'s pointer commands use the same path.

`TouchSession` releases a press that nothing followed within `kTouchStaleMs` (3 s) and drives the `remote_screen_control_active` subject behind the corner badge (`ui_xml/remote_control_indicator.xml`, on `lv_layer_top()`).

## Security model

1. Off until the user turns it on, on the device. Control is a second opt-in and only holds while view is on. View, control, the webcam entry and the pairing requirement are per printer (`/printers/<id>/remote_screen/{enabled,control,webcam,pairing_required}`); the pairing code, paired tokens and port belong to the screen and stay global.
2. **Behind nginx** (`config/.remote_screen_route` exists and Moonraker runs on this host): the server binds `127.0.0.1`. The installer's `location /helixscreen/screen/` block runs `auth_request` against Moonraker's `/access/user`, so whoever Moonraker would let in may view; controlling also goes through `request_pairing` (item 7). The block forwards `Host $http_host`, which the Origin check needs, and passes the client's other headers on unchanged (nginx's default), `X-Forwarded-Host` and `Forwarded` among them. A tagged `location = /helixscreen/screen { return 301 screen/; }` answers the mount without its slash: nginx's own redirect would name its scheme, host and port, which is wrong behind a TLS or path-prefixing reverse proxy that does not rewrite `Location`. The auth subrequest forwards `Host $http_host` as well: Moonraker refuses a trusted client whose `Host` is not its own name or address (#2453). A rerun of the installer adds both lines to a route an older installer wrote, and `config/refresh-remote-screen-route.sh` adds the `Host` line on a systemd host after an in-app update (INSTALLER.md § Remote Screen nginx Route). The installer adds the block only when nginx has `auth_request` and Moonraker answers `/access/user` with 200 or 401; otherwise it writes no route file and the server faces the LAN.
3. **On the LAN** (no route file, or a screen pointed at another host's Moonraker): the server binds `0.0.0.0`. View is open; control needs a `Host` that addresses the device (item 6) or, with pairing on, a paired browser. Pairing works whenever the server runs, control on or off and in both modes: it grants nothing by itself, `POST touch` still needs control. `POST pair` accepts a code only while it is on the display (`screen_secret_state()` Shown, sampled each housekeeping tick), so a code is typed by someone reading the screen; the comparison is constant-time. While the code shows, any LAN host can spend the 5-per-minute tries; that is accepted because the window is open only while the owner has the Screen Sharing page up. Every request body is capped at the headers (`request_body_allowed`: `kMaxRequestBodyBytes`, 32 KB, or `kMaxUploadBytes`, 1 MiB, on the Web Setup upload routes): a POST must state a length within it, so libhv never stores an oversized or chunked body. The device shows a 6-digit code (`/remote_screen/pair_secret`); `POST pair` with it returns a 128-bit token in the JSON answer; the page keeps it in its own `localStorage` and sends it as the `X-Helix-Pair` header (a cookie would never reach a frame Mainsail embeds from another host name). Up to 8 browsers stay paired, least recently used evicted. 5 wrong codes per minute, then 429; 50 cumulative wrong codes rotate the code. "Forget Paired Browsers" clears all tokens and rotates the code.
4. **The code never leaves the device in a frame.** The Screen Sharing page marks its pairing code row with `helix::ui::mark_screen_secret`. The flush hook stamps every frame with `helix::ui::screen_secret_state()` (main thread): Shown while a marked widget is `lv_obj_is_visible`, Unknown with no display. A frame stamped anything but Absent leaves the shadow unclean, and `ScreenFrameStore::snapshot` then serves a placeholder (gray, `kScreenHiddenMessage` centered) on both `snapshot.jpg` and `stream.mjpg`. The shadow is clean again only when a full repaint drawn with the code Absent completes, which the store asks for through `note_request`. The page itself stops polling while it shows the pairing prompt, which opens only when an unpaired browser asks to control (its first tap, or a `touch` answered 401); until then it watches. Any new widget that renders the code must be marked the same way.
5. **Cross-site requests** (`check_touch_request`): `touch` and `pair` need `Content-Type: application/json` and `X-Helix-Touch: 1`, which together force a CORS preflight the server never answers, and an `Origin` (when sent) whose authority matches `Host`. Behind nginx only, an `Origin` matching the forwarded host (`trusted_forwarded_host`: the first `X-Forwarded-Host` entry, else `host=` of the first `Forwarded` element) is accepted too, so a reverse proxy in front of the printer that rewrites `Host` still lets taps through. That is safe there because the server binds `127.0.0.1` and every request came through the auth-checked route; a browser cannot add either header cross-site without the preflight above. Facing the LAN the headers are ignored, since anyone can send them, and the `Host` allowlist below (or, with pairing on, pairing) still decides.
6. **Pairing for control is optional** (#2231, `remote_screen/pairing_required`, off by default, as in Mainsail and Fluidd). A request without a paired browser's token counts as paired only when its `Host` addresses the device directly (`touch_pairing`, `host_addresses_device`): an IPv4 literal, a bracketed IPv6 literal, `localhost`, or the first label of the device's `gethostname()` plus `.local`. The bare host name is refused: a single label such as `raspberrypi` or `mkspi` resolves through search domains, LLMNR or NBNS, which an attacker on those paths can answer. That allowlist is what stops DNS rebinding (a rebound page is same-origin, so its `Origin` matches its `Host` and it needs no preflight), since a rebinding page can only send its own domain as `Host`. `X-Forwarded-Host` and `Forwarded` never feed it: a same-origin page may set both. So by default a browser controls the screen only from a page opened by the printer's IP address or `<hostname>.local`; a custom DNS name or the bare host name is refused with a generic reason (`host_not_allowed`, no host name in the body), and the page shows it in its view-only badge. A paired browser's token counts on any `Host`. With pairing on, a request needs a paired browser's token whatever its `Host`. Turning pairing on needs no confirmation and works from anywhere. Turning it off is the risky direction: only from the device's own touchscreen, after a confirmation, and the toggle refuses (republishing on, with a toast) when the tap came through `RemotePointer`, the indev a browser and `ctl` drive (`RemoteScreenSettingsManager::input_is_remote`, installed by `RemoteScreenService`). The confirm callback checks again, because `ConfirmationModal` runs it inside the button's click, so a browser cannot confirm a dialog opened at the printer. The code and paired tokens are left alone both ways. The Pairing Code and Forget rows show whenever sharing is on: Web Setup always needs a paired browser, and `setup_api` checks the token itself, never `request_pairing`, so the setting governs touch only. The server reads it through an atomic (`set_pairing_required`), so a change applies to the next request. It applies in both modes: behind nginx the installer's block forwards the browser's `Host` (`$http_host`), so the allowlist holds there too, and its row shows whenever control is on. That forwarding is load-bearing: without it every request reaches the server with `Host: 127.0.0.1`, an IP literal, and the allowlist passes a rebound page. `tests/shell/test_remote_screen_installer.bats` pins the line.
7. **Control and Web Setup's API need a pair token in both modes** (`request_pairing`, which unless pairing is on takes the `Host` allowlist of item 6 in place of the token; `setup_api` asks for the token itself). Behind nginx, a DNS-rebound host name makes `Origin` match `Host`, and a request reaching the localhost bind through nginx counts as authenticated; a pairing token held in the page's storage does not travel with a rebound origin. So `touch` asks `request_pairing` whatever the mode (#2233), `setup/api/*` checks the token whatever the mode and whatever `pairing_required` says, `info` reports `paired` truthfully in both, and the Pairing Code row shows whenever sharing is on.

## Why nginx, and no Moonraker-plugin route

Measured on a K1C (the weakest host class) during a motion-only print, three 170 s windows:

| Window | helix-screen CPU | Moonraker CPU | Klipper buffer_time min / avg | Timer too close |
|---|---|---|---|---|
| No viewer | 14% | 6% | 2.001 / 2.307 s | 0 |
| Snapshot polling, 5 req/s | 18% | 6% | 2.007 / 2.347 s | 0 |
| MJPEG stream open | 13% | 6% | 2.000 / 2.326 s | 0 |

Serving the screen directly costs Moonraker nothing and leaves Klipper's margin unchanged;
the stream ran at 0.94 fps against the 1 fps cap. A route through the `helix_print`
plugin could only add a JPEG relay inside Moonraker's single-threaded loop, so it was not
built. Where nginx has no `auth_request` (the K1 Helper Script and K2 builds both lack it)
the server faces the LAN with pairing; the Pi's MainsailOS nginx has it.

## Where it runs

`remote_screen_firmware_provides()` decides: a platform hook that exports `HELIX_REMOTE_SCREEN=firmware`, or sets up the U1's fb0 mirror (`HELIX_REMOTE_SCREEN_FB0`), means the firmware serves the screen and the Screen Sharing row stays hidden. Android never runs it. The K-Touch (ESP32) firmware compiles only the settings manager; everything else is in `app_srcs_excluded.txt`.

## Moonraker webcam

`sync_remote_screen_webcam` runs on every connect (discovery tail step `remote_screen_webcam`) and on every settings change. It re-decides the server's mode for the connected printer and, while the server runs and that printer's **Add to Mainsail/Fluidd Webcams** (`remote_screen/webcam`, default on) is set, posts one entry, `HelixScreen Screen` (with ` (<hostname>)` appended when the Moonraker is on another host, so two screens never overwrite each other): `iframe` of the page with control on, `mjpegstreamer` on `stream.mjpg` view-only, `aspect_ratio` the display's logical size in lowest terms (`remote_screen_aspect_ratio`, 800x480 is `5:3`; Mainsail and Fluidd size the iframe tile by it, and Moonraker's default is `4:3`), root-relative on the mount behind nginx (`/helixscreen/screen/...`) and absolute (`http://<lan ip>:<port>/`) otherwise. No URL form keeps a reverse proxy's path prefix: Mainsail resolves webcam URLs against `<scheme>://<hostname>/` (its webcam mixin's `convertUrl`, from the socket store's `getHostUrl`) and Fluidd against the page's origin (its camera mixin's `buildAbsoluteUrl`), so a path without a leading slash resolves exactly like a root-relative one. Root-relative is kept because Mainsail also moves it onto the web UI's own port when that is not 80 (a K1's 4408/4409); a plain relative path loses that. Behind a prefixing proxy, the page itself (`<prefix>/helixscreen/screen/`) works, since it uses only relative URLs. On the LAN the address is plain `http`, so an `https` Mainsail blocks it as mixed content and it is not reachable from outside the network. A known entry is refreshed by uid with only the service, URLs and marker, so a name, frame rate or aspect ratio the user set in Mainsail or Fluidd is kept; the aspect ratio is written only when the entry is created. With sharing or the webcam setting off it deletes the entry: by the uid stored for that printer (`remote_screen_webcam_uid`), else only if one is listed. Both off paths are the same reconcile with no item, so turning the webcam setting off and on adds a fresh entry just as toggling sharing does.

**Printer switch.** The settings are per printer, so `RemoteScreenSettingsManager` registers a `PrinterCacheRegistry` invalidator. On a switch it reloads view, control and webcam for the new printer and calls the service's printer handler, which runs only `apply_server()`: the server stops, starts or changes control to match, before the previous connection is dropped. It does not touch Moonraker then, because the API still belongs to the previous printer; the new printer's connect reconciles its own list. The previous printer's entry stays registered and serves nothing until the screen is switched back to it. A config from before this split had a global `/remote_screen/enabled`; config migration v31 moves it to the active printer only. Discovery skips every such entry (`webcam::is_own_screen_webcam`) so the camera view never shows the screen it is drawn on.

## Tests

| Tag | Covers |
|---|---|
| `[remote_screen][blit]` | Format pairs, partial-mode origin, both bounds guards, the change compare on each conversion path |
| `[jpeg]` | Encode/decode round trip, conversion |
| `[remote_screen][server_sink]` | Viewer gating, cache, rate cap, resize, the generation held for an identical refresh, the ETag |
| `[remote_screen][secret]` | Placeholder while the code is shown, the full-repaint rule, the marked-widget state, the Screen Sharing page's row |
| `[remote_screen][http]` | Routes, 503 path, stream, stop() promptness, `304` for a held frame and never for one under the placeholder |
| `[remote_screen][control]` | Gate table, forwarded host, pairing, stale press, indicator, touches through LVGL |
| `[remote_screen][settings]` | Settings rules, service start/stop |
| `[pairing_off]` | The `Host` allowlist, the pairing verdict, refused rebinding and cross-site requests with pairing off (the default), the live switch, the confirmation and the remote-tap refusal on the Screen Sharing page |
| `[remote_screen][webcam]` | Entry shapes, mock round trip, discovery self-exclusion |
| `[remote_pointer]` | Rotation round trip at 0/90/180/270 |
| `[remote_viewer]` | The viewer signal, and the display it keeps out of sleep |
| `tests/shell/test_remote_screen_installer.bats` | The nginx edit, its relative redirect and upgrade, idempotence, revert and removal |
