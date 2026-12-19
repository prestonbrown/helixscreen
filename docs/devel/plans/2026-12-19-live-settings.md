# Settings that apply without a Klipper restart

Approved by Preston on 2026-12-19. This plan is deleted in the change that ships it.

Every config edit HelixScreen makes ends in a FIRMWARE_RESTART. None of the options it edits
reach an MCU, so a RESTART is enough for all of them, and several need no restart at all. A
restart loses homing and the bed mesh, and on a Creality K2 a FIRMWARE_RESTART can leave a
controller board unresponsive.

## Step 1: plain restarts

- `safe_multi_edit` / `safe_edit_value` send RESTART by default. `RestartKind::Firmware` goes
  if no caller needs it.
- The revert restart is RESTART too, unless Klippy reported `shutdown`, which only a
  FIRMWARE_RESTART clears.
- The power-loss mesh include offers a plain restart.
- Announcements and confirmations say Klipper restarts, not the firmware.
- Emergency stop, aborts and the recovery dialog stay as they are.

## Step 2: `helix::settings_apply`

`include/setting_apply.h` is the interface. Order on the live route: refuse (printing, supervised
config), save with a backup, send the command, read the value back from its status object.

| Failure | Result |
|---|---|
| The save fails | `Failed`; nothing is sent |
| The command fails, or the readback differs | `SavedForNextRestart`; no restart, no revert |
| A restart leaves Klipper in error | the edit is undone, `Failed` |

Rules per setting live in `src/printer/setting_rules.cpp`, pure functions returning a
`SettingChange`:

| Setting | Live command | Readback |
|---|---|---|
| Pressure advance | `SET_PRESSURE_ADVANCE EXTRUDER= ADVANCE=` | `<extruder>.pressure_advance` |
| Nonlinear pressure advance | `set_nonlinear_gcode()` | the extruder's model fields |
| Input shaper | `SET_INPUT_SHAPER`, only when the config has `[input_shaper]` | none |
| Nozzle size | `nozzle_size.cpp`'s own plan, mapped to a `SettingChange` | `<extruder>.nozzle_diameter` |
| Probe fields, heater control, `[pa_test]` | none: RESTART | `configfile.settings` |

Z offset keeps its SAVE_CONFIG restart: skipping it leaves the probe's running z_offset old, and
other code resets the G-code offset that would stand in for it. Existing SAVE_CONFIG flows keep
`save_config_live.cpp`.

## Stale readers

After a live change `configfile.settings` holds the startup value until a restart.

- `stale_latch_recovery_gcode` (flashforge_pa_sweep.cpp) restores PA and limits from the record
  the sweep saves in the Moonraker database before its first command (the live fields hold the
  sweep's own values by then); without one it uses `configfile.settings` for the mounted extruder.
- `get_input_shaper_config` is the only source for the shaper, and Klipper reports no live one:
  remember what was applied and answer with it until Klippy restarts.
