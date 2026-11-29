# FlashForge Adventurer 5M / 5M Pro Support

HelixScreen runs on the AD5M's built-in 4.3" 800x480 screen, replacing GuppyScreen on Forge-X,
KlipperScreen on Klipper Mod, or the stock UI under ZMOD. User install steps live in
[`../../user/guide/install-ad5m.md`](../../user/guide/install-ad5m.md); this page covers the
build targets, deploy loop and the platform quirks the code works around.

## Hardware

| Spec | Value |
|------|-------|
| CPU | Allwinner, Cortex-A7 (armv7-a hard-float, NEON VFPv4) |
| RAM | 110 MB, over a disk-backed swap file |
| C library | glibc 2.25 |
| Display | 800x480 32bpp framebuffer (`fbdev`), evdev touch |
| Backlight | Allwinner DISP2 ioctls on `/dev/disp`, no `/sys/class/backlight` |
| Init | BusyBox SysV init |

## Firmware variants

The installer detects the firmware mod (`detect_mod_flavor` in
`scripts/lib/installer/platform.sh`) and picks the install directory, init script and platform
hook from it. `scripts/device-profile.sh` runs that same detection on a live device, so the
deploy targets and the installer can never disagree.

| Firmware | Replaces | Install dir | Init script | Platform hook |
|----------|----------|-------------|-------------|---------------|
| Forge-X | GuppyScreen | `/opt/helixscreen` | `/etc/init.d/S90helixscreen` | `hooks-ad5m-forgex.sh` |
| Klipper Mod | KlipperScreen | `/opt/helixscreen` (v00.06+), `/root/printer_software/helixscreen` (older) | `/etc/init.d/S80helixscreen` | `hooks-ad5m-kmod.sh` |
| ZMOD | its own screen | `/srv/helixscreen` | `/etc/init.d/S80helixscreen` | `hooks-ad5m-zmod.sh` |

Writable state (config, cache) lives under `/data/.helixscreen/`. The dot keeps it out of the
print-file list, because the vendor firmware exposes all of `/data` as Moonraker's gcodes root.

Hooks live in `assets/config/platform/`. Presets for each variant are in
`assets/config/presets/ad5m*.json`. The user guide recommends upstream Forge-X, with ZMOD (HelixScreen
switched on by `DISPLAY_OFF HELIX=1`) as the alternative. The `prestonbrown/ff5m` fork with
HelixScreen preinstalled is unmaintained; installs from it are Forge-X installs.

