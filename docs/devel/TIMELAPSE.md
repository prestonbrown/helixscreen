# Timelapse Feature

Integration with [moonraker-timelapse](https://github.com/mainsail-crew/moonraker-timelapse) plugin for automated timelapse recording during prints.

---

## What It Provides

HelixScreen does not implement timelapse recording itself. It provides:

1. **Plugin detection** -- discovers whether moonraker-timelapse is installed during printer connection
2. **Install wizard** -- guides users through SSH install, moonraker.conf configuration, and restart/verification
3. **Settings UI** -- configures the plugin (enable/disable, recording mode, framerate, auto-render)
4. **Print status toggle** -- quick enable/disable button on the print status panel
5. **Real-time event handling** -- subscribes to WebSocket `notify_timelapse_event` for frame capture and render progress tracking
6. **Render progress notifications** -- toast notification at render start and on completion
7. **Video browser** -- dedicated video browser overlay with thumbnail grid, responsive cards, render controls, and video playback

All actual frame capture, rendering, and video storage is handled by the moonraker-timelapse plugin on the printer.

---

## Plugin Detection

moonraker-timelapse is a Moonraker component (`moonraker.conf`), not a Klipper object, so it never appears in `printer.objects.list`. The discovery sequence detects it in Moonraker's component list (`src/api/moonraker_discovery_sequence.cpp`): it calls `PrinterState::set_timelapse_available(false)` first, so switching to a printer without the plugin clears it, then `set_timelapse_available(true)` when `timelapse` is listed.

This flows through:
1. `PrinterCapabilitiesState::set_hardware()` -- ORs `PrinterDiscovery::has_timelapse()` (a Klipper `[timelapse]` object, if one ever exists) with the component-detected value, so the hardware batch never clears a detected plugin, and sets the `printer_has_timelapse` subject
2. XML bindings react through `timelapse_recorder`: the settings row shows when something records, the setup row when nothing does and there is a webcam

The advanced panel uses dual visibility binding for the setup row:
```xml
<bind_flag_if cond="timelapse_recorder ne 0 or firmware_supervised eq 1" flag="hidden"/>
<bind_flag_if_eq subject="printer_has_webcam" flag="hidden" ref_value="0"/>
```
This means "show when nothing records timelapses AND webcam IS available."

### Recorders

What records a printer's timelapses is a **recorder** (`include/timelapse_recorder.h`), and every screen asks it questions instead of naming a system:

| Recorder | When | Next print records | Change mid-print | Capture settings |
|---|---|---|---|---|
| `PluginRecorder` | Moonraker lists the `timelapse` component | the plugin's global `enabled` | yes (it reads the setting at each frame) | mode, framerate, auto-render |
| `FirmwareRecorder` | the printer database declares a pre-print option with `"capability": "timelapse"` (Snapmaker U1: `u1_timelapse`, `time_lapse_camera`) | the user's choice, else what the firmware reports | no (the U1 refuses `SET_PRINT_PREFERENCES` during a print) | none |

The firmware recorder outranks the plugin: that firmware can serve a stub `timelapse` component that answers `/machine/timelapse/settings` with `{"enabled": false}` and ignores every write.

`PrinterTimelapseState` (`include/printer_timelapse_state.h`) holds the inputs (`timelapse::Inputs`: plugin present and its setting, the database option, the firmware's reported setting, the user's choice) and publishes what screens bind:

- `timelapse_recorder`: 0 none, 1 plugin, 2 firmware. The Settings row and the printer manager chip need a recorder; the install row needs none.
- `timelapse_enabled`: whether the next print records. The settings switch, the Print Status button and the pre-print toggle's default all show it.
- `timelapse_capture_settings`: the settings overlay's mode, framerate and auto-render rows and the macro card.
- `timelapse_mid_print`: the Print Status button.

The Timelapse Videos row (which also needs `platform_timelapse_viewer_supported`) and `has_any_preprint_options` still read `printer_has_timelapse`.

**Writing.** Every switch calls `timelapse::set_recording()`, and a print start hands its toggle to `timelapse::note_start_choice()`. The plugin recorder posts the plugin's `enabled`. The firmware recorder keeps the choice per printer (`SettingsManager` `timelapse/choice`) and sends the database option's pre-start line when no print holds the machine; mid-print the choice waits for the next start, whose pre-start line carries it.

**A firmware that forgets.** The U1 clears `time_lapse_camera` when each print ends (`reset_print_info()`), so on its own a print another client starts would record nothing. `TimelapseChoiceKeeper` (`include/timelapse_choice_keeper.h`) sends `Recorder::restore_line()` after a job ends (one report inside 15 s counts as the reset) and on the first report after a connect, never while a job or HelixScreen's own print start holds the machine. Any other idle report is a change made elsewhere (the printer's screen, another client, another HelixScreen) and becomes the choice, so two screens settle on one value instead of fighting. A print start saves a choice only when its toggle moved off the default. The keeper also feeds the choice from `SettingsManager` into `PrinterState`, so a printer switch brings that printer's own.

