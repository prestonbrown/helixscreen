# ESP32 Port (BTT K-Touch): developer guide

HelixScreen runs natively on the BigTreeTech K-Touch, an ESP32-S3 panel (8MB octal PSRAM, 16MB flash, 800x480 RGB,
GT911 touch; hardware notes in
[`printer-research/BTT_K_TOUCH_HARDWARE.md`](printer-research/BTT_K_TOUCH_HARDWARE.md)). This page is the hands-on
part: building, flashing, the serial console, the gates, and the debugging recipes. How the firmware is put
together (the source subset, memory model, tasks, boot order, rendering, networking, storage, OTA) is [architecture
chapter 17](architecture/17-esp32-firmware.md); read it before changing anything under
`firmware/helixscreen-esp32/`. Users install from
[`../user/guide/install-esp32.md`](../user/guide/install-esp32.md). The feasibility numbers behind the port are in
[`ESP32_NATIVE_AUDIT.md`](ESP32_NATIVE_AUDIT.md).

ESP32 is not built or shipped on the `release/1.0` line (`.github/workflows/esp32-build.yml` skips it).

## Changing shared code

Most firmware breakage comes from ordinary `src/` changes, because nothing in `make` or `make test` compiles the
firmware. Before you commit:

- **New `src/` file:** add it to `firmware/helixscreen-esp32/components/helixapp/app_srcs.txt` or to
  `app_srcs_excluded.txt` with a reason. `scripts/check_esp32_app_srcs.py` fails the push otherwise.
- **New call from a compiled file into an excluded one:** guard it, stub it, or inline it in the header. The land gate
  fails on the symbol; a stub for another member of the same class does not cover it.
- **New virtual on a class the firmware stubs:** stub it too. The stub's vtable names every virtual, so the image
  fails to link even when no firmware code calls it. `scripts/check_esp32_stub_coverage.py` fails the commit.
- **New XML subject or callback:** its registration must be in a file and an `#if` branch the firmware compiles, or
  on the device the binding resolves to nothing. `scripts/check_esp32_xml_bindings.py` fails it, unless every binding
  sits in a screen `scripts/esp32_xml_exempt_screens.txt` lists as one the firmware never opens.
- **Exceptions:** no `try`/`catch`/`throw`, and none of the calls that compile and then abort (`j.value("k", d)`,
  `j.at("k")`, one-argument `json::parse`, `std::sto*`, value-form `std::any_cast`). Use `json_util`'s readers,
  `text_io::parse_leading` and `include/exception_policy.h`.
