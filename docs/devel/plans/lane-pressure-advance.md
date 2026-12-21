# Per-lane pressure advance

Status: design, awaiting go. Base `feature/gauge-pa` d685e76798 (pa_result_store, gauge PA
Save to Spool, lane-menu Calibrate PA). Branch `feature/lane-pa`. Commit 12 deletes this file;
commit 13 (registry) is a later series and carries §2b with it.

Fixed by Preston (2026-12-21):
- A lane carries a pressure-advance K.
- A calibration result saves to the lane AND to Spoolman (`helix::pa::save_to_filament`, filament
  extra `pressure_advance`).
- On activation: the lane's K, else the Spoolman filament's K, else the per-material default.
- printer.cfg "Save to Config" stays only as the all-filament default, and says so.
- G-code always overrides: a `SET_PRESSURE_ADVANCE` anywhere in the print file wins for the whole
  job (§4b).
- On a file that does not set PA, each lane's K applies at every change mid-print, inside
  Klipper (§4b).

## 0. What exists today

| Piece | Where | Note |
|---|---|---|
| Spoolman K | `include/spoolman_types.h#kSpoolmanPaExtraKey`, `SpoolInfo::pressure_advance`, `src/api/moonraker_spoolman_api.cpp` | filament-level, no nozzle |
| Apply on activation | `src/printer/spoolman_active_spool_sync.cpp#apply_saved_pressure_advance` + `src/printer/pa_tuning.cpp#should_auto_apply_on_activation` | only on Moonraker's `notify_active_spool_set`, never on the startup sync, never printing / nonlinear / tag reader owns |
| Material default | `assets/config/helix_macros.cfg` `_HELIX_MATERIAL_PA`, called from `HELIX_MATERIAL_OFFSET` in PRINT_START; written by `MaterialZOffsetState::save_pa` (`include/material_pa.h`) | printer-side, single-extruder only. When enabled it sends the material entry **or the config's values** at every print start, so today it already overwrites a K the Spoolman path applied before the print |
| Config default | `settings_apply::rules::pressure_advance` / `nonlinear_pressure_advance` | Save to Config buttons |
| Lane record | `lane_data` (or an extras namespace on AFC / Happy Hare / IFS-with-writer), `FilamentSlotOverride`, `to_lane_data_record` / `from_lane_data_record`, `extras_only` | `docs/devel/FILAMENT_SLOT_METADATA.md` |
| Slicer file sets PA | `moonraker-plugin/helix_analysis.py` `sets_pressure_advance` (43514a2cbf) | no C++ consumer yet |
| CFS daemon | `include/cfs_daemon_sync.h#kDaemonDefaultPressure` | constant `"0.04"` per bay |

## 1. Where the lane K lives

**Firmware survey (read-only, ~/Code clones):**

| System | Per-lane PA stored? |
|---|---|
| AFC-Klipper-Add-On (`extras/AFC*.py`, `config/macros`) | No. Only `Cut.cfg` saves and restores the extruder's PA around a cut. (J0eB0l's out-of-tree fork reads a Spoolman `flow_k` extra; not upstream: lane-status-spec REFERENCE.md Part A.) |
| Happy-Hare (`extras/mmu/*`) | No gate-map PA field. `cmd_SET_PRESSURE_ADVANCE` in `extras/mmu/unit/mmu_extruder_wrapper.py` and `_wrap_pressure_advance` only zero PA around tip forming. |
| klipper-toolchanger | No per-tool store beyond each tool's `[extruderN] pressure_advance` config: that is the per-tool config default, Klipper's own. |
| Snapmaker U1 extended firmware | No. |
| Creality CFS | Klipper's `tn_data` has no PA part (`BOX_MODIFY_TN_DATA` PARTs are tn_data.json fields). The local daemon's `modifyMaterial` carries a per-bay `"pressure"` string. Whether Creality's stack applies it on load is unknown (question 2). No box.py source is in ~/Code to check. |
| ACE / MultiACE, QIDI, IFS, OpenAMS | No PA in any status we read. |

So no firmware owns a per-lane K, and every backend keeps it in HelixScreen's lane record.

**Decision: the lane record, filed into `SlotInfo`.**
- `SlotInfo` gains `std::optional<float> pressure_advance`, `std::optional<double> pressure_advance_nozzle_mm`
  and `std::string pressure_advance_source`. `FilamentSlotOverride` gains the same three.
- The record writes the RFC keys `pressure_advance` (s), `pressure_advance_source`, and the new
  `pressure_advance_nozzle_mm` (§2). On AFC, Happy Hare and IFS-with-writer the store holds extras
  only: `extras_only()` (`src/printer/filament_slot_override_store.cpp#extras_only`) keeps the three
  keys, because no firmware holds them. Every backend gets it through the one store path
  (`open_lane_record_store` / `refresh_lane_records`). The mock gets it for free; toolchanger and
  Snapmaker use `T<n>` keys, same fields.