---

## Install Wizard

`TimelapseInstallOverlay` is a 6-step wizard overlay opened from the "Setup Timelapse" row in the Advanced panel.

| Step | Action |
|------|--------|
| 1. Check webcam | `get_webcam_list()`; stops with Check Again if there is none |
| 2. Check plugin | `get_timelapse_settings()`; if it answers, the wizard is done |
| 3. Install plugin | `decide_timelapse_setup_path()` (`include/timelapse_local_installer.h`): with Moonraker on this host, HelixScreen clones and installs the plugin itself; otherwise it shows the SSH commands and a Check Again button |
| 4. Configure Moonraker | Unless `moonraker.conf` already has `[timelapse]`: add `[timelapse]` and `[update_manager timelapse]` to `helixscreen.conf`, and the include line to `moonraker.conf`. `[timelapse]` pins `snapshoturl` when needed (below) |
| 5. Restart Moonraker | `restart_moonraker()` with a `recovery_suppression::LONG` (20 s) suppression of the recovery dialog |
| 6. Verify | Re-query the settings 8 s later and set the capability on success. Says so if `ffmpeg` is missing, with the command to install it |

A local install, the config edit and the restart all wait while a print job holds the machine.

**Klipper macros.** The plugin captures frames only once Klipper has loaded its `timelapse.cfg`. The
wizard and the settings overlay share one card for that (`include/ui_timelapse_macro_card.h`):
it includes the checkout's macro file from `helix_macros.cfg` and offers a Klipper restart, or,
where it cannot, shows the `[include timelapse.cfg]` line to add.

**Snapshot URL.** The plugin fetches frames on the Moonraker host with wget and turns a relative `snapshot_url` into `http://localhost<path>`, port 80. A browser resolves the same path against the frontend's origin, so on a printer whose Fluidd or Mainsail sits on another port (4408, 4409) the camera shows in the browser while every frame fails. When Moonraker runs on this host, `helix::timelapse_snapshot_pin()` (`include/timelapse_local_installer.h`) probes the first webcam's relative URL on port 80 and then on `kTimelapseFrontendPorts`, and the wizard writes the first that serves an image as `snapshoturl`. The webcam entry stays relative, which keeps it right for browsers and for other hosts. The K2 installer pins the same URL into an existing `[timelapse]` section that has none (`_pin_timelapse_snapshot_url` in `scripts/lib/installer/camera.sh`), and uninstall takes it out.

Key patterns:
- **Lifetime tokens**: `lifetime_.bg_cb()` drops replies for a closed overlay, and `is_current()` drops replies from an earlier run of the wizard
- **Config modification**: `has_timelapse_section()` is a pure static function, public for testability (`tests/unit/test_timelapse_install.cpp`)
- **Disconnect suppression**: `EmergencyStopOverlay::instance().suppress_recovery_dialog(recovery_suppression::LONG)` prevents the disconnect modal during intentional Moonraker restart

---

## Settings UI

`TimelapseSettingsOverlay` is opened from **Settings > Printing > Timelapse**, a row shown when
`timelapse_recorder` is not 0. A firmware recorder shows only the enable switch; the other rows
and the macro card need `timelapse_capture_settings`.

| Setting | Options | API |
|---------|---------|-----|
| Enable Timelapse | Toggle | `enabled` param |
| Recording Mode | Layer Macro / Hyperlapse | `mode` param |
| Framerate | 15 / 24 / 30 / 60 fps | `output_framerate` param |
| Auto-render | Toggle | `autorender` param |

Settings are read via `GET /machine/timelapse/settings` and saved via `POST /machine/timelapse/settings?param=value` (query string format, not JSON body).

