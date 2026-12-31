# Z-Offset Persistence

**Where the authoritative z-offset lives, when that is not Klipper's live one, and
how to add a firmware.**

Module: `include/z_offset_persistence.h` + `src/printer/z_offset_persistence.cpp`.
Tests: `tests/unit/test_z_offset_persistence.cpp`.

---

## The problem

On most printers the z-offset the next print will apply **is** Klipper's live
`gcode_move.homing_origin[2]`, so reading that subject is the whole story.

Some firmware instead keeps the authoritative value in its own storage and only
pushes it into `gcode_move` for the duration of a print, clearing the live offset in
its `END_PRINT` / `CANCEL_PRINT` macros. On those printers `homing_origin[2]` reads
**0.000 whenever the printer is idle** and is an outright lie about what the next
print will use.

Two things break if you believe the live value there:

1. **Display.** The Z-Offset row shows 0.000 while a real offset is stored.
2. **Adjustment.** A relative `SET_GCODE_OFFSET Z_ADJUST=` resolves against
   `homing_origin`, so an idle nudge lands on just the delta - and firmware that
   persists on every `SET_GCODE_OFFSET` then stores that, **discarding the user's
   real offset**. This is silent data loss, not a display glitch.

Reported against ZMOD on the FlashForge AD5M / AD5X.