- It is spool identity, not a lane setting: K belongs to the spool in the lane. It joins
  `SlotInfo::identity_fields` (`include/ams_types.h#identity_fields`), `ResolvedLane`
  (`include/lane_resolver.h`) and `clear_lane_only_identity` (`src/printer/lane_apply.cpp`).
  So Clear Spool, linking another spool, a material change in the editor, and the insert rule
  (spec §6) all drop it. An editor save that changes material or spool link clears K unless
  the same save sets it.
- **Spoolman-backed lanes:** the K goes in the lane record too, plus the filament extra.
  The lane value is per spool and nozzle; the filament value is shared by every spool of that
  filament and is the fallback (§4).
- **Registry (Spoolman-free) lanes:** the lane record carries it, which is enough while the spool
  stays in its lane. Following a spool across lanes needs a `filament.pressure_advance` field in
  the local spool record. That is a spec change the owner (lanetag-klipper) must accept (§2b), so it
  is commit 13, the last one, raised with Dave only after the lane-record work lands.
- The bypass / external spool record (`kBypassSlotIndex`) is a lane record and takes the same
  fields. A printer with no filament backend has no lane: results go to Spoolman only, as today.

## 2. Spec change

### 2a. Lane record (`docs/specs/filament_slots.md` §3, and lane-status-spec REFERENCE.md Part B §7)

REFERENCE.md Part B §7 already lists `pressure_advance` (number, s, MAY) and
`pressure_advance_source` (`"spoolman"`, `"calibration"`, `"tag"`, `"user"`). Proposed diff to
lane-status-spec REFERENCE.md:

```diff
 | `pressure_advance` | number | s | MAY | Klipper `pressure_advance` for this spool on `extruder_index`'s nozzle | no | (fork: Spoolman `flow_k`) |
-| `pressure_advance_source` | string | | with PA | `"spoolman"`, `"calibration"`, `"tag"`, `"user"` | no | — |
+| `pressure_advance_source` | string | | with PA | `"spoolman"`, `"calibration"`, `"tag"`, `"user"`. `"calibration"` is a value a tuner or a printer measured | no | H |
+| `pressure_advance_nozzle_mm` | number | mm | MAY | Nozzle diameter the K was found with. A consumer SHOULD NOT apply the K on a nozzle of another size; absent means unknown, and the K applies | no | H |
```

and a sentence under the table: "A linear K only. A value for Klipper's nonlinear models is not a
lane value; writers MUST NOT put `linear_advance` here."

Same rows go into HelixScreen's `docs/specs/filament_slots.md` §3 field reference, changelog
**v2.5 (2026-12)**, and `docs/devel/FILAMENT_SLOT_METADATA.md` §2's table. Units: seconds, Klipper's
K. Written as a number rounded to 4 decimals, `null` when unset (RFC §5: every key present).

One K per nozzle size, not a per-size map: the record holds what the lane prints with now, a
nozzle swap is rare, and a mismatch falls back to the filament K rather than to a stale value.

### 2b. Local spool record (lane-status-spec SPEC.md §6.1), commit 13 only, raised after 1-12 land

```diff
 | `filament.orca_filament_id` | string or null | no | Section 6's slicer id, as a plain string |
+| `filament.pressure_advance` | number or null, s | no | Klipper's linear pressure advance K for this filament, as Spoolman's filament extra `pressure_advance` |
```
Export table: `filament.pressure_advance` -> filament extra `pressure_advance`, JSON-encoded,
never over a non-empty value. Owner interface: `spool_set` accepts it under `filament`.

## 3. Save paths

One new helper in `src/printer/pa_result_store.cpp`:

```cpp
/// The lane feeding `tool` (lane_feeding_tool), with `k` found on `nozzle_mm` set on it
/// through commit_slot_edit(User). Returns the commit's error; NoLane when none feeds it.
AmsError save_to_lane(int tool, float k, std::optional<double> nozzle_mm, std::string_view source);
```

It builds the edited `SlotInfo` from the lane's current one and commits it, so every backend's
own write path runs (lane_data, extras namespace, writer rule, Pending echo).

