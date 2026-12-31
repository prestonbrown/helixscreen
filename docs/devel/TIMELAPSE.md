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

## Graduation from Beta

Timelapse was initially a beta feature. As of v0.99, it is available to all users without enabling beta features. The `<beta_feature>` XML wrappers have been removed, and `PrinterCapabilitiesState` no longer gates timelapse behind `Config::is_beta_features_enabled()`.

---

## Plugin Detection

Detection happens during printer hardware discovery in `PrinterDiscovery`. Moonraker reports `timelapse` as a registered component when the plugin is loaded:

```
PrinterDiscovery::parse_objects() -> name == "timelapse" -> has_timelapse_ = true
```

This flows through:
1. `PrinterDiscovery::has_timelapse()` -- raw detection result
2. `PrinterCapabilitiesState::set_hardware()` -- gates behind beta, sets `printer_has_timelapse` subject
3. XML bindings react: timelapse settings row shown (plugin installed) or setup row shown (plugin missing + webcam present)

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

The Timelapse Videos row and `has_any_preprint_options` still read `printer_has_timelapse`.

**Writing.** Every switch calls `timelapse::set_recording()`, and a print start hands its toggle to `timelapse::note_start_choice()`. The plugin recorder posts the plugin's `enabled`. The firmware recorder keeps the choice per printer (`SettingsManager` `timelapse/choice`) and sends the database option's pre-start line when no print holds the machine; mid-print the choice waits for the next start, whose pre-start line carries it.

**A firmware that forgets.** The U1 clears `time_lapse_camera` when each print ends (`reset_print_info()`), so on its own a print another client starts would record nothing. `TimelapseChoiceKeeper` (`include/timelapse_choice_keeper.h`) sends `Recorder::restore_line()` after a job ends (one report inside 15 s counts as the reset) and on the first report after a connect, never while a job or HelixScreen's own print start holds the machine. Any other idle report is a change made elsewhere (the printer's screen, another client, another HelixScreen) and becomes the choice, so two screens settle on one value instead of fighting. A print start saves a choice only when its toggle moved off the default. The keeper also feeds the choice from `SettingsManager` into `PrinterState`, so a printer switch brings that printer's own.

---

## Install Wizard

`TimelapseInstallOverlay` is a 6-step wizard overlay opened from the "Setup Timelapse" row in the Advanced panel.

| Step | Action |
|------|--------|
| 1. Check webcam | `api->get_webcam_list()` -- abort if none found |
| 2. Check plugin | `api->get_timelapse_settings()` -- skip to done if already responding |
| 3. SSH instructions | Show git clone + make install commands; user taps "Check Again" |
| 4. Configure Moonraker | Download `moonraker.conf`, check/append `[timelapse]` + `[update_manager timelapse]` sections, upload. `[timelapse]` pins `snapshoturl` when the webcam's snapshot URL is relative and only a frontend port serves it (below) |
| 5. Restart Moonraker | `api->restart_moonraker()` with 15s disconnect suppression |
| 6. Verify | Re-query `get_timelapse_settings()` after 8s delay, update capability state on success |

**Snapshot URL.** The plugin fetches frames on the Moonraker host with wget and turns a relative `snapshot_url` into `http://localhost<path>`, port 80. A browser resolves the same path against the frontend's origin, so on a printer whose Fluidd or Mainsail sits on another port (4408, 4409) the camera shows in the browser while every frame fails. When Moonraker runs on this host, `helix::timelapse_snapshot_pin()` (`include/timelapse_local_installer.h`) probes the first webcam's relative URL on port 80 and then on `kTimelapseFrontendPorts`, and the wizard writes the first that serves an image as `snapshoturl`. The webcam entry stays relative, which keeps it right for browsers and for other hosts. The K2 installer pins the same URL into an existing `[timelapse]` section that has none (`_pin_timelapse_snapshot_url` in `scripts/lib/installer/camera.sh`), and uninstall takes it out.

