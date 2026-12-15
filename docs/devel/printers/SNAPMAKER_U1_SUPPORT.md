<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Snapmaker U1 Support

HelixScreen supports the Snapmaker U1 toolchanger as an alternative touchscreen UI. The U1 runs Klipper with Moonraker on a Rockchip ARM64 SoC, and HelixScreen can replace the stock display interface when deployed via SSH.

## Hardware

| Spec | Value |
|------|-------|
| SoC | Rockchip RK3562 — quad Cortex-A53 @ 2GHz (aarch64) |
| GPU | Mali-G52 2EE (OpenGL ES 3.2) |
| RAM | 961MB |
| Display | 3.5" 480x320 32bpp capacitive touch, DRM/KMS (`/dev/dri/card0`, rockchipdrmfb) |
| Touch Controller | TLSC6x capacitive (`tlsc6x_touch` on `/dev/input/event0`) |
| Storage | 28GB eMMC (`/userdata` ext4 persistent, SquashFS rootfs read-only overlay) |
| Recovery | A/B firmware slots + Rockchip MaskRom (unbrickable) |
| Firmware | Klipper + Moonraker |
| OS | Debian Trixie (ARM64) |
| Drivers | TMC2240 steppers |
| Filament | 4-channel RFID reader (FM175xx), OpenSpool NTAG215/216 |
| Camera | MIPI CSI + USB (Rockchip MPP/VPU) |
| Toolheads | 4 independent heads (SnapSwap system) |
| Max Speed | 500mm/s |

### SnapSwap Toolchanger

The U1 is a 4-toolhead color printer. Each head has its own nozzle, extruder, heater, and filament sensor. Tool changes take approximately 5 seconds with no purging required.

