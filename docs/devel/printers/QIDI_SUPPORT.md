<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# QIDI Printer Support

HelixScreen supports the entire QIDI 3-series and 4-series in two distinct modes. Which mode you use depends on whether you want HelixScreen running on the printer's built-in screen, or on a separate touchscreen device (Raspberry Pi, repurposed tablet, etc.) controlling the printer over the network.

## Two Operating Modes

**Remote control (network client) -- works on every supported QIDI**

If your QIDI is running Klipper + Moonraker -- whether that's stock firmware, [FreeDi](https://github.com/Phil1988/FreeDi), [FreeQIDI](https://github.com/Phil1988/FreeQIDI), or another community stack -- HelixScreen can control it remotely from a separate touchscreen device. The printer's local display (TJC HMI or otherwise) is irrelevant in this mode; HelixScreen talks to Moonraker over WebSocket on port 7125 the same way Mainsail or Fluidd does.


**On-device install (replace the built-in UI)**

This mode requires a Linux framebuffer display. The Q2, Max 4 and Plus 5 ship one, so HelixScreen can replace the stock UI on the printer itself. Most older QIDI models use TJC HMI displays (the Chinese Nextion OEM) connected over serial UART -- standalone MCU-driven screens that HelixScreen cannot drive without a physical screen swap. FreeDi targets that serial display from the mainboard side with its own firmware; HelixScreen can't.


## Display Compatibility

QIDI uses two fundamentally different display architectures:

- **TJC HMI (serial)** -- A standalone microcontroller-driven display connected to the mainboard via serial UART. These are flashed with `.tft` firmware files via microSD card. HelixScreen **cannot** drive these displays. FreeDi targets this display type.
- **Linux framebuffer** -- A display driven directly by the Linux SoC via fbdev or DRM. HelixScreen **can** run on these.

### Why TJC HMI is structurally incompatible (not a missing feature)

The TJC panel on Plus 4 and the 3-series is part of QIDI's **MKS PI smart-panel** stack: the panel runs its own firmware and *is* the UI. The Klipper host pushes UI state and pre-rendered thumbnails to it over serial UART using TJC commands. Thumbnails go through `libColPic.so` — a closed-source ARM aarch64 encoder shipped at `/home/mks/libColPic.so` on stock QIDI firmware — which packs RGB565 buffers into a custom RLE+palette `.tjc` blob the panel can decode.

HelixScreen renders LVGL directly to a Linux framebuffer / DRM / SDL surface; it has no architecture for pushing UI to a remote serial HMI. Even if we added a TJC backend, the panel firmware would still be the actual UI — HelixScreen would be reduced to a thumbnail-encoder shim, not a touchscreen UI replacement. The two architectures don't meet halfway.

A community pure-Python reimplementation of `libColPic.so` exists (byte-for-byte verified, 30/30 cases against the original, by `Sib6019`, May 22 2026; full panel + encoder writeup in [`../printer-research/QIDI_PLUS_4_RESEARCH.md`](../printer-research/QIDI_PLUS_4_RESEARCH.md) § 0). It is useful to anyone driving the stock panel from host-side tooling (FreeDi, community firmware). It is **not** a path to running HelixScreen on the stock display.

The only way to run HelixScreen on-device on a Plus 4 or 3-series printer is to replace the MKS panel with a Linux-driven display (HDMI/DSI/SDL framebuffer). Remote-control mode is unaffected.

## Models

QIDI uses two generations of mainboard:

- **Older models (X-Smart 3, X-Plus 3, X-Max 3, Q1 Pro, Plus 4):** MKSPI boards with Rockchip RK3328, ARM Cortex-A53 (aarch64), 1 GB RAM. These all use TJC HMI serial displays.
- **Newer models (Q2, Max 4, Plus 5):** quad-core Cortex-A35 (aarch64) boards with about 498 MB of RAM (the Plus 5 uses a Rockchip RK3308) that drive the display straight from the SoC as a Linux framebuffer.


