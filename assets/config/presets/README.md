# Printer Presets

Platform-specific default configurations for known-hardware builds.

## How Presets Work

For the `ad5m`, `cc1`, `k2` and `snapmaker-u1` packages, a preset is baked in as `config/settings.json`, named per platform by `REL_PRESET` in `mk/cross.mk`. Other presets are applied by detection.

- **Fresh installs**: Preset is used, abbreviated wizard runs (language + telemetry only)
- **Upgrades**: Existing `settings.json` is preserved (backup/restore in installer)

The preset sets `wizard_completed: false` so the abbreviated wizard runs on first boot. The `preset` field triggers **preset mode**, which skips all hardware configuration steps since the answers are already known.

The tarball is only one of the two ways a preset gets applied. The other is detection: `PrinterDetector` reads the `preset` field off the matched `printer_database.json` entry, so a preset that no database entry names is unreachable by every install route except its own factory tarball. **Every preset file must be named by a `"preset": "<name>"` key on some `printer_database.json` entry**, with two exceptions — `<base>_zmod.json` and `<base>_opencreator.json` firmware variants, which `apply_preset_with_variants()` derives from the base preset's name at runtime, and reference configs that carry no `preset` key of their own. `tests/unit/test_preset_database_links.cpp` enforces this in both directions.

## Available Presets

| File | Platform | Notes |
|------|----------|-------|
| `ad5m.json` | Flashforge Adventurer 5M / 5M Pro | Touch calibration, hardware mappings, ForgeX macros |
| `ad5m_pro.json` | Flashforge Adventurer 5M Pro | As `ad5m.json`, plus the Pro's LED. Applied by detection |
| `ad5m_forgex.json`, `ad5m_pro_forgex.json` | AD5M / 5M Pro on Forge-X | Separate database entries, applied by detection |
| `ad5m_zmod.json`, `ad5m_pro_zmod.json` | AD5M / 5M Pro on Z-Mod | Firmware variants of `ad5m.json` / `ad5m_pro.json`, picked when Z-Mod's objects are present |
| `ad5x.json` | Flashforge Adventurer 5X | Same hardware as AD5M, different display settings |
| `k1.json`, `k1c.json` | Creality K1 series, K1C | Applied by detection |
| `k2.json` | Creality K2 series | Baked into the `k2` package. Display rotated 270 |
| `hi.json` | Creality Hi | Applied by detection |
| `snapmaker_u1.json` | Snapmaker U1 | Baked into the `snapmaker-u1` package |
| `sovol_sv06_ace.json` | Sovol SV06 ACE | Applied by detection. Turns animations off |
| `creator5.json` | FlashForge Creator 5 | Applied by detection (no tarball bake). 4-head tool changer, no chamber heater, rotate 90 |
| `creator5_pro.json` | FlashForge Creator 5 Pro | Applied by detection (no tarball bake). 4-head tool changer, chamber heater, rotate 90 |
| `creator5_opencreator.json`, `creator5_pro_opencreator.json` | Creator 5 / 5 Pro on OpenCreator | Firmware variants, picked when `creator5_toolchanger` is present. No filament sensors (AFC owns its `extruder<N>_tool_start` switches and raises runout itself), chamber heater fan `heater_fan_throttled chamber_heat_fan`, Park Tool runs `DOCK_EXISTING_TOOL` |
| `wondermaker_zr_ultra_s.json` | WonderMaker ZR Ultra-S | Applied by detection (no tarball bake). 4-head tool changer, chamber heater. The four toolhead switches `filament0..3` are the runout sensors; the hub's tension switches `path_0..3` are listed with no role (their tangle pause is the firmware's); dock switches `docked0..3` and the lock sensors `sensor_a`/`sensor_b` off. No Load/Unload default macros: the stock `LOAD_FILAMENT`/`UNLOAD_FILAMENT` do not mount the head (the tool-changer row offers per-head Load/Unload where the config declares that they do) |
| `wondermaker_zr_ultra.json` | WonderMaker ZR Ultra | Applied by detection (no tarball bake). The open-frame ZR Ultra-S: the same tool changer, switches and macros as `wondermaker_zr_ultra_s.json`, without the heated chamber (heater, its temperature reading and heater fans) and the air filter fan |
| `sovol_m1d.json` | Sovol M1D Essential | Applied by detection (no tarball bake). Fixed head plus six docked nozzles. Chamber light `output_pin main_led`; the T0 head switch is the only runout sensor (the feeder's sensors are listed with no role: its runout and clog pause is the firmware's). No Load/Unload macros: the stock config has none. Read from the stock configuration, not from a printer |
| `sovol_m1d_advanced.json` | Sovol M1D Advanced | Applied by detection (no tarball bake). As `sovol_m1d.json`, plus the chamber heater `heater_generic chamber_temp`. Read from the stock configuration, not from a printer |
| `cc1.json` | Elegoo Centauri Carbon (COSMOS firmware) | Factory white-balance calibration (per-channel panel gain), hardware mappings, load-cell probe, Moonraker on port 80 |
| `cc2.json` | Elegoo Centauri Carbon 2 (COSMOS firmware) | Ships in the Centauri Carbon package; the installer puts it in place of `cc1.json` on a first install when the device tree names a Centauri Carbon 2 (`scripts/lib/installer/release.sh#select_board_preset`), and detection applies it otherwise. No white balance: nobody has measured this panel. Read from COSMOS's configuration, not from a printer |
| `flsun_t1.json` | FLSUN T1 Pro (stock FLSUN OS) | Network-detected. Hardware mappings, Bed Level quick button on FLSUN's `BED_LEVEL_1`, enclosure light as an on/off macro device (`F106 S1` / `F106 S0`) |
| `artillery-m1-pro.json` | Artillery M1 Pro | Network-detected. Touch calibration, hardware mappings, sound disabled (CPU overload) |
| `voron-v2-afc.json` | Voron V2 with AFC | Reference config, not auto-baked. Carries no `preset` key and is deliberately unlinked: its 15-sensor BoxTurtle filament block and machine-specific snapshot describe one rig, not the Voron 2.4 model |
| `qidi_q2.json` | Qidi Q2 | Network-detected (applied by the wizard, not baked). Stock hardware mappings; QIDI Box handled by the QIDI Box backend |
| `qidi_max4.json` | Qidi Max 4 | Network-detected. Stock hardware mappings from the default/optimized Max 4 config repos; QIDI Box handled by the QIDI Box backend |
| `qidi_plus5.json` | Qidi Plus 5 | Network-detected. Same board as the Q2 and Max 4, with stock hardware mappings plus display rotation (the panel is 480x800 portrait mounted sideways, so rotate 90). QIDI Box handled by the QIDI Box backend |
| `anycubic_kobra_2_pro.json` | Anycubic Kobra 2 Pro (Rinkhals) | Network-detected. Conservative: heaters/sensors only — fan/LED/filament-sensor object names unverified (no on-device build yet) |
| `anycubic_kobra_3.json` | Anycubic Kobra 3 / Kobra 3 V2 (Rinkhals) | Network-detected. Shared by both (identical hardware). ACE handled by AMS backend, not this preset |
| `anycubic_kobra_3_max.json` | Anycubic Kobra 3 Max (Rinkhals) | Network-detected. Conservative mappings; dual-Y + ACE printer |
| `anycubic_kobra_s1.json` | Anycubic Kobra S1 (Rinkhals) | Network-detected. Enclosed CoreXY; conservative mappings |
| `anycubic_kobra_s1_max.json` | Anycubic Kobra S1 Max (Rinkhals) | Network-detected. Heated chamber present but object name unverified — not mapped yet |