The Recording Mode row's (i) (`info_callback="on_timelapse_mode_info"`) opens an alert explaining that Layer mode needs `TIMELAPSE_TAKE_FRAME` in the slicer's layer change G-code. Every fetch and save, and discovery's `machine.timelapse.get_settings`, records the mode in `TimelapseState::set_mode()`, which the print-start check reads.

---

## Print-Start Frame Check

Layer mode ("layermacro") captures a frame only when the print runs `TIMELAPSE_TAKE_FRAME`. The `timelapse_frames` gate (`gate_timelapse_frames` in `src/printer/print_start_checks.cpp`, last in `default_print_start_gates()`) warns before a print whose file never calls it.

**Detection** (`include/timelapse_frame_check.h`) runs inside the existing bounded head scan (`PrintPreparationManager::request_scan`, `kPrinterStopScanBytes`, off the UI thread) and lands in `ScanResult::timelapse_frames`:

| Verdict | Rule |
|---------|------|
| Present | A line's command word is `TIMELAPSE_TAKE_FRAME` or a macro that runs it, directly or through macros it calls (`MacroParamCache::macros_running()`, via `frame_taking_commands()`) |
| Missing | No such line, and the head reaches an extruding move after the second layer-change comment (`;LAYER_CHANGE`, `; CHANGE_LAYER`, `;LAYER:<n>`, `; layer <n>`), so one complete layer change, wherever the slicer puts its per-layer code, lies inside the head |
| Unknown | Macros unread, or the head ends sooner. The gate stays silent |

`PrintPreparationManager::timelapse_frames_for()` answers Unknown unless the scan's printer-stop answer is current for the macro set, since both read the same macros.

**The gate** warns only when the `timelapse` pre-print option is on, `TimelapseState::layer_mode()` is true and the verdict is Missing. Its `CheckResult::alternatives` (Use Hyperlapse, Off for This Print) make the controller show `PrintGateChoiceModal` (`ui_xml/components/print_gate_choice_modal.xml`) instead of the two-button confirm.

**The choices** are carried by `PrintStartController::timelapse_choice_` into the start:

