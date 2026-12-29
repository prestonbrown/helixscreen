<!-- SPDX-License-Identifier: GPL-3.0-or-later -->

# Sovol M1D Support

One fixed head (T0) and six docked nozzles (T1-T6) that a second carriage picks up. The stock Pi
build runs on the printer's own board. How the tools, heaters, feeder and swaps are driven is in
[`../FILAMENT_BACKEND_TOOLCHANGER.md`](../FILAMENT_BACKEND_TOOLCHANGER.md) § "Sovol M1D"; this page
holds the machine itself and what differs between firmware versions.

## Hardware

| Item | Value |
|------|-------|
| Board | Allwinner aarch64, kernel 4.9, 1 GB RAM, Debian 11 |
| Panel | 480x854 portrait framebuffer, mounted sideways: `HELIX_DISPLAY_ROTATION=90` |
| Graphics | fbdev only; `/dev/disp` refuses an unprivileged user |
| Touch | `gt9xx_ts`, listed as two input devices with raw range 480x854. `HELIX_TOUCH_DEVICE` picks one |
| Backlight | GPIO PH3, switched by `/usr/bin/lcd_bl_ctrl 0\|1` (needs root). On or off, no known dimming. Nothing under `/sys/class/backlight`, no Klipper object |
| Sound | No beeper in the stock Klipper config, and ALSA's `default` device does not open. Whether the board has a sound card or a speaker is not known. With neither, the Sound settings stay hidden |
| Lights | `output_pin main_led` (chamber), `neopixel feed_neopixel` (feeder) |
| Stock screen | service `sovol_ui` |

The presets carry neither the rotation nor a touch device: both are known from one printer.

## Backlight

The panel keeps whatever state Sovol's screen program left it in, so it can be dark when
HelixScreen starts. `config/helixscreen.service` runs `lcd_bl_ctrl 1` as root before every start,
wherever that tool exists.

The app runs as the Klipper user under `NoNewPrivileges`, which rules out `sudo`, so screen sleep
asks a root service to switch the light:

| Piece | Role |
|-------|------|
| `BacklightBackendSwitchFile` | writes `0` or `1` to `/run/helixscreen/backlight`, then creates `backlight.request` |
| `helixscreen-backlight.path` | starts the service while `backlight.request` exists |
| `helixscreen-backlight.service` | removes the request, reads the state, runs `lcd_bl_ctrl 0` or `1` |

- Only a state of exactly `0` turns the light off; anything else turns it on.
- The service removes the request before it reads the state, so a touch that arrives while it runs
  leaves a new request and it runs again.
- The directory is the app service's `RuntimeDirectory=`: writable under `ProtectSystem=strict`,
  private to the service user, and gone when the service stops.
- `helixscreen.service`'s `ExecStopPost` turns the light on after a crash, stop or restart.
- `config/refresh-service-units.sh` installs the units on every start where `lcd_bl_ctrl` exists, so
  an in-app update brings them too. An install whose service file never runs that script needs the
  installer run again.
- Without the units, sleep draws black with the light on.

Whether `/dev/disp` can drive the light from a root process is not known.

## Detection

`nozzle_changer` and `flexible_extruder` identify the family. The stock config always includes the
chamber heater's section, on the optional board `mcu hot_mcu`. Klipper drops the section while that
board is absent, so `heater_generic chamber_temp` in the object list is what tells an Advanced from
an Essential. An Advanced whose chamber board is unplugged reads as an Essential.

## Firmware differences

| Topic | Older stock config | Newer stock config |
|-------|--------------------|--------------------|
| `T<n>` | picks nozzle n | goes through `map_nozzles` and the runout redirect unless `MAP=0` |
| `M104`, `M109`, `M106 P` | by number | mapped too, unless `MAP=0` |
| `SET_FAN_SPEED` | Klipper's own | a macro that can swap `fan0` and `fan1`, unless `MAP=0` |
| Disabled tool (`active_nozzles`) | a prompt; the macro goes on | `NOZZLE_CHANGE_ABORT` |
| Filament at the picked-up nozzle | `filament_switch_sensor nozzle_filament_1` | `gcode_button nozzle_filament_1` |
| Filament at T0 | `filament_switch_sensor nozzle_filament_0` | the same, plus `gcode_button nozzle_pla` |

- **The map belongs to a print.** The end and cancel macros reset it to identity. HelixScreen always
  heats by heater name and mounts by nozzle, so it acts on the nozzle it shows. A sliced file's own
  `T3` still follows the map, and the print screens name the tool the file asked for.
- **A `gcode_button` says pressed or released, not filament.** It appears under the input sensors,
  not as a filament sensor. The feeder's switches still answer for each lane.
- **Input shaper:** with no nozzle picked up, `_INPUT_SHAPER` prints an error without raising, then
  reaches `SHAPER_CALIBRATE TOOL=TNone`, which stock 1.8.4's resonance tester refuses. The
  routine fails there and nothing is saved.
- **Z offset:** `START_PRINT` measures it and rebuilds the mesh on every print in both.

## Load, unload and purge

The config has no `LOAD_FILAMENT` or `UNLOAD_FILAMENT`, and the app sends neither.

- **Load** opens the guided load by hand.
- **Unload** is refused before anything heats, with the by-hand hint.
- **Purge and Extrude** pick up the chosen nozzle, heat it and extrude with `G1 E`.

Sovol's screen runs its own sequences: `_HEATING_NOZZLE`, `_EXTRUDERF_LOAD` or `_EXTRUDERF_UNLOAD`,
`_CLEAR_EXTRUDER_COOLING` for T0, and `_AUX_PREHEAT`, `_FLEXIBL_LOAD_FILAMENT` or
`_FLEXIBL_UNLOAD_FILAMENT`, `_CLEAR_EXTRUDER_FILAMENT_COOLING` for T1-T6. They share state between
steps and differ between versions (only the newer `_EXTRUDERF_UNLOAD` moves to the wash position by
itself), so HelixScreen offers none of them.
