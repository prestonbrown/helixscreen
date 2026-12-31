# Mock & Testing Environment Variables

Every variable that shapes the mock printer and its test harnesses: `--test` runs, replay,
mock AMS/printer personalities, forced-modal and demo-injection knobs. Audience: test writers
and CI — a device build reads almost none of them. Runtime, display, networking and logging
variables live in [ENVIRONMENT_VARIABLES.md](ENVIRONMENT_VARIABLES.md).

These variables control the mock printer simulation, useful for development and testing without a real printer.

A variable read as an on/off flag is on for `1`, `true`, `yes` or `on` (ASCII case-insensitive, surrounding whitespace ignored) and off for anything else, including `0`, `false`, `10` or an empty value (`include/env_knobs.h#env_truthy`).

### `HELIX_AMS_GATES`

Set the number of filament gates in the mock AMS (Automatic Material System).

| Property | Value |
|----------|-------|
| **Values** | `1` to `16` |
| **Default** | `4` |
| **File** | `src/core/environment_config.cpp` (surfaced via `src/application/application.cpp`) |

```bash
# Simulate 8-slot AMS
HELIX_AMS_GATES=8 ./build/bin/helix-screen --test

# Simulate 16-slot MMU
HELIX_AMS_GATES=16 ./build/bin/helix-screen --test
```

### `HELIX_MOCK_DISCOVERED_PRINTERS`

Under `--test`, gives the setup wizard's connection step and the Add Printer / Change Host page a discovery that finds three printers, one of each row shape: an mDNS printer advertising a model, a LAN-sweep find carrying Klipper's host name, and a bare address on a non-default port. Without it `--test` runs no discovery and the discovered-printers dropdown stays hidden.

| Property | Value |
|----------|-------|
| **Values** | on/off flag |
| **Default** | off |
| **File** | `include/mock_printer_discovery.h` (installed by `src/application/moonraker_manager.cpp`) |

```bash
HELIX_MOCK_DISCOVERED_PRINTERS=1 ./build/bin/helix-screen --test --wizard
```

### `HELIX_MOCK_DOOR_OPEN`

Makes every door-named `gcode_button` (`frontDoor`, `topDoor` on the Creator 5 personas, or one added with `HELIX_MOCK_OBJECTS="gcode_button door"`) report `RELEASED`, which a Door input reads as open. Without it door buttons report `PRESSED` (closed); every other button reports `RELEASED`.

| Property | Value |
|----------|-------|
| **Values** | any value (presence is what counts) |
| **Default** | unset (doors closed) |
| **File** | `src/mock/moonraker_client_mock.cpp` |

```bash
# Exercise the door-open print-start warning and the Inputs section of Settings > Sensors
HELIX_MOCK_PRINTER=creator5_zmod HELIX_MOCK_DOOR_OPEN=1 ./build/bin/helix-screen --test
```

### `HELIX_MOCK_WIFI_COUNTRY`

The regulatory country the mock WiFi radio reports at startup, standing in for one the device's own configuration set. With it unset the mock radio is in the world domain, so Network Settings shows the 5 GHz hint.

| Property | Value |
|----------|-------|
| **Values** | ISO 3166-1 alpha-2 code (`US`, `de`, ...); anything else reads as unset |
| **Default** | unset (world) |
| **File** | `src/network/wifi_backend_mock.cpp` |

```bash
# A radio the system already set to Germany: shown as current, left alone
HELIX_MOCK_WIFI_COUNTRY=DE ./build/bin/helix-screen --test
```

### `HELIX_MOCK_WIFI_DHCP_PENDING`

Makes a Wi-Fi join on the mock radio complete without an address, so the link stays joined with DHCP pending: Network Settings shows "Getting address…" on its IP row and the Settings root shows "Connected, getting address…". After 30 seconds both read "No address from the network".

| Property | Value |
|----------|-------|
| **Values** | `1` holds the address back; anything else assigns one |
| **Default** | unset |
| **File** | `src/network/wifi_backend_mock.cpp` |

```bash
# Join any secured mock network in Network Settings; it stays awaiting an address
HELIX_MOCK_WIFI_DHCP_PENDING=1 ./build/bin/helix-screen --test
```

### `HELIX_MOCK_ETHERNET_DOWN`

Starts the mock Ethernet with no link. The mock Ethernet is connected by default, and the Settings Connection row and the Home network tile prefer a wired connection, so without this variable they never show a Wi-Fi state under `--test`.

| Property | Value |
|----------|-------|
| **Values** | on: no link; off or unset: connected |
| **Default** | unset (connected) |
| **File** | `src/network/ethernet_backend.cpp` |

```bash
# The Settings Connection row and the Home network tile on Wi-Fi alone
HELIX_MOCK_ETHERNET_DOWN=1 HELIX_MOCK_WIFI_DHCP_PENDING=1 ./build/bin/helix-screen --test
```

### `HELIX_MOCK_IPV4_APPLY_FAIL`

Make every IPv4 apply on the mock Wi-Fi and Ethernet backends fail, so the IPv4 screen's failure path (Network Settings > IPv4 > Apply) can be driven under `--test`. The revert that follows fails too, which leaves the pending-revert record for the next start.

| Property | Value |
|----------|-------|
| **Values** | `1` fails every apply; anything else applies |
| **Default** | unset |
| **File** | `src/network/ipv4_config.cpp` |

```bash
HELIX_MOCK_IPV4_APPLY_FAIL=1 ./build/bin/helix-screen --test
```

### `HELIX_MOCK_REMOTE_THUMBS`

Make the mock advertise Moonraker-relative thumbnail paths and fetch them over real HTTP, so `--test` exercises the cold-fetch pipeline instead of short-cutting it.

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` enables; anything else leaves it off |
| **Default** | unset (thumbnails resolve from local files) |
| **File** | `src/mock/moonraker_client_mock_files.cpp` (advertised path), `src/mock/moonraker_api_mock.cpp` (delegates to the real transfer API), served by `src/mock/mock_http_file_server.cpp` |

By default the mock advertises a local cache path and `MoonrakerFileTransferAPIMock` copies the file, so download → decode → prescale → evict never runs under `--test`. That is fast and right for normal mock use, but it made the pipeline implicated by debug bundle `6F3QJLFG` unreachable without a printer (prestonbrown/helixscreen#960). With this set, paths become `.thumbs/<name>-300x300.png`, the mock delegates to the real `MoonrakerFileTransferAPI`, and `MockHttpFileServer` answers on a loopback port — so the real HTTP client, HttpExecutor workers and stb_image decode all run.

Pair with `HELIX_THUMB_CACHE_MAX_MB` to make eviction fire too.

```bash
HELIX_MOCK_REMOTE_THUMBS=1 ./build/bin/helix-screen --test -vv
```

### `HELIX_THUMB_CACHE_MAX_MB`

Force a hard ceiling on the thumbnail cache so eviction is reachable on demand.

| Property | Value |
|----------|-------|
| **Values** | Positive integer (MB) |
| **Default** | unset (config `/cache/thumbnail_max_mb`, default 20 MB) |
| **File** | `src/print/thumbnail_cache.cpp` (`ThumbnailCache` constructor) |

Applied **after** `calculate_dynamic_max_size()` and deliberately not through it: that function clamps its result up to `kMinCacheSize` (5 MB), so a small value fed in via config gets raised straight back and eviction still never fires. Setting it below the cache's real usage (~1.7 MB for the mock's file list) makes eviction run every pass.

```bash
# Cold fetch with eviction live — the decode-vs-evict interaction from #960
HELIX_MOCK_REMOTE_THUMBS=1 HELIX_THUMB_CACHE_MAX_MB=1 \
  HELIX_CACHE_DIR=/tmp/ht ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_EXTRUDE_REALTIME`

Answer a script that extrudes and waits for it (`G1 E10 F60` then `M400`) after the time the move takes, instead of at once.

| Property | Value |
|----------|-------|
| **Values** | set to anything (presence only) |
| **Default** | unset (every extrusion is answered at once) |
| **File** | `src/mock/moonraker_client_mock_print.cpp` |

For screens that show an extrusion running, such as Calibration > Rotation distance.

```bash
HELIX_MOCK_AMS=none HELIX_MOCK_EXTRUDE_REALTIME=1 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_GCODE_SERVE`

Serve a real file's bytes from `MockHttpFileServer` instead of the tiny synthesised gcode header, reproducing big-file flows end to end at any size.

| Property | Value |
|----------|-------|
| **Values** | path to a gcode file readable by the app |
| **Default** | unset (`.gcode` requests get a synthesised thumbnail-bearing header) |
| **File** | `src/mock/mock_http_file_server.cpp` |

With this set, every `.gcode` request the mock server receives returns the named file's bytes, so the whole-file preview download and the byte-range reads the tail/footer scanners issue run against a realistically sized payload. The server starts with every `--test` mock run; pair with `HELIX_MOCK_REMOTE_THUMBS=1` to route the file fetches over real HTTP as the #1706 repro does. Range headers are honoured per `apply_range`, subject to `HELIX_MOCK_RANGE_IGNORE`.

```bash
HELIX_MOCK_REMOTE_THUMBS=1 HELIX_MOCK_GCODE_SERVE=/tmp/huge.gcode \
  ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_TIMELAPSE_SERVE`

Serve a real video's bytes from `MockHttpFileServer` for every timelapse video the app asks for, so the remote player's streaming path runs against a realistically long recording.

| Property | Value |
|----------|-------|
| **Values** | path to an MP4 readable by the app |
| **Default** | unset (`/server/files/timelapse/<name>` serves `assets/test_timelapse/<name>`) |
| **File** | `src/mock/mock_http_file_server.cpp` |

With `HELIX_MOCK_REMOTE_PRINTER=1` the timelapse library treats the mock as another host and streams a tapped video by HTTP range from this server. A file written without `+faststart` keeps its index at the end, the layout a recorder produces. Range headers are honoured per `apply_range`; with `HELIX_MOCK_RANGE_IGNORE` set the stream cannot seek and the library downloads the video instead.

```bash
HELIX_MOCK_REMOTE_PRINTER=1 HELIX_MOCK_TIMELAPSE_SERVE=/tmp/long_timelapse.mp4 \
  ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_RANGE_IGNORE`

Make the mock file server drop every `Range` header, answering `200` with the whole body: the behaviour of server forks that never implemented byte ranges.

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` enables; anything else leaves it off |
| **Default** | unset (ranges honoured: `206` slices, `416` for unsatisfiable) |
| **File** | `src/mock/mock_http_file_server.cpp` (`range_ignore_enabled`, applied in `apply_range`) |