Key patterns:
- **Alive guard**: `std::shared_ptr<bool>` captures prevent callbacks from touching destroyed overlay
- **Config modification**: `has_timelapse_section()` / `append_timelapse_config()` are pure static functions (public for testability, 23 unit tests)
- **Disconnect suppression**: `EmergencyStopOverlay::instance().suppress_recovery_dialog(15000)` prevents the disconnect modal during intentional Moonraker restart

---

## Settings UI

`TimelapseSettingsOverlay` provides configuration when the plugin is installed. Opened from the "Timelapse" row in Advanced panel (visible when `printer_has_timelapse == 1`).

| Setting | Options | API |
|---------|---------|-----|
| Enable Timelapse | Toggle | `enabled` param |
| Recording Mode | Layer Macro / Hyperlapse | `mode` param |
| Framerate | 15 / 24 / 30 / 60 fps | `output_framerate` param |
| Auto-render | Toggle | `autorender` param |

Settings are read via `GET /machine/timelapse/settings` and saved via `POST /machine/timelapse/settings?param=value` (query string format, not JSON body), one setting per control.

**Small hosts.** Where this app runs on the Moonraker host and that host has under 128 MB, auto-render is turned off once per printer, never during a job, and a switch-on stays (`include/timelapse_small_host.h`).

---

## Print Status Toggle

`PrintLightTimelapseControls` manages the timelapse toggle button on the print status panel. It:
- Shows a video/video-off icon via the `timelapse_button_icon` string subject, from `timelapse_enabled`
- Calls `timelapse::set_recording()` on click
- Is hidden unless `timelapse_mid_print` is 1, since a recorder that takes a change only at the next start cannot honor it during this print
- Uses `helix::ui::queue_update()` to marshal UI updates from API callback thread to LVGL thread

This class also manages the light button (LED toggle) -- they share the same helper since both appear as action buttons on the print status panel.

---

## Moonraker API Methods

All timelapse API methods are in `MoonrakerAPI` (declared in `moonraker_api.h`, implemented in `moonraker_timelapse_api.cpp`):

| Method | HTTP | Endpoint |
|--------|------|----------|
| `get_timelapse_settings()` | GET | `/machine/timelapse/settings` |
| `set_timelapse_value()` | POST | `/machine/timelapse/settings?key=value` |
| `set_timelapse_enabled()` | POST | `/machine/timelapse/settings?enabled=True/False` |
| `get_webcam_list()` | GET | `/server/webcams/list` |
| `restart_moonraker()` | POST | `/server/restart` |
| `render_timelapse()` | POST | `/machine/timelapse/render` |
| `save_timelapse_frames()` | POST | `/machine/timelapse/saveframes` |
| `get_last_frame_info()` | GET | `/machine/timelapse/lastframeinfo` |
| `list_files("timelapse")` | GET | `/server/files/list?root=timelapse` |
| `delete_file("timelapse/...")` | DELETE | `/server/files/timelapse/...` |

---

## Phase 2: Event Handling & Video Management

Phase 2 adds real-time timelapse event handling, render progress tracking, and video management to the settings overlay.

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

The moonraker-timelapse plugin emits `notify_timelapse_event` WebSocket notifications. HelixScreen subscribes to these in `application.cpp`:

```cpp
// On connect:
register_method_callback("notify_timelapse_event", "timelapse_handler", callback);

// On shutdown:
unregister_method_callback("notify_timelapse_event", "timelapse_handler");
```

`TimelapseState::handle_timelapse_event()` dispatches based on the `action` field:

- **`"newframe"`** -- increments `timelapse_frame_count` subject
- **`"render"`** -- updates `timelapse_render_status` and `timelapse_render_progress`; triggers toast notifications at 25% progress boundaries to avoid UI spam

### Render Progress Notifications

Render events produce user-visible toast notifications:

| Event | Notification |
|-------|-------------|
| Render starts (first progress event) | "Rendering timelapse..." |
| Render complete (`status == "success"`) | "Timelapse rendered successfully" |
| Render error (`status == "error"`) | "Timelapse render failed: {msg}" |