Z-Mod 1.7.5 prints .3mf files natively and takes a per-print plate and tool map on
`printer.print.start`. Its Moonraker fork is shared with the AD5X and Creator 5, so the details
are on the AD5X page
([FLASHFORGE_AD5X_SUPPORT.md § "Z-Mod 1.7.5"](FLASHFORGE_AD5X_SUPPORT.md#z-mod-175-native-3mf-and-the-print-start-tool-map)).

### Z-offset

Where the AD5M's Z offset is saved depends on the mod, and
[`../Z_OFFSET_PERSISTENCE.md`](../Z_OFFSET_PERSISTENCE.md) has the mechanism:

| Mod | Detected by | Where a save goes |
|-----|-------------|-------------------|
| ZMOD | the `SAVE_ZMOD_DATA` macro | ZMOD's store in klipper `save_variables`; the app latches `FIRMWARE_MANAGED` and shows no Save button |
| Forge-X | the `mod_params` object in `objects/list` (its plugin registers `SET_MOD` as a plain command, never a `gcode_macro`) | Forge-X's own `mod_data/variables.cfg`, which its `SET_GCODE_OFFSET` wrapper writes on every `Z=`; `FIRMWARE_MANAGED`, no Save button |
| Klipper Mod or bare Klipper | neither | the probe's `z_offset`, through `PROBE_CALIBRATE` and `Z_OFFSET_APPLY_PROBE` plus `SAVE_CONFIG` |

The last row comes from the printer database: both AD5M entries set
`"z_offset_calibration_strategy": "probe_calibrate"`. The AD5M homes Z on a Z-max switch, so
its config has a numeric `position_endstop` and the generic rule would pick the endstop, but
its bed mesh has no zero reference and the nozzle probe sets Z0: an endstop save would be
cancelled by the next `BED_MESH_CALIBRATE`. Forge-X also wraps `SET_GCODE_OFFSET`, which is
why its persistence row sits above the Helper-Script row that keys on that wrapper.

### Z-Mod on the 5M Pro: the stock preset's fans

A Z-Mod AD5M Pro is saved as "FlashForge Adventurer 5M Pro", and the installer applies the
`ad5m_pro_zmod` preset. The stock `ad5m_pro` preset names fans that Z-Mod does not have
(`fan_generic external_fan` as exhaust, `fan_generic internal_fan` as aux), while
`ad5m_pro_zmod` uses Z-Mod's own names (`heater_fan heat_fan`, `fan_generic fanM106`,
`fan_generic chamber_fan`). The post-wizard preset migration that runs at every boot
(`src/system/config.cpp#apply_preset_file`) seeds a fan role only when its key is absent, so a
role the user declined in the Fans wizard, which is stored as an empty value, stays declined
([#2040](https://github.com/prestonbrown/helixscreen/issues/2040)).

The boot migration reads the preset the printer was installed with when that preset belongs
to the saved type's variant family, and the base preset otherwise, so a Z-Mod 5M Pro migrates
against `ad5m_pro_zmod` and gains no stock-only object names in `hardware/expected`. The same
rule covers every printer whose firmware variant has its own preset (`_zmod`, `_opencreator`,
`_forgex`) ([#2064](https://github.com/prestonbrown/helixscreen/issues/2064)).

## Build targets

| Target | Toolchain | Linking | Use |
|--------|-----------|---------|-----|
| `armv7` (spelled `ad5m` too) | ARM GCC 10.3 in Docker (`make armv7-docker`) | fully static | The release package `helixscreen-ad5m.zip`, sideload onto Forge-X / Klipper Mod / ZMOD. The same binary ships to the Centauri Carbon 1 |
| `ad5m-br` | caller-provided (buildroot) | dynamic | Packaged by an outer build system such as Klipper Mod's buildroot |

Both build an armv7-a binary with `-Os -flto`. `armv7` defines `-DHELIX_PLATFORM_ARMV7` and reports
the `armv7` platform key, and the board is told apart at runtime (`helix::board::resolve`: an AD5M
firmware's tree names the AD5M, OpenCentauri COSMOS's `/usr/bin/update-cosmos` the Centauri Carbon,
neither a generic host with a warning in the log). `ad5m-br` defines `-DHELIX_PLATFORM_AD5M` and
keeps the compile-time `ad5m` key and board, since Klipper Mod's chroot need not show the markers. `armv7` links all four font tiers and
the label printer, since it also serves the Centauri Carbon's 480x272 panel; the AD5M's own
`medium` and `large` tiers already link the same font objects, so that costs the AD5M nothing, and
the label printer adds 152 KiB. `ad5m-br` keeps `medium` and `large` and compiles the label printer
out (`HELIX_HAS_LABEL_PRINTER := 0`). Both compile out the vendor filament backends CFS, IFS, ACE,
QIDI and Snapmaker (`HELIX_HAS_CFS := 0` and friends). AFC, Happy Hare, OpenAMS and the tool changer
have no gate and are always built. The `armv7` target links statically because the toolchain sysroot
carries glibc 2.33 symbols (`stat`, `fcntl`, `pow`) that the printer's glibc 2.25 lacks. The
toolchain survey behind that choice is in
[`../printer-research/FLASHFORGE_AD5M_TOOLCHAIN_NOTES.md`](../printer-research/FLASHFORGE_AD5M_TOOLCHAIN_NOTES.md).

```bash
make armv7-docker                         # build/armv7/bin/helix-screen + helix-splash
make deploy-ad5m AD5M_HOST=<ip>           # default host: ad5m.local
make deploy-ad5m-fg AD5M_HOST=<ip>        # run in the foreground with debug logging
make deploy-ad5m-bin AD5M_HOST=<ip>       # binaries only, fast iteration
make package-ad5m                         # release tarball
```

The printer's BusyBox has no sftp-server or rsync, so `deploy-ad5m` streams files with
`cat | ssh` and `tar | ssh`. It also refreshes whichever `S80`/`S90` init script is present and
installs the platform hook the device profile selects.

### `ad5m-br`: building inside Klipper Mod

[xblax/flashforge_ad5m_klipper_mod](https://github.com/xblax/flashforge_ad5m_klipper_mod) can
build HelixScreen as a native variant beside GuppyScreen and KlipperScreen. The caller provides:

- `CROSS_COMPILE` and `CC`/`CXX`/`AR`/`RANLIB`/`STRIP` for an armv7-a hard-float glibc toolchain
  (buildroot: `arm-buildroot-linux-gnueabihf-`).
- A sysroot with `libssl`, `libcrypto`, `libstdc++`, `libpthread`, `libm`, `libdl`, `libz`, and
  `libevdev` (`BR2_PACKAGE_LIBEVDEV=y`).

`libhv`, `spdlog`, `libnl` and `libwpa_client` are always built in-tree from their pinned,
patched submodules.

```make
# buildroot package (helixscreen.mk)
define HELIXSCREEN_BUILD_CMDS
    $(MAKE) $(TARGET_CONFIGURE_OPTS) PLATFORM_TARGET=ad5m-br -C $(@D)
endef

define HELIXSCREEN_INSTALL_TARGET_CMDS
    $(MAKE) $(TARGET_CONFIGURE_OPTS) PLATFORM_TARGET=ad5m-br \
        install DESTDIR=$(TARGET_DIR) -C $(@D)
endef
```

`make install DESTDIR=...` (the `install` target in `Makefile`) writes `opt/helixscreen/` with
`bin/` (`helix-screen`, plus `helix-splash` and `helix-watchdog` when built), `ui_xml/`,
`assets/` (fonts, images, sounds, config including every preset and platform hook) and, after a
Docker build, `certs/ca-certificates.crt`. Writable state is not installed.
`src/core/data_root_resolver.cpp`
strips `/bin` from the binary's path to find `/opt/helixscreen/`, so no environment variables
are needed.

To check the install layout locally, build inside the `helixscreen/toolchain-armv7` image
(`make docker-toolchain-armv7`) with `PLATFORM_TARGET=ad5m-br`, the `arm-none-linux-gnueabihf-`
tools passed as `CC`/`CXX`/etc., and `SKIP_OPTIONAL_DEPS=1`, then run
`make install PLATFORM_TARGET=ad5m-br DESTDIR=build/ad5m-br-staging`. From a worktree, also
bind-mount the main repo at its own absolute path so the `lib/` symlinks resolve.

## What the installer changes on Forge-X

The install-time calls are made from `configure_platform` in `scripts/lib/installer/main.sh`, and
the functions they call live in `scripts/lib/installer/forgex.sh`. `uninstall_forgex` in
`forgex.sh` reverses the changes:

- `disable_stock_firmware_ui` comments out `ffstartup-arm` in the printer's /opt/auto_run.sh. It runs
  before the Forge-X case and no-ops where those files are absent.
- `configure_forgex_display` switches Forge-X's display mode in `variables.cfg`, records the previous
  mode for uninstall, and de-execs the `S80guppyscreen`, `S35tslib` and `guppyscreen` launchers. A
  failure here aborts the install.
- `dismiss_forgex_feather_promo` sets `show_feather_promo = 0` in `variables.cfg`, so the Feather
  display offer is never composed. Uninstall does not restore it.
- `patch_forgex_screen_sh` patches the `backlight` case of Forge-X's /opt/config/mod/.shell/screen.sh
  (see below).
- `patch_forgex_screen_drawing` guards each draw command in screen.sh so nothing else writes the
  framebuffer while HelixScreen runs.
- `install_forgex_logged_wrapper` wraps `.bin/exec/logged` so `--send-to-screen` (direct writes to
  /dev/fb0) is stripped while HelixScreen is active.

`uninstall_forgex` undoes the screen.sh patches with `unpatch_forgex_screen_sh` and
`unpatch_forgex_screen_drawing`, removes the wrapper with `uninstall_forgex_logged_wrapper`, restores
the recorded display mode, and re-enables the vendor launchers.

## Moonraker and the HelixPrint plugin on Forge-X

Forge-X runs Moonraker (v0.9.3, Python 3.11) and HelixScreen inside its chroot at
`/data/.mod/.forge-x`; Klipper (Python 3.7) runs outside it. From outside, the running
Moonraker's argv names paths inside the chroot (`<chroot>/root/moonraker-env/moonraker/moonraker.py`
is its script), so every lookup goes through `/proc/<pid>/root`: `running_moonraker_package_dir` in
`scripts/lib/installer/moonraker.sh` and `running_moonraker_root` in
`moonraker-plugin/helix_print_conf.sh` (sourced by the plugin's `install.sh`). The chroot binds `/opt/config` at the same path, so the
plugin under `/opt/config/mod_data/helixscreen/moonraker-plugin` is linked by that path.

- `moonraker.conf` is a symlink to the mod's git-tracked `/opt/config/mod/moonraker.conf`, which
  includes `mod_data/user.moonraker.conf`. The `[helix_print]` section goes in the user file.
- No init script outside the chroot manages Moonraker, so both installers fall back to
  `POST /server/restart`, which re-launches Moonraker in place.
- The gcodes root is all of `/data`, and `file_system_observer: none` is set: Moonraker sees
  only files that arrive through its API.
- Klipper's `virtual_sdcard` here skips dot-directories and any name not ending in
  `.gcode`/`.g`/`.gco` when it resolves `SDCARD_PRINT_FILE`, so a print must be started from a
  visible `.gcode` path. The plugin installer detects that filter in the running Klipper's
  source and sets `symlink_dir: helix_print`, so `print_modified` links where Klipper can open
  them (`moonraker-plugin/README.md`, "Visible symlink directory").
- OrcaSlicer's `use_3mf` printer option uploads `<name>.gcode.3mf`, which this Moonraker stores
  but cannot print. The plugin converts each upload to `.gcode` (`moonraker-plugin/README.md`,
  ".3mf Conversion").

## Backlight

`BacklightBackendAllwinner` (`src/platform/display/backlight_backend.cpp`) drives `/dev/disp` with the DISP2
ioctls `SET_BRIGHTNESS` (0x102), `GET_BRIGHTNESS` (0x103), `BACKLIGHT_ENABLE` (0x104) and
`BACKLIGHT_DISABLE` (0x105), range 0-255. Two quirks shape it:

- **Inverted PWM.** The DISP2 driver can land in a state where higher values are dimmer. The
  backend's constructor cycles DISABLE, then ENABLE plus full brightness, which clears it. The
  reset is skipped on the Sonic Pad (R818), where it destabilises the display, and when
  `/display/backlight_enable_ioctl` is false (the Centauri Carbon's opt-out).
  By hand: `chroot /data/.mod/.forge-x /root/printer_data/py/backlight.py 0`, then `90`.
- **Forge-X dims the screen behind our back.** Its `S99root` needs a `backlight 100` to bring
  the panel up, and Klipper's `reset_screen` delayed_gcode later dims to 10%. The patched
  screen script exits early for any value other than 100 while `/tmp/helixscreen_active` exists
  (the Forge-X and ZMOD platform hooks create it on start and remove it on stop). As a second
  line, `DisplayManager` re-applies the user's brightness 20 s after startup on the Allwinner
  backend, after the delayed_gcode has fired.

Boot order, then: the Forge-X splash, the platform hook creates the flag, `S99root`'s
`backlight 100` passes, HelixScreen starts and resets the driver, Klipper becomes ready and its
dim is blocked, and the 20 s timer restores the configured brightness.

## Files

| Path | Role |
|------|------|
| `mk/cross.mk` | `ad5m` / `ad5m-br` target blocks, `deploy-ad5m*`, `package-ad5m` |
| `config/helixscreen.init` | SysV init script (installed as `S80` or `S90`) |
| `scripts/lib/installer/main.sh` | `configure_platform`: the install-time order of the Forge-X steps |
| `scripts/lib/installer/forgex.sh` | Forge-X display, launcher and screen-script changes, and `uninstall_forgex` |
| `assets/config/platform/hooks-ad5m-*.sh` | Per-firmware platform hooks |
| `src/platform/display/backlight_backend.cpp` | `BacklightBackendAllwinner` |
| `src/application/display_manager.cpp` | Startup brightness and the 20 s override |

## Related

- [`FLASHFORGE_AD5X_SUPPORT.md`](FLASHFORGE_AD5X_SUPPORT.md): the AD5X is a different SoC
  (MIPS) on ZMOD only; its "Differences from AD5M" section compares the two.
- [Forge-X](https://github.com/DrA1ex/ff5m), [ZMOD](https://github.com/ghzserg/zmod),
  [Klipper Mod](https://github.com/xblax/flashforge_ad5m_klipper_mod)