| Model | Display Type | Resolution | On-Device Install? | Notes |
|-------|-------------|------------|--------------------|-------|
| Max 4 | Linux framebuffer (5" capacitive) | 800x480 | **Yes** (community-tested) | Same new-gen mainboard as Q2, with a larger framebuffer display. QIDI Box eject is unverified on hardware ([#1067](https://github.com/prestonbrown/helixscreen/issues/1067)). |
| Q2 | Linux framebuffer (4.3" IPS capacitive) | 480x272 | **Yes** (confirmed) | Goodix touch controller. User-confirmed working install. WiFi requires wpa_supplicant backend (see below). |
| Plus 5 | Linux framebuffer (portrait 480x800 panel mounted sideways) | 480x800 | **Yes** (community-tested) | Same board as the Q2 and Max 4 (STM32F407 main MCU). The preset rotates the panel to landscape. The RK3308 host has no virtual terminals, so the stock LVGL app `qidi-client` is what HelixScreen replaces. Compatible with the QIDI Box. |
| Plus 4 | TJC HMI (serial) | 800x480 | **No** | Panel identified: `TJC8048X250_011C_I_Z03`, firmware V1.65, CST3240 touch, driven by `xindi` daemon over `/dev/ttyS1 @ 115200`. Requires screen replacement. Auto-detected as remote target. |
| Q1 Pro | TJC HMI (serial) | 480x272 | **No** | Requires screen replacement. TJC model TJC4827X243_011. Auto-detected as remote target. |
| X-Max 3 | TJC HMI (serial) | 800x480 | **No** | Requires screen replacement (HDMI/DSI touchscreen). Auto-detected as remote target. |
| X-Plus 3 | TJC HMI (serial) | 800x480 | **No** | Requires screen replacement. Same display firmware as X-Max 3. Auto-detected as remote target. |
| X-Smart 3 | TJC HMI (serial) | 480x272 | **No** | Requires screen replacement. Smallest of the 3-series (175x180x170, passive enclosure, no active chamber heater). Auto-detected as remote target. |

## Remote Control (Network Client)

All eight models (X-Smart 3, X-Plus 3, X-Max 3, Q1 Pro, Plus 4, Q2, Max 4, Plus 5) are auto-detected as remote targets: point HelixScreen at the printer's hostname or IP and the matching profile loads. They work as remote targets whichever display column value they have above.

No QIDI-side install is needed. Run HelixScreen on a Raspberry Pi, repurposed Android tablet, or any other supported device, and add the QIDI printer by hostname or IP. Auto-detection identifies the model from Klipper objects, macros, hostname, and build volume. The right print start profile and capabilities load automatically.

This works on **stock firmware** (Q2 and Max 4 ship a customized Moonraker — its `/server/files/metadata` path is broken stock, so HelixScreen self-serves print thumbnails from the gcode header; everything else speaks standard Moonraker on port 7125) and on **community stacks** like [FreeDi](https://github.com/Phil1988/FreeDi), [FreeQIDI](https://github.com/Phil1988/FreeQIDI), or [53Aries/Q2-Firmware](https://github.com/53Aries/Q2-Firmware) -- anything that exposes Moonraker on port 7125.

For the older 3-series (X-Smart 3, X-Plus 3, X-Max 3, Q1 Pro, Plus 4), FreeDi is the easy path to a clean Klipper + Moonraker + Mainsail stack. FreeDi's own `FreeDiLCD` keeps the printer's local TJC display alive; HelixScreen runs separately on your touchscreen device and controls the printer over the network.

## Adding a HelixScreen Touchscreen to a TJC-Display QIDI

If your QIDI is X-Smart 3, X-Plus 3, X-Max 3, Q1 Pro, Plus 4 — all ship with the MKS PI smart-panel (TJC HMI) — there are two paths to running HelixScreen on-printer.

**Path A (recommended): add a separate touchscreen device.** Leave the stock panel where it is (or unplug it and ignore it). Mount a small Linux-driven touchscreen alongside the printer; it runs HelixScreen and talks to the printer's Moonraker over WiFi on port 7125. Same end-state UI, an hour of setup, no chassis work.

**Path B (hard, niche): swap the internal panel.** Pull the TJC panel, wire an SBC and a DSI/HDMI display into the original cutout, share power off the printer's 5V rail. Several FreeDi-community builds have done this. Multi-evening hardware project (case modification, EMI shielding from steppers, cable routing) for the same software outcome as Path A. Worth it only if preserving the original aesthetic matters more than your time.

### Path A hardware (ranked by ease)

1. **Android tablet you already own** — HelixScreen ships an Android APK. Sideload it, point at the printer's IP, mount the tablet with whatever bracket you like. Zero hardware purchase. Best path if a spare tablet is sitting in a drawer.
2. **BTT Pad 7 (or similar CB1/CB2-based standalone)** — purpose-built 7" touchscreen with an aarch64 SBC built in. Runs the standard Pi build of HelixScreen. ~$100–150. Power over USB-C, mount on a screen arm, done.
3. **Raspberry Pi 4 (or 5) + official 7" DSI touchscreen** — the reference setup. Pi 4 with 2 GB is plenty; Pi 5 if you want headroom. HelixScreen's DRM backend works out of the box on Bookworm. ~$120–180. Lots of community enclosures on Printables.
4. **Raspberry Pi Zero 2 W + small HDMI/SPI touchscreen** — cheapest path, fits in tight enclosures. 512 MB RAM covers HelixScreen but leaves no headroom for plugins or timelapse. ~$50.
5. **Repurpose a SonicPad, AD5M, or other supported device** — anything in the hardware-support table works. Point it at the QIDI and run.

### Setup

The screen-side device runs the standard one-line installer (see [`../../user/INSTALL.md`](../../user/INSTALL.md)). The printer side needs no changes — stock QIDI firmware already exposes Moonraker on port 7125. Auto-detection picks up the Plus 4 / 3-series model via hostname or QIDI-specific macros and applies the correct preset.

If you want HelixScreen to autostart on the screen-side device, follow the platform-specific setup in `INSTALL.md` (typically a systemd service on a Pi).

## On-Device Installation

This section is for replacing the printer's built-in display with HelixScreen running directly on the printer. Only supported on Linux-framebuffer models (see table above).

### Prerequisites

- A QIDI printer with a Linux framebuffer display (Q2, Max 4 — **not** Plus 4, see Display Compatibility above)
- SSH access to the printer (logins below)
- Stock firmware works directly. Community firmware like [53Aries/Q2-Firmware](https://github.com/53Aries/Q2-Firmware) or [FreeQIDI](https://github.com/Phil1988/FreeQIDI) may also be used.

### SSH Logins

Stock firmware has SSH open, but the default login differs by model. The default user is not root and `sudo` asks for the same password; it is never passwordless.

| Model | User / password | Source |
|-------|-----------------|--------|
| Q2 | `mks` / `makerbase` | community-documented ([Camden-Winder/Qidi-Q2-superuser](https://github.com/Camden-Winder/Qidi-Q2-superuser)) and our Q2 testers |
| Max 4 | `qidi` / `qiditech` | community-documented ([QidiMax4CommunityWiki](https://github.com/thelegendtubaguy/QidiMax4CommunityWiki/blob/main/docs/ssh_os.md)) |
| Plus 5 | unconfirmed; SSH is open. Same Debian 11 board generation as the Max 4, so try `qidi` / `qiditech` first, then `mks` / `makerbase` | one owner's notes ([randomm/qidi-plus5-orca-lan](https://github.com/randomm/qidi-plus5-orca-lan/blob/main/NOTES.md)) |
| Plus 4, 3-series, Q1 Pro (MKSPI) | `mks` / `makerbase`; `root` also uses `makerbase` | [qidi-community/Plus4-Wiki](https://github.com/qidi-community/Plus4-Wiki/blob/main/content/ssh-access/README.md) |

On Q2 firmware 01.01.02 and newer the Klipper files move from `/home/mks` to `/home/qidi` and `printer.cfg` is owned by `qidi`. The `mks` login still works, but editing config needs `sudo`. None of these logins has been checked on a Max 4 or Plus 5 we own; corrections go in a [new issue](https://github.com/prestonbrown/helixscreen/issues/new).

### One-Line Installer (Recommended)

The standard HelixScreen installer works on QIDI hardware out of the box. SSH into the printer and run:

```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh
```

The installer auto-detects QIDI-class SBCs (hostname `linaro-alip` plus `/home/mks` or `/home/qidi`; the same Pi/aarch64 binary covers Max 4) and sets up the systemd service, launcher, and config under the correct user.

### Manual Deployment (Alternative)

QIDI's aarch64 processors are the same architecture as the Raspberry Pi 4 and Pi 5, so the standard Pi build of HelixScreen also runs if you'd rather drop the binary in by hand:

```bash
# Build on a build server (or use a pre-built release)
make pi-docker

# Copy the binary to your QIDI printer
scp build/pi/bin/helix-screen root@<qidi-ip>:/usr/local/bin/

# SSH into the printer and run
ssh root@<qidi-ip>

# Stop the stock screen FIRST (see below) -- the unit is makerbase-client on
# firmware 1.1.x, qidi-client on 01.01.02+
systemctl stop makerbase-client qidi-client

helix-screen
```

**Stop the stock screen before running HelixScreen by hand.** `/dev/fb0` is not exclusive and
HelixScreen does not grab the touchscreen, so a stock screen left running shares both: the two
UIs paint over each other in the same framebuffer and both act on every touch. Nothing errors,
which makes it look like a HelixScreen rendering bug rather than two programs on one display.

The one-line installer stops and disables the stock screen for you, and records it so
`uninstall.sh` puts it back. By hand, `systemctl stop` lasts until reboot; add `systemctl
disable` to make it stick, and `systemctl enable` to restore the stock UI when you are done.

For verbose output during first-time setup, add `-vv` for DEBUG-level logging:

```bash
helix-screen -vv
```

### Display Backend

HelixScreen auto-detects the best available display backend in this order: DRM, fbdev, SDL. QIDI hardware should work with either DRM or fbdev depending on the OS setup. No display configuration is needed -- HelixScreen picks the right backend automatically.

### Touch Input

HelixScreen drives the touchscreen through LVGL's evdev driver (libinput is only a fallback) and auto-detects `/dev/input/eventX` on QIDI hardware. If touch input doesn't work, check that input devices are present and accessible:

```bash
ls /dev/input/event*
```

Ensure the user running HelixScreen has read permissions on the event device. Running as root (common on QIDI printers) avoids permission issues.

The Q2's digitizer needs its affine calibration (see [Known Limitations](#known-limitations)); the first-run wizard applies it, and recalibrating from Settings → Touch & Input → Touch Calibration re-derives it. Diagnostic env vars: [`HELIX_DEBUG_TOUCH`, `HELIX_TOUCH_*`](../ENVIRONMENT_VARIABLES.md#touch-calibration).

## Auto-Detection

HelixScreen auto-detects all eight QIDI models in the database (X-Smart 3, X-Plus 3, X-Max 3, Q1 Pro, Plus 4, Q2, Max 4, Plus 5) using several heuristics:

- Hostname patterns (`qidi`, `x-max`/`xmax`, `x-plus`/`xplus`, `x-smart`/`xsmart`, `q1`, `q2`, `plus4`/`plus-4`, `plus5`/`plus-5`, `max4`/`max-4`)
- Active chamber heater presence (X-Plus 3, X-Max 3, Q1 Pro, Plus 4 -- X-Smart 3 has a passive enclosure with no heater)
- MCU identification patterns (RP2040 toolhead on the older dual-MCU boards, STM32F402/STM32F407 mains)
- Build volume dimensions
- QIDI-specific G-code macros (`M141`, `M191`, `M4029`, `CLEAR_NOZZLE`)

No manual printer configuration is needed in most cases. HelixScreen identifies your QIDI model and applies the correct settings automatically.

## Print Start Tracking

HelixScreen uses the `qidi` print start profile to track progress through your printer's start sequence. The profile recognizes QIDI's typical startup phases:

1. Homing
2. Bed heating
3. Nozzle cleaning (`CLEAR_NOZZLE`)
4. Z tilt adjust
5. Bed mesh calibration
6. Nozzle heating
7. Chamber heating
8. Print begins

The progress bar updates as each phase completes, so you can see exactly where your printer is in its startup routine.

## WiFi

WiFi works out of the box on QIDI hardware — no manual driver or wpa_supplicant configuration needed for HelixScreen.

### Q2 WiFi Hardware (reference)

The Q2 uses a USB WiFi dongle from Tenda Technologies with a **Realtek RTL8188GU** chip (2.4 GHz only, 802.11n). The community-recommended driver is the out-of-tree [wandercn/RTL8188GU](https://github.com/wandercn/RTL8188GU) (DKMS module `RTL8188GUXX`); stock QIDI firmware already ships a working driver.

### WiFi Management

HelixScreen auto-selects the right backend:

- **wpa_supplicant backend** — used on stock QIDI firmware. Connects via the wpa_supplicant control socket, scans/connects/saves, and persists credentials via `SAVE_CONFIG`.
- **NetworkManager backend** — auto-detected if NetworkManager is installed (e.g., Armbian/FreeQIDI reflash).

The stock Q2 `QD_Q2/bin/client` binary also writes wpa_supplicant config directly. When HelixScreen replaces the stock UI, the installer takes over network management cleanly.

## QIDI Box (Filament Changer)

QIDI sells a 4-slot RFID-aware filament changer — the **QIDI Box** — for Plus 4, Q2, and MAX4 (not for Q1 Pro or X-Max 3). Chainable to 16 slots, active drying up to 65°C, MIFARE Classic RFID.

HelixScreen has a **read-only state mirror** and a **gated write-path** for the Box (`AmsType::QIDI_BOX`, `AmsBackendQidi`). Issue #954 contributed the Python sources for the stock Klipper extensions (`box_extras`, `box_stepper`, `box_rfid`, `aht20_f`, `box_heater_fan`, `box_detect`, `buttons_irq`) which were the protocol reference for this work.

**What works today:**

- **Detection**: `PrinterDiscovery` recognizes `box_stepper slot<N>` Klipper objects and registers `AmsType::QIDI_BOX`. Slot count derives from how many `box_stepper slot<N>` sections exist (4/8/12/16). Happy Hare takes priority if both are present.
- **State mirror** — subscribes to `notify_status_update` and parses `save_variables.variables`:
  - `enable_box` → unit connected/disconnected
  - `box_count` → resizes the slot vector (4 per box, up to 16)
  - `slot<N>` → per-slot `SlotStatus` (0=empty, 1=available, 2=loaded, 3=transitional, -1/-2/-3=BLOCKED)
  - `value_t<N>="slot<M>"` → tool-to-slot mapping
  - `last_load_slot` → authoritative LOADED (with `"slot-1"` = nothing loaded)
  - `filament_slot<N>` / `color_slot<N>` / `vendor_slot<N>` → RFID indices in a private side-table, resolved to filament / color / vendor strings via `officiall_filas_list.cfg`
- **Temperature profiles** — fetches `/server/files/config/officiall_filas_list.cfg` via Moonraker's file API at `on_started()`. Parses the ConfigParser INI sections (`[fila<N>]` with `min_temp` / `max_temp` / `box_min_temp` / `box_max_temp`), caches them, and applies the nozzle min/max to `SlotInfo` whenever a `filament_slot<N>` index arrives. HTTP failure is non-fatal.
- **Bootstrap** — `on_started()` issues a `printer.objects.query` for `save_variables` + `box_extras` so the initial snapshot lands; subsequent `notify_status_update` frames carry deltas only.
- **Heater drying state** — `heater_generic heater_box<N>` (temperature/target) and `aht20_f heater_box<N>` (temperature/humidity) notifications flow into each box's own `AmsUnit::environment` entry, so the UI can show drying-active state regardless of which physical box is active.
- **Write-path** — always enabled: `load_filament` (`EXTRUDER_LOAD SLOT=slot<N>` inside the backend's own heat, load, wipe, cool envelope), `unload_filament` (`M603`, with an `EXTRUDER_UNLOAD` fallback for firmware without it), `change_tool` (resolves the `value_t<n>` mapping and drives the same load), and `set_tool_mapping` (`SAVE_VARIABLE VARIABLE=value_t<t> VALUE="slot<s>"`). The bare `T<n>`/`UNLOAD_T<n>` macros are inert on Q2 firmware (#1041). Full command table in [`FILAMENT_BACKEND_QIDI_BOX.md`](../FILAMENT_BACKEND_QIDI_BOX.md). Each op logs at `info` (entry log + raw G-code) for field visibility.

**Known gaps:**

- Load, unload and eject are measured on a real Q2 (#1041). The Max 4's `MULTI_COLOR_BOX_UNLOAD` eject is not yet confirmed on hardware ([#1067](https://github.com/prestonbrown/helixscreen/issues/1067)).

Full context and references to the `qidi-community/Plus4-Wiki` open-source reimplementation live in [`FILAMENT_BACKEND_QIDI_BOX.md` → QIDI Box](../FILAMENT_BACKEND_QIDI_BOX.md#qidi-box-qidi-plus4--q2--max4).

**Alternative path: [Bunny Box](https://github.com/Wazzup77/Bunny-Box)** — a community open-source replacement that reimplements the QIDI Box as a [Happy Hare](https://github.com/moggieuk/Happy-Hare) MMU. HelixScreen already has Happy Hare support, so a printer flashed with Bunny Box is controllable through HelixScreen via its existing Happy Hare integration. Plus 4 is the most mature target (tested on stock QIDI 1.7.3, FreeDi, and Kalico); Q2 is in active testing; Max 4 is not yet supported. Bunny Box currently depends on the maintainer's [Happy Hare fork](https://github.com/Wazzup77/Happy-Hare) for QIDI-specific hall-sensor and cutter handling, pending upstream merge.

Bunny Box sets `mmu_vendor: Other`, so Happy Hare reports nothing that names the hardware. HelixScreen recognizes it by the `[led qidi_slot_<n>]` sections Bunny Box's config defines and draws the unit as a QIDI Box (`src/printer/happy_hare_status_parse.cpp#other_unit_family`); Happy Hare still runs it as "Other". An install without those sections gets the same drawing when the unit's Happy Hare display name contains "QIDI".

The Q2 preset (`assets/config/presets/qidi_q2.json`) names stock hardware only, so a Q2 running Happy Hare (e.g. Bunny Box) uses the same one: the MMU and its sensors come from discovery. The Q2 install and WiFi were confirmed working by a community user; the team has a Q2 without a QIDI Box, so anything that needs a Box is community-validated rather than team-tested (prestonbrown/helixscreen#997).

## Chamber light and screen sleep

QIDI's stock firmware switches the chamber light and status LEDs off when the screen reports
that it is asleep (`gcode_macro SMART_STATUS`), so HelixScreen sends `SMART_STATUS SCREEN=0`
when the display sleeps and the matching wake report afterwards. A sleep is reported only
while the printer is idle, the light is on and nothing holds it
(`include/led/light_hold.h#"class SleepReporter {"`). QIDI's manual light mode leaves the light alone.
The provider row is in `src/led/light_hold.cpp`; see [`../LED_CONTROL.md`](../LED_CONTROL.md).

## Z Offset

Stock QIDI firmware keeps the Z offset as `z_offset` in `save_variables`: PRINT_START applies it with an absolute `SET_GCODE_OFFSET Z=`, PRINT_END and CANCEL_PRINT store the live offset back. HelixScreen treats it as firmware-managed (the QIDI row in `src/printer/z_offset_persistence.cpp#providers`), so Save Z Offset never folds it into the probe, and idle adjustments end with QIDI's own `SAVE_ZOFFSET`. Details: [`Z_OFFSET_PERSISTENCE.md`](../Z_OFFSET_PERSISTENCE.md) § "QIDI specifics".

## Fault codes

QIDI's Klipper extras raise faults as `QD<k>_<module>_<index>` codes (`QDE_004_006`): module 002 is
fans, 004 the QIDI Box and its filament path, 005 heater checks. The code is the identity; the English
message beside it is QIDI's to change (`!!Code:` vs `!Code:`, `;Message:` with and without a space,
one bare `!! QDE_004_010 ...` form). `src/printer/qidi_fault_codes.cpp` words each code with a
summary, a cause and a fix, filling in the slot label (`1A`..`4D`) or fan the message names, and
`helix::faultcodes` (`src/printer/firmware_fault_codes.cpp`) is the provider the console router asks.

| Channel | Codes | Notes |
|---|---|---|
| `!!Code:...` | 004_001-004, 010, 019-021 | An ordinary console error |
| `// Code:...` (respond_info) | 004_005-007, 009, 011, 013, 015-018, 022, 023, 002_001, 005_001 | Every Box code that pauses a print arrives here. A `//` line classifies only when it carries a QD code |
| `Code:...` with no prefix | 002_002 (chamber fan) | Same rule as `//` |
| Klipper shutdown | 002_002 (hotend fan) | The coded text is `state_message`; the recovery dialog words it |
| `save_variables.retry_step` | `QDE_004_<idx>_<slot>` | Set beside most Box raises, persisted, cleared only by `TRY_MOVE_AGAIN`. `AmsBackendQidi` words its blocked-slot fault from it while the slot it names (1-based; `_00` is none) reads blocked, and offers `TRY_MOVE_AGAIN` as Retry only while the print is paused and the dialog's text names the step's slot (so 004_006/007/009, whose lines name none, get none); the tap is refused once the print is no longer paused. The action carries that slot, so a fault cause about another slot drops it. Both values persist, so at boot or idle the fault shows with OK only |

Pause codes (004_005, 006, 007, 009, 017) block while a print runs or is paused. 004_016 (slot ran
out) is a toast naming the slot as the runout's lane: the Box raises no runout fault of its own, so
the stock runout guidance owns the paused print, and the toast stands down where that dialog
explains the slot. 002_001, 005_001,
004_011, 014, 019 and 020 are warnings. 004_008 and 004_025 come from compiled code whose context is
unknown and keep QIDI's message; 004_012 and 004_024 are not raised anywhere. Detection is the Box
(`box_stepper slot<N>` or `box_extras`), so QDE_002/005 on a printer without a Box are not yet read.
QDC_ codes (closed components) have not been seen reaching a Moonraker client.

## Known Limitations

- **On-device install disables the stock client, and with it the slicer and cloud link** -- On new-firmware QIDIs (field-observed on one Max 4; the Q2 and Plus 4 share the firmware family) the stock `qidi-client` is more than the screen: it supplies the credentials QIDI's Moonraker uses for its MQTT link, and the QIDI Box filament state. While it is disabled, QIDI Studio stops seeing the QIDI Box and will not send prints, QIDI cloud is unavailable, and QIDI Box filament edits do not stick (from Fluidd or HelixScreen alike). The symptom signature in the Moonraker log is `[QDC_400_004_010_001]: MQTT account/password/ip decryption returned EMPTY result`, followed by `MQTT Connection Failed: Not authorized`. The installer warns about this when it disables the stock client. Recovery is `sudo systemctl enable --now qidi-client`, or uninstalling HelixScreen, which restores the unit.
- **Most QIDI models have TJC HMI serial displays** -- The X-Max 3, X-Plus 3, Q1 Pro, X-Smart 3, and **Plus 4** all use TJC (Nextion-compatible) displays connected via serial UART. HelixScreen cannot drive these. For on-device install, a physical screen replacement (HDMI or DSI touchscreen) is required. Remote-control mode is unaffected.
- **Q2 resolution is very small** -- The Q2's 480x272 display uses the MICRO layout. Some UI elements may be cramped but the layout is functional.
- **Q2 digitizer over-reports its touch range** -- Advertises 800x480, emits ~460x237, so pre-calibration touches land in the top-left ~55%x49% of the screen (see Hardware Details below). First-run calibration fixes it permanently; `HELIX_TOUCH_MIN/MAX_X/Y` with the *emitted* range is the env-level alternative ([#943](https://github.com/prestonbrown/helixscreen/issues/943)).
- **Q2 has limited RAM** -- ~498 MB total. HelixScreen must be memory-conscious on this device.
- **Max 4 QIDI Box control diverges from the Q2** -- Detection + preset are in and a community tester confirmed the on-device build runs, but the Max 4's QIDI Box does **not** share the Q2's control surface. The shared QIDI backend ejects/unloads via a `box_stepper` `FORCE_MOVE` primitive (measured on a real Q2, prestonbrown/helixscreen#1041); on the Max 4 that is rejected with `Invalid pin value` — the Max 4 uses the `multi_color_controller` dialect (`MULTI_COLOR_BOX_UNLOAD SLOT=slotN`) instead. HelixScreen dispatches box control per model (#1083): a `[multi_color_controller]` config section selects the Max 4 dialect. That command form is not yet confirmed on Max 4 hardware ([#1067](https://github.com/prestonbrown/helixscreen/issues/1067)). QIDI new-gen Moonraker reports Klipper/Moonraker versions as `?`, which HelixScreen shows as "Unknown" (#1068).
- **No standalone box-heater panel** -- The QIDI Box's PTC dryer heater (`heater_generic heater_box<N>`) *is* controllable today through the shared AMS drying screen (Start/Stop drying, target temp/duration), which drives the native `heater_box<N>` for the stock QIDI backend and `MMU_HEATER` for a Happy-Hare-flashed box (Bunny Box). What's missing is a *dedicated* box-heater temperature panel like the chamber temperature panel — the heater is reachable only via the drying flow, not as a standalone control.

## Q2 Hardware Details

Gathered from firmware analysis and user reports:

- **SoC:** Quad-core ARM Cortex-A35 @ 1.1 GHz (aarch64), ~498 MB RAM, 32 GB eMMC
- **OS:** Debian Bullseye (glibc 2.31, kernel 5.10.160, systemd)
- **Main MCU:** STM32F407 (`QIDI_MAIN_V2`) via USB
- **Toolhead MCU:** STM32F103 via UART (`/dev/ttyS4`)
- **Display:** 4.3" 480x272 IPS capacitive (Goodix touch)
- **Touch digitizer (measured, #943):** `Goodix Capacitive TouchScreen` on `/dev/input/event0` (phys `input/ts`), reporting both legacy ABS_X/Y and MT position axes. It **over-reports its ABS range**: EVIOCGABS advertises 0..799 x 0..479 (an 800x480 panel) but the glass only emits ~460x237, so evdev's linear scale delivers touches compressed to ~0.57x/0.49y of the screen — until first calibration only the top-left ~55%x49% of the UI is reachable. The affine calibration absorbs the compression fully (a≈1.74, e≈1.93); calibration working "correctly" can look broken mid-capture because raw capture space is that compressed space. Evidence: debug bundle N4ZN3YY2 (v0.99.114); the calibration span-check logs the captured/target ratio on every run. A controller that reports honestly needs no affine — don't copy this fix class elsewhere without the span-check evidence.
- **WiFi:** USB dongle, Realtek RTL8188GU (Tenda), 2.4 GHz only
- **SSH:** user `mks`, password `makerbase`; `sudo` asks for the same password (see [SSH Logins](#ssh-logins) for other models)
- **Klipper stack:** Standard Klipper + Moonraker (port 7125) + Fluidd, managed via systemd. The Moonraker is a QIDI-customized fork: `/server/files/metadata` 404s for every file (a whitelist drops `thumbnails`, and a firmware-only mmu_server.py component calls `metadata.main(config)` across a signature mismatch), so HelixScreen extracts print thumbnails from the gcode header client-side instead of trusting metadata.
- **.3mf plate thumbnails:** the stock screen client is what materialised the plate images QIDI's Moonraker hardcodes metadata at (`gcodes/.thumbs/<subdir>/<stem>/plate_N.png`), so stopping it leaves every uploaded `.3mf` thumbnail 404ing for Fluidd and HelixScreen alike (prestonbrown/helixscreen#1713). HelixScreen's installer installs a replacement helper: `config/qidi_3mf_thumbs.py` (stdlib Python, extracts `Metadata/plate_N.png` from each `.3mf`) driven by the `helixscreen-3mf-thumbs.path`/`.service` units, running as the Klipper user on gcodes changes and once at boot. Only installed where Moonraker's file_manager metadata.py contains the `generate_thumb_path` function; older QIDI firmware extracts thumbnails itself. The gate and unit install live in `config/qidi-3mf-thumbs-units.sh`, called both by the installer and by the post-Moonraker-update refresh (an in-app update runs under NoNewPrivileges and cannot write /etc itself), so an updating machine gains the units without a reinstall.
- **Stock UI:** Closed-source binary at `/home/mks/QD_Q2/bin/client`, pinned to CPU core 0 via `taskset`

Firmware source reference: [53Aries/Q2-Firmware](https://github.com/53Aries/Q2-Firmware)

## Community Testing

We have a confirmed install report on the Q2 (2026-04). The one-line installer works, display and touch render correctly, and WiFi connects without manual configuration via the wpa_supplicant backend.

A community tester confirmed the on-device build runs on a **Max 4**. What is still unverified there is QIDI Box control: Max 4 owners, please report whether eject/unload (`MULTI_COLOR_BOX_UNLOAD`) works from HelixScreen in [#1067](https://github.com/prestonbrown/helixscreen/issues/1067). Problems on any other QIDI go in a [new issue](https://github.com/prestonbrown/helixscreen/issues/new).

## Related Projects

- **[FreeDi](https://github.com/Phil1988/FreeDi)** -- Replaces QIDI's stock OS with Armbian and mainline Klipper. Recommended base OS for running HelixScreen on QIDI hardware.
- **[GuppyScreen](https://github.com/ballaswag/guppyscreen)** -- Another LVGL-based touchscreen display for Klipper printers.
- **[KlipperScreen](https://github.com/KlipperScreen/KlipperScreen)** -- Python/GTK-based display interface (typically requires an external monitor).