- **Includes:** no `<regex>`, `<filesystem>`, `<locale>` or any iostream header (`<sstream>`, `<fstream>`,
  `<iomanip>`...; each links libstdc++'s locale machinery), and `<spdlog/fmt/fmt.h>` rather than `<fmt/format.h>`,
  which the firmware toolchain does not have.
- **Statics:** a large static in a firmware-compiled file is `HELIX_PSRAM_BSS`, `const`, or heap.
  `check_esp32_size.py` fails CI when `.dram0.bss` crosses its ceiling, and on the device the symptom is
  `wifi:malloc buffer fail` at boot and no WiFi. Small ones add up: every `lv_subject_t` and
  text buffer a home widget keeps at namespace scope counts, and the widgets that ship them
  (`src/ui/panel_widgets/toolhead_widget.cpp`, `host_health_widget.cpp`, `bed_mesh_tile_widget.cpp`,
  `dryer_widget.cpp`, `dryer_model.cpp`, `tool_switcher_widget.cpp`) declare them all `HELIX_PSRAM_BSS`, as
  do the state singletons they read (`src/printer/bed_mesh_state.cpp`, `src/diagnostics/performance_state.cpp`).
  The same goes beyond the home screen: the AMS sidebar's and context menu's subjects and hint buffers
  (`src/ui/filament/ui_ams_sidebar.cpp`, `src/ui/filament/ui_ams_context_menu.cpp`), the theme's XML subjects
  (`src/ui/theme/theme_manager.cpp#subjects`) and `SettingsManager`
  (`src/settings/settings_manager.cpp#"static HELIX_PSRAM_BSS SettingsManager instance"`). Do the same for a new widget's, overlay's
  or model's subjects, buffers and singleton. Subjects registered at app runtime are first touched after PSRAM
  is up, which is what makes the attribute legal.
- **Subject registration macros:** `UI_MANAGED_SUBJECT_*` (`include/subject_managed_panel.h`) and
  `UI_SUBJECT_INIT_AND_REGISTER_*` (`include/system/subject_registry.h`) init the subject and then make one call,
  into `helix::publish_managed_subject()` or `helix::publish_subject()`, which register and record it out of
  line. Hundreds of call sites expanding the whole sequence inline cost about 63 KB of image, so a new
  registration macro follows the same shape: a thin macro over one out-of-line helper.
- **Compile check:** CI's `esp32-build` job is the ESP32 check; no hook and no `make land-gate` step
  compiles firmware. It catches the host-green, Xtensa-red class (`int32_t` is `long`, `-fno-exceptions`).
  For a quick answer before pushing, run `scripts/esp32_syntax_check.py` by hand: it compiles the touched
  firmware units `-fsyntax-only` in the `espressif/idf` image (`--staged`, or `--base SHA`).

## The K-Touch feature profile

The firmware leaves out a feature by turning its `HELIX_HAS_*` gate off in
`firmware/helixscreen-esp32/components/helixapp/CMakeLists.txt`. Every gate's default is in
`include/helix_features.h`, so the desktop and Pi builds keep the feature. The gated `.cpp` files move from
`app_srcs.txt` to `app_srcs_excluded.txt`, and the screens only that feature opens are listed in
`scripts/esp32_xml_exempt_screens.txt`. That CMake block is the one K-Touch feature profile. Beyond the v1 Core+AMS
cut, it removes:

| Gate | What the panel loses | Entry points removed |
|---|---|---|
| `HELIX_HAS_CONSOLE=0` | The G-code console, its settings overlay and the home Console widget | The Advanced page's G-code Console row hides on `platform_console_supported` (0 on the firmware), and the widget is not in the home catalog |
| `HELIX_HAS_SNAKE_GAME=0` | The Snake easter egg | Seven taps on the About page's printer name do nothing |
| `HELIX_HAS_TOOL_MAP_EDITOR=0` | The Tool Map editor, its draft model and the backends' batch apply (`apply_tool_map()`, `tool_map_defaults()`, the batch hooks) | The AMS device operations Tool Map row stays hidden |
| `HELIX_HAS_AMS_STATISTICS=0` | The filament Statistics screen, its service counters, over-limit pill and toast, and the Happy Hare / AFC statistics readers (#1918) | The Statistics row in AMS device operations stays hidden |
| `HELIX_HAS_PATH_SENSORS=0` | Path sensors as ground truth (#1918): the backends' `IPathSensors`, the Happy Hare `homing` and sensor-object reads, the rule that clamps the drawn tip at an empty sensor, the canvas's sensor marks, "!" and homing ring, and the Sensors readout. The canvas draws the tracked position alone | The AMS device operations Sensors row stays hidden: `ams_path_sensor_count` and `ams_path_sensor_conflict` still register at 0 for the XML that binds them |
| `HELIX_HAS_PAUSE_COUNTDOWN=0` | The pause countdown ("Heater off in 4:59", then "Idle timeout in ..."): `ui_ams_pause_countdown.cpp`, the countdown text, Happy Hare's `IPauseDeadlines` and its `hotend_off_time` / `idle_timeout_time` subscription (#1918). `ReactorClock` stays: next-spool and the dryer read it | The countdown line on the paused print card and the filament fault dialogs stays hidden. `excluded_subsystems_stub.cpp` registers `ams_pause_countdown` empty and `ams_pause_countdown_shown` at 0 for the `pause_countdown_line` that binds them |
| `HELIX_HAS_AMS_DEVICE_EXTRAS=0` | Filament system device extras (#1918): Happy Hare 4.x's Device Ops controls (`append_v4_controls_locked()` / `execute_v4_control()`: FlowGuard, sync feedback and its buttons, fans), next-spool assignment (`INextSpoolAssign` on Happy Hare and AFC, `helix::ui::assign_next_load()`, AmsState's next-load line and its countdown), the spool editor's TD-1 Measured row, and the buffer modal's Flow help. `ReactorClock` stays: the dryer reads it | Those Device Ops rows are not offered. The sidebar's next-load row, the editor's Measured row and the Flow (i) stay hidden: `ams_next_load_spool`, `ams_edit_measured_shown` and `buf_flow_help_available` still register at 0, and their callbacks do nothing. The status, toolchange target, Enable, selector and clog bar with its peaks stay |
| `HELIX_HAS_LAYOUT_TEMPLATES=0` | Home layout templates: loading Glance and Pro (`load_template_overlay()`), applying and previewing them, and the HomePanel picker | Every page follows the default table. `home_layout_templates_shipped` registers at 0, so Edit Mode shows no Layout button and the + adds an empty page; the picker callbacks do nothing |
| `HELIX_HAS_SIDE_BAND=0` | The ultrawide side band (`src/ui/ui_side_band.cpp`): Motion beside Controls and the AMS view beside Filament. The K-Touch panel is never ultrawide, so nothing visible goes | None. `excluded_subsystems_stub.cpp` links no-op `SideBand` definitions: the band never shows, `SideBand::take_open_request()` is false so Motion and the AMS views open as overlays, and `controls_side_band`, `filament_side_band`, `motion_in_side_band` and `ams_in_side_band` still register at 0 for the XML that binds them |

Measured with the app-component LTO build (#1916): with the console and Snake gates at 0 the app image went from 6,197,264 to 6,164,992 bytes, saving
32,272 bytes, nearly all of it in `.flash.text` (29 KB) and `.flash.rodata` (3 KB). The ceiling is `app_max_bytes` in
`firmware/helixscreen-esp32/size_budget.json` (the 11.5MB slot less a 100 KiB margin), and `scripts/check_esp32_size.py` fails a CI build whose image exceeds it. To cut another feature, gate it the same way and record the measured saving in this table.

## Building

CI (`.github/workflows/esp32-build.yml`) is the reference recipe. ESP-IDF is pinned (`ESP_IDF_VERSION`, v5.5.5);
the image size depends on the IDF container as well as the code (unwind table size varies between releases), so
re-measure the image against `size_budget.json` before moving the pin.

```bash
make apply-patches                       # LVGL patches, from the repo root
cd firmware/helixscreen-esp32
idf.py reconfigure || true               # fetches managed components (frogfs's packer); fails on the missing image
python3 ../../scripts/esp32_printer_images.py   # needs Pillow; staging regenerates them when absent
python3 ../../scripts/esp32_stage_assets.py     # minified ui_xml/ + ui_xml_overrides/, compact translation packs, config JSON, pictures
python3 ../../scripts/esp32_pack_assets.py      # needs pyyaml; build/storage_frogfs.bin, gated on the partition
idf.py build
python3 ../../scripts/check_esp32_size.py build/helixscreen_esp32.bin size_budget.json build/helixscreen_esp32.map
```

The packed asset image is a build input: `main/CMakeLists.txt` refuses to configure without it and
`scripts/esp32_check_asset_staleness.py` fails a build whose image is older than any XML, asset or picture. Re-run
stage and pack after editing `ui_xml/`. Translations ship as compact packs, the English tags stored once for every
language (TRANSLATION_SYSTEM.md § "Compact packs"); ja and zh stay out until the firmware ships a CJK font.

On a jobpool machine run the IDF steps in the `espressif/idf:v5.5.5` container through `scripts/pool-docker.sh`, so
the firmware's ninja joins the machine-wide pool; `scripts/esp32_build_debug_heap.sh` is a working example of the
`docker run` line, including the extra read-only mount a `setup-worktree.sh` tree needs for its symlinked `lib/`.
Natively, source ESP-IDF's environment first (`. $IDF_PATH/export.sh`).

### Code-generation flags

`helixapp` and `helixnet` build with `-fno-ipa-sra -fno-ipa-cp-clone -fno-partial-inlining`, which stops GCC
emitting a private copy of the same inline helper in every translation unit (about 160 KB of image). Leave the
Xtensa literal-pool placement at its default. Measured on helixapp with LTO on (#1921), against a 6,197,264 byte
image with 5,208,040 bytes of `.flash.text`:

| Flags on helixapp and the LTO link | Image (bytes) | `.flash.text` change | Result |
|------|---:|---:|------|
| none (default) | 6,197,264 | | |
| `-mtext-section-literals` | 6,806,128 | +608,860 | Links, 9.6 KB under a 0x680000 app slot |
| `-mauto-litpools` | 6,879,968 | +682,796 | Overflows a 0x680000 app slot by 0xfae0 |

`.flash.rodata` moves by under 100 bytes, and IRAM and DRAM not at all. The likely cause is sharing: in the default
layout the linker can share one literal among the functions of a `.literal` section, while pools in `.text` give each
function its own copies. `-mauto-litpools` implies
text-section literals, so the two together are no better than `-mauto-litpools` alone.

The LTO link passes `-Wa,--no-target-align -Wl,--size-opt`. By default the assembler pads branch targets and
return points so they do not straddle an instruction-fetch boundary, and the linker inserts no-ops or widens
instructions to keep that alignment when it turns a long call into a direct `call8`. Both flags drop only that
optional padding. `LOOP` instructions keep their required alignment, because the assembler aligns them whatever the
flag says (the Xtensa backend of binutils' GNU assembler, and the GAS manual under `--target-align`). Measured on main cfd1ca8a21 in
`espressif/idf:v5.5.5`, as deltas against a baseline built the same way:

| Flags | Image change (bytes) | `.flash.text` | `.iram0.text` | K-Touch render (16 full refreshes, ms) |
|------|---:|---:|---:|------|
| none (baseline) | | 5,703,708 | 65,123 | 3,526 to 3,716 over four runs |
| `-Wl,--size-opt` | -14,800 | -13,872 | -928 | 3,374 and 3,451 |
| `-Wa,--no-target-align` on the LTO link | -96,080 | -96,076 | 0 | 3,593 to 3,717 over four runs |
| both (shipped) | -110,672 | -109,740 | -928 | 3,586 and 3,665 |
| both, plus `-Wa,--no-target-align` on every component | -114,048 | -112,796 | -1,248 | not measured |
| `-mextra-l32r-costs=4` on helixapp and the LTO link | 0 | 0 | 0 | not measured |

Render time is the sum of the `slow refresh cycle` lines over four rounds of navbar taps through Controls,
Filament, Settings and Home. Every variant falls within the baseline's own spread between runs, and none added
`[scanout]` underruns or `late blit` lines. The every-component variant saves only 3.4 KB more, and it would also
strip the padding from LVGL's drawing code and the ESP-IDF IRAM code, so those keep the default.

### Local configuration

`sdkconfig.local` in the firmware directory is git-ignored and layered over `sdkconfig.defaults` when present. Put
bench-only values there, never in a committed file:

| Option | Use |
|--------|-----|
| `CONFIG_HELIX_HIL_WIFI_SSID` / `_PASS` | Seed WiFi without the first-boot portal |
| `CONFIG_HELIX_HIL_MOONRAKER_URL` | First-boot Moonraker host (`ws://host:7125/websocket`); never overrides a host saved in Settings |
| `CONFIG_HELIX_MOCK_PRINTER=y` | Synthetic printer, no network (chapter 17, Mock mode) |
| `CONFIG_HELIX_LOG_STRIP_DEBUG=n` | Keep `spdlog::debug`/`trace`; stripped by default, so a debug line you add does not print |
| `CONFIG_HELIX_LOG_TOKENIZE=n` | Print info/warn/error/critical as plain text instead of token records (section "Reading the log") |
| `CONFIG_HELIX_SUBJECT_DEBUG_STRIP=n` | Keep the subject macros' `SubjectDebugRegistry` records, so an LVGL subject warning names the subject |
| `CONFIG_HELIX_AMS_HTTP_POLL_BACKENDS=y` | Let the ACE and AD5X IFS backends run |
| `CONFIG_HELIX_FAULT_CRASH_HOST` | Abort when connected to a matching host, to exercise the boot crash guard (#1750) |
| `CONFIG_HELIX_NET_HIL` / `CONFIG_HELIX_HTTP_HIL` | Test-only transport and HTTP-lane probes |
| `CONFIG_HELIX_ASSET_CHECK=n` | Mount whatever the asset partition holds instead of checking it against the app's built-in asset hash (section "Flashing") |
| `CONFIG_HELIX_OTA_MIRROR_URL` / `CONFIG_HELIX_OTA_TEST_PUBKEY` / `CONFIG_HELIX_OTA_TEST_PQ_PUBKEYS` | Point over-the-air updates at a local mirror and trust a throwaway minisign key and its post-quantum key lines (space-separated), for a bench test (section "Over-the-air updates") |
| `CONFIG_HELIX_BENCH_ABORT_BEFORE_CONFIRM=y` | A newly installed image aborts instead of confirming itself, so the recovery app's fallback runs on the bench |

`HELIX_SDKCONFIG_OVERLAY=<file>` layers one more file last; the debug-heap build uses it.

A bench build without a local toolchain comes from the esp32-build workflow by hand, on any branch but `main` and
`release/`: `gh workflow run esp32-build.yml --ref <branch> -f bench_pubkey=<RW... line> -f
bench_pq_pubkeys="<the two lines of its .pq.pub, space-separated>" -f bench_mirror=http://<host>:<port> -f bench_version=<version> [-f bench_abort_before_confirm=true]`. It writes the
keys, the mirror and the abort into both apps' `sdkconfig.local` on the runner, builds the app to report
`bench_version` (the label the mirror serves it under, as a release's image reports its tag), and uploads
`esp32-flash-set-BENCH`, kept one day. The inputs show in the public run log: only the test public key and the
mirror URL go there.

## Flashing

Claim the board first (`scripts/helix-claim take device:ktouch-esp32 ...`, see the root `CLAUDE.md`). From the
build directory:

```bash
python -m esptool --chip esp32s3 -p /dev/ttyUSB0 -b 921600 \
    --before default_reset --after hard_reset write_flash @flash_args
```

Build `firmware/helixscreen-recovery` (`idf.py build` there) before the app: the app's `flash_args` then writes
the bootloader, partition table, `otadata`, the recovery app at `factory`, the app at `ota_0` and the asset image.
An app build without the recovery image warns, and a board flashed without it cannot update over the air. It never
touches `nvs` (WiFi credentials) or `cfg` (`settings.json`), so a reflash keeps the printer and the network.
Changing `partitions.csv` needs this full USB flash; OTA cannot move partitions. The release zip
(`scripts/esp32_package_release.sh`) carries a merged factory image that stops short of `cfg` and refuses to build
one that would reach it.

The app embeds the SHA-256 of the asset image it was built beside (`main/asset_image_id.cmake`) and checks the
asset partition against it at boot. On a mismatch it does not mount the partition. A release build (built by the
release workflow for VERSION.txt's tag from a clean tree; the configure step prints `HelixScreen release build:`)
shows a recovery screen and fetches its own version's asset image from the release mirror. A dev build never
fetches or erases anything: it shows "Assets don't match this build: reflash storage over USB". So after a
`ui_xml/` or asset edit, re-run stage and pack, run `idf.py build` (which records the new hash) and write both with
`flash_args`. An asset-only reflash (`idf.py -p /dev/ttyUSB0 storage-flash`) leaves the old app's hash in place
and shows that message, unless `sdkconfig.local` sets `CONFIG_HELIX_ASSET_CHECK=n`. A bench build that sets
`CONFIG_HELIX_OTA_TEST_PUBKEY` fetches its assets like a release build, from `CONFIG_HELIX_OTA_MIRROR_URL`
(`<mirror>/releases/v<VERSION.txt>/helixscreen-esp32-ktouch-storage-v<VERSION.txt>.bin`), so the whole update and
recovery path runs against a local mirror. Such a build also sets `CONFIG_HELIX_OTA_MIRROR_URL`: against the
production mirror it fetches the published storage image, which hashes wrong, and stops at "Reflash over USB". A
configure with `HELIX_RELEASE_TAG` set (every build the release workflow packages, dry runs included) fails on
any bench setting from the table above (`bench_guard.cmake` names each one it finds), and packaging refuses a
storage image whose hash is not the one the app was built with.

Without a dev setup, the same images install from a browser through the helixscreen.org/flash web flasher, or from
a release zip with esptool; [`../user/guide/install-esp32.md`](../user/guide/install-esp32.md) has both.

## Over-the-air updates

The board has one 11.5MB app slot (`ota_0`) and a recovery app in `factory` (`firmware/helixscreen-recovery`,
prestonbrown/helixscreen#2221). The app cannot write the slot it runs from, so the recovery app installs every
update. The decisions are platform-free in `include/system/ota_update.h` and `include/system/recovery_plan.h` with
host tests (`[ota_update]`, `[recovery_plan]`); the board's side is `components/helixapp/ota_update_esp.cpp`,
`asset_recovery_esp.cpp`, `components/recovery_handoff/` (shared by both apps) and the recovery project.

- The channel's `manifest.json` and `.minisig` come from the plain-HTTP mirror (`CONFIG_HELIX_OTA_MIRROR_URL`,
  `dl.helixscreen.org`). The signature must verify for that channel (`release_signature`), the tag must be
  `v<version>`, and the version must be newer than the installed one; an older one needs the user's confirmation.
- When the channel serves a newer release, the app writes an install request (channel, version, image sha256 and
  size) to NVS namespace `recovery`, selects `factory` (which erases `otadata`) and restarts. Recovery checks the
  signed manifest again with the same rules, installs only the exact image the request pins (a replayed or newer
  manifest voids it), streams the image (`assets["esp32-ktouch"].main`) into `ota_0` through an incremental
  SHA-256, and selects `ota_0` only when the whole image arrived at the manifest's size and hash. A power cut
  anywhere in that boots recovery again, which still holds the request and starts over.
- The bootloader starts recovery whenever `otadata` is blank or `ota_0` fails: a start that never confirmed
  (`ota_health_confirm()`), an app that marked itself invalid, or an image that does not verify. Recovery then
  reinstalls: the last release it installed that confirmed, else the newest release of the saved channel, stable
  or beta other than the one that failed, else the failed one once more, else it waits an hour and asks again. A
  channel's release older than the last good, the failed or recovery's own version is never taken, so a replayed
  old manifest cannot roll the board back. A release flashed over USB is recorded as the last good one before the
  first update replaces it.
- Recovery never holds an intact app hostage: a request whose manifest or signatures cannot be fetched is tried
  again a minute later, and on the third failure in a row (NVS `recovery`/`req_try`) the intact app boots again at
  once (`recovery::after_failed_request()`); a request that fails three times otherwise (a failed download, no
  network) is dropped and the app boots again, or a working release is reinstalled if the download erased it; three recovery crashes in a row (panic or watchdog, counted in RTC
  memory) boot an intact app untouched; an intact app whose saved network does not answer is booted
  back rather than held behind the portal; each attempt is marked running in NVS, so one the board
  dies in counts whatever the reset reason; three of those (or brownouts) with no app to boot stop recovery on a
  dim "power supply is too weak" notice that retries after 1, 4, then 24 hours; recovery's backlight is a fixed 40%; ota_0 is written header-last, so a cut or refused install never
  leaves a bootable image; the setup portal retries the saved network every 3 minutes and gives up
  after 20. A request recovery gives up without installing (no WiFi, no release it could fetch or verify, dropped
  after its attempts, or no longer served) leaves a note (`req_note`, `system/request_note.h`) and clears the request; the app shows "Update to vX didn't run" with the
  reason once it confirms, then clears the note and any request left in NVS. The app never reports its own version, so
  a note naming the release that did install says nothing. A rollback leaves its note before its download starts.
- Every start recovery hands to the app must confirm (about 7 s in), or the bootloader marks it aborted. Recovery
  records in NVS what it set out to do (`doing`, `recovery::Doing`): an aborted ota_0 is a cut start only when it
  was starting the app or waiting to; a cut install attempt of recovery's own counts as an interrupted attempt. A start
  cut by a power-on or brownout reset did not fail: recovery starts the same image again, with no download, up to
  twice (`recovery::kUnconfirmedRetries`). Past that a brownout reinstalls the last good release when it is
  another version (an update whose own start draws more than the supply carries; the app then says "Update to vX was
  rolled back"), else waits on the "too weak to start HelixScreen" notice (1, 4, then 24 hours, then one more start;
  a power-on during the wait starts it once more at once). A rollback that recovery gives up (no network, no mirror)
  leaves the update whole: it says the download failed and starts the update again after 10 minutes
  (`recovery::kRollbackRetryWaitS`); a brownout during the rollback takes the supply's wait; a power cycle during
  it starts the update. Any other reset counts
  as a failed start. A panic or watchdog reset is always a failed start. A failed NVS write is logged, and while one
  has failed no start is retried on a count or flag that may not have stuck and nothing waits on a grant that may not
  be stored: an intact app starts, anything else is installed. The count clears when an install
  activates or the app hands off.
- Recovery reads a manifest of at most 20 KB (`ota::kMaxRecoveryManifestBytes`, checked for every release by
  `check-esp32-manifest.sh`, and the release notes alone by the release's Plan job, which refuses notes past 12288 bytes as JSON though about 14.5 KB would fit beside today's images; 1.2.0-beta.1's were 19.3 KB, so 1.2.0's need trimming), only with a declared length and when the heap can hold it while it is parsed.
- Recovery joins the WiFi network the app saved (NVS `wifi`, `ssid`/`psk`). With none, it opens the
  `HelixScreen-XXXX` access point and a form at `http://4.3.2.1`, saves the network the board joins, and the app
  then starts with it. It does this only before a download: a fresh install boots the app, whose own setup asks for
  the network and the printer address.
- Its screen is a 1-bit canvas in internal RAM fed from the panel's bounce interrupt, so it stays steady through
  flash writes; no LVGL, no touch.
- The asset partition has no twin. The first boot of the new app finds the old assets, shows the recovery screen
  and fetches the asset image its build recorded, writing the partition's header sector last so an interrupted
  write never mounts. Once written, the recovery mounts them and boots the app in the same run (a restart would
  hand the bootloader a still-pending image, which it aborts), confirms it, and then restarts into a clean boot.
  A pending app that cannot get its assets rolls back after three failed fetches, and keeps no count across the
  rollback. A confirmed app keeps retrying network failures with backoff; it stops with "Reflash over USB" after
  three complete downloads that hash wrong, and separately after 200 downloads that failed after erasing the
  partition (counted before each erase and kept in NVS; a power-on starts that count over). Matching assets at
  boot clear the count.
- The serial console's `ota stable|beta|dev` starts an update. It is refused during a print.

### Why recovery is built this way

- **Plain HTTP, no TLS.** The minisign signature plus the image's sha256 carry the trust. A TLS
  stack and CA bundle cost about 0.6 MB, and a CA bundle frozen in a partition that is never
  updated stops working when the mirror's certificate chain changes.
- **Recovery is never updated over the air.** A cut while rewriting it would leave a device
  whose only fallback is broken. Only USB writes `factory`, so its size is fixed once a board
  is in a user's hands.
- **A signed manifest never expires,** so anyone on the network path can replay an old one.
  Hence an install the app asked for is pinned to version, sha256 and size, and an automatic
  reinstall never goes below the newest of the last good, the failed and recovery's own version.
- **The setup portal is an open access point with no authentication** (the screen has no input
  to set one). The most it can do is point recovery at a different network, from which it
  still installs only signed releases.

## JSON flash cost

`scripts/esp32_json_cost.py build/helixscreen_esp32.elf` shows what nlohmann/json costs in an
image: out-of-line functions, and code inlined per construct and per source file. LTO already
keeps one copy of each template instantiation, so `extern template` saves nothing. The bytes
that can be saved are inlined at call sites, mostly brace-init building and iteration. In
shared code:

- Build and walk with the out-of-line helpers in `include/json_utils.h`
  (`ObjectBuilder`, `string_array`, `objects_params`, `null_object`, `for_each_member`,
  `for_each_element`).
- Keep a constant table as a JSON text literal parsed once. A `0.1f` in brace-init stores
  `0.10000000149011612`, so write that in the text or the document no longer compares equal.
- The callback parser stays in the image: `src/printer/filament_database.cpp#read_asset_types`
  uses it.

## Serial console

The board's CH340 bridge resets the ESP32 every time the port is opened, and can drop off USB and re-enumerate
during boot. Open the port once per capture, and never run a reader that reopens on disconnect: each reopen resets
the board, which re-enumerates, forever.

`scripts/esp32_serial_snapshot.py` drives the console commands (`main/serial_snapshot.h`):

```bash
scripts/esp32_serial_snapshot.py /dev/ttyUSB0 out.png --settle 45            # screenshot once booted and connected
scripts/esp32_serial_snapshot.py /dev/ttyUSB0 out.png --tap 37,330 --settle 45   # tap the navbar gear first
scripts/esp32_serial_snapshot.py /dev/ttyUSB0 out.png --notes                # also print the notification history
```

Without `--settle` the capture lands during boot, before WiFi and Moonraker: zero temperatures and a grayed navbar
mean "not connected yet", not a bug. The log lines worth grepping are listed in chapter 17 (Crash recovery and
diagnostics); the boot heap gates print as `heap before pthread` and `internal heap before rgb panel`.

### Reading the log

`spdlog::info`/`warn`/`error`/`critical` print as token records, not text: a line `$` + base64 holding a
token and the call's arguments. The format strings stay out of the image (#1915); the build writes them to
`<build>/helixscreen_esp32.logtok.json`, and the release zip carries the same file as
`<zip folder>/helixscreen-esp32-ktouch-logtok.json`. Turn a capture back into text with the database of the build that
printed it:

```bash
scripts/detokenize_log.py build/helixscreen_esp32.logtok.json serial.log     # or pipe the console in
scripts/detokenize_log.py --level <db> serial.log                             # prefix [I]/[W]/[E]
```

Other lines (ESP-IDF's own logs, the snapshot protocol, `printf`) pass through unchanged. The firmware prints
`$HLT1:<first nine hex digits of the ELF SHA-256>` before its first record and every 200 after, the same
digits as the boot banner's `ELF file SHA256`; the tool warns when they do not match the database, because a
token then points at a different string. A record whose arguments did not fit its 192 bytes ends in `[cut]`.
The build fails when tokenizing is on and the ELF has no format strings, and the release packager refuses an
empty database.

How it works: in a firmware translation unit the shim (`components/helixnet/shim/spdlog_shim.h`) defines
`info(...)`, `warn(...)`, `error(...)` and `critical(...)` as macros that wrap a string-literal first argument
with its token: the offset of its stringized text in the ELF's `.helix_logfmt` section, which is `(INFO)` and
never loaded (`components/helixnet/helix_logfmt.ld`). Every call reaches one out-of-line emitter
(`shim/log_token_esp.cpp`) with the arguments type-erased by fmt, and the format string itself is never
referenced, so it never reaches flash. A call whose format is not a plain literal, or whose arguments include
a type with its own `fmt::formatter`, prints text as before. `debug`/`trace` are not tokenized. Measured on
the K-Touch image (#1915): 178,368 bytes smaller than the same tree with `CONFIG_HELIX_LOG_TOKENIZE=n`
(`.flash.rodata` -199,120, `.flash.text` +20,756).

A record is `$` + base64 without padding of: one level byte (spdlog numbering, `0x80` set when an argument
was cut or dropped), the token as unsigned LEB128, then per argument a tag byte and its payload: signed
integer as zigzag LEB128, unsigned and pointer as LEB128, double as 8 and float as 4 little-endian bytes,
bool and char as one byte, string as LEB128 length plus bytes (a separate tag when cut to fit), and a bare
tag for a value the encoder cannot carry. `shim/log_token.h` holds the tags; `scripts/detokenize_log.py` is
the only decoder. Changing the format means changing both, and the shared fixture
(`tests/fixtures/logtok/corpus.json`) fails the C++ and Python tests until they agree.

Why macros: a C++17 function cannot see its format literal as a constant, so hashing it at compile time
is out, and tokens from `__builtin_FILE`/`__builtin_LINE` would need the strings parsed back out of the
source. Two GCC behaviors shape the token macro: one section name shared by statics in inline and ordinary
functions is a "section type conflict", so each site gets `.helix_logfmt.<__COUNTER__>`; and under LTO an
inline function's static loses its section and lands in `.rodata` unless it is marked `used`.

Because those four names are macros there, a firmware-compiled declaration of any other function named
`info`, `warn`, `error` or `critical` with parameters must parenthesize its name (`static HardwareIssue
(info)(...)`); calls to it need nothing, and the firmware compile fails loudly on a declaration that forgets.
One case does not fail: such a function whose first parameter is a forwarding `T&&` or `auto` receives the
wrapper `helix::logtok::Site<N>` for a literal argument instead of the string, so give it a concrete string
parameter.

## Debugging recipes

| Symptom | Look at |
|---------|---------|
| Boot loop, `pthread_create failed: 12` or `no mem for bounce buffer` | Internal DRAM: compare `.dram0.bss` against `size_budget.json`, and the `[heap:*]` lines. A new static in a firmware file is the usual cause |
| WiFi never associates, `wifi:malloc buffer fail` | Same: internal DRAM at boot |
| Grayed navbar, `transport could not start` or `transport start refused` | The WebSocket task found no 8KB internal block; check what allocated internal RAM since boot |
| A one-frame glitch on some action | `[scanout] underruns` and `[present] late blit` in the same 10s window; a PSRAM heap walk or a flash write in that path |
| Taps land late during load | `slow ui cycle` / `slow refresh cycle`: the UI thread was busy and the taps waited in the touch queue |
| Taps lost | `stack` on the console prints `TOUCH: dropped_taps=N`: whole taps dropped because LVGL fell a full touch queue behind |
| Panic | Symbolize with `xtensa-esp32s3-elf-addr2line -pfiaC -e <elf>` against the exact ELF flashed; the crash log's `ELF file SHA256` names it |
| Heap corruption | `scripts/esp32_build_debug_heap.sh` builds with heap poisoning in its own directory and archives the matching ELF |
| Reconnect behavior | `scripts/esp32_ws_chaos_proxy.py` sits between the panel and Moonraker and drops the connection on demand |

## Gates

| Tool | When | What |
|------|------|------|
| `scripts/check_esp32_app_srcs.py` | push and land gate (`scripts/qc/esp32_app_srcs.sh`) | Manifest coverage, stale lines, locale-pulling includes, exception sites. `--link` reads native objects for a kept file calling a symbol only an excluded file defines, ratcheted by `scripts/esp32_link_baseline.txt`. It has a verdict only on Linux, with objects newer than their inputs; the land gate fails without one |
| `scripts/check_esp32_xml_bindings.py` | commit (`scripts/qc/esp32_xml_bindings.sh`) | XML bindings the firmware does not register, outside the screens `scripts/esp32_xml_exempt_screens.txt` exempts |
| `scripts/check_esp32_stub_coverage.py` | commit (`scripts/qc/esp32_stub_coverage.sh`) | A virtual (or a constructor a firmware source calls) of a class whose vtable the firmware emits, defined only in an excluded file. Escape hatch `// ESP32_STUB_OK: <reason>` on the definition |
| `scripts/esp32_syntax_check.py` | by hand only | Xtensa `-fsyntax-only` on touched firmware units; `esp32-build.yml` is the gate |
| `scripts/check_esp32_size.py` | `esp32-build.yml` | App image vs `app_max_bytes`, `.dram0.bss`/`.data` vs their ceilings, exception support, `std::locale` or IDF's TLS transport linked. A breach prints the eight largest inputs of the section (size, input section, object file) so the offending static is named; read that list before raising a ceiling |
| `tests/python/test_esp32_pack_assets.py` | `esp32-build.yml` | The frogfs packer round trip |
| `scripts/code_lint.sh` | `qc_code_lint` | A PSRAM heap walk on a per-event path (thumbnail, print select, print status) |
| `tests/unit/test_esp32_*.cpp` | unit sweep | Reconnect backoff, link liveness, transport ordering, the HTTP lane queue, tested on the host |

`size_budget.json` ceilings are raised only after checking internal free at boot on the device; the comment in that
file says so.
