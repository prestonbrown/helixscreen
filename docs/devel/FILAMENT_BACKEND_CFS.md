# CFS (Creality Filament System) Filament Backend

The Creality Filament System is a 4-bay hub (K2 series built-in; K1/K1C/K1 Max official
upgrade) whose `box` Klipper object is shared by several firmwares - macro dialect and
status schema are two independent detection axes. Topology is `PathTopology::HUB`; the
Fork dialect additionally carries the external spool as an `external: true` entry.

## CFS (Creality Filament System)

The `box` Klipper object is shared by several firmwares that agree on almost nothing. CFS support therefore has **two independent axes** — do not infer one from the other:

**Axis 1 — macro dialect** (`CfsMacroVariant`), latched at backend construction:

| Printer family | Stock firmware path | Macro dialect | Detection signal |
|----------------|--------------------|---------------|-----------------|
| K2, K2 Pro, K2 Plus (built-in CFS) | Creality K2 firmware | `CR_BOX_*` primitives + `BOX_SAVE_FAN`/`BOX_MODE_WAIT` envelope | neither `is_creality_k1()` nor `is_creality_hi()` |
| K1, K1C, K1 Max (official CFS upgrade ≥ v2.3.5.33) | Creality K1 CFS upgrade firmware | Plain `BOX_*` primitives, no mode-wait (fan-save **does** exist — see below) | `PrinterDetector::is_creality_k1()` or `is_creality_hi()` |
| K2 Plus on a community Kalico port | [`Jacob10383/kalico`](https://github.com/Jacob10383/kalico) + a reimplemented box.py | High-level `BOX_SELECT_SLOT` (or bare `T<n>`) / `BOX_UNLOAD` | `api_version == 1` in the box payload |

**Axis 2 — box schema** (`CfsSchema`), detected per-payload by `AmsBackendCfs::detect_schema()`:

| Schema | Shape | Parser |
|--------|-------|--------|
| `Stock` | `T1`–`T4` nested units, four parallel arrays each, material **codes** | `cfs::parse_stock_box()` |
| `Flat` | One `slots[]` array of self-describing objects, plain material names, `#RRGGBB` colors | `parse_flat_box_status()` |

A box can carry both shapes: an `api_version` integer beside a `slots` array is `Flat` whatever `T<n>` keys it also has (K2 Unlocked, `carmanspb/k2-unlocked`, adds `T1`..`T4` and `same_material` for OrcaSlicer). Those `T<n>` are dropped from that box's frames, deltas included, unless a frame also has `map`, `filament` or `auto_refill`, which only a stock box sends.

Both schemas arrive as deltas, so each parser reads a merged copy of the box rather than the frame: `stock_box_state_` merges stock frames recursively (a `T<n>` frame may carry only the unit fields that changed), and `flat_box_state_` replaces each top-level field a flat frame carries, because Klipper sends a changed field of box.py's object whole. A flat frame that edits a slot carries `slots` alone, and its `temp_c`, `humidity_pct` and `load_path` come from the merge. A frame with neither `slots` nor a `T<n>` unit is a delta of the schema the box spoke last: flat after a `slots` frame, stock after a `T<n>` frame. A `T<n>` frame after flat ones (without an `api_version`, or beside a stock-only key) returns the schema to stock and the Fork dialect to the model's own. Presence gates (`runout`, `runout_swap_enabled`, `filament_detected`) and the per-bay RFID fingerprints still read the frame itself, since a field it omits is one it said nothing about. Both merges reset at `on_started()` and when the schema switches. A bay's swap fingerprint is `material_type|color_value` on stock (`101001|0FF5500`) and `MATERIAL|RRGGBB` on flat, so across a schema switch only the color still compares: a baseline whose shape names the other schema, live or loaded from the record's persisted fingerprint, is a swap when its color differs from the reading's (stock's leading `0` aside), and otherwise is dropped so the reading becomes a first observation that the record then persists (`AmsBackendCfs::fingerprint_schema`, `src/printer/ams_backend_cfs_lanes.cpp#check_hardware_event_clear`). A shape both schemas can spell (`PLA|`) is compared as usual.

Both axes are decided **from the payload, never from `PrinterDetector`** — a community port reports as stock K2 Plus hardware by every model signal, so model detection cannot see the firmware swap. `Stock` is the default for anything ambiguous.

The command dialect is selected by the explicit `api_version == 1` field rather than inferred from the `Flat` status layout, so another firmware can use the same layout without inheriting this one's commands. It also cannot be detected with `has_macro("BOX_LOAD")`: the Fork commands are registered in Python, so they are not gcode_macros and never appear in `printer.objects.list`.

### Fork API revisions

Within `api_version == 1` the payload's `api_revision` (absent means 1) says what the
firmware adds. The backend re-reads it from the merged flat state on every frame
(`AmsBackendCfs::fork_api_revision`) and keeps two answers, both dropped when the box
reports stock again:

| Capability | Present when | What changes |
|------------|--------------|--------------|
| Print mapping (`fork_has_print_mapping`) | `api_revision >= 2`, or `print_mapping_version == 1` | Manual load, swap and external-spool load send `BOX_SELECT_SLOT SLOT=<n>` instead of `T<n>` (`fork_slot_gcode`). During a print started with `BOX_PRINT_START MAP=`, `T<n>` is the file's tool `n` and loads its mapped slot; `BOX_SELECT_SLOT` always names the slot |
| Per-box readings | `api_revision >= 2` and a `boxes[]` array | Each unit's environment comes from its own `boxes[]` entry. Communication Test is offered (`fork_box_links_`): it queries `box` fresh and `comm_test_verdict()` reads it. Pass: every listed box `online`. Fail: one or more not online (named), or none listed. Inconclusive: `data_ready`/`driver_ready` false or no `boxes[]`. No answer: the query errors or times out (`kCommTestTimeoutMs`). box.py drops a box offline after 3 missed polls (1 s printing, 5 s idle), so a box unplugged seconds ago can still pass. Stock firmware gets no Communication Test: its unit `state` is not known to drop when a box stops answering |
| `BOX_PRINT_MAP` (`fork_has_print_map`) | `api_revision >= 4` (`kForkPrintMapRevision`) | Tool remap is `RemapStrategy::PrePrintSend`. Revision 3 has the command without its `MAP=` clear and gets no remap |

`SLOT=` and the slot side of `MAP=` take the firmware's global slot number,
`(address - 1) * 4 + local`, which is already the bay's global index here, so a bay is
sent as its own index; the external spool is `external_slot_index_`. Firmware without
print mapping registers no `BOX_SELECT_SLOT`, and there `T<n>` is slot `n`.

**Environment.** From revision 2 each `boxes[]` entry carries `temp_c` and
`humidity_pct` for its box, joined on `address` (never array position) into that unit's
`AmsUnit::environment`, the per-unit path every backend's environment zones read. An
entry with `online: false` or null readings, or a box `boxes[]` does not list, has no
reading. An entry with `online: false` also sets that unit's `AmsUnit::connected` to false, so its unit card shows the Disconnected chip until the box answers again. `boxes[]` is a top-level field, so the flat merge keeps the last one across
frames that omit it. Revision 1 payloads, and revision 2 ones with no `boxes[]`, carry
one top-level pair, which goes to the box `load_path.box_addr` names, else the lowest
box. The per-box `fault` object is not read: no per-unit status or error surface exists
to show its `title` and `message`.

**Clog detection.** `load_path.clog_detection` is the module's own detector: it pauses once
the extruder has fed `extruder_threshold_mm` while the CFS encoder saw no refill. It feeds
the clog meter's encoder reading (`AmsSystemInfo::encoder_info`): the headroom is the
threshold less `extruder_delta_mm`, and `triggered` is the warning. A detector with state
`inactive` or `disabled`, or no extruder delta, is not counting, which the meter shows as Off
("Disarmed"). The module stops counting for an external spool and for the tube's tail after a
slot runs out, and starts again from a fresh baseline when that runout ends. A build without `enabled` reports its detector as on
(`src/printer/ams_backend_cfs_parse.cpp#flat_clog_detection`).