QIDI's stock firmware is the opposite case with the same danger: its PRINT_END
stores the live offset and leaves it standing, so after a print the live offset
is non-zero and looks unsaved. Folding it into the probe makes the next
PRINT_START apply it twice (prestonbrown/helixscreen#2234).

---

## The abstraction

Generic code never names a firmware (root `CLAUDE.md` § "Vendor Knowledge Stays
Behind an Abstraction"). The core capability questions are these four:

| Question | Asked by | Answer for a plain printer |
|----------|----------|----------------------------|
| `required_status_objects(hw)` | `MoonrakerDiscoverySequence::build_subscription_objects()` | empty |
| `read_persisted_offset_microns(status)` | `PrinterMotionState::update_from_status()` | `nullopt` |
| `persistence_enable_gcode(hw)` | `src/application/discovery_steps_core.cpp#zoffset_persistence_step` | empty string |
| `status_refutes_persistence(hw, status)` | `PrinterState::update_from_status()` | `false` |

The enable command is gated by `claim_persistence_enable()`. It goes out once per
printer, recorded in config as `zoffset_persistence_enable_sent`, and not while a print
is active or when the firmware reports the setting already on. A failed send gives the
claim back (`release_persistence_enable()`).

### Subjects

| Subject | Meaning |
|---------|---------|
| `gcode_z_offset` | Klipper's live offset, microns. Unchanged, always parsed |
| `persisted_z_offset` | Firmware-stored offset, microns |
| `persisted_z_offset_valid` | 1 once a stored offset has been reported. Separate because **0 microns is a legitimate stored value** and cannot double as "nothing stored" |

`PrinterState::get_persisted_z_offset_microns()` folds the pair into
`std::optional<int>` for the display/adjust helpers.

### Choosing what to show and what to send

Both rules are pure functions in `helix::zoffset` (`include/z_offset_utils.h`),
unit-tested in `tests/unit/test_z_offset_helpers.cpp`:

- `displayed_z_offset_microns(live, persisted, print_active, per_head)` - live during a
  print (baby steps land there first), where the firmware applies each head's offset at
  pickup, or when nothing is stored; persisted otherwise.
- `build_z_adjust_gcode(base, live, delta, all_homed, per_head)` - relative `Z_ADJUST=` when
  the base **is** the live offset, absolute `Z=` when it is not.

The UI calls `displayed_z_offset_microns(PrinterState&)` so the rule lives in one
place. **The base you adjust from must be the value you displayed** - that
equivalence is what makes the absolute form correct.

---

## Latch conservatively, relax only on proof

The two ways detection can be wrong are **not** symmetric, and the whole shape of
the module follows from that.

| Mistake | Cost |
|---------|------|
| **Over-match** - a printer that does not persist is treated as if it does | the Save Z Offset button is hidden. Annoying, recoverable, no hardware risk |
| **Under-match** - a printer that does persist is treated as if it does not | `Z_OFFSET_APPLY_PROBE` folds the gcode offset into the probe, `SAVE_CONFIG` restarts Klipper, the firmware re-applies the same offset on top. The probe value grows by the full offset on every save cycle - observed 0.060 → 2.515mm over five cycles, **ending nozzle-on-bed** (prestonbrown/helixscreen#1401) |

So detection **latches immediately**: the moment a row matches, discovery calls
`PrinterState::set_z_offset_external_persistence()` and the strategy becomes
`FIRMWARE_MANAGED`. There is deliberately no "detect provisionally, confirm
later" window - that window is the dangerous direction.

**Scanning probes still calibrate.** A Cartographer, Beacon or `probe_eddy_current`
calibration is the probe's own paper test and sweep, which ACCEPT stages and
`SAVE_CONFIG` alone keeps; it never folds the gcode offset into the probe. So the
Z-offset panel runs that calibration under PROBE_CALIBRATE's sequence even on a
`FIRMWARE_MANAGED` printer (`zoffset_cal::run_strategy()`, #1994). Baby-step saves
and every other probe keep `FIRMWARE_MANAGED`.

Most rows detect on a macro that belongs to exactly one firmware, so the match
cannot be wrong. The Helper-Script row cannot: it keys on the **wrapper** object,
which proves something shadows `SET_GCODE_OFFSET` but not that the shadow stores
anything - wrapping the command for logging, clamping, or per-tool offsets is a
standard Voron / Klippain / toolchanger pattern, and such a wrapper persists
nothing.

Rows like that carry a **refutation**: a predicate over a status frame that
proves the row's storage is *absent*. `PrinterState::update_from_status()` asks
`status_refutes_persistence(hw, status)` and, when it fires, calls
`clear_z_offset_external_persistence()` - the same release path rediscovery uses
when a module has been uninstalled. Gated on the latch flag, so it fires once per
latch rather than re-deciding on every frame.

The bar for a refutation is **positive evidence of absence**, never a missing
value:

- Helper-Script refutes on a `save_variables.variables` object that arrived
  *complete* and carries no `zoffset` key at all. The module `SAVE_VARIABLE`s it
  on every wrapped call and reads it back at boot, so its total absence means the
  module is not installed.
- `zoffset` present but seeded as `{'z': None}` is the module **installed and not
  yet used**. The reader correctly calls that "nothing stored yet"; the refutation
  must not, because the boot gcode will still re-apply whatever lands there. This
  is the boundary that keeps the relaxation off the damaging side.
- A frame that does not carry `save_variables`, or carries it without its
  `variables` member, is *no news* - never a refutation (same rule as the reader,
  below).

**Known gap.** A benign wrapper on a printer with no `[save_variables]` section
at all never produces a refuting frame, so the over-match stands there. That is
the annoying direction, by design.

---

## Delta-only status objects

The storing object is typically delta-only: Moonraker re-sends it when it changes,
not every frame. So `read_persisted_offset_microns()` returning `nullopt` means
**"no news"**, never "cleared". `PrinterMotionState` only assigns when a frame
actually carries a value; blanking on absence would wipe the reading on the very
next `gcode_move` frame.

---

## Adding a firmware

One row in the `providers()` table in `src/printer/z_offset_persistence.cpp`. No
call site changes:

```cpp
{"ZMOD",     &detect_zmod,     {"save_variables"}, "SAVE_ZMOD_DATA LOAD_ZOFFSET=1",
 "SET_GCODE_VARIABLE MACRO=_TEST_POINT VARIABLE=temp_z_offset VALUE=0", &read_zmod, nullptr},
{"Forge-X",  &detect_forge_x,  {"mod_params"},     "SET_MOD PARAM=\"load_zoffset\" VALUE=1",
 nullptr, &read_forge_x, nullptr},
{"QIDI", &detect_qidi, {"save_variables"}, nullptr, nullptr, &read_qidi, nullptr,
 &refuted_qidi, nullptr, "SAVE_ZOFFSET", 500},
{"Helper-Script", &detect_helper_script, {"save_variables"}, nullptr, nullptr,
 &read_helper_script, nullptr, &refuted_helper_script, nullptr, nullptr},
//  name  detection  status objects  enable gcode  stale-delta clear  reader
//  enabled-flag reader  refutation  per-head  idle store  idle store limit
```

(The ZMOD and Forge-X rows above are abbreviated; the table in the source carries
every field.)

- **detection** - a predicate over the discovered objects: `PrinterDiscovery::has_macro()`
  (case-insensitive, exact) for ZMOD, QIDI and Helper-Script, `has_mod_params()` for
  Forge-X. ZMOD needs both `SAVE_ZMOD_DATA` and `_TEST_POINT`. The
  Helper-Script row keys on the WRAPPER object: Klipper lists a builtin command
  as a `gcode_macro` object only where a macro shadows it (which requires
  `rename_existing`), so `SET_GCODE_OFFSET` present in objects/list IS "a
  renaming wrapper is installed" - the renamed original is a bare command,
  never an object.
- **row order** - match priority. A box exposing two firmwares' signatures resolves to
  the first row; ZMOD stays first.
- **reader** - pulls microns out of a status frame; must return `nullopt` for any
  frame that does not carry the value, and must tolerate the firmware's
  not-yet-set placeholder. Round rather than truncate: stored values accumulate
  relative deltas, so a nominal `-0.150` arrives as `-0.1499999`.
- **idle store** - `nullptr` unless the firmware stores the offset only at
  print end. Then `idle_store_gcode()` returns the firmware's own save command.
  `firmware_managed_offset_gcode()` appends it to an idle calibration result.
  `adjust()` sends it once idle taps settle (`kIdleStoreSettleMs`, one
  `LvglTimerGuard` restarted by each tap), so a run of taps is one write of the
  firmware's variables file; the command stores the live offset when it runs. A
  print start cancels the pending store, and the timer re-checks `print_active`
  when it fires, because mid-start the live offset is the start macro's and
  storing it would overwrite the stored value. The timer also records the live
  offset the taps left and stores only if Klipper is ready and the live offset
  still equals it: a restart in the window resets the live offset to 0.
  `adjust()` and the calibration accept send the store only when the stored
  value is known: from an unknown base it would store the bare delta, and a
  printer that has reported none may share the macro names without the store.
- **calibration reset** - for the same rows, `calibration_reset_gcode()` is
  `SET_GCODE_OFFSET Z=0 MOVE=0`, sent before the manual calibration's approach
  (as QIDI's own M4029 does). PRINT_END leaves the print's offset applied, and
  the accept is an absolute `SET_GCODE_OFFSET Z=`, so a paper test on top of it
  would store a result off by that leftover. Empty for rows whose
  `SET_GCODE_OFFSET` stores, where a zero would overwrite the stored offset.
- **idle store limit** - `std::nullopt` unless the store silently skips some
  offsets. QIDI's `save_zoffset` stores only `homing_origin.z < 0.5`, so the row
  carries 500 microns (`idle_store_limit_microns()`). An idle adjustment at or
  past it is still sent, so the nozzle moves for the session, but the persisted
  reading stays the value the firmware holds, no store is scheduled, and the
  user gets the existing "{} cannot be stored on this printer." warning.
- **refutation** - `nullptr` unless the detection is ambiguous. When present,
  it must answer `true` only on positive evidence that the row's storage is
  absent, and `false` for every "no news" frame and for the firmware's own
  not-yet-used placeholder. See § "Latch conservatively, relax only on proof" -
  a refutation that fires too eagerly re-enables a save path that damages
  hardware.

`read_persisted_offset_microns()` dispatches **by schema**, not by detected
firmware, because it runs on the status path where no `PrinterDiscovery` is in
hand. Keep each reader's key path distinctive enough to identify itself.

---

## ZMOD specifics

See `docs/devel/printers/FLASHFORGE_AD5X_SUPPORT.md` § "ZMOD z-offset storage" for
the macro-level detail: `SET_GCODE_OFFSET` override, `LOAD_GCODE_OFFSET` at
`START_PRINT`, the `load_zoffset` gate, and the separate native-screen offset that
`LOAD_ZOFFSET_NATIVE` copies (which HelixScreen does not call).

---

## Forge-X specifics

Forge-X - the FlashForge Adventurer 5M / Pro firmware mod (DrA1ex/ff5m), never the
AD5X - is the second row. Its klippy plugin (`mod_params`) keeps parameters in its
own INI store (`/opt/config/mod_data/variables.cfg`), **not** klipper's
`save_variables`, and mirrors them into the `mod_params` status object.

- **Detection:** the `mod_params` object in `objects/list`. The plugin registers
  `SET_MOD`, `GET_MOD`, `SET_MOD_PARAM` and `GET_MOD_PARAM` as plain commands, so no
  `gcode_macro SET_MOD` object ever appears; an AD5M on Forge-X 1.4.1 lists
  `mod_params`, a few `gcode_macro *_MOD` macros, and the mod's
  `gcode_macro SET_GCODE_OFFSET` wrapper. That wrapper is why this row sits above
  Helper-Script. The mod's migration path removes `SAVE_ZMOD_DATA`, so it cannot trip
  the ZMOD row; ZMOD nonetheless stays first in the table.

  **Presence comes from `objects/list`, never from a query.** Rig-observed on ZMOD
  1.7.2: this Moonraker build answers `objects/query` with success and an empty status
  for an object it does not have (`mod_params`, `zmod_ifs` and `zmod_color` all
  "answer" despite being absent from `objects/list`). `PrinterDiscovery` reads
  `objects/list`, so its `has_mod_params()` is the presence check. Even a stray empty
  frame stays harmless: `mod_params` is only subscribed when this row is the match, and
  the reader returns `nullopt` for an object without `variables`. The mods share
  lineage (ZMOD keeps its own flat param dict, `load_zoffset`, `fix_e0011` and so on,
  inside klipper `save_variables`), so a key name is never proof of which mod a
  printer runs.
- **Read:** `mod_params.variables.z_offset`, a float in mm - the same accumulate-
  and-round-to-microns treatment as ZMOD, for the same reason.
- **Write:** its `SET_GCODE_OFFSET` override auto-persists every `Z=` write, so
  saving needs no gcode from us.
- **Enable:** `SET_MOD PARAM="load_zoffset" VALUE=1` - the semantic equivalent of
  ZMOD's `SAVE_ZMOD_DATA LOAD_ZOFFSET=1`: make print start apply the stored offset.

---

## QIDI specifics

QIDI's stock firmware (Q2, Plus4, Q1 Pro; configs in the QIDITECH repositories)
keeps the offset as a flat `z_offset` in klipper's `save_variables`:

- **PRINT_START** zeroes the live offset, homes, probes, and finally runs
  `set_zoffset`: `SET_GCODE_OFFSET Z={stored} MOVE=0`, absolute.
- **PRINT_END** and **CANCEL_PRINT** run `save_zoffset`, which stores
  `homing_origin.z` when it is below 0.5. PRINT_END leaves the live offset
  standing; CANCEL_PRINT zeroes it afterwards.
- Nothing wraps `SET_GCODE_OFFSET`, so an idle adjustment reaches only the live
  offset, and the next PRINT_START replaces it with the stored value. The row's
  idle store (`SAVE_ZOFFSET`) stores it the way PRINT_END would, once the taps
  settle, and its store limit (500 microns) mirrors the macro's guard.

- **Detection:** `gcode_macro save_zoffset` and `gcode_macro set_zoffset`, both.
  The names are generic, so the row carries a refutation: a complete
  `save_variables.variables` without a `z_offset` key. QIDI ships the key in its
  default `saved_variables.cfg`.
- **Read:** `save_variables.variables.z_offset`, only beside `power_resume_z`
  (QIDI's power-loss-recovery variable). The read runs by schema on every printer
  that subscribes `save_variables`, and `z_offset` alone is a name any user macro
  might store.
- **Enable:** none; PRINT_START always applies the stored value.

---

## Whether a save is offered at all

Separate from where the offset lives, the user can withhold Z-offset saves per printer
(#1766): **Settings > Printing > Motion > Save Z-Offset Buttons**, stored by `SettingsManager` as
`z_offset/save_mode` (`include/z_offset_utils.h#SaveMode`: 0 Auto, 1 Show, 2 Hide). The
toggle writes Show or Hide; nothing writes Auto back.

`helix::zoffset::save_enabled(SaveMode, per_tool_z_offsets)`
(`include/z_offset_utils.h#"constexpr bool save_enabled(SaveMode mode, bool per_tool_z_offsets)"`) is the one decision. Auto turns saving off where
`ToolState`'s `per_tool_z_supported` is 1, because a machine-wide save folds the live offset
into the probe or endstop underneath every tool's offset at once. Every consumer reads the
result, never the setting:

| Consumer | Effect when off |
|----------|-----------------|
| `save_available(SaveAvailability)` | false, so `z_offset_save_available` hides the header, Controls and home-widget saves |
| `z_offset_save_enabled` subject | 0; the Motion toggle shows it, and the calibration panel's "not saved" note binds to it |
| `saves_global(SaveAvailability)` | false, so the tool-offset save writes per-tool offsets and leaves the machine-wide babystep alone; when that save still restarts Klipper, `save_dirty_offsets()` re-applies the unsaved live offset once Klipper is READY |
| `ZOffsetCalibrationPanel::send_accept()` | sends `ACCEPT` without `SAVE_CONFIG`; Klipper holds the result until the next config save |
| `resolve_z_offset_tune_hint(..., save_enabled)` | a printer that would show `SAVE_ON_CONTROLS` shows `TEMPORARY` (or `TEMPORARY_TOOL_CHANGE`) instead, so Print Tune never points at a Save button that is not there |

The publisher in `src/ui/calibration/z_offset_utils.cpp` observes the setting and `per_tool_z_supported`
and hands the answer to `PrinterProfileState::set_z_offset_save_enabled()` for the tune hint.
`FIRMWARE_MANAGED` printers ignore the setting: the firmware persists the offset, so there is
no save to withhold, and the Motion row is hidden while `z_offset_can_save` is 0.

### Filament workflows

No Save goes out from a filament workflow (prestonbrown/helixscreen#2234):

- **The header's Save is left out of filament screens.** `header_bar` shows its
  icon-only green check from `z_offset_save_subject` (default
  `z_offset_save_available`, forwarded by `overlay_panel`). Every filament screen
  with a header (the lane editor, device operations, humidity, the spool wizard,
  Spoolman, cold pull, CFS chute calibration), and the shared screens a
  filament flow opens (the color picker, the temperature graph), passes it empty, which keeps the
  button hidden: there it sits where the screen's own confirm would, and a tap
  raises the restart confirmation. A test in
  `tests/unit/test_ams_edit_overlay_views.cpp` scans the `ams_`, `spool`,
  `cold_pull` and `cfs_` screens for the opt-out.
- **A running filament operation blocks every route.** While `AmsState`'s action
  holds the system (`ams_action_holds_system()`), `z_offset_save_motion_blocked`
  is 1, so every Save surface is disabled, and `save_dirty_offsets_shared()`
  refuses the save. A machine-wide save would restart Klipper under the load.
- **A start macro that applies per-material offsets re-applies its own offset at every
  print.** With Z Offset by Material on, the Save is that material's entry. With it off, the
  Save folds only the Z steps made in HelixScreen (the pending delta) into the probe, through
  `SET_GCODE_OFFSET Z=<delta>` then `Z_OFFSET_APPLY_PROBE`. See `docs/devel/MATERIAL_Z_OFFSET.md`.

---

## The restart confirmation

`save_dirty_offsets_shared()` (`src/ui/calibration/z_offset_utils.cpp#save_dirty_offsets_shared`)
is what every Save button calls. After the route checks (per-material, refused while a job
holds the machine, a save already in flight), it warns about a Klipper restart only when one
is coming, so the confirmation never promises a disconnect that does not happen:

- **A machine-wide offset is dirty** (`SaveAvailability::global_dirty`): always confirm. The
  probe's `z_offset` or the endstop takes effect only on a restart.
- **Only tool offsets are dirty, on a firmware that persists them without `SAVE_CONFIG`**
  (`helix::tool_offsets::persist_requires_save_config()` false): save at once, no question.
- **Only tool offsets are dirty, on a firmware that needs `SAVE_CONFIG`**: tool offsets are live
  once staged, so only what else is pending can force the restart. On Kalico, `SAVE_CONFIG
  RESTART=0` writes the config without restarting when every pending item is already live
  (`src/printer/save_config_live.cpp#restart_required`), so the answer depends on the printer.
  `SaveConfigWatch::query_restarts()` asks it, and the reply decides between the confirmation and
  a direct save. One question is out at a time: a second tap while it is pending does nothing,
  rather than stacking a second confirmation. When the reply arrives, the decision re-reads
  `global_dirty`, because a baby step made meanwhile turns the save into a machine-wide one,
  which always restarts.

---

## The saved offset beside the adjustment

Print Tune keeps Klipper's session offset as the big number, since that is what the
buttons move, and shows the config's value as muted context beside it: "Saved 1.250 mm",
or "Saved 1.250 mm, 1.230 mm after Save" once the session offset is non-zero
(prestonbrown/helixscreen#1998). `helix::zoffset::saved_offset_line()`
(`include/z_offset_utils.h`) decides it:

- **The saved value** is `PrinterState::get_configured_z_offset_microns()`: the Z probe's
  `z_offset` where the probe holds Z0 (`PrinterState::z_offset_reference_is_probe()`),
  `stepper_z.position_endstop` otherwise, both from `configfile.settings`, so what
  Klipper loaded at startup.
- **The projection** is saved minus `folded_offset_microns()`, the amount the save itself
  folds: the pending adjustment where the firmware sets part of the live offset, the
  whole live offset elsewhere. `Z_OFFSET_APPLY_PROBE` stores `z_offset - folded` and
  `Z_OFFSET_APPLY_ENDSTOP` stores `position_endstop - folded`. It moves opposite to the
  buttons, which is why it is context and not the readout. A save that would fold
  nothing reads just "Saved X mm".
- **No line** where it would mislead: a `FIRMWARE_MANAGED` printer (no manual save),
  saving turned off, Z offset by material on (a save writes the material's value, not the probe), per-tool Z offsets (a machine-wide value says nothing about the
  mounted tool), or no saved value read. A probe reading of 0 counts as not read:
  Beacon and Cartographer keep their offset in their own models, not a `z_offset` key.
- **Not read:** `configfile.save_config_pending_items`. The app's own save sends
  `SAVE_CONFIG` straight after the apply, and the restart reseeds the value, so the
  window only opens when someone applies from a console and does not save.
- The home widget keeps its caption: the line does not fit the widget's smaller rungs.

---

## Picking the calibration strategy

`resolve_z_offset_calibration_strategy()` (`include/printer_profile_state.h`) is the one
decision, a pure function unit-tested in `tests/unit/test_printer_profile_state.cpp`
(`[zoffset_strategy]`). What a save must write is whatever holds Z0:

| Printer database | stepper_z position_endstop | Probe | Kinematics | Strategy |
|---|---|---|---|---|
| names one | any | any | any | the database's |
| none | a number | any | any | `ENDSTOP` |
| none | null or absent | yes | any | `PROBE_CALIBRATE` |
| none | null or absent | no | delta, rotary_delta, deltesian, winch | `FIRMWARE_MANAGED` |
| none | null or absent | no | anything else | `ENDSTOP` |

- **A number means a Z switch.** Klipper's klippy/stepper.py reads `position_endstop` only
  when the endstop is not a probe's virtual endstop, and klippy/extras/manual_probe.py registers
  `Z_ENDSTOP_CALIBRATE` and `Z_OFFSET_APPLY_ENDSTOP` only when it is set. A stock
  Voron 2.4, a Klicky that homes Z on its switch, or an Ender with a mesh-only BLTouch
  takes Z0 from that endstop, so `Z_OFFSET_APPLY_PROBE` there would write a `z_offset`
  that moves nothing.
- **A delta has no `[stepper_z]`.** klippy/extras/manual_probe.py registers only the delta form of
  `Z_OFFSET_APPLY_ENDSTOP` there, never `Z_ENDSTOP_CALIBRATE`, so a delta without a
  probe gets `FIRMWARE_MANAGED`, whose moves and `SET_GCODE_OFFSET` every kinematics
  has. Its tune hint is temporary: stock Klipper persists no gcode offset. A delta with
  a probe gets `PROBE_CALIBRATE`, which klippy/extras/probe.py registers on any kinematics.
- **No probe and no reading yet** stays `ENDSTOP`: Klipper requires `position_endstop`
  on a switch-homed `[stepper_z]`, so the reading is only late.
- **An external persistence provider** still forces `FIRMWARE_MANAGED` on top (above).
- **The database wins where the config misleads.** A stock FlashForge Adventurer 5M or 5M Pro
  homes Z on a Z-max switch (`position_endstop` 220), so the table alone would pick
  `ENDSTOP`. Its bed mesh has no zero reference, though, so the nozzle probe sets Z0: a
  `position_endstop` written by `Z_OFFSET_APPLY_ENDSTOP` is canceled by the next
  `BED_MESH_CALIBRATE`, while the probe's `z_offset` survives it. Both AD5M rows in
  `assets/config/printer_database.json` therefore name `probe_calibrate`. ZMOD and Forge-X
  still latch `FIRMWARE_MANAGED` on top, because their `SET_GCODE_OFFSET` stores own the
  offset; the database value only decides for an AD5M with neither (Klipper Mod, or a bare
  Klipper install). The Sovol M1D rows name `firmware_managed` with
  `"z_offset_persists": false`, because its `START_PRINT` measures Z0 again at every print:
  no save is offered, the Z offset calibration is hidden, and Print Tune calls an adjustment
  temporary. The Elegoo Centauri Carbon's row pins `endstop` the other way: COSMOS homes
  Z on its switch with a zero-referenced mesh, and its own `CALIBRATE_Z_OFFSET` saves with
  `Z_OFFSET_APPLY_ENDSTOP`.

**When the inputs arrive.** Discovery reads `stepper_z.position_endstop` from the same
`configfile.settings` query as the build volume (`PrinterDiscovery::z_position_endstop()`),
so it is in the snapshot `PrinterState::set_hardware()` receives, and `set_hardware()`
re-resolves a type set before it (the saved type at startup). The safety-limits fetch
reads the same key after discovery completes and calls
`PrinterState::set_z_position_endstop_known()`, which re-resolves if the answer differs.

---

## Related

- A Z offset per material, applied by the start macro and saved per material, is
  [MATERIAL_Z_OFFSET.md](MATERIAL_Z_OFFSET.md). It never matches a printer a provider here
  matches.
- `z_offset_calibration_strategy` in the printer database (`docs/devel/PRINTER_MANAGER.md`)
  is a **different** axis: it selects the *calibration* command sequence and whether
  a Save button is offered. A printer can be `firmware_managed` there without having
  a persistence provider here.
- What Print Tune tells the user is a third answer, `ZOffsetTuneHint`
  (`src/printer/printer_profile_state.cpp#resolve_z_offset_tune_hint`). It claims
  "auto-saved by firmware" only for a `firmware_managed` printer whose firmware
  persists the offset: a latched provider here, or a database row that does not set
  `"z_offset_persists": false`. The Snapmaker U1 sets it, because its firmware keeps
  a babystep only until the next tool change or the end of the print. Its row also
  sets `"z_offset_save": "probe"`, a save target for a firmware-managed printer
  (`resolve_z_offset_save_strategy()`): the save strategy, not the calibration one,
  decides the Save step and the hint, and on a printer that re-applies each head's
  offset at pickup a Save folds only the adjustment
  (`docs/devel/printers/SNAPMAKER_U1_SUPPORT.md`).
