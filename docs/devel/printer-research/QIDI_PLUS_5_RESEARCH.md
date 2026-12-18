# QIDI Plus 5 — Stock Recon

**Date**: 2026-10-13
**Firmware**: stock 01.01.01.07
**Status**: Captured from a stock machine; HelixScreen runs on it (community-run)

The Plus 5 is the large-format member of QIDI's new generation, the same hardware family as the
Q2 and Max 4. It is the one whose panel is a portrait part mounted sideways, and the one whose
Moonraker never reports a model name. Both facts shape how HelixScreen treats it.

## Host and OS

| Item | Value |
|------|-------|
| SoC | Rockchip RK3308B-S, 4x Cortex-A35, aarch64 |
| RAM | about 498 MB |
| GPU | none |
| OS | Debian 11, vendor kernel 5.10.160 |
| Serial console | `ttyFIQ0` |
| OS hostname | `qidi-plus5` |
| Main MCU | STM32F407 (`mcu` reports `stm32f407xx`) |
| Toolhead MCU | STM32F103xe (`mcu THR`, on `/dev/ttyS4`) |

The kernel has **no virtual terminals**. Xorg and KlipperScreen need one to start, so neither
can run here. HelixScreen draws with LVGL straight to the DRM or fbdev device, which needs no
VT. Resident size on the device is about 49 MB.

## Display and stock UI

- Panel: 480x800 RGB on `/dev/fb0` (`rockchipdrmfb`), mounted sideways. HelixScreen sets
  `display.rotate = 90` to get 800x480 landscape (confirmed on hardware); the preset
  `qidi_plus5` carries that setting.
- Touch: Goodix capacitive on `/dev/input/event0`, ABS X 0..479 and Y 0..799. HelixScreen
  finds the device itself; with rotation set it takes the framebuffer path.
- Stock UI: the closed LVGL application `/home/qidi/QIDI_Client/bin/qidiclient`, run by the
  systemd unit `qidi-client`. The unit's `ExecStart` is
  `bash /home/qidi/QIDI_Client/bin/start.sh`, and the binary is exec'd from that script.
- Stock firmware runs standard Moonraker on port 7125.

## Klipper fingerprint

| Area | What the stock machine reports |
|------|--------------------------------|
| Kinematics | corexy, two Z steppers (`stepper_z`, `stepper_z1`) with `z_tilt` |
| Travel | X -7..326, Y -5..340, Z max 300; printable area about 325x325 |
| Bed mesh | probed area 290x290 |
| Heaters | `extruder` (max 375 C), `heater_bed`, `heater_generic chamber` (0-70 C) |
| Sensors | `temperature_sensor Chamber_Thermal_Protection_Sensor` |
| Fans (6) | `fan_generic cooling_fan`, `heater_fan hotend_fan`, `controller_fan chamber_fan`, `controller_fan board_fan`, `fan_generic chamber_circulation_fan`, `fan_generic auxiliary_cooling_fan` |
| LEDs | `output_pin caselight`, `neopixel RGB` |
| Filament | `filament_switch_sensor filament_switch_sensor`; QIDI Box host objects `multi_color_controller` and `ai_func_manager` |
| Macros | `M141`, `M191`, `M4029` to `M4032` (calibration), `CLEAR_NOZZLE`, `M603`/`M604` (load/unload), `CUT_FILAMENT_1`, `EXTRUSION_AND_FLUSH` |
| Other | `probe_air`, `z_tilt`, `bed_mesh`, `exclude_object`; 174 objects in all |
| MCUs | `stm32f407xx`, `stm32f103xe` |

The Plus 5 has a single auxiliary fan; the Max 4 reports a second (`auxiliary_cooling_fan2`).
The QIDI Box is a 4-slot hub, chainable to 16 slots.

## Detection caveat

Moonraker's `machine_name` is the literal string `QIDI`, and that is what the detector
receives as the hostname. The real OS hostname `qidi-plus5` never reaches it. On stock
firmware the hostname therefore cannot separate one QIDI model from another.

What does separate them is size. The Q2 prints about 275 mm, the Max 4 about 390 mm, and the
Plus 5 about 325 mm.

## Database rationale

The entry `qidi_plus_5` in `assets/config/printer_database.json` names the model by its bed:

- `build_volume_range` (324-342 by 336-354 mm, `identifying`) carries the identification.
- `sensor_required` on `Chamber_Thermal_Protection` gates it. Only QIDI firmware ships that
  sensor, so a nameless corexy of the same size is excluded rather than saved as a Plus 5.
- Heater, fan, macro, MCU and QIDI Box heuristics are `corroborating`: they raise the score
  of a machine already named by size, and cannot name one on their own.
- The `qidi_plus5` preset rotates the display and maps the QIDI fans, LEDs and filament
  switch.

`tests/fixtures/printers/qidi_plus5.json` is the stock capture the detection corpus replays.

## On-device install notes

- The installer stops the stock screen through `competing_uis.sh`: the unit name
  `qidi-client` is in `COMPETING_UIS`, and the `ExecStart` arm matches the `QIDI_Client`
  start script. The change is recorded in the disabled-services ledger, so uninstall
  restores the stock UI.
- The boot-time hook `hooks-qidi.sh` selects on the QIDI-class fingerprint in
  `scripts/lib/installer/platform.sh` (`_is_qidi_class_sbc`). That fingerprint originally
  required the hostname `linaro-alip`, which the Q2 and Max 4 use. The Plus 5's
  `/etc/hostname` is `qidi-plus5`, and its unit runs `QIDI_Client/bin/start.sh`, which the
  `QD_Q2` pattern did not cover. Both are now accepted, so the hook keeps the stock screen
  down at boot.
- The vendor unit `makerbase-tuning.service` shares the stock screen's directory on the
  Q2 and Max 4 and must stay enabled; matching is by entry-point name only.