> **Anycubic/Rinkhals presets are intentionally minimal.** [Rinkhals](https://github.com/rinkhals-community/Rinkhals) overlays real Klipper+Moonraker on the Kobra series, so these printers are network-detected (no on-device HelixScreen build exists for the Rockchip RV1106 host). The presets map only the universal `heater_bed`/`extruder` objects plus a `cooldown` macro; fan, LED, heated-chamber, and ACE/filament-tracker object names need confirmation against a live Rinkhals device before they can be added (otherwise they would raise false missing-hardware warnings). The setup wizard still configures anything the preset omits.

## What's in a Preset

Presets contain only basic hardware configuration:

- **`preset`** - Platform identifier, triggers abbreviated wizard mode
- **`wizard_completed: false`** - Ensures abbreviated wizard runs on first boot
- **Touch calibration** (`input.calibration`) - Hardware-specific touch matrix
- **Display quirks** (`display.*`) - Platform-specific display driver settings
- **Hardware mappings** (`printer.heaters`, `fans`, `leds`, `filament_sensors`) - Klipper object names
- **Default macros** (`printer.default_macros`) - Platform-specific G-code macros

What's NOT in presets:

- **`printer.moonraker_host` / `moonraker_port` / `moonraker_api_key`** - Deployment-specific connection settings, set by the Connection wizard step. Presets must NEVER carry these: `apply_preset_file()` merges preset content over the active printer, so a hardcoded host would clobber the user's entered IP (e.g. silently reverting a real LAN IP to `127.0.0.1`). The preset apply explicitly strips these keys.
- `printer.type` - Auto-detected from Klipper hardware fingerprints
- `hardware` - The hardware inventory is the printer's own record: setup accepts what discovery reports, and Hardware Health holds the user's answers
- `dark_mode`, `brightness`, `language` - User preferences, changeable in Settings

## Creating New Presets

1. Run through the setup wizard on the target hardware
2. Copy the generated `settings.json`
3. Add `"preset": "<platform>"` field
4. Set `"wizard_completed": false`
5. Remove `printer.type` and the `hardware` block
6. Remove user preferences (`dark_mode`, `language`, etc.)
7. Remove sensitive data (API keys)
8. Save as `assets/config/presets/<platform>.json`
9. Name it with a `"preset"` key on a `printer_database.json` entry. To also bake it into a package, add a `REL_PRESET.<platform>` line in `mk/cross.mk`.