On render success, the frame count resets to 0 and the render section hides automatically.

### Video Management

The timelapse settings overlay (Phase 1) was extended with video management capabilities:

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
- **Responsive thumbnail grid** — cards auto-size to fit 2 rows on screen using `calculate_card_dimensions()` (same pattern as print file selection)
- **Companion thumbnails** — the preview moonraker-timelapse renders as `<name>.jpg` beside each video (`<name>.thumb.jpg` is also accepted), fetched from the `timelapse` root
- **Thumbnail caching** — uses the shared `ThumbnailCache` with `tl_` prefixed cache keys
- **Render controls** — frame count with capture info (filename + date), progress bar with inline status text, Render Now button
- **Video playback** - a tap plays the video in an external player where one can show, else hands it to a phone by QR code (see "What a tap does" below)
- **Delete with confirmation** — long-press card for delete option, confirmation dialog before removal
- **Generation-based stale rejection** — `nav_generation_` and `thumb_generation_` counters prevent stale async callbacks from modifying UI after navigation changes

**Playback arguments:**
| Player | Arguments |
|--------|-----------|
| `mpv` | `--fs --keep-open=no` |
| `ffplay` | `-autoexit -exitonmousedown -fs` |

**What a tap does.** `choose_video_open_action()` (`src/print/timelapse_thumbnailer.cpp#choose_video_open_action`) is the one rule every entry point follows: the library's card tap and a History job's timelapse (`helix::ui::open_timelapse_video()`) both go through `TimelapseVideosOverlay::open_video()`.

| Condition | `VideoOpenAction` | Result |
|-----------|-------------------|--------|
| An external player can show on this screen | `Play` | Launch mpv or ffplay fullscreen |
| No player that can show, and a phone URL exists | `PhoneQr` | "Watch on Your Phone" QR modal (`InfoQrModal`) of the video's Moonraker URL |
| Neither | `NoPlayerToast` | Warning toast: no video player on this printer |

An installed player counts only when the display can host another program's window: `external_player_can_show(player_installed, screen_hosts_windows)` (`src/print/timelapse_thumbnailer.cpp#external_player_can_show`), fed by `helix::ui::display_hosts_other_windows()` (`include/display_backend.h#display_hosts_other_windows`), which is true only for the SDL backend. mpv and ffplay open a window of their own; on DRM or the framebuffer HelixScreen holds the display, so a player there would draw nowhere and exit cleanly. Printer screens therefore always take the QR path, and a desktop SDL build with mpv or ffplay on `PATH` plays in place. `detect_playback_capability()` (`src/ui/ui_overlay_timelapse_videos.cpp#detect_playback_capability`) caches the answer once per process, and each card's badge, built with the grid from the same rule, says what a tap will do: a play icon, a QR icon, or none.

The phone URL comes from `phone_video_url()` (`src/print/timelapse_thumbnailer.cpp#phone_video_url`): `<http base>/server/files/timelapse/<file>`, percent-encoded. A loopback base (Moonraker reached as `localhost`) has its host swapped for the screen's LAN IPv4; with no LAN address the URL is empty and the tap falls to the toast.

A player that does launch is watched for `kPlayerWatchMs` (2 s). If it exits with a failure inside that window, `poll_player_watches()` offers the same QR modal with the exit reason in its message, so a broken player install still reaches a phone.

**Thread safety:**
- All subject updates via `helix::ui::queue_update()`
- `alive_` shared_ptr pattern prevents callbacks after overlay destruction
- `ScopedFreeze` on UpdateQueue during `clear_video_grid()` drain+destroy sequence

### Timelapse Thumbnailer

`TimelapseThumbnailer` (in `src/print/timelapse_thumbnailer.cpp`) provides utility functions:

