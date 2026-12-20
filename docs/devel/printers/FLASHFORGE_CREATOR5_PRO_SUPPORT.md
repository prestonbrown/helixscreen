# FlashForge Creator 5 and Creator 5 Pro Support

The FlashForge Creator 5 line is served by the **unified MIPS32 target**: `make creator5`
is an alias of `make mips`, so its binary, toolchain and release asset are the K1/AD5X
one. The board is told apart at runtime, never at compile time (see the unified-block
comment in `mk/cross.mk`). This page covers what is specific to the printers: a 4-tool
toolchanger running a FlashForge Klipper fork on an Ingenic X2600 MIPS host. HelixScreen
carries two entries for the line: the **Creator 5 Pro**, which adds a chamber heater and
chamber fans over the base machine, and the heater-free **Creator 5**. Each is detected
on its own and gets its own preset (see "Printer detection and preset"); everything else
on this page applies to both models.

**Status: the UI runs on the printer** under both firmware families: Z-Mod
(`ghzserg/z_c5pro`) starts it in place of the stock UI (`DISPLAY_OFF HELIX=1`;
prestonbrown/helixscreen#1714), and Reforge (`Klipper4FlashForge/firmware`) ships without
`firmwareExe`, so nothing competes for the framebuffer. `helix-screen --version` answers
over SSH with the NaN2008 toolchain; the kernel refuses legacy-NaN executables with
ENOEXEC (see "NaN encoding").

Stock firmware packages, what each release changed (2.0.0 in detail), and the stock UI's
features against HelixScreen's are recorded in
[`../printer-research/FLASHFORGE_CREATOR5_FIRMWARE.md`](../printer-research/FLASHFORGE_CREATOR5_FIRMWARE.md).

**Status: the toolchanger is implemented and verified against the `creator5_zmod` mock**:
the four heads are driven by the tool changer backend through Z-Mod's own objects, with
mount/unmount and per-head colour and material (see "Z-Mod tool changer support" below).
A field bundle from a real Creator 5 Pro on Z-Mod 1.7.4 (`5WSPTZBL`, Oct 2026) confirms the
wire contract end to end: `zmod_color.get_status()` publishes `slots` (with per-head
`hasFilament`), `palette` and a live `active_tool_id` — the export
[ghzserg/z_c5pro#1](https://github.com/ghzserg/z_c5pro/pull/1) was upstreamed for, so the
#1714 boot-time and write-through dependencies are satisfied on zmod ≥ 1.7.4. Still open on
hardware: the swap-marker text the step bar parses (below) — if a build echoes different
wording, the bar stays silently suppressed until the parser learns it.

## Hardware (from the stock `firmwareExe` ELF and the device rootfs)

| Spec | Value |
|------|-------|
| SoC | Ingenic X2600 (XBurst2, MIPS32r2, 2 cores), the AD5X's SoC: the device tree reports `ingenic,x2600` |
| FPU / ABI | Hard float, 64-bit FPU (`-mfp64`), **NaN2008** (`/lib/ld-linux-mipsn8.so.1`) |
| RAM | 512 MB or 256 MB, depending on the unit (MemTotal ~472 MB on 117 and 209-228 MB on 41 of 158 Creator 5 installs in telemetry). U-Boot sets `mem=` from the DRAM it detects (see `../PERFORMANCE.md`) |
| Display | 800x480 panel; the framebuffer (`jzfb`, mode `U:480x800p-60`, virtual 480x1600) is exposed **portrait (480x800)**, upright at `display.rotate = 90` (verified on the printer). The preset carries it for installer installs and the board-mount table (`kKnownPanels` in `src/application/display_metrics.cpp`) applies it on a first boot without one, such as a Z-Mod unzip; fbdev `/dev/fb0`, no X11/Wayland/DRM |
| Touch | evdev, `/dev/input/event2` (auto-detected; override with `HELIX_TOUCH_DEVICE`) |
| Stock UI | `firmwareExe` - LVGL 8 on fbdev. **Also** hosts the port-8898 REST API, the MQTT cloud link, and the tool-pickup orchestration for UI-started prints |
| C library | glibc 2.33, built with Ingenic "MIPS Linux Tools GCC12.1 Release6.0.1 xburst2" (`mips-gcc1210-glibc233`), min kernel 3.10.14 |
| Stock libs on device | libcurl, OpenSSL 1.0.0, zlib, OpenCV 4.2, FFmpeg (libav* 56/58), libzip 5, libstdc++ (GCC 12) |
| Python | 3.8.2 at `/usr/prog/Python-3.8.2` |
| Klipper | FlashForge fork at `/usr/prog/klipper`, API socket `/tmp/uds`, config `/usr/data/config/printer.cfg` |
| Moonraker | Present (Mainsail works against the printer), default port 7125 |

### Filesystem layout

FlashForge layout, same family as the AD5X: `/usr/prog/` (programs), `/usr/data/` (user data,
large partition), `/usr/data/config/` (Klipper/Moonraker config), `/usr/data/firmwareRes/`
(stock UI resources, per-unit tool offsets in `config/device_config.conf` - back that up).

### Platform key and self-update

The unified build defines only `HELIX_PLATFORM_MIPS`, so `helix::platform::current_key()`
returns `"mips"` and self-update fetches the unified `mips` asset, the same bytes this
board runs. No creator5-specific asset exists or is needed.

The installer keeps the **ad5x** platform key for these boards: `detect_platform()`
(`scripts/lib/installer/platform.sh`) classifies any MIPS box with `/usr/data` +
`/usr/prog` that way, which downloads the unified mips build under the ad5x alias
(correct binary, correct paths). The board's own name comes from the `MACHINE=` line in
the stock `<app_startup.sh>` (`ff_machine_id()`), or, inside the Z-Mod chroot where that
file is unreachable, from the first word of `VERSION_CODENAME` in the chroot's
os-release; so `install.sh` reports a Creator 5 or Creator 5 Pro as itself and only uses
"ad5x" as the install-package label.

## NaN encoding

**This kernel refuses legacy-NaN executables.** Verified on the device: a legacy-NaN build
fails with `execve(...) = -1 ENOEXEC (Exec format error)`, while every stock binary carries
the `nan2008` ELF flag (busybox: `e_flags 0x70001405, noreorder, cpic, nan2008, o32,
mips32r2`; the rejected build was `0x70001007`, identical except for that bit). `-mnan=2008`
alone does not rescue a legacy-NaN toolchain: its `libc.a` is legacy-NaN and `ld` refuses to
link mixed NaN encodings.

That is exactly the ABI the unified target mandates (`-mnan=2008 -mfp64 -march=mips32r2`,
baked into the `helixscreen/toolchain-mips` toolchain and explicit in `mk/cross.mk`), so
the Creator 5 Pro rides it without a dedicated toolchain. The build is fully static (musl),
so the device's glibc 2.33 rootfs is irrelevant to it.

## Building

```bash
make creator5              # alias of: make PLATFORM_TARGET=mips
make creator5-docker       # alias of mips-docker (helixscreen/toolchain-mips image)
file build/mips/bin/helix-screen
# ELF 32-bit LSB executable, MIPS, MIPS32 rel2 version 1 (SYSV), statically linked, stripped
readelf -h build/mips/bin/helix-screen | grep Flags
# Flags: 0x70001407, noreorder, pic, cpic, nan2008, o32, mips32r2   <- nan2008 is the point
```

Output lands in `build/mips/`, the K1/AD5X build directory, because it is the same build.
The docker image is shared with K1/AD5X (`docker/Dockerfile.mips`), so nothing new is built
on first use if the unified image is already present.

### Release package

The unified binary ships as the `mips` release asset: `make release-mips` builds
`releases/helixscreen-mips.zip` (with k1/ad5x transition aliases), and
the release workflow's mips matrix entry publishes it. Same layout as every other platform
zip (`bin/`, `ui_xml/`, `assets/`, `config/`, `certs/`, `install.sh`); needs the
prerendered images first (`make venv-setup && make gen-all-images`, as `release.yml` does).
No preset is baked in: first boot runs the hardware wizard, whose detection applies
`assets/config/presets/creator5_pro.json` on a Pro and
`assets/config/presets/creator5.json` on a heater-free Creator 5.

The binary locates its data root relative to itself (`<root>/bin/helix-screen` ->
`<root>/ui_xml`), so unpack the zip as a whole (e.g. into `/usr/data/helixscreen/`)
and run `bin/helix-screen` from there; a bare binary fails with "Could not find
HelixScreen data root". `HELIX_DATA_DIR` overrides the lookup.

### Build configuration

| Setting | Value |
|---------|-------|
| `PLATFORM_TARGET` | `mips` (`creator5` is an alias) |
| Toolchain image | `helixscreen/toolchain-mips`: GCC 13.2 + musl 1.2.4, `mipsel-k1-linux-musl-`, nan2008/fp64 defaults |
| Architecture | `-march=mips32r2 -mtune=mips32r2 -mnan=2008 -mfp64`, little-endian, hard float |
| Linking | Fully static (musl), `-O2`, `-flto=auto`, gc-sections |
| Display backend | fbdev (`/dev/fb0`), 480x800 portrait framebuffer; the preset's `display.rotate = 90` presents it landscape |
| Input | evdev (auto-detect; `HELIX_TOUCH_DEVICE=/dev/input/event2` to pin) |
| SSL | Enabled (static OpenSSL in the toolchain image) |
| Platform defines | `HELIX_PLATFORM_MIPS` only, no creator5 define |
| Sound | Compiled in, same as K1/AD5X (`HELIX_HAS_SOUND` + tracker via the jz_pwm backend); whether this board has `/dev/jz_pwm` hardware is unverified (`ls /dev/jz_pwm` results go to [#1714](https://github.com/prestonbrown/helixscreen/issues/1714)) |
| Output | `build/mips/bin/helix-screen`, `helix-splash`; CA bundle in `build/mips/certs/` |

## Printer detection and preset

`assets/config/printer_database.json` carries two entries: `flashforge_creator_5_pro`
(preset `assets/config/presets/creator5_pro.json`, rotate 90) and `flashforge_creator_5`
(preset `assets/config/presets/creator5.json`, rotate 90, no chamber heater or chamber
fans). The chamber heater separates the models the way the chamber light separates the
AD5M pair: the Pro requires `heater_generic chamber_heater` once objects are reported,
while the Creator 5 excludes on its presence, so exactly one entry can score on a given
machine. The heater carries no confidence of its own: its config name is shared with
other enclosed printers (the K2 Plus ships one), so on its own it would name the Pro on
hardware that is not a Creator 5 at all. Two firmware families run on this hardware: the FlashForge fork (K4C5,
with `ff_*` printer objects) and Z-Mod (`ghzserg/z_c5pro`, no `ff_*` objects but
`gcode_button extruder_grab1..4`). The family fingerprints are shared across both
entries: `ff_toolchange` names the K4C5 firmware, `gcode_button extruder_grab1` names
the changer on either firmware, and `zmod_color` is corroborating-only because AD5X
Z-Mod carries it too. Z-Mod 1.7.4+ adds a second corroborator, the `zmod_afclite`
object (the AFC shim's own extra, field-confirmed in bundle `5WSPTZBL`), which the AD5X
never carries. The disambiguation against the AD5X runs both ways: both Creator 5
entries exclude on `zmod_ifs`/`SET_EXTRUDER_SLOT` (AD5X IFS), and the AD5X entry
excludes on `gcode_button extruder_grab1` and `zmod_afclite`. The directional pairs are pinned in
`tests/unit/test_printer_detector.cpp` (`[creator5]`).

Preset macro buttons for macros a firmware does not ship (e.g. `TOOLCHANGE_PARK` on Z-Mod)
render greyed out, not dead: `QuickActionButtons::update_button` keeps the button visible
and sets its `macro_N_available` subject to 0 when the macro is absent.

## Reforge tool changer support

Reforge's `[ff_toolchange]` publishes `toolchanger` and `tool T0..T3`, so the C5 runs on
the tool-changer backend, but its `SELECT_TOOL`/`UNSELECT_TOOL` take a tool number only
(`T=<n>` or `TOOL=T<n>`). A provider row keyed on `ff_toolchange` makes HelixScreen mount
with `SELECT_TOOL T=<n>` and park with a bare `UNSELECT_TOOL` (prestonbrown/helixscreen#2027);
Reforge rejects klipper-toolchanger's quoted `TOOL="tool T0"` with "TOOL must be T0..T3".
Details in [FILAMENT_BACKEND_TOOLCHANGER.md](../FILAMENT_BACKEND_TOOLCHANGER.md#reforge-on-the-creator-5-pro).

## Z-Mod tool changer support

On Z-Mod the four heads are driven by the tool changer backend through the Z-Mod row of the
`toolchanger_addon` provider table: mounting is `_T_IN T=<n>`, unmounting is `_T_OUT`, and
the mounted head is read from `zmod_color.active_tool_id` (0..3 mounted, -1 empty carriage,
-2 dock and carriage sensors disagree). Each head's colour and material are read from
`zmod_color.slots` and written back with `CHANGE_ZCOLOR SLOT=<n> HEX=<RRGGBB> TYPE=<type>
SILENT=1`, the colour snapped to Z-Mod's palette first. The full contract, including the
sensor-error and write-through rules, lives in
[`FILAMENT_BACKEND_TOOLCHANGER.md`](../FILAMENT_BACKEND_TOOLCHANGER.md#z-mod-on-the-creator-5-pro).

**Z-Mod 1.7.4's AFC shim must not win the machine.** The firmware publishes an
AFC-shaped surface (`zmod_afclite` registering `AFC`, `AFC_lane E0..E3`, `AFC_unit C5`) so
Fluidd and Mainsail draw their AFC panel for the C5's heads. Discovery yields that claim to
the tool changer (`PrinterDiscovery::parse_objects`, the carve-out beside the PAXX AFC-Lite
rule): the shim reports no extruders and no hubs, so an AFC backend would draw a hub
topology for four independent heads and send Happy Hare macros the firmware does not have.
The `zmod_afclite` object also corroborates both Creator 5 database entries and is an
exclude on the AD5X entry. Current Z-Mod replaces the shim with a built-in AFC emulation
(mod setting `AFC=1`: `AFC`, `AFC_IFS <unit>`, `AFC_lane lane1..4`, no `zmod_afclite`),
which the AD5X publishes too, so it names neither machine; the same discovery carve-out
keeps the tool changer, and the AD5X keeps its IFS backend.

**A print's tool map rides on the print start.** With the built-in emulation, Z-Mod no
longer prints from its lane map: its Moonraker takes the map for one print as a `tools`
parameter of `printer.print.start` (`"2,,1"`: index the G-code tool, value the 1-based
slot), and without one opens its own colour prompt. The Moonraker side, including the
`print_start_tools` flag in `server.info`, is described in
[FLASHFORGE_AD5X_SUPPORT.md § "Z-Mod 1.7.5"](FLASHFORGE_AD5X_SUPPORT.md#z-mod-175-native-3mf-and-the-print-start-tool-map).
`helix::print_start` (`include/print_start_params.h`) owns that knowledge. On the Creator 5
the tool changer sends the map only with the built-in AFC on (`has_zmod_afc()`). A Creator 5
with `AFC=0` or the afclite shim keeps the G-code rewrite remap and is sent no map, even
where its Moonraker advertises `print_start_tools`, because nobody has yet checked on
hardware that Z-Mod with AFC off reads `T<i>=<slot>` as heads
([`FILAMENT_BACKEND_TOOLCHANGER.md`](../FILAMENT_BACKEND_TOOLCHANGER.md#z-mod-on-the-creator-5-pro)).
The AFC-on path is hardware-checked: on our Creator 5 Pro with Z-Mod 1.7.5-260 and `AFC=1`, a
print started from HelixScreen reached Klipper as `_ZSDCARD_PRINT_FILE ... SILENT=1
AUTO_ASSIGN=0 T0=2 T1=2 T2=3 T3=4`, no prompt appeared and the right head heated. Each test
print was stopped after START_PRINT, so a full multi-tool print is not covered
([#2033](https://github.com/prestonbrown/helixscreen/issues/2033)). The filament
backends answer `AmsBackend::print_start_params()` and the print-start path forwards the
answer. Every print HelixScreen starts there from the file card carries every lane the card
shows, picked or seeded, so Z-Mod's prompt does not open for it; a tool set to Auto, or one
past the machine's heads, is left empty for Z-Mod's own default. The tool changer backend
sends each head as its 1-based slot and remaps Native, never rewriting the job. A reprint
and a PA tower have no card and send no map, so Z-Mod asks as it always has. `SET_MAP` and the other table writes
still go out, which is what Z-Mod builds without the `tools` parameter route by; their
Moonraker reads only `filename` and ignores the rest. A start through the HelixPrint
plugin (a file rewritten for a pre-print option) can carry the map only by starting the file
through Z-Mod's `klippy_apis.start_print(filename, tools=...)`; a plain `SDCARD_PRINT_FILE`
start drops it ([#2038](https://github.com/prestonbrown/helixscreen/issues/2038)).

**The swap routine and its step bar.** A tool change cuts the filament at a station and
wipes the nozzle on rubber instead of purging bulk filament (FlashForge's own wiki: the
cutter "eliminates purging during filament switches"; a small prime tower still catches
ooze). Z-Mod's per-material numbers live in zmod's /mod_data/filament.json: `temp` /
`temp_manual` / `temp_wait` (load-heat / manual-purge / idle), `filament_drop_length`
(50 mm purge into the trash), `filament_tube_length` (295 mm feed), with the trash bin at
`trash 275/254/10` and the rubber wiper at `wiper 266.5/13.8/1`. Grab and unload retry up
to 5 times (`[zmod_color] retry:`). The macros narrate the swap through respond_info lines
— `Grab attempt for T<n>: i of N...`, `Unload attempt for T<n>: ...`, and the per-head
`X/Y/Z-Offset: ... _T_IN` / `_T_OUT` echoes — and the tool changer backend parses exactly
those markers (`toolchanger_addon::parse_zmod_marker`) to drive the operation step bar:
a mount is [Pick up tool], an unmount is [Dock tool], a change is [Dock tool, Pick up
tool]. The marker text is field-verified (bundle `5WSPTZBL`); a firmware build that stops
echoing it degrades to no step bar, never a wrong one.

Z-Mod's C5 "endless spool mode" (on runout, switch to the next head whose colour AND type
both match) is firmware-managed and always on; the backend reports it the same way the
AD5X IFS backend reports stock zMod (Available / FirmwareManaged / ReadOnly, provider
"zmod").

**Beyond the swap itself, three more Z-Mod surfaces are consumed** (details in the
toolchanger backend doc's Z-Mod section): `T_INFO` — the firmware's read-only tool-state
query — is sent at connect and after `FIRMWARE_RESTART`, and its answer clears the stale
boot carriage reading on firmware older than the `zmod_color` export; the afclite shim's
fault flag (`error_state` + `message`) surfaces as this backend's own fault dialog, while
its activity word and lane map are logged for field visibility and acted on for nothing
(vocabulary unverified — a debug bundle captured during a real load shows both; post its
share code on [#1714](https://github.com/prestonbrown/helixscreen/issues/1714)); and
`zmod_color.slots[].hasFilament` stamps a docked head without filament as Empty.

**Load feeds through the afclite shim's `CHANGE_TOOL`.** `LOAD_FILAMENT`,
`UNLOAD_FILAMENT`, `LOAD_MATERIAL`, `TOOL_UNLOAD` and `LANE_UNLOAD` all exist on this
firmware and all move hardware (heat, feed, cut, wipe), and none of them is called. A
contributor's on-device test (prestonbrown/helixscreen#1779, Z-Mod 1.7.4) showed that
`CHANGE_TOOL LANE=E<n>` is Z-Mod's own Load for head `n`: the afclite shim heats only the
selected head and feeds it. With `zmod_afclite` present, the UI's Load for head `n` sends
exactly that command and nothing else; with the built-in emulation the lane is
`lane<n+1>`. `_T_IN_ZCOLOR` is not called directly: it is defined
in the unpublished `zmod_color` plugin, the C5 configs call it with a 1-based `SLOT`
(ghzserg/z_c5pro `translate/en/c5pro_display_off.cfg`, `_T_USE`), and the AD5X
zmod_color.py plugin (its cmd_IN_ZCOLOR handler) reads `NAPR=0` as load, so a guessed `SLOT` or `NAPR` could
feed the wrong head. The shim owns that mapping. Head `n` maps to the shim's lane `E<n>` by
name only; no published field ties a lane to a head, and a lane the shim did not publish
gets no command. Without the shim (Z-Mod older than 1.7.4) Load stays a tool mount.

Load stays enabled while a head reads loaded, since the printer cannot tell an inserted
strand from a fed one, and the UI does not preheat (the shim heats the head it feeds).
Mounting a head is the toolhead tap, which sends `_T_IN T=<n>`.

**There is no automatic unload on the Creator 5.** The user cuts the filament at the head
and pulls it out by hand; the firmware's `TOOL_UNLOAD` says so only after heating. The
Z-Mod row answers `AmsBackend::unload_is_manual()` true, so Unload is disabled with that
reason, and any surface that still reaches it shows a notice and sends and heats nothing.
The sidebar's **Park** remains a `_T_OUT` tool park.

One upstream dependency: [ghzserg/z_c5pro#1](https://github.com/ghzserg/z_c5pro/pull/1)
adds `slots`, `palette` and a live `active_tool_id` to `zmod_color.get_status()`. Without
it a Z-Mod C5 boots showing a dock sensor error until the first `_T_IN` / `_T_OUT` /
`GET_ZCOLOR`, and colour or material edits stay local to HelixScreen instead of reaching
filament.json on the printer. **zmod ≥ 1.7.4 ships the export** (field-confirmed in bundle
`5WSPTZBL`); older Z-Mod builds keep the degraded behaviour. Hardware verification of the
step-bar markers on a live swap remains open (prestonbrown/helixscreen#1714).

### Calibration and chamber air macros

HelixScreen drives three more Z-Mod macro families: the two calibrations from
`translate/en/c5pro_display_off.cfg` and chamber air from `translate/en/c5pro_generic.cfg`. Each is a row in
a capability provider table; the tool offset and stepper resonance rows detect the macro by
capability rather than by naming the machine.

| Macro | What it does on the printer | HelixScreen entry | Provider row |
|-------|-----------------------------|-------------------|--------------|
| `CALIBRATE_EXTRUDERS` | Opens an action:prompt ("Please remove the build plate first!"); OK runs `_T_CALIBRATE_EXTRUDERS` with the same `T0`..`T3=0\|1` flags, measuring the heads flagged 1 (all by default) | Tool Offsets (Advanced row, Controls tile) asks which heads, then sends it with their flags, without opening the panel | the procedure table in `src/printer/tool_offset_calibration.cpp`; see [`FILAMENT_BACKEND_TOOLCHANGER.md`](../FILAMENT_BACKEND_TOOLCHANGER.md#which-procedure-the-entry-runs) |
| `CALIBRATE_VFA T=<n>` | Mounts head n, zeroes the gcode offset, moves to X130 Y130, runs `STEPPER_RESONANCE_FACTORY_CALIBRATE`, parks the head, then `SAVE_CONFIG` | Advanced ▸ Vertical Artifact Compensation, with a tool picker | the procedure table in `src/printer/stepper_resonance_calibration.cpp` |
| `AIR_CIRCULATION_INTERNAL` / `_EXTERNAL` / `_STOP` | Recirculate (heat 0.9, loop 0.3), exhaust (chamber 0.5, cool 0.7), all four chamber fans off | **Chamber air** row on the fan overlay | `kProviders` in `src/printer/chamber_air_modes.cpp`; see [`CHAMBER_HEATER.md`](../CHAMBER_HEATER.md#chamber-air-modes) |

An older Z-Mod whose `CALIBRATE_EXTRUDERS` does not forward `{rawparams}` to `_T_CALIBRATE_EXTRUDERS` measures every head whatever the picker chose; the run's `[CALIB] T<n>` lines show which heads it measured, and no head reads `Skipped`.

**Stepper resonance calibration** (`include/stepper_resonance_calibration.h`,
`helix::stepper_resonance_cal`) does not depend on Z-Mod. `Procedure resolve(hw)` returns
`{name, per_tool, needs_home, restarts_klipper, build}` from a table in
`src/printer/stepper_resonance_calibration.cpp`, most specific row first:

1. The firmware wrapper, detected by `has_macro("CALIBRATE_VFA")` alone (Z-Mod's): per
   tool, `CALIBRATE_VFA T=<n>`, which ends in its own `SAVE_CONFIG`.
2. The stock `stepper_resonance_tester` klippy extra, detected by its printer object:
   whole machine, `STEPPER_RESONANCE_FACTORY_CALIBRATE` when the stock wrapper macro is
   defined, otherwise `STEPPER_RESONANCE_SEARCH_CALIBRATE STEPPER=stepper_x` and
   `STEPPER=stepper_y`, then `SAVE_CONFIG` (the stock macro's own `SAVE_CONFIG` is commented
   out, so the result is lost on restart unless the caller saves it).

Both rows need a homed toolhead. `calibrate_gcode(hw, tool)` builds the script (empty with
no row, or for a negative tool on a per-tool row) and never includes the homing. The
subject is `printer_has_stepper_resonance_cal`. The entry
(`src/ui/calibration/ui_stepper_resonance_cal_modal.cpp`) offers a tool dropdown for a per-tool row on a
printer with more than one tool, else a plain confirmation, and sends through
`start_calibration_gcode()` (`src/printer/macro_executor.cpp#start_calibration_gcode`):
refused while `machine_motion_blocked` is set, `ensure_homed_then()` when `needs_home`, then
`execute_machine_gcode()`, which absorbs the rpc that `SAVE_CONFIG` drops as an expected
restart. A third firmware is one row in that table. Tests: `[stepper_resonance_cal]` in
`tests/unit/test_stepper_resonance_calibration.cpp`; mock: `HELIX_MOCK_STEPPER_RESONANCE`.

Every row requires its macro to be defined, so a Creator 5 on an older Z-Mod without one
shows no entry. The chamber air row also requires the Z-Mod changer row
(`toolchanger_addon::zmod_c5_present(hw)`).

### Automatic pressure advance

Stock and Z-Mod firmware have no pressure-advance command: the stock screen ran the sweep
(the procedure is in
[`FLASHFORGE_CREATOR5_FIRMWARE.md`](../printer-research/FLASHFORGE_CREATOR5_FIRMWARE.md#automatic-pressure-advance)),
so with HelixScreen in its place, HelixScreen runs it. The Klipper4FlashForge firmware ships
the same sweep as one command, `FF_PA_CALIBRATE` from its `[ff_pa]` extra, and HelixScreen
uses that instead wherever it exists.

`helix::pacal` (`include/pa_calibration.h`) has one table row per firmware, each naming
what kind of run it needs, and every kind runs behind `pacal::Run`
(`include/pa_calibration_run.h`), so the PA panel never learns which it holds:

| Row | Detected by | Kind | K afterwards |
|-----|-------------|------|--------------|
| Klipper4FlashForge `ff_pa` | object `ff_pa` | one firmware command | reported only |
| FlashForge eBoard sweep | config section `[pa_adjust]` and both `output_pin enable_pin_tmc_x/_y` | driven by HelixScreen | live until Klipper restarts |

The sweep is `flashforge::pa_sweep::Sweep` (`include/flashforge_pa_sweep.h`), a pure state
machine over the stock constants, and a driver (`src/calibration/flashforge_pa_sweep_run.cpp`)
that sends each step as one `gcode/script` call and reads `Result is value=` off the console.
Where it differs from the stock app:

- It refuses to start unless the selected tool is the mounted one (`toolhead.extruder`):
  every `G1 E` drives the mounted extruder.
- It homes first when needed and reads Z again afterwards. It raises Z to 8 mm before any
  travel and, if the head started higher, comes down to 8 mm only once it is over the chute.
- It saves and restores the gcode state, motion limits and the extruder's own K.
- The restore reads `homed_axes` first. If the machine is still homed it sets
  `SET_KINEMATIC_POSITION` X/Y (from the raw `toolhead.position` read right after the park; Z
  never moves) while the drivers are still off, and only then releases them. If something
  unhomed it mid-run, it releases them and sends `M84` instead. If the restore itself fails, a
  release plus `M84` follows.
- A line whose `PA_GET` reply has not arrived 5 s after its script returned ends the run.
- A run where every line got the same verdict is refused: a sensor answering 9 to
  everything would otherwise report 0.0100 as a measurement.
- On success it applies K with `SET_PRESSURE_ADVANCE EXTRUDER=<extruder>` for the session.
  A stop at any point, including during the restore, applies nothing.

A stop ends the run after the line in flight and sends the restore. While a run is live it
holds a `CleanupHold`, so SIGTERM takes the graceful path and the panel's
`before_disconnect()` sends the restore at once. A crash or a lost link skips all of that, so
the `pa_run_recovery` connect step (`src/application/discovery_steps_core.cpp`) calls
`pacal::check_interrupted_run()`. On this printer that reads the two pins, `toolhead.position`
and `idle_timeout.state`, and when either pin is set, looks again 12 s later. A live sweep (this
app's, or another screen's) moves the planned position every few seconds and keeps Klipper busy,
so only a latch that stayed set while nothing moved and Klipper sat idle is treated as stale.
Then it releases both pins, sends `M84`, puts `max_accel`, `square_corner_velocity` and each
extruder's pressure advance back to the config's values, and restores the saved gcode state.
Tests: `[pa_sweep]`, `[pa_calibration]`, `[pa_cal]`. Mock: the
`creator5_zmod` persona carries `[pa_adjust]` and the pins, with `PA_GET` verdicts from
`HELIX_MOCK_PA_VERDICTS` (a negative entry is a reply that never comes).

Not yet run on hardware. Before trusting it, with filament loaded and the chute clear:

1. From the console, without HelixScreen: `PA_ACTION ACTION=11 PC=666`, a few moves,
   `PA_ACTION ACTION=0 PC=666`, `M400`, `PA_GET`. A value that arrives, even 0, proves the path.
2. One sweep from the PA panel, compared against a hand-tuned PA tower on the same filament.
3. SIGKILL HelixScreen mid-line; on restart the pins read 0, the axes are unhomed and the
   notice shows.
4. Afterwards `pressure_advance` (apart from the applied K), both pins, `max_accel` and
   `square_corner_velocity` are back where they started.
5. The 8 mm line height clears the chute on every tool, and where Z ends after a G28.

### The `creator5_zmod` mock persona

`HELIX_MOCK_PRINTER=creator5_zmod ./build/bin/helix-screen --test` runs the real
`AmsBackendToolChanger` against mock Z-Mod hardware: the persona publishes `zmod`,
`zmod_color`, `save_variables`, the 1-based `gcode_button extruder_pos1..4` /
`extruder_grab1..4`, Z-Mod 1.7.4's afclite shim objects (`zmod_afclite`, `AFC`,
`AFC_lane E0..E3`, `AFC_unit C5`; the built-in emulation's `AFC`, `AFC_IFS IFS`,
`AFC_lane lane1..4` under `HELIX_MOCK_ZMOD_AFC=1`) and the `fd_ex`/`fm_ex` sensor pairs, answers
`_T_IN` / `_T_OUT` / `CHANGE_ZCOLOR` — narrating the swap markers the step bar parses —
answers the calibration and chamber air macros above, and implies `--real-ams` so the mock
AMS gate does not stand a mock backend in front of it. The `creator5` persona models the Reforge side only, and only its objects: it stands the
generic mock tool-changer backend in front of the UI, so the Reforge mount commands are
covered by unit tests, not by the persona. Details in
[`MOCK_ENVIRONMENT_VARIABLES.md`](../MOCK_ENVIRONMENT_VARIABLES.md).

## On-device bring-up

Each item below says whether it is done or still open.

1. **Sanity on the printer** (done): `bin/helix-screen --version` runs. (`readelf -h` on
   the binary must list `nan2008` in Flags; without it the kernel answers ENOEXEC.)
   `install.sh` names the board from its `MACHINE=` line (see "Platform key and
   self-update" above) and installs the unified mips payload.
2. **Stock UI coexistence** (done): on the stock firmware, unlike the K1's
   `display-server`, `firmwareExe` is not just a UI: stopping it also kills the 8898 REST
   API, the cloud link and the stock print orchestration (tool grab/release for
   UI-started prints), and two processes drawing to `/dev/fb0` will fight. The other
   firmwares sidestep it: Z-Mod (`ghzserg/z_c5pro`) starts HelixScreen in place of the
   stock UI (`DISPLAY_OFF HELIX=1`), and Reforge (`Klipper4FlashForge/firmware`) removes
   `firmwareExe` entirely.
3. **Touch** (done): `/dev/input/event2`; if auto-detect picks another device, pin it
   with `HELIX_TOUCH_DEVICE`. The capacitive Goodix controller declares an 800x480 ABS
   range on the 480x800 portrait framebuffer: transposed, not mismatched. HelixScreen
   scales such a range by the display size and leaves rotation to LVGL
   (`has_transposed_abs_range()`, prestonbrown/helixscreen#1450; versions without that
   handling force a bad calibration, so they need the axes swapped by hand,
   prestonbrown/helixscreen#1714). With `display.rotate = 90` the touch input is
   auto-rotated to match the display, so `HELIX_TOUCH_SWAP_AXES` must NOT be set: it
   would swap already-correct axes.
4. **Moonraker** (done): HelixScreen talks to Moonraker (not `/tmp/uds`). The Moonraker
   instance that Mainsail uses is the one to point at (port 7125 unless `moonraker.conf`
   says otherwise).
5. **Detection + preset** (done): `printer_database.json` entries
   `flashforge_creator_5_pro` (fingerprint: `ff_toolchange` / `gcode_button
   extruder_grab1`, 4 extruders, requires `heater_generic chamber_heater`) and
   `flashforge_creator_5` for the heater-free model (same fingerprints, excluding on the
   chamber heater). Presets: `creator5_pro.json` (4 hotends, chamber heater,
   part/chamber fans, LED, `fd_ex*` switches as per-head runout sensors, rotate 90) and
   `creator5.json` (the same minus the chamber heater and chamber fans). OpenCreator
   (`creator5_toolchanger`, also a 99 establisher) gets the `_opencreator` variant of
   each, which names no filament sensors: AFC owns its `extruder<N>_tool_start`
   switches and handles runout itself. Without the
   entries the detector resolves the AD5X, which matches on hostname, MIPS and 4 tools;
   the entries are what tell them apart, with the AD5X side excluding on
   `gcode_button extruder_grab1`. Each entry carries its own image:
   `flashforge-creator-5-pro.png` / `flashforge-creator-5.png`.
6. **Toolchanger model** (done): 4 extruders (`extruder`, `extruder1..3`), 4 filament
   switch + 4 motion sensors (`fd_ex0..3`, `fm_ex0..3`), `heater_generic
   chamber_heater`, `fan_generic fanM106` (part), `heater_fan heat_fan*`, `fan_generic
   chamber_*_fan`, `led chamber_led`. The chamber heater and the `chamber_*_fan`s are
   the Pro's hardware; the heater-free Creator 5 reports neither, and its preset drops
   both.
7. **Memory** (done): 512 MB, shared with Klipper, Moonraker and `firmwareExe`.
   Telemetry `host.ram_total_mb` reads 472-473 on every Creator 5 Pro install;
   no heater-free Creator 5 has reported yet.
8. **Init** (done on Z-Mod): no systemd; the stock stack is started from BusyBox init
   scripts. Z-Mod ships its own `S80helixscreen` init script and starts HelixScreen in
   place of the stock UI with `DISPLAY_OFF HELIX=1` (#1714).
9. **Per-head runout** (hw-verify): the presets give `fd_ex0..3` the runout role and
   `"lane": N`, because the names encode no head. Z-Mod holds every `fd_ex`/`fm_ex` sensor
   disabled in standby and enables only the active head's pair while printing
   (`_ENABLE_SENSOR` keys on `zmod_color.active_tool_id`), so a runout alert only ever
   comes from the printing head: a sensor the firmware holds disabled raises none (#1714).
   The pre-print check reads the heads the file uses, and their sensors, even while
   stood down: `AmsBackendToolChanger` answers `slot_status_tracks_filament()` false,
   so `FilamentSensorManager#scan_required_lanes` takes each required head's `fd_ex`
   reading as that head's filament state. Not yet confirmed on a real C5: whether a
   stood-down switch keeps reporting live.

## Reforge firmware quirks

Reforge (`Klipper4FlashForge/firmware`) runs Klipper and Moonraker under s6, with its data
directory at `/usr/data/anvil-data` and its mod tree at `/usr/data/anvil`. Two of its layout
choices change what HelixScreen can read. Both were reported and measured on a real Creator 5
Pro by the reporter of the linked issues.

**Config includes cannot be downloaded.** The config directory holds the mod's own files
(`printer.base.cfg`, `ff-print-macros.cfg`, the other `ff-*.cfg`, `timelapse.cfg`,
`printer.chamber.cfg`) as symlinks into `/usr/data/anvil/config`. Moonraker reserves its own
source path (Moonraker's file manager calls `add_reserved_path("moonraker", srcdir, False)`), and on
Reforge that path is the whole `/usr/data/anvil` tree, so `GET
/server/files/config/printer.base.cfg` answers 403 for every client, Mainsail included
([#2061](https://github.com/prestonbrown/helixscreen/issues/2061)). Klipper's
`configfile.config` still carries every macro body (`START_PRINT` lives in
`ff-print-macros.cfg`). The print start analysis therefore reads `gcode_macro` sections from
that object first (`src/print/print_start_analyzer.cpp#configfile_macro_definitions`) and
downloads the include chain only when the object has no print start macro. A file that answers
403 or 404 is skipped with one warning, and only a lost connection is retried
(`src/print/print_start_analyzer.cpp#is_unreadable_file`).

**The image has no system zoneinfo.** `/usr/share/zoneinfo` does not exist, and
`/etc/localtime` points into `/usr/data/anvil-data/misc/zoneinfo`. HelixScreen's device
builds link musl statically, and musl does not read `TZDIR`, so pointing `TZDIR` at the
bundled zone files and setting `TZ=Europe/Berlin` falls back to UTC. When the system has no
zoneinfo, HelixScreen sets `TZ` to the absolute path of the bundled zone file, which musl opens
directly (`src/core/timezone_env.cpp#apply`). The reporter confirmed the fix on Reforge with
v1.1.0-beta.17, including a switch to `Asia/Tokyo` that moved the log clock by nine hours
([#2003](https://github.com/prestonbrown/helixscreen/issues/2003)). The setting is read from
`display.timezone` in `settings.json`; a top-level `timezone` key is ignored.

**Tool offsets are measured, not set.** Reforge has no `SET_TOOL_PARAMETER` or
`SAVE_TOOL_PARAMETER`: its `tool T<n>` offsets are derived from each head's measured nozzle
position, and its `CALIBRATE_TOOL_OFFSETS` stages the measurement for `SAVE_CONFIG`. The
Reforge row of `src/printer/tool_offsets.cpp#providers` writes nothing per tool by value. The
Tool Offsets panel's Save stages a live `TOOL_Z_ADJUST` tune with
`TOOL_Z_ADJUST TOOL=<n> ADJUST=0 SAVE=1` and then sends `SAVE_CONFIG`
([FILAMENT_BACKEND_TOOLCHANGER.md](../FILAMENT_BACKEND_TOOLCHANGER.md#reforge)). Not yet run on a Reforge printer
([#2030](https://github.com/prestonbrown/helixscreen/issues/2030)).