**Runout mid-print.** When a slot runs dry box.py keeps printing on the filament left in the
tube and says so only as a console echo (`[BOX]: Box 1, slot 2 ran out. The print carries on
with the filament left in the tube.`). While a print runs and is not paused, `classify_error`
turns that line into the same warning toast the stock box's `filament_useup` edge raises,
naming the slot from its box and 1-based slot number, kept in notification history. box.py
repeats the line while the tube runs down, so a slot warns once per runout: it re-arms when
box.py echoes `Loading Box <n>, slot <m>` for it, and every slot re-arms when the job ends. It
claims nothing, so the line still reaches the console
(`src/printer/ams_backend_cfs.cpp#classify_error`).

box.py's status shows a runout open while its clog detector stands down (`enabled` with state
`disabled`) or `runout.leftover_mm` counts the tube. A faulty inlet sensor flaps the box's
status RUNOUT and OK inside one such runout, so the flap warns once. When the runout closes
with `load_path.tracking_active` still set for a warned slot, box.py ended it with the slot
still feeding: the slot re-arms and an info notice says the runout cleared and printing
continues normally. A runout that closes with the slot no longer tracked (its tail ran out,
or became the external spool) keeps its warning
(`src/printer/ams_backend_cfs.cpp#watch_flat_runout_episode`).

**Tool remap.** `BOX_PRINT_MAP MAP=<tool>:<slot>,...` sets the map for the next print
only, so a revision 4 box declares `RemapStrategy::PrePrintSend` and
`requires_preprint_send()`, and `build_preprint_gcode()` emits the line before the print
starts (`AmsBackendCfs::print_map_gcode`). The firmware keeps the map for the next print
file loaded within 10 minutes and uses it once, so a remapped start whose print never
loads leaves a map that a later start would pick up. Every start therefore sends one
line. When the file's tools are known it is the full map, remapped or not: it names
every tool the file uses, an unmapped one at its own slot (the firmware's default
`T<n>` = slot `n`), and nothing else, since the firmware refuses a start whose map lists
a tool the file does not use. A full map replaces a pending one, so no clear goes in
front of it. A start with nothing to map (the file's tools unknown and no remap moving a
tool) sends the clearing form `BOX_PRINT_MAP MAP=` (`kClearPrintMapGcode`) instead. A remap whose target slot a manual load would refuse (`firmware_slot_locked()`), or that sits in a unit reading disconnected (a `boxes[]` entry with `online: false`, or the chain-wide `driver_ready: false`), is refused by `check_preprint_remap()`: nothing is sent and the print does not start, with the reason in the same "Print setup failed" dialog a printer-side refusal gets; `build_preprint_gcode()` called on a refused remap returns the clear. `can_set_tool_mapping()` refuses on this route: `BOX_MODIFY_TN` is a
stock command. The revision is the only evidence the command exists: it is registered
in Python, and the app has no registered-command lookup. Below revision 4 Fork has no
remap route (`RemapStrategy::None`) and sends no print map at all. A reprint has no
recorded routing to replay (`last_print_tool_mapping()` is empty), but Fork answers
`default_print_routing_is_identity()`, so the controller sends the identity map for the
file's tools: the same line a start with no remap sends, overwriting any map a failed
start left pending, or the clear when the file's tools are unknown. A restart from the
beginning (`restart_print_from_beginning()`) carries no routing and sends the clear
after its cancel.

**External spool in the map.** box.py loads an unmapped `T<n>` from slot `n`, so a print
reaches the external spool only through the map, at the `index` of the `external: true`
entry (`external_slot_index_`: 4 with one box, 8 with two). The remap names it with the
`kExternalSpoolSlot` (-2) sentinel and `print_map_gcode()` sends that index in its place.
`print_map_reaches_external_spool()` answers true only with `BOX_PRINT_MAP` and a reported
external entry; without the entry a remap to -2 is refused by `check_preprint_remap()`.
With the external spool engaged (`loaded_slot` naming the entry), a print whose file uses
one known tool runs from that spool (`helix::external_spool_print_remap()`), and the normal
start, the reprint and the restart from the beginning all send that tool at the external
index; the restart reads the file's tools for it. A stock box has no print map and is
unchanged.

A `Flat` box whose module we cannot identify still has its control paths refused by `reject_if_flat_schema()`. Full field mapping, command signatures and remaining gaps: `printer-research/CREALITY_CFS_K2_INTERNALS.md` § "Community Kalico port".