- **Off for This Print**: before `start_print()`, `TimelapseState::begin_print_without_timelapse()` owes `enabled` back, then `PrintPreparationManager::force_start_option_off("timelapse")` makes that one start send the usual `timelapse:off` write.
- **Use Hyperlapse**: once Moonraker accepts the start, `TimelapseState::record_print_as_hyperlapse()` reads the plugin's settings and switches `mode` to hyperlapse and, when it is on, `parkhead` off (parking would stop the print at every timed frame). The plugin has no per-print settings, but a mode POST during a print starts or stops its HYPERLAPSE loop at once (`webrequest_settings` in the plugin's component, [timelapse.py](https://github.com/mainsail-crew/moonraker-timelapse/blob/main/component/timelapse.py)), so switching after the start is safe.

**What is owed back** is one record per printer (`helix::pending_restore`, key `timelapse/pending_mode_restore`, the store the U1 runout switch uses), written before the switch is sent: each changed setting with the user's value and the value the switch set (`timelapse::OwedSetting`). The print's end is watched with a `PrintEndLatch` (only Printing/Paused count as running, since Preparing can show over the previous job's end). At that end, or at a `start_ended_without_print()` for a start that never ran, or at the `timelapse_mode_restore` discovery step after a restart, `settle_mode_restore()` follows `timelapse::mode_restore_step()`: kept while a print runs or nothing is reported (a watch counts only once it has seen its print run); once idle, it reads the plugin and writes back every owed setting that still holds the switched value (`settings_to_restore()`); a setting the user changed since is left alone. A mode picked in the settings overlay calls `forget_mode_restore()`.

Every plugin read and write from `TimelapseState` goes through one queue (`queue_plugin_op()`), so a switch can neither land before an earlier switch-back nor read settings a write in flight is about to change, and a generation counter keeps a late switch-back answer from clearing a newer record.

---

## Print Status Toggle

`PrintLightTimelapseControls` manages the timelapse toggle button on the print status panel. It:
- Shows a video/video-off icon via the `timelapse_button_icon` string subject, from `timelapse_enabled`
- Calls `timelapse::set_recording()` on click
- Is hidden unless `timelapse_mid_print` is 1, since a recorder that takes a change only at the next start cannot honor it during this print
- Follows the recorder's subjects, so the icon changes when the state does

This class also manages the light button (LED toggle) -- they share the same helper since both appear as action buttons on the print status panel.

---

## Moonraker API Methods

The timelapse methods are on the `ITimelapseAPI` sub-API (`api->timelapse()`, declared in `include/i_moonraker_sub_apis.h`, implemented in `src/api/moonraker_timelapse_api.cpp`); `restart_moonraker()` is on `IMoonrakerAPI` and the file calls are on the files sub-API:

| Method | HTTP | Endpoint |
|--------|------|----------|
| `get_timelapse_settings()` | GET | `/machine/timelapse/settings` |
| `set_timelapse_settings()` | POST | `/machine/timelapse/settings?params...` |
| `set_timelapse_enabled()` | POST | `/machine/timelapse/settings?enabled=True/False` |
| `set_timelapse_values()` | POST | `/machine/timelapse/settings?mode=...&parkhead=...` |
| `get_webcam_list()` | GET | `/server/webcams/list` |
| `restart_moonraker()` | POST | `/server/restart` |
| `render_timelapse()` | POST | `/machine/timelapse/render` (sent as JSON-RPC `machine.timelapse.render`) |
| `save_timelapse_frames()` | POST | `/machine/timelapse/saveframes` (JSON-RPC) |
| `get_last_frame_info()` | GET | `/machine/timelapse/lastframeinfo` (JSON-RPC) |
| `list_files("timelapse")` | GET | `/server/files/list?root=timelapse` |
| `delete_file("timelapse/...")` | DELETE | `/server/files/timelapse/...` |

---

## Event Handling & Video Management

### TimelapseState

`TimelapseState` is a singleton (`TimelapseState::instance()`) that manages timelapse-specific state via LVGL subjects:

| Subject | Type | Purpose |
|---------|------|---------|
| `timelapse_render_progress` | int (0-100) | Current render progress percentage |
| `timelapse_render_status` | string | Render state: `"idle"`, `"rendering"`, `"complete"`, `"error"` |
| `timelapse_frame_count` | int | Number of frames captured during current print |
| `timelapse_capture_info` | string | Print filename and timestamp (e.g., "benchy.gcode · Mar 10, 14:32") |

Subjects are initialized in `subject_initializer.cpp` and frame count resets when a new print starts.

### Event Handling

The moonraker-timelapse plugin emits `notify_timelapse_event` WebSocket notifications. `TimelapseState::attach(client)` registers the `timelapse_state` handler for them and `detach(client)` removes it (`src/printer/timelapse_state.cpp`).

`TimelapseState::handle_timelapse_event()` dispatches based on the `action` field:

- **`"newframe"`** -- increments `timelapse_frame_count` subject
- **`"render"`** -- updates `timelapse_render_status` and `timelapse_render_progress`; raises one toast when rendering starts and one when it ends

### Render Progress Notifications

Render events produce user-visible toast notifications:

| Event | Notification |
|-------|-------------|
| Render starts (first progress event) | "Rendering timelapse..." |
| Render complete (`status == "success"`) | "Timelapse rendered successfully" |
| Render error (`status == "error"`) | "Timelapse render failed: {msg}" |

On render success, the frame count resets to 0 and the render section hides automatically.

### Video Management

The timelapse settings overlay manages videos:

| Action | API Call | Description |
|--------|----------|-------------|
| List videos | `list_files("timelapse", ...)` | Shows rendered timelapse videos |
| Render video | `render_timelapse()` | POST `/machine/timelapse/render` -- triggers manual render |
| Save frames | `save_timelapse_frames()` | POST `/machine/timelapse/saveframes` -- saves frames as ZIP |
| Get last frame | `get_last_frame_info()` | GET `/machine/timelapse/lastframeinfo` -- info about last captured frame |
| Delete video | `delete_file("timelapse/filename.mp4")` | Removes a rendered timelapse file |

### Video Browser Overlay

`TimelapseVideosOverlay` provides a dedicated overlay for browsing, rendering, and playing timelapse videos. Accessed from the **Advanced > Timelapse Videos** row.

**Features:**
- **Responsive thumbnail grid** - cards auto-size to fit 2 rows on screen using `calculate_card_dimensions()` (same pattern as print file selection)
- **Companion thumbnails** - the preview moonraker-timelapse renders as `<name>.jpg` beside each video (`<name>.thumb.jpg` is also accepted), fetched from the `timelapse` root
- **Thumbnail caching** - uses the shared `ThumbnailCache` (`get_thumbnail_cache()`, keyed by `thumbnail_cache_id()`)
- **Render controls** - frame count with capture info (filename + date), progress bar with inline status text, Render Now button
- **Video playback** - the in-app player (below) when this host has a decoder backend and the board can decode, else a QR code a phone scans to watch
- **Delete with confirmation** - long-press card for delete option, confirmation dialog before removal
- **Stale rejection** - `lifetime_` and `thumb_lifetime_` tokens drop replies that arrive after the view or the grid has gone

**What a tap does** is one pure rule, `helix::timelapse::choose_video_open_action()`
(`include/timelapse_playback.h`), which the card tap and History's open both follow:

| a decoder backend (`player_backend_available()`), the board decodes, no print running | Moonraker | Action |
|---|---|---|
| yes | same host | play the file in place |
| yes | remote | download to the runtime dir, then play the copy |
| no | any | QR code of the video's URL for a phone, else a toast |

"The board decodes" is `inapp_player_supported()`: every PlatformTier but EMBEDDED. While a
print holds the machine a tap goes to the phone, the same rule that holds back thumbnail
extraction: a full-length decode is CPU Klipper needs. Each card's badge says which (`tap_badge_for()`).

**Remote downloads** (`include/timelapse_download.h`). A video from a Moonraker on another
host is copied into `<runtime dir>/helix_timelapse/` before it plays:

- **Name** - `local_download_name()`: a hash of the printer and the server's name, then that
  name's last element reduced to `[A-Za-z0-9._-]` with no leading dot. A name from the file
  listing never forms a local path, and `download_file_to_path()` refuses a destination with a
  `..` element besides.
- **Before starting** - `check_download()`: refused when the URL is https and libhv has no TLS
  (Android; the platform bridge returns whole bodies in memory, so it cannot stream a video to
  disk; the QR fallback is offered instead), or when the listed size plus 16 MiB of headroom is
  more than the free space. A copy already on disk with the listed size plays without a
  download (`reuse_local_copy()`).
- **While it runs** - a progress row with Cancel under the render controls. The transfer writes
  `<name>.part` and renames it only when every byte has arrived; a cancel, an error status, a
  short body or a failed write deletes the partial file. Leaving the browser cancels it. The
  Moonraker API key reaches the request through libhv's request hook (`moonraker_auth_http.h`),
  like every other HTTP call to the printer.
- **Kept** - the three most recently used copies (`kKeptDownloads`); `prune_downloads()` runs on
  each open of the browser and after each download, and deletes any `.part` left behind.

### In-app player

`TimelapsePlayerOverlay` (`include/ui_overlay_timelapse_player.h`,
`ui_xml/timelapse_player_overlay.xml`) plays a video on the app's own screen, on every
display backend. It never links libav. `PlayerDecoder` (`include/timelapse_player_decoder.h`)
paces, pauses and seeks; its frames come from a `FrameSource`
(`include/timelapse_frame_source.h`), and each build compiles exactly one backend, which
also answers `player_backend_available()` and `probe_video()`:

| Backend | Builds | Decodes with |
|---|---|---|
| `FfmpegFrameSource` (`src/print/timelapse_frame_source_ffmpeg.cpp`) | every Makefile build | an `ffmpeg` child, stdout on a pipe; available when ffmpeg is on PATH |
| MediaCodec (`src/print/timelapse_frame_source_android.cpp`) | Android (`cmake/helix_app.cmake` filters the ffmpeg file out of every app build) | NDK `AMediaExtractor` + hardware `AMediaCodec` into an `AImageReader` (YUV_420_888), converted by `YuvConverter` (`include/timelapse_yuv.h`, lib/libyuv); available when the device has an H.264 decoder |

The rest of this section describes the ffmpeg backend; the MediaCodec one is under
"Android" below.

- **Probe** - `ffprobe` for size, frame rate and duration; ffmpeg's own stderr header when
  ffprobe is missing.
- **Decode** - `ffmpeg -ss <t> -i <file> -an -vf scale=WxH -pix_fmt <fmt> -f rawvideo -`, the
  size fitted to the screen with the video's aspect (`fit_frame()`), the format the display's
  own: `rgb565le` for a 16-bit display, `bgr24` for 24, `bgra` (LVGL XRGB8888) for 32. One
  thread for the decoder, the filters and the raw encoder: each defaults to one thread per
  core, every thread holding its own frames, which more than doubled ffmpeg's memory. A
  small `-probesize`/`-analyzeduration` (a local file's header says enough); never
  `-fflags nobuffer`, which ends an MP4 early. The child runs at nice 10 and dies with the
  app (`PR_SET_PDEATHSIG`). It starts through `helix::spawn_child()`
  (`include/system/child_process.h`), the one fork-and-exec the plugin installer's shell
  runs use too: signals blocked across the fork and reset in the child, every inherited fd
  above stderr closed.
- **Frames** - a worker thread cuts the stream into frames (`FrameAssembler`) and queues
  each in `FrameExchange` one frame period before it is due, stamped with its due time on
  the monotonic clock (`pace_frame()`). A main-thread timer looking every quarter period
  (`present_poll_ms()`, 4 to 10 ms) copies the newest due frame (`pick_due_frame()`) into
  one draw buffer and invalidates the image; it stops while paused. Neither side waits on
  the other: a UI more than a period late skips frames, and a full queue drops its oldest.
- **Controls** - tap toggles the bars, which hide after 3 s while playing; play/pause (pause
  stops reading, so ffmpeg blocks on the pipe); a scrub bar that seeks on release by
  replacing the child with one started at `-ss`; at the end the last frame stays with a
  replay button.
- **Seeks** - every seek starts a new decode run with a higher generation. The exchange
  discards frames from older runs (`begin_generation()`), and the overlay ignores an end
  report from one, so a run that ended just as a seek landed cannot leave the player on
  its Replay screen.
- **Lifetime** - leaving the overlay, destroying it and seeking each kill and reap the child
  (`terminate_and_reap()`); the worker is joined before the decoder goes away.

Measured on the desktop mock (headless SDL, XRGB8888), 20 s testsrc clips at 30 fps, on a
32-thread host running other builds (load average 18 to 46):

| Clip | Screen | Decoded at | Added RSS | Main thread | Whole app | ffmpeg CPU | ffmpeg peak RSS | Dropped of 600 |
|---|---|---|---|---|---|---|---|---|
| 1280x720 H.264 | 800x480 | 800x450 | ~12 MB | 3.2% | 6.1% | 9.7% | 80 MB | 1 |
| 640x480 H.264 | 800x480 | 640x480 | ~10 MB | 2.4% | 4.6% | 3.4% | 71 MB | 1 |
| 1280x720 H.264 | 480x272 | 480x270 | ~6 MB | 2.2% | 3.8% | 7.1% | 69 MB | 1 |
| 640x480 H.264 | 480x272 | 362x272 | ~5 MB | 2.2% | 3.6% | 3.6% | 61 MB | 1 |

CPU is percent of one core on a desktop x86 host; a printer's board costs several times
more. ffmpeg's peak RSS includes about 50 MB that this host's ffmpeg maps for its libraries
before decoding anything; with the threads defaulted, the 1280x720 decode peaked at 125 MB
on 32 cores and 86 MB on 4. The stats line at close puts every frame in one bucket: shown,
skipped or pushed out because the UI was late, pushed out because the decoder ran ahead,
or discarded unshown at a seek or close.

#### Android

Moonraker is always remote from a tablet, so a tap downloads the video first and the
MediaCodec backend decodes the local copy (`AMediaExtractor_setDataSourceFd`):

- **Probe** - width, height and duration from the video track's `MediaFormat`; the frame
  rate from `frame-rate`, else the track's sample count over its duration, else 30.
- **Decode** - a hardware decoder for the track's MIME type (H.264, H.265, MJPEG: whatever
  the device has). It first renders into an `AImageReader` surface in `YUV_420_888`, tried
  with 16 images and GPU-sampled usage (`AImageReader_newWithUsage`, API 26 and up), then
  CPU-only, then 24 images. A decoder that allocates no surface buffers (MediaTek OMX on
  the Fire tablets) falls back to its own output buffers in `COLOR_FormatYUV420Flexible`:
  the layout comes from the output format's `color-format`, `stride`, `slice-height` and
  `crop-*` keys, planar I420 and NV12 are read, and a vendor layout ends the video in the
  failed state. A crop that does not fit the buffer is ignored for the picture size. One
  frame is rendered at a time; the next waits until it is taken. A file whose codec the
  device cannot decode fails at open, and the player shows its failed state.
- **Start cache** - the output that started is remembered per MIME type for the process,
  so later opens and every seek start the same way at once. If the remembered way fails
  (the codec is busy elsewhere), the search runs again from the top.
- **Convert** - `YuvConverter` crops to the image's crop rect, splits interleaved chroma
  (NV12/NV21), scales to the fitted size and packs the display's layout, choosing BT.601
  or BT.709 from the decoder's `color-standard`/`color-range`, else from the height.
- **Seek** - `AMediaExtractor_seekTo(PREVIOUS_SYNC)`, then the frames before the target are
  decoded and released unrendered.
- **Pause** - the worker stops asking for frames. A decoder is declared stalled after 5 s
  without output, counted only over time spent inside `next_frame()` (`StallWatch`), so a
  pause of any length resumes where it stopped.

The phone URL points at this screen, not at Moonraker: a phone Moonraker does not trust gets a 401 from Moonraker's own file URL, and Moonraker has no credential a QR code could carry (its one-shot tokens last 5 s and are bound to the requester's IP). `TimelapseVideosOverlay::phone_share_url()` starts a `LanVideoShare` (`include/timelapse_stream_server.h`): the stream server bound to the screen's LAN IPv4, reading the file by range with the screen's own credentials.

- **Who may fetch:** anyone on the LAN holding the URL; its path is a 128-bit random token, shown only on screen.
- **What it serves:** that one file, GET or HEAD, by range. No CORS headers.
- **DNS rebinding:** a Host other than the exact `<LAN IP>:<port>` gets a 403.
- **Limits:** the stream server's request-head size and deadline, 4 connections at once.
- **Lifetime:** it stops listening after 10 minutes with no connection open, when another video is offered, or when the overlay goes.

With no LAN address, or a share that cannot bind, the URL falls back to Moonraker's own from `phone_video_url()` (`src/print/timelapse_thumbnailer.cpp#phone_video_url`): `<http base>/server/files/timelapse/<file>`, percent-encoded, a loopback base swapped for the screen's LAN IPv4. With neither, the tap falls to the toast.

**Thread safety:**
- `TimelapseState` updates subjects on the main thread through its `AsyncLifetimeGuard`
- The overlays' replies go through lifetime tokens

### Timelapse Thumbnailer

`include/timelapse_thumbnailer.h` (namespace `helix::timelapse`, implemented in `src/print/timelapse_thumbnailer.cpp`) provides utility functions:

| Function | Purpose |
|----------|---------|
| `find_companion_thumbnail(video, listing)` | The preview beside a video: moonraker-timelapse's `video.jpg`, else `video.thumb.jpg` |
| `ffmpeg_extract_args(input, output)` | Builds ffmpeg command to extract first frame as JPEG |
| `ffmpeg_lean_input_args()` / `ffmpeg_lean_output_args()` | The one-thread, small-probe options every viewer ffmpeg (thumbnails and the player) runs with |
| `is_video_file(filename)` | Checks for `.mp4`, `.mkv`, `.avi` extensions |

Local vs remote playback is decided by the `moonraker_is_remote` subject
(`PrinterState::is_moonraker_remote()`) - the live websocket endpoint's verdict -
not by a hostname check in the thumbnailer.

---

## File Map

| File | Purpose |
|------|---------|
| `include/ui_overlay_timelapse_install.h` | Install wizard overlay class |
| `src/ui/print/ui_overlay_timelapse_install.cpp` | Wizard step implementation |
| `ui_xml/timelapse_install_overlay.xml` | Install wizard layout (step progress, SSH instructions, action button) |
| `include/timelapse_local_installer.h` | Local install decision and recipe, snapshot pin, macro setup decision |
| `include/ui_timelapse_macro_card.h`, `ui_xml/components/timelapse_macro_card.xml` | The card that gets the plugin's Klipper macros loaded |
| `include/ui_overlay_timelapse_settings.h` | Settings overlay class |
| `src/ui/print/ui_overlay_timelapse_settings.cpp` | Settings fetch/save, event handlers |
| `ui_xml/timelapse_settings_overlay.xml` | Settings layout (toggles, dropdowns) |
| `include/ui_print_light_timelapse.h` | Print status light + timelapse button helper |
| `src/ui/print/ui_print_light_timelapse.cpp` | Toggle handlers, subject management |
| `include/timelapse_recorder.h` | Recorder interface, plugin and firmware recorders, `set_recording()`, `note_start_choice()` |
| `include/printer_timelapse_state.h` | Recorder inputs and the `timelapse_*` subjects |
| `include/timelapse_choice_keeper.h` | Restores the choice on a firmware that clears it after each print |
| `include/printer_capabilities_state.h` | `printer_has_timelapse` subject |
| `src/printer/printer_capabilities_state.cpp` | Capability-gated setter (`printer_has_timelapse`) |
| `include/printer_discovery.h` | `has_timelapse()` detection from Moonraker objects |
| `include/moonraker_types.h` | `TimelapseSettings` struct |
| `src/api/moonraker_timelapse_api.cpp` | HTTP API methods for timelapse |
| `src/api/moonraker_api_controls.cpp` | Contains `restart_moonraker()` |
| `tests/unit/test_timelapse_install.cpp` | Config parsing tests |
| `include/timelapse_frame_check.h` | File-head frame-call check for the print-start gate |
| `src/rendering/timelapse_frame_check.cpp` | Its implementation |
| `include/ui_print_gate_choice_modal.h` | Four-button print-start gate dialog |
| `tests/unit/test_timelapse_state.cpp` | Frame check, gate decision and Hyperlapse restore latch tests |
| `include/printer_pending_restore.h` | Per-printer store for a setting the app owes back (Hyperlapse switch-back, U1 runout switch) |
| `tests/unit/test_timelapse_mode_restore.cpp` | Owed settings: restart mid-print, user's own changes, in-session switch and switch-back, failed start, ordering |
| `tests/unit/test_timelapse_gate_choice.cpp` | The choice dialog's close semantics and the controller's handling of its buttons |
| `ui_xml/advanced_panel.xml` | Setup row (shown when nothing records) |
| `include/timelapse_state.h` | TimelapseState singleton class |
| `src/printer/timelapse_state.cpp` | Event dispatch, subject management, render notifications |
| `tests/unit/test_timelapse_state.cpp` | Unit tests for TimelapseState event handling and notifications |
| `include/ui_overlay_timelapse_videos.h` | Video browser overlay class |
| `src/ui/print/ui_overlay_timelapse_videos.cpp` | Video grid, thumbnails, playback, render controls |
| `ui_xml/timelapse_videos_overlay.xml` | Video browser layout (render section, grid, empty state) |
| `ui_xml/timelapse_video_card.xml` | Individual video card component (thumbnail, gradient, labels) |
| `include/timelapse_thumbnailer.h` | Thumbnail extraction and playback utilities |
| `src/print/timelapse_thumbnailer.cpp` | Utility function implementations |
| `tests/unit/test_timelapse_thumbnailer.cpp` | Phone URL tests |
| `include/timelapse_playback.h` | Open-action rule, probe parsing, ffmpeg arguments, frame math, pacing, frame assembly and handoff |
| `include/timelapse_player_decoder.h` | Worker thread that paces a FrameSource's frames into the player |
| `include/timelapse_frame_source.h` | The decoder seam and the build's backend functions |
| `src/print/timelapse_frame_source_ffmpeg.cpp` | ffmpeg child backend (every build but Android) |
| `src/print/timelapse_frame_source_android.cpp` | MediaCodec backend (Android) |
| `include/timelapse_yuv.h` | YUV 4:2:0 crop, matrix choice and conversion (libyuv) |
| `include/ui_overlay_timelapse_player.h` | The in-app player overlay |
| `ui_xml/timelapse_player_overlay.xml` | Player layout (frame, bars, scrub, E-stop) |
| `tests/unit/test_timelapse_playback.cpp` | Tests for the pure player rules |
| `tests/unit/test_timelapse_player_decoder.cpp` | Worker lifetime over a fake source (stop, seek, pause, end), and the ffmpeg child |
| `tests/unit/test_timelapse_yuv.cpp` | YUV crop, matrix, layouts and byte order |
| `include/display_format.h` | `format_short_date()` for smart date display |
| `src/settings/locale_formats.cpp` | `format_localized_short_date()` with 4 locale patterns |