| Screen | Today | After |
|---|---|---|
| PA tuning overlay (`src/ui/calibration/ui_overlay_pa_tuning.cpp#save_to_spool`) | Save to Spool = Spoolman filament | **Save to Spool** writes the lane feeding `tuned_tool_` (source `calibration`) and, when `active_spool_` has a filament, the filament extra. Enabled when either target exists. The note names what was written ("Saved to Lane 2 and its Spoolman filament."). |
| Gauge PA panel (`src/ui/calibration/ui_panel_calibration_pa.cpp`, around `save_to_filament`) | Save to Spool | Same as above for `result_tool_`. |
| Nonlinear overlay (`ui_overlay_pa_nonlinear.cpp`) | Save to Config, Save for material | No lane save. A nonlinear result is five parameters for one extruder's model; a lane K is linear and the apply refuses nonlinear extruders anyway. |
| Save to Config (both overlays) | "Save to Config writes it to the extruder section..." | Label stays; the hint becomes "Sets the default for every filament on this extruder. A spool's or lane's saved value replaces it while that spool is loaded." `pa_tuning_overlay.xml` line ~410, `pa_nonlinear_overlay.xml` ~415 (nonlinear: "...every filament..."). All locales. |
| Save for <material> | `_HELIX_MATERIAL_PA` entry | Unchanged. |

Which lane: `AmsState::lane_feeding_tool(tool)` for the tuned tool (it is what
`pa::spool_feeding_tool` already reads). A single-extruder MMU's tool 0 resolves to the loaded
lane. No loaded lane: lane save is unavailable, Spoolman as today.

**Edit Spool:** a `setting_value_row` on the Lane Settings page (page 4 of
`ui_xml/ams_edit_overlay.xml`), label "Pressure advance", value text "0.0320" or "Not set", and a
bound description: "From calibration, 0.4 mm" / "Spoolman filament: 0.0280 applies" / "Config default
applies". Tap opens `ui_keypad_show` (`include/ui_component_keypad.h`) with decimals, `validate` =
`lane_pa::valid_k`, and an empty entry meaning clear. A user value saves with source `user` and
the extruder's current nozzle. It joins the page's commit-on-close like the tool and backup
dropdowns (`AmsEditOverlay`). Hidden where `AmsState` has no lane record store (the edit would be
refused).

## 4. Apply

New pure module `include/lane_pressure_advance.h` + `src/printer/lane_pressure_advance.cpp`
(header sketched below, clang `-fsyntax-only` clean). It replaces
`pa::should_auto_apply_on_activation` (delete it and its test; move its cases).

```cpp
namespace helix::lane_pa {
inline constexpr float kMaxK = 2.0f;
[[nodiscard]] bool valid_k(float k);
enum class Source { None, Lane, Filament };
enum class Skip { None, Printing, NonlinearModel, OwnedElsewhere, NothingSaved, AlreadyApplied };
struct LaneK { float k = 0.0f; std::optional<double> nozzle_mm; };
struct Inputs {
    bool printing = false; bool nonlinear_model = false; bool owned_elsewhere = false;
    std::optional<LaneK> lane; std::optional<float> filament_k;
    std::optional<double> nozzle_mm; std::optional<float> live_k;
};
struct Decision { std::optional<float> k; Source source = Source::None; Skip skip = Skip::None; };
[[nodiscard]] bool nozzle_matches(std::optional<double> tuned_mm, std::optional<double> now_mm);
[[nodiscard]] Decision decide_activation(const Inputs& in);
struct TableRow { std::string lane; std::string extruder; float k = 0.0f; std::string source; };
/// One row per lane the job uses: lane > filament > material entry > config. Empty when the file
/// sets PA, the extruder runs a nonlinear model, or a tag reader owns PA.
[[nodiscard]] std::vector<TableRow> build_table(const std::vector<TableInput>& lanes, const JobFacts& job);
[[nodiscard]] std::string source_name(Source s);
}
```

Order inside `decide_activation`: Printing, OwnedElsewhere, NonlinearModel skip first; then lane K
(when `nozzle_matches`), else filament K, else NothingSaved; then AlreadyApplied when
`|live_k - k| < 5e-5`. `TableInput` is `Inputs` plus the lane name, extruder, material entry and
config K; `JobFacts` holds `sets_pressure_advance` and the filename. The material default is not a client value: `_HELIX_MATERIAL_PA` applies it
at print start, so "nothing" here leaves it to the macro, and to the config without one.

**Applier.** `src/printer/lane_pa_applier.cpp` (`LanePaApplier`, owned beside the spoolman sync
in `Application`), main thread, `ObserverGuard`s only:
- **Lane activation:** the lane feeding each tool changes (observe `AmsState` slots version +
  current slot; compare `lane_feeding_tool(t)` per tool against the last seen). Not on the first
  observation after connect: a reconnect must not overwrite a K set by hand (the rule the
  spoolman sync already keeps).
- **Tool change** (active tool subject): on a single-extruder MMU this is the same lane change.
  On a tool changer each extruder keeps its own K, so the applier targets that tool's extruder
  (`ToolInfo::effective_heater`) and applies when the lane on that tool changes, whichever tool is
  active.
- **Spoolman notification:** `on_active_spool_set` stops applying on its own. It hands the spool's
  `pressure_advance` to the applier, which finds the lane holding that spool
  (`AmsState::lane_holding_spool`), builds `Inputs` with that lane's K, and decides. With no lane
  it behaves as today (filament K on `pa::extruder_for_spool`).
