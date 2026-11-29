How the 1.2.0-alpha.2 changelog was merged from two drafts: (A) the code-checked draft at 24e4fd017d and (B) the draft Preston approved at 16:47. B's wording and structure were kept except where the code says otherwise. Both drafts cover origin/main at d2c7c01d8c, and nothing landed after it before the merge. Delete this file with the changelog draft at release.

| Topic | A said | B said | Kept | Code evidence |
|---|---|---|---|---|
| What per-material pressure advance needs | Helper macro pack 2.4.0 via Update Helper Macros | HelixPrint plugin 1.5.2 or later plus updated helper macros | A, with B's sentence shape. No plugin version gates it; it needs `_HELIX_MATERIAL_PA` (pack 2.4.0), a `[save_variables]` store that the macro install writes, and one extruder | `src/printer/material_z_offset.cpp#pressure_advance_ready`, `src/printer/macro_manager.cpp#parse_installed_version`, `src/printer/macro_manager.cpp#save_variables_block` |
| How per-material pressure advance turns on | Off by default, turn it on in Settings > Printing > Z Offset by Material | Off until you turn it on | Neither alone: the first Save for a material turns it on, and the setting turns it off or on | `src/printer/material_z_offset_state.cpp#save_pa`, `ui_xml/material_z_offset_overlay.xml` |
| Overnight window | Between 3 and 4 a.m. | Around 3 AM | A (03:00 for 60 minutes) | `include/system/auto_update_schedule.h` (`start_minute`, `length_minutes`) |
| Health deadline | About two and a half minutes | Not stated | A | `include/system/update_rollback.h` (`kRollbackHealthySeconds = 150`) |
| "Signed release" | Not stated | Stated | B | `src/system/update_checker.cpp#release_is_verified` |
| CC1 name | Creality CC1 | Elegoo Centauri Carbon | B | `src/system/platform_table.cpp`, `src/system/board_identity.cpp` |
| Install overnight platform list | pi, pi32, x86, K1, AD5M, U1, CC1 | Same list in the approved file | Same list | `src/system/update_rollback.cpp#kRollbackProvenPlatforms` |
| Kiln OS 1.12 | Full identity sent, link, vendor and name read back | Leaves lane data to the firmware and refuses edits until it knows who writes | Both: both are true | `src/printer/ams_backend_ad5x_ifs.cpp#apply_lane_writer_status`, the BUSY refusal in the user-edit path; commit 96bf61acbf |
| AFC metadata lookup | Goes to history | Goes to the notification list | "notification history" | `src/printer/error_wording.cpp` (Quiet severity); commit 5c59350977 |
| Flow type off the U1 | What you set | Unknown until you set it | B, with A's U1 clause | commit 69aedd8b85 |
| Hang reports | Classified apart from an app hang | No longer reported as a hang | A: suspension and host low memory are their own causes, not dropped | commits 5b8c940d3b, 16f74126b5, 062f8e84ec |
| K-Touch sleep | Shared sleep controller, ramp from off, touchless unit stays lit | Display timeouts, a wake tap presses nothing | Both | commits 7842784403, ef739a79b8, 97b35297a2 |
| Upgrade notes | Calibration results and plugin 1.5.2 bullets | Neither | Added both from A | `moonraker-plugin/helix_print.py` (`PLUGIN_VERSION`); commit c9be29f68b |
| Section placement | Print Status small and ultrawide under Changed | Under Fixed | B | none needed |

Items only A had and kept (user-visible): VRTX mock persona, tuner temperature from the loaded spool, Toolhead screen path and change confirmation, Dock tool default layout and notice, preset tap and hold, 7 px bars, Polish date and clock details, multiACE unit table (#1660), AD5X IFS bed temperature, home layout port, Analog Clock whole minutes, `.gcode.3mf` "Unable to open file", reinstall-loop details. Items only B had and kept: navigation bar icons, duplicate fault notices, watchdog, USB automount, breadcrumbs, #2211 sound, #2037 wake, QIDI legacy resume, Guppy init.