This is the server half of the Qidi Q2 single-file freeze (prestonbrown/helixscreen#1706): a range-ignoring server turned the bounded thumbnail-header fetch into a whole-file download per list entry. Set it to reproduce that class of failure against the client-side clamps, which live in `download_file_partial` / `download_file_tail` (`src/api/moonraker_file_transfer_api.cpp`) and are pinned by `tests/unit/test_moonraker_transfer_range.cpp`.

```bash
HELIX_MOCK_REMOTE_THUMBS=1 HELIX_MOCK_RANGE_IGNORE=1 \
  HELIX_MOCK_FILE_COUNT=200 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_FILE_COUNT`

Pad the mock's file listing to N entries by cycling the built-in names, so list-scale paths (per-entry metadata fetches, sort, scroll) run against a big list without shipping big files.

| Property | Value |
|----------|-------|
| **Values** | positive integer |
| **Default** | unset (the handful of built-in mock files) |
| **File** | `src/mock/moonraker_client_mock_files.cpp` |

Padded entries reuse the built-in filenames in rotation, so they carry the same thumbnails and metadata; the point is the count, not the variety. Pair with `HELIX_MOCK_RANGE_IGNORE` and `HELIX_MOCK_REMOTE_THUMBS` to make each entry's metadata fetch a whole-file download, the #1706 shape at full scale.

### `HELIX_MOCK_MACRO_COUNT`

Add N macros (`MOCK_MACRO_000` onward) to the mock printer, every third with a description long enough to wrap, so the Macros panel's virtual list runs against a long list of rows of mixed height.

| Property | Value |
|----------|-------|
| **Values** | positive integer |
| **Default** | unset (the built-in mock macros only) |
| **File** | `src/mock/moonraker_client_mock_objects.cpp` (`helix::sim::mock_padded_macro_names`) |

```bash
HELIX_MOCK_MACRO_COUNT=130 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_MATERIAL_ZOFFSET`

A printer with a per-material Z offset table (prestonbrown/helixscreen#2142, [MATERIAL_Z_OFFSET.md](MATERIAL_Z_OFFSET.md)). `start_print_vars` adds a K2-style `[gcode_macro _START_PRINT_VARS]` (PLA 0, PETG 0.04, ABS -0.02, ASA 0, DEFAULT 0) defined in a mock `overrides.cfg` that `printer.cfg` includes, so a Save edits that file. `helix_macro` adds HelixScreen's `HELIX_MATERIAL_OFFSET` and `_HELIX_MATERIAL_PA` with `[save_variables]` (PLA 0.02, PETG 0.06, DEFAULT 0), so the pressure advance tuners offer Save for <material>; the mock accepts the `helix_pa_*` writes and applies none. Every mock print start applies the file's first filament's offset as the start macro would, preferring the material the screen passed in `_HELIX_MATERIAL.next` on the helper-macro printer. Turn the feature on in Settings > Printing > Z Offset by Material.

| Property | Value |
|----------|-------|
| **Values** | `start_print_vars`, `helix_macro` |
| **Default** | unset (no table) |
| **File** | `src/mock/moonraker_client_mock_material_zoffset.cpp` |

```bash
# Save a babystep made during a print into the PLA entry, through SAVE_VARIABLE
HELIX_MOCK_MATERIAL_ZOFFSET=helix_macro ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_METADATA_404`

Make `server.files.metadata` and `server.files.metascan` fail with a 404, as Moonraker forks without the metadata component do.

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` enables; anything else leaves it off |
| **Default** | unset (metadata answers normally) |
| **File** | `src/mock/moonraker_client_mock_files.cpp` |

With metadata unavailable, the UI falls back to reading thumbnails and layer counts straight out of the gcode file, which is the per-file path that #1706 froze. This knob forces that fallback without needing a metadata-less server.

### `HELIX_MOCK_FORCE_LOGINS`

Make `server.connection.identify` fail with `401 Unauthorized`, as a Moonraker with `force_logins` does for a client whose credential it does not accept.

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` enables; anything else leaves it off |
| **Default** | unset (identify succeeds) |
| **File** | `src/mock/moonraker_client_mock_server.cpp` |

Discovery stops at the refused identify and the app shows its one Login Required message, with the button that opens the API key field.

```bash
HELIX_MOCK_FORCE_LOGINS=1 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_GCODE_DIR`

Add a local directory to the mock printer's gcodes root for the whole run, beside `assets/test_gcodes`: listings, metadata and every transfer see its files.

| Property | Value |
|----------|-------|
| **Values** | path to a directory |
| **Default** | unset (`assets/test_gcodes` alone) |
| **File** | `include/mock_planted_gcodes.h` |

How a `--test` run gets a sliced `.gcode.3mf` onto the print-select screen without adding it to the shared test directory. What the run uploads (a staged copy of a print) is written there too, so it lists, sizes and downloads back as on a printer.

### `HELIX_MOCK_SCRATCH_DIR`

Where the mock printer writes the files a real Klipper host leaves in `/tmp`: resonance and shaper CSVs, the listening socket that stands in for klippy's, and uploads when no `HELIX_MOCK_GCODE_DIR` is planted. `helix-tests` sets it to its per-run sandbox under `/tmp/helix-test-sandboxes/<pid>/`, so a run leaves none of them in `/tmp`.

| Property | Value |
|----------|-------|
| **Values** | path to an existing directory |
| **Default** | unset (`/tmp`; uploads go to the system temp directory) |
| **File** | `include/mock_planted_gcodes.h` |

### `HELIX_MOCK_HELIX_PLUGIN_LINK_DIR`

The `symlink_dir` the mock's `server.helix.status` reports with `HELIX_MOCK_HELIX_PLUGIN=1`: where the plugin links a modified print. A visible name (`helix_print`) is how a plugin installed on a printer whose Klipper skips dot-directories answers, and the app then stages its copies visibly too.

| Property | Value |
|----------|-------|
| **Values** | a directory name |
| **Default** | `.helix_print` |
| **File** | `src/mock/moonraker_client_mock_server.cpp` |

### `HELIX_MOCK_3MF_METADATA`

Make the mock report metadata for `.3mf` files, as a printer that reads `.3mf` archives itself does. By default the mock answers a `.3mf`'s metadata and metascan with a 404, as a stock Moonraker does, and print select reads the archive instead and prints a plate as extracted G-code.

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` enables |
| **Default** | unset (`.3mf` metadata 404s) |
| **File** | `src/mock/moonraker_client_mock_files.cpp` |

### `HELIX_MOCK_3MF_PLATES`

Make the mock a Moonraker that starts the plate a print start names: a `.3mf`'s metadata reports it (as `HELIX_MOCK_3MF_METADATA` does) and lists the archive's sliced plates (`sliced_plates`, read from its central directory) and the plate it describes (`plate_index`, the first). Print select then shows the plate stepper and starts the shown plate as the archive with `plateindex`, which `printer.print.start` logs beside `tools`.

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` enables |
| **Default** | unset |
| **File** | `src/mock/moonraker_client_mock_files.cpp` |

### `HELIX_MOCK_3MF_CONVERSIONS`

Serve a JSON file as the result of `server.helix.3mf_conversions`, the printer-side `.3mf` converter's provenance (`{"conversions":[{"source", "source_mtime", "source_size", "plate", "output", "state", ...}]}`). Unset, the method is not found, as on a printer without the converter.

| Property | Value |
|----------|-------|
| **Values** | path to a JSON file |
| **Default** | unset (no converter) |
| **File** | `src/mock/moonraker_client_mock_files.cpp` |

### `HELIX_MOCK_CONFIG_DIR`

Serve the mock printer's Klipper config root from a local directory, and write every config save back into it, so a `--test` run's Save edits files you can read afterwards.

A Klipper restart re-reads `[extruder]` from the file last written, so `nozzle_diameter` follows the config. Config backups and restores copy files inside the directory; the backups stay there as `.helix_backups/`.

| Property | Value |
|----------|-------|
| **Values** | path to a directory (each file under it is served as `config/<relative path>`) |
| **Default** | unset (the config root is empty unless a mock printer injects files) |
| **File** | `src/mock/moonraker_api_mock.cpp` (`MoonrakerAPIMock`, `MoonrakerFileTransferAPIMock::upload_file`) |

Put a `printer.cfg` (with its includes) in the directory, and the config editor reads, backs up and rewrites it as it would on a printer.

```bash
HELIX_MOCK_CONFIG_DIR=/tmp/mock-config ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_RESTART_KEEPS_OLD_VALUES`

A mock Klipper restart ignores the config files written since the last one and reports the values it had, so a restart-checked save (nozzle size, probe) fails its check and the edit is undone.

| Property | Value |
|----------|-------|
| **Values** | `1` on |
| **Default** | unset |
| **File** | `src/mock/moonraker_client_mock_discovery.cpp` (`apply_written_config`) |

### `HELIX_MOCK_PLUGINS_DIR`

Serve the `config/helixscreen/plugins/` folder of the mock printer from a local directory, so a `--test` run lists and downloads plugins exactly like a printer would.

| Property | Value |
|----------|-------|
| **Values** | path to a directory (each `<dir>/<id>/<file>` is served as `config/helixscreen/plugins/<id>/<file>`) |
| **Default** | unset (the config root holds only injected files; plugin downloads are not served) |
| **File** | `src/mock/moonraker_api_mock.cpp` (`MoonrakerFileAPIMock::list_files`, `MoonrakerFileTransferAPIMock::lookup_config_root`) |

Every regular file under the directory is listed in the config root under the plugin prefix, with real size and mtime, and downloads (both the partial and the to-path forms) return the fixture bytes. Point it at `tests/fixtures/plugins` or your own plugin folder to exercise the plugin sync pipeline end to end without a printer:

```bash
HELIX_MOCK_PLUGINS_DIR=tests/fixtures/plugins ./build/bin/helix-screen --test -vv
```

The mock answers `printer.objects.subscribe` itself, without the real discovery sequence, so a
`--test` run never exercises the subscription merge that folds plugin objects into the app's
union subscription; that path is covered by the real-sequence unit tests (the `[subscription]`
tag).

### `HELIX_MOCK_DISPLAY_MESSAGE`

Start the mock printer with a `display_status.message` (M117) already set, as a printer whose macros left one before the screen connected. It counts as a sent M117: it shows until the next M117 replaces it or a bare `M117` clears it, and it takes precedence over the print-start chatter. Without it, an idle mock publishes no message, and a print's preheat publishes what a typical `PRINT_START` macro shows for each step ("Homing...", "Heating bed...", "Heating nozzle...", "Leveling Gantry...", "Calibrating bed mesh...", "Purging nozzle"; `MoonrakerClientMock::print_start_display_message`).

| Property | Value |
|----------|-------|
| **Values** | any text; empty sets nothing |
| **Default** | unset (no message while idle) |
| **File** | `src/mock/moonraker_client_mock.cpp` |

```bash
HELIX_MOCK_DISPLAY_MESSAGE="Nozzle wiped, ready" ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_KLIPPY_ERROR`

Start with Klipper already refusing to run, as on a `printer.cfg` it cannot load: Klippy reports `error` with this text as its `state_message` from the first connect. Discovery stops at its Klippy gate, the client polls `printer.info` for the state and reason, and Home opens on the recovery dialog (a message the error wording table knows gets its summary as the title and its cause and fix above Klipper's text). Restart Klipper or Firmware Restart brings the mock up as usual.

| Property | Value |
|----------|-------|
| **Values** | the `state_message` text; empty sets nothing |
| **Default** | unset (Klippy ready) |
| **File** | `src/mock/moonraker_client_mock.cpp` |

```bash
HELIX_MOCK_KLIPPY_ERROR="Option 'preload_length' in section 'filament_feed left' must have maximum of 1500.0" ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_AUTO_PRINT`

Boot the mock printer straight into an active print so print-gated features can be exercised under `--test` without manually driving a print-start flow.

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` enables; anything else leaves it off |
| **Default** | unset (no auto-print) |
| **File** | `src/application/moonraker_manager.cpp` (sets `mock_auto_start_print`); consumed in `src/mock/moonraker_client_mock.cpp` |

The simulated print start runs a motors-sync motor sync after homing only when the printer reports the `motors_sync` object:

```bash
# AWD printer: the print start shows the Motor sync step
HELIX_MOCK_OBJECTS="motors_sync" HELIX_MOCK_AUTO_PRINT=1 ./build/bin/helix-screen --test --sim-speed 6 -vv
```

### `HELIX_MOCK_DASHBOARD_REAL`

Keep the mock printer but let the Printers dashboard watch the configured printers over real connections. The watch connections subscribe and read only, so a real printer's state and settings are untouched; the mock stands in for the active printer, which would publish its own state if it were real.

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` enables; anything else leaves it off |
| **Default** | unset (each dashboard printer is a mock: printing, paused, idle or unreachable by its position) |
| **File** | `src/application/moonraker_manager.cpp` (`create_watch_client`) |

```bash
HELIX_MOCK_DASHBOARD_REAL=1 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_REPLAY`

Replay a captured print-start sequence through the mock client's real dispatch paths (`notify_gcode_response`, `notify_status_update`) so the full observer chain — manager wiring, MoonrakerAPI callbacks, collector — runs against real data with no printer attached. Pair with `HELIX_MOCK_PRINTER=k1` (the K1C capture's persona) and `--sim-speed` to fast-forward: a 386s capture replays in ~7s at `--sim-speed 60`.

| Property | Value |
|----------|-------|
| **Values** | path to a replay script JSON (see `tests/fixtures/k1c_flowrate_replay.json`, or `tests/fixtures/voron_trident_afc_replay.json` for a macro-driven Klipper printer whose phases arrive as `display_status` narration) |
| **Default** | unset (no replay) |
| **File** | `src/application/moonraker_manager.cpp` (env read); `src/mock/moonraker_client_mock.cpp` (`arm_event_replay`) |
| **Generating** | `scripts/extract_mock_replay.py` — extracts a script from a klippy.log + app log capture pair |

When set truthy, the mock calls its normal `start_print_internal()` on connect (the same path `--print-status` uses), so `print_stats.state` becomes `printing`. Uses `--gcode-file` if given, otherwise the default test gcode. Useful for exercising any UI that depends on an active print.

```bash
HELIX_MOCK_AUTO_PRINT=1 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_REMOTE_PRINTER`

**Remote-screen simulation:** Forces the `moonraker_is_remote` subject to 1 in `--test` runs.

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` enables; anything else leaves it off |
| **Default** | unset (verdict derived from the live websocket endpoint) |
| **File** | `include/runtime_config.h` (`should_mock_remote_printer()`); consumed in `src/application/moonraker_manager.cpp` |

The mock client connects over loopback, which always reads as same-host — this flag makes remote-gated UI (print-status camera button, remote video playback paths) appear and behave as if HelixScreen were a remote screen.

```bash
HELIX_MOCK_REMOTE_PRINTER=1 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_MAKER_HOST`

**Maker section:** Settings > System shows what a maker's firmware offers, as if HelixScreen ran on that board.

| Property | Value |
|----------|-------|
| **Values** | A board key: `k1` (Creality) or `snapmaker-u1`; any other shows no section |
| **Default** | unset (the real host, which offers nothing on a dev machine) |
| **File** | `include/runtime_config.h` (`mock_maker_host()`); consumed in `src/settings/maker_settings.cpp#current_host` |

Nothing on your machine changes: the K1 switch takes two seconds and keeps its state in memory, and Restore Stock Screen shows its message without rebooting.

```bash
HELIX_MOCK_MAKER_HOST=k1 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_MOONRAKER_DOWN`

**Dead Moonraker:** the mock never connects and leaves the outage as the real client's 60 s escalation does (`FAILED`), and the outage monitor reads "no Moonraker process, port refused, booted an hour ago". About 30 s after start the "Moonraker Isn't Running" prompt shows.

| Property | Value |
|----------|-------|
| **Values** | `unsupported`: the restart check answers "no known way", so the prompt offers Reconnect only; any other value but `0`: the prompt offers Restart Moonraker |
| **Default** | unset (the mock Moonraker never dies) |
| **File** | `include/runtime_config.h` (`mock_moonraker_down()`); consumed in `src/mock/moonraker_client_mock.cpp` and `src/application/moonraker_manager.cpp#create_down_monitor` |

Nothing is executed: the restart script's runner is replaced, a restart takes a second and reports success, and the mock stays down, so the prompt comes back once the 120 s restart window ends. The remote variant (the host refused the port) is not simulated; `tests/unit/test_moonraker_down.cpp` covers it.

```bash
HELIX_MOCK_MOONRAKER_DOWN=1 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_HOME_LAYOUT`

**Published home layout:** Pre-seeds the mock Moonraker database's `helix-screen` / `home_layout` record, the one a printer's own screen publishes its home layout to.

| Property | Value |
|----------|-------|
| **Values** | Path to a JSON file holding the published payload (`schema`, `grid`, `main_page_index`, `pages`) |
| **Default** | unset (no layout published) |
| **File** | `src/mock/moonraker_client_mock.cpp` (constructor); payload shape in `include/home_layout_share.h` |

Pair it with `HELIX_MOCK_REMOTE_PRINTER=1` and a fresh `HELIX_CONFIG_DIR` to watch a new remote client seed its home layout; an unreadable file logs a warning and publishes nothing.

```bash
HELIX_MOCK_REMOTE_PRINTER=1 HELIX_MOCK_HOME_LAYOUT=/tmp/layout.json ./build/bin/helix-screen --test -vv
```

### Simulated host uptime

The mock answers `machine.proc_stats` with a `system_uptime` counted in real seconds from its
construction, restarted by every simulated link drop (`disconnect()`), which stands in for the
printer's power going off. A calibration routine's power cycle (`docs/devel/CALIBRATION.md`
§ "Firmware Routines") checks that uptime, so a drop and reconnect completes it under `--test`.

### `HELIX_MOCK_CALIBRATION_HISTORY`

A JSON file holding the calibration history document (`helix-screen` / `calibration_history`,
`include/calibration_history_store.h`) the mock database starts with. A document with a
`resume` point opens the routine screen on "The printer is back" once the history loads, as a
restart after a routine's power cycle does.

```bash
echo '{"version":1,"steps":{},"resume":{"routine":"extruder_calibration","variant":0,"action":2}}' > /tmp/cal.json
HELIX_MOCK_PRINTER=k2 HELIX_MOCK_KALICO=1 HELIX_MOCK_CALIBRATION_HISTORY=/tmp/cal.json \
  ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_FEATURED_TIP`

**Featured tip:** Pre-seeds the mock Moonraker database's `helix-screen` / `featured_tip` record, the line a chat bot on the printer host (Print Handy) writes for the home tips widget. The widget shows it on its first check, `title` on the tile and `details` behind the tap.

| Property | Value |
|----------|-------|
| **Values** | Path to a JSON file holding the record (`id`, `title`, `details`, `source`, `posted_at`) |
| **Default** | unset (no featured line) |
| **File** | `src/mock/moonraker_client_mock.cpp` (constructor); record shape in `include/featured_tip.h` |

Leave `posted_at` out (or make it recent): a record older than ten minutes is skipped. An unreadable file logs a warning and seeds nothing.

```bash
echo '{"id":"demo","title":"You know what I would do with a million dollars? Two prints at the same time man.","details":"Lawrence in Office Space (1999).","source":"Print Handy"}' > /tmp/tip.json
HELIX_MOCK_FEATURED_TIP=/tmp/tip.json ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_PRINT_COST_RECORDS`

**Shared print cost records:** Pre-seeds the mock Moonraker database's `helix-screen` / `print_cost.<file>` records, the ones another program on the printer host writes so HelixScreen shows its cost of a print instead of computing one (prestonbrown/helixscreen#2132).

| Property | Value |
|----------|-------|
| **Values** | Path to a JSON object mapping a gcodes-relative file name to its record |
| **Default** | unset (no records) |
| **File** | `src/mock/moonraker_client_mock.cpp` (constructor); record shape and key in `include/print_cost.h` |

A record shows only when its `file_modified` matches the file's, so copy that from the file's metadata. The auto-print file is `assets/test_gcodes/3DBenchy.gcode`.

```bash
HELIX_MOCK_PRINT_COST_RECORDS=/tmp/cost.json HELIX_MOCK_AUTO_PRINT=1 ./build/bin/helix-screen --test -vv
```

#### Seeing the Adaptive Bed Mesh toggle

Adaptive bed mesh is a property of the **single** Bed Mesh pre-print option (on a
print file's detail view), not a separate row and not behind an active print.
When the printer's `pre_print_options.bed_mesh` entry declares an `adaptive_param`,
the firmware exposes `[exclude_object]`, and there is no custom
`calibration.bed_mesh_gcode` template, the one bed-mesh toggle is **relabeled**
from "Auto Bed Mesh" to **"Adaptive Bed Mesh"**. The default Voron 2.4 mock has
**no** pre-print options, so use the FlashForge AD5M mock (which ships
`pre_print_options` incl. `bed_mesh` with `adaptive_param: "ADAPTIVE"`, and is also
the load-cell-probe demo printer):

```bash
HELIX_MOCK_PRINTER=ad5m ./build/bin/helix-screen --test -vv
```

Then open a print file, tap a file to reach its detail view, and look in the
**PRINT OPTIONS** card: the bed-mesh row reads **"Adaptive Bed Mesh"**. Enabling
it makes the print-start emit `SKIP_LEVELING=0 ADAPTIVE=1` on the `START_PRINT`
invocation. On a non-adaptive printer the same row reads "Auto Bed Mesh" and
behaves exactly as before.

#### Seeing the Adaptive Bed Mesh toggle

Adaptive bed mesh is a property of the **single** Bed Mesh pre-print option (on a
print file's detail view), not a separate row and not behind an active print.
When the printer's `pre_print_options.bed_mesh` entry declares an `adaptive_param`,
the firmware exposes `[exclude_object]`, and there is no custom
`calibration.bed_mesh_gcode` template, the one bed-mesh toggle is **relabeled**
from "Auto Bed Mesh" to **"Adaptive Bed Mesh"**. The default Voron 2.4 mock has
**no** pre-print options, so use the FlashForge AD5M mock (which ships
`pre_print_options` incl. `bed_mesh` with `adaptive_param: "ADAPTIVE"`, and is also
the load-cell-probe demo printer):

```bash
HELIX_MOCK_PRINTER=ad5m ./build/bin/helix-screen --test -vv
```

Then open a print file, tap a file to reach its detail view, and look in the
**PRINT OPTIONS** card: the bed-mesh row reads **"Adaptive Bed Mesh"**. Enabling
it makes the print-start emit `SKIP_LEVELING=0 ADAPTIVE=1` on the `START_PRINT`
invocation. On a non-adaptive printer the same row reads "Auto Bed Mesh" and
behaves exactly as before.

### `HELIX_MOCK_TIMELAPSE`

Takes the moonraker-timelapse plugin away from the mock, so Advanced shows **Setup Timelapse** and its wizard reaches the install step. With the mock Moonraker on this host (the default), the wizard takes the local route: a simulated host answers its git, `install.sh --link-timelapse` and ffmpeg commands, and nothing runs on your machine. Its clone is a stub checkout in the `mock_timelapse_home` cache directory, never in your home. Linking the component makes the plugin answer, so the wizard finishes. With `HELIX_MOCK_REMOTE_PRINTER=1` it shows the SSH instructions instead, and Check Again keeps finding the plugin absent.

| Property | Value |
|----------|-------|
| **Values** | Comma-separated words. `absent` (no plugin, ffmpeg installed), `no-ffmpeg` (no ffmpeg, so the last screen shows the command that installs it), `helix-macros` (Klipper has HelixScreen's helper macros loaded and no `TIMELAPSE_TAKE_FRAME`, so the wizard's last screen and Timelapse Settings add the timelapse include to the mock's `helix_macros.cfg` and offer Restart Klipper; combines with either of the others) |
| **Default** | unset (plugin present) |
| **File** | `src/mock/timelapse_host_mock.cpp` |

```bash
HELIX_MOCK_TIMELAPSE=no-ffmpeg ./build/bin/helix-screen --test -vv             # local install, ffmpeg left to the user
HELIX_MOCK_TIMELAPSE=absent HELIX_MOCK_REMOTE_PRINTER=1 ./build/bin/helix-screen --test -vv   # SSH instructions
HELIX_MOCK_TIMELAPSE=absent,helix-macros ./build/bin/helix-screen --test -vv  # wizard ends on the Restart Klipper card
HELIX_MOCK_TIMELAPSE=helix-macros ./build/bin/helix-screen --test -vv         # Timelapse Settings shows the Restart Klipper card
```

### `HELIX_MOCK_WEBCAMS`

The webcam list the mock publishes at discovery, as `Name[:service]` entries
separated by commas. Unset, the mock presents one unnamed MJPEG feed, which is
what a printer with a single stock webcam looks like and leaves the camera
widget's **Source** picker with nothing to offer. A service other than an MJPEG
family (`mjpegstreamer`, `ustreamer`) makes that entry snapshot-only, exactly
as discovery treats a WebRTC or HLS camera on a real printer. Each entry gets
its own `/webcamN/` path so the `[CameraWidget] Stream started (camera='...')`
log line shows which one a view is streaming. The mock serves no frames, so the
widget stays on "Connecting Camera..." either way; the log line is the evidence.
`Name[:service]=URL` streams that entry from an absolute MJPEG URL instead, such
as a local test server, for a live view without a printer. For a service that is
not MJPEG the URL is the snapshot to poll.

```bash
# Two MJPEG cameras plus a WebRTC one: open the camera widget's gear icon in
# edit mode and the Source row lists Nozzle, Bed and Chamber ("Snapshot only")
HELIX_MOCK_WEBCAMS="Nozzle,Bed,Chamber:webrtc-go2rtc" ./build/bin/helix-screen --test -vv

# Restart with Bed gone: a widget saved with source=Bed falls back to Nozzle
HELIX_MOCK_WEBCAMS="Nozzle,Chamber:webrtc-go2rtc" ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_EXCLUDE_OBJECTS`

Publish a synthetic multi-object plate at mock print start, so the exclude-object
map and side list are reachable under `--test`.

| Property | Value |
|----------|-------|
| **Values** | `1` (5 objects), `2`–`12` (that many objects), `0` / `off` / unset to disable |
| **Default** | unset (only what the G-code declares) |
| **File** | `src/mock/moonraker_client_mock.cpp` (read in the constructor, applied in `start_print_internal()`) |

The stock test G-codes each declare exactly one `EXCLUDE_OBJECT_DEFINE`, and the
print-status **objects** button is gated on two or more (`defined_objects.size() >= 2`),
so by default `exclude_objects_available` never becomes 1 and the feature cannot be
driven in the mock at all. When set, the mock **replaces** the parsed object list with
`n` slicer-style named objects laid out on a grid across the mock bed
(0–250 mm in X and Y, 20 mm inset), published through the same
`exclude_object.objects` status update Klipper sends — `PrinterState`,
`ExcludeObjectMapView` and `ExcludeObjectSideList` see nothing special about it.
`1` is treated as "give me a plausible plate" (5 objects) rather than one object,
since a single object would leave the button hidden.

Excluding still works exactly as in production: tapping a row or a map rect sends
`EXCLUDE_OBJECT NAME=...`, the mock's G-code handler adds it to
`exclude_object.excluded_objects`, and the row/rect re-renders as excluded.

```bash
# Boot into a printing job with 5 objects, objects button visible
HELIX_MOCK_AUTO_PRINT=1 HELIX_MOCK_EXCLUDE_OBJECTS=1 \
  ./build/bin/helix-screen --test --sim-speed 6 -vv

# 9 objects — enough to overflow the side list and force scrolling
HELIX_MOCK_AUTO_PRINT=1 HELIX_MOCK_EXCLUDE_OBJECTS=9 \
  ./build/bin/helix-screen --test --sim-speed 6 -vv
```

Confirm via the log: `Published <n> synthetic exclude_object entries`.

### `HELIX_MOCK_FILE_ANALYSIS`

A directory of records the real plugin made, `<filename>.json` each, for
`server.helix.analysis` to answer with (needs `HELIX_MOCK_HELIX_PLUGIN=1`). Without one a file
is `pending`. Make them with the plugin's own worker, whose output holds the record:

```bash
echo '{}' | python3 moonraker-plugin/helix_analysis.py GCODES_ROOT part.gcode \
  | jq .record > records/part.gcode.json
```

### `HELIX_MOCK_HELIX_PLUGIN`

Report the HelixPrint Moonraker plugin as installed.

| Property | Value |
|----------|-------|
| Values | `1` = installed, `disabled` = installed with `enabled: False`, anything else = absent |
| Default | absent |
| Affects | `server.helix.status`, and every surface gated on it |

Absent is the default because it is the state a fresh printer is in, and it is
what shows the Advanced panel's **Install HelixPrint Plugin** row. Set it to `1`
to get the **Uninstall** row instead. `disabled` is a plugin whose
`[helix_print]` section sets `enabled: False`: the component answers, but it
serves nothing, so the app reads it as not installed (Install row, install
prompt), and an install switches it back on.

Installed, the status is in the plugin's current shape: `api: 2` and a `features` map
whose `convert_3mf` entry owns its switch. With `1` it is `Ready` to
`plugin_feature("convert_3mf", 1)`; with `disabled` it reports `available: false`
(`reason: "plugin_disabled"`) and reads `Absent`. `event_journal` follows the same
pattern, and `server.helix.journal` answers with five events of the last hour (a runout,
the pause it caused, a shutdown and the job it ended), so the notification history's
Printer Events button shows the plugin's journal. `HELIX_MOCK_PLR` adds the `plr` entry
(below). Installed and not `disabled`, it also reports:

| Feature | `enabled` |
|---------|-----------|
| `print_hooks` | `helix-screen`/`plugin_features.print_hooks`, off until Settings > Printing writes it. `HELIX_MOCK_PRINT_HOOKS=unavailable` reports it `available: false`, `reason: "load_failed"` |
| `fit_check_blocks_autostart` | `plugin_features.fit_check_blocks_autostart`, off until Settings > Safety & Alerts writes it |
| `filament_accounting` | on unless `plugin_features.filament_accounting` is `false` |
| `storage_auto_cleanup` | `plugin_features.storage_auto_cleanup`, off until Settings > System > Storage writes it |
| `photos` | on unless `plugin_features.photos` is `false`. `HELIX_MOCK_PHOTOS=unavailable` reports it `available: false`, `reason: "snapshot_unreachable: ..."`, so the screen takes the photos |
| `klipper_companions` | always on; `HELIX_MOCK_COMPANION_RESTART=1` adds a companion that reports `restart_required` with a message, as after a SAVE_CONFIG block repair |
| `file_analysis`, `server_edits`, `config_edit`, `storage` | always on, `Ready` |
| `signal_macro_migration` | on, `Ready`; `server.helix.signal_migration` answers `state: "nothing"` |
| `companion_status` | on, `Ready`; `server.helix.companion_status` answers `{"status": <the posted status>}` |

The mock reports no `vendor_ad5x` or `vendor_ace` entry, so its AD5X and ACE backends poll as
they do without the plugin. The mock has no `server.helix.config`, so a config edit falls back
to the file API. `server.helix.filament_usage` answers a two-spool record for every job.
`server.helix.storage` answers a fixed breakdown on the mock's gcodes disk, and
`server.helix.storage_cleanup` of `helix_temp` frees its 412 MB of print copies for the
rest of the run; any other consumer frees nothing. `HELIX_MOCK_PRINT_PHOTOS` (below) gives the
newest history job its photos.

The mock answers the absent case with a JSON-RPC error, which is what Moonraker
does for an endpoint it has no component for. That distinction is the point: a
method the mock leaves unregistered invokes NEITHER callback, so the plugin
subject stays at its `-1` unknown and every surface gated on it is unreachable
in a mock run, including the pre-print options and the G-code rewrite remap.

```bash
./build/bin/helix-screen --test -vv                          # Install row
HELIX_MOCK_HELIX_PLUGIN=1 ./build/bin/helix-screen --test -vv # Uninstall row
HELIX_MOCK_HELIX_PLUGIN=disabled ./build/bin/helix-screen --test -vv # Install row, as absent
```

### `HELIX_MOCK_PRINT_PHOTOS`

Give the newest mock history job its two camera photos, linked from its
`auxiliary_data` the way the HelixPrint plugin's `photos` feature links them
(`.helix_photos/<job>_<start>_layer2.jpg` and `_end.jpg`). Downloading any path
under `.helix_photos/` serves one of two stock pictures,
`assets/test_gcodes/mock_print_photo_layer2.jpg` or `mock_print_photo_end.jpg`,
by the path's kind.

| Property | Value |
|----------|-------|
| Values | `1` = on |
| Default | off |
| Affects | `server.history.list` (the newest job only), `download_file` under `.helix_photos/` |

The history detail overlay then opens on the end photo with Preview / Layer 2 /
End tabs. Independent of `HELIX_MOCK_HELIX_PLUGIN`: the history shape is the
same whoever took the photos.

```bash
HELIX_MOCK_PRINT_PHOTOS=1 ./build/bin/helix-screen --test -vv   # Advanced > Print History > View Full History > newest job
```

### `HELIX_MOCK_PLR`

Answer the HelixPrint plugin's power-loss endpoints (`server.helix.plr.status`,
`plan`, `prepare`, `commit`, `abort`, `discard`), so the GENERIC resume offer and
wizard run under `--test` ([POWER_LOSS_RECOVERY.md](POWER_LOSS_RECOVERY.md)
§ "Generic (HelixPrint plugin)"). Needs `HELIX_MOCK_HELIX_PLUGIN=1`; with the
plugin absent or `disabled` the knob does nothing.

| Property | Value |
|----------|-------|
| Values | `generic`, `qidi_print_state` (the status `backend`); `not_listed` reports `features.plr` unavailable with reason `not_listed`, as on a printer model the plugin has no recipe for; anything else = off |
| Default | off |
| Affects | `server.helix.status` (`features.plr` ready, version 2), `server.helix.plr.*`, the newest `server.history.list` job (`interrupted`) |

The status reports an eMMC host, a snapshot of `3DBenchy.gcode` at layer 42 saved
12 minutes ago, and `offer.available: true`, so the offer modal comes up at
connect. Each `plan` issues a new `plan_id`; `prepare` and `commit` refuse any
other id (`plr_stale_plan`), and `commit` refuses a missing confirmation
(`plr_missing_confirmation`). `prepare` sets the bed target to 60°C, emits
`notify_plr_progress` for `bed_wait` and `nozzle_in_place`, then for `generic`
`lift`, `nozzle_standby`, `home_xy` (and `position` at tier 1), for
`qidi_print_state` only `nozzle_standby`, 1.5 s apart, then answers. `commit` emits `z_reference`, `restore`, `bed_wait`,
`heat_nozzle`, `move_to_resume`, `start` (the plugin's step names),
starts the mock print of `3DBenchy.gcode` at 42 % and clears the snapshot.
`discard` clears it too; `abort` keeps it and turns the bed off. The feature's
`saving` (and the status `saving`) follow a `helix-screen` / `plr_user` record
written to the mock database, on when none is, so the Settings switch round-trips;
its `enabled` is `saving` or a snapshot waiting, as the plugin reports it.
`server.helix.plr.mesh_include` answers from the mock's own include flag,
with no snapshot involved, so it works without this knob; but the Settings
mesh-include row shows only while the `plr` feature is present, so driving
it under `--test` still needs `HELIX_MOCK_HELIX_PLUGIN=1` and this knob set.
The endpoint's add and remove flip the flag.

### `HELIX_MOCK_PLR_TIER`

| Property | Value |
|----------|-------|
| Values | `1`, `2` |
| Default | `2` |

The tier in the status and the plan: `1` shows the wizard's Z jog step, `2` its
confirm step, and the plan's `requires` follows (`nozzle_clear` + `z_jogged`, or
`z_confirmed`).

### `HELIX_MOCK_PLR_WARNINGS`

| Property | Value |
|----------|-------|
| Values | comma list of `mesh_unavailable`, `skew_unknown`, `cold_bed`, `layer_start` |
| Default | none |

Plan warnings. `mesh_unavailable` adds `accept_no_mesh` to `requires`, `skew_unknown`
adds `accept_skew_unknown`; `cold_bed`
reports the bed 30°C under its 60°C target, which the app reads as a cold bed and
asks `accept_cold_bed` for; `layer_start` reports `method: "layer_start"`, the
wizard's note that the print resumes at the start of the next layer, and adds
`accept_next_layer` to `requires`.

### `HELIX_MOCK_PID_BUSY_FAIL`

| Property | Value |
|----------|-------|
| Values | seconds, up to 3600 |
| Default | none |

`PID_CALIBRATE HEATER=heater_bed` fails at once with Klipper's "printer still busy after
extended wait" line while the mock keeps `idle_timeout` at `Printing` for that many seconds,
as a bed calibration that outlives the app's wait does, then stages the bed's PID gains and
goes idle. A guided run shows its Heaters step as failed, waits on the Running page for the
printer to finish, finds the staged gains and marks Heaters finished before the next step.

```bash
HELIX_MOCK_PID_BUSY_FAIL=30 ./build/bin/helix-screen --test
```

### `HELIX_MOCK_PLR_FAIL`

| Property | Value |
|----------|-------|
| Values | `plan`, `prepare`, `commit`, `plan_background`, `plan_loop`, `no_lift_room` |
| Default | none |

`plan`, `prepare`, `commit`: that request fails with `plr_klippy_error` (`prepare` as `seek_ignored`), which
drives the wizard to its Failed step. A failed `prepare` or `commit` makes the
wizard send `abort`. `plan_background`: `plan` answers `pending`, then
`notify_plr_plan_ready` carries an `error` (a background scan that failed).
`plan_loop`: `plan` answers `pending` every time and `plan_ready` carries no error,
so the wizard's re-request comes back pending again; both end on the Failed step.
`no_lift_room`: the status withholds the offer with `blocked_by: ["no_lift_room"]`
(not enough Z headroom to lift clear of the print), so no offer appears.

```bash
# Offer at connect; tap Resume for the wizard (tier 2)
HELIX_MOCK_HELIX_PLUGIN=1 HELIX_MOCK_PLR=generic ./build/bin/helix-screen --test -vv
# Tier 1 with every confirmation the Checks step can ask
HELIX_MOCK_HELIX_PLUGIN=1 HELIX_MOCK_PLR=generic HELIX_MOCK_PLR_TIER=1 \
  HELIX_MOCK_PLR_WARNINGS=mesh_unavailable,cold_bed,layer_start ./build/bin/helix-screen --test -vv
# The Failed step
HELIX_MOCK_HELIX_PLUGIN=1 HELIX_MOCK_PLR=generic HELIX_MOCK_PLR_FAIL=prepare \
  ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_SKIP_WRAPPERS`

Behave as if `helix_skips.cfg` is loaded, so the print-detail leveling skips
([PRINT_START_INTEGRATION.md](PRINT_START_INTEGRATION.md) § "Skipping steps
PRINT_START always runs") can be driven under `--test`.

| Property | Value |
|----------|-------|
| Values | `1`/`true`/`yes`/`on` = loaded |
| Default | not loaded |
| Affects | `configfile` (the wrapper sections, plus `[bed_mesh]` / `[quad_gantry_level]` / `[z_tilt]` for the persona's leveling objects), the objects list, `gcode_macro _HELIX_PREP` and leveling `applied` status, the simulated print start |

QGL and Z-tilt report `applied: true` from the start, so their toggles show
without leveling first. The pre-start block's `SET_GCODE_VARIABLE` lines set the
flags, and the simulated print start prints `HelixScreen: ... skipped for this
print` in place of the step it skips, restoring the flag as the real wrapper does.
File: `src/mock/moonraker_client_mock_skips.cpp`.

```bash
HELIX_MOCK_SKIP_WRAPPERS=1 ./build/bin/helix-screen --test -vv   # default persona: Voron 2.4
```

### `HELIX_MOCK_LAYER_PAUSE`

The client.cfg layer-pause macros (`SET_PAUSE_NEXT_LAYER`, `SET_PAUSE_AT_LAYER`
and the `SET_PRINT_STATS_INFO` wrapper holding their state), so the Pause at
Layer modal on the print status panel can be driven under `--test`
(`include/layer_pause.h`, prestonbrown/helixscreen#1703).

| Property | Value |
|----------|-------|
| Values | `0`/`false`/`no`/`off` = absent; anything else, or unset, = present |
| Default | present |
| Affects | the objects list, `gcode_macro SET_PRINT_STATS_INFO` status (`pause_next_layer`, `pause_at_layer`), the simulated print (pauses at the scheduled layer), `CANCEL_PRINT` (clears both) |

The macros mirror the client.cfg bodies: `ENABLE` defaults to 1 for
`SET_PAUSE_NEXT_LAYER`, and to "was `LAYER` given" for `SET_PAUSE_AT_LAYER`.
Set it to `0` to see the print status panel of a printer without them, where the
layer readout is not tappable. File: `src/mock/moonraker_client_mock_layer_pause.cpp`.

```bash
HELIX_MOCK_AUTO_PRINT=1 ./build/bin/helix-screen --test --sim-speed 6 -vv   # tap the layer readout
```

### `HELIX_MOCK_MOONRAKER_VERSION`

Override the Moonraker version the mock reports in `server.info`.

| Property | Value |
|----------|-------|
| Values | any version string, e.g. `v0.8.0` |
| Default | `v0.9.3-mock` |
| Affects | `server.info` -> `moonraker_version`, Settings -> Help & About -> About, and the startup too-old warning |

The default is deliberately above `Application::kMinMoonrakerVersion` so no
`--test` run trips the warning. Set an older version to reach the warning, which
is otherwise unreachable in mock:

```bash
HELIX_MOCK_MOONRAKER_VERSION=v0.8.0 ./build/bin/helix-screen --test -vv
```

Confirm via the log: `Moonraker v0.8.0 is older than 0.9.0`.

### `HELIX_MOCK_MOONRAKER_WARNING`

Put one entry in the `warnings` array of the mock's `server.info`.

| Property | Value |
|----------|-------|
| Values | any text |
| Default | unset (empty array) |
| Affects | A "Moonraker warning" row in notification history, with no toast |

```bash
HELIX_MOCK_MOONRAKER_WARNING="Unparsed config section [foo] detected." ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_KLIPPER_VERSION`

Override the Klipper version the mock reports in `printer.info`.

| Property | Value |
|----------|-------|
| Values | any version string |
| Default | `v0.12.0-mock` |
| Affects | `printer.info` -> `software_version`: the firmware row in Printer Manager and Settings -> Help & About -> About |

A real Kalico build reports a long `git describe` string. With `HELIX_MOCK_KALICO`
it reproduces the widest firmware row:

```bash
HELIX_MOCK_KALICO=1 HELIX_MOCK_KLIPPER_VERSION=v2026.07.00-0-g30c65e09-dirty ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_U1_EMPTY_PORTS`

Snapmaker U1 mock only. The digits name heads whose spool has run out at the feeder port: their
`filament_detected` reads false and their channel rests at `wait_insert`, as after a real runout.
The head's `print_task_config` record forgets the filament (`filament_exist` false, type and
vendor `NONE`), its tag reader reports `NONE`, and its toolhead switch (`e<N>_filament`) reads
empty, as the real U1 reports an empty feeder. The lane then reads EMPTY.
With a paused print on such a head, the firmware's Auto-Replenish looks for another head instead
of refeeding in place, which is what the runout dialog's "Use Another Toolhead" needs.

```bash
HELIX_MOCK_PRINTER=snapmaker_u1 HELIX_MOCK_U1_EMPTY_PORTS=0 HELIX_MOCK_AUTO_PRINT=1 \
  ./build/bin/helix-screen --test --sim-speed 6 -vv
```

### `HELIX_MOCK_AMS`

Select the mock AMS topology/type.

| Property | Value |
|----------|-------|
| **Values** | `none`, `happy_hare` / `hh`, `ace`, `afc`, `afc_ace`, `afc_ace2`, `afc_cfs`, `afc_bmcu`, `toolchanger` / `tc`, `mixed`, `multi`, `torture`, `stealth`, `afc_direct`, `canvas`, `vivid`, `ifs`, `htlf`, `snapmaker`, `medusahc` / `medusahc-ktc` / `medusahc-tn`, `ifs-module`, `cfs`, `openams`, `multiace`, `indx`, `lane_status` |
| **Default** | The persona's own (`helix::mock::effective_mock_ams`): `toolchanger` on `creator5`, `ifs` on `ad5x`, `cfs` on `k2`, `snapmaker` on `snapmaker_u1`; Happy Hare mock hardware (production backend) on every other persona that publishes `mmu` |
| **File** | `src/printer/ams_backend.cpp` |

| Value | Units | What it simulates |
|-------|-------|-------------------|
| *(unset)* | 1 | The persona's default AMS (see **Default**). Where that is Happy Hare it is **mock HARDWARE, real backend**: Happy Hare 4 on one ERCF (`HELIX_AMS_GATES` gates, spools 1-8 of the mock Spoolman in turn, gate 1 loaded, gate 4 empty), publishing `mmu`, `mmu_machine` and the v4 configfile sections and answering `MMU_LOAD` / `MMU_UNLOAD` / `MMU_EJECT` / `MMU_SELECT` / `MMU_SELECT_BYPASS` / `MMU_HOME` / `T<n>` with frame-by-frame `action` and `filament_pos` (and `next_tool` through a `T<n>` change; under `HELIX_MOCK_AUTO_PRINT` a print expects 5 tool changes, the first tool's load among them, and plays a `T<n>` to the next filled gate at each fifth of the print, counting `num_toolchanges`), plus `MMU_GATE_MAP`, `MMU_TTG_MAP`, `MMU_ENDLESS_SPOOL`, `MMU_PRELOAD`, `MMU_RECOVER`, `MMU_SYNC_FEEDBACK` and `MMU_FAN` (`src/mock/moonraker_client_mock_happy_hare.cpp`), so real discovery builds the production `AmsBackendHappyHare`. Setting any knob only `AmsBackendMock` serves (`helix::mock::kMockBackendKnobs`: `HELIX_MOCK_AMS_STATE` other than `idle`, the `HELIX_MOCK_DRYER*` / `HELIX_MOCK_DRYING` family, `HELIX_MOCK_AMS_ENV`, `HELIX_MOCK_NO_HUMIDITY`, `HELIX_MOCK_REMAP*`, `HELIX_MOCK_BUFFER_STATE`, `HELIX_MOCK_AMS_UNITS`) keeps the default on `AmsBackendMock`'s Happy Hare simulation |
| `happy_hare` / `hh` | 1 | The Happy Hare mock hardware above, whatever scenario knobs are set |
| `none` | - | No mock AMS at all |
| `ace` | 1 | **One ACE Pro on the ACEPRO driver - mock HARDWARE, real backend.** Publishes the manager `ace` (and its `ace_state` twin) and `ace_instance_0` in the shape of a live Kobra S1 capture (fw `V1.3.856`, #1069) with no `mmu`, so real discovery builds the production `AmsBackendAce` on its object path. Four slots whatever `HELIX_AMS_GATES` says: a green PLA (seated, feed assist on), a white PETG, a red PETG and an empty bay; dryer off at the unit's 34 °C. `ACE_CHANGE_TOOL TOOL=` walks `target_index`, `toolhead_sensor`, `rdm_sensor` and `current_index` through the captured notify deltas, one every 600 ms (`TOOL=-1` unloads); `ACE_START_DRYING INSTANCE=0 TEMP= DURATION=` counts `dryer_status.remain_time` down with the unit warming toward the target, `ACE_STOP_DRYING` ends it; `ACE_ENABLE_FEED_ASSIST` / `ACE_DISABLE_FEED_ASSIST` and `ACE_SET_SLOT` rewrite the unit (`src/mock/moonraker_client_mock_ace.cpp`). The `HELIX_MOCK_DRYER*` and other `AmsBackendMock` knobs do not apply |
| `afc` | 1 | **AFC on one Box Turtle - mock HARDWARE, real backend.** Publishes `AFC`, `AFC_BoxTurtle Turtle_1`, its hub, TurtleNeck buffer, `AFC_extruder extruder` and `AFC_stepper lane1`..`laneN` (`HELIX_AMS_GATES`, 2 to 8, the counts a Box Turtle is built in; lane 1 tooled, lane 4 unlinked and weightless) with no `mmu`, and answers `TOOL_LOAD` / `CHANGE_TOOL` / `T<n>` / `TOOL_UNLOAD`, `SET_COLOR` / `SET_MATERIAL` / `SET_WEIGHT` / `SET_SPOOL_ID` / `SET_MAP`, AFC DEV's `AFC_SET_SPOOL_TEMP` and `SET_FILAMENT_INFO` (both listed in `printer.gcode.help`), `LANE_UNLOAD`, and tip forming's `SET_TIP_FORMING` and `AFC_TOGGLE_MACRO`, so real discovery builds the production `AmsBackendAfc`. It serves `AFC/AFC.cfg` and the `[AFC]` and `[AFC_form_tip]` settings as AFC ships them (tip forming off), which puts the Tip forming tile on the Calibration screen. Aliases: `box_turtle`, `boxturtle` |
| `afc_ace` | 1 | **An ACE Pro run through AFC DEV - mock HARDWARE, real backend.** `_MOCK_ACE_ACTION LANE=<lane> ACTION=<feeding\|rollback\|...>` (any rig's ACE) publishes the unit busy with that action on the lane's slot, and without `ACTION=` puts it back at rest. The `afc` mock with `AFC_ACE Ace_1` over `AFC_lane lane1`..`lane4` (an ACE Pro has four; `HELIX_AMS_GATES` is ignored) and no buffer. The unit object carries AFC_ACE.py's `ace_dryer` / `ace_dryer_target` / `ace_dryer_duration` / `ace_dryer_remain` / `ace_temp` / `ace_humidity`, mid cycle at start (50 °C, 205 of 240 minutes left), and `ace_slots` with an identified RFID tag for every loaded spool, and `AFC_ACE_DRY UNIT=Ace_1 TEMP= DURATION=` / `AFC_ACE_DRY_STOP UNIT=Ace_1` start and stop it. Alias: `afc-ace` |
| `afc_ace2` | 1 | An ACE 2 run through AFC: the `afc_ace` rig with its unit published as `AFC_ACE2 Ace2_1`, so the unit view draws an ACE 2. Alias: `afc-ace2` |
| `afc_cfs` | 1 | **A Creality CFS run through AFC DEV - mock HARDWARE, real backend.** The `afc` mock with `AFC_CFS cfs_1` over `AFC_lane lane1`..`lane4` (a CFS has four; `HELIX_AMS_GATES` is ignored) and no buffer; the unit object's `cfs.lanes.<lane>.tag` carries each loaded spool's decoded tag (material, color, 1000 g). Alias: `afc-cfs` |
| `ercf`, `tradrack` | 1 | Happy Hare on that selector rail - **mock HARDWARE, real backend**, like the default: the same simulation with the unit reporting vendor `ERCF` or `Tradrack` and a `LinearSelector`. `HELIX_AMS_GATES` picks the gate count (art exists for 4, 6, 8, 9 and 12) |
| `kms` | 1 | Happy Hare on a KMS - **mock HARDWARE, real backend**, as is every `hh_*` row: the default's simulation with the unit reporting vendor `KMS` and a `VirtualSelector` (HUB) |
| `hh_vivid` | 1 | Happy Hare on a BTT ViViD: vendor `VVD`, `IndexedSelector` (LINEAR), always 4 lanes |
| `hh_qidi` | 1 | Happy Hare on a QIDI Box: vendor `QIDI`, HUB, always 4 lanes |
| `hh_htlf` | 1 | Happy Hare on an HTLF: vendor `HTLF`, `RotarySelector` (LINEAR), 4 lanes |
| `hh_night_owl` | 1 | Happy Hare on a Night Owl: vendor `NightOwl`, HUB, always 2 lanes |
| `hh_box_turtle` | 1 | Happy Hare on a Box Turtle: vendor `BoxTurtle`, HUB, `HELIX_AMS_GATES` lanes from 2 to 8; the enclosed drawing while the mock reports a dryer or climate |
| `hh_mmx` | 1 | Happy Hare on an MMX: vendor `MMX`, `ServoSelector` (LINEAR), 4 lanes |
| `hh_3ms` | 1 | Happy Hare on a 3MS: vendor `3MS`, HUB, 4 lanes |
| `hh_emu` | 1 | Happy Hare on an EMU: vendor `EMU`, HUB, 4 lanes |
| `hh_other` | 1 | Happy Hare on hardware it has no vendor constant for: vendor `Other`, HUB, `HELIX_AMS_GATES` lanes. Nothing identifies the unit, so it is drawn as the generic tray until a **Unit Type** is picked in Multi-Filament System Management |
| `hh_yammu` | 1 | Happy Hare on one YAMMU drawer: vendor `Other`, display name `YAMMU`, HUB, always 4 lanes; drawn as the upper drawer |
| `quattro_box` | 1 | AFC Quattro Box - **mock HARDWARE, real backend**: `afc`'s simulation as `[AFC_QuattroBox QuattroBox_1]` over `AFC_lane` lanes with the TurtleNeck buffer, always 4 lanes. Alias: `quattrobox` |
| `afc_bmcu` | 1 | AFC BMCU - **mock HARDWARE, real backend**: `[AFC_BMCU BMCU_1]` over `AFC_lane` lanes with the TurtleNeck buffer, always 4 lanes: the BMCU drawing, its spools on a roller tray. Alias: `afc-bmcu` |
| `toolchanger` / `tc` | 1 | **klipper-toolchanger - mock HARDWARE, real backend.** Publishes `toolchanger` and `tool T0`..`tool T3` (`HELIX_MOCK_TOOLCHANGER_TOOLS` sets the count) with no `mmu`, seeds `lane_data` from Spoolman spools 1-4 (then 5, 6, 13, 15 and 7 for tools 5-9), and answers `SELECT_TOOL` / `UNSELECT_TOOL` with a "changing" then "ready" frame on the new `tool_number`, so real discovery builds the production `AmsBackendToolChanger`. Alias: `tool_changer`; the `creator5` persona's default |
| `vrtx` | 1 | **A4T-C / VRTX hotend swapper - mock HARDWARE, real backend.** `toolchanger` with 8 tools (`HELIX_MOCK_TOOLCHANGER_TOOLS` changes the count), as VRTX (Slimohan/VRTX) lays it out: heater-only `extruder`..`extruder7`, one `[extruder_stepper shared_drive]`, the carriage's one `[fan]` and no per-tool fans, `T0`..`T7` macros over `_VRTX_T` (answered like `SELECT_TOOL`), `VRTX_CALIBRATE` / `_XY` / `_Z`, and no `CALIBRATE_TOOL_OFFSETS`. Aliases: `a4tc`, `a4t-c` |
| `mixed` | 3 | **AFC rig - mock HARDWARE, real backend**, as is every multi-unit AFC row: a Box Turtle with a direct lane to each of four extruders (its buffer watching for faults) beside two OpenAMS units, each through its own hub to an extruder of its own; 6 tools |
| `multi` | 2 | AFC: Box Turtle (4 lanes) + Night Owl (2 lanes), both through their hubs to one extruder |
| `torture` | **5** | AFC. **Its unit-card row overflows.** See below |
| `stealth` | 5 | AFC StealthChanger-style toolchanger: an ACE 2 (`AFC_ACE2 Ace2_1`) straight to T0-T3 (its unit object carries AFC_ACE.py's state, dryer at rest and climate), four hub units on T4-T6 (two four-lane Bambu AMS, run as AFC runs them, through OpenAMS, share T6), 7 toolheads close together, the mock printer listing all 7 extruders. Exercises the overview's mini-hub row and the head chooser on a hub-fed rig |
| `afc_direct` | 6 | AFC toolchanger with five hub units on 3 extruders plus a one-lane "Tools" unit wired straight to a fourth, the mock printer listing all 4 extruders, so the overview shows whether a direct unit gets a hub box |
| `canvas` | 1 | **An Elegoo CANVAS under COSMOS's AFC fork - mock HARDWARE, real backend.** As COSMOS's centauri-carbon-2 `canvas.cfg` configures it: `AFC_canvas CANVAS_1`, its four lanes `CANVAS_1`..`CANVAS_4` (T0-T3, `dist_hub` 1200) each published three times, as `AFC_canvas_lane`, `AFC_lane` and `AFC_stepper` (one Python object), into `AFC_hub toolhead_4way_hub` at the toolhead (`afc_bowden_length` 8, a hub switch), and `AFC_extruder extruder` with only a pre-gear sensor (`tool_stn` 43.5, `tool_stn_unload` 32). `[AFC] tool_cut` is on and no `AFC/AFC.cfg` is served, since COSMOS keeps AFC's config read-only. Lane 1 tooled. The `cc2` persona's default. Alias: `afc_canvas` |
| `vivid` | 3 | AFC: 2x Box Turtle + ViViD, each through its own hub to one extruder, 12 lanes |
| `ifs` | 1 | **Native Z-Mod AD5X IFS - mock HARDWARE, real backend.** `zmod_ifs` / `zmod_color` for the stock four ports (black PLA, white PETG, purple PLA, brown ABS; port 1 in the head) with the commands `ifs-jacker` answers, so the production `AmsBackendAd5xIfs` runs. `gcode_macro SAVE_ZMOD_DATA` keeps Z-Mod's `autoinsert` / `silent` / `use_trash_on_print` in `save_variables`, so the Bypass switch runs stock Z-Mod's direct feed. `HELIX_MOCK_IFS_OFFLINE=1` publishes `zmod_ifs.available: false` with the port reading kept, as Z-Mod does when the IFS stops answering on its serial link (also in `ifs-jacker`); `HELIX_MOCK_IFS_OFFLINE_AFTER_MS=<ms>` answers for that long first, so the lane seated meanwhile stays seated through the outage. Aliases: `ad5x`, `ad5x_ifs`; the `ad5x` persona's default |
| `htlf_toolchanger` | 2 | AFC HTLF + Toolchanger, after `tests/fixtures/afc_toolchanger_multiunit.json`: 4 HTLF lanes (2 direct, 2 hub→shared extruder) + a Tools unit of 3 heads. Tests MIXED topology. Aliases: `htlf_tc`, `htlf`. Lane 4 is an empty HTLF lane with no prep switch, so its lane menu offers Feed Filament: `LANE_MOVE` on it feeds a strand to its load sensor at 150 mm net (the lane then reads filament), and a retract takes it back off. |
| `snapmaker` | 1 | **A stock Snapmaker U1's SnapSwap - mock HARDWARE, real backend.** Publishes `filament_detect` (RFID tags), `print_task_config`, both `filament_feed` sides and each head's park/active pins over four extruders, with no `mmu`; `T<n>` moves the carriage, `AUTO_FEEDING` walks a feeder (an unload empties the head's record) and `SET_PRINT_FILAMENT_CONFIG` rewrites one, so real discovery builds the production `AmsBackendSnapmaker`. Aliases: `snapswap`, `u1`; the `snapmaker_u1` persona's default |
| `medusahc` | 1 | **MedusaHC hotend changer - mock HARDWARE, real backend.** The stock Irbis3D install: controller + dock sensors, no klipper-toolchanger. Aliases: `medusa`, `mhc`. See below |
| `medusahc-ktc` | 1 | The same controller with the optional klipper-toolchanger beside it. Alias: `medusa-ktc` |
| `medusahc-tn` | 1 | A six-tool MedusaHC on the controller alone (topi's machine). Alias: `medusa-tn` |
| `ifs-module` | 1 | **Standalone AD5X IFS module - mock HARDWARE, real backend.** The Forge-X drop-in's `ifs`/`ifs_materials` objects + stock-named sensors. Aliases: `ifs_module`, `ad5x-module`. See below |
| `ifs-jacker` | 2 | **Native Z-Mod AD5X behind an IFS Jacker - mock HARDWARE, real backend.** `zmod_ifs` / `zmod_color` with `color_limit` = `HELIX_MOCK_IFS_PORTS` (4..16, default 8; ports 3 and 7 start empty) plus the stock `ifs_motion_sensor` / `head_switch_sensor`, so the production `AmsBackendAd5xIfs` shows the lanes as `IFS 1`, `IFS 2`, ... `INSERT_PRUTOK_IFS` / `A_CHANGE_FILAMENT` seat a port, `_IFS_REMOVE_CURRENT_PRUTOK` empties the head, `IFS_F11` clears a lane. Alias: `ifs_jacker`. Pair with `HELIX_MOCK_PRINTER=ad5x` |
| `cfs` | 1 | **Creality CFS, K1 stock dialect - mock HARDWARE, real backend.** The stock `box` status object plus the calibration command surface. Alias: `cfs-k1`. See below |
| `openams` | 1 | **OpenAMS hub - mock HARDWARE, real backend.** Lists and pushes the `oams_manager` status object (4-bay hub unit, FPS lane, groups T0/T1/T2, slot 4 loaded) so real discovery claims OpenAMS and the production `AmsBackendOpenAms` runs. Slots 3 and 4 get ASA identity seeded into `lane_data`; `OPENAMS_UNLOAD` / `OPENAMS_LOAD GROUP=Tn` flip the loaded slot |
| `multiace` | 1 | **multiACE on a U1 - mock HARDWARE, real backend.** Pushes the U1 feed objects plus the plain `ace` object so real discovery builds the production `AmsBackendMultiAce` and runs it against engine-shaped frames. Pair with `HELIX_MOCK_PRINTER=snapmaker_u1`. See below |
| `indx` | 1 | **Bondtech INDX - mock HARDWARE, real backend.** Publishes the toolboard module, `save_variables` and Bondtech's macro objects so real discovery builds the production `AmsBackendIndx`. `T<n>` / `CHANGE_TOOL` / `PARK_TOOL` walk park and pickup over a few notifications, and heat is refused with no tool on the head or on a no-hotend tool. See below |
| `lane_status` | 1 | **A Lane Status Surface producer - mock HARDWARE, real backend.** Publishes a `lane_status` object (producer `mock_lanes`, four lanes, `lane1` current) and writes one Lane Status Surface RFC `lane_data` record per lane (`lane3` empty, its keys null), so real discovery builds the generic `AmsBackendLaneStatus`. A controller listing `load` and `unload` by default: `CHANGE_TOOL LANE=` and `TOOL_UNLOAD` move `current_lane`. `HELIX_MOCK_LANE_STATUS_KIND=status_only` makes it status-only, with no capabilities |

`HELIX_MOCK_AMS=toolchanger` models klipper-toolchanger's per-tool fans: no `[fan]`, and each tool T0-T3 has its own `fan_generic T<n>_part_fan` (the one its `tool T<n>` object names, and the one M106 drives while that tool is mounted) and a `heater_fan T<n>_hotend_fan` on its own extruder. Each hotend fan's `fan_speed` is a step lower per tool (100%, 90%, 80%, 70%) so the fan readouts of different tools read apart. A persona whose machine names its own fans omits these (`kToolchangerToolFans` in `include/mock_persona.h`): the Creator 5 personas keep their FlashForge fans. `HELIX_MOCK_TOOLCHANGER_TOOLS=<n>` (1-9, nine being a Bambu H3C; default 4, 8 under `vrtx`) sets how many tools the mock publishes, and `HELIX_MOCK_TOOLCHANGER_TOOL=<n>` (0 to the tool count minus one, default 0) starts with tool `n` mounted, in both the printer mock and the mock tool changer backend.

`HELIX_MOCK_AMS=multiace` takes five knobs (read once at start by `MoonrakerClientMock`):

| Variable | Default | Effect |
|----------|---------|--------|
| `HELIX_MOCK_MULTIACE_MODE` | `head` | The engine's mode: `head` (each unit a HUB wired to one head) or `multi` (bay s of every unit feeds head s, PARALLEL) |
| `HELIX_MOCK_MULTIACE_UNITS` | `1` | Connected units, 1-4 |
| `HELIX_MOCK_MULTIACE_KINDS` | unset (every unit `v1`) | Comma list, one engine `kind` per unit: `v1` (ACE Pro), `v2` (ACE 2 Pro, stock firmware), `ace2k` (ACE 2 Pro, community firmware), `cfs` (CFS Nano). Each unit reports the `model` a real rig of that kind reports, so the unit drawing follows it; no unit has a `unit_name`, so each reads "MMU n" |
| `HELIX_MOCK_MULTIACE_FEEDER_HEADS` | unset | Comma list of heads (1-4) switched to their own side feeder: `head_manual` in multi mode, `head_feeder` in head mode. Those heads read as feeders, the rest as toolheads |
| `HELIX_MOCK_MULTIACE_ENGINE` | `current` | `current` is a 1.99+ engine: every frame carries a per-head `head_loading`, true while that head's load runs. `legacy` is an older engine that never sends `head_loading`, so the backend keeps its toolhead-latch behavior |

The first head not on its side feeder starts routed and loaded (head mode: from its own unit's bay 1; multi mode: from unit 1's bay of the same number, bay 1 a red PLA), and `ACE_LOAD_HEAD HEAD=h [ACE=k SLOT=s]` / `ACE_UNLOAD_HEAD HEAD=h` answer by routing (or clearing) and walking the head's `channel_state` the way multiACE's shadow `filament_feed` does - an unload parks at `preload_finish`. `ACE_DRY` / `ACE_STOP_DRYING` are acknowledged; the dryer state itself is static in the mock. The frame is pinned to the real parser and backend by `tests/unit/test_ams_lane_bar.cpp` (`[multiace][mock]`).

```bash
# multiACE, head mode, one unit
HELIX_MOCK_PRINTER=snapmaker_u1 HELIX_MOCK_AMS=multiace ./build/bin/helix-screen --test

# multi mode, two units: the path canvas draws two PARALLEL units over four heads
HELIX_MOCK_PRINTER=snapmaker_u1 HELIX_MOCK_AMS=multiace HELIX_MOCK_MULTIACE_MODE=multi \
HELIX_MOCK_MULTIACE_UNITS=2 ./build/bin/helix-screen --test

# the kinds real rigs mix, with head 4 on its side feeder
HELIX_MOCK_PRINTER=snapmaker_u1 HELIX_MOCK_AMS=multiace HELIX_MOCK_MULTIACE_MODE=multi \
HELIX_MOCK_MULTIACE_UNITS=4 HELIX_MOCK_MULTIACE_KINDS=ace2k,v1,v2,cfs \
HELIX_MOCK_MULTIACE_FEEDER_HEADS=4 ./build/bin/helix-screen --test
```

A mode that stands for a real product keeps `HELIX_AMS_GATES` inside the lane counts that product is built in (a Box Turtle 2 to 8, a Night Owl 2, the others named above 4) and logs the count it ignored (`helix::mock::mock_real_lane_count` in `include/mock_persona.h`). `kms` and `hh_htlf` still take `HELIX_AMS_GATES` as given.

The Happy Hare unit modes (`ercf`, `tradrack`, `kms`, `hh_*`) run the production backend on any persona that publishes `mmu`, whatever the mock-backend knobs say; on one that does not (`cc1`, `ad5x`, `k2`, `snapmaker_u1`), `AmsBackendMock` shows the unit instead. Their rows are `helix::mock::happy_hare_mock_unit` in `include/mock_persona.h`.

`HELIX_MOCK_AMS=indx` takes these knobs (read when the mock builds its object list):

| Variable | Default | Effect |
|----------|---------|--------|
| `HELIX_MOCK_INDX_TOOLS` | `6` | Tools, 2-64. The last one is listed in `no_heat_tools` (a pen) |
| `HELIX_MOCK_INDX_FAULT` | unset | `seat_suspect` (T1 may be half seated), `docks_uncalibrated`, `unrecognized` (no `CHANGE_TOOL`, the "macros not recognized" state), `refuse_unhomed` (a custom `CHANGE_TOOL` that refuses every change while XYZ is unhomed, with the macro's own error, instead of homing), `kalico` (`[indx]` in configfile only, not in the object list), and with `HELIX_MOCK_INDX_API`: `change_cut` (a restart cut a change off: the mounted tool is `attention` and INDX's hints refuse motion) or `stop` (a pickup of T1 fails its seat check, records `indx_api.stop` and refuses in the same words) |
| `HELIX_MOCK_INDX_API` | off | The INDX Suite: lists `indx_api` and no `gcode_macro CHANGE_TOOL` (the Suite registers that command in Python), publishes `indx_api` (`api` 1.2) with `screen` and its actions, publishes `indx_api.tools` (a material and color for the first four tools) and `stop`, answers the Suite's commands (`INDX_LOAD`, which asks before loading a tool with a material recorded, as `LOAD_FILAMENT` refuses it; `INDX_UNLOAD`, `INDX_CAL_HEATER`, `INDX_SET_SPOOL`, `INDX_SET_MATERIAL`, `MODE_RACE` and the rest; `INDX_SET_TEMP` refuses with `!!` on an empty head or a no-hotend tool, else sets the extruder target), with `TOOL_POSITIONS.docks_calibrated` (the Suite's trust-the-config option) False. With `HELIX_MOCK_INDX_FAULT=docks_uncalibrated` the screen value is False too |
| `HELIX_MOCK_INDX_SPOOL_MACROS` | off | The #1333 reporter's shape: each `T<n>` declares `spool_id` and its template calls `SET_ACTIVE_SPOOL` |

```bash
HELIX_MOCK_PRINTER=voron_trident HELIX_MOCK_AMS=indx ./build/bin/helix-screen --test -vv
```

`HELIX_MOCK_AMS=openams` takes more knobs (all read by `MoonrakerClientMock`):

| Variable | Value | Effect |
|----------|-------|--------|
| `HELIX_MOCK_OPENAMS_UNITS` | `fleet` | Twelve units: one AMS HT (1 bay) then eleven AMS 2 Pro (4 bays), 45 bays, groups `T0`-`T44` one bay each. Units 1-10 feed lane `fps`, units 11-12 feed `fps2`, which names `extruder1` (two hubs, two toolheads). Every unit publishes its own `devices.<unit>` environment (varied temperature and humidity), unit 6 is mid dryer cycle (55 C, 3 h 25 min left), and the first bay of unit 3 (slot 5) is loaded. `OAMS_DRYER_START OAMS=<1-12>` works on every unit. Same `HELIX_MOCK_OPENAMS_API` / `HELIX_MOCK_OPENAMS_FAULT` behavior as `shared` |
| `HELIX_MOCK_OPENAMS_UNITS` | `shared` | An AMS HT (1 bay, slot 0) and an AMS 2 Pro (4 bays, slots 1-4) on ONE `fps` lane, groups `T0`-`T4` one slot each, slot 0 loaded: the shape of the reference printer. The overview draws one hub, one FPS and one toolhead. Advertises `OAMSM_LOAD_TO_TOOLHEAD` / `OAMSM_UNLOAD_FROM_TOOLHEAD` and adds the openams plugin's `lanes_by_fps` and `topology` |
| `HELIX_MOCK_OPENAMS_UNITS` | `ams1` | `shared` with an original AMS (family `ams1`, 4 bays, no dryer: `dryer: null` and no dryer actions) in place of the AMS 2 Pro. Shows the original AMS unit art |
| `HELIX_MOCK_OPENAMS_UNITS` | `two_lanes` | `shared`'s pair on lane `fps` (extruder), plus two AMS 2 Pro (`ams2b`, `ams2c`, slots 5-12) on lane `fps2` (`extruder1`, which the mock printer also reports). Groups `T0`-`T12`, one slot each; slot 0 loaded. The overview draws two chains, each a hub, an FPS and a toolhead. Takes the same `HELIX_MOCK_OPENAMS_API` / fault / dryer behavior as `shared` |
| `HELIX_MOCK_OPENAMS_API` | `legacy` | With `shared`: the klipper_openams shape. Only `api_version`, `schema`, `ready`, `commands` (`OPENAMS_LOAD` / `OPENAMS_UNLOAD`), `lanes`, `units`, `groups` |
| `HELIX_MOCK_OPENAMS_FAULT` | fault code, e.g. `motor_drive_fault` | With `shared` (not `legacy`): the AMS HT publishes that unit fault in `devices.ams_ht.faults[]` until `OAMS_CLEAR_FAULT OAMS=1` is sent |
| (no variable) | with `shared`, not `legacy` | Both units publish `devices.<unit>.environment` (temperature, humidity), `capabilities` (dryer range: AMS HT 45-80 C, AMS 2 Pro 45-65 C and `dryer_requires_unloaded`), `dryer` and `supported_actions`. `OAMS_DRYER_START OAMS=<1\|2> TARGET=<C> DURATION=<s>` heats the unit (state `heating`, then `holding`, counting down) and `OAMS_DRYER_STOP OAMS=<n>` returns it to `off`; both clamp like the plugin. `legacy` publishes none of it |
| `HELIX_MOCK_OPENAMS_LATE_LINKS` | any | With `shared`: ~10s after start, the spool links of slots 3 and 4 are written to `lane_data` and `notify_openams_spoolman_status` is sent, exercising the late refresh |

```bash
# Two OpenAMS units on one lane, klipper_openams shape
HELIX_MOCK_AMS=openams HELIX_MOCK_OPENAMS_UNITS=shared HELIX_MOCK_OPENAMS_API=legacy ./build/bin/helix-screen --test

# Twelve OpenAMS units on two hubs: the overview's cards row scrolls, and a tapped card opens
# the unit view on that unit's page (both hubs' stubs, the drying glyph)
HELIX_MOCK_AMS=openams HELIX_MOCK_OPENAMS_UNITS=fleet ./build/bin/helix-screen --test

# Simulate AFC Box Turtle
HELIX_MOCK_AMS=afc ./build/bin/helix-screen --test

# Simulate toolchanger
HELIX_MOCK_AMS=toolchanger ./build/bin/helix-screen --test

# AFC mixed topology (BT + 2x OpenAMS)
HELIX_MOCK_AMS=mixed ./build/bin/helix-screen --test

# AFC multi-unit (Box Turtle + Night Owl, 6 lanes, single toolhead)
HELIX_MOCK_AMS=multi ./build/bin/helix-screen --test
```

#### `torture` - the multi-unit stress profile

Modelled on a real user rig captured 2026-08-16. **Five** units / 16 lanes / **4**
Klipper extruders:

| Unit | Lanes | Topology | Extruder |
|------|-------|----------|----------|
| Box_Turtle Turtle_1 | lane1-4 | HUB | **extruder** |
| Toolchanger Tools | extruder1, extruder2 | PARALLEL | extruder1, extruder2 |
| ViViD Vivid_1 | lane5-8 | HUB | **extruder3** |
| EMU EMU_1 | lane9-10 | HUB | **extruder3** |
| Claymore HTLF_claymore_1 | lane11-14 | HUB | **extruder** |

Two pairs of HUB units share a nozzle, two lanes are unmapped, and the AFC tool
aliases are neither dense nor unit-ordered (T0 and T10 are absent). Only
`torture` and `stealth` have more than 3 units. In the profiles with 3 or fewer, unit cards
shrink to `#ams_card_min_width`, so there `unit_cards_row` measures `scroll.right == 0` even at
`-s tiny`. Anything that only misbehaves once that row can scroll is
unreproducible without `torture`.

```bash
HELIX_MOCK_AMS=torture ./build/bin/helix-screen --test -vv
```

#### `medusahc` - mock hardware, real backend

Unlike every other value here, the MedusaHC modes do **not** build an `AmsBackendMock`.
`MoonrakerClientMock` seeds the Klipper objects and status a real hotend changer publishes,
and `try_create_mock()` declines these values so real discovery runs and the production
`AmsBackendToolChanger` + `toolchanger_addon` drive them. That is the whole point: it is
the only way to exercise detection, dock sensors, the feeder and the step bar outside unit
tests.

They imply `--real-ams` (`cli_args.cpp`), so no second flag is needed:

```bash
HELIX_MOCK_AMS=medusahc ./build/bin/helix-screen --test -vv
```

The three values map to the configurations in
[FILAMENT_BACKEND_MEDUSAHC.md](FILAMENT_BACKEND_MEDUSAHC.md), so detection and the swap
command route are exercised at runtime and not only in the unit tests:

| Value | Objects | Phase key | Feeder | Step bar |
|-------|---------|-----------|--------|----------|
| `medusahc` | four tools: `pin_watch io` + `medusahc` + `gcode_macro T0..3` + `extruder`..`extruder3`, MHC_macros.cfg's `SET`/`DROP_TOOL`/`OPEN`/`CLOSE`/`CLEAN` and MHC_variables.cfg's `_TOOL_OFFSET`/`_GLOBAL_STATE`, `save_variables`; no `toolchanger` | `operation`: idle/changing/dropping/picking | `feeder_open` | 4 steps |
| `medusahc-ktc` | as `medusahc`, plus `toolchanger` + `tool T0..3` | as `medusahc` | `feeder_open` | 4 steps |
| `medusahc-tn` | as `medusahc` with six tools (`T0..5`, `extruder`..`extruder5`) | as `medusahc` | `feeder_open` | 4 steps |

Every variant swaps with `T<n>` and parks with `DROP_TOOL`, the machine's own commands.

A swap advances through its phases on the simulation thread over ~7s, so they arrive as
separate status frames rather than collapsing into one update. `MHC_SET`/`SET`,
`SELECT_TOOL`, bare `T<n>`, `MHC_DROP`/`_DROP` (parks and leaves the gripper open),
`DROP_TOOL`/`UNSELECT_TOOL` (parks and re-grips) and the feeder commands are all handled.
`medusahc` and `medusahc-ktc` carry four tools, `medusahc-tn` six.

The controller's state macros are served too: `gcode_macro _TOOL_OFFSET` (`t<n>_off_x/y/z`,
written by `SET_GCODE_VARIABLE MACRO=_TOOL_OFFSET`), `save_variables` (written by
`SAVE_VARIABLE`) and `gcode_macro _GLOBAL_STATE` (`max_tool`, `target_tool`, `error_state`,
`layer`, `feeder_open`). `MHC_TOOL_OFFSET T=<n>` applies tool `n`'s Z to `gcode_move` (the
mock models Z only), `MHC_LAYER_SET L=` / `_LAYER_SET L=` sets `medusahc.layer`, and
`CLEAN` / `MHC_CLEAN` brush the mounted nozzle without changing `operation` (with the head
empty they answer `MHC_CLEAN: no tool installed`).

Pause and resume follow upstream's [recovery guide](https://github.com/Irbis3D/MedusaHC/blob/main/docs/recovery.md): a failed swap while a print is active
sets `_GLOBAL_STATE.error_state`, a manual `PAUSE` saves the mounted tool as
`target_tool`, and `RESUME` while paused runs `MHC_RESUME T=<target_tool>`. That re-picks the
target (seat the hot ends first, or the pick reads the docks as ambiguous) and continues the
print once the swap succeeds, and it refuses with `MHC_RESUME: heat T<n> above 190C before
resuming` while that nozzle is at or below 190C. The mock's secondary nozzles hold fixed
readings (extruder1 150C, extruder2 248C, extruder3 200C, the rest 25C), so a recovery to T1
is refused and one to T2 goes through. A manual pause with the target still mounted resumes
at once.

A swap's `printer.gcode.script` reply waits for the swap to end, as the controller's
`_wait_for_tool()` blocks the command: lines after the swap run only then. A failure with no
print running answers with the controller's message as an error (`MHC_SET: sensors did not
confirm T<n>`, `MHC_SET: ambiguous sensor state`, `MHC_DROP: ...`) and runs nothing after it;
during a print the failure pauses it and the reply succeeds, as `_OperationPaused` does. A
swap command sent while another runs is refused with `MedusaHC is busy: <operation>`.
Beside klipper-toolchanger (`medusahc-ktc`), `toolchanger.tool_number` follows the docks as
pin_watch's `sync_toolchanger` keeps it: the docks' tool, -1 when they name none, and left
alone mid-print.

The controller variants simulate the dock pins and derive `current_tool` from them the
way Irbis3D's pin_watch extra does: -1 when the toolhead switch is released and every dock seated, a
tool when the toolhead switch is pressed and exactly that dock is vacant, -2 for anything
else. `sensor_error` and `last_error` are a separate signal, the controller's latch: an
operation that fails sets them, and only the next operation clears them, so a hot end put
back by hand makes `current_tool` definite again while `sensor_error` stays `true`.

The default `mmu` object is suppressed in these modes - it would detect Happy Hare and
stand a second AMS backend up alongside the changer.

`HELIX_MOCK_MEDUSA_SENSOR_ERROR=1` starts as if a pick of T0 failed before the screen
connected: T0 is on the carriage with its dock switch still reading seated, so
`current_tool` is -2, and the controller holds `sensor_error:
true` with `last_error` set, so the backend raises the changer fault. A swap retried in
that state fails at once with `MHC_SET: ambiguous sensor state`, as the controller does.

`HELIX_MOCK_MEDUSA_SWAP_FAIL=<n>` makes every pick of tool `n` fail the controller's sensor
check: the hot end ends on the carriage with its dock switch still pressed, `current_tool`
-2, `sensor_error: true`, `last_error: "MHC_SET: sensors did not confirm T<n>"`, the gripper
left open, and a running print paused, as `MHC_ERROR` does.
`HELIX_MOCK_MEDUSA_REDOCK_S=<s>` then has the simulated user lift that hot end back into its
dock `s` seconds after a failure (either of the two above): `current_tool` reads -1 and
`sensor_error` stays latched, the sequence a real user produces.
`tests/unit/test_toolchanger_medusahc.cpp` (`[medusahc][mock]`) pins all three.

```bash
# Swap to T2 fails, then the hot end is docked by hand 5s later
HELIX_MOCK_AMS=medusahc HELIX_MOCK_MEDUSA_SWAP_FAIL=2 HELIX_MOCK_MEDUSA_REDOCK_S=5 \
    ./build/bin/helix-screen --test -vv
```

#### `ifs-module` - mock hardware, real backend

Same rule as the MedusaHC modes: no `AmsBackendMock` is built. The mock publishes the
standalone IFS module's objects (`ifs`, `ifs_materials`, `save_variables` with
`ifs_loaded`) plus its stock-named sensors (`filament_switch_sensor lane1..4`,
`filament_switch_sensor toolhead`), so real discovery sets `AmsType::AD5X_IFS` and the
production `AmsBackendAd5xIfs` runs its module path — detection, subscription, the frame
parse, `IFS_SET_MATERIAL` writes and the `T<n>`/`IFS_*` op dispatch all get exercised at
runtime, not only in the unit tests. The default `mmu` object is suppressed (it would
win detection over the IFS objects).

`gcode_script()` handles `T<n>`, `IFS_SELECT`/`IFS_LOAD` (slot loads), `IFS_UNLOAD`,
`IFS_EJECT` (clears the lane's presence) and `IFS_SET_MATERIAL` (updates the slot
registry), with the result published on the next status notification:

```bash
HELIX_MOCK_AMS=ifs-module ./build/bin/helix-screen --test -vv
```

`HELIX_MOCK_IFS_UNACCOUNTED=1` starts it with filament at the toolhead switch and no lane
in `ifs_loaded`: the state a firmware that lost its loaded-lane record leaves behind. The
head switch is tracked apart from `ifs_loaded` (`IFS_LOAD`/`T<n>` set it, `IFS_UNLOAD` and
ejecting the loaded lane clear it), so Unload has to ask which lane is in the head.

Two more variables stage the rest of the unknown-lane states (#1324):

- `HELIX_MOCK_IFS_LANES=<lanes>`: which lanes hold filament, as 1-based digits (`3`,
  `1,3`, `none`). Default: all four.
- `HELIX_MOCK_IFS_AT_HUB=<1-4>`: the lane the module's `ifs_at_hub` record names. Default:
  none. `IFS_LOAD`/`T<n>` set it, `IFS_UNLOAD` and ejecting that lane clear it.

`HELIX_MOCK_IFS_PLUGIN_API=<version>` (for example `1.12`) adds the `ad5x_plugins` object with
that `api_version`, as Kiln OS reports it. From 1.12, `IFS_SET_MATERIAL` keeps the command's
`SPOOL_ID=`, `VENDOR=`, `NAME=`, `FILAMENT_ID=` and `BED_TEMP=` (empty clears, left out
keeps): `ifs_materials` states them
per slot (null when unset) and the slot's `lane_data` record carries them the way Kiln's
`kiln_lanes` writes it, so the backend's firmware-writes-`lane_data` path runs.

`_IFS_CLEAR_EXTRUDER` empties the toolhead switch and changes no record. A script carrying
several commands, one per line, runs each.

```bash
# Unload offers lane 3, the only one holding filament, plus Clear extruder only and Cancel
HELIX_MOCK_AMS=ifs-module HELIX_MOCK_IFS_UNACCOUNTED=1 HELIX_MOCK_IFS_LANES=3 \
  ./build/bin/helix-screen --test -vv
# Unload lists lanes 1, 2 and 4, plus Clear extruder only and Cancel
HELIX_MOCK_AMS=ifs-module HELIX_MOCK_IFS_UNACCOUNTED=1 HELIX_MOCK_IFS_LANES=1,2,4 \
  ./build/bin/helix-screen --test -vv
# Unload sends IFS_UNLOAD SLOT=2 without asking
HELIX_MOCK_AMS=ifs-module HELIX_MOCK_IFS_UNACCOUNTED=1 HELIX_MOCK_IFS_AT_HUB=2 \
  ./build/bin/helix-screen --test -vv
```

#### `cfs` - mock hardware, real backend

Same rule as the modes above: no `AmsBackendMock` is built. The mock publishes the
stock K1 `box` status object (bay states, `map`, vendor/color/material arrays), so real
discovery sets `AmsType::CFS` and the production `AmsBackendCfs` runs its full path.
Pair with `HELIX_MOCK_PRINTER=k1` to latch the K1 stock dialect the cutter and chute
calibration gate on. The `k2` persona instead defines the stock K2 macros
`BELT_TENSION` and `CALIBRATE_CUT_POS`, so its calibration section shows Tension Belts
and Calibrate Cutter; any other persona hides the section.

`gcode_script()` answers `BOX_FIND_CUT_POS` (streams the verified terminal response
lines on a short timer: `Found cut position y: …`, `MODIFY_BOX_CFG: success, …`,
`SAVE_BOX_CFG ok: …`) and `BOX_CUSTOM_COMMAND CMD=…` (`XYZ_ZERO`, `COORDINATES_ADJUST_PREPARE`,
`COORDINATES_ADJUST_SAVE_POS`, `Y_SAFE`), with park/extrude geometry scaled off the
persona envelope so a K1 Max persona reproduces the captured 291.5/304.0 values. The
chute jog script rides the existing `SAVE_GCODE_STATE`/`G91`/`G0` simulation, so the
live X and Y readouts move as the overlay jogs.

```bash
HELIX_MOCK_PRINTER=k1 HELIX_MOCK_AMS=cfs ./build/bin/helix-screen --test -vv
```

`HELIX_MOCK_CFS_BOXES` lists the box addresses on the bus, e.g. `1,2,3,4` for a full chain
or `1,3` for a chain with box 2 off the bus (it shows as an absent unit). Box 1 is always
present and carries the one spool; the others are empty. Default: box 1 only. `none` is a
K2 with no CFS attached: `box` is still published and every address reads `"None"`, so
the backend runs external-spool-only and the UI shows no filament system
(`FILAMENT_BACKEND_CFS.md` § No CFS on the bus):

```bash
HELIX_MOCK_PRINTER=k2 HELIX_MOCK_CFS_BOXES=none ./build/bin/helix-screen --test -vv
```

`HELIX_MOCK_CFS_FORK=1` publishes the community box.py's flat frame instead of the stock
one: `api_version` 1, `api_revision` 4 (so tool remap is the `BOX_PRINT_MAP` pre-print send),
one `slots[]` entry per bay of each box `HELIX_MOCK_CFS_BOXES` lists (box 1's four bays hold
PLA, PLA, PETG and ABS; the others are empty), and the `external: true` holder numbered
past the last bay, so Filament Mapping offers the external spool. The holder reads
`present: false` with no material, as an empty one does. `boxes[]` lists each box online,
and `printer.gcode.help` lists the fork's `NOZZLE_CLEAN`. The link state
offers the Communication Test; `HELIX_MOCK_CFS_OFFLINE=<addresses>` (`2`, `24`) marks
those boxes not answering, so the test fails naming them. The box gcode is not simulated in
this mode, and `HELIX_MOCK_CFS_BOXES=none` is not: box 1 is always on the bus here.

`HELIX_MOCK_CFS_OPERATION=<step>` (with `HELIX_MOCK_CFS_FORK=1`) publishes `box.operation` as a
swap in progress: `heat, cut, unload, load, heat, purge` with the first step of that name
running (`heat`, `cut`, `unload`, `load` or `purge`) and the earlier ones done. `homing` is
that swap started with no step begun (the printer homes before `heat`), `pull` an External
unload waiting at its `pull` step for the user, and `waiting` a print's External -> bay change
stopped at `pull` with the module's instruction in `message`. The frame is static, so it shows
the step bar a panel opened mid-run draws. Unset, `operation` is `null`: the key is there and
no command runs.

```bash
HELIX_MOCK_PRINTER=k2 HELIX_MOCK_CFS_FORK=1 ./build/bin/helix-screen --test -s 800x480 -vv
```

`HELIX_MOCK_CFS_FORK=k2plus` is the same frame for a K2 Plus with named third-party spools in
box 1 (Elegoo Rapid PLA+ white, Creality PLA red, Polymaker PolyLite ASA black, Elegoo ASA black),
lane 2 loaded and the fork's swap plan empty for it (the loaded lane has no twin).
It also publishes `helix_pa_gauge`, so Pressure Advance measures on this rig.
`HELIX_MOCK_CFS_RUNOUT=<bays>` fills that plan: the bays a runout of lane 2 may switch to,
0-based and comma-separated, the first being where it goes. `HELIX_MOCK_CFS_RUNOUT=0` makes
lane 1 lane 2's backup, and the AMS panel's Endless Spool chip reads `2»1`.

```bash
HELIX_MOCK_PRINTER=k2 HELIX_MOCK_CFS_FORK=k2plus HELIX_MOCK_CFS_RUNOUT=0 ./build/bin/helix-screen --test -vv
```

`HELIX_MOCK_CFS_CLOG` adds the fork's `load_path.clog_detection` to that frame, so the clog
meter has the box detector to read: `off` is enabled but not counting (state `inactive`, as an
external spool or a runout's tube tail leaves it), `counting` has the extruder 20 mm into the
80 mm threshold, `tripped` is past it with `triggered` set. Unset, the frame carries none.

```bash
HELIX_MOCK_PRINTER=k2 HELIX_MOCK_CFS_FORK=1 HELIX_MOCK_CFS_CLOG=counting ./build/bin/helix-screen --test -vv
```

**Multi-extruder and tool testing:** Setting `HELIX_MOCK_AMS=toolchanger` also creates multiple tool definitions and extruders in the mock environment. Multiple extruders (extruder, extruder1, etc.) and tools are auto-discovered from Klipper objects at runtime, so no separate env var is needed to control extruder count. The toolchanger mock provides a complete multi-tool, multi-extruder test environment.

**Per-tool offsets:** each `tool T{n}` serves live `gcode_x_offset` / `gcode_y_offset` / `gcode_z_offset`, seeded distinct per tool *and* per axis (T{n}: x = 0.100·n, y = −0.050·n, z = −0.025·n; T0 is zero everywhere) so a display that shows every tool the same number, or X where Z belongs, cannot look right. `SET_TOOL_PARAMETER T=<n> PARAMETER=gcode_{x,y,z}_offset VALUE=<mm>` moves one axis live and republishes only that field; `SAVE_TOOL_PARAMETER` stages it under `configfile.save_config_pending_items["tool T<n>"]`; `SAVE_CONFIG` commits and restarts; a restart (`RESTART` or `printer.restart`) reverts anything not committed.

**Automatic tool offset calibration:** the toolchanger persona also advertises
`gcode_macro CALIBRATE_TOOL_OFFSETS` (and `tools_calibrate`), so the Tool Offsets calibration
screen is reachable. Sending that macro through `printer.gcode.script` runs a simulated
calibration on an `lv_timer`: the rpc is answered only when the run is over (the real macro
blocks Klipper), and along the way the mock prints what the firmware prints — `Selected tool
N (TN)` per tool with a `toolchanger.tool_number` republish, the probe's `Probe made contact`
lines, `Sensor location at x,y,z` for the first tool and `Tool offset is x,y,z` for the
others — and writes each measured tool's X/Y/Z exactly as `_SAVE_TOOL_OFFSET` does (live +
staged for SAVE_CONFIG). The macro's `gcode_macro` section, `description:` included, is in
`configfile.config`, so `MacroParamCache` carries the panel's instruction text as it does every
other macro description.
`HELIX_MOCK_TOOL_CAL_FAIL=<n>` makes tool `n`'s pass fail with the probe tolerance error, for
the failure path.

**Snapmaker U1 toolhead offset calibration:** the `snapmaker_u1` persona lists the
`_EXTRUDER_OFFSET_ACTION_*` hook macros, so the **Tool Offsets** entry (Advanced, and the
Controls panel) starts the U1's guided calibration. Each `EXTRUDER_OFFSET_ACTION_*` command answers about a second later, every
step but PRESTART is refused with the firmware's coded fault until PRESTART has run, and a
head's PROBE_CALIBRATE moves its `extruder_offset`, which `printer.objects.query` reports.
`HELIX_MOCK_NOZZLE_CAL_PLATE_REFUSE=<n>` makes the first `n` plate checks report the PEI sheet
still on the bed; `HELIX_MOCK_NOZZLE_CAL_FAIL=<n>` fails head `n`'s probe.
`HELIX_MOCK_NOZZLE_CAL_HELD=1` starts with the state already held, as another screen's run
would leave it, so the connect-time "End it now?" prompt shows.
`tests/unit/test_mock_nozzle_offset_calibration.cpp` pins it.

### `HELIX_MOCK_HH_DEVELOPMENT`

`1` makes the Happy Hare mock hardware (the default persona's `mmu`) also publish what
only Happy Hare's development branch has: `printer.mmu.drying` (one `null` per unit) and
`[mmu_parameters] endless_spool_auto_groups: 1`, which makes the endless spool groups
read-only, and Happy Hare 4.3's `printer.mmu.homing` (the sensor a load's homing move seeks:
the extruder entry from the bowden, the toolhead sensor past it, else `null`). Unset, the mock is Happy Hare 4.2.0 as released, with `gate_remaining_weight` and
`gate_initial_weight`. `tests/unit/test_mock_real_ams_backends.cpp` pins both. With the
variable set, a running cycle fills its `drying` entry.
A pause (`HELIX_MOCK_AMS_FILL=prepfault`) also carries 4.3's `hotend_off_time` (10 minutes
after the pause, while locked) and `idle_timeout_time` (20 hours), on the mock's reactor
clock, so the paused print card and the recovery dialog count down.

Either way, the Happy Hare mock publishes `save_variables` with Happy Hare's statistics: swap
totals and phase times, a health entry per gate (gate 2 slipping, gate 3 unmeasured) and three
counters, the cutter blade one past its limit. `MMU_STATS COUNTER=<name> RESET=1` zeroes one.
The AFC rigs (`HELIX_MOCK_AMS=afc` and the multi-unit modes) seed the `afc_stats` database
namespace: the blade 200 cuts short of AFC's default threshold, toolchange and error counts,
summed times and each lane's load count. `AFC_CHANGE_BLADE` zeroes the blade.

### `HELIX_MOCK_HH_SENSOR_CONFLICT`, `HELIX_MOCK_HH_SENSOR_DISABLED`, `HELIX_MOCK_HH_HOMING`

The Happy Hare mock's `printer.mmu.sensors` follows its position: `mmu_entry` for the selected
gate, `mmu_shared_exit` (and v3's `mmu_gate`) from `filament_pos` 1, `extruder` from 5,
`toolhead` from 8, plus each gate's `mmu_entry_N`.

- `HELIX_MOCK_HH_SENSOR_CONFLICT=<name>` makes that sensor read the opposite of the position
  (`toolhead` on the loaded default: the tip stops short of the toolhead and its band shows the
  amber "!" after 2 s).
- `HELIX_MOCK_HH_SENSOR_DISABLED=<name>` publishes it as `null` (disabled).
- `HELIX_MOCK_HH_HOMING=<name>` holds a homing move on it in `printer.mmu.homing`, for a
  screenshot of the pulsing ring around that sensor's band; it needs `HELIX_MOCK_HH_DEVELOPMENT=1`, as `homing` is 4.3's.

`tests/unit/test_mock_real_ams_backends.cpp` pins all three.

### `HELIX_MOCK_HH_DRYING`

`TEMP,MINUTES,HUMIDITY` (for example `35,300,15`) starts the Happy Hare mock's dryer with a
cycle already running, as one started from another console or a macro before HelixScreen
connected: `drying_state` shows every gate drying and nothing has been printed about it, so
the backend asks with a bare `MMU_HEATER` and reads the report that prints. The default
persona's unit has a filament heater (`mmu_heater`) whenever it has its dryer sensor, and its
`MMU_HEATER` takes `DRY=1 TEMP= TIMER= HUMIDITY=`, `STOP=1` and the bare status form, printing
Happy Hare 4's wording to the console. `tests/unit/test_mock_real_ams_backends.cpp` pins it.

### `HELIX_MOCK_HH_DISABLED` / `HELIX_MOCK_HH_UNHOMED`

`1` starts the Happy Hare mock switched off (`enabled` false, as after `MMU ENABLE=0`), or with
its selector not homed (`is_homed` false). The mock answers `MMU ENABLE=0/1`, refuses every
other `MMU_*` and `T<n>` while off with Happy Hare's own message, loses the selector's homing
on `MMU ENABLE=0` and `MMU_MOTORS_OFF`, and gets it back on `MMU_HOME`.

`HELIX_MOCK_HH_FILAMENT_POS=<0-10>` starts with gate 0's filament standing at that Happy Hare
`filament_pos` (3 in the bowden, 5 at the extruder entry, 8 at the toolhead sensor), as an
interrupted load leaves it, for looking at the path canvas at one position.

The mock's `mmu` frames carry only the fields the client subscribed (Moonraker's behavior):
a field the backend reads but does not subscribe is missing in `--test` as it is on a printer.
Its loads and unloads publish `bowden_progress` while the filament crosses the bowden.

### `HELIX_MOCK_AMS_STATE`

Select the mock AMS visual scenario.

| Property | Value |
|----------|-------|
| **Values** | `idle`, `loading`, `error`, `bypass`, `unaccounted`, `hubstrand`, `hubjam`, `headstrand`, `grade`, `blocked`, `disconnected`, `feeder`, `finishes`, `translucent`, `multicolor` |
| **Default** | `idle` (slot 0 loaded, slot 3 empty, others available) |
| **File** | `src/printer/ams_backend.cpp` |

| Value | What it shows |
|-------|---------------|
| *(unset)* / `idle` | Default idle state. Any other value keeps the default persona on `AmsBackendMock` (see `HELIX_MOCK_AMS`) |
| `loading` | Active load in progress with realistic segment animation |
| `error` | Slot errors visible; buffer fault also shown when combined with `afc` mode |
| `bypass` | Bypass mode active |
| `unaccounted` | Filament at the toolhead that no lane accounts for (drives the print-start gate warning) |
| `headstrand` | With an AFC mock: no lane is loaded and the toolhead sensor still reads filament. The path marks the toolhead band and its run into the nozzle as a fault, the status line says so, and a tap on the head opens the "Filament in the toolhead" prompt. The mock publishes AFC's `virtual_bypass` sensor in this state, since the prompt offers the bypass only where AFC drives one |
| `hubstrand` | With an AFC mock (`HELIX_MOCK_AMS=afc`, `afc_ace`, ...): no lane is loaded and the hub sensor still reads filament, the strand a failed load leaves behind. AFC refuses every load with "Hub not clear"; after the reading holds 2 s the path marks the hub box and its output sensor band as the fault (nothing below the hub fills), and the status line says to clear the hub |
| `hubjam` | With an AFC mock and a lane loaded: the next tool change unloads that lane but leaves its tip in the hub, so the new lane's load is refused with "Hub not clear" (AFC's `!!` line included). `LANE_MOVE` of that lane with a negative distance clears the hub, and any lane's positive one blocks it again; a retract of another lane leaves the strand where it is. Each `LANE_MOVE` reports Moving, then Idle, as AFC does. `ctl demo recovery-fault-hub-blocked` drives it to the hub-blocked fault dialog |
| `blocked` | Lane 2 reports BLOCKED (jammed) with no error object, the QIDI Box shape: error-red on the lane bar, spool glow and unit card badge |
| `feeder` | Lane 3's filament waits at its feeder: its entry sensor reads it, its toolhead has not taken it (`PREP`). Shows the PARALLEL entry band with `HELIX_MOCK_AMS=snapmaker` |
| `disconnected` | The last unit reports itself offline: its overview card ghosts with a "Disconnected" chip, and the detail header carries the chip. With one unit, the AMS panel header does |
| `finishes` | One lane per swatch finish (silk, marble, sparkle, matte) plus a three-colour silk and a two-colour lane, repeating across the lanes, named for their colours and unlinked from Spoolman: every surface that paints a spool shows each (`docs/devel/COLOR_SWATCHES.md`) |
| `multicolor` | Every lane holds a multi-color spool, cycling three-color coaxial, three-color gradient and two-color coaxial: the colors inside each lane's tube on the filament path (`docs/devel/FILAMENT_PATH_CANVAS.md` § "Multi-color filament") |
| `translucent` | Lane 1 (loaded) holds a translucent red PETG and lane 2 a clear PETG, both `SlotInfo::translucent` and unlinked from Spoolman: the checkerboard on every surface that paints a spool, beside opaque lanes (`docs/devel/COLOR_SWATCHES.md` § "Translucent filament") |
| `absent` | The last unit's bays are reserved but its box is not on the bus: its slots take the disabled state, and a unit drawn from its baked art dims each spool |
| `grade` | Every lane holds `PLA-CF` instead of its usual filament — same compat group, so the mapper routes a PLA tool exactly as before and the print-start **grade** dialog is what fires. All four lanes, not one, because a tool lands on a lane by colour and then by positional fallback over the file's whole palette |

```bash
# Show error states (slot errors + buffer fault)
HELIX_MOCK_AMS_STATE=error ./build/bin/helix-screen --test

# Show realistic loading animation
HELIX_MOCK_AMS_STATE=loading ./build/bin/helix-screen --test

# Show bypass mode
HELIX_MOCK_AMS_STATE=bypass ./build/bin/helix-screen --test

# Filled-grade lanes: drives the "Filament Grade Mismatch" print-start dialog.
# Open any PLA file (xyz-10mm-calibration-cube) and tap Print.
HELIX_MOCK_AMS_STATE=grade ./build/bin/helix-screen --test -vv

# Combine with topology selection
HELIX_MOCK_AMS=afc HELIX_MOCK_AMS_STATE=error ./build/bin/helix-screen --test
HELIX_MOCK_AMS_UNITS=4,2 HELIX_MOCK_AMS_STATE=loading ./build/bin/helix-screen --test
```


### `HELIX_MOCK_AFC_SLOW_MOVES`

With an AFC mock (`HELIX_MOCK_AMS=afc`, `afc_ace`, ...), any value slows the mock's loads and unloads to watch the path's moving filament tip: a load reaches the hub after 2 s and the toolhead after 10 s, an unload takes 10 s. Unset (the default), a move completes in 1.5 s.

### `HELIX_MOCK_AFC_GCODE_AT`

`<seconds>:<gcode>` on an AFC mock rig runs one AFC command that many seconds after start, as a console line would (`6:AFC_ADD_MAPPING LANE=lane1 MAP=T7`), so a screen open on the rig can be watched changing. The mock answers `AFC_ADD_MAPPING` and `AFC_REMOVE_MAPPING` by adding a tool to or removing one from the lane's list.

### `HELIX_MOCK_AMS_FILL`

Each lane's remaining weight on the mock backend, as a comma-separated list of percentages of its spool (`100,50,10,100`); `empty` clears that lane to a bare bay with nothing known about a spool; `ghost` takes the spool out but keeps what is known about it (a ghosted lane). `prepfault` faults that lane at its prep sensor, the pause a runout with no lane to switch to leaves: the mock backend marks it directly, the AFC mocks publish AFC's prep runout sentence, and the Happy Hare mocks (`hh_*`, `kms`, the default) pause locked on that gate with Happy Hare 4.2's `mmu_entry` runout reason, so a unit's drawn prep region lights through the production backend. The AFC Box Turtle mock (`HELIX_MOCK_AMS=afc`) reads `empty` and `ghost` too, and also `loadfault`: the lane stands in error with AFC's sentence for a lane that never reached its load sensor, one line per faulted lane. `toolfault` puts AFC in error with the loaded lane short of the toolhead's post-gear sensor. `unset` (AFC rigs) keeps the lane's spool in with nothing known about it, no material and no Spoolman link, so its label asks for a material. `m:<material>` (AFC rigs) gives the lane that material, as in `HELIX_MOCK_AMS_FILL="m:Silk PLA,m:PETG-CF"`. `staging` (AFC rigs) has the lane's spool in and its filament not yet at the load sensor: an ACE's lane already reads `Loaded`, as AFC_ACE.py marks it, any other unit's `None`. `tools:<N>` (AFC rigs) gives the lane N tools through AFC multiple tool mapping: its own plus N-1 more; `tools:<N>@<T>` makes T its own. `+` joins several settings for one lane (`tools:3@12+m:Silk PLA`). Lanes past the list keep their own. Shows how full each spool is drawn, on the drawn tray and on a unit's baked art.

| Property | Value |
|----------|-------|
| **Values** | Comma-separated percentages, first lane first |
| **Default** | Unset: each lane keeps the mock's sample weight |
| **File** | `src/printer/ams_backend.cpp` |

```bash
HELIX_MOCK_AMS_UNITS=4,2 HELIX_MOCK_AMS_FILL=100,50,10,100 ./build/bin/helix-screen --test
```


### `HELIX_MOCK_BATCH_FAIL_SLOT`

Make one feeder channel fail its batch operation. When the mock client simulates
a Snapmaker U1 `AUTO_FEEDING` / `AUTO_FEEDING_BATCH` line for extruder `n`, that
channel terminates in `load_fail` / `unload_fail` instead of `load_finish` /
`unload_finish`, so failure paths (the batch cursor stopping, the firmware
interlock clear) are reachable in tests and `--test` runs.

| Property | Value |
|----------|-------|
| **Values** | Extruder index `0`-`3` |
| **Default** | unset (every channel reaches its success terminal) |
| **File** | `src/mock/moonraker_client_mock.cpp` |

```bash
# Head 1 fails its load while heads 0 and 2 succeed
HELIX_MOCK_BATCH_FAIL_SLOT=1 ./build/bin/helix-screen --test
```

### `HELIX_MOCK_FF_VDS`

A Flashforge VDS dryer on the ff-vds Klipper module: the `ff_vds` status object, two chambers
and the `VDS_DRY`, `VDS_STOP` and `VDS_AUTO_DEHUMIDIFY` commands (`CHAMBER=A|B|BOTH`, with
ff-vds's own argument errors: `TEMP` 45..85, `MINUTES` 60..2880, `ENABLE` 0 or 1).

| Property | Value |
|----------|-------|
| **Values** | `1` normal; `offline` (`connected: false`, `error: "no answer on /dev/ttyUSB0"`, no chamber readings); `fault` (chamber B reports `faults: ["thermistor"]`, `fault_codes: ["E007"]`) |
| **Default** | Unset: no `ff_vds` object, every persona unchanged |
| **File** | `src/mock/moonraker_client_mock_ff_vds.cpp` |

Chambers start idle at 24 C and 40 % RH. While drying, the temperature climbs toward the target
by 1 C per simulated 10 s, humidity falls 1 % RH per simulated minute and `remaining_minutes`
counts down; the chamber goes idle at 0. Everything runs at the `--sim-speed` rate.
`VDS_AUTO_DEHUMIDIFY ENABLE=1` runs a chamber as `dehumidifying` while its humidity is above
the VDS limit (config A 50 %, B 30 %); `ENABLE=0` also stops a running chamber.

```bash
# The AD5X with its filament system plus a VDS
HELIX_MOCK_FF_VDS=1 ./build/bin/helix-screen --test
# No filament system, only the VDS
HELIX_MOCK_AMS=none HELIX_MOCK_FF_VDS=1 ./build/bin/helix-screen --test
```

### `HELIX_MOCK_LANETAG`

lanetag-klipper's screen contract (contract 1.0, and 1.1 under `registry`): the
`lanetag_klipper` status object, the `printer.lanetag_klipper.*` endpoints a screen calls
(`screen`, `assign`, `consumed`, `cancel`, `rescan`, `prompt`, `create_spool`, `write`,
`write_cancel`) and the per-client screen lease, on the simulation clock. It offers a pending
scan to four slots, `lane1` to `lane4`. The registry endpoints (`spools`, `spool`, `spool_set`,
`spool_lane`, `spool_archive`, `spool_delete`, `export_spoolman`) answer only under `registry`.

| Property | Value |
|----------|-------|
| **Values** | `1` on; `pa` also publishes `pa_override: true`; `scan` starts with a tag waiting for a slot; `registry` serves the local spool registry (`registry: active`) with six spools and the mock Spoolman off; `registry-spoolman` serves them read-only (`registry: spoolman`) beside the mock Spoolman |
| **Default** | Unset: no `lanetag_klipper` object, and the endpoints answer "Method not found" |
| **File** | `src/mock/moonraker_client_mock_lanetag.cpp`, the producer in `src/mock/lanetag_mock_producer.cpp` |

`NFC_TEST_SCAN [UID=] [MATERIAL=] [COLOR=] [TITLE=] [SPOOL=]` is a mock-only command that reads
a tag (a generic PETG by default) and offers it. The contract vectors in
`tests/fixtures/lanetag/1.x/` replay against the same producer.

```bash
HELIX_MOCK_LANETAG=scan ./build/bin/helix-screen --test
```

`HELIX_MOCK_LANETAG=registry` seeds six spools: Polymaker PolyTerra PLA in `lane1` and Prusament PETG in
`lane2`, an eSun PLA+ with a tag, a Sunlu multi-color silk, an Overture TPU with 22 g left and an
archived Bambu Lab PLA. `HELIX_MOCK_LANETAG=registry-spoolman` seeds the same six spools with
`registry: spoolman` and the mock Spoolman on, so the Spoolman settings screen offers "Copy local
spools to Spoolman"; `export_spoolman` then copies one spool a second, each copied spool is
archived with an `exported` ref, and lanes holding it follow. Under `registry` the mock reports no Spoolman (`server.info`, `server.spoolman.*`), because a
printer has one tracker. `NFC_TEST_SCAN` then offers a tag that has no spool, and `create_spool`
makes one. Edits are held in memory only.

### `HELIX_MOCK_AFC_TAGS`

On an AFC mock rig (`HELIX_MOCK_AMS=afc`), publishes the same tag reader the `lane_status` mock has
(`lane_tags mock_reader`: a reader per lane, a tag seated on `lane1`), and `AFC.spoolman` reports a Spoolman, so picks save and the Spoolman tag pairing
flow runs on the production `AmsBackendAfc`.

| Property | Value |
|----------|-------|
| **Values** | `1` |
| **Default** | Unset: no tag reader |
| **File** | `src/mock/moonraker_client_mock_lane_status.cpp` |

```bash
HELIX_MOCK_AMS=afc HELIX_MOCK_AFC_TAGS=1 ./build/bin/helix-screen --test
```

### `HELIX_MOCK_DRYER`

Enable filament dryer simulation in mock mode.

| Property | Value |
|----------|-------|
| **Values** | `1` or `true` |
| **Default** | Disabled |
| **File** | `src/printer/ams_backend.cpp` |

```bash
# Enable mock dryer
HELIX_MOCK_DRYER=1 ./build/bin/helix-screen --test
```

### `HELIX_MOCK_DRYER_SPEED`

Speed multiplier for dryer simulation (for faster testing).

| Property | Value |
|----------|-------|
| **Values** | Integer multiplier (e.g., `2` = 2x speed) |
| **Default** | `1` (real-time) |
| **File** | `src/printer/ams_backend_mock.cpp` |

```bash
# Run dryer simulation at 10x speed
HELIX_MOCK_DRYER=1 HELIX_MOCK_DRYER_SPEED=10 ./build/bin/helix-screen --test
```

### `HELIX_MOCK_DRYER_HUMIDITY_TARGET`

Make the mock dryer take a humidity target, the way a Happy Hare 4 dryer does
(`DryerInfo::supports_humidity_target`). The environment overlay then shows its
optional **Target RH** field beside Minutes; unset, the field stays hidden, as on
Happy Hare 3 and every other dryer. The mock logs the target and runs its normal
timed cycle.

| Property | Value |
|----------|-------|
| **Values** | `1` / `true` to enable; `0` / `false` or unset to disable |
| **Default** | unset (no humidity target) |
| **File** | `src/printer/ams_backend.cpp` |

```bash
HELIX_MOCK_DRYER=1 HELIX_MOCK_DRYER_HUMIDITY_TARGET=1 ./build/bin/helix-screen --test
```

Reach the field from the AMS panel's environment indicator (`ctl demo ams`, then
`ctl click env_indicator`). Blank, it sends no target and the printer's own
default applies; the placeholder shows that default when the mock reports one
(`HELIX_MOCK_DRYER_DEFAULT_HUMIDITY`), else `auto`.

### `HELIX_MOCK_DRYER_DEFAULT_HUMIDITY`

The target, in %RH, the mock dryer reports applying to a start that names none
(`DryerInfo::default_humidity_target`), the way Happy Hare 4 reports
`heater_default_dry_humidity`. Only shown with `HELIX_MOCK_DRYER_HUMIDITY_TARGET`.

| Property | Value |
|----------|-------|
| **Values** | a positive number, e.g. `25` |
| **Default** | unset (the field's placeholder reads `auto`) |
| **File** | `src/printer/ams_backend.cpp` |

```bash
HELIX_MOCK_DRYER=1 HELIX_MOCK_DRYER_HUMIDITY_TARGET=1 HELIX_MOCK_DRYER_DEFAULT_HUMIDITY=25 ./build/bin/helix-screen --test
```

### `HELIX_MOCK_DRYING`

Start a live *active* drying session at boot (55 °C target, 6 h session already 2 h in,
so 4 h remain) so the environment
overlay renders its drying state and the countdown actually ticks down. Uses the
real mock countdown thread, so it honors `HELIX_MOCK_DRYER_SPEED`. Requires
`HELIX_MOCK_DRYER=1`.

| Property | Value |
|----------|-------|
| **Values** | Set (any value) to start drying; unset for idle |
| **Default** | unset (dryer idle) |
| **File** | `src/printer/ams_backend.cpp` |

```bash
# Active drying, ticking at 10x, no humidity sensor, 600x480
HELIX_SCREEN_SIZE=600x480 HELIX_MOCK_DRYER=1 HELIX_MOCK_DRYING=1 \
  HELIX_MOCK_DRYER_SPEED=10 ./build/bin/helix-screen --test &
./build/bin/helix-screen ctl demo ams
```

### `HELIX_MOCK_NO_HUMIDITY`

Simulate a filament unit with no humidity sensor (e.g. a Happy Hare dryer). The
environment overlay then shows the temp-only layout instead of the temp +
humidity + comfort-ranges layout. Useful for verifying both overlay states.

| Property | Value |
|----------|-------|
| **Values** | Set (any value) to disable humidity; unset to keep humidity |
| **Default** | unset (humidity sensor present) |
| **File** | `src/printer/ams_backend_mock.cpp` |

```bash
# No humidity sensor + active dryer at 600x480
HELIX_SCREEN_SIZE=600x480 HELIX_MOCK_DRYER=1 HELIX_MOCK_NO_HUMIDITY=1 \
  ./build/bin/helix-screen --test
```

### `HELIX_MOCK_SPOOLMAN`

Enable or disable mock Spoolman integration. When disabled, `get_spoolman_status()` reports as disconnected.

| Property | Value |
|----------|-------|
| **Values** | `0` or `off` to disable; any other value keeps enabled |
| **Default** | Enabled (mock Spoolman always connected in test mode) |
| **File** | `src/mock/moonraker_client_mock.cpp` (set via `src/application/moonraker_manager.cpp`) |

```bash
# Disable mock Spoolman to test "no Spoolman" scenarios
HELIX_MOCK_SPOOLMAN=0 ./build/bin/helix-screen --test
```

### `HELIX_MOCK_SPOOLMAN_SPOOLS`

Pad the mock Spoolman inventory with deterministic synthetic spools, so search/filter
cost in the spool pickers can be measured at realistic inventory sizes. The hand-written
inventory tops out at 19 spools; real Spoolman databases run to hundreds. Padding only
extends the inventory - the curated spools the mock backends link against keep their ids.

| Property | Value |
|----------|-------|
| **Values** | integer target count (clamped to 5000) |
| **Default** | 19 (unset - no padding) |
| **File** | `src/mock/moonraker_client_mock_spoolman.cpp` (`init_mock_spools`) |

```bash
# Measure picker search cost against a 300-spool inventory
HELIX_MOCK_SPOOLMAN_SPOOLS=300 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_SPOOLMAN_DB_SEARCH`

Turn off the mock Spoolman's SpoolmanDB search route (`/v1/external/filament/search`), so
it answers 404 the way a Spoolman older than 0.26.0 does. The spool wizard then hides its
catalog search.

| Property | Value |
|----------|-------|
| **Values** | `0` turns the route off; anything else, or unset, leaves it on |
| **Default** | on |
| **File** | `src/mock/moonraker_client_mock_spoolman.cpp` (`MockSpoolmanServer`) |

```bash
HELIX_MOCK_SPOOLMAN_DB_SEARCH=0 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_SPOOLMAN_DB_SEARCH_LATENCY_MS`

Delay the mock Spoolman's SpoolmanDB search answers and deliver them from a worker
thread, the way a real response arrives on the WebSocket thread. Use it to watch the
spool wizard's search drop superseded answers and parse off the UI thread
(`-vv` logs each step: keystroke, request sent, parsed, rows applied).

| Property | Value |
|----------|-------|
| **Values** | milliseconds, 0-10000 |
| **Default** | 0 (answers at once, on the calling thread) |
| **File** | `src/mock/moonraker_client_mock_server.cpp` (`server.spoolman.proxy`) |

```bash
HELIX_MOCK_SPOOLMAN_DB_SEARCH_LATENCY_MS=150 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_SPOOLMAN_VERSION`

The version the mock Spoolman reports on `GET /v1/info`. From `0.27.0` it serves the tag
table routes (`GET /v1/spool?tag=`, `POST /v1/spool/{id}/tag`,
`DELETE /v1/spool/{id}/tag/{uid}`); below it the tag filter is ignored and the routes
answer 404, so tag pairings go to Moonraker's database instead.

| Property | Value |
|----------|-------|
| **Values** | a Spoolman version string, such as `0.26.1` |
| **Default** | `0.27.0` |
| **File** | `src/mock/moonraker_client_mock_spoolman.cpp` (`MockSpoolmanServer`) |

```bash
HELIX_MOCK_SPOOLMAN_VERSION=0.26.1 HELIX_MOCK_AMS=lane_status ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_FILAMENT_SENSORS`

Configure custom filament sensor configurations for testing.

| Property | Value |
|----------|-------|
| **Values** | Comma-separated `type:name` pairs, or `"none"` |
| **Default** | Single runout switch sensor |
| **File** | `src/mock/moonraker_client_mock_discovery.cpp` |

**Sensor Types:**
- `switch` - Simple on/off runout switch
- `motion` - Motion-based encoder sensor

```bash
# Multiple sensors
HELIX_MOCK_FILAMENT_SENSORS="switch:fsensor,motion:encoder" ./build/bin/helix-screen --test

# No sensors
HELIX_MOCK_FILAMENT_SENSORS=none ./build/bin/helix-screen --test
```

### `HELIX_MOCK_FILAMENT_STATE`

Set the initial state of filament sensors.

| Property | Value |
|----------|-------|
| **Values** | `sensor_name:state`, comma-separated. `state` is `detected`, `empty`, or `disabled` (Klipper reports the sensor stood down, `enabled: false`) |
| **Default** | Detected |
| **File** | `src/mock/moonraker_client_mock.cpp` |

```bash
# Start with empty filament sensor
HELIX_MOCK_FILAMENT_STATE="fsensor:empty" ./build/bin/helix-screen --test
```

The Clog Detection tile reading a plain `filament_motion_sensor` (#1823): `HELIX_MOCK_AMS=none`
keeps the default mock's Happy Hare encoder from outranking the sensor.

```bash
# OK (armed, filament moving)
HELIX_MOCK_AMS=none HELIX_MOCK_FILAMENT_SENSORS="motion:encoder" ./build/bin/helix-screen --test
# Jammed
HELIX_MOCK_AMS=none HELIX_MOCK_FILAMENT_SENSORS="motion:encoder" HELIX_MOCK_FILAMENT_STATE="encoder:empty" ./build/bin/helix-screen --test
# Disarmed
HELIX_MOCK_AMS=none HELIX_MOCK_FILAMENT_SENSORS="motion:encoder" HELIX_MOCK_FILAMENT_STATE="encoder:disabled" ./build/bin/helix-screen --test
```

### `HELIX_FORCE_RUNOUT_MODAL`

Force the filament runout guidance modal to appear even when an AMS/MMU system is present. Normally, runout modals are suppressed for AMS systems because filament runout during swaps is expected behavior.

| Property | Value |
|----------|-------|
| **Values** | `1` (enable), unset (normal behavior) |
| **Default** | Unset (modal suppressed with AMS) |
| **File** | `src/settings/runtime_config.cpp` |

```bash
# Force runout modal with real AMS system
HELIX_FORCE_RUNOUT_MODAL=1 ./build/bin/helix-screen

# In test mode, use --no-ams instead (simpler)
./build/bin/helix-screen --test --no-ams
```

**Note:** In test mode, a mock AMS is created by default (4 gates). Use `--no-ams` flag to disable the mock AMS, which enables runout modal testing without needing this environment variable.

### `MOCK_EMPTY_POWER`

Return an empty power devices list from mock Moonraker API.

| Property | Value |
|----------|-------|
| **Values** | Any value (presence enables) |
| **Default** | Populated power device list |
| **File** | `src/mock/moonraker_api_mock.cpp` |

```bash
# Simulate printer with no controllable power devices
MOCK_EMPTY_POWER=1 ./build/bin/helix-screen --test
```

### `HELIX_MOCK_TMC_OVERTEMP`

Sets overtemperature flags on mock TMC drivers, for the stepper driver warning notice. The default Voron 2.4 persona has `tmc2240 stepper_x` and `stepper_y` (temperature and flags) and `tmc2209 stepper_z` (flags only), plus `temperature_sensor mcu_temp` and `raspberry_pi`, which its configfile declares as `temperature_mcu` and `temperature_host`.

| | |
|---|---|
| **Values** | comma-separated stepper names: `stepper_z` sets the prewarning flag (`otpw`), `stepper_z:ot` the shutdown flag (`ot`) |
| **Default** | unset: every driver reports a running driver with no flags |
| **File** | `src/mock/moonraker_client_mock_objects.cpp#mock_tmc_drv_status` |

```bash
HELIX_MOCK_TMC_OVERTEMP=stepper_z ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_PRINTER`

Select which printer the mock Moonraker client impersonates. Drives the mock's reported identity, kinematics defaults, bed dimensions, hardware objects, and the printer type detection resolves.

| Property | Value |
|----------|-------|
| **Values** | see `include/mock_persona.h#find_persona`: currently `voron_24`, `voron_trident`, `k1`, `k1max`, `ad5m`, `creator5`, `creator5_zmod`, `creator5_afc`, `generic_corexy`, `generic_bedslinger`, `multi_extruder`, `delta`, `snapmaker_u1`, `cc1`, `cc2`, `ad5x`, `k2`, `m1d`, `m1d_advanced`. Matched exactly (case-sensitive); an unrecognised value falls back to `voron_24` with a warning listing the valid ids |
| **Default** | `voron_24` (Voron 2.4); unset and empty both select it silently |
| **File** | `include/mock_persona.h` |

```bash
# FlashForge AD5M mock (ships pre_print_options + load-cell probe)
HELIX_MOCK_PRINTER=ad5m ./build/bin/helix-screen --test -vv

# Multi-extruder mock
HELIX_MOCK_PRINTER=multi_extruder ./build/bin/helix-screen --test -vv

# Snapmaker U1: four extruders, auto-detected, with the mock Snapmaker AMS
HELIX_MOCK_PRINTER=snapmaker_u1 ./build/bin/helix-screen --test -s tiny -vv

# Linear delta: reports kinematics=delta, so per-axis homing is hidden
HELIX_MOCK_PRINTER=delta ./build/bin/helix-screen --test -vv

# FlashForge Creator 5 Pro mock (4-head tool changer)
HELIX_MOCK_PRINTER=creator5 ./build/bin/helix-screen --test -vv

# FlashForge Creator 5 Pro on Z-Mod firmware (mock hardware, real tool changer backend)
HELIX_MOCK_PRINTER=creator5_zmod ./build/bin/helix-screen --test -vv

# FlashForge Creator 5 Pro on Reforge master: AFC over ff_toolchange (mock hardware, real AFC backend)
HELIX_MOCK_PRINTER=creator5_afc ./build/bin/helix-screen --test -vv

# Elegoo Centauri Carbon on COSMOS, at the CC1's own 480x272 screen size
HELIX_MOCK_PRINTER=cc1 ./build/bin/helix-screen --test -s micro -vv

# Elegoo Centauri Carbon 2 Combo on COSMOS, its CANVAS run through AFC
HELIX_MOCK_PRINTER=cc2 ./build/bin/helix-screen --test -vv

# FlashForge Adventurer 5X with native Z-Mod's IFS (4 slots)
HELIX_MOCK_PRINTER=ad5x ./build/bin/helix-screen --test -vv

# Creality K2 Plus with the CFS box
HELIX_MOCK_PRINTER=k2 ./build/bin/helix-screen --test -s 800x480 -vv

# Sovol M1D Essential (m1d_advanced adds the enclosure's chamber heater)
HELIX_MOCK_PRINTER=m1d ./build/bin/helix-screen --test -s 800x480 -vv
```

`cc1`: run with `-s micro`, the CC1's 480x272 screen. The persona mirrors the
bench CC1 capture (`tests/fixtures/printers/elegoo_centauri_carbon.json`): hostname
`cosmos`, a 256x265x258 CoreXY volume, the mainline `load_cell_probe` (probe type
`load_cell_probe`), the chassis switch `filament_switch_sensor filament_sensor`,
LEDs `led case` / `led hotend`, and the COSMOS macros that name the machine.

`cc2`: the Centauri Carbon 2 **Combo**, built from COSMOS's `centauri-carbon-2`
configs (no capture exists): hostname `cosmos` (COSMOS's image default, as on the real CC1), a
256.5x270x258 CoreXY volume, `load_cell_probe`, the enclosed model's `led case`, chamber
sensor and aux/case fans, the shared COSMOS macros plus the CC2's own `M6211` / `G180`,
and `gcode_button toolhead_front_cover_detection`. Its default `HELIX_MOCK_AMS` is
`canvas`. With any other AMS mode it publishes the CC2's own runout sensors
(`canvas_filament_sensor`, `filament_switch_sensor filament_sensor`,
`filament_motion_sensor filament_motion`), which COSMOS's canvas.cfg removes.

`ad5x`: hostname `ad5x-mock`, a 220x220x220 CoreXY volume, the fans and heaters
`assets/config/presets/ad5x.json` maps, the Flashforge `loadcell`
probe, and `gcode_macro SET_EXTRUDER_SLOT`, which names the machine. Its default
`HELIX_MOCK_AMS` is `ifs`: native Z-Mod's `zmod_ifs` / `zmod_color` for the stock
four-port IFS, which the production `AmsBackendAd5xIfs` drives. The standalone IFS
module's objects (`ifs`, `ifs_materials`) come only with `HELIX_MOCK_AMS=ifs-module`.

`k2`: the Creality **K2 Plus**. Hostname `K2Plus-50C1`, the capture's 352.5x400x360
CoreXY volume, and the hardware in `tests/fixtures/printers/creality_k2_plus.json`:
`motor_control`, `fan_feedback`,
`load_ai`, `filament_rack`, the belt tensioners `belt_mdl mdlx` / `belt_mdl mdly` with
the stock `BELT_TENSION` and `CALIBRATE_CUT_POS` macros, the chamber heater `heater_generic chamber_heater` with
`temperature_sensor chamber_temp`, and fans `fan` / `heater_fan chamber_fan`. It reports the
declared 350x350 bed through `gcode_macro product_param`, which is what separates the K2 Plus
from the K2 Pro. Its default `HELIX_MOCK_AMS` is `cfs`, so the `box` object is published
and the production `AmsBackendCfs` latches the K2 `CR_BOX_*` dialect; `HELIX_MOCK_AMS=none`
removes the box. `CR_BOX_EXTRUDE TNN=T<n><bay>` loads that bay and `CR_BOX_RETRUDE` unloads
it: the next `box` frame names the bay, and the toolhead `filament_switch_sensor
filament_sensor` follows it. The script's RPC answer follows its frames in the same call, so
frame and answer arrive back to back, the tightest ordering real hardware can produce.

`snapmaker_u1`: the **Snapmaker U1**. Hostname `snapmaker-u1`, the capture's 270x270x400
Cartesian volume, heaters `extruder`..`extruder3` and `heater_bed`, the per-head fans and
`filament_motion_sensor e0_filament`..`e3_filament`, `led cavity_led`, and
`temperature_sensor cavity`, from `tests/fixtures/printers/snapmaker_u1.json` and
`assets/config/presets/snapmaker_u1.json`. It publishes the capture's identifying objects
(`fm175xx_reader`, `tmc2240 stepper_x`, `purifier`, `camera`, the `FILAMENT_DT_*` and
`EXTRUDER_OFFSET_ACTION_PROBE_CALIBRATE_ALL` macros), so detection resolves it to Snapmaker U1
and applies its preset; no printer type is saved for it. Its default `HELIX_MOCK_AMS` is
`snapmaker`, the mock Snapmaker simulation. It does not publish `filament_detect`, which
would make discovery stand up the production Snapmaker backend. It does publish
`defect_detection`, answering `printer.objects.query` with the module's stored config, whose
`main_enable`, `clean_bed.enable` and `noodle.enable` follow `DEFECT_DETECTION_CONFIG
MAIN_ENABLE=0|1`, `CLEAN_BED_ENABLE=0|1` and `NOODLE_ENABLE=0|1`. Its `purifier` reports `power_detected: true`, the top module
fitted, so the home panel shows the U1's with-top picture; `HELIX_MOCK_ENCLOSURE_TOP=0`
reports it removed. The purifier behaves like firmware 2.x: `SET_PURIFIER_MODE MODE=0-3
[FAN_SPEED=] [DESIRE_TEMP=] [ALARM_TEMP=]` sets the mode and the fan it drives, `SET_PURIFIER
FAN=exhaust|inner [SPEED=0..1] [WORK=n]` sets a fan or the filter work time, and
`inner_fan_work_time` accrues at the simulation speed in modes 2 and 3. With the top off every
non-zero speed or mode is refused. The mock-only `HELIX_MOCK_TOP_COVER PRESENT=0|1` (console or
`ctl gcode`) lifts the top off, which stops both fans and drops to idle, or puts it back.

The `delta` persona changes the kinematics and hardware only. Its build volume is the same 0-based 250x250x300 box the other generic personas report, not a real delta's centred round bed, so it does not exercise negative coordinates or a round bed mesh.

#### The `creator5` persona

Both Creator 5 personas model the **Creator 5 Pro** (the heated-chamber model), so
`creator5` here names the mock persona, not the printer: the preset it mirrors is
`assets/config/presets/creator5_pro.json`. The mock and the shipped preset
describe the same machine: 4 extruders (`extruder`, `extruder1..3`), chamber heater
`heater_generic chamber_heater`, fans `fan_generic fanM106` (the one part fan, which
M106 drives) / `heater_fan heat_fan`, `heat_fan1..3` (one per head) /
`fan_generic chamber_fan` / `fan_generic chamber_loop_fan`, LED `led chamber_led`,
and one runout switch per head (`fd_ex0..fd_ex3`). The toolchanger mock's generic
`T<n>_part_fan` / `T<n>_hotend_fan` are left out: a Creator 5 has none.

It also advertises the Creator 5 Pro fingerprint in `printer.objects.list`
(`ff_toolchange`, `gcode_button extruder_grab0..3`, `heater_generic chamber_heater`,
`gcode_macro TOOLCHANGE_PARK`, `gcode_macro BED_MESH_CALIBRATE`), so
`PrinterDetector` resolves it to **FlashForge Creator 5 Pro** at 99% confidence
rather than a generic CoreXY; without the chamber heater object it would resolve
to the heater-free Creator 5.

**The persona implies a tool changer.** A Creator 5 Pro is a 4-head changer, so
with no `HELIX_MOCK_AMS` set it selects the toolchanger backend rather than
falling back to the generic Happy Hare default: you get 4 tools mapped to
`extruder`/`extruder1..3` from `HELIX_MOCK_PRINTER=creator5` alone. An explicit
`HELIX_MOCK_AMS` always wins, so other topologies stay testable against the
persona:

```bash
# Tool changer, implied by the persona
HELIX_MOCK_PRINTER=creator5 ./build/bin/helix-screen --test -vv

# Force a different topology on the same persona
HELIX_MOCK_PRINTER=creator5 HELIX_MOCK_AMS=afc ./build/bin/helix-screen --test -vv
```

Tool offsets save as on Reforge: the persona refuses `SET_TOOL_PARAMETER` and
`SAVE_TOOL_PARAMETER` with Klipper's unknown-command error, and the
`ff_toolchange` object selects the Reforge row of `helix::tool_offsets`, so the
Tool Offsets panel's Save sends `SAVE_CONFIG`, preceded by
`TOOL_Z_ADJUST TOOL=<n> ADJUST=0 SAVE=1` for a tool whose Z moved
([FILAMENT_BACKEND_TOOLCHANGER.md](FILAMENT_BACKEND_TOOLCHANGER.md#reforge)). The
persona models Reforge's tagged releases, which run no AFC; `creator5_afc` below models
its master.

The default is the persona's `default_mock_ams` in
`include/mock_persona.h#descriptor`, applied by
`include/mock_persona.h#effective_mock_ams`, which every `HELIX_MOCK_AMS` reader
consults so they cannot disagree about what the mock is presenting.

Build volume is deliberately left at the generic mock value: the Creator 5 Pro's
real travel limits are not documented in this repo, and detection keys off
`ff_toolchange`, not the volume.

#### The `m1d` and `m1d_advanced` personas

Sovol M1D Essential and Advanced: mock HARDWARE, so the production
`AmsBackendToolChanger` drives them. A fixed head (T0, `extruder`) and six docked
nozzles (T1-T6, `heater_generic Nozzle_<n>`) sharing `flexible_extruder`, with
`fan_generic fan0` to `fan3`. The changer is `uninitialized` until `G28`,
`INITIALIZE_TOOLCHANGER` or a `T<n>` (which homes first); homing selects T0 unless it homes Y
alone. A `T<n>`, or the `_T_INNER MAP=0 T=<n>` the app sends, moves `toolhead.extruder` first, then reports the tool and `bound_heater`; its
status never reads `changing`. Advanced adds `heater_generic chamber_temp`.

#### The `creator5_afc` persona

Reforge's master as it ships (Klipper4FlashForge/firmware since the 2026-11-04 AFC
migration): mock HARDWARE, like `creator5_zmod`, so the production `AmsBackendAfc`
drives it. Beside the `creator5` hardware it publishes what `ff-afc.cfg` makes AFC
register: `AFC`, `AFC_Toolchanger Tools`, `AFC_extruder e0..e3` and `AFC_lane e0..e3`,
one standalone lane per head with `map: T<n>`, and the `[afc_extruder e<n>]
extruder_name` sections in configfile that tie lane `e<n>` to `extruder<n>`. ff_toolchange
keeps publishing `toolchanger` and `tool T0..3`, and the persona adds `ff_print` (with its
`FF_BEFORE_PRINT_START` macro, so the start sequence runs before the file), `ff_tool_offset`,
printer.base.cfg's 1-based `gcode_button extruder_pos1..4` / `extruder_grab1..4`, and the
`fm_ex0..3` clog sensors; AFC owns the `fd_ex` presence switches and hides them. `AFC_SELECT_TOOL`,
`CHANGE_TOOL`, `SET_MAP` and `T<n>` move the mounted head and the map
(`src/mock/moonraker_client_mock_reforge.cpp`). Tool offsets save the Reforge way, as on
`creator5`.

#### The `creator5_zmod` persona

The same machine running Z-Mod firmware: mock HARDWARE, not a mock backend.
Where `creator5` advertises the Reforge fingerprint (`ff_toolchange`,
`gcode_button extruder_grab0..3`) and stands the mock toolchanger up, this
persona publishes Z-Mod's own objects (`zmod`, `zmod_color`, `save_variables`,
`gcode_button extruder_pos1..4` and `extruder_grab1..4`; Z-Mod's buttons are
1-based) plus the Pro's `heater_generic chamber_heater` and the per-head sensor
pairs `fd_ex0..3` / `fm_ex0..3`, and pushes no `mmu` and no `toolchanger` object.

The point is that real discovery runs: the AMS backend factory (`src/printer/ams_backend.cpp#try_create_mock`) declines
this persona (see `helix::mock::mock_hardware_backend()` in `include/mock_persona.h`), so
`toolchanger_addon` detects the Z-Mod row and the production
`AmsBackendToolChanger` drives 4 slots against the mock's `zmod_color` status,
the same escape hatch the MedusaHC modes use. The persona implies `--real-ams`
(`cli_args.cpp`), so no second flag is needed. An explicit `HELIX_MOCK_AMS`
still wins over the persona.

The mock answers the firmware's macros: `_T_IN T=<n>` / `_T_OUT` republish
`zmod_color.active_tool_id`, and `CHANGE_ZCOLOR SLOT=<n> HEX=<hex> TYPE=<t>`
stores the slot's Material/HEX: upper-cased when the HEX is one of Z-Mod's 24
palette colours, snapped to white (`FFFFFF`, palette index 0) when it is not,
exactly as the firmware does. An unknown `TYPE` is refused with a gcode error.

The persona also carries stock FlashForge's `[pa_adjust]` (a config section with no
status object) and its two X/Y driver-latch pins, `output_pin enable_pin_tmc_x` and
`_y`, so the PA calibration screen runs the stock eBoard sweep. `SET_PIN` on either pin
updates its status, `PA_ACTION` is accepted and ignored, and each `PA_GET` answers
`// Result is value=<n>` from `HELIX_MOCK_PA_VERDICTS` (a comma list, cycled; default
`0,9,0,9,0,0,0`, so every sweep's winner is 0.020; a negative entry sends no reply).

`HELIX_MOCK_ZMOD_AFC=1` swaps the afclite shim's objects for Z-Mod's built-in AFC
emulation (mod setting `AFC=1`): `AFC`, `AFC_IFS IFS` and `AFC_lane lane1..4`, with
`CHANGE_TOOL LANE=lane<n+1>` mounting head `n`. Discovery still hands the printer to the
tool changer. On the `ad5x` persona the same flag adds `zmod_color` and those objects
(discovery picks `AD5X_IFS`), and the production `AmsBackendAd5xIfs` reads Z-Mod's AFC as
a print start that takes the tool map, so a mapped print logs
`printer.print.start tools=...` from the mock Moonraker.

It also publishes Z-Mod's calibration and chamber air macros. `CALIBRATE_EXTRUDERS`
answers with the firmware's action:prompt (plate warning, OK/Cancel) and its OK
(`_T_CALIBRATE_EXTRUDERS`) closes it and narrates the run, ending with the stored-position
summary the results alert reads; `CALIBRATE_VFA T=<n>` narrates a grab and a
finish line but does not restart (the real macro ends in `SAVE_CONFIG`);
`AIR_CIRCULATION_INTERNAL` / `_EXTERNAL` / `_STOP` set the four chamber fans to the
firmware's speeds through the mock's own `SET_FAN_SPEED`.

**Unrecognized values fall back to Voron 2.4** with a warning listing the valid set — they are not fatal. K2 and CC1 have no dedicated mock type yet and hit that fallback.

**Side effect on `settings.json`:** when this variable is set *at all* (even to an invalid value), `MoonrakerManager::init()` clears the saved printer type before detection runs, so a stale "Voron 2.4" from a previous launch cannot win over the env var. `PrinterDetector::auto_detect_and_save()` then re-resolves from the mock's reported identity on every launch. This writes to your config file — expect the persisted printer type to change.

Confirm what you got from the log line: `[MoonrakerManager] Creating MOCK client (<printer>, <n>x speed)`.

### `HELIX_MOCK_PA_MODEL`

Make the mock's extruders run a model-aware pressure advance, as Kalico's selectable models do.

| Property | Value |
|----------|-------|
| **Values** | `classic`, `linear`, `tanh`, `recipr` |
| **Default** | `classic`: the extruder reports `pressure_advance` and `smooth_time` only |
| **File** | `src/mock/moonraker_client_mock_pa.cpp` |

`linear` adds `pressure_advance_model` and `time_offset`. `tanh` and `recipr` report `pressure_advance_model`, `linear_advance`, `nonlinear_offset`, `linearization_velocity` (starts at 1), `time_offset` and `smooth_time`, and no `pressure_advance`. Under any model but `classic`, `SET_PRESSURE_ADVANCE` takes `MODEL=` (an unknown name fails with `Invalid MODEL='x' choice`), `ADVANCE=` (K under `linear`, `linear_advance` under a nonlinear model), `OFFSET=`, `VELOCITY=`, `TIME_OFFSET=` (-0.2 to 0.2) and `SMOOTH_TIME=`; a nonlinear `OFFSET` above 0 with `VELOCITY` at or below 0 is refused. A model switch notifies the new model's full key set.

```bash
HELIX_MOCK_PA_MODEL=tanh ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_PA_TEST`

Enable the firmware's `pa_test` module in the mock: the `pa_test` object and config section (height 50, layer height 0.2, first layer 0.2, velocities 25/50/80) and the `PRINT_PA_TOWER` command. Without it `PRINT_PA_TOWER` fails as an unknown command.

| Property | Value |
|----------|-------|
| **Values** | any truthy flag value (`1`) |
| **Default** | unset: no tower module |
| **File** | `src/mock/moonraker_client_mock_pa.cpp` |

`TUNING_TOWER COMMAND=SET_PRESSURE_ADVANCE PARAMETER=ADVANCE|OFFSET|TIME_OFFSET START=<f> FACTOR=<f>` arms a sweep of `START + z * FACTOR`. `PRINT_PA_TOWER NOZZLE=<f> TARGET_TEMP=<f>` refuses unless the extruder's target already equals `TARGET_TEMP`; otherwise it prints a tower named `PA tower` through the mock's normal print phase, one 0.2 mm layer at a time up to 50 mm (about two minutes at 1x, so `--sim-speed` shortens it). Each new layer applies the armed sweep as a `SET_PRESSURE_ADVANCE`; the print ends `complete`, or `cancelled` on `CANCEL_PRINT`, and the sweep is disarmed.

```bash
HELIX_MOCK_PA_MODEL=tanh HELIX_MOCK_PA_TEST=1 ./build/bin/helix-screen --test --sim-speed 6 -vv
```

### `HELIX_MOCK_PA_FAIL`

Make the mock's `FLOW_CALIBRATE` run (the Snapmaker U1 pressure advance calibration) refuse instead of converging. The refusal path is otherwise unreachable in mock mode, and it is one of the states the calibration panel shows most visibly.

| Property | Value |
|----------|-------|
| **Values** | any truthy flag value (`1`) |
| **Default** | unset: the run probes five candidate K values and settles on 0.0412 |
| **File** | `src/mock/moonraker_client_mock.cpp` |

After about 1.2 s the mock answers with the firmware's runout line (`!! [flow_calibrate] not edit filament info!`) and the run ends.

```bash
HELIX_MOCK_PA_FAIL=1 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_CARTOGRAPHER_TOUCH`

| | |
|---|---|
| **Values** | `1` |
| **Default** | unset: the mock Cartographer is scan only (`touch.current_model: none`) |

Set to any true value (`1`), the mock Cartographer reports a loaded touch model, as a printer reports once
`CARTOGRAPHER_TOUCH_CALIBRATE` has run. The app then treats it as setting Z by touch, so the
Calibration screen and the guided run drop the Z offset step (`include/probe_touch_z.h`).

### `HELIX_MOCK_PROBE_TYPE`

Choose which Z-probe the mock printer advertises. Controls both the Klipper object added to the mock object list and the probe status payload in the initial state dispatch.

| Property | Value |
|----------|-------|
| **Values** | `cartographer`, `beacon`, `bltouch`, `loadcell`, `load_cell_probe`, `tap`, `klicky`, `standard`, `none` |
| **Default** | the persona's probe: `cartographer`, except `load_cell_probe` on `cc1` and `loadcell` on `ad5x` |
| **File** | `src/mock/moonraker_client_mock_objects.cpp` |

Each value exposes the objects and full `get_status()` payload the real module publishes (`helix::sim::mock_probe_status()`; per-type table in `docs/devel/SENSOR_MANAGEMENT.md` § Probe status keys).

| Value | Objects exposed | Status detail |
|-------|-----------------|---------------|
| `cartographer` *(default on most personas)* | `cartographer`, `probe` | `cartographer`: `scan`/`touch`/`mcu`; `probe`: `last_query: 0`, `last_z_result: -0.425` |
| `beacon` | `beacon`, `probe` | `beacon`: `last_z_result: -0.312` plus Beacon's other keys; `probe`: `{name: "beacon"}` |
| `bltouch` | `bltouch`, `probe` (same payload) | `last_query: false`, `last_z_result: 0.130` |
| `loadcell` | generic `probe` | `last_z_result: 0.0`, `z_offset: null` (the Flashforge shape, as on the AD5X) |
| `load_cell_probe` | `load_cell_probe`, `probe` (same payload) | `last_query: false`, `last_z_result: 0.0` (mainline Klipper's load cell, as on the CC1) |
| `tap` / `klicky` / `standard` / anything else | generic `probe` | `last_query: false`, `last_z_result: 0.0` |
| `none` | *(no probe object)* | *(no probe status)* |

```bash
# Test the BLTouch-specific Z-offset UI
HELIX_MOCK_PROBE_TYPE=bltouch ./build/bin/helix-screen --test -vv

# Printer with no probe at all
HELIX_MOCK_PROBE_TYPE=none ./build/bin/helix-screen --test -vv
```

Setting `load_cell_probe` here also starts the load cell uncalibrated, so Calibration -> Load cell is Required and `LOAD_CELL_CALIBRATE` / `TARE` / `CALIBRATE GRAMS=n` / `ACCEPT` / `ABORT` answer as Klipper does, refusing a weight under about 3100 g with the 1% rule. A persona that ships the probe reports it calibrated.

Unrecognized values are not rejected — they land in the generic `probe` bucket and are logged as `Mock probe: <value> (as generic probe)`.

### `HELIX_MOCK_LOAD_CELL_TARE_LIST`

`1` gives the load cell one `reference_tare_counts` per channel, so a light weight cannot be written to the config directly.

### `HELIX_MOCK_KINEMATICS`

Override the kinematics string the mock reports in `configfile.config.printer.kinematics`. Bed-moves detection (which drives bed-slinger vs. CoreXY UI decisions) and the Belt Balance Start gate (which requires CoreXY) read this.

| Property | Value |
|----------|-------|
| **Values** | Any Klipper kinematics name (e.g. `corexy`, `cartesian`, `delta`, `corexz`) |
| **Default** | The persona descriptor's kinematics (`include/mock_persona.h#descriptor`): `cartesian` for `snapmaker_u1`, `generic_bedslinger` and `multi_extruder`; `delta` for `delta`; `corexy` for every other persona |
| **File** | `src/mock/moonraker_client_mock.cpp` |

```bash
# Force a bed-slinger layout on the default Voron mock
HELIX_MOCK_KINEMATICS=cartesian ./build/bin/helix-screen --test -vv
```

The value is passed through verbatim — no validation. A nonsense string simply produces a printer whose kinematics match nothing.

Read once, when the mock is constructed: the simulation thread reports kinematics every tick, and reading the environment there would race a `setenv()` on another thread. Set it before the mock exists.

### `HELIX_MOCK_STEPPER_RESONANCE`

Expose the `stepper_resonance_tester` klippy extra on any persona, so the generic
Vertical Artifact Compensation row (`helix::stepper_resonance_cal`) can be exercised on a
printer that is not a Z-Mod Creator 5.

| Property | Value |
|----------|-------|
| **Values** | `1` (the extra plus the stock `STEPPER_RESONANCE_FACTORY_CALIBRATE` macro), `bare` (the extra only, so the two `STEPPER_RESONANCE_SEARCH_CALIBRATE` lines are sent), `0` or unset (neither) |
| **Default** | unset |
| **File** | `src/mock/moonraker_client_mock_discovery.cpp` |

The mock accepts the calibration commands without simulating a sweep; the closing
`SAVE_CONFIG` takes the mock's usual restart path.

```bash
HELIX_MOCK_STEPPER_RESONANCE=1 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_PHASE_STEPPING`

The Snapmaker U1 persona's motor phase stepping (firmware 2.2.0): its
`stepper_resonance_calibrate` status and the `STEPPER_RESONANCE_FACTORY_CALIBRATE` and
`PHASE_STEPPING_*` commands, so Vertical Artifact Compensation and the check's
compensation compare run against it.

| Property | Value |
|----------|-------|
| **Values** | `calibrated` (tables installed, saved switch on), anything else or unset (uncalibrated, as after the firmware update) |
| **Default** | unset |
| **File** | `src/mock/moonraker_client_mock_u1_machine_state.cpp` |

The calibration completes at once in the mock; on the printer it takes about 8 minutes.
The same file answers `SET_MAIN_STATE MAIN_STATE=<name>` and `EXIT_TO_IDLE` from the
Console, which is how to see the firmware busy banner a calibration started from another
client raises.

```bash
HELIX_MOCK_PRINTER=snapmaker_u1 HELIX_MOCK_PHASE_STEPPING=calibrated ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_ACCEL_RATE`

The sample rate of the mock accelerometer a motor ripple sweep (Vertical Artifact Check)
streams from, in Hz. Lower it to see how the check behaves on a printer whose
accelerometer is slow: at `387`, like QIDI's stock `lis2dw` driver, every ripple above
about 174 Hz reads as unmeasured.

| Property | Value |
|----------|-------|
| **Values** | A positive number of samples per second |
| **Default** | `3200` |
| **File** | `src/mock/ripple_batch_source_mock.cpp` |

The mock's ripple meets one resonance at 216 Hz (the 2x at about 86 mm/s on the mock's
40 mm rotation distance), and the `creator5_zmod` persona's
`STEPPER_RESONANCE_DAMP_ENABLE` cuts it to a quarter.

```bash
HELIX_MOCK_ACCEL_RATE=387 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_OBJECTS`

Append additional Klipper objects to the mock's advertised object list, so capability detection paths that depend on an object being present can be exercised without a matching mock printer type.

| Property | Value |
|----------|-------|
| **Values** | Space-separated object names |
| **Default** | Unset — only the mock printer's built-in object set |
| **File** | `src/mock/moonraker_client_mock_discovery.cpp` |

```bash
# Add a chamber temperature_fan and a generic heater
HELIX_MOCK_OBJECTS="temperature_fan chamber heater_generic chamber_heater" \
  ./build/bin/helix-screen --test -vv

# A filament dryer heater that is not the chamber: graphed as its own
# series, heats toward a target set with SET_HEATER_TEMPERATURE HEATER=filament_dryer
HELIX_MOCK_OBJECTS="heater_generic filament_dryer" \
  ./build/bin/helix-screen --test -vv

# Materialize the dragonbreath chamber-heater trio: heater, diagnostics
# object, and filter-fan output pin (drives status frames, SET_PIN
# round-trip, and a configfile max_temp of 75)
HELIX_MOCK_OBJECTS="heater_generic dragonbreath dragonbreath output_pin dragonbreath_filter" \
  ./build/bin/helix-screen --test -vv
```

**Two-word object names are reassembled by prefix.** The parser splits on whitespace, then treats a token starting with `heater_generic`, `temperature_fan`, `temperature_sensor`, or `output_pin` as the start of a *new* object and glues any following tokens onto the current one. So `temperature_fan chamber` becomes the single object `temperature_fan chamber`. A token that is not a prefix glues onto the current object — with one exception: a token that exactly names a chamber-heater backend's diagnostics object (e.g. the bare `dragonbreath` after a completed `heater_generic dragonbreath`) starts a new standalone object instead of appending. A chamber heater accepted from this list also replaces the mock profile's built-in chamber heater. Any other `heater_generic` is simulated on its own (`src/mock/moonraker_client_mock_temperature.cpp#append_aux_heater_status`): it starts at 25°C with no target, steps 1°C per simulated second toward the target `SET_HEATER_TEMPERATURE HEATER=<bare name>` gives it, and reports `temperature`, `target` and `power`. Each accepted object is logged as `[MoonrakerClientMock] Added mock object: <name>`.

### `HELIX_MOCK_DETECTION_CAPABLE`

Force the K2 spaghetti-detection source's capability probe, so the Settings > Safety & Alerts detection rows and the detection loop can be exercised in a mock run. The `k2` persona detects as a K2, but no mock carries `/usr/bin/detection`, so without this the source reports incapable everywhere off a real printer. Capability normally requires `PrinterDetector::is_creality_k2()` AND `/usr/bin/detection` present and executable; the U1 source is unaffected (its capability comes from the `defect_detection` object probe).

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` reads as capable; any other value as incapable |
| **Default** | Unset: the real probe runs |
| **File** | `src/printer/k2_stock_detection_source.cpp` |

```bash
# Show the Spaghetti Detection / Pause on Detection rows in a mock
HELIX_MOCK_DETECTION_CAPABLE=1 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_CHAMBER_AIR_NOTICE`

Show a chamber air accessory's first-fit notice in a `--test` run. A mock run starts from an empty config and a mock such as the Snapmaker U1 reports its top module fitted, so every run would open the "detected" and "Recalibrate input shaping?" dialogs over whatever a screenshot or ctl script drives; test mode therefore counts the notice as already shown unless this is set to a truthy value. Real printers are unaffected (`RuntimeConfig::should_show_chamber_air_first_fit()`, `src/ui/notify/ui_chamber_air_notices.cpp`).

```bash
HELIX_MOCK_PRINTER=snapmaker_u1 HELIX_MOCK_CHAMBER_AIR_NOTICE=1 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_CHAMBER_TARGET`

Start the mock's chamber heater at this target, in whole degrees C, as if it had been set
before the screen connected. The simulated chamber climbs toward it at its usual rate, so a
hot chamber (its chip, its glow over the printer picture's windows) shows up without
driving the UI. It needs a printer whose mock has a chamber heater and sensor:

```bash
HELIX_MOCK_OBJECTS="temperature_sensor chamber_temp heater_generic chamber_heater" \
  HELIX_MOCK_CHAMBER_TARGET=60 ./build/bin/helix-screen --test --sim-speed 6 -vv
```

### `HELIX_MOCK_DRAGONBREATH_FAULT`

Latch a fault into every synthesized dragonbreath status frame — the diagnostics object reports `fault: true` with a `fault_reason` instead of the nominal healthy payload. Pairs with the `HELIX_MOCK_OBJECTS` dragonbreath trio to exercise fault UI paths without hardware.

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` enables; anything else leaves it off |
| **Default** | Unset — nominal frame (`fault: false`, null `fault_reason`) |
| **File** | `src/mock/moonraker_client_mock.cpp` |

```bash
# Faulted dragonbreath chamber heater
HELIX_MOCK_OBJECTS="heater_generic dragonbreath dragonbreath output_pin dragonbreath_filter" \
  HELIX_MOCK_DRAGONBREATH_FAULT=1 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_DRAGONBREATH_REJECT`

Make the appliance turn every chamber target down with this reason code (the glue's
stable codes: `countermanded`, `fault_latched`, `inhibited`, `auth_failed`,
`conflict_retries_exhausted`, `heater_busy`, ...). A target arriving by
`printer.dragonbreath.set_target` or `SET_HEATER_TEMPERATURE` leaves the heater at 0, the
status object reports `protocol_error`, `protocol_error_code`, `protocol_error_seq` and
`protocol_error_target`, and the route answers `accepted: false`. Unset, the mock's route
takes the target and clears any rejection. Pair with the dragonbreath trio; to reach the
chamber prompt, also replay `tests/fixtures/u1_chamber_stall_replay.json`:

```bash
HELIX_MOCK_PRINTER=snapmaker_u1 \
HELIX_MOCK_OBJECTS="heater_generic dragonbreath dragonbreath output_pin dragonbreath_filter" \
HELIX_MOCK_DRAGONBREATH_REJECT=countermanded \
HELIX_MOCK_REPLAY=tests/fixtures/u1_chamber_stall_replay.json \
  ./build/bin/helix-screen --test --sim-speed 6 -vv
```

### `HELIX_MOCK_DRAGONBREATH_OFFLINE`

Drop the appliance off its radio link: every synthesized dragonbreath status frame reports `connected: false` instead of `true`, so the diagnostics card banners the offline state and hides its Reset button. A real link drop is brief and unpredictable (the U1 rig flaps for one or two polls roughly every 20 minutes), so this hook is how the sustained-outage path gets exercised on demand.

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` enables; anything else leaves it off |
| **Default** | Unset — nominal frame (`connected: true`) |
| **File** | `src/mock/moonraker_client_mock.cpp` |

```bash
# Chamber heater that dropped off WiFi
HELIX_MOCK_OBJECTS="heater_generic dragonbreath dragonbreath output_pin dragonbreath_filter" \
  HELIX_MOCK_DRAGONBREATH_OFFLINE=1 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_DRAGONBREATH_EXTERNAL`

Have the appliance drive the heater itself: every synthesized dragonbreath status frame reports `mode: "power_on"` with `source: "device"` and `lease_owned: false` - heating with neither our lease nor a klipper source, the frame shape the backend parses into the External marker. Pairs with `HELIX_MOCK_DRAGONBREATH_FAULT` (and a preset click, which brings the Device fan badge with it) to stage the widest chamber card.

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` enables; anything else leaves it off |
| **Default** | Unset - nominal frame (`source: "klipper"`) |
| **File** | `src/mock/moonraker_client_mock.cpp` |

```bash
# Chamber heater driven by the appliance's own control
HELIX_MOCK_OBJECTS="heater_generic dragonbreath dragonbreath output_pin dragonbreath_filter" \
  HELIX_MOCK_DRAGONBREATH_EXTERNAL=1 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_PANDA_BREATH_AUTO`

Put the stock Panda Breath into its own auto cycle: the status frame reports `work_mode: 1`, `work_on: true`, `auto_enabled: true` and a `device_target` of its own while our `target` stays 0. This is the state the appliance sits in at rest, and the only one that raises the diagnostics card's External badge.

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` enables; anything else leaves it off |
| **Default** | Unset — the appliance idles with `work_on: false` |
| **File** | `src/mock/moonraker_client_mock.cpp` |

```bash
# Stock Panda Breath holding its own auto target
HELIX_MOCK_OBJECTS="heater_generic panda_breath panda_breath" \
  HELIX_MOCK_PANDA_BREATH_AUTO=1 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_PANDA_BREATH_OFFLINE`

The stock counterpart to `HELIX_MOCK_DRAGONBREATH_OFFLINE`: every synthesized `panda_breath` frame reports `connected: false` while the heater section keeps answering, which is exactly what a dropped WebSocket looks like from Klipper.

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` enables; anything else leaves it off |
| **Default** | Unset — nominal frame (`connected: true`) |
| **File** | `src/mock/moonraker_client_mock.cpp` |

```bash
# Stock Panda Breath that dropped off WiFi
HELIX_MOCK_OBJECTS="heater_generic panda_breath panda_breath" \
  HELIX_MOCK_PANDA_BREATH_OFFLINE=1 ./build/bin/helix-screen --test -vv
```

The stock pair also answers the binding's drying commands with no extra variable:
`PANDA_BREATH_DRY_START TEMP= HOURS=` starts a `work_mode: 3` cycle whose
`remaining_seconds` counts down at the `--sim-speed` rate and ends by itself, and
`PANDA_BREATH_DRY_STOP` ends it. `--sim-speed 1000` plays a four-hour preset through in
about fifteen seconds, which is how to watch the chamber dryer's bed assist switch off.

### `HELIX_MOCK_KALICO`

Make the mock report Kalico-style MPC heater control instead of Klipper's PID. The extruder's `configfile` settings then carry `control: mpc` + `heater_power` rather than `control: pid` + the three PID coefficients — the discriminator HelixScreen uses to decide which tuning UI to show.

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` enables; anything else leaves it off |
| **Default** | Unset — Klipper PID (`pid_kp: 22.865`, `pid_ki: 1.292`, `pid_kd: 101.178`) |
| **File** | `src/mock/moonraker_client_mock_objects.cpp` |

```bash
# Mock a Kalico (Danger Klipper) firmware with MPC heater control
HELIX_MOCK_KALICO=1 ./build/bin/helix-screen --test -vv
```

It also makes `SAVE_CONFIG RESTART=0` behave as on Kalico: the config is written, the
command succeeds and Klipper is not restarted (`src/mock/moonraker_client_mock_gcode_calibration.cpp`).
A plain `SAVE_CONFIG` still restarts. The app sends `RESTART=0` only to a printer that reports
itself as Kalico, and only when every pending item is already live in the running Klipper
(`src/printer/save_config_live.cpp#restart_required`). A bed mesh profile save then settles on
the command's reply; a Z-offset save (the mock stages `[probe] z_offset`) still restarts.

`HELIX_MOCK_KALICO_CONTROL=pid` keeps a Kalico mock's extruder on `control: pid`, the
state the heater calibration's "switch to MPC" page is for:

```bash
HELIX_MOCK_KALICO=1 HELIX_MOCK_KALICO_CONTROL=pid ./build/bin/helix-screen --test -vv
```

With `HELIX_MOCK_PRINTER=k2` it also swaps the K2 Plus objects for the Kalico port's:
`belt_mdl x` / `belt_mdl y`, the `BELT_TENSION` macro and `motor_control`, and no
`CALIBRATE_CUT_POS` macro (the port registers it as a Python command). Advanced >
Calibration then shows Auto Belt Tension; add `HELIX_MOCK_AMS=cfs` for the `box` object
that Cutter Calibration also needs.

```bash
HELIX_MOCK_KALICO=1 HELIX_MOCK_PRINTER=k2 HELIX_MOCK_AMS=cfs ./build/bin/helix-screen --test -vv
```

**Strict equality:** the check is `std::string(env) == "1"`. `true`, `yes` and `on` do *not* work here, unlike most other mock flags.

### `HELIX_MOCK_REMAP`

Seed a non-identity tool-to-slot mapping in the mock AMS so the two-tone slot swatch and the remap-aware filament UI can be exercised. Each pair sets the named slot's firmware tool mapping, which is what `FilamentMapper::compute_defaults()` resolves against.

| Property | Value |
|----------|-------|
| **Values** | Comma-separated `tool:slot` pairs, 0-based global slot indices (e.g. `0:3,2:1`) |
| **Default** | Unset — no firmware mapping (color/positional defaults) |
| **Files** | `src/printer/ams_backend.cpp` (reads env), `src/printer/ams_backend_mock.cpp` (`apply_remap_overrides`) |

```bash
# T0 prints from slot 3, T2 from slot 1
HELIX_MOCK_REMAP="0:3,2:1" ./build/bin/helix-screen --test -vv
```

**Applying a partial CSV clears everything first.** All slots' `mapped_tool` are reset to `-1` before parsing, so tools you did not list deterministically fall back to color/positional resolution rather than keeping a stale mapping. Malformed pairs (no colon) are skipped silently; a non-numeric side raises and aborts the rest of the parse. Each accepted pair logs `[AmsBackendMock] Remap: T<tool> -> slot <slot>`.

### `HELIX_MOCK_REMAP_READY`

Declare the mock AMS's remap route but report it not ready: the shape of an AD5X before its `_IFS_VARS` exist. Every "can this printer remap" gate then answers no, which is the state the pre-flight Remap button, the detail-view chip tap and the AMS edit overlay's tool dropdown act on.

| Property | Value |
|----------|-------|
| **Values** | `0` declares the route not ready; any other value, or unset, leaves it ready |
| **Default** | Unset: remap ready |
| **File** | `src/printer/ams_backend.cpp` |

### `HELIX_MOCK_AMS_ENV`

Force the mock filament unit's environment-sensor mode, overriding the auto-detection that keys off whether the dryer is enabled. Determines whether the environment overlay renders at all and which sensor layout it uses.

| Property | Value |
|----------|-------|
| **Values** | `passive`, `dryer`, `emu_dryer`, `mixed`, `capped`, `configured` (lowercased before use). `configured` is a unit with a sensor whose first reading has not come yet (`AmsUnit::reports_climate`, no reading). Any other value leaves the unit with **no** environment sensors. Every reading is a unit's own, as every real backend reports it; no lane carries one. |
| **Default** | Unset — auto: `dryer` when `HELIX_MOCK_DRYER` is on, otherwise `passive` |
| **File** | `src/printer/ams_backend.cpp` (applied via `AmsBackendMock::set_environment_mode`) |

```bash
# Explicitly no environment sensors (any unrecognized value works)
HELIX_MOCK_AMS_ENV=off ./build/bin/helix-screen --test -vv
```

Pairs with [`HELIX_MOCK_NO_HUMIDITY`](#helix_mock_no_humidity), which strips the humidity channel from whichever mode is active.

`mixed` and `capped` each rig a specific `EnvironmentZone` shape over two units, so they pair
with `HELIX_MOCK_AMS_UNITS=4,2` (Happy Hare with a 4-lane and a 2-lane unit).

| Mode | Pairs with | Zones | Presentation |
|---|---|---|---|
| `mixed` | `HELIX_MOCK_AMS_UNITS=4,2` | 1 heated unit zone + 1 passive unit zone | `List` (capability split) |
| `capped` | `HELIX_MOCK_AMS_UNITS=4,2` | 2 heated unit zones, one Active one Queued | `Tabs` |
| `emu_dryer` | default single unit | One heated unit zone; the dryer takes a lane selection and rotation, lane chips in the overlay and a drying badge on each slot. A cycle is running at start: lane 1 Active, lane 2 Queued, lane 3 Complete | - |

```bash
# Two heated boxes sharing one heater's worth of power: the second zone queues
HELIX_MOCK_AMS_UNITS=4,2 HELIX_MOCK_AMS_ENV=capped ./build/bin/helix-screen --test -vv

# A heater per lane: pick lanes to dry, watch each slot's drying badge
HELIX_MOCK_AMS_ENV=emu_dryer ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_AMS_UNITS`

Split the mock backend's Happy Hare lanes into several MMU units, as a Happy Hare machine with more than one unit reports them. Each entry is one unit's lane count, and together they set the lane count (`HELIX_AMS_GATES` is ignored). The overview, the environment zone layouts and the stacked mini strip need more than one unit. Setting it keeps the default persona on `AmsBackendMock` (it is in `helix::mock::kMockBackendKnobs`).

| Property | Value |
|----------|-------|
| **Values** | Comma-separated lane counts, first unit first (`4,2`) |
| **Default** | Unset: one unit |
| **File** | `src/printer/ams_backend.cpp` |

```bash
HELIX_MOCK_AMS_UNITS=4,2 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_BUFFER_STATE`

Cycle the mock AFC TurtleNeck buffer through its health states, so the buffer indicator and its fault-proximity coloring can be checked without a real Box Turtle. Applies to the TurtleNeck of the one-unit AFC rigs (`HELIX_MOCK_AMS=afc`, `quattro_box`, `afc_bmcu`); the multi-unit AFC rigs give their buffers a fixed state.

| Property | Value |
|----------|-------|
| **Values** | `neutral`, `advancing`, `trailing`, `fault` |
| **Default** | `neutral` (also the fallback for any unrecognized value) |
| **File** | `src/printer/ams_backend_mock.cpp` |

The values are AFC's own words, which name what its motor does about the buffer: `Advancing` speeds the feed because the buffer is expanded, `Trailing` slows it because the buffer is compressed.

| Value | Reported state | Buffer shape | `distance_to_fault` | Danger reading |
|-------|----------------|--------------|---------------------|----------------|
| `neutral` *(default)* | `Neutral` | none | `40.0` | 0% — exactly at the threshold |
| `advancing` | `Advancing` | expanded | `-100.0` | fault timer stopped / stale — safe |
| `trailing` | `Trailing` | compressed | `25.0` | 37.5% |
| `fault` | `Trailing` | compressed | `5.0` | 87.5% |

The fault threshold is derived from `error_sensitivity = 7.0` as `(11 - 7) * 10 = 40mm`.

```bash
# Buffer nearly at fault
HELIX_MOCK_AMS=afc HELIX_MOCK_BUFFER_STATE=fault ./build/bin/helix-screen --test -vv
```

Note that `fault` does not report a distinct state string — it reports `Trailing` with a distance deep inside the threshold, which is what a real imminent fault looks like.

The AFC mock hardware with the real backend (`HELIX_MOCK_AMS=afc`) reads the knob too, for the TurtleNeck's `state` alone: `neutral`, `advancing`, and `trailing` (the default there, and the fallback for any other value). Its fault detection stays off. This is the way to see the buffer's tension control on the unit view and the loaded card's buffer meter in each of its three places.

### `HELIX_MOCK_FPS_PRESSURE`

The pressure the OpenAMS mock's FPS reports, as a fraction from `0` to `1` (set point `0.5`), so the buffer's tension control and meter can be checked at any reading. Read on every status the mock builds.

| Property | Value |
|----------|-------|
| **Values** | `0`..`1` |
| **Default** | `0.79` for the shared-lane shapes, `0.5` for the single hub unit |
| **File** | `src/mock/moonraker_client_mock_openams.cpp` |

```bash
HELIX_MOCK_AMS=openams HELIX_MOCK_FPS_PRESSURE=0.35 ./build/bin/helix-screen --test -vv
```

### `HELIX_MOCK_SYNC_BIAS`

The Happy Hare mock's `sync_feedback_bias_modelled`, from `-1` (tight) to `1` (loose), so the sync buffer's tension control and meter can be checked at any reading. Read on every status the mock builds.

| Property | Value |
|----------|-------|
| **Values** | `-1`..`1` |
| **Default** | `0.15` while feeding, `0` otherwise |
| **File** | `src/mock/moonraker_client_mock_happy_hare.cpp` |

```bash
HELIX_MOCK_SYNC_BIAS=-0.45 ./build/bin/helix-screen --test -vv
```

### Lane motion scenarios

Under `HELIX_MOCK_AMS=afc_ace` (an ACE) or `afc` (a Box Turtle's lane motors), `helix-screen ctl
scenario <name>` replays what the unit's lane drive does on its own, in the frame order a V0's
ACE 2 published, a step a second: `lane_stage` (a spool pushed into lane 4: prep up with the unit
at rest, an ACE lane already `Loaded`; the unit feeding it for 5 s, the ACE reporting `feeding`;
the unit stopping a beat before the load sensor at the hub inlet reads), `lane_eject` (AFC
ejecting lane 4: `Ejecting` with its sensors as they were, the unit winding it back for 5 s and
stopping, AFC idle with the lane `None` and prep still up, then prep clear; `LANE_UNLOAD` does
the same for any lane), and, ACE only, `ace_rollback` (the firmware rewinding lane 4's slot;
empty it first with `HELIX_MOCK_AMS_FILL=,,,empty`, and no lane moves).

### Buffer reading scenarios

Mock scenarios that put a filament buffer reading on the Filament Buffer widget, the loaded-spool card, the path box and the Buffer Status modal. Apply one with `helix-screen ctl scenario <name>` (they drive the mock AMS backend, so the whole reading chain runs). `buffer_fps*` set the pressure sensor on the mock AMS units, so they work with any `HELIX_MOCK_AMS` type but Happy Hare; `sync_feedback_tight` is Happy Hare's. The set point is 50% unless noted.

| Scenario | Reading |
|----------|---------|
| `buffer_fps` | Two-ended pressure (as an AFC `FPS_PSF` reports) 32%, below the set point: running tight, amber |
| `buffer_fps_loose` | Pressure 71%, above the set point: running loose, red |
| `buffer_fps_on_target` | Pressure 52%: balanced, neutral grey |
| `buffer_fps_danger` | Pressure 8%, pinned near the tight end: red |
| `buffer_fps_no_target` | Pressure 32% with no set point: "Pressure: 32%" as text, no slider |
| `buffer_fps_with_clog` | Pressure 32% plus AFC fault detection reporting, so the buffer reading and the clog arc show together |
| `buffer_pressure_on_target` | One-sided pressure 52% (compression only, as OpenAMS reports): "At target", neutral |
| `buffer_pressure_below` | One-sided pressure 32%: "Below target", neutral (less compression is not a fault) |
| `buffer_pressure_above` | One-sided pressure 71%: "Above target", neutral |
| `buffer_pressure_full` | One-sided pressure 97%: danger (jammed or the toolhead is not taking it) |
| `buffer_pressure_empty_loaded` | One-sided pressure 3% with filament loaded: warning (feed not engaging) |
| `buffer_pressure_empty_unloaded` | One-sided pressure 3% with no filament: neutral |
| `buffer_pressure_no_target` | One-sided pressure 53% with no set point: the gauge with no tick, "Pressure: 53%" |
| `sync_feedback_tight` | Happy Hare sync feedback at -45%, leaning to tension; labelled "Sync" |

The trace holds each reading as a step, so a scenario change shows as a step in the last minute.

### Lane sensor scenarios

`lane2_filled` and `lane2_empty` set the second lane's sensor to reading a spool or reading empty, as a spool fed in or a runout reports it, so an open spool editor can be watched following its lane. They need the mock AMS backend (`HELIX_MOCK_AMS_UNITS`, or any other knob only it serves); on a real backend they log a warning and change nothing.

```bash
HELIX_MOCK_AMS_UNITS=4,2 ./build/bin/helix-screen --test -vv --remote-socket "$HELIX_SOCK"
./build/bin/helix-screen ctl -s "$HELIX_SOCK" scenario lane2_empty
```

### `HELIX_MOCK_THROTTLE`

Inject host throttle flags into the mock performance sampler so the performance panel's under-voltage / frequency-capped warnings can be seen without an actually-throttled Pi.

| Property | Value |
|----------|-------|
| **Values** | `freq_capped_prev` → `0x40000` "Frequency previously capped". Any other non-empty value → `0x50000` "Under-voltage detected (now)". |
| **Default** | Unset — no throttle flags |
| **File** | `src/diagnostics/mock_performance_source.cpp` |

```bash
# Under-voltage warning (any non-empty value that isn't freq_capped_prev)
HELIX_MOCK_THROTTLE=1 ./build/bin/helix-screen --test -vv

# "Frequency previously capped" instead
HELIX_MOCK_THROTTLE=freq_capped_prev ./build/bin/helix-screen --test -vv
```

Applied on every sampler tick, so the flags persist for the whole run rather than firing once.

### `HELIX_MOCK_DISK_FREE_MB`

Set the free space the mock reports for the gcodes disk, so the host-health widget's low-disk warning (below 500 MB) can be seen without filling a disk. Both the mock performance sampler and the mock Moonraker client's `server.files.get_directory` answer read it.

| Property | Value |
|----------|-------|
| **Values** | A whole number of megabytes, capped at the 29 GB mock disk |
| **Default** | Unset: 18 GB free of 29 GB |
| **Files** | `include/mock_disk_usage.h`, `src/diagnostics/mock_performance_source.cpp`, `src/mock/moonraker_client_mock_files.cpp` |

```bash
HELIX_MOCK_DISK_FREE_MB=300 ./build/bin/helix-screen --test -vv
```

### `INPUT_SHAPER_DEMO_KALICO`

Swap the input-shaper panel's injected demo results for a Kalico-shaped shaper list. Kalico reports smooth shapers (`smooth_zv`, `smooth_mzv`, `smooth_ei`, `smooth_2hump_ei`, `smooth_zvd_ei`, `smooth_si`) alongside the discrete ones; stock Klipper reports five discrete shapers only. Used for screenshots and for checking that the recommendation UI handles the longer list.

| Property | Value |
|----------|-------|
| **Values** | `1`, `true`, `yes` or `on` enables; anything else leaves it off |
| **Default** | Unset — standard Klipper shaper list |
| **File** | `src/ui/calibration/ui_panel_input_shaper.cpp` (`inject_demo_results()`) |

```bash
# Kalico-style shaper results in the demo/screenshot path
INPUT_SHAPER_DEMO_KALICO=1 ./build/bin/helix-screen --test -vv &
./build/bin/helix-screen ctl demo input-shaper
```

**Only affects the demo injection path.** A real (or mock-driven) calibration run ignores this variable entirely. Like `HELIX_MOCK_KALICO`, the comparison is strict equality against `"1"`.

### `HELIX_MOCK_BELT_A_HZ`

Set belt path A's simulated resonance peak (Hz) in the mock's `TEST_RESONANCES` simulation. Path A is the `AXIS=1,-1` diagonal (Voron/Shake&Tune naming). Re-measuring a path with a full sweep, while no tune script is set, walks its peak toward the other path's by up to 4 Hz per run, so the tuning loop converges the way cranking a belt tensioner does.

| Property | Value |
|----------|-------|
| **Values** | Positive float (Hz) |
| **Default** | `110` |
| **File** | `src/mock/moonraker_client_mock.cpp` (`MoonrakerClientMock` constructor) |

```bash
# Start both belts 2 Hz apart, just inside the MATCHED band
HELIX_MOCK_BELT_A_HZ=104 HELIX_MOCK_BELT_B_HZ=102 ./build/bin/helix-screen --test --sim-speed 6 -vv
```

### `HELIX_MOCK_BELT_B_HZ`

Set belt path B's simulated resonance peak (Hz), the `AXIS=1,1` diagonal. Read once at mock construction, alongside `HELIX_MOCK_BELT_A_HZ`. The defaults (110/98) sit 12 Hz apart, deliberately in "Poor match" territory so the belt-tension loop is visible from the first sweep.

| Property | Value |
|----------|-------|
| **Values** | Positive float (Hz) |
| **Default** | `98` |
| **File** | `src/mock/moonraker_client_mock.cpp` (`MoonrakerClientMock` constructor) |

```bash
# A stiff A belt and a loose B belt
HELIX_MOCK_BELT_A_HZ=115 HELIX_MOCK_BELT_B_HZ=95 ./build/bin/helix-screen --test --sim-speed 6 -vv
```

### `HELIX_MOCK_BELT_TUNE_SCRIPT`

Script one belt path's peak across the guided tuning loop. A path's first sweep reads its seeded peak (`HELIX_MOCK_BELT_A_HZ` / `_B_HZ`); every sweep of the named path after that, full or windowed (`TEST_RESONANCES ... FREQ_START= FREQ_END=`), plays the next value in the list, and the last value holds once the list runs out. So the calibration turn's full sweeps and the narrow rounds after it can all be scripted. While either path has a script, no sweep applies the re-measure walk described under `HELIX_MOCK_BELT_A_HZ`. The CSV always spans the configured range, as Klipper's does. Read once at mock construction. An empty or non-numeric item is skipped with a warning, and a prefix other than `A:` or `B:` drops the whole value.

Without a script the walk runs on full re-measures, so a plain `--test` run still registers the calibration turn: A's 110 Hz and B's 98 Hz walk to 106 and 102 on the calibration sweep.

| Property | Value |
|----------|-------|
| **Values** | `<A\|B>:<hz>,<hz>,...`; the item `flat` writes a featureless curve (noise floor, no peak) for that sweep, which reaches the no-peak round |
| **Default** | unset: sweeps after the first walk the peaks as `HELIX_MOCK_BELT_A_HZ` describes |
| **File** | `src/mock/moonraker_client_mock.cpp` (`apply_belt_tune_script`, `dispatch_test_resonances_response`) |

```bash
# B: the calibration sweep barely moves (98.3), a second turn registers (102.1),
# then the narrow rounds climb toward A (110 Hz)
HELIX_MOCK_BELT_TUNE_SCRIPT="B:98.3,102.1,102.1,105.0,108.5,109.9" ./build/bin/helix-screen --test --sim-speed 6 -vv

# B's second sweep finds no peak
HELIX_MOCK_BELT_TUNE_SCRIPT="B:flat,104" ./build/bin/helix-screen --test --sim-speed 6 -vv
```

### Live sweep preview under `--test`

No variable switches this on: under `--test` the live sweep charts (Input Shaper panel and
wizard step, Belt Balance) are fed by the mock printer's own accelerometer stream, so the
whole path from the loop thread to the chart runs without hardware.

- **The stream.** `MockAccelBatchSource` (`include/accel_batch_source_mock.h`) plays a synthetic
  sweep (`SweepSynth`) through the callbacks klippy's dump endpoint feeds, on a private
  libhv loop thread, one batch per `kBatchIntervalMs` of wall time. `make_accel_batch_source`
  picks it when `RuntimeConfig::should_mock_moonraker()`; the mock's
  `MoonrakerClientMock::make_accel_batch_source` hands it the response of the sweep it
  started last. The stream's ramp starts `kDriveLeadS` after the stream, as a real one
  trails the console line the preview attaches on.
- **The response.** It matches the CSV the mock writes for the same sweep, so the swap to
  the CSV curve is seamless. Belt paths follow `HELIX_MOCK_BELT_A_HZ` / `_B_HZ` (and the
  tune script); `SHAPER_CALIBRATE` peaks at 53.8 Hz (X) and 48.2 Hz (Y).
- **Pacing.** `--sim-speed` scales the stream (stream seconds per wall second) and the
  console lines together, so the two stay in step at any factor. Check the preview at 4-10x, as for
  any active sweep.
- **Realtime shaper sweep.** `SHAPER_CALIBRATE` plays one `Testing frequency` line per whole
  Hz at the belt sweep's cadence when `MoonrakerClientMock::set_shaper_sweep_realtime` is on,
  which `MoonrakerManager` sets for the app. Unit tests keep the compact 20-line transcript.
- **Failure modes.** `HELIX_MOCK_BELT_FAIL=stall` and the other modes end the console
  transcript as before, and the preview stops with the run. `HELIX_SWEEP_PREVIEW_OFF=1`
  (`ENVIRONMENT_VARIABLES.md`) removes the preview under `--test` too.

### `HELIX_MOCK_BELT_FAIL`

Make the mock's next `TEST_RESONANCES` run fail the way real hardware does, so the belt-tension UI's error paths are reachable without a printer. Read once at mock construction.

| Property | Value |
|----------|-------|
| **Values** | `stall` \| `nofile` \| `multichip` \| `error` \| `kalico` |
| **Default** | unset — a normal sweep that writes its CSV |
| **File** | `src/mock/moonraker_client_mock.cpp` (`MoonrakerClientMock` constructor, `dispatch_test_resonances_response`) |

```bash
# Kalico dialect: two-part axis names and an extra accel_per_hz CSV column
HELIX_MOCK_BELT_FAIL=kalico ./build/bin/helix-screen --test --sim-speed 6 -vv

# Sweep stalls at its midpoint and never reports a file
HELIX_MOCK_BELT_FAIL=stall ./build/bin/helix-screen --test --sim-speed 6 -vv
```

`stall` stops emitting at the sweep midpoint, `nofile` names a CSV path it never writes, `multichip` writes per-chip columns (`adxl345`, `adxl345_hotend`) instead of a summed `psd_xyz`, `error` dies after three lines with `!! Invalid adxl345 id (got 0 vs e5).`, and `kalico` switches the transcript and CSV to Kalico's dialect. An unrecognized value leaves the normal behavior in place.

### `HELIX_MOCK_BELT_CSV_A` / `HELIX_MOCK_BELT_CSV_B`

Replay a real `TEST_RESONANCES OUTPUT=resonances` capture as that path's result, instead of the synthetic curve, so the belt-tension RESULTS screen can be seen on real data. The file is copied to the path the mock's "Resonances data written to" line names. Read at the end of each sweep; ignored under a `HELIX_MOCK_BELT_FAIL` mode. Pair it with `HELIX_MOCK_BELT_RANGE` so the analysis uses the band the capture was swept over.

| Property | Value |
|----------|-------|
| **Values** | Path to a resonances CSV (Path A = the `AXIS=1,-1` capture, Path B = `AXIS=1,1`) |
| **Default** | unset — the synthetic curve from `HELIX_MOCK_BELT_A_HZ` / `_B_HZ` |
| **File** | `src/mock/moonraker_client_mock.cpp` (`dispatch_test_resonances_response`) |

```bash
# The real Voron 2.4 pair from the test fixtures, over its 5-135 Hz sweep
F=tests/fixtures/belt_sweeps
HELIX_MOCK_BELT_CSV_A=$F/voron24_kalico_axis_1_-1.csv HELIX_MOCK_BELT_CSV_B=$F/voron24_kalico_axis_1_1.csv \
  ./build/bin/helix-screen --test --sim-speed 50 -vv
```

### `HELIX_MOCK_BELT_RANGE`

The `[resonance_tester]` sweep range the mock reports in its configfile and sweeps in `TEST_RESONANCES`, as `<min>-<max>` in Hz. Read once at mock construction. An unparsable value, or one where max is not above min, leaves the default.

| Property | Value |
|----------|-------|
| **Values** | `<min>-<max>`, e.g. `5-100` |
| **Default** | `5-135` |
| **File** | `src/mock/moonraker_client_mock.cpp` (`MoonrakerClientMock` constructor) |

```bash
# The Snapmaker U1's band, with its real capture
F=tests/fixtures/belt_sweeps
HELIX_MOCK_BELT_RANGE=5-100 HELIX_MOCK_BELT_CSV_A=$F/u1_axis_1_-1.csv HELIX_MOCK_BELT_CSV_B=$F/u1_axis_1_1.csv \
  ./build/bin/helix-screen --test --sim-speed 50 -vv
```