[`Jacob10383/kalico`](https://github.com/Jacob10383/kalico) is the Kalico (Danger-Klipper) fork the port runs, and its `klippy/extras` holds the CFS modules (box.py and its siblings). A printer runs the copy its installer pinned, so to read that exact release, fetch it from the port's content-addressed firmware store: `printer-research/CREALITY_CFS_K2_INTERNALS.md` § "Getting the module source".

### Firmware requirements

**Minimum versions**

| Family | Minimum firmware | Confidence |
|--------|------------------|------------|
| K1, K1C, K1 Max | **v2.3.5.33** (official CFS upgrade image) | Lower bound only — see below |
| K2, K2 Pro, K2 Plus | **Not established** | No data point |

- **K1 series:** Requires the **official Creality K1/K1C/K1 Max CFS upgrade firmware**. `v2.3.5.33` is the
  oldest version anyone has reported CFS working on (the reporter for #968), and `v2.3.5.34` has been
  read directly from Creality's CDN image and verified to carry the full `BOX_*` command set. Neither
  establishes that `.33` is the *floor* — no earlier `2.3.5.x` has been tested, so treat it as a known-good
  lower bound rather than a proven minimum.

  The version line matters more than the number: **`2.3.5.x` is the CFS line, `1.3.3.x` is not.** A K1C on
  `1.3.3.46` is stock non-CFS firmware, does not expose the `box` object, and the backend stays disabled —
  that is expected, not a bug. Community open-source K1 firmwares (Guilouz, etc.) do not currently bundle
  the CFS macros; install Creality's signed CFS-aware image to use the upgrade.

- **K2 series:** Stock firmware; detection is automatic when the CFS unit is paired (RS-485, exposes the
  `box` Klipper object). **We have no minimum version for the K2 line.** No K2 firmware image has been
  unpacked, no reporter version has been recorded against a working or failing CFS setup, and there is no
  version gating anywhere in the code. The `version` field in the `box` payload (e.g. `"1.1.3"`) is the
  **CFS module's** firmware, not the printer's, so it cannot stand in for one.

  To establish it, capture `printer.info` / the OTA version from a K2 with working CFS and record it here.
  Do not infer a K2 minimum from the K1 numbers — the two families do not share a version line, an
  architecture (K1 is MIPS, K2 is ARM Cortex-A7), or a macro dialect.

> **"K2 SE" is a K1-family board.** It is served by the K1 MIPS OTA image and speaks the plain `BOX_*`
> dialect, not `CR_BOX_*`. Do not classify it from the "K2" in its name — see the dialect note below.

> **`BOX_SAVE_FAN`/`BOX_RESTORE_FAN` exist on K1.** They are C-extension commands registered
> from `box_wrapper.cpython-38-mipsel-linux-gnu.so` (handlers `cmd_save_fan` / `cmd_restore_fan`),
> never `[gcode_macro]`s, so no config dump lists them; the symbol grep of
> `CR4CU220812S11_ota_img_V2.3.5.34` settles it. The K1 envelope emits them, and the
> unwind of a script that stopped short (`JobPlan::unwind`) runs on K1 as on K2. `BOX_MODE_WAIT` is genuinely absent.
>
> **Neither `box.cfg` nor `printer.gcode.help` can prove a `BOX_*` command absent.** gcode.py
> records a description only when one is supplied, and the extension carries 5 help strings
> against 69 handlers, so roughly 64 commands are executable and invisible to help. Only a symbol
> grep of the `.so` settles presence.

### Macro dialect comparison

| Operation | K2 emission | K1 emission |
|-----------|-------------|-------------|
| Envelope open | `SAVE_GCODE_STATE` → `BOX_SAVE_FAN` → `BOX_GO_TO_EXTRUDE_POS` → `BOX_MODE_WAIT` | `SAVE_GCODE_STATE` → `BOX_SAVE_FAN` → `BOX_ERROR_CLEAR` → `BOX_CHECK_MATERIAL` |
| Load slot N | `CR_BOX_PRE_OPT` → `CR_BOX_EXTRUDE TNN=…` → `CR_BOX_WASTE` → `CR_BOX_FLUSH TNN=…` → `CR_BOX_END_OPT` | `BOX_GO_TO_EXTRUDE_POS` → `BOX_EXTRUDE_MATERIAL TNN=…` → `BOX_EXTRUDER_EXTRUDE TNN=…` → `BOX_MATERIAL_FLUSH` |
| Unload current | `CR_BOX_PRE_OPT` → `BOX_CUT_MATERIAL` → `BOX_MODE_WAIT` → `CR_BOX_RETRUDE` → `CR_BOX_END_OPT` | `BOX_CUT_MATERIAL` → `BOX_RETRUDE_MATERIAL` |
| Envelope close (K2 wipes first after a load or a change) | `BOX_NOZZLE_CLEAN` → `BOX_RESTORE_FAN` → `BOX_MOVE_TO_SAFE_POS` → `RESTORE_GCODE_STATE` | `BOX_RESTORE_FAN` → `BOX_MOVE_TO_SAFE_POS` → `RESTORE_GCODE_STATE` |
| Tool remap | `BOX_MODIFY_TN T<src>=T<dst>` | (same syntax; persists silently and no `map` echo follows, see below) |
| Slot identity (color, material) | `BOX_MODIFY_TN_DATA ADDR=… NUM=… PART=color_value` or `PART=material_type` + `BOX_UPDATE_SAME_MATERIAL_LIST` | (same — `PART` names match the tn_data.json fields; the same-material refresh follows on both families because group membership requires exact color equality) |

Both dialects cut with `BOX_CUT_MATERIAL`, the firmware's positioned cut. The K2's
`CR_BOX_CUT` (`M8200 C`) is a bare cutter primitive: it strikes in X from wherever the
toolhead stands, and Creality's own tool change moves to `[box]` `pre_cut_pos` before it.
The envelope leaves the head at the purge chute (`extrude_pos`), and on a K2 Pro a strike
from there runs into the frame, so no HelixScreen script emits `CR_BOX_CUT`.

An unload whose spool the box reports used up (`box.filament_useup`) still runs the usual
script: the latch is set by a runout and cleared only by a successful extrude, so it can be
stale, and refusing on it would block a valid unload. When the strand really has left the
box, `BOX_RETRUDE_MATERIAL` / `CR_BOX_RETRUDE`, which retract through the box, cannot pull it
back, and phase verification raises `UnloadLeftFilament` with the switch still reading
filament. With the latch set, that fault tells the user to remove the leftover filament by
hand instead of suggesting the cut or retract may not have completed
(`src/printer/ams_backend_cfs_operation.cpp#phase_verdict_message`). Every other `UnloadLeftFilament`
keeps the generic wording.

The K1 envelope is shorter only because `BOX_MODE_WAIT` does not exist on K1 — verified by
symbol grep, which finds it nowhere in the extension. `BOX_SAVE_FAN`/`BOX_RESTORE_FAN` are
present on both families and emitted on both.

> **`BOX_MODIFY_TN` works on K1.** The command writes the remap table and persists all 16
> keys to tn_data.json; it just prints nothing, so it can look like a
> no-op (#968). The remap applies where it is meant to: the slicer's in-print `T0`-`T15` changes
> resolve through `Tnn_map`. Our manual load and swap emit `BOX_EXTRUDE_MATERIAL
> TNN=<physical>` and bypass the table by design, since they already name the physical slot.
> What is K1-specific is the missing echo: the K1 box status has no `map` field, so
> `reports_firmware_tool_mapping()` is false there and the optimistic local update is the only
> confirmation (`src/printer/ams_backend_cfs_edits.cpp#set_tool_mapping_impl`).
> On K2 the box echoes a remap back in `map`. Mechanism:
> [CREALITY_CFS_K1_INTERNALS.md § Tool remap](printer-research/CREALITY_CFS_K1_INTERNALS.md#tool-remap-box_modify_tn--corrected-no-defect).

### Why the scripts are what they are

- **No `BOX_SET_TEMP` in the K2 envelope.** Creality's own load sends it, and it targets the
  bay's `Tn_extrude_temp` (220 C): with PETG at 240 C it would cool the nozzle mid-operation. A
  cold nozzle gets Klipper's own refusal instead (`key111`).
- **A K2 load and change wipe, an unload does not.** The first two end with the nozzle full; without
  the wipe a K2 Plus dripped across the bed. After an unload a wipe would push the rest back in.
  A K1 change wipes once, between the retract and the feed.
- **`CR_BOX_*` and not `M8200`.** That macro reads its slot with `params.I|int`, which is always 0
  on Creality's Klipper, so it loads T1A whatever it is asked.
- **A K1 load ends at `BOX_MATERIAL_FLUSH`.** The flush ends in its own nozzle clean and retract.
  It reads LEN, VELOCITY, TEMP and PERCENT and no TNN. `BOX_GO_TO_EXTRUDE_POS` in front is ours:
  the flush purges wherever the toolhead stands. Without `BOX_EXTRUDER_EXTRUDE` the box feeds and
  the nozzle never extrudes.
- **A K1 unload parks at the safe position.** `BOX_QUIT_MATERIAL` ends at
  `BOX_GO_TO_BOX_EXTRUDE_POS`, the working position for a step that ships commented out (#1278).
- **The external spool is pulled 80 mm by the extruder.** `[box]` splits a bay's travel into
  `tn_retrude = -10` at the extruder and the rest at the box's feeder, which an external spool does
  not pass. On a K2 Plus `QUIT_MATERIAL` moved -13.99 mm and left the filament gripped; another
  50 mm freed it, so the grip ends near 64 mm. 600 mm/min is `tn_retrude_velocity`.
- **`LOAD_MATERIAL` heats and flushes only with filament at the toolhead switch.** With none it
  moves, cools and parks, and reports success.
- **Recover is `RESUME` on a K1 and a Fork.** Neither has `BOX_ERROR_RESUME_PROCESS`; `RESUME`
  reaches the box's half of the recovery and is what restarts the job.
- **The purge shows only after new filament has arrived.** A K2 raises the nozzle target before the
  cut too (220 to 235, then 235 to 240 at the purge), so the rise alone does not tell.

**Is a bay occupied.** `vender` follows the spool: a name, or `unknown`, while one is seated, a
sentinel when the bay is empty. An untagged spool has no vendor, so for a bay with no tag
`remain_len` stands in (#1077). It latches after a removal, so it is not read for a bay whose
`material_type` holds a tag's code, and a code this app wrote (`pushed_material_codes_`) does not
count as one. `color_value` reads a real color on every bay and decides nothing.

### Operations

`src/printer/ams_backend_cfs_jobs.cpp#plan_job_locked` names the script and the filament engine
runs it (`FILAMENT_MANAGEMENT.md`).

- **Offered:** load, unload, tool change, Recover, Reset (`BOX_ERROR_CLEAR`, stock only) and
  bypass. Selecting a lane, ejecting one, loading or unloading several at once, a measured load
  and parking are not.
- **Homing:** on stock firmware the engine homes an unhomed toolhead (`G28`) before a load, an
  unload or a change, without asking. On a Fork box.py homes by itself.
- **Cancel is not offered** (`can_cancel_operation()`): nothing stops a box script part way.
  `cancel()` sends `CANCEL_PRINT`, and is refused while anything is under way.
- **Recover** sends `BOX_ERROR_RESUME_PROCESS` on a K2 and `RESUME` on a K1 and a Fork. `RESUME`
  is refused while anything is under way, since queued behind a script it would restart the print
  unattended.
- **Nozzle:** it stays hot after a failed operation, so a retry needs no reheat. After one that
  finished, the delayed cooldown is scheduled.

### Implementation

| File | Role |
|------|------|
| `include/ams_backend_cfs.h` | `CfsMacroVariant` enum, `AmsBackendCfs` class, static `load_gcode/unload_gcode/swap_gcode(idx, variant)` helpers (load and swap take the Fork `BOX_SELECT_SLOT` choice) |
| `src/printer/ams_backend_cfs.cpp` | Construction, path and error reporting, endless spool, device actions |
| `src/printer/ams_backend_cfs_parse.cpp` | Both `box` schemas, the Fork revision gates, spool fingerprints, console lines |
| `src/printer/ams_backend_cfs_status.cpp` | A frame applied: units, bypass, active bay, unit settle |
| `src/printer/ams_backend_cfs_operation.cpp` | The box's own command, the phases of our scripts and the verdict on them |
| `src/printer/ams_backend_cfs_jobs.cpp` | What each job sends and what it left behind (the filament engine runs it) |
| `src/printer/ams_backend_cfs_gcode.cpp` | The scripts of the three dialects, `BOX_PRINT_MAP` |
| `src/printer/ams_backend_cfs_edits.cpp` | Slot edits and tool remaps |
| `src/printer/ams_backend_cfs_lanes.cpp` | Lane readings, swaps, inserts, runouts |
| `src/printer/ams_backend_cfs_calibration.cpp`, `ams_backend_cfs_purge.cpp` | Cutter, purge chute and belts |
| `include/cfs_status_parse.h` / `src/printer/cfs_status_parse.cpp` | Pure parse of the small status objects around a `box` frame (frame shape, filament sensor) into `std::optional` structs |
| `src/printer/printer_discovery_parse.cpp` | `box` object handler: enables CFS on K1 and K2 |

**The step bar follows `box.operation` where the box module publishes it.** The community
box module reports the command it runs as `printer.box.operation`: `kind` (`load`, `change`,
`unload`, `runout`, `resume`), `state` (`running`, or a command stopped on the user or failed),
and an ordered `steps` list of `heat`, `cut`, `unload`, `pull`, `insert`, `load`, `purge`,
`temperature` and `return`, each `pending`, `active` or `done`. The module inserts a step it
did not plan and leaves a skipped one out, so the list changes mid-run; `operation` arrives
whole, `null` between commands, and a frame without the key leaves it as it was
(`src/printer/ams_backend_cfs_operation.cpp#apply_box_operation`).

- **Capability:** the backend answers `IStepOperation` once a frame has carried the `operation`
  key (a `null` counts). A box that never does, stock K1/K2 and older forks, keeps the phase
  synth. A stock unit frame takes the capability back.
- **Model and index:** the model is the list as reported, minus step names this build does not
  know (logged once), and `operation_phase` is the active step's position in it. A command
  that has begun no step and plans `heat` first marks that step: an unload, a swap and an
  External change turn the heater on and home before they activate `heat` (a primed resume
  moves to the wastebin first) (`src/printer/ams_backend_cfs_operation.cpp#box_shown_step_locked`). Both are
  written in one frame. `AmsSystemInfo::operation_steps_revision` moves when the list changes
  and the sidebar rebuilds its bar then; advancing within a list leaves the bar alone, and a
  list that empties at the end keeps the bar until the action goes idle.
- **Action:** while the module reports a running command the active step is the only source.
  The published action is the step's coarse action (heat and temperature HEATING, cut CUTTING,
  unload and pull UNLOADING, insert and load LOADING, purge PURGING; return takes the
  operation's direction). `system_info_.action` is the running command's direction (`kind`
  `unload` UNLOADING, every other kind LOADING), also for a command the app dispatched;
  the verdict on that command reads the intent latched at dispatch instead. The phase synth does
  not write. A command the app did not dispatch (a print's tool change, a macro, the box's
  screen) borrows that direction for as long as it runs, so the bar and the busy state show, and
  hands IDLE back at its end. Any command that stopped, the app's own included, sets
  `AmsSystemInfo::operation_stopped`, so telemetry does not record its idle as a success: with a
  print open the module only warns, and the app's script still succeeds. A stopped command
  (`state` not `running`) names no step and offers no step list.
- **Stopped in a print:** `_stop_for_user` and `_operation_failed` pause the job and keep the
  command with `state` `waiting` or `failed` and `message` set to the module's recovery
  instruction ("The External spool is next. Insert the External filament, then resume."). The
  status line (`operation_detail`) shows that message, with the action IDLE, until the module
  drops the command (RESUME starts a `resume` command; the job ending clears it). The app's own
  command settles as stopped, never through the toolhead-switch verdict, and a verdict fault
  that landed before the stop frame gives way to the message. A stop already on show when the
  app dispatches (the pause the user answers with a load) does not settle that command; a running
  frame or a stop whose `elapsed` restarted is the new command's. No dialog: the module's `!!`
  lines for the same stop already reach `GcodeErrorRouter`.
- **Stopped outside a print:** the module ends the command (`null`) and only prints its
  instruction. `_op_step("pull")` or `_op_step("insert")` and the UserStep it raises share one
  reactor slice, so no running frame shows either step active: a change (not `unload`) whose last
  running frame still has `pull` or `insert` ahead, not done (`box_user_step_`), stopped there when
  it ends. The app's own command settles that way when its script answers (a failure answers
  with an error instead); a borrowed one when the `null` frame arrives with no `!! [BOX]:` line
  since the last running frame (one is his failure error, sent after the command ended). A `pull`
  outside a print is the External -> bay change: the status line and a toast say to pull the
  External filament out by hand and load the slot again. An `unload` command's `pull` waits for
  the user and is not a stop. Chosen over reading his console line ("Pull the External filament
  out, then load <slot>."): the step list is the wire contract, the English sentence is not.
  The same count marks a borrowed command (a console `BOX_UNLOAD`) that ends `null` after such a
  line as stopped for telemetry; his warnings during a command (an uncalibrated cutter, an unknown
  RFID tag) come before its last running frame and do not count.
- **Failed script:** the filament engine ends the job (`AmsEngineBackend::finish_job`) and asks
  `judge_job_locked()` what became of it. Klipper refusing the script, or a command in it raising,
  is ERROR with the module's fault (below) or the error on the status line. A lost connection says
  nothing of the outcome: IDLE, marked `operation_stopped`. An answer that times out (300 s) is no
  end: the operation stays busy until Klipper is through the script (an `M400` queued behind it
  answers), then the envelope is restored and the toolhead sensor judges it. The
  nozzle stays hot after a failed load, unload or change. The user's next
  command clears the ERROR. The refusal reaches the user once: on a Fork the backend claims the
  report (`RefusalReport::Job`), so GcodeErrorRouter's toast stands down for the bridge's dialog;
  on stock firmware the `!!` copy is coded and the router decodes it with unit and slot
  (`RefusalReport::Console`), so the ERROR lasts one sync, for telemetry, then settles to IDLE.
- **Box faults:** the module latches a fatal fault per box in `boxes[i].fault` (`category`
  `fatal`, `title`, `message`) until the box answers OK again or a new command takes the path;
  the top level carries no `fault`. Outside a print an idle machine, or the app's failed command,
  shows it as ERROR with "<title>. <message>" on the status line until the box drops it, a new
  command starts, or Klipper restarts. A console command that failed reaches ERROR this way too.
  In a print the module pauses the job and states its own instruction, so the fault is left to
  it. An `advisory` fault (a box off the load path, a noisy cable) is no error.
- **UI preheat:** an unload the sidebar starts on a cold nozzle heats first and sends the script
  after, so the backend publishes no action through that wait. `holds_optimistic_action` keeps
  the sidebar's HEATING and its step list up until the backend's first action. The sidebar calls
  `note_operation_pending()` first: a fault the box still holds from the last command is set
  aside, so it neither ends the hold nor raises ERROR while the nozzle heats. It stands again
  when the operation dispatches, when the sidebar abandons it (`note_operation_abandoned()`: a
  canceled or failed preheat, a refusal), or when the box drops it or reports another; a fault
  is its box's address and wording.
- **No error clear:** box.py registers no `BOX_ERROR_CLEAR`, so `reset_available()` is false:
  the sidebar hides Reset, the device operations overlay hides Home, and `reset()` refuses. A
  fault's modal says what clears it instead: running the command again, or a Klipper restart.
- **Uncalibrated cutter:** without `[box] cut_pos_x` in configfile (`cfs::has_cut_position`)
  his unload and swap skip the cut and pull on filament still held at the nozzle, and
  `CALIBRATE_CUT_POS` refuses while filament is loaded. With the toolhead sensor reading
  filament, `head_filament_ops()` makes load and unload Unavailable. Load, unload, a swap sent
  as a tool change, and turning bypass off (its `_free_filament` skips the cut too) all refuse
  through `refuse_uncalibrated_cut_locked()`, the reason saying to pull the filament out by hand and
  calibrate. configfile changes only on a Klipper
  restart (Kalico builds `configfile.settings` once, at config load), so a cutter calibration
  recorded this session (`CalibrationHistory`) or CALIBRATE_CUT_POS's console line "Cut
  calibration saved cut_pos_x=..." from any client lifts it too. A calibration from before the
  app started is unseen until Klipper restarts, so the reason also names that restart. No signal
  tells a Klipper restart the app missed from one it saw, so the app keeps no calibration across
  its own restarts: keeping one could lift the gate over a position that was reverted.
- **Known limit, stuck toolhead sensor:** the gate trusts the toolhead sensor. One stuck
  reading filament (a faulty switch, or a broken piece above the cutter that cannot be pulled)
  keeps load and unload Unavailable, and `CALIBRATE_CUT_POS` refuses too. The way out is the
  console: set `[box] cut_pos_x` in printer.cfg and restart Klipper.
- **Current slot:** a frame that reports no loaded bay clears the current slot while the module
  runs a command, except for a fresh load or resume the app dispatched, whose target slot is the
  app's until the box names it. Without `operation` the slot is kept while the action is
  LOADING.
- **Restarts:** a Klipper restart and a backend start forget the command; the next snapshot
  restates it.
- **Labels:** Heat nozzle, Cut filament, Unload filament (it retracts through the box, or after
  a runout purges the tail out through the nozzle), Pull out by hand, Insert filament, Feed
  filament, Purge and Resume (return). The wait after the purge (`temperature`) shows the live
  temperature and reads Heat nozzle, or Cool nozzle (with the operation's direction as its action)
  when the nozzle stood more than 2 degrees above the step's `temperature` on the frame it turned active (decided once, as his module decides; a later overshoot stays a heat-up):
  the purge runs at the hotter filament's temperature. While `pull` is active (the extruder is released and the
  module waits, with no time limit, for the switch to clear) the status line says to pull the
  filament out by hand.
- **Not shown yet:** `done_mm` / `total_mm` progress within a step.

`AmsBackendCfs::macro_variant_` starts in the constructor from the model, `K1` when `PrinterDetector::is_creality_k1()` or `is_creality_hi()` matches and `K2` otherwise, and that model answer is kept in `model_macro_variant_`. The first flat frame carrying `api_version == 1` switches it to `Fork`; a later stock (`T<n>`) frame hands back the model's variant (`src/printer/ams_backend_cfs_status.cpp#handle_box_frame`). `plan_job_locked()` passes `macro_variant_` to the gcode helpers for every load, unload and tool change. Static call sites without an explicit variant default to `K2`.

**A bay's global index is the firmware's slot number on both schemas,** `(box address - 1) * 4
+ local`, so every per-bay store (lane_data overrides, lane records, RFID baselines, insert
bookkeeping) stays on the physical bay whichever boxes are on the bus. An address below the
highest reporting box gets an absent placeholder unit (`AmsUnit::absent`): its bays read
EMPTY, validation refuses them, no tool maps to them, and `AmsSystemInfo::present_slot_count()`
/ `slot_exists()` leave them out of anything counted or offered to the user. `total_slots` is
the index span (#1464).

**`total_slots == 0` means the box size is unknown, not "no bays" (#1623).** The count is
committed only by the first unit-bearing box frame, and the print-start slot-mapping
restore fires on klippy READY, unordered against that frame - its recovery record is
deleted when a send is refused, so a pre-frame refusal would lose the mapping for good.
Every slot-index bound therefore goes through `slot_index_ceiling()`
(`src/printer/ams_backend_cfs.cpp`): the attached unit count once known, the TNN alphabet
(4 units x 4 bays = 16) until then, which keeps the pre-frame window permissive while a
4-slot CFS still refuses index 7. A remap's **tool number** is a routing-table key, not a
bay, so its bound stays the TNN alphabet even after the unit count is known - a slicer or
Creality's own UI can hold a high key while fewer units are attached.

**Tag reading.** The stock `material_type`/`color_value` arrays are latched RFID data,
so the bay's box record is its tag reading: material, brand and the catalog's nozzle
range for the code, color; on the flat schema `material`, `brand`, `name` (the product)
and `color`, with the per-material temperature. A user edit is written into that same
record (below), so a value set by an edit, on the printer's screen or by a tag read all read
the same way
(`src/printer/ams_backend_cfs_lanes.cpp#file_box_readings`, `src/printer/ams_tag_reading.cpp#keep_tag_reading`).

#### Slot edits

The box holds a bay's color and material, so an edit writes them there
(`src/printer/ams_backend_cfs_edits.cpp#box_write_locked`). The engine shows the edit at once
and saves its lane record when Klipper has taken the write. A refused write takes the edit back;
one that is never answered stands and is recorded.
What this app knows of its own writes (`pushed_material_codes_`, `unconfirmed_writes_`) goes back
with it. While a print holds the printer an edit is refused: a box write changes the
same-material refill groups under the print.

- **Stock:** `BOX_MODIFY_TN_DATA ... PART=color_value DATA=0RRGGBB` (`-1` for a cleared
  color) and `PART=material_type DATA=<code>`, then `BOX_UPDATE_SAME_MATERIAL_LIST`. The
  code comes from `material_code_locked()`: the picked catalog product in the full form
  this box reported it, a code the box reported for the brand and material, the catalog's
  generic code for the material in the `0`-prefix form a K1's tn_data.json carries
  (`000001` Generic PLA, `000003` Generic PETG), then any code the box reported for the
  material. A branded code the box never reported is never synthesized: its prefix digit
  is the box's own. An emptied material writes `-1`. A material with no code is not written:
  the lane record holds it, and the parse lets the record's material stand over the code
  the box still carries (`record_material_stands_locked`). The parse states no brand for a
  `Generic` code, so the record's brand stands beside a generic code.
- **Fork:** `_BOX_SLOT_SET` with every field the module holds (material, color, brand,
  name, Spoolman id); the material is uppercased as box.py stores it, and that spelling is
  what the lane waits for and the record carries. An edit that empties the material sends
  `_BOX_SLOT_CLEAR`, since `_BOX_SLOT_SET` requires one. A material outside
  `is_safe_material_param()`'s set (letters, digits, space and `+ - _ . ( ) /`) refuses the
  whole write. A brand or name `is_safe_text_param()` refuses is sent as an empty value,
  which clears the brand or name the firmware holds, while HelixScreen keeps and shows its
  own record.
- **Unidentified flat module:** no write command, so an edit is refused.

The color/material mirror into the record (`converge_box_lanes_locked`) waits for the first
read of the records to land, so a frame that beats it cannot post a bare record over a stored
one. The lane record (`lane_data`, writer `helixscreen`) carries what the box has no field for
(brand, spool, weights, temperatures, color name, catalog pick, a material without a code)
plus the color and material for slicers. Firmware outranks the record wherever the box
states a field, except temperatures: the box only looks those up for its material code, so a
temperature the record states for the shown material stands (`apply_record_temps_locked()`).

**Clear Spool** resets the box too, so Creality's own screen agrees. Its cleared edit is the
box write (once; `clear_slot_override()` is the lane half and writes nothing): stock sends
`material_type DATA=-1` and `color_value DATA=-1` (and, for any emptied material on a bay
whose tag is seated, `remain_len DATA=-1`, so the untagged `remain_len` presence fallback
cannot keep the pulled spool present once the code reads unset), then
`BOX_UPDATE_SAME_MATERIAL_LIST`; Fork sends `_BOX_SLOT_CLEAR`.

What a stock tag reading can carry is whatever `box_wrapper` publishes per bay in
`T<n>`: `material_type` (catalog code, resolved through `assets/filaments.json`'s `cfs`
scheme to material, brand and nozzle range), `color_value`, `vender` and `remain_len`
(shown as remaining length). The CFS `TagReading` states no weight and no bed temperature.
The per-unit `uuid` array is not read at all. A tagged bay's `vender` entry is the tag's
whole 40-character record (field layout in `printer-research/CREALITY_CFS_K2_INTERNALS.md`
§ "RFID tags"), and HelixScreen reads three things from it: occupancy (a sentinel means an
empty bay), a brand fallback for a material code the catalog does not know
(`cfs::brand_from_vender`: supplier code `0276` and `"unknown"` read as Creality,
another supplier's record as no brand, a short vendor name as itself), and a Spoolman spool
id from the serial field (below). The printer has no known command that writes a tag.

**Swap detection.** `check_hardware_event_clear()`
(`src/printer/ams_backend_cfs_lanes.cpp#check_hardware_event_clear`) feeds each bay's
fingerprint to `rfid_tracker_` (a `helix::ams::SlotFingerprintTracker`). A `Changed`
event on a bay with an override runs `clear_override_locked()`
(`src/printer/ams_subscription_backend.cpp#clear_override_locked`): the override, the
lane's records and the per-spool fields (brand, Spoolman link, weights) go, so they do not
follow the old spool. Our own edits write both fingerprint fields, so a change is that edit coming back, and
clears nothing, while the bay's lane has an edit of ours in flight (a Pending record, read
before the frame's readings are filed, since a reading that echoes the edit withdraws it) or
while the bay's last write is unconfirmed (`unconfirmed_writes_`: the fingerprint the write
will produce, until the box reports exactly it or `kPendingWriteTimeout` passes). The second
covers two edits a second apart, where the second edit's record can end its Pending before
the box restates the first. A record that already states the reading's color, material and brand
clears nothing either: another HelixScreen's edit, whose record was read before the box
reported it. The fingerprint is `material_type|color_value`, so two blind spots
follow from it: a different spool with the same Creality code and color reads
`Unchanged` and keeps the previous link and fields, and an untagged bay (sentinel code)
yields an empty fingerprint, `NoSignal`, which never clears. In both cases the user must
re-pick the spool, unless the new spool's tag names a Spoolman spool: that relinks the lane
on its own. The serial is deliberately not part of the fingerprint: every persisted
`material|color` baseline would read `Changed` against a three-part reading on the first
frame after an upgrade, and a stock serial (always `000001`) adds no swap signal. Separately, a bay that reads empty after a confirmed runout drops only
its Spoolman handle (`strip_spoolman_link_on_runout_locked`).

**Spoolman link.** A tag written by CFTag ([koen01/cftag](https://github.com/koen01/cftag),
`GetSpoolmanSerialNum()` in MainActivity.java) carries a Spoolman spool id in the record's
serial field, chars 29-34, as `String.format("%06d", id)` for ids 1 to 999999.
`AmsBackendCfs::tag_record_spoolman_id` decodes it into the bay's
`TagReading::spoolman_id` (`src/printer/ams_backend_cfs_lanes.cpp#file_box_readings`). Creality
writes its factory serial `000001` on every stock tag (CFTag's own default serial is the
same, with reserve `000000`), so 1 names no spool, and neither do 0, a serial that is not
six digits, a record whose supplier field (chars 6-9) is not Creality's `0276`, or anything
but a whole record. A real Spoolman spool #1 therefore cannot be
linked from a tag. The generic tag-link policy (`FILAMENT_SLOT_METADATA.md` § "Tag-declared
Spoolman links") turns that id into a link; `tags_name_spoolman_spools()` answers true on
the stock schema. Otherwise a stock lane's `spoolman_id` comes from a user pick (editor,
picker, QR scan). The flat (Kalico port) schema publishes no tag record, so it never
decodes an id; it stores a per-slot `spoolman_id` that HelixScreen writes with
`_BOX_SLOT_SET` and reads back as the box's own record, which is a stored user pick, not
tag data.

**Active spool.** `manages_active_spool()` is false, so `AmsState` sets Moonraker's active
spool from the loaded lane (`architecture/07-filament-ams.md` § "Spoolman without AMS").
`filament_loaded` is the toolhead `filament_switch_sensor` (`apply_filament_sensor`),
which trips at the end of the extrude step, before waste and flush. A load HelixScreen
starts moves `current_slot` to the target lane at dispatch, so the sync fires when the
sensor rises; until then the loaded-lane card and the Active Spool widget show nothing
loaded. On a swap the sensor can stay high from the outgoing filament while
`current_slot` already names the incoming lane, which can set the new spool active before
the old filament is out.

### Endless spool (auto-refill)

CFS reports `Available` + `ReadOnly` + `FirmwareManaged`, with `enabled` derived from
`box.auto_refill` (stock) or `box.runout_swap_enabled` (flat fork) via
`AmsSystemInfo::endless_spool_enabled`. On and off are therefore distinguishable.

The bit is applied from any frame that carries it, whether or not a unit is up yet. The box
sends it once, in its first full frame (often while every unit still reads `state=None`), and
resends it only when it changes, so a bare `{"auto_refill": n}` frame counts as a full update.
Until a frame has carried it, `enabled` is `Unknown` with restriction `NotReady`.

When auto-refill is on AND the frame carried `same_material` AND no group pairs two or more
lanes, `enabled` is `OnWithoutBackup` instead of `On` (#1391): the firmware swaps between
identical spools, and with every group a singleton a runout stops the print despite the
setting being on. A frame without `same_material` (the flat dialect never sends it; a stock
delta may omit it) keeps the plain `On` answer - no data is not a negative. A stock delta
that omits the field retains the last known grouping instead of clearing it
(presence-gated like `filament_runout`); only a schema switch to flat clears it.

A Fork box publishes its swap plan (`runout`), which `get_endless_spool_config()` returns; a plan
with no backup in it reads `OnWithoutBackup` too (`flat_backup_edges_`).

On stock `get_endless_spool_config()` is empty. The box picks
the refill spool itself from its own `same_material` groups and exposes no per-slot mapping to
read, so the base's empty relation is the truthful answer, and it is what keeps the context
menu from drawing a backup dropdown that could only ever read "None". `box.same_material` is
parsed for two purposes: a material-code-to-name lookup used when resolving a slot's material
name, and the per-lane group ordinals (`AmsSystemInfo::endless_spool_group_ids`) behind the
`OnWithoutBackup` derivation above. Nothing is pushed back to the firmware on its basis.

The user-facing on/off control is the generic Endless Spool switch in the device operations
(`AmsBackend::set_endless_spool_enabled()`; the capabilities report `switchable`), which reaches
`AmsBackendCfs::apply_endless_spool_enabled()` and emits
`BOX_ENABLE_AUTO_REFILL ENABLE=1|0` — a setter, not a toggle: it sends the switch's value as
the explicit argument, mirroring Creality's own master-server (string tables in both OTA images; a bare
call leaves the handler's `gcmd.get_int` without its argument, whose behavior is
unverified). The switch renders the cached state, and has no value until a frame has
reported one. A send becomes the cached state once Klipper reports the command complete,
because the box never confirms a value it already held; a send that errors (the flat fork
registers no `BOX_ENABLE_AUTO_REFILL`, Klipper not ready, a box rejection) leaves the cache
alone. On the identified fork dialect the same setter sends `_BOX_SET_RUNOUT_SWAP ENABLE=1|0`,
the module's own setter for `runout_swap_enabled`; an unidentified flat module is not
`switchable`, and is refused like every other control path. `on_started()` forgets the bit, so a restart reads `Unknown` until the box reports it
again. It is not an endless-spool *edit* in the
`set_endless_spool_backup()` sense, which is why editability stays `ReadOnly`.

**A job that ends after a box fault clears it (#2250).** The stock box wrapper's `BoxSave`
holds one error until `BOX_ERROR_CLEAR`; a later fault that finds it set returns early
without `SET_FILAMENT_SENSOR ... ENABLE=1`, so the next print's runout is never caught and
auto-refill never runs. Creality's master-server clears it on a cancel, and HelixScreen's
install stops master-server, so the backend does it: it watches the print lifecycle, and when
a job ends (any move out of Preparing, Printing or Paused) after the box reported a fault (a
`filament_useup` rising edge, or a `key8xx` `!!` line) it sends `reset_gcode()`
(`AmsBackendCfs::on_print_lifecycle_changed`). A job with no fault sends nothing, and the Fork
dialect has no clear to send.

**A runout with no box fault still gets guidance.** The CFS declares
`raises_runout_fault_during_job`, so HelixScreen's runout guidance waits for the box's own
fault on a paused print. The box speaks only from `BOX_CHECK_MATERIAL_REFILL`, which runs
after Klipper's `PAUSE`; a `PAUSE` macro that errors (a K2's stock `PAUSE_EXTERNAL` reading
`printer.fan` on a machine with no `[fan]`) ends the script before it, and the box says
nothing. When no CFS fault dialog is on screen or has appeared within the CFS's
`runout_fault_grace_s` (30 s) of the pause, and the box is not moving filament or holding
an auto-refill backup for the loaded lane, the guidance shows
(`include/runout_surface_ownership.h`). A gcode or macro error dialog is not the box's
fault and does not hold the guidance back.

The 30 s grace (`AmsBackendCfs::kTraits`) is the K2's time from the pause sample to the box's give-up line, read from
the stock `printer.cfg` and `gcode_macro.cfg`: Klipper waits `pause_delay` (0.5 s, unset so
default), then `PAUSE_EXTERNAL` waits out the queued print moves (`M400`, up to 2 s of
lookahead), retracts 3 mm (0.7 s), lifts Z to 50 mm at 10 mm/s (up to 5 s) and runs
`BOX_GO_TO_EXTRUDE_POS`, `BOX_NOZZLE_CLEAN` and `BOX_MOVE_TO_SAFE_POS`; the runout gcode
then purges 30 mm at F600 (3 s). That is 11.2 s before the park and wipe, which have not
been timed on hardware, so the grace leaves them more than half of it.

### Bypass / external spool

Supported, with a different mechanism per dialect. `supports_bypass` starts `false`
in the constructor and converges on the first full box frame in `handle_status`:

- **Flat schema:** true only when the Fork dialect is identified (`api_version == 1`)
  AND the payload carries an `external: true` entry (`find_external_slot_index()`,
  latched into `external_slot_index_`). An unidentified Flat module keeps bypass off —
  same rule as `reject_if_flat_schema`, no verified command means no button.
- **Stock schema:** true on the first full box frame that names a connected unit. Every
  stock CFS machine pairs the external holder with the `filament_switch_sensor
  filament_sensor` we already subscribe to, which is all the sensor-derived rule below
  needs. A frame with no unit leaves it false: see § No CFS on the bus.

`enable_bypass()` / `disable_bypass()` consult `bypass_available_for()` (the
`force_bypass_controls` override folds in like every other backend):

- **Fork:** `enable` selects the external slot, `BOX_SELECT_SLOT SLOT=<external_slot_index_>`
  with print mapping and `T<external_slot_index_>` without (§ Fork API revisions). The
  port's own box.py owns the whole attended flow (heat →
  wastebin → wait up to `EXTERNAL_WAIT = 30 s` for insertion → feed → flush). `disable`
  while engaged dispatches `BOX_UNLOAD`, whose external branch ejects and then waits
  for the user to pull the filament clear. Engaged state is firmware-reported:
  `loaded_slot` naming the external entry maps to the `-2` sentinel in
  `parse_flat_box_status()`.
- **Stock:** no Klipper-side command loads from the holder (Creality's own screen drives
  the box over RS-485; its Klipper-lane traffic for this is only
  `BOX_ENABLE_CFS_PRINT ENABLE=1/0` via `gcode/script` — verified from the master-server
  string tables in both OTA images). `enable` sends `BOX_ENABLE_CFS_PRINT ENABLE=0` (the
  box must stand down, or a print-file tool change / its runout refill can drive bay
  filament into the tube the external spool occupies), latches `bypass_declared_`, and
  `derive_stock_bypass_locked()` maps toolhead-sensor filament with no active lane to the
  `-2` sentinel. `disable` re-arms with `ENABLE=1` and drops the declaration once Klipper has
  run it: if it is refused, bypass stays on and the toggle can be turned off again.

Two deliberate subtleties in the stock derivation:

- **It is armed by the declaration only.** "Filament at the toolhead, no active lane" is
  also the #1199 state where the box drops its lane report while bay filament stays
  threaded — that state must stay `-1`, and only the user's toggle says the next
  filament the sensor sees belongs to the holder.
- **`is_bypass_active()` is `current_slot == -2 || bypass_declared_`.** After the user
  pulls the external filament back out, the sentinel clears but the declaration stands
  until the toggle is turned off — matching what the sidebar toggle shows.

The declaration lives in Moonraker, as the `cfs_bypass_declared` key in HelixScreen's own
`helix-screen` namespace (`FilamentSlotOverrideStore::save_key_async`; not in `lane_data`, whose
every value OrcaSlicer reads as a record), because the box cannot
hold it: on a K2 Plus `enable` returned to 1 by itself across a restart, with no host command,
while the external spool was still feeding, so `enable` is not read as the declaration.
`enable_bypass`/`disable_bypass` write it true and false, a lane load that re-arms the box
writes it false, and so does the drift guard below (a bay named active). It is written false
rather than deleted, and a poll that finds it missing writes it false once while no write of
this client's is pending, because Moonraker logs every get of a missing key as a request error. It is read beside the lane
records on every refresh and poll (`AmsBackendCfs::refresh_backend_keys`), so a restart
and every other HelixScreen on the printer see the same declaration. A value this client wrote holds
until a read returns it or the write fails (`bypass_declared_unconfirmed_`), so a read that
left before the write landed cannot flip the toggle back.

### Maintenance section

| Action | Sends |
|--------|-------|
| **Refresh RFID** | `BOX_INFO_REFRESH ADDR=<unit> NUM=15` for every connected unit, then a fresh `box` query |
| **Clean Nozzle** | `BOX_NOZZLE_CLEAN`, or `NOZZLE_CLEAN` on the Fork dialect |
| **Communication Test** | Fork boxes with per-box readings only (§ Fork API revisions) |

The box does not read a tag when a spool goes in, so the backend sends
`BOX_INFO_REFRESH` for the inserted bay on its own (#1077).

### Calibration section

The device operations' **Calibration** section holds one-at-a-time actions that move
the machine (`calibration_in_flight_` locks them, `refuse_motion_if_printing()` refuses
during a print or pause). What it lists depends on the dialect and the printer's macros:

| Action | K1 stock | K2 stock / Kalico port |
|--------|----------|------------------------|
| **Calibrate Cutter** (`cfs_cutter` flow) | `BOX_FIND_CUT_POS` | `CALIBRATE_CUT_POS`, when the printer defines that `gcode_macro` or runs the Kalico port |
| **Calibrate Purge Chute** (`cfs_purge_chute` flow) | `BOX_CUSTOM_COMMAND` steps | none |
| **Tension Belts** (`cfs_belt_tension` flow) | none | `BELT_TENSION`, when the printer defines that `gcode_macro` and has motorized tensioners (`belt_mdl` objects) |

Stock K2 firmware defines both macros: `CALIBRATE_CUT_POS` homes if needed and wraps
`MOTOR_CHECK_CUT_POS`; `BELT_TENSION` homes X/Y if needed, parks with
`BOX_MOVE_TO_SAFE_POS`, turns the steppers off and runs `BELT_MDL_SET MDL_NAME=mdlx|mdly
MDL_N=140`. The Kalico port's `BELT_TENSION` calls `BELT_TENSION_SET AXIS=X|Y TENSION=140`
and its `CALIBRATE_CUT_POS` is a Python command, which no macro list shows, so it is recognized
by Kalico with the `motor_control` and `box` objects (`k2_cutter_calibration_available()`). Both macros read `AXES`, but they disagree on `AXES=XY` (stock runs X
alone), so HelixScreen sends `BELT_TENSION` bare, which tensions both axes on each (#2059).
The cutter and belt flows share one status line under the buttons
(`ui_xml/components/cfs_cutter_status.xml`).

### No CFS on the bus

Stock K2 firmware registers `box` whether or not a CFS is attached. With none, every
address `T1`..`T4` reads `state: "None"` and the box's own `state` reads `"disconnect"`, so
the parse finds no unit (#1904). The backend
still runs, because it owns the external-spool load and unload, and it reports the
machine through `AmsSystemInfo::external_spool_only`:

- `converge_external_spool_only_locked()` sets it when no unit has been seen this
  session and the box's `state` (from the merged frames) is `"disconnect"`, provided the
  bus has settled. A K2 with a CFS publishes that same frame for about 30 s at every boot,
  until discovery reaches its unit (§ Boot sequence and the address table in
  `printer-research/CREALITY_CFS_K2_INTERNALS.md`, #1933). So at start and on every
  Klipper restart the backend reads printer.cfg's address table
  (`configfile.settings.auto_addr.mb_addr_table_uniids`, `cfs::has_registered_unit`):
  - no registered unit, or no table: settled, so `"disconnect"` decides at once (#1904);
  - a registered unit: unsettled until it reports or `kRegisteredUnitSettle` (90 s, more
    than twice the measured 38 s) has passed since the start, so a CFS unplugged since
    printer.cfg last saved it still ends single-spool;
  - query not answered yet at a start: unsettled, with the same 90 s bound. A Klipper
    restart keeps the last answer until the new one lands, and opens a new 90 s window.

  The box's `"None"` state, which every Klipper start publishes before discovery, leaves
  the last `"disconnect"` or `"connect"` reading standing, so a K2 with no CFS stays
  single-spool through a `FIRMWARE_RESTART` or `SAVE_CONFIG`.

  A bare `state` delta counts as a full frame so the verdict follows it. A unit seen once
  keeps its place in the list when a later frame drops it, so the flag cannot return on a
  unit that went briefly quiet. A unit coming online clears it, and clears a `-2` the
  declaration does not hold.
- `supports_bypass` stays false (the toggle would have no other side), and
  `is_bypass_active()` is true. Load therefore falls through to `LOAD_MATERIAL` and
  unload stays on the backend's bypass script, `QUIT_MATERIAL` plus the long retract
  (§ CFS bypass in `FILAMENT_MANAGEMENT.md`).
- `derive_stock_bypass_locked()` is armed without a declaration: with no bay to claim
  the filament, the toolhead sensor alone says whether the spool is loaded.

`AmsState` presents no filament system for such a backend
(`AmsSystemInfo::presents_filament_system()`): `ams_type` reads `NONE`, `ams_slot_count`,
`ams_supports_bypass` and `ams_has_device_ops` read 0, and `is_available()` is false. The
filament panel then shows its external-spool row and the home grid drops the slot and
bypass widgets, while `ams_action` and `ams_filament_loaded` stay live so the panel's
Load and Unload track their progress.

The toolhead switch, `filament_switch_sensor filament_sensor`, is claimed at discovery as the
CFS's own (`AmsBackendCfs::owns_filament_sensor`). Once the backend reports the empty bus,
`AmsState::filament_hardware_absent()` releases that claim: the sensor appears in
Settings > Sensors and the filament sensor wizard, and can be given the runout role. Until
the first frame answers, the claim holds, and hardware validation keeps it throughout, so
no "sensor available" toast offers it.

`box.enable == 0` is not this state. It is what the stock bypass declaration sends, and
a box stood down that way still has its unit. `HELIX_MOCK_CFS_BOXES=none` reproduces the
empty bus under `--test`.

### Known limitations on K1

Full mechanism for each of these, with sources and evidence tiers:
**[CREALITY_CFS_K1_INTERNALS.md](printer-research/CREALITY_CFS_K1_INTERNALS.md)**.

The full `BOX_*` command surface is read directly out of the shipped extension in
`CR4CU220812S11_ota_img_V2.3.5.34`, so the items below rest on the artifact rather than on
inference. What the backend already handles on K1:

- `BOX_SAVE_FAN`/`BOX_RESTORE_FAN` are in the K1 envelope, with the matching error unwind (#1278).
- All **four** runout give-up literals are matched, including `no tray with ingredients found`
  and `no auto refill`, so those paths raise the runout modal.
- `BOX_MODIFY_TN` persists silently and applies to the slicer's `T0`-`T15`, the entrypoint that
  resolves `Tnn_map`.
- **Phase verification.** The primitives record and queue failures instead of raising, so a whole
  sequence can return success while nothing moved. `judge_job_locked()` checks the toolhead filament
  switch against the operation's latched intent and raises a fault through `current_error()`
  when they disagree, on every dialect. See [CREALITY_CFS_K1_INTERNALS.md](printer-research/CREALITY_CFS_K1_INTERNALS.md#failures-are-deferred-not-raised--fixed-host-side-verification).

**Still open:**

- **`BOX_ERROR_CLEAR` opening every sequence discards queued retry work** — reviewed and
  kept: a user-initiated load wants a clean slate, and `BOX_TNN_RETRY_PROCESS` is deliberately
  not wired to a button because it can resume a paused print as a side effect.
- **Resume swallows the entire K1 body:** seven commands no-op during resume handling. Phase
  verification reports it, but it cannot be blocked up front: neither
  Klipper nor the box publishes a "resuming" state, and gating on "paused" would break
  loading filament during a runout pause.
- **Swap flush is a deliberate choice, not a bug.** `swap_gcode()` emits a bare
  `BOX_MATERIAL_FLUSH`, matching the firmware's own `BOX_LOAD_MATERIAL_WITH_MATERIAL` macro.
  The color-aware `BOX_MATERIAL_CHANGE_FLUSH LAST_TNN=<old> TNN=<new>` exists and is what the
  internal `T*` path uses, but adopting it changes purge length on unowned hardware and adds a
  blockage failure mode, so it needs a K1 + CFS to settle.
- `BOX_MODIFY_TN_DATA` syntax is confirmed correct — `PART` values are the
  tn_data.json field names. Writing the `-1` sentinel (Clear Spool, an emptied field), a
  generic `0`-prefix code the box never reported, and `PART=remain_len` are unverified on
  hardware.
- `BOX_LOAD_MATERIAL_WITH_MATERIAL` and `BOX_QUIT_MATERIAL` (K1 high-level orchestrators) are not used; HelixScreen drives the primitives directly to keep behavior parallel between the two backends.
- Bed-area shrink for the rear-mounted K1 CFS upgrade (~5 mm Y) is not yet applied via the printer database.
- Hardware validation for K1/K1C is pending — track via [#968](https://github.com/prestonbrown/helixscreen/issues/968).

---

Part of the filament system - see [FILAMENT_MANAGEMENT.md](FILAMENT_MANAGEMENT.md) for the shared architecture, slot metadata, and endless spool model.