- A lane linked to Spoolman whose spool was not in the notification: the applier fetches
  `get_spoolman_spool` once for `filament_k`, guarded by `AsyncLifetimeGuard`.
- Sends through `helix::tune::set_pressure_advance` (unchanged). One `info` log line per
  decision with the source or skip reason.

**The app never applies during a print** (`job_holds_machine`). Mid-print changes are the
companion's (§4b).

**Print start.** Today `_HELIX_MATERIAL_PA` sends the material entry, or the config's values, at
every print start when enabled, which overwrites a lane K applied at idle. The fix is the same
mechanism as mid-print (§4b), not a second hint: the job's lane table already holds, per lane, the
value the whole chain resolves to (lane > filament > material > config). So:
- `_HELIX_MATERIAL_PA` checks `printer.helix_lane_pa.job_rows` (the companion's status: rows
  loaded for `print_stats.filename`). With rows, it sends `HELIX_LANE_PA_APPLY` (apply the
  loaded lane's row now, nothing when no lane is loaded yet) instead of its material entry, and
  sets `applied` to `LANE`. Without rows, or without the companion, it does what it does today.
  Pack version v2.4.0 -> v2.5.0.
- The first lane is usually loaded by the file's first `T<n>` after PRINT_START; the wrapped
  change command applies its row there (§4b), so the material macro's turn is only for a lane
  already loaded at start.
- No companion: no lane value reaches a print start where material PA is on. The idle activation
  K stands only where material PA is off or the printer has more than one extruder. The user doc
  says so (§7b).

**Spool tags:** `spool_tags::controller().owns_pressure_advance()` stays the `owned_elsewhere`
input: the reader's override wins and HelixScreen sends nothing, at idle or mid-print.

### 4b. G-code always overrides; lane changes mid-print

Fixed (Preston): a `SET_PRESSURE_ADVANCE` in the print file beats every lane, Spoolman and
material K, for the whole job.

**Who sets PA in a file.** OrcaSlicer's `GCode::set_filament_pressure_advance`
(`src/libslic3r/GCode.cpp`) emits `SET_PRESSURE_ADVANCE` after the start G-code and at every
filament change, for each filament whose profile has `enable_pressure_advance` on (Creality
Print inherits it). With it off, the file says nothing about PA. `helix_analysis.py`'s
`sets_pressure_advance` (43514a2cbf) is true when any `SET_PRESSURE_ADVANCE ... ADVANCE=` is in
the file.

**(b) A file that sets PA: nothing from HelixScreen during that print.** No table is loaded
(below) and the app sends nothing; with no rows the material macro behaves as today, and the
file's own command, which comes after PRINT_START, replaces whatever it set. The idle activation before the print may still have run; the file's own command
replaces it.

**(c) A file that sets PA once still owns the whole job.** One `ADVANCE=` anywhere makes
`sets_pressure_advance` true and the job gets no table. This also covers an Orca file where only
some filaments enable PA: those changes carry the file's K, the others keep whatever was last
set. That is the slicer's configuration, and the plan does not second-guess it.

**(a) A file that does not set PA: the lane's K at every lane change, applied inside Klipper.**

**Why neither the app nor the Moonraker plugin alone (Preston asked about the plugin).** Klipper applies any `SET_PRESSURE_ADVANCE` at the end of the moves already
queued (`register_lookahead_callback` in `_update_pressure_advance`, Kalico
`klippy/kinematics/extruder.py`), so a command never splits a move. But a command from the app
is ordered against the file only by when it arrives. The app learns of a change from a status
frame that comes after the change, while the file keeps queueing moves. Its K would land some way
into the new color, and after a quick second change it could land on the wrong lane. It also
does nothing while the screen is disconnected. A sender inside Moonraker fixes the disconnect
but not the race. Moonraker learns of the change from Klippy's status, batched every ~250 ms, and
its `gcode/script` waits for Klipper's G-code mutex. `virtual_sdcard` hands that mutex over
between any two file lines. So the plugin's command runs at whichever line boundary follows
its arrival. If the status shows the new lane while the change macro is still loading and
purging, the command can run mid-macro, before the purge's own moves. If the status arrives
late, it runs several moves into the new color. Neither is in order with the file. Only
code that runs inside the change command, in Klippy, is. So the app sends no PA mid-print, and
the plugin's part is installing the companion, not sending.

The hook: the companion already planned in `docs/devel/plans/2026-10-28-klipper-companions-design.md`
(§ "Print-time calibration", `HELIX_PA_TABLE`). A new companion `helix_lane_pa`
(`moonraker-plugin/klippy/helix_lane_pa.py`, installed by `helix_companions.py`, decisions 1-7
there: glob include, restart only at idle by consent, `available`/`reason` in `get_status`):
- **Table, not motion.** `HELIX_PA_TABLE FILE=<name> LANE=<lane name> EXTRUDER=<name> PA=<k>` stores
  one row; `HELIX_PA_TABLE CLEAR=1` empties it. Loading a row moves nothing and changes no PA, so
  sending it while a job runs is safe. `FILE` is compared at apply time, as the material
  hint's `next_file` is, so rows loaded just before a screen start count and rows for a job that
  never started are ignored. The table clears when a job ends (`print_stats` leaves
  printing/paused) and when a new table's first row names another file.
- **Applied in the G-code stream.** The companion wraps the backend's lane-change command the
  way `rename_existing` does: it looks up the registered handler, registers its own under the
  same name, calls the original, and then, still inside the same command, sends
  `SET_PRESSURE_ADVANCE EXTRUDER=<row extruder> ADVANCE=<row k>` for the lane now loaded. The
  file's next line runs only after that returns, so the K takes effect exactly between the
  change and the first move of the new color.
- **Why a wrapper and not watching status in Klippy.** A companion could read the backend's
  status object from a reactor timer, but a timer runs between G-code commands, not at the
  change. It has the same ordering problem as Moonraker, only with less delay. The wrapper is
  the only point that is in order with the file. After the original command returns, the wrapper
  reads the loaded lane from the backend's status object in-process (no Moonraker round trip).
- **Which command, and how to read the loaded lane.** One row per backend in the plugin's
  provider table (`moonraker-plugin/helix_lane_pa_providers.py`, the vendor-abstraction shape):
  the command to wrap and the status field naming the loaded lane after it returns. Found in
  the clones: AFC `CHANGE_TOOL` (`extras/AFC.py`, loaded lane in `AFC` status `current_load`) and
  Happy Hare `MMU_CHANGE_TOOL` (`extras/mmu/commands/mmu_change_tool.py`, `mmu` status `gate`).
  To confirm before their rows exist: CFS on K2/K1 (`T<n>`, read through `box`,
  `printer-research/CREALITY_CFS_K2_INTERNALS.md`), ACE and IFS. A backend with no row gets no mid-print apply, as today.
- **Tool changers:** Klipper keeps PA per extruder, but a row is still applied only inside a
  change command, never at table load. The provider row for a tool changer names its tool-select
  command (klipper-toolchanger `SELECT_TOOL`, the `T<n>` it calls; the U1's own `T<n>`), and the
  wrap applies the row for the picked tool's extruder after pickup. An MMU behind one tool uses
  the lane-change row as above.
- **Who builds the table.** The app, from `lane_pa` (one copy of the rule). The plugin could
  build it from `lane_data`, Spoolman and `save_variables` without the screen, but that would be
  a second, Python copy of the precedence, and the two would drift. The cost of choosing the app:
  a job started while no screen is connected gets no table, so it keeps one K, as today. For each lane the
  file uses (`referenced_tools` mapped through `lane_feeding_gcode_tool`): lane K, else filament
  K, else the material entry for its material (`helix_pa_<key>_*` in the
  `save_variables` status the material Z offset already subscribes to), else the extruder's
  configured `pressure_advance` (`configfile.settings`). Every row carries a value, so a change to a lane with no K of its own
  restores the right default rather than keeping the last color's. It sends the rows before
  `print_start` at a screen start, and on `print_stats` becoming
  printing for a job started elsewhere (Mainsail, a slicer upload). A K saved or edited mid-print
  resends its row. Loading rows is never a PA change, so all of these are safe during a job.
- **How it knows the file set PA: the analysis flag, read by the app before it loads a table.**
  A wrapper on `SET_PRESSURE_ADVANCE` inside the companion was considered and rejected. The
  file's command, the material macro's (run from PRINT_START, which is in the file), a Tune tap
  and another client's all arrive as the same G-code, so the wrapper cannot tell the file's
  apart. The flag misses one case: a PA set inside a printer macro the file calls (a user's
  PRINT_START). That is printer config, not the file, and the table still applies at the next
  change. 7a documents it.
- **Blocked:** `sets_pressure_advance` true, a nonlinear model on the row's extruder, a tag reader
  that owns PA, or `helix_lane_pa` not `available`. Each sends no table and logs why.
- **A manual change in Tune** lasts until the next lane change, which applies the table again.
  The Tune PA row's source line (§7c) shows that.

Until the companion is installed (it needs one Klipper restart, at idle, by consent), a mid-print
lane change keeps today's behavior: one K for the whole job.

## 5. CFS daemon

`DaemonMaterial` gains `std::optional<float> pressure_advance`. `encode_modify_material` writes
`fmt::format("{:.3f}", k)` when set, else `kDaemonDefaultPressure` (renamed
`kDaemonUnsetPressure`; comment: "the value Creality Print sends for a bay with none"). The
CFS backend fills it from the edited slot. A K-only edit has no `BOX_MODIFY_TN_DATA` write, so
the backend posts the daemon notice directly for it (same worker, same per-bay ordering in
`src/printer/cfs_daemon_sync.cpp`).

## 6. Tests and commits

New Catch2 tag `[lane_pa]` on every case below, plus the file's own tag. Each new case is broken
by hand once (flip the precedence, drop the nozzle check, drop the clear) and seen red.

| # | Commit | Files | Tests |
|---|---|---|---|
| 1 | `docs(spec): lane pressure advance keys` | `docs/specs/filament_slots.md`, `docs/devel/FILAMENT_SLOT_METADATA.md` | none |
| 2 | `feat(ams): a lane record carries pressure advance` | `include/ams_types.h`, `include/filament_slot_override.h`, `src/printer/filament_slot_override.cpp`, `src/printer/filament_slot_override_store.cpp`, `include/lane_resolver.h`, `src/printer/lane_resolver.cpp`, `src/printer/lane_apply.cpp` | `[filament_slot_override]`: round trip of the three keys, null when unset, out-of-range K read as unset, extras namespace keeps them; `[lane_resolver]`: a material or link change clears K, Clear Spool clears it, insert rule clears it |
| 3 | `feat(pa): one decision for a lane's pressure advance` | `include/lane_pressure_advance.h`, `src/printer/lane_pressure_advance.cpp`, `include/pa_tuning.h`, `src/printer/pa_tuning.cpp`, tests | `[pa]`: lane beats filament, filament when lane unset, nozzle mismatch falls to filament, unknown nozzle applies, each skip, AlreadyApplied tolerance; `build_table` rows fall back lane > filament > material > config and are empty when the file sets PA |
| 4 | `feat(pa): apply a lane's K when it starts feeding` | `include/lane_pa_applier.h`, `src/printer/lane_pa_applier.cpp`, `src/printer/spoolman_active_spool_sync.cpp`, `include/spoolman_active_spool_sync.h`, `src/application/*` wiring | `[spoolman_sync]` existing cases move to the applier; `[lane_pa]` mock: lane change at idle sends `SET_PRESSURE_ADVANCE EXTRUDER=... ADVANCE=`, none on connect, none printing, tool changer targets the tool's extruder |
| 5 | `feat(pa): Save to Spool also saves to the lane` | `include/pa_result_store.h`, `src/printer/pa_result_store.cpp`, `src/ui/calibration/ui_overlay_pa_tuning.cpp`, `src/ui/calibration/ui_panel_calibration_pa.cpp`, `ui_xml/pa_tuning_overlay.xml`, `ui_xml/calibration_pa_panel.xml`, `ui_xml/pa_nonlinear_overlay.xml`, translations (all locales) | `[pa_result_store]` save_to_lane commits K + nozzle + source on the feeding lane, NoLane without one; `[pa_calibration_panel]` button enabled with lane only / Spoolman only |
| 6 | `feat(ams): edit a lane's pressure advance` | `ui_xml/ams_edit_overlay.xml`, `src/ui/filament/ui_ams_edit_overlay.cpp`, `include/ui_ams_edit_overlay.h`, translations | `[ams_edit]`: entered K commits on page close, empty clears, invalid refused, description names the fallback |
| 7 | `feat(cfs): the daemon notice carries the lane's K` | `include/cfs_daemon_sync.h`, `src/printer/cfs_daemon_sync.cpp`, `src/printer/ams_backend_cfs.cpp` | `[cfs_daemon]`: encoded `pressure` from K, unset form, K-only edit posts a notice |
| 8 | `feat(plugin): helix_lane_pa applies a lane's K at each lane change` | `moonraker-plugin/klippy/helix_lane_pa.py`, `moonraker-plugin/helix_lane_pa_providers.py`, `moonraker-plugin/helix_companions.py`, `moonraker-plugin/remote-install.sh` PLUGIN_FILES, `moonraker-plugin/tests/test_helix_lane_pa.py` | pytest: rows for another file ignored, table cleared at job end, wrapped command calls the original then sends the loaded lane's row, no row = no command, unavailable companion refuses |
| 9 | `feat(pa): send the job's lane table` | `include/lane_pressure_advance.h` (`build_table`), `src/printer/lane_pa_applier.cpp`, `src/printer/material_z_offset_state.cpp` | `[lane_pa]`: table rows fall back lane > filament > material > config, none when the file sets PA, none on a nonlinear extruder, resend on a mid-print save |
| 10 | `feat(macros): the material macro yields to the lane table` | `assets/config/helix_macros.cfg`, `src/mock/moonraker_client_mock_material_zoffset.cpp`, `tests/python/test_material_pa_macro.py` | pytest + mock: with job rows the macro sends `HELIX_LANE_PA_APPLY` and sets `applied` LANE; without rows or without the companion it sends the material entry as today |
| 11 | `feat(ui): show where the current pressure advance came from` | `include/pa_source.h`, `src/printer/pa_source.cpp`, `src/ui/print/ui_print_tune_overlay.cpp`, `ui_xml/print_tune_panel.xml` (tune_pa_row), `src/ui/filament/ui_ams_edit_overlay.cpp`, translations | `[pa_source]`: each label from its inputs, "Set by hand" when the live K matches nothing |
| 12 | `docs(pa): pressure advance precedence` | `docs/devel/PRESSURE_ADVANCE_TUNING.md`, `docs/devel/FILAMENT_MANAGEMENT.md`, `docs/user/guide/filament-tracking.md`, `docs/user/guide/printing.md` (Tune PA row), `docs/devel/CHANGELOG_1_2_DRAFT.md`, delete this plan | none |
| 13 | **Last, separate series:** only after 1-12 land and Dave accepts the spec change (Preston, 2026-12-21). `feat(spools): a registry spool carries pressure advance` | `include/spool_registry.h`, `src/printer/spool_registry.cpp`, `pa_result_store`, applier `filament_k` from the record | `[spool_registry]` parse, limits |

Build cadence: `make t F='[lane_pa]'` plus the touched file tags after each commit; one review,
one screenshot each of Edit Spool page 4 and the tuning result card, one `make land-gate` at the
end. Run every check headless. ESP32: the new `.cpp` files go into the ESP32 manifest where the
lane store already builds (`helix::cfs` daemon code stays off there).

## 7. Precedence documentation

Three places, one order. The order, top wins:

1. the print file's `SET_PRESSURE_ADVANCE`, for the whole job
2. the lane's K
3. the Spoolman filament's K
4. the per-material default
5. printer.cfg `pressure_advance`, the generic default

### 7a. Developer doc: new section in `docs/devel/PRESSURE_ADVANCE_TUNING.md`

It goes under § Persistence as `### Which value applies`, ahead of § Per material. The current
§ Spoolman paragraph on activation moves into it, and § OrcaSlicer's "never during one" bullet
points to it. Draft:

> ### Which value applies
>
> Five sources can set an extruder's pressure advance. The higher one wins whenever both apply.
> The app's decision is `lane_pa::decide_activation` (`src/printer/lane_pressure_advance.cpp`);
> the job's table is `lane_pa::build_table`; the companion is `helix_lane_pa`.
>
> | # | Source | Stored in | Written by | Applied | Blocked by |
> |---|---|---|---|---|---|
> | 1 | Print file | the G-code (`SET_PRESSURE_ADVANCE ... ADVANCE=`; analysis field `sets_pressure_advance`) | the slicer (Orca: filament `enable_pressure_advance`) | where the file says, usually after the start G-code and at each filament change | nothing; it owns PA for the whole job once it sets it anywhere |
> | 2 | Lane K | lane record `pressure_advance`, `pressure_advance_nozzle_mm`, `pressure_advance_source` (`lane_data`, or the extras namespace on AFC / Happy Hare / IFS) | Save to Spool in both tuners and the gauge panel; Edit Spool > Lane Settings | idle: when the lane starts feeding; print start: `_HELIX_MATERIAL_PA` applies the loaded lane's table row; mid-print: `helix_lane_pa` at each lane change | rule 1; a print in progress (app); a nonlinear model; a spool tag reader that owns PA; a nozzle of another size (falls to 3) |
> | 3 | Spoolman filament K | filament extra `pressure_advance` | Save to Spool (with Spoolman) | as 2, for a lane with no K of its own; with no lane, when Spoolman's active spool changes | as 2 |
> | 4 | Material default | `[save_variables]` `helix_pa_<material>_*`, switch `helix_material_pa_enabled` | Save for <material> in both tuners | print start, by `HELIX_MATERIAL_OFFSET` -> `_HELIX_MATERIAL_PA`; mid-print, as a table row for a lane with neither 2 nor 3 | rules 1-3 (the macro yields to the table); more than one extruder; switch off |
> | 5 | Config | `[extruder] pressure_advance` in printer.cfg | Save to Config | Klipper start; print start for a material with no entry (when 4's switch is on); as the table's last fallback | everything above |
>
> A print in progress stops only the app. Mid-print changes are made in Klipper, at the change
> command, so they take effect before the new color's first move.
>
> **Examples.**
> - *Orca file with PA on, four lanes.* The file sends its K after the start and at each change.
>   HelixScreen loads no table; the idle K applied before the job is
>   replaced at once.
> - *Orca file with PA off, lanes 1 and 3, lane 1 has K 0.032, lane 3 none, lane 3's filament has
>   0.041 in Spoolman.* Start: the first `T<n>` loads lane 1 and the wrap applies 0.032. At the change to lane 3
>   the companion sends 0.041. Back to lane 1: 0.032.
> - *No Spoolman, lane 2 has no K, PLA has a material entry 0.045.* Idle: nothing is sent. Start
>   and changes to lane 2: 0.045, from the material entry (in the table row).
> - *A lane with no K, no Spoolman K, no material entry.* The config's `pressure_advance`: at
>   print start when the material switch is on, and as that lane's table row.

### 7b. User doc: `docs/user/guide/filament-tracking.md` § Pressure advance per filament

The section is rewritten around the order; `printing.md`'s Tune PA paragraph links to it. Draft:

> ### Pressure advance per filament
>
> A printer can get its pressure advance from five places. When more than one has a value, the
> first one in this list wins:
>
> 1. **Your print file.** If your slicer's filament profile has pressure advance turned on
>    (OrcaSlicer: **Enable pressure advance**), the file sets it, and that value is used for
>    the whole print.
> 2. **The lane.** The value saved on the lane the spool is in: **Save to Spool** after a
>    calibration, or **Edit Spool > Lane Settings > Pressure advance**.
> 3. **The spool's filament in Spoolman.** Saved by **Save to Spool** when you use Spoolman.
>    Every spool of that filament shares it.
> 4. **The material.** Saved with **Save for PLA** (or your material) after a calibration.
> 5. **The printer's config.** Saved with **Save to Config**. This is the default for every
>    filament.
>
> HelixScreen sets the lane or Spoolman value when a spool starts feeding, at the start of a
> print, and at each filament change during a print (this needs the HelixPrint plugin's
> pressure advance helper; HelixScreen asks to restart Klipper once to install it).
>
> **Why didn't my saved value apply?**
> - Your print file sets pressure advance. Turn it off in the slicer's filament profile to use
>   saved values.
> - The value was saved for a different nozzle size. Calibrate again on this nozzle.
> - A spool tag reader is set to control pressure advance.
> - Your printer uses a nonlinear pressure advance model (Kalico). Saved values are single
>   numbers and are not used there.
> - The pressure advance helper is not installed. Then a lane value is not used during a print,
>   and at the start of a print the material value wins over it.
> - A higher entry in the list has a value. A lane value hides the Spoolman one.
>
> **Which one is in use?** Open **Tune** while printing, or **Edit Spool > Lane Settings**. The
> pressure advance row says where the current value came from, for example "From lane 2" or
> "From the print file".

### 7c. In-app: which source set the current K

Nothing shows it today: the Tune PA row (`tune_pa_row`, `src/ui/print/ui_print_tune_overlay.cpp#update_pa_display`)
shows the number only, and the material macro's `applied` variable is read for Z offset saves,
not shown for PA. Proposed:
- `helix::pa_source` (`include/pa_source.h`): from the live K of the active extruder, the last
  decision the app sent (source + lane), the companion's `get_status` `last` row (lane, K), the
  material macro's `applied`, the job's `sets_pressure_advance` and the config value, returns a
  classification: `PrintFile`, `Lane(n)`, `Filament`, `Material(name)`, `Config`, `ByHand`.
  A label matches only when its K equals the live K (within 5e-5); otherwise `ByHand`.
- Tune PA row: one muted line under the value, "From lane 2" / "From the print file" /
  "From PLA" / "Printer default" / "Set by hand".
- Edit Spool > Lane Settings: the row's description (§3) says what applies while this lane is
  unset.
- Help behind the row's ⓘ, per the in-app help rule:
  > Where this pressure advance came from.
  > - The print file wins for the whole print.
  > - Then the lane, then Spoolman, then the material, then the config.
  > - "Set by hand": changed here or from another screen.

## Answered (Preston, 2026-12-21)

- Mid-print: yes, each lane's K at every change on a file that does not set PA, inside Klipper
  (§4b).
- The file's PA wins for the whole job, even when it is set once (§4b c).
- Registry `filament.pressure_advance`: raised with Dave only after the lane-record work lands;
  commit 13 is last.

## Checks, not blockers

- **K2 / K1 CFS:** does the firmware apply the daemon's per-bay `"pressure"` on load? Ask
  Jacobean (his `box*.py` copy has no "pressure"), and run our own read-back on the K2: write a
  K through commit 7, load the bay, read `extruder.pressure_advance`. If it applies, the daemon is
  a per-bay store, and the CFS row in §1 changes from "write only" to "read back".
- Before their provider rows exist, confirm the change command and loaded-lane field for CFS, ACE
  and IFS in their firmware sources.

## Open questions (Preston)

1. Commits 8-10 (companion, table, macro yield) need one Klipper restart per printer to install
   the companion. Ship them in this series, or land 1-7 first?
