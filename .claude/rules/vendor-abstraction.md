---
paths:
  - "src/**/*"
  - "include/**/*"
---
# Vendor Knowledge Stays Behind an Abstraction

**A vendor, firmware, or mod name may appear in ONE module per capability. Generic code
asks that module a capability question and never names the vendor.**

Generic code is anything whose job is not "support vendor X": `PrinterState` and its
sub-states, the discovery/subscription builder, `Application` startup, panels, widgets,
formatters. When one of those grows an `if (zmod) … else if (creality) …`, the vendor
matrix is spread across every layer and the next firmware means editing all of them.

| ❌ WRONG | ✅ CORRECT |
|----------|-----------|
| `zmod::parse_persisted_z_offset(status)` in `PrinterMotionState::update_from_status` | `zoffset::read_persisted_offset_microns(status)` - the module owns which firmwares and which schema |
| `if (hw.has_macro("SAVE_ZMOD_DATA")) subs["save_variables"] = nullptr;` in the subscription builder | `for (auto& o : zoffset::required_status_objects(hw)) subs[o] = nullptr;` |
| `api->execute_gcode("SAVE_ZMOD_DATA LOAD_ZOFFSET=1")` in `Application` | `zoffset::persistence_enable_gcode(hw)` - empty string when the printer needs none |

**The test: adding a second firmware with the same capability must touch exactly one
file.** If it would touch the status parser *and* the subscription builder *and*
startup, the abstraction is missing. Model it as a provider table keyed on a detection
predicate, with the capability questions as free functions over it:
`include/z_offset_persistence.h` + `src/printer/z_offset_persistence.cpp` is the
reference shape (~40 lines of table, three questions: what to subscribe, how to read it,
how to enable it).

**Naming follows the same rule.** Subjects, accessors and headers name the *capability*
(`persisted_z_offset`, `firmware_persists_z_offset`), never the vendor
(`zmod_z_offset`). A vendor-named symbol reachable from generic code is the smell even
when the call site looks clean.

Existing vendor dispatch that already lives behind an interface is the pattern working:
`helix::board` (`include/board_identity.h`: one enum and one row per printer board; generic code
asks `board::current_info()`), `AmsBackend*` (one class per filament system, `AmsState` never names one),
`ZOffsetCalibrationStrategy`, `PrinterDetector` capability lookups. Provider tables in the
`zoffset` shape, one row per firmware: `kMacroProfiles` (`src/printer/filament_macro_profiles.cpp`:
what stock load/unload macros do, guided-load wizards), `plr_backend` (power-loss recovery) and
`pause_descriptor` (structured pause cause), `nozzle_size` (`src/printer/nozzle_size.cpp`: per-head nozzle capability, one row per way a size changes), `calibration_routines` (`src/printer/calibration_routines.cpp`: one provider per firmware, one row per calibration routine it runs, as data ScriptedStep runs), `stepper_resonance_cal` (`src/printer/stepper_resonance_calibration.cpp`: one row per firmware's way of running the motor resonance or phase-stepping calibration, with its detection and command), `helix::faultpath` (`include/fault_path_position.h`), `install_provenance` (`src/update/install_provenance.cpp`: one row per host firmware mod an install can sit on, with the markers or probe that find it), `helix::light_hold` (`src/led/light_hold.cpp`: one row per firmware that switches the light off on its own, with how to hold it on and read its idle timer), `toolchanger_addon` (`src/printer/toolchanger_addon.cpp`: one Provider per tool changer's add-on hardware or changer firmware, with its status objects, swap commands and console dialects), `helix::load_cell` (`src/printer/load_cell_providers.cpp`: one row per firmware that calibrates a load cell, with its status object and its `LoadCellSession`), `helix::firmware_activity` (`src/printer/firmware_activity.cpp`: one row per firmware that reports a machine state outside a print, mapping each value to a banner label and whether it holds motion), `helix::tool_heaters` (`src/printer/tool_heaters.cpp`: one row per machine whose tools share an extruder and heat with heaters of their own, with each tool's heater and fan), `helix::motion_envelope` (`src/api/motion_envelope.cpp`: one row per firmware that guards a service zone past the print area and reports the print-area limit), `helix::fwupdate` (`src/update/firmware_update.cpp`: one row per firmware's update mechanism, image rule, apply plan and check source), `helix::standalone_dryer` (`src/printer/standalone_dryer_providers.cpp`: one row per dryer HelixScreen reads natively from Klipper status, with its subscription, status mapping and commands), `helix::spool_tags` (`src/printer/spool_tag_providers.cpp`: one row per spool tag reader HelixScreen talks to natively, with its status object, endpoints and lease client id), `helix::maker_settings` (`src/settings/maker_settings.cpp`: one row per maker whose firmware has settings of its own on the machine HelixScreen runs on, with how to recognize it and each setting's read, apply, refusal and confirmation; Settings > System draws them), `helix::lane_writer` (`src/printer/firmware_lane_writer.cpp`: one row per firmware that writes `lane_data` itself from some version, and its edit command's identity parameters),
`detection_source_table` (detection sources), `kAmsTypeTraits` (`include/ams_types.h`: per-`AmsType`
names, telemetry slug, expected-hardware entry, buffer rows), `kBackendRows`
(`src/printer/ams_backend.cpp`: one row per filament backend's construction, status objects and classification), `klipper_error_table` rows (per-code
severity and recovery), `helix::faultcodes` (`src/printer/firmware_fault_codes.cpp`: one row per
firmware that reports coded faults), `error_wording` row sets (`src/printer/error_wording.cpp`: one
row set per firmware that adds its own prose errors), and the `register_builtin_guided_device_flows()` registrar table.
Follow those.

Genuinely unavoidable vendor branch in generic code? Annotate it: `// VENDOR_OK: <reason>`.
`scripts/check_vendor_branches.py --list` shows every site; the vendor-branches design ratchet
(`scripts/design_ratchets.py`) names each new one at commit and at the gate. A warning is not
permission: ask the owning module instead.
