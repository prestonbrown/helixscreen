# Multi-Printer Dashboard (design)

Status: design approved in brainstorming 2026-12-11; not started. Mockups:
`2026-12-11-multi-printer-dashboard-mockups/` (open the `.html` files in a browser).

## Intent

People with several printers want to see all of them at a glance and jump to any one.
When HelixScreen has two or more printers configured, a dashboard shows one tile per
printer: online or offline, what it is doing, time left, and a camera picture. Tapping a
tile switches to that printer. It is most useful on large screens (tablets, TVs, Pi-driven
displays), where it can be the screen's resting view, but it must also work as a place
you visit on an ordinary 800x480 printer screen.

## Goals

- Every configured printer visible at once, with its state readable from across a room.
- Camera-first: a live frame where the printer's camera allows it.
- One tap to switch to a printer.
- Easy to reach: a navbar button, and optionally the screen to start on.
- Scales from 480x272 to 4K, and from 2 printers to a dozen or more.

## Non-goals

- **No actions from the dashboard.** No pause, cancel, heat or G-code on a printer you are
  not switched to. View and switch only.
- **No alerts from background printers.** A printer finishing or failing while you are on
  another one shows on its tile and nowhere else: no toast, no sound.
- **No live WebRTC video.** Decoding WebRTC is its own project (#2313); WebRTC
  cameras get snapshots here.
- **K-Touch (ESP32):** excluded entirely.

## Anti-goals (a failure even if it works)

- **Starving a printer.** The dashboard must never cost a printer more than its own camera
  configuration already does. A remote MJPEG viewer on the Snapmaker U1 measured about a
  third of its CPU and was followed by an MCU "Timer too close" shutdown during a print
  (2026-11-19). This is why cameras follow the printer's configured service and never open
  a raw MJPEG endpoint behind a WebRTC configuration.
- Tiles that reshuffle on their own, so a printer is never where you last saw it.
- A problem hidden off-screen.
- Touching the active printer's connection or the soft-restart switch flow.

## Settled decisions

| Topic | Decision |
|---|---|
| Tile style | Camera-first: the frame fills the tile; name, state and time left sit over it on a bottom gradient. No camera: the printer's picture (`printer_image`) instead. |
| Dense mode | A tiles/rows switch in the dashboard's corner, on every screen size. Rows are also chosen automatically when tiles would fall below the micro size. |
| How many fit | Dynamic with resolution: as many tiles as stay readable, roughly 4 at 480x320, 6 at 800x480, 8 at 1080p, 12 at 4K. Past that the grid scrolls vertically. |
| Order | The user's order (drag to reorder). A printer that needs attention (paused, error, runout, shutdown) pins to the top until it clears. Never re-sorted by time left. |
| Tap | Switches to that printer through `PrinterSwitchFlow` and lands on its home, keeping the existing confirmation when leaving a printer mid-print. |
| Reaching it | A dashboard button in the navbar, gated like the printer badge (`show_printer_switcher`). Plus "Start on: Home / Dashboard" under Display settings; with Dashboard chosen, waking from sleep also returns there. |
| Status source | A lightweight watch connection (`PrinterPeek`) per background printer. The active printer's tile reads `PrinterState`. |
| Cameras | Whatever the printer is configured for, through `helix::feed_for()` (`include/webcam_selection.h`): MJPEG-family services stream live; every other service (WebRTC, HLS, ipcamera) polls the printer's own `snapshot_url`, at the webcam entry's `target_fps` when it gives one. |

## Tile content by size

Tiles drop detail as they shrink and never drop name, state, or time left.

| Tier | Shows |
|---|---|
| XLARGE / XXLARGE (TV) | name, state pill, time left (largest text on the tile), percent, ETA clock, progress bar, file name, layer x/y, snapshot age |
| LARGE / MEDIUM | name, state pill, time left, percent, progress bar, snapshot age |
| SMALL / TINY | name with a colored state dot, time left |
| MICRO | name with dot, time left (or "Offline"); rows if this reads badly |

State colors use theme tokens: printing `primary`, paused/attention `warning` (also a
`warning` outline on the tile), error `danger`, complete `success`, idle `elevated_bg`,
offline dimmed. "You're here" marks the active printer with a `primary` outline. A
completed print shows how long ago it finished. An offline tile says when it was last
seen.

```
800x480, 6 printers (3x2):
+----+-----------------+-----------------+-----------------+
| ▦  | [cam]  3s  HERE | [cam]       4s  | [cam]       6s  |
| ⌂  | Voron 2.4  PRINT| Trident   PAUSED| V0.2      PRINT |
| ✣  | 1h 12m     63%  | Filament runout | 3h 05m    18%   |
| ◎  | ======-----     | ====------      | ==--------      |
| ⚙  +-----------------+-----------------+-----------------+
|    | [cam]           | [printer pic]   |       ⊘         |
|    | K1C    COMPLETE | AD5X      PRINT |   Ender 3 V3    |
|    | benchy  12m ago | 14m       88%   | Offline · 2h ago|
+----+-----------------+-----------------+-----------------+
```

Dense rows: one row per printer: thumbnail, name, state pill, progress bar, time left.
Eight rows fit at 800x480.

## Architecture

### PrinterPeek (status for printers you are not on)

One per configured printer other than the active one, owned by a `PrinterDashboard`
service (not by the panel: the panel can be closed while data keeps flowing, so reopening
it is instant).

- Its own `MoonrakerClient`, made the way `MoonrakerManager` makes the main one (in
  `--test`, a `MoonrakerClientMock` with its own persona). Concretes stay inside the
  network layer: `MoonrakerManager` (or a sibling factory in the same layer) hands out
  peek clients behind `IMoonrakerClient`.
- Subscribes only to `print_stats` (state, filename, print_duration, info.current_layer /
  total_layer), `virtual_sdcard` (progress, file_position), `display_status` (progress),
  `webhooks` (state, state_message), the configured extruder and bed heaters, and reads
  `server.webcams.list` once per connect. One `printer.objects.query` fills the snapshot
  on connect; after that, updates are pushed.
- Fetches the job's file metadata once per job for the slicer estimate.
- Time left comes from `PrintEtaEstimator` (`include/print_eta_estimator.h`), the same
  rule the active printer uses. Do not write a second estimate.
- State classification (printing, paused, needs attention, complete, error) comes from
  the existing mapping behind `PrintState` (`include/print_lifecycle_state.h`), extended
  if it lacks something, never re-implemented for tiles.
- Reconnects with backoff. Records `last_seen` (the wall-clock time of the last message)
  in config, so "last seen 2h ago" survives a restart.
- Publishes a plain per-printer status struct on the main thread through
  `helix::ui::queue_update()`. Tiles bind to per-tile subjects the service owns.

### Printer switch

On switch, the new active printer's peek is closed (its data now comes from `PrinterState`)
and a peek opens for the printer just left. Peeks for other printers are untouched. Adding
or deleting a printer adds or removes its peek. The peek lifecycle must not hook into
`PrinterSession::tear_down_printer_state()` in a way that runs it inside the teardown;
follow `PrinterSwitchFlow`'s rule that restarts run from a top-level timer tick.

### Cameras

- A tile reuses `CameraStream` and the frame handling in `src/ui/home/camera_view.cpp`
  (decode on the background thread, rotation and flip from the webcam config).
- Decode at tile size: libturbojpeg's scaled decode (1/2, 1/4, 1/8) to the nearest size at
  or above the tile.
- Streams run only while the dashboard is visible, and stop when it is hidden, when the
  screen sleeps, and for tiles scrolled out of view.
- `HELIX_HAS_CAMERA` builds only. Builds without it show printer pictures.
- No camera, camera disabled, or service down: printer picture, no error text on the tile.

### UI

- `DashboardPanel`: a root panel in `NavigationManager`. One XML file that branches on
  `ui_breakpoint` and the dashboard view subject, per `UI_CONTRIBUTOR_GUIDE.md`.
- `dashboard_tile` and `dashboard_row` components. Check `ui_xml/components/` for a card
  or camera component to extend before writing them (`.claude/rules/declarative-ui.md`).
- The grid uses the existing grid's `min_col_width` responsive token to pick column count.
- Navbar: a dashboard button gated on `show_printer_switcher`, like `nav_printer_badge`.
  A new glyph goes in `include/ui_icon_codepoints.h` plus `make regen-fonts`.
- Settings: `dashboard_view` (tiles/rows) and `start_screen` (home/dashboard), device-level
  (absolute paths, not `df()`). Tile order: device-level list of printer ids.
- All strings through the translation system, every locale.

## Constraints

- PrinterPeek is new WebSocket and threading code: MAJOR work, worktree, and a threading
  review (`helix-threading` skill). No LVGL off the main thread.
- Memory on small Linux devices (K1, AD5X): one extra websocket per printer, no camera.
  Measure RSS with 4 peeks on a K1-class device before calling it done.
- Credentials: a printer with `moonraker_api_key` needs it on its peek connection too.

## Testing

- Pure logic first, no LVGL: attention pinning plus user order; tile detail per tier;
  "last seen" formatting; peek status reduction from Moonraker payloads (including
  `webhooks` shutdown and an offline-to-online transition).
- PrinterPeek against `MoonrakerClientMock`: connect, subscribe, updates arrive on the
  main thread, a switch closes and opens the right peeks, a reconnect after a drop.
- Mock environment: `--test` with several printers gets a persona per printer (one
  printing, one paused, one complete, one offline) so the dashboard can be driven with
  `helix-screen ctl` and screenshotted.
- Screenshots at 800x480, 480x320, 480x272 and 1920x1080, tiles and rows.

## Left to the builder

- Exact tile spacing and font tokens per tier, within the table above.
- The persona set for mock peers.
- Whether `PrinterListOverlay` and the navbar switch menu also show peek state (connection
  dots for every printer): a natural follow-on, not part of this work.

## Follow-ups (not this work)

- Live WebRTC video in the app: #2313.