| Function | Purpose |
|----------|---------|
| `cache_key(filename)` | Generates `tl_` prefixed hash key for thumbnail cache |
| `find_companion_thumbnail(video, listing)` | The preview beside a video: moonraker-timelapse's `video.jpg`, else `video.thumb.jpg` |
| `ffmpeg_extract_args(input, output)` | Builds ffmpeg command to extract first frame as JPEG |
| `is_video_file(filename)` | Checks for `.mp4`, `.mkv`, `.avi` extensions |
| `build_player_args(player, path)` | Builds player-specific argument list |
| `external_player_can_show(installed, hosts_windows)` | Whether an installed player can put a picture on this screen |
| `choose_video_open_action(can_play, phone_url)` | Play, phone QR, or toast for a tap |
| `phone_video_url(base, file, lan_ipv4)` | The URL a phone on the LAN downloads the video from |

Local vs remote playback is decided by the `moonraker_is_remote` subject
(`PrinterState::is_moonraker_remote()`) — the live websocket endpoint's verdict —
not by a hostname check in the thumbnailer.

---

## File Map

| File | Purpose |
|------|---------|
| `include/ui_overlay_timelapse_install.h` | Install wizard overlay class |
| `src/ui/ui_overlay_timelapse_install.cpp` | Wizard step implementation |
| `ui_xml/timelapse_install_overlay.xml` | Install wizard layout (step progress, SSH instructions, action button) |
| `include/ui_overlay_timelapse_settings.h` | Settings overlay class |
| `src/ui/ui_overlay_timelapse_settings.cpp` | Settings fetch/save, event handlers |
| `ui_xml/timelapse_settings_overlay.xml` | Settings layout (toggles, dropdowns) |
| `include/ui_print_light_timelapse.h` | Print status light + timelapse button helper |
| `src/ui/ui_print_light_timelapse.cpp` | Toggle handlers, subject management |
| `include/timelapse_recorder.h` | Recorder interface, plugin and firmware recorders, `set_recording()`, `note_start_choice()` |
| `include/printer_timelapse_state.h` | Recorder inputs and the `timelapse_*` subjects |
| `include/timelapse_choice_keeper.h` | Restores the choice on a firmware that clears it after each print |
| `include/printer_capabilities_state.h` | `printer_has_timelapse` subject |
| `src/printer/printer_capabilities_state.cpp` | Capability-gated setter (`printer_has_timelapse`) |
| `include/printer_discovery.h` | `has_timelapse()` detection from Moonraker objects |
| `include/moonraker_types.h` | `TimelapseSettings` struct |
| `src/api/moonraker_timelapse_api.cpp` | HTTP API methods for timelapse |
| `src/api/moonraker_api_controls.cpp` | Contains `restart_moonraker()` |
| `tests/unit/test_timelapse_install.cpp` | 23 tests for config parsing |
| `ui_xml/advanced_panel.xml` | Setup row (shown when nothing records) |
| `ui_xml/beta_feature.xml` | Beta feature wrapper component |
| `include/timelapse_state.h` | TimelapseState singleton class |
| `src/printer/timelapse_state.cpp` | Event dispatch, subject management, render notifications |
| `tests/unit/test_timelapse_state.cpp` | Unit tests for TimelapseState event handling and notifications |
| `include/ui_overlay_timelapse_videos.h` | Video browser overlay class |
| `src/ui/ui_overlay_timelapse_videos.cpp` | Video grid, thumbnails, playback, render controls |
| `ui_xml/timelapse_videos_overlay.xml` | Video browser layout (render section, grid, empty state) |
| `ui_xml/timelapse_video_card.xml` | Individual video card component (thumbnail, gradient, labels) |
| `include/timelapse_thumbnailer.h` | Thumbnail extraction and playback utilities |
| `src/print/timelapse_thumbnailer.cpp` | Utility function implementations |
| `tests/unit/test_timelapse_videos.cpp` | Playback argument construction tests |
| `include/ui_format_utils.h` | `format_short_date()` for smart date display |
| `src/ui/locale_formats.cpp` | `format_localized_short_date()` with 4 locale patterns |
| Archived timelapse design doc (no longer in-tree) | Future phases |