The U1 does **not** use the standard [viesturz/klipper-toolchanger](https://github.com/viesturz/klipper-toolchanger) module. Instead, it uses native multi-extruder with custom Klipper extensions. Extruders are named `extruder`, `extruder1`, `extruder2`, `extruder3` with custom state fields (`park_pin`, `active_pin`, `activating_move`, `state`) and the fitted nozzle (`nozzle_diameter`, `nozzle_volume_type`, which the firmware stores outside `printer.cfg` and changes through the `printer.control.nozzle_properties` webhook). HelixScreen has a dedicated `AmsBackendSnapmaker` that tracks tool state, RFID filament data, and supports tool switching via `T0`–`T3` gcodes, and lets each head's nozzle be set from its Toolhead settings section ([FILAMENT_BACKEND_SNAPMAKER_U1.md](../FILAMENT_BACKEND_SNAPMAKER_U1.md#changing-a-heads-nozzle)).

## Firmware Requirements

HelixScreen needs exactly one thing from the firmware: **SSH access** (to deploy and to install its boot hook). Both stock and community firmware can provide it — HelixScreen does **not** require PAXX.

- **Stock Snapmaker firmware (1.2+)** ships the `dropbear` SSH server. It is disabled by default and gated behind the printer's root/developer-access mode: `/etc/init.d/S50dropbear` exits early unless `custom_misc vertype` reports `dbg`. Snapmaker added a user-facing **Root access** option in firmware **V1.2.0**; enabling it (or flashing debug mode via `custom_misc gen-debug`, which persists across upgrades) starts dropbear with the standard `root` / `lava` accounts, password `snapmaker`. That is the exact SSH path HelixScreen uses — **stock firmware is supported.** On stock firmware the `S50dropbear` vertype gate means the init script alone never starts SSH on a release build: when **Root access** is on, the stock GUI starts dropbear with `S50dropbear start --force` on every boot. With the stock GUI disabled, nothing would, so HelixScreen's platform hook does it instead (`assets/config/platform/hooks-snapmaker-u1.sh#ensure_root_ssh`, which reads the same `open_root` setting from `<printer_data>/config/gui_config.json`).
- **PAXX Extended Firmware** is *repackaged stock firmware* plus an overlay of patches. It removes the dropbear debug-mode gate (SSH on by default) and bundles extras HelixScreen does not use — Tailscale, OctoEverywhere, WebRTC camera, a `/firmware-config/` web UI, RFID filament write-back, etc. It is the turnkey option if you'd rather not enable stock root access yourself, but it is **not** a HelixScreen requirement.

| Firmware | SSH | Status | Boot launcher HelixScreen hooks |
|----------|-----|--------|----------------------------------|
| Stock 1.2+ | dropbear, enabled via Root access / debug mode | **Supported** (autostart newly added, see caveat) | No display init script exists; HelixScreen hooks `S99input-event-daemon` (the only boot-glob launcher present on stock). |
| PAXX 1.2 / 1.3 | on by default | **Tested** | `/etc/init.d/S99screen` (launches stock UI `/usr/bin/gui`). |
| PAXX 1.4 | on by default | **Tested + hardware-validated** | `S99screen` removed; HelixScreen hooks `S99fb-http`. |

> **Stock-firmware caveat:** deploy, SSH, WiFi-credential reuse, and display takeover (`chmod -x /usr/bin/gui`) all rely on the *base rootfs*, which is byte-identical between stock and PAXX — so they work on stock. The stock **boot-time autostart** (the `S99input-event-daemon` hook) is newly added and **not yet verified on a stock device** (development hardware runs PAXX). The hook is additive and idempotent, so it is a no-op on PAXX; see [How HelixScreen takes over the display](#how-helixscreen-takes-over-the-display).

The only PAXX-specific endpoint HelixScreen ever calls is `/printer/filament_detect/set` (RFID write-back); on stock it returns 404 and HelixScreen degrades gracefully (filament edits persist in HelixScreen's own store instead of mirroring back to firmware).

PAXX source: [paxx12-snapmaker-u1/SnapmakerU1-Extended-Firmware](https://github.com/paxx12-snapmaker-u1/SnapmakerU1-Extended-Firmware).

### How HelixScreen takes over the display

The U1 root filesystem is a read-only SquashFS with a writable OverlayFS upper on `/oem`. `/etc/init.d/S01aoverlayfs` wipes that upper on every boot **unless `/oem/.debug` exists**, so the installer touches `/oem/.debug` to make its changes persist. (This overlay/`.debug` mechanism is byte-identical across firmware 1.2/1.3/1.4.)

To own the display and auto-start at boot, the installer:

1. **Hooks a boot-time launcher** — installs a HelixScreen delegate into whichever boot-glob init scripts ship in the firmware's read-only SquashFS, each preserved as `*.stock` for the helix-not-installed fallback and for uninstall:
   - **PAXX 1.2 / 1.3** → `/etc/init.d/S99screen` (the stock display launcher); delegate is *helix-instead-of-stock-UI*.
   - **PAXX 1.4** → `/etc/init.d/S99fb-http` (`S99screen` was removed); delegate is *helix-instead-of-stock-UI*.
   - **Stock firmware** → `/etc/init.d/S99input-event-daemon`. Stock ships **no display launcher** in `/etc/init.d` (the stock UI is started by a supervisor binary), so there is nothing UI-shaped to hook. `S99input-event-daemon` is the one squashfs-resident, late-running script present on stock; the delegate *preserves* its function (runs the saved `.stock` to keep `input-event-daemon` going) and **then** starts HelixScreen. Because `helixscreen.init start` is idempotent, this same hook is harmless on PAXX (where an earlier launcher already started HelixScreen).
2. **Disables the stock UI binary itself** with `chmod -x /usr/bin/gui` (launcher-independent belt-and-suspenders so nothing can re-grab the framebuffer/DRM, regardless of which launcher or supervisor starts it). The uninstaller restores the exec bit.

**Every start runs in the root cgroup.** The U1 caps services with cgroup v2 memory limits: stock puts Moonraker, nginx and the camera daemons in `apps`, and PAXX gives each of its services an `ext/<name>` cgroup (`firmware-config` 64M, `fb-http` 48M). A child inherits its parent's cgroup, so a restart run by one of them (PAXX's Remote Screen toggle runs `S99fb-http restart` from `firmware-config`) would put the app, its watchdog and fb-http under that cap, where the cgroup's OOM killer takes the app (prestonbrown/helixscreen#2326). `helixscreen.init start` calls `platform_place_service` first, and the U1 hook moves the init shell to the root cgroup, where boot starts it, logging the cgroup and `memory.max` it left to the launcher log (`assets/config/platform/hooks-snapmaker-u1.sh#platform_place_service`).

Both changes live in the persistent overlay upper and survive reboot via `/oem/.debug`. A **firmware upgrade** re-flashes the rootfs and removes `/oem/.debug`, so HelixScreen must be reinstalled after any firmware update (stock or PAXX).

> **CRITICAL — the boot-glob trap that dictates which script we hook.** busybox `init` runs `/etc/init.d/rcS` **from the read-only SquashFS** and expands its `for i in /etc/init.d/S??*` boot loop **once**, *before* `S01aoverlayfs` does its `pivot_root` onto the `.debug` overlay. So the *list of script names* is frozen from the SquashFS; a script created **only** in the overlay upper (not present in the SquashFS) is **not** in that frozen glob → it **never runs at boot** (only at *shutdown*, via `rcK`, once the overlay is active — a boot/shutdown asymmetry). This is why an installer-created `/etc/init.d/S99screen` does not autostart on PAXX 1.4 *or* stock (neither ships `S99screen` in its SquashFS). The fix is to delegate from a script that **does** ship in the SquashFS and runs **after** `S01aoverlayfs` (so rcS executes its *overlay copy*, post-pivot): `S99fb-http` on PAXX 1.4, `S99input-event-daemon` on stock. Each hook is conditional (`[ -f ]`) and idempotent, so installing all of them is safe across every firmware variant.

## Cross-Compilation

The U1 target uses the same aarch64 cross-compiler as the Raspberry Pi, with fully static linking to avoid glibc version dependencies.

### Build via Docker (Recommended)

```bash
# Build the Docker toolchain (first time only — cached after)
make snapmaker-u1-docker
```

The Docker image (`docker/Dockerfile.snapmaker-u1`) is based on Debian Trixie with `crossbuild-essential-arm64`. It uses Debian's `aarch64-linux-gnu` toolchain with static linking for a self-contained binary.

### Build Directly (Requires Toolchain)

```bash
make PLATFORM_TARGET=snapmaker-u1 -j
```

### Build Configuration

| Setting | Value |
|---------|-------|
| Architecture | aarch64 (ARMv8-A) |
| Toolchain | `aarch64-linux-gnu-gcc` (Debian cross) |
| Linking | Hybrid (static libstdc++/libgcc, dynamic libc/libdrm) |
| Display backend | DRM/KMS (`/dev/dri/card0`, double-buffered page flipping) |
| Input | evdev (auto-detected) |
| SSL | Enabled |
| Optimization | `-Os` (size-optimized) |
| Platform define | `HELIX_PLATFORM_SNAPMAKER_U1` |

### CI/Release Status

The snapmaker-u1 target is included in `release-all`, `package-all`, and the GitHub Actions release workflow. Binaries are built on every tagged release.

Manual packaging is also available:

```bash
make package-snapmaker-u1
```

## Installation

### Prerequisites

1. **Snapmaker U1** on the network (Ethernet or WiFi)
2. **SSH access** — via either firmware path:
   - **Stock firmware (1.2+):** enable the printer's **Root access** option (added in V1.2.0), or flash persistent debug mode (`custom_misc gen-debug`). This starts `dropbear`.
   - **PAXX Extended Firmware:** SSH is on by default. Download from [paxx12-snapmaker-u1/SnapmakerU1-Extended-Firmware](https://github.com/paxx12-snapmaker-u1/SnapmakerU1-Extended-Firmware), flash via USB (FAT32, `.bin` in root). To toggle SSH explicitly: `curl -X POST http://<printer-ip>/firmware-config/api/settings/ssh/true`.
3. **SSH access verified** — connect as root (works on both):
   ```bash
   ssh root@<printer-ip>   # password: snapmaker
   ```

### One-Line Install (Recommended)

For end users with Extended Firmware already installed, the easiest path is the hosted installer:

```bash
# Install on U1 (requires extended firmware and SSH access)
curl -sSL https://releases.helixscreen.org/install.sh | sh
```

The installer auto-detects the U1 platform, downloads the correct aarch64 binary from the release CDN, deploys platform hooks, and starts HelixScreen. Re-run to upgrade.

### Build

```bash
# Build the Docker toolchain and cross-compile (first time builds the toolchain image)
make snapmaker-u1-docker
```

Output: `build/snapmaker-u1/bin/helix-screen` (~13MB stripped aarch64 binary)

### Deploy

```bash
# Full deploy (binary + assets + platform hooks) — stops stock UI, starts HelixScreen
make deploy-snapmaker-u1 SNAPMAKER_U1_HOST=<printer-ip>

# Deploy and run in foreground with debug logging (recommended for first run)
make deploy-snapmaker-u1-fg SNAPMAKER_U1_HOST=<printer-ip>

# Deploy binary only (fast iteration during development)
make deploy-snapmaker-u1-bin SNAPMAKER_U1_HOST=<printer-ip>

# SSH into the printer
make snapmaker-u1-ssh SNAPMAKER_U1_HOST=<printer-ip>
```

Default SSH user is `root` (override with `SNAPMAKER_U1_USER`). Default deploy directory is `/userdata/helixscreen` (override with `SNAPMAKER_U1_DEPLOY_DIR`).

The deploy target automatically:
- Copies the binary, assets, and platform hooks to `/userdata/helixscreen/`
- Deploys the init script (`helixscreen.init`) and DRM keepalive hooks
- Starts HelixScreen via the init script (which sources the hooks)

### What Happens on Deploy

1. DRM keepalive: a background process opens `/dev/dri/card0` to prevent CRTC teardown
2. The stock UI process (`gui`) is killed, and the installer disables its binary (`chmod -x /usr/bin/gui`) so no launcher can relaunch it. `lmd` is left running: it supervises `gui`, `unisrv` (camera, MQTT and timelapse) and `flow_calc_server` (flow calibration), so killing it would take those down too. With `gui` not executable, `lmd` logs `execv(/usr/bin/gui) failed: Permission denied` and retries it every few seconds for as long as the printer is up; the retries are harmless noise.
3. HelixScreen starts as DRM master with double-buffered page flipping
4. The DRM keepalive process exits once HelixScreen has the DRM device open
5. The first-run wizard appears (language selection, printer connection setup)

### Rollback (Restore Stock UI)

To restore the stock Snapmaker touchscreen UI, run the uninstaller — it re-enables the stock UI binary (`/usr/bin/gui`) and restores the stock `S99screen` launcher (firmware 1.3) or removes the HelixScreen-created one (firmware 1.4):

```bash
ssh root@<printer-ip> "curl -sSL https://releases.helixscreen.org/install.sh | sh -s -- --uninstall; reboot"
```

> **A bare `rm -rf /userdata/helixscreen` is no longer sufficient.** The installer disables the stock UI binary (`chmod -x /usr/bin/gui`) so neither firmware's launcher can start it; removing HelixScreen without re-enabling the binary leaves a black screen. If you can't run the uninstaller, revert manually:
>
> ```bash
> ssh root@<printer-ip> "killall helix-screen helix-watchdog 2>/dev/null; chmod +x /usr/bin/gui; rm -rf /userdata/helixscreen; reboot"
> ```

The stock UI binary lives on the read-only SquashFS rootfs and is only disabled, never deleted — it cannot be damaged by HelixScreen deployment.

## Reversible Deployment Strategy

HelixScreen can be deployed to the U1 without modifying the read-only base firmware — all changes live in the writable overlay and are fully reversible.

### Level 1: Manual SSH Deployment (Current, Fully Reversible)

This is the current deployment method used by `make deploy-snapmaker-u1`:

1. Enable SSH: the **Root access** option on stock firmware 1.2+, or [PAXX Extended Firmware](https://github.com/paxx12-snapmaker-u1/SnapmakerU1-Extended-Firmware) (SSH on by default). See [Firmware Requirements](#firmware-requirements)
2. Deploy via `make deploy-snapmaker-u1 SNAPMAKER_U1_HOST=<ip>`
3. The installer disables the stock UI binary (`chmod -x /usr/bin/gui`) and hooks the firmware's own boot launcher (`S99screen`, `S99fb-http` or `S99input-event-daemon`, preserved as `*.stock`; see [How HelixScreen takes over the display](#how-helixscreen-takes-over-the-display)); HelixScreen starts on `/dev/fb0`. `lmd` (supervisor of `gui`, `unisrv` and `flow_calc_server`) keeps running.

**To revert**: run the uninstaller (re-enables `/usr/bin/gui` and restores the launcher), or manually `chmod +x /usr/bin/gui && rm -rf /userdata/helixscreen`, then reboot. The stock UI binary is on the read-only SquashFS rootfs and is only disabled, never deleted — but note that the init-script changes and the binary's exec bit **are** modified (in the reversible overlay), so a plain reboot alone will not bring the stock UI back.

### Level 2: SysV Init Override (Persistent, Reversible)

Level 1 is already persistent: the boot-launcher hook it installs lives in the `/oem/.debug` overlay and survives reboot. A standalone HelixScreen init script in `/etc/init.d/` does **not** work on its own, because the boot glob is frozen from the SquashFS before the overlay mounts (see the boot-glob trap under [How HelixScreen takes over the display](#how-helixscreen-takes-over-the-display)), which is why the installer delegates from a script the SquashFS already ships.

**To revert**: run the uninstaller, which restores each hooked launcher from its `*.stock` copy and the exec bit on `/usr/bin/gui`, then reboot.

### Level 3: Extended Firmware Overlay (Cleanest, Reversible)

Package HelixScreen as an overlay in paxx12's Extended Firmware build system:

1. Add a HelixScreen overlay that deploys the binary and init script
2. Build a custom firmware .bin with the overlay included
3. Flash via USB like any firmware update

**To revert**: Flash stock firmware (or Extended Firmware without the HelixScreen overlay) via USB. A/B firmware slots ensure the previous firmware is preserved.

### Safety Guarantees

| Risk | Mitigation |
|------|-----------|
| Bricked device | Impossible — Rockchip MaskRom mode provides hardware-level recovery |
| Lost stock UI | Stock UI lives on read-only SquashFS — cannot be accidentally deleted |
| Klipper/Moonraker disrupted | HelixScreen only replaces the display UI; Klipper (S60klipper) and Moonraker (S61moonraker) are independent services |
| Can't revert | Multiple revert paths: reboot, kill process, remove override, reflash firmware |
| Firmware slot corruption | A/B slots — switch with `updateEngine --misc=other --reboot` |

### Display Backend — DRM/KMS with CRTC Keepalive

HelixScreen uses the DRM backend for double-buffered page flipping on `/dev/dri/card0` (rockchipdrmfb). The 480x320 MCU panel runs on a DPI/RGB parallel interface via the Rockchip VOP2 display controller.

**The CRTC keepalive problem**: The stock UI (`/usr/bin/gui`) holds DRM master. When gui exits, the kernel's VOP2 driver calls `vop2_crtc_atomic_disable`, permanently disabling the display until reboot. The MCU panel driver only creates modes during the initial boot sequence — once the CRTC is disabled, there's no way to re-enable it.

**The solution**: The platform hooks (`config/platform/hooks-snapmaker-u1.sh`) spawn a background process that holds `/dev/dri/card0` open *before* killing gui. This prevents the kernel from tearing down the CRTC when gui exits. HelixScreen then opens the DRM device itself and becomes DRM master. The keepalive process detects that HelixScreen has the device open and exits — but the CRTC stays active because HelixScreen now holds the fd.

**Critical implementation notes**:
- The keepalive MUST be a background subshell (`(exec 3>/dev/dri/card0; ...) &`), not a shell fd (`exec 7>`). Shell fds die when the init script exits, but background processes survive.
- The keepalive polls `/proc/*/fd` until it sees `helix-screen` with `/dev/dri/card0` open, then exits.
- `HELIX_DRM_DEVICE=/dev/dri/card0` is set in `platform_pre_start()` to skip auto-detection.
- No libinput is needed — touch input uses evdev directly.

**Filesystem note**: `/opt/` is an overlay filesystem wiped on reboot. All persistent data lives on `/userdata/` (ext4, 28GB). `/home/lava/` is also part of the overlay and is NOT persistent.

### Touch Input

Touch input is provided by a TLSC6x capacitive controller (`tlsc6x_touch`) on `/dev/input/event0`. HelixScreen auto-detects this device and uses multitouch (MT) axis ranges (0-480, 0-320). No touch calibration is required — the capacitive controller is factory-calibrated.

### Backlight

HelixScreen auto-detects the sysfs backlight device (`/sys/class/backlight/backlight`, max brightness 255) for sleep/wake control.

## Auto-Detection

HelixScreen auto-detects the Snapmaker U1 using 17 heuristics from `config/printer_database.json`:

| Heuristic | Confidence | Description |
|-----------|------------|-------------|
| `fm175xx_reader` object | 99 | FM175xx RFID reader -- definitive U1 signature |
| `FILAMENT_DT_UPDATE` macro | 95 | RFID filament detection macro (extended firmware) |
| `FILAMENT_DT_QUERY` macro | 95 | RFID filament query macro (extended firmware) |
| Hostname `u1` | 90 | Hostname contains "u1" |
| Hostname `snapmaker` | 85 | Hostname contains "snapmaker" |
| `tmc2240` object | 60 | TMC2240 stepper driver presence |
| CoreXY kinematics | 40 | CoreXY motion system |
| Cartesian kinematics | 20 | Cartesian motion system |
| _(+9 additional heuristics)_ | various | Tool state, extruder naming, custom macros, motion parameters, etc. |

No manual printer configuration is needed in most cases. The FM175xx RFID reader is the strongest signal -- it is unique to the U1 and provides near-certain identification.

When the U1 is detected, the printer database record provides these metadata fields:

| Field | Value |
|-------|-------|
| `probe_type` | `eddy_current` |
| `toolhead_style` | `snapmaker_u1` |
| `preset` | `snapmaker_u1` |
| `z_offset_calibration_strategy` | `firmware_managed` |
| `z_offset_persists` | `false` |
| `z_offset_save` | `probe` |
| `tool_change_resets_z_offset` | `true` |

The `snapmaker_u1` preset causes the first-run wizard to auto-skip hardware steps that do not apply to the U1 (e.g., probe wiring, toolhead identification).

**A babystep applies to the mounted head; a Save applies it to every head.** Each head
keeps its own stored offset (its `base_position`, set by the firmware's
`PROBE_XYZ_OFFSET_CALIBRATE SAVE_INFO=1` and reported as `extruder_offset`), and
activating a head re-applies that offset with an absolute `SET_GCODE_OFFSET X= Y= Z=`
(the firmware's `active_gcode_offset()` in its klippy kinematics/extruder.py, called
from its virtual_sdcard.py on each tool change). A babystep therefore lasts until the
next tool change or the end of the print, and the firmware persists none of it.

The height every head shares is the probe's: the U1 builds one probe object from
`[inductance_coil extruder]`, whose `z_offset` every `G28 Z` uses whichever head is
mounted (the other three coil sections carry 0). The database row sets
`"z_offset_save": "probe"`, so the save strategy is PROBE_CALIBRATE while calibration
stays firmware-managed (`resolve_z_offset_save_strategy()`), and Print Tune says the
adjustment is for this head until a Save after the print (`ZOffsetTuneHint::SAVE_ALL_HEADS`).

`Z_OFFSET_APPLY_PROBE` writes that coil section as `z_offset - homing_origin.z`, and
here `homing_origin.z` also holds the mounted head's own offset. So the save folds the
user's adjustment alone (`src/ui/z_offset_utils.cpp#per_head_fold_gcode`): it sets the
live offset to the pending delta, then applies, in one script, then runs `SAVE_CONFIG`.
What counts as unsaved is that pending delta, never the live offset
(`current_save_availability()`). Adjustments on several heads in one print add up.
The apply spends the delta as soon as it lands, before the restart, so a
`SAVE_CONFIG` reported failed never leaves a Save that would fold it twice. A print
start drops a delta left unsaved from an earlier print, which the firmware has
already dropped (`drop_unsaved_delta_at_print_start()`). The Save buttons are machine-moving and stay disabled
while a print runs, so the save always happens after the print. `SAVE_CONFIG`'s restart
drops the mounted head's offset until its next pickup, which every print starts with.

## Print Start Tracking

HelixScreen uses the `snapmaker_u1` print start profile (`assets/config/print_start_profiles/snapmaker_u1.json`) in weighted progress mode, so each phase's share of the bar comes from the ETA engine rather than the profile. The U1's PRINT_START is inlined into the slicer gcode, and the profile reads the firmware's own action codes (`// Success: Set action code <CODE>` and `// Success: Changed main state to PRINTING with action <CODE>`) plus two console lines:

| Signal | Phase | Label |
|--------|-------|-------|
| `// trigger_mcu_pos: {` (G28 X/Y) | HOMING | Homing axes... |
| `// z offset: ` (the G28 Z touch, after every tool pick and before the mesh) | HOMING | Probing Z... |
| `PRINT_SWITCH_CHECKING` | INITIALIZING | Checking extruders... |
| `PRINT_AUTO_FEEDING` / `PRINT_REPLENISHING` | INITIALIZING | Loading filament... / Replenishing filament... |
| `PRINT_BED_DETECTING`, `DETECT_PLATE` | BED_MESH | Inspecting bed... / Detecting plate... |
| `BED_PREHEATING` (the firmware's bed soak) | SOAKING | Heat Soaking... |
| `BED_PRESCANNING` (four corners) | BED_MESH | Validating bed mesh... |
| `BED_LEVELING` | BED_MESH | Bed mesh... (its message change restarts the probe count) |
| `PRINT_PREEXTRUDING` | PURGING | Priming... |
| `PRINT_RESUMING` | INITIALIZING | Resuming print... |

`// z_mesh_complete:` also comes from G28 Z, so it maps to nothing. Heating has no pattern: while an M109/M190/TEMPERATURE_WAIT reports, the collector reads the command at `virtual_sdcard.file_position` and names the heater it waits on (`PRINT_START_PROFILES.md`, the heater-wait row of the test table). The first model layer, not an action code, ends the pre-print.

### The print position fills the silent steps

The nozzle cleans and the prime line say nothing on the console, so the profile sets `scripted_start` and the collector follows `virtual_sdcard.file_position` through the start block the slicer wrote (`PRINT_START_PROFILES.md`, `scripted_start`). Each `*_CLEAN_NOZZLE*` line shows "Cleaning Nozzle...", each `G28 Z` "Probing Z...", `BED_MESH_CALIBRATE` "Bed mesh..." and the first extruding `G1` "Purging...". The action codes above still name the steps inside a line (the soak, the corners, the mesh, the plate), and arrive before the frame naming the line. The profile's `start_block_owned_lines` says which command prints which, taken from the console captures: `BED_MESH_CALIBRATE` prints BED_PREHEATING, BED_PRESCANNING, BED_LEVELING and a `// z offset:` touch, and `G28` prints `// trigger_mcu_pos:` and `// z offset:`. The clean macros print no code at all, so none is listed for them.

What one print showed, read-only from the printer at 1 Hz on 2026-10-17 (`tests/fixtures/u1_bmcu_*`, one head, reported as T1). The position is where the print stood; the clean macros queue their moves and return, so the position passes their line at once and stands on the next while they run.

| s | Position (byte, line) | Console | Shown |
|---|---|---|---|
| 0 | 12961 `G28 X Y` | `trigger_mcu_pos` | HOMING, Homing axes... |
| 26 | 13011 `DEFECT_DETECTION_DETECT_BED` | `PRINT_BED_DETECTING`, five samples | BED_MESH, Inspecting bed... |
| 87 | 13339 `SM_PRINT_AUTO_FEED EXTRUDER=1` | `PRINT_SWITCH_CHECKING`, `PRINT_AUTO_FEEDING`; an M109 to 280 inside the feed | INITIALIZING, Loading filament..., the nozzle wait at 94-115 s |
| 144 | 13743 `M109 T0 S170` | wait reports, nozzle cooling 256 -> 172 | HEATING_NOZZLE |
| 187 | 13790 (past 13756 `ROUGHLY_CLEAN_NOZZLE_WITH_DISCARD`) | none | CLEANING |
| 190 | 13824 `G28 Z I140 J140` | `// z offset:`, probes at 140,140 | HOMING, Probing Z... |
| 209 | 13879 `DETECT_BED_PLATE` | `DETECT_PLATE` | BED_MESH, Detecting plate... |
| 224 | 13992 `M109 S210` | wait reports | HEATING_NOZZLE |
| 234-249 | 14023-14197 (past 14002 `ROUGHLY_CLEAN_NOZZLE`, then on 14057 `FINELY_CLEAN_NOZZLE_STAGE_1` and 14197 `_STAGE_2`) | the stage probes at y 276.5 | CLEANING |
| 249 | 14271 `M109 S170` | wait reports, cooling 194 -> 170 | HEATING_NOZZLE |
| 264 | 14281 `M190 S100` | wait reports, bed 90 -> 99 | HEATING_BED (from the next fallback tick, 270 s) |
| 319 | 14316 `G28 Z` | `// z offset:`, probes at the mesh's corner | HOMING, Probing Z... |
| 340 | 14818 `M109 S260` (the position never stood on 14559 `BED_MESH_CALIBRATE`) | `print_task_config configuration does not do auto-leveling` | HEATING_NOZZLE |
| 360 | 14840 `G1 X110 E15 F360` | none | PURGING |
| 376 | 16178, the first layer | | |

That print ran no mesh, so it cannot answer whether an `ADAPTIVE=0` mesh's point count can be read ahead of time: there was no `BED_PRESCANNING`, `BED_LEVELING` or `PRINT_PREEXTRUDING`, and no probe table. The start block names the grid itself (`PROBE_COUNT=4,4 ADAPTIVE=0`), so a print with auto-leveling on would settle it. The `BED_PREHEATING` soak runs inside the mesh line, which is what keeps "Heat Soaking..." up when the position reaches it.

Each phase's history entry is the time it showed, summed over its visits (`PREPRINT_PREDICTION.md`, Phase Timing Tracking): that print records HOMING 67 s, BED_MESH 74 s, CLEANING 18 s and PURGING 17 s. INITIALIZING (the feed) and the heater waits are not recorded as phases.

## Pre-Print Flow Calibration (Pressure Advance)

The U1 auto-calibrates pressure advance per extruder at the start of every print (the "Purging" phase above). Snapmaker calls this **flow calibration**, but the value it computes and applies is the Klipper pressure-advance K.

**The sensor is an eddy-current inductance coil, not a load cell.** Each toolhead has one `[inductance_coil extruder{N}]` (pins `e0:PA0`…`e3:PA0`) — the same sensor genus the U1 uses as its Z-probe (probe_inductance_coil.py, carries a `z_offset`). It outputs a 1–2 MHz frequency that shifts with tiny displacement of a metal target, reacting to extrusion back-pressure. There is no strain-gauge/load-cell in this path.

**Mechanism** (on-device klippy/extras/flow_calibrator.py, backed by the native `klippy/extras/flow_calc_server` binary over FIFO pipes `/tmp/flow_calculator_{req,resp}`):

- The machine start gcode calls `SM_PRINT_FLOW_CALIBRATE EXTRUDER=N` once per active extruder, right after auto-feed and before the bed mesh.
- For each candidate K, `_measure_k()` purges filament in a repeating slow/fast pattern (defaults **0.8 mm/s slow, 8 mm/s fast, 200 mm/s² accel, 14 loops**) while recording (a) coil frequency samples and (b) trapq acceleration timing. The native server returns a signed **`area`** — the flow mismatch between the fast and slow phases. At the correct K, fast/slow stay pressure-matched and `area → 0`.
- It root-finds the zero-crossing (default `LINEAR_FITTING`: `np.polyfit` through ~5 `(k, area)` points; alt `DICHOTOMY` bisects on the sign of `area`), applies the result live via `_set_pressure_advance`, persists it to flow_calibrator.json, and records it into the virtual_sdcard for power-loss recovery (`record_pl_print_pressure_advance`, ties into [PLR](#print-start-tracking)).
- It marks the extruder calibrated so it won't re-run mid-print, and aborts cleanly (falling back to the filament default K) on filament runout, tangle, cancel, or out-of-range.

**Gotcha — OrcaSlicer's manual PA overrides the measurement.** Whether the calibrated K actually reaches the print is decided entirely by the Orca filament profile's **"Enable pressure advance"** toggle:

| Orca `enable_pressure_advance` | What prints | Why |
|---|---|---|
| **OFF** | The coil-measured K | Orca emits no `SET_PRESSURE_ADVANCE` — the value applied by `SM_PRINT_FLOW_CALIBRATE` stands for the whole job (all tools). |
| **ON** | Orca's static K (e.g. 0.02) | Orca injects `SET_PRESSURE_ADVANCE ADVANCE=<val>; Override pressure advance value` after calibration (and once per tool change on multi-color), clobbering the measurement. The calibration still runs and still saves to disk, but is discarded for the print. |

Verified against two real slices: a single-color file with `enable_pressure_advance = 1` had exactly one `SET_PRESSURE_ADVANCE` (after the four calibrations); a 4-color file with `enable_pressure_advance = 0` had **zero** across 13k lines. So counter-intuitively, to *use* the sensor you *disable* PA in Orca — enabling it means "I'm supplying my own value, ignore the sensor." (Not yet confirmed which state is Snapmaker's shipped Orca-profile default.)

**HelixScreen relevance:** the routine is gated on the print task's `flow_calibrate` flag (disable-able per job), and emits `SET_MAIN_STATE MAIN_STATE=FLOW_CALIBRATION` plus per-extruder `{EXTRUDER}_FLOW_CALIBRATING` action codes — both surfaceable in the UI during the pre-print phase.

**Running it outside a print.** `SM_PRINT_FLOW_CALIBRATE` is the print-job wrapper and returns without a word when no print task is running. The routine itself is `FLOW_CALIBRATE`, registered by the same Python extra (listed in `/printer/gcode/help`, never a `gcode_macro`). `FLOW_CALIBRATE TEMP=<c>` calibrates the **mounted** extruder: it homes X/Y if needed, moves to the discard position, heats to `TEMP` (clamped to the heater's limits), purges through about five candidates and applies and saves the result. The flow calibrator has no status object, so the capability is recognised by `filament_parameters`, the Snapmaker extra it cannot run without. Its console lines:

| Line | Meaning |
|---|---|
| `measure k: 0.02000` | one per candidate |
| `Got pressure advance: 0.0412` | the result |
| `flow k is out of range, use default value:0.02` | failed; the default K was applied |
| `abort calibration: <reason>` | failed |

K is set through the extruder stepper directly, so no `SET_PRESSURE_ADVANCE` echo reaches the console. HelixScreen drives this from its Pressure Advance screen: its `SNAPMAKER_U1` provider row in `src/printer/pa_calibration.cpp` holds the command and patterns, and `src/printer/pa_calibration.cpp#procedure_for` turns it into a run.

## 480x320 Display Considerations

The U1's 480x320 display uses the TINY layout preset. This is the smallest resolution HelixScreen supports, and several UI panels have known layout issues at this size. Key issues:

- **Navbar icons clipped** at screen edges
- **Controls panel** labels overlapping, z-offset value wrapping
- **Print select list view** fundamentally broken at this size
- **Numeric keypad overlay** too tall, bottom rows cut off
- **Filament panel** cards pushed off-screen

These are resolution-specific issues, not Snapmaker-specific. Any 480x320 device benefits from the same fixes.

## Known Limitations

- **480x320 UI needs work** -- Multiple panels have layout issues at this resolution (see above).
- **SSH access required** -- deployment needs SSH. Stock firmware (1.2+) provides it via the **Root access** option / debug mode; the community [Extended Firmware](https://github.com/paxx12-snapmaker-u1/SnapmakerU1-Extended-Firmware) enables it by default. Either works — PAXX is **not** required. (Stock boot-time autostart is newly added and pending verification on stock hardware; see [Firmware Requirements](#firmware-requirements).)
- **Auto-start requires `/oem/.debug`** -- The overlay filesystem is wiped on boot unless `/oem/.debug` exists. This flag must be created once during installation to persist the boot-launcher hook (see [How HelixScreen takes over the display](#how-helixscreen-takes-over-the-display)).
- **WiFi management** -- Stopping `unisrv` (stock UI) does not affect WiFi — the U1 uses standard `wpa_supplicant` managed by the OS. HelixScreen has its own WiFi manager with `wpa_supplicant` support.
- **Remote screen ("gui" webcam)** -- Wired up via the U1 platform hook (`assets/config/platform/hooks-snapmaker-u1.sh`): `start_remote_screen` launches the firmware's `fb-http` tool on every HelixScreen start (so it survives the overlay boot-glob trap for free — the hook already runs on every boot), gated on the PAXX `web remote_screen` toggle. **The working path is fbdev + the in-app fb0 mailbox mirror.** Every shipping `fb-http` (on-device build, mainline `paxx12/screen-apps`, and the exact commit the Extended-Firmware submodule pins) reads `/dev/fb0` and exposes only `--port/--bind/--fb/--touch/--html-dir`; **no `fb-http` with a DRM backend exists in any public/shipping source** (verified 2026-07-09). HelixScreen renders into its own DRM dumb buffer and never touches `/dev/fb0`, so on its own the fbdev daemon would serve a stale frame — the hook therefore exports `HELIX_REMOTE_SCREEN_FB0=/dev/fb0` on the fbdev path, and HelixScreen mirrors each rendered frame into `/dev/fb0` (`RemoteScreenManager`/`Fb0MailboxSink`, tapped from the flush hook), so `fb-http`'s snapshot is the live UI. Hardware-verified 2026-07-09: fb0 is decoupled from the DRM scanout (writing to it does not disturb the panel), BGRA maps straight through (plain memcpy), and the served snapshot matched what was written. The hook still **probes** the tool (`_remote_screen_backend_args`) and would prefer a `--backend drm` capture path *if* a DRM-capable `fb-http` ever ships (no mirror needed then) — but that is dormant/forward-looking today. nginx `/screen/` route (`/etc/nginx/fluidd.d/remote-screen.conf`) and the `[webcam gui]` Moonraker slot are provided by the firmware — but the `[webcam gui]` section ships **commented out** in `extended/moonraker/04_remote_screen.cfg`. Setting `web remote_screen` in `extended2.cfg` alone only gates fb-http startup; the firmware-config web UI toggle (/usr/local/share/firmware-config/functions/12_settings_remote_screen.yaml) is what uncomments `[webcam gui]`, sets `enabled: true`, and restarts `S99fb-http` (= HelixScreen, via the hijacked delegate) plus Moonraker. Enabling by hand requires replicating all of that (`extended-config.py add/uncomment/update` + both restarts).
- **Two benign Moonraker warnings on buildroot** -- After install, Mainsail/Fluidd surface *"Unable to find DBus PolKit Interface"* (Moonraker's always-loaded `machine` component on a no-PolKit OS) and *"Unable to initialize System Update Provider for distribution: buildroot"* (Moonraker's `update_manager` initializes a system/OS package provider by default, which can't detect apt/PackageKit on buildroot). The PolKit one is not ours — it's inherent to Moonraker on buildroot and re-surfaces because our installer restarts Moonraker. The system-update one appears whenever Moonraker loads the `update_manager` component without `enable_system_updates: False`. Stock U1 Moonraker loads no `update_manager` at all (`/machine/update/status` returns 404), so nothing triggers it until the installer runs. The U1's Moonraker still ships the old zip updater module (no `asset_name` support, #993), so `configure_moonraker_updates` never writes `[update_manager helixscreen]` there: it removes a stale one if present, then `disable_system_updates_on_buildroot` adds a bare `[update_manager]` with `enable_system_updates: False` (stock: creates the section; where one exists, merges the key into it; a PAXX rig ends up with exactly that and no helixscreen section). In-app updates are HelixScreen's own updater. Both are harmless. Same condition applies to K1/K2 (also buildroot).

## Future Work

### Remote screen / "gui" webcam streaming

**Implemented** as **fbdev + the "fb0 mailbox" mirror**, via the U1 platform hook's `start_remote_screen`/`stop_remote_screen` plus an in-app frame mirror (see the Known Issues entry above). The hook launches the firmware's `fb-http` (fbdev, reading `/dev/fb0`) and exports `HELIX_REMOTE_SCREEN_FB0=/dev/fb0`; HelixScreen then mirrors each rendered frame into `/dev/fb0` so the daemon's snapshot is the live UI. fb0 is a separate buffer decoupled from our DRM scanout (hardware-verified 2026-07-09: writing magenta to fb0 was served by the daemon while the panel stayed on HelixScreen, and helix survived the write). The mirror lives in `RemoteScreenManager`/`Fb0MailboxSink` (`src/application/remote_screen_*.cpp`), fed from the flush hook (`DisplayManager::install_color_transform_hook()`): open `/dev/fb0` once, mmap `MAP_SHARED|PROT_WRITE`, copy each dirty region as **BGRA**, stride 1920 (480×320×4) — a plain per-row memcpy (no byte-swap, no encode), on post-rotation/post-transform pixels. Every dirty rect is mirrored (no artificial fps cap; a static UI produces no writes). No in-process server, no encoder. It rides HelixScreen's existing per-boot start path, so it needs no separate init script (which would fall foul of the overlay boot-glob trap).

**Sink framework (extensible):** the mirror is one `RemoteScreenSink` behind `RemoteScreenManager`, so a future in-process C++ server (#1032) — which would serve snapshots directly and work on every platform, not just the U1 — drops in as an alternative sink without touching the flush-hook tap.

**Forward-looking — DRM capture:** `_remote_screen_backend_args` probes `fb-http` for a `--backend drm` flag and, if present, would drive a DRM capture path that reads `/dev/dri/card0` directly (no mirror needed). **No such `fb-http` exists in any public/shipping source as of 2026-07-09** (verified against the on-device build, `paxx12/screen-apps` `main`, and the pinned Extended-Firmware submodule commit — all fbdev-only), so this path is dormant; the fbdev+mirror path above is what runs today. If a DRM-capable `fb-http` ever ships, the probe lights it up and the mirror stays idle.

**Remote control — working (verified 2026-07-12, #1091).** `fb-http` also injects touch to `/dev/input/event0` via its `/touch` endpoint (nginx `/screen/touch`), and remote *control* works end-to-end for free. HelixScreen opens `event0` through LVGL's evdev driver (`src/api/display_backend_drm.cpp#create_input_pointer`) and does **not** `EVIOCGRAB` it, so it sees `fb-http`'s injected events. `fb-http` defaults its touch device to `/dev/input/event0` (no `--touch` flag needed) and scales browser clicks 1:1 (the TLSC6x reports `ABS_MT` in the same 480×320 space as the framebuffer). Verified on-device (v0.99.88, printer idle): synthetic taps at the Settings gear, Help & About row, and home-nav icon each landed on the intended element in the rendered snapshot — no offset, no inversion. The browser client (/usr/local/share/fb-http/html/index.html) maps clicks to native image coordinates via `getImageCoords` and POSTs `down`/`move`/`up`. PNG snapshot is poll-based, not a continuous MJPEG stream.

**fb-http's own log.** fb-http opens `/dev/input/event0` once, at start, and never reopens it, so if the touch device is re-created (HelixScreen logs `Pointer device removed` and reopens it) remote taps fail until fb-http restarts. Its output reaches the launcher log, which debug bundles collect, as `[fb-http]` lines: startup lines (the touch device it opened), errors (a failed touch write reads `Touch error: [Errno 19] No such device`) and tracebacks. Each snapshot and each tap it serves is dropped, back-to-back repeats are written once, and one start writes at most `HELIX_REMOTE_SCREEN_LOG_MAX` (200) lines (`assets/config/platform/hooks-snapmaker-u1.sh#_remote_screen_log_filter`).

> **Rotation caveat.** This works because the U1 auto-probes `"rotate": 0` (no display rotation). fb-http serves the *rendered* (display-space) frame, and LVGL re-rotates every incoming `event0` point via `lv_display_rotate_point` (`lvgl/src/display/lv_display.c`) whenever a rotation is active. At `rotate == 0` that transform is identity, so injected coordinates pass straight through. **At a non-zero rotation, injected taps would be double-transformed (point-symmetric-inverted)** — fb-http can't know HelixScreen's rotation, and we don't own it. The rotation-robust path is the in-process touch injection tracked by **#1032** (inject past the evdev round-trip, after rotation), not the fb-http path. The U1's panel is fixed-mount and probes to 0 in practice, so this is a latent limitation, not an active bug.

### Extended Firmware Overlay

Package HelixScreen as an Extended Firmware overlay for one-click installation via paxx12's build system.

### RFID Filament UI

The `AmsBackendSnapmaker` backend parses RFID data from `filament_detect.info` when the RFID reader is enabled. With the RFID reader disabled (default on Extended Firmware via `disable-rfid-reader.cfg`), all RFID fields return `"NONE"` and `print_task_config` is the authoritative filament data source.

### Virtual Toolhead Mapping

The U1 maps 32 logical tools onto 4 physical heads through `extruder_map_table`, and that table
— not the physical toolhead layout — is what decides which head prints a given `Tn`. HelixScreen
both writes it (the pre-print `SET_PRINT_EXTRUDER_MAP` sequence, one line per used tool) and
reads it back (`AmsBackendSnapmaker::get_tool_mapping()`), so the live preview colours each
tool by the toolhead that will actually print it instead of inferring a mapping from the slicer
palette. Two properties make the read safe:

- **Write every used entry, not just the remaps.** `SET_PRINT_EXTRUDER_MAP` sets one entry and
  resets nothing, so emitting only genuine remaps left the rest holding the *previous* print's
  values — a job that remapped `T0`→head 2 made the next job print `T0` from head 2 as well.
- **Only read it while a task is configured.** Idle, the table holds a default identity
  `[0,1,2,3,…]` that is indistinguishable from "this print needs no remap" and is wrong for any
  file whose tools do not line up with the toolheads. `extruders_used` being all-false is the
  firmware's own "no task" signal and gates the read.

Full command and data-model reference: [FILAMENT_BACKEND_SNAPMAKER_U1.md](../FILAMENT_BACKEND_SNAPMAKER_U1.md) § "Firmware API: `print_task_config`".

## Moonraker Object Reference

The U1's Klipper exposes several custom objects. `AmsBackendSnapmaker` subscribes to and parses these during the Moonraker subscription phase.

### `print_task_config` — Authoritative filament data (HANDLED)

The primary source for filament info. Populated by the stock firmware's task manager regardless of RFID reader state.

| Field | Example | Handled | Notes |
|-------|---------|---------|-------|
| `filament_type` | `["PLA","PLA","PLA","PLA"]` | ✅ | Material per feeder |
| `filament_sub_type` | `["SnapSpeed",...]` | ✅ | Appended to type (e.g., "PLA SnapSpeed") |
| `filament_vendor` | `["Snapmaker",...]` | ✅ | Brand per feeder |
| `filament_color_rgba` | `["080A0DFF",...]` | ✅ | RGBA hex → RGB uint32 |
| `filament_exist` | `[true,true,true,true]` | ✅ | Feeder presence |
| `filament_color` | `[4278716941,...]` | — | Redundant with `_rgba`, not parsed |
| `filament_official` | `[true,...]` | ❌ | Could show official/third-party badge |
| `filament_sku` | `[900001,...]` | ❌ | Snapmaker product SKU |
| `filament_soft` | `[false,...]` | ❌ | Soft filament flag (TPU etc.) |
| `filament_edit` | `[false,...]` | ❌ | Whether user has edited filament info |
| `extruder_map_table` | `[0,1,2,3,0,...(x32)]` | ✅ | **Logical tool → physical head routing for the running print.** Published by `AmsBackendSnapmaker::get_tool_mapping()`; the live preview colours each tool by the toolhead that actually prints it. Only read while `extruders_used` says a task is configured — idle it holds a default identity that would read as "no remap". |
| `extruders_used` | `[false,...]` | ✅ | Which heads the current task uses. Gates whether `extruder_map_table` may be read at all (all-false = no task configured). |
| `extruders_replenished` | `[0,1,2,3]` | ❌ | Auto-replenish mapping |
| `auto_replenish_filament` | `true` | ❌ | Auto-replenish enabled |
| `filament_entangle_detect` | `false` | ❌ | Entangle detection enabled |
| `filament_entangle_sen` | `"medium"` | ❌ | Sensitivity level |
| `flow_calibrate` | `false` | ❌ | Flow calibration pre-print option |
| `shaper_calibrate` | `false` | ❌ | Stored by the firmware but read by nothing on the printer. Not offered as a pre-print option, never sent (`FILAMENT_BACKEND_SNAPMAKER_U1.md`, `SET_PRINT_PREFERENCES`) |
| `time_lapse_camera` | `false` | ❌ | Timelapse pre-print option |
| `auto_bed_leveling` | `false` | ❌ | ABL pre-print option |

### `filament_detect` — RFID tag data (HANDLED)

Per-channel RFID tag reads. All fields return `"NONE"`/`0` when the RFID reader is disabled.

| Field | Example | Handled | Notes |
|-------|---------|---------|-------|
| `state` | `[1,1,1,1]` | ✅ | 1=filament present, 0=empty |
| `info[].MAIN_TYPE` | `"NONE"` or `"PLA"` | ✅ | Skipped when `"NONE"` |
| `info[].SUB_TYPE` | `"NONE"` or `"Silk"` | ✅ | Skipped when `"NONE"` |
| `info[].MANUFACTURER` | `"NONE"` or `"Snapmaker"` | ✅ | |
| `info[].VENDOR` | `"NONE"` | ✅ | Fallback for brand |
| `info[].ARGB_COLOR` | `4294967295` | ✅ | ARGB → RGB mask |
| `info[].HOTEND_MIN/MAX_TEMP` | `0` | ✅ | |
| `info[].BED_TEMP` | `0` | ✅ | |
| `info[].WEIGHT` | `0` | ✅ | |
| `info[].DIAMETER` | `0` | ❌ | Filament diameter (1.75mm) |
| `info[].LENGTH` | `0` | ❌ | Spool length |
| `info[].DRYING_TEMP/TIME` | `0` | ❌ | Recommended drying params |
| `info[].OFFICIAL` | `false` | ❌ | Official Snapmaker filament |
| `info[].CARD_UID` | `0` | ❌ | RFID tag unique ID |
| `info[].SKU` | `0` | ❌ | Product SKU |
| `config.startup_stay` | `false` | ❌ | Unknown purpose |

### `filament_feed left` / `filament_feed right` — Feed module state (HANDLED)

Per-extruder filament feed state. Left module serves extruder0/1, right serves extruder2/3.

| Field | Example | Handled | Notes |
|-------|---------|---------|-------|
| `extruderN.filament_detected` | `true` | ✅ | Filament presence |
| `extruderN.channel_state` | `"load_finish"` | ✅ | Load/unload progress |
| `extruderN.channel_error` | `"ok"` | ✅ | Error detection |
| `extruderN.channel_error_state` | `"none"` | ❌ | Error sub-state |
| `extruderN.channel_action_state` | `"load_finish"` | ❌ | Redundant with channel_state |
| `extruderN.module_exist` | `true` | ❌ | Feed module physically present |
| `extruderN.disable_auto` | `false` | ❌ | Auto-feed disabled |

Known `channel_state` values: `"idle"`, `"preloading"`, `"loading"`, `"load_finish"`, `"unloading"`

### `machine_state_manager` — Machine state

| Field | Example | Handled | Notes |
|-------|---------|---------|-------|
| `main_state` | `0` | ✅ | Screws-tilt state (8): gated exit, connect-time reconcile |
| `action_code` | `0` | ❌ | Current action code |

Subscribed only when `mmu_type()` reports SnapSwap; the screws-tilt code reads it via `printer.objects.query` regardless.

### `defect_detection` — Print defect detection (NOT SUBSCRIBED)

AI-based print defect detection system. The status object itself is not subscribed (it is queried once per connect for the bed check's state); HelixScreen consumes detection through `print_stats.exception` instead: on a confirmed defect (custom `exception` sub-object, `code: 2` = spaghetti/noodle) the firmware pauses the print itself, and `U1StockSource` reports it to `DetectionManager` (`include/detection_manager.h`) with `already_paused` set. Sources only report: `DetectionManager::response_for()` classifies the event from the settings in Settings > Safety & Alerts (**Spaghetti Detection**, exposed to XML as the `detection_available` subject). **Pause on Detection** is hidden on a U1 (the `detection_pause_applicable` subject is 0): the firmware pauses by itself and no HelixScreen setting can prevent that, so the row only exists for sources whose pause HelixScreen sends. Every confirmed U1 detection therefore shows the response modal (Resume / Abort / Tune / Turn off detection) even under a warn-only policy: a print the firmware already paused cannot be left on a vanishing toast. The first capable start seeds the Spaghetti Detection settings with the defaults (detection on) and they are HelixScreen's from then on. The switch reaches the printer: `DetectionManager::set_detection_enabled()` (the settings toggle and the modal's Turn off detection) always sends `DEFECT_DETECTION_CONFIG NOODLE_ENABLE=0|1` through `U1StockSource::apply_detection_enabled()`, so with detection off the firmware stops pausing prints rather than pausing them silently. After each capability probe, `DetectionManager::reconcile_detection_enabled()` reads `noodle.enable` from a `printer.objects.query` and sends only when it differs from the setting: each send rewrites the module's config file, and enabling a feature mid-print turns the cavity LED on. Capability is gated by probing `printer.objects.list` for `defect_detection` after the WebSocket connects (probing at init would latch false forever).

**Bed clear check (code 1).** Before a print the module runs the camera's `item` detection over the bed (`DEFECT_DETECTION_DETECT_BED`); when it scores above its threshold it raises exception 532 code 1 "detected dirty bed", pauses, and deactivates `virtual_sdcard`, so the print cannot resume. False positives happen on a clear bed. `U1StockSource` reports it as a `DirtyBed` event and `present_detection()` shows the bed check modal (Restart print / Cancel print / Turn off bed check) whatever the Spaghetti Detection settings say, since the print needs a decision either way. Restart takes the same path as the "Print Was Terminated" restart (`helix::ui::restart_print_from_beginning()`): `SDCARD_RESET_FILE` + `CANCEL_PRINT_BASE`, then the file again. The source also answers `explains_current_pause()` for any 532 defect pause, which keeps the runout guidance dialog and the "Filament Runout" pause reason away from it (`include/non_filament_pause.h`). The check is switched with `DEFECT_DETECTION_CONFIG CLEAN_BED_ENABLE=0|1`, which the firmware persists in its own config file; its `get_status()` returns that same stored config, so the **Bed Clear Check** row in Settings > Safety & Alerts reads `clean_bed.enable` from a `printer.objects.query` after each capability probe instead of assuming a default. The `defect_detection/config` webhook only writes: it returns nothing to read back.

| Field | Example | Notes |
|-------|---------|-------|
| `main_enable` | `true` | Master enable |
| `clean_bed.enable` | `true` | Dirty bed detection |
| `noodle.enable` | `true` | Spaghetti/noodle detection |
| `residue.enable` | `false` | Residue detection |
| `nozzle.enable` | `false` | Nozzle clog detection |

### `purifier` — the Top Cover's air purifier

The object exists on every U1; it means something only while the Top Cover accessory is
fitted, which `power_detected` reports (an ADC on the cover connector, debounced, hot-pluggable).
Read by `helix::enclosure_top` (the printer picture) and `helix::chamber_air` (mode row, fan
dials, Filter meter, notices); see `docs/devel/CHAMBER_HEATER.md` § Chamber Air Modes.

Firmware 2.x fields (`<klipper>/klippy/extras/purifier.py`):

| Field | Notes |
|-------|-------|
| `power_detected` | Top Cover fitted |
| `mode` | 0 idle, 1 cool chamber (exhaust), 2 preheat, 3 hot chamber (recirculate) |
| `desired_chamber_temp`, `critical_chamber_temp` | the cool-mode ceiling and its alarm |
| `exhaust_fan`, `inner_fan` | `{speed 0..1, delay s, speed_threshold}` |
| `inner_fan_work_time` | seconds the inner (filter) fan has run in modes 2-3, kept in the firmware's purifier.json |
| `inner_fan_rpm` | tachometer, changes every tick, never subscribed |

Older layouts exist: 1.3 has no `mode` and keeps the work time under `inner_fan.work`; an earlier
one had flat `fan_speed` / `work_time`. Each reading keys on its own field being present.
Commands: `SET_PURIFIER_MODE MODE= [FAN_SPEED=] [DESIRE_TEMP=] [ALARM_TEMP=] [DELAY_OFF=]`,
`SET_PURIFIER FAN=exhaust|inner [SPEED=] [DELAY_OFF=] [WORK=]`, `WAIT_CHAMBER_TEMP`. With the cover
off every non-zero speed or mode is refused and only logged, and removal forces both fans off and
the mode to idle. Extended Firmware overlay 41 republishes the fans as `fan_generic exhaust_fan`
and `fan_generic circulation_fan`.

What the stock screen (`/usr/bin/gui`, 2.0.0.205) does, and HelixScreen matches: a Top Cover card
with the current mode and two fan sliders (a 10 % floor on the fan the mode drives, a confirmation
below its threshold, a refusal for the fan the mode keeps off); the filter's run hours with a
reset; once per install, a "new top cover detected" guide followed by an offer to recalibrate
vibration compensation (`SHAPER_CALIBRATE`); a warning every time the cover comes off; and a
confirmation before resuming in cool mode with the chamber above its alarm. It sends no chamber
command at print start: `SET_PURIFIER_MODE` comes from the sliced gcode.

### `filament_entangle_detect` — Tangle detection (NOT SUBSCRIBED)

Per-extruder filament tangle detection. Not subscribed.

| Field | Example | Notes |
|-------|---------|-------|
| `detect_factor` | `1.0` | Tangle confidence (0-1, lower=tangled) |

## Verified Hardware

HelixScreen has been tested on a Snapmaker U1 with Extended Firmware. Confirmed working:

- DRM display at 480x320 via rockchipdrmfb with double-buffered page flipping
- DRM CRTC keepalive works — gui killed cleanly, no SIGSTOP hack needed
- Touch input via TLSC6x capacitive controller (no calibration needed)
- Backlight control via sysfs
- Stock UI stops and restarts cleanly via init script hooks
- SSH session survives stopping gui (WiFi unaffected)
- First-run wizard displays correctly at TINY breakpoint
- Memory monitor reports 961MB total with appropriate thresholds
- Persistent deployment on `/userdata/` survives reboots

## Community Testing

We welcome additional testers with Snapmaker U1 hardware — **especially anyone running STOCK firmware** (with Root access enabled), since stock boot-time autostart is implemented but not yet verified on a stock device:

1. Enable SSH — stock firmware: turn on the **Root access** option in printer settings; or install the [Extended Firmware](https://github.com/paxx12-snapmaker-u1/SnapmakerU1-Extended-Firmware) (SSH on by default, then `curl -X POST http://<ip>/firmware-config/api/settings/ssh/true` if needed)
2. Install via one-liner (easiest): `curl -sSL https://releases.helixscreen.org/install.sh | sh`
3. **Stock testers:** after install, **reboot** and confirm HelixScreen comes back up on its own (this exercises the `S99input-event-daemon` boot hook) — please report success/failure.
   - Or build from source: `make snapmaker-u1-docker` then `make deploy-snapmaker-u1-fg SNAPMAKER_U1_HOST=<ip>`
4. Report: Does the wizard appear? Does touch work? Can you connect to Moonraker? Do tool changes work?
5. Report in a [new issue](https://github.com/prestonbrown/helixscreen/issues/new), stating the firmware (stock or PAXX) and its version

## Related Resources

- **[Extended Firmware](https://github.com/paxx12-snapmaker-u1/SnapmakerU1-Extended-Firmware)** -- Adds SSH access and community features to the U1
- **[U1 Config Example](https://github.com/JNP-1/Snapmaker-U1-Config)** -- Community reverse-engineered Klipper configuration
- **[Snapmaker Forum](https://forum.snapmaker.com/c/snapmaker-products/87)** -- Official U1 discussion
- **[LAN Client Authorization](../LAN_CLIENT_AUTHORIZATION.md)** -- How Snapmaker Orca and the Snapmaker App pair with the printer, and why the prompt is HelixScreen's job once it replaces the stock screen
- **[U1 Research](../printer-research/SNAPMAKER_U1_RESEARCH.md)** -- Toolhead layout, published firmware sources, on-device layout, PAXX extended firmware
- **[Snapmaker/u1-klipper](https://github.com/Snapmaker/u1-klipper)** -- Open source Klipper fork
- **[Snapmaker/u1-moonraker](https://github.com/Snapmaker/u1-moonraker)** -- Open source Moonraker fork
- **[Snapmaker/u1-fluidd](https://github.com/Snapmaker/u1-fluidd)** -- Open source Fluidd fork
- **[paxx12/u1-firmware-tools](https://github.com/paxx12/u1-firmware-tools)** -- Firmware unpack/repack tools
