# AD5X IFS (FlashForge Adventurer 5X) Filament Backend

The FlashForge Adventurer 5X 4-lane Intelligent Filament Switching (IFS) system runs on
a separate STM32 MCU and is supported on two firmwares: ZMOD (v1.7.0+) and the
standalone IFS module extracted from it (ships in Forge-X — see "The standalone IFS
module" below). Topology is
`PathTopology::LINEAR` - the ports merge at a single combiner before the toolhead. An IFS
Jacker raises the port count past four (see "IFS Jacker" below).

## AD5X IFS (FlashForge Adventurer 5X)

> **Status: TESTING** — This backend is functional but not yet fully supported. It is available for user testing and feedback. Please report issues via GitHub.

The AD5X has a 4-lane Intelligent Filament Switching (IFS) system controlled by a separate STM32 MCU. HelixScreen supports it through ZMOD firmware (ghzserg's Klipper mod for FlashForge printers).

> **Required firmware**: [ZMOD open-source firmware](https://github.com/ghzserg/zmod) **v1.7.0 or newer** (v1.7.0, Mar 2026, is the first release with explicit HelixScreen integration via `DISPLAY_OFF HELIX=1`). Hard minimum: v1.6.2 (Oct 2025), when the `less_waste_*` `save_variables` plumbing first appeared via the bambufy plugin — older versions are missing the slot-color/material surface we read.
>
> Note: this is ZMOD's own version, not FlashForge stock firmware. ZMOD supports a discrete list of stock AD5X main versions (1.1.7 through 1.2.3, 3.0.3, 3.0.9, 3.1.0 ceiling) and requires a factory restore to a listed image before install — new units ship above the ceiling. Details and commissioning traps: `printers/FLASHFORGE_AD5X_SUPPORT.md` § "Firmware Quirks and Operating Rules".

### Detection

IFS is detected via `filament_switch_sensor _ifs_port_sensor_{1-4}` or `filament_motion_sensor _ifs_motion_sensor_{1-4}` in `printer.objects.list`. The leading space in sensor names is intentional — it's a Klipper object naming convention.

Detection is gated by `!has_mmu_` — if Happy Hare or AFC is already detected, IFS sensors are ignored (priority: HH > AFC > IFS).

Z-Mod's built-in AFC emulation (mod setting `AFC=1`) publishes `AFC`, `AFC_IFS <unit>` and `AFC_lane lane1..N` beside `zmod_color`. Those are Z-Mod's own lane picker in AFC's shape, not the AFC project, so `PrinterDiscovery::parse_objects` hands the printer back to this backend (`has_zmod_afc()` without the Creator 5 changer fingerprint): `zmod_color` and the IFS sensors are there whatever `AFC` says, so the setting changes nothing on screen. Its lane count follows `zmod_color.color_limit`, the same number this backend reads (below).

### IFS Jacker: more than four ports

[IFS Jacker](https://github.com/ninjamida/ifs-jacker) is an RS-485 splitter that joins two or more IFS units on the AD5X's one IFS port. The firmware talks to it as one IFS with 8, 12 or 16 channels: its F13 answer carries `channel_count`, the [ifs_jacker plugin](https://github.com/ninjamida/ifs_jacker_plugin) hands that to `zmod_ifs.update_color_limit()` about 30 s after Klipper starts (a `color_limit` line in `[zmod_ifs]` does the same by hand), and from then on Z-Mod sizes everything by it: `zmod_ifs.Ports` and `zmod_color.slots` carry one entry per port, `ffmColor<N>`/`ffmType<N>` run to N, and every lane command (`INSERT_PRUTOK_IFS PRUTOK=`, `A_CHANGE_FILAMENT CHANNEL=`, `IFS_F11/F24/F39 PRUTOK=`, the print start's `tools`) takes the port number past four unchanged, bounded by `color_limit` ([zmod_ifs.py](https://github.com/ghzserg/z_ad5x/blob/1.7/.shell/zmod_ifs.py), [zmod_color.py](https://github.com/ghzserg/z_ad5x/blob/1.7/.shell/zmod_color.py)).

The backend follows that count. Both objects publish `color_limit`; `AmsBackendAd5xIfs::apply_port_count_locked()` clamps it to 4..16 (`ad5x::clamp_port_count`: never fewer than one IFS, never more than the 16-tool table) and regroups the slot registry four ports to a unit, `IFS 1`, `IFS 2`, ..., which is how Z-Mod's own AFC panel groups them ([zmod_afc.py](https://github.com/ghzserg/z_ad5x/blob/1.7/.shell/zmod_afc.py), `_units`). Slot names are the port numbers, so a lane keeps its state across the regroup; a shrinking count clears the lanes it drops. Until the count arrives the backend has four ports, so lanes 5+ appear when the jacker is detected, not at connect. The count only arrives through the status objects: Z-Mod drives more than four channels from 1.7.1 (z_ad5x#10) but publishes `zmod_ifs` / `zmod_color` (and with them `color_limit`) from 1.7.3 (z_ad5x#12), so a Jacker on 1.7.1 or 1.7.2 stays at four lanes here. A remembered seated lane is kept up to lane 16 at start and checked against the count when it is used, since the count arrives after the restore.

What stays four wide: the lessWaste/bambufy `_tools` table (its "no port" value is 5, so it cannot name lane 5; a pick past lane 4 is stored unmapped there), the plugins' `_ifs_port_sensor_<N>` sensors and color arrays, and the Forge-X `[ifs]` module path (one IFS). Native Z-Mod with its status objects is the supported jacker setup.

### The standalone IFS module (Forge-X)

The IFS logic was extracted from zmod into a drop-in module (Python plugins plus
one gcode file; ships in Forge-X, runs on any klipper host). It speaks a
first-class Moonraker surface, and the backend switches to it wholesale the
moment a status frame carries either object (`ifs_module_live_`):

| Source | Data |
|--------|------|
| `ifs` object | `connected` / `error` / `activity` (`polling`/`ready`/`clamped`/`loading`/`unclamping`/`unloading`/`driver_error`) / `active_channel` (the F13 chan — same stickiness as zmod's Chan) / `loaded_channels` (silk bitmask decoded; the presence authority) / `pending_insert_channels` / `params` |
| `ifs_materials` object | `slots` dict — STRING keys, `#RRGGBB`/`#RGB` colors, per-material handling `temp` — a view onto the same Adventurer5M.json `zmod_color` reads, re-read on mtime change and pushed as a diff |
| `save_variables.ifs_loaded` | The module's own success-confirmed lane-in-nozzle record (written at the end of `IFS_LOAD`/`IFS_UNLOAD`, survives restarts). Stronger than `active_channel`, which also tracks cold ejects — the client just reads it |
| `filament_switch_sensor toolhead` | The module's ADC-classified toolhead switch, registered under a stock name — the head-presence authority (feeds the same `parse_head_sensor` path as zmod's `head_switch_sensor`) |

`loaded_channels` and `active_channel` are folded into the same
`ZColorSilentResult` the zmod objects and macro responses use, so every seated-
channel guard, presence corroboration, and external-edit baseline applies
unchanged. `ifs_loaded` overwrites `seated_chan_` directly, and once the module has
published it, it stays the seated lane on every module frame (`active_channel` included),
unless a lessWaste/bambufy plugin runs beside the module: its swaps need not run
`IFS_LOAD`, so that rig keeps following `active_channel`.
The remembered seated lane (the `ifs_seated` key in the `helix-screen` namespace) mirrors it instead of
feeding the cold-boot floor: on the module, `active_channel=0` with a loaded head is the
normal idle state, not a firmware that forgot its lane (#1897).

**Ops and writes route to the module's macros** once live:

| Action | Command |
|--------|---------|
| Load | `IFS_LOAD SLOT={n}` (resolves its own heat from the slot's material; self-unloads the outgoing lane) |
| Toolhead unload | `IFS_UNLOAD SLOT={n}`; bare only when nothing names a lane. With no active slot the backend finds the lane itself or asks the user; see "Unload with no lane named" below |
| Lane eject | `IFS_EJECT SLOT={n}` (replaces the zmod `IFS_F24`/`F11`/`F39` sequence). Ejecting the lane `ifs_loaded` names also clears the extruder, which needs a temperature: an unlabeled lane gets `TEMP=` (the nozzle target from 150C, else 220C), a labeled one leaves it to the module's material |
| Tool change | `T{n}` — the module maps T0..T3 to slots 1..4 itself, so the identity tool map is firmware truth |
| Material/color edit | `IFS_SET_MATERIAL SLOT={n} TYPE=… COLOR=7EC8E3` (bare hex — klipper's parser eats `#`; the module re-prefixes) |
| Recover and Reset / Cancel | `IFS_RESET_DRIVER` / `IFS_STOP` |

**Both ZMOD polls stand down** on the module (#1344: `ifs_loaded` carries what the zmod objects lack, the
seated lane that `FFMInfo.channel` names): no `Adventurer5M.json` HTTP poll, no `GET_ZCOLOR` /
`IFS_STATUS` round trips — neither command exists on that firmware, and
`ifs_materials` pushes file changes by subscription.

The board's `activity` is the only word on an operation HelixScreen did NOT start (a slicer's
`T1`, a console `IFS_LOAD`): `loading`/`unloading` show from IDLE, `ready` ends them, and
`driver_error` raises ERROR with the module's own error text. While a job of ours runs, its steps
show instead and only the script's answer ends it; a driver error then shows once the job is over.
An activity reported for 90 s without a change counts as stuck and shows ERROR (`action_budget()`).

### State Sources

Stock zMod owns two Klipper objects — `zmod_ifs` and `zmod_color` — that hold the authoritative per-channel state. From 1.7.3 both publish a `get_status()`, which the backend subscribes to (`src/printer/ams_backend_ad5x_ifs_status.cpp#apply_zmod_status_objects`); before that they are `printer.lookup_object()`-only and Moonraker cannot see them. The rest of what Moonraker exposes depends on whether the lessWaste / bambufy plugins are installed.

**Shared (stock zMod and plugins both provide):**

| Source | Data | Notes |
|--------|------|-------|
| `filament_switch_sensor head_switch_sensor` | Toolhead filament presence | Authoritative NOZZLE/TOOLHEAD indicator |
| `filament_motion_sensor ifs_motion_sensor` | Filament moving **post-hub**, inside the IFS | Single boolean on stock zMod. It is **not** at the toolhead, but the backend reads it as the head reading (`parse_head_sensor()`), so a reading draws the path to the nozzle. Replaced by per-port sensors when plugins are installed. |
| `Adventurer5M.json` (Moonraker file API) | Per-channel color + material type | Polled + re-read on sensor edges / gcode responses. Moonraker sends no push for it; the HelixPrint Moonraker plugin can (below). Poll cadence 5 s idle / 30 s while printing — see "Polling caution" below. |

**Plugin-only (lessWaste / bambufy) — the Moonraker-visible export of `zmod_ifs` / `zmod_color`:**

| Source | Data | Plugin delta over stock zMod |
|--------|------|------------------------------|
| `filament_switch_sensor _ifs_port_sensor_{1-4}` | Per-port HUB presence (4 booleans) | Wraps `zmod_ifs.ifs_data.get_port(port)` — invisible to Moonraker otherwise |
| `save_variables.<prefix>_colors` / `_types` | Atomic per-port color + material | Subscribable; stock requires json polling |
| `save_variables.<prefix>_tools` | 16-element tool→port map | Not exposed on stock zMod |
| `save_variables.<prefix>_current_tool` | Active tool index (-1 or 0-15) | Stock: `zmod_color.get_current_channel()` (lookup-only) |
| `save_variables.<prefix>_external` | Bypass / external mode flag | Stock: `zmod_color.get_printer_data_detail().indepMatlInfo` (lookup-only) |
| `_IFS_VARS` gcode macro | Atomic writes of the above | Stock lacks this; a slot edit there goes into `Adventurer5M.json` alone |

Prefix is `less_waste` (the lessWaste plugin) or `bambufy` (the bambufy plugin); the schema is identical. Auto-detected from whichever keys are present. **Neither prefix comes from stock zMod** — the table above is the plugin-only column, and the `less_waste_*` plumbing first appeared in zMod v1.6.2 *via* the bambufy plugin framework, not in the firmware itself. A stock-zMod machine has no `save_variables` rows under either prefix.

**Forge-X port (`[ifs]` module):** the second firmware stack this backend serves. Machines on our Forge-X port carry a first-class Klipper module (`[ifs]` in printer.cfg, `printer.ifs` over Moonraker) that owns the slicer-tool → lane table and echoes it live:

| Source | Data | Notes |
|--------|------|-------|
| `printer.ifs.tool_map` | The live tool→lane table | `{"0": 1, "1": 2, "2": 3, "3": 4}` — keys are STRING 0-based tool numbers (the `T<n>` a slicer writes; a JSON object's keys are strings whatever Python held), values are INT 1-based lanes (the number `IFS_LOAD SLOT=` speaks). Published from construction, complete table per frame; entries a frame omits unmap. Presence of this field is one of the remap signals — see "Tool remapping" under G-code Commands |

The module's map is **per-print state**: identity until `IFS_MAP_TOOL` rewrites an entry, kept across pause/resume, cleared when the print ends, never persisted (a klippy restart loses it). `firmware_default_routing()` therefore answers identity on a wire-table rig — a per-print table is not a standing default. ZMOD machines never publish this object; their remap path is the `_IFS_VARS` contract in the tables above.

> **Upstream wishlist:** the status objects do not carry `FFMInfo.channel`, so the `Adventurer5M.json` poll goes on beside them (`handle_status`). A field for it would let HelixScreen drop the poll. On a Z-Mod before 1.7.3, presence comes from the console round trips below.

> **Sensor-location correction:** the `ifs_motion_sensor` sits **inside the IFS immediately after the hub**, not at the toolhead. The current backend routes it through `parse_head_sensor()` as a simplification; mapping it to `PathSegment::OUTPUT` would need the toolhead switch for `filament_loaded`.

#### The two data sources, and which one owns what

On native ZMOD (no lessWaste / bambufy plugin) the backend reconciles **two** independent reads. They answer different questions and must not be confused — conflating them is the root of the resurrection bug documented below.

| Source | Transport | Question it answers | Code |
|--------|-----------|---------------------|------|
| `Adventurer5M.json` `FFMInfo` | Moonraker `download_file("config", "Adventurer5M.json")`, 5s content-compare poll, or the HelixPrint plugin's push | What **color / material** is *assigned* to each channel (persisted metadata) | `parse_adventurer_json()`, `poll_adventurer_json()`, `apply_json_content()`, `note_json_content()` |
| `GET_ZCOLOR SILENT=1` and `IFS_STATUS` | gcode console, on-demand | Which lanes **physically have filament** (RS-485 silk sensor) + the active lane | `query_zcolor_silent()`, `src/printer/ad5x_status_parse.cpp#parse_zcolor_silent`, `apply_zcolor_result()` |

**`Adventurer5M.json` `FFMInfo` has NO per-channel presence field.** It carries `ffmColor{1-4}` / `ffmType{1-4}` plus an active `channel`, and those colors **persist across unload/eject** — zmod never blanks `ffmColorN` when a lane is emptied. So a non-empty `ffmColorN` means "this channel was *assigned* this color", **not** "filament is loaded here". (Field-proven on raza616's hardware: he ejected *and* unloaded channel 1, yet `ffmColor1` stayed populated; a live `IFS_STATUS` reported `Ports:[F,T,T,T]` while the JSON still had `ffmColor1` set — the JSON simply does not track presence.)

**`GET_ZCOLOR SILENT=1`** is the silk-sensor truth. Text format (every line `// `-prefixed), parsed by `src/printer/ad5x_status_parse.cpp#parse_zcolor_silent`:

```
// Extruder: 3: PLA/2750E0 | IFS: True   <- summary: active lane, its mat/hex, IFS-mode flag
// 1: PLA/FFFFFF                          <- one row per LOADED slot (silk-detected)
// 3: PLA/2750E0
```

- Summary `Extruder: None (N)` = nothing at the hotend; `Extruder: N: MAT/HEX` = slot N is feeding the head. The `(N)` paren form carries the current channel.
- A **missing slot number = empty** — zmod filters slot rows by `hasFilament` from the RS-485 `silk_state` bitmask, so an absent row is the presence signal for "this lane is physically empty".
- Slot body is `MATERIAL`, `MATERIAL/HEX`, or `MATERIAL/NAME/HEX`. Material is everything before the first `/`; hex is everything after the **last** `/`. A response with slot rows but no `/HEX` is flagged `is_old_format` (pre-zmod-`ad2802ab`, Apr 2026) — presence only, colors still come from JSON.
- A response whose lines contain `action:prompt_` means **old zmod returned the interactive dialog instead of silent text** → `is_prompt_fallback` (see presence-ownership rule below).

**`IFS_STATUS`** (zmod_ifs.py `cmd_IFS_STATUS` → `ifs_data.get_values()`) ships in zmod 1.7.1 and is sent beside every `GET_ZCOLOR` query (`query_zcolor_silent()`); its line lands in the same response buffer and `parse_zcolor_silent` reads it. It returns clean JSON:

```json
{"State": 4, "Ports": [false, true, true, true], "Silk": 14,
 "Chan": 4, "Insert": 0, "NeedInsert": false, "Stall": false, "stall_state": 0}
```

`Ports[i]` is `(silk_state >> i) & 1`: the same RS-485 bits `GET_ZCOLOR` filters on, but already decoded to booleans. `Chan` is the seated port, and it persists at the loaded port while idle, unlike `GET_ZCOLOR`'s `Extruder:` view. Once a `Ports` array has been seen (`ifs_status_ports_seen_`), it is the presence authority on native ZMOD (plugin installs keep their per-port sensors), and it works even where `GET_ZCOLOR SILENT` degrades to a prompt. From 1.7.3 the same bits also arrive by subscription, as `zmod_ifs.Ports`.

#### Presence ownership rule

> **`Adventurer5M.json` never owns presence while a live source exists.** zmod persists
> `ffmColorN` / `ffmTypeN` across unload and eject and never blanks them, so "non-empty color
> == present" would resurrect an emptied lane on every content-changed poll (raza616's report:
> editing channel 4's color in zmod brought back emptied channel 1 with its stale color, #981).

`parse_adventurer_json()` infers presence from the file only when nothing live competes: no
per-port sensors (`has_per_port_sensors_`), no `IFS_STATUS` `Ports` seen
(`ifs_status_ports_seen_`), and `GET_ZCOLOR SILENT=1` known not to work
(`zcolor_silent_supported_` latched false, which happens on pre-SILENT zmod where the query
returns a prompt dialog; `apply_zcolor_result()` sees `is_prompt_fallback`). That is the
`if (!has_per_port_sensors_ && !zcolor_silent_supported_.load() && !ifs_status_ports_seen_.load())`
block: a non-empty color is present, an empty color while IDLE is an eject.

Otherwise `apply_zcolor_result()` (the RS-485 silk read) or the `Ports` bits own presence, and
the JSON parse refreshes colors and materials only, and not even those for a lane the live
source holds present once a SILENT reply is confirmed (`zcolor_silent_confirmed_`) or a `Ports`
array has been seen. Every JSON content change schedules a `GET_ZCOLOR` right after the parse
(`apply_json_content()` calls `schedule_zcolor_query()`), so silk-truth presence re-establishes on the same event.

A present-to-absent transition drops presence only: the lane-to-Spoolman link is kept across an
empty lane, as on AFC and Happy Hare (#1071).

> **A color that arrives before presence waits.** An external color or type change read while the
> lane does not read present leaves the baseline where it was, so it reaches `lane_data` with the
> first reading that shows the lane present (`check_external_color_change()`,
> `check_external_type_change()`).

**save_variables keys** (all prefixed `less_waste_`):

| Key | Type | Example |
|-----|------|---------|
| `less_waste_colors` | string[] | `['FF0000', '00FF00', '0000FF', 'FFFFFF']` |
| `less_waste_types` | string[] | `['PLA', 'PETG', 'ABS', 'TPU']` |
| `less_waste_tools` | int[16] | `[1, 2, 3, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5]` |
| `less_waste_current_tool` | int | `0` (T0), `-1` (none) |
| `less_waste_external` | int | `0` (IFS mode), `1` (bypass/external) |

Tool mapping: array index = tool number (T0-T15), value = physical port (1-4, 5=unmapped). The backend holds an unmapped tool as `ad5x::kUnmappedPort` (0) and translates the plugin's 5 at the parse and in `build_tool_map_value()`.

#### IFS link down (`zmod_ifs.available`)

The IFS talks to the printer over a serial link. When it stops answering, Klipper logs `IFS is not available` and Z-Mod publishes `zmod_ifs.available: false`, while `Ports`, `Chan` and `RawData` keep the reading from before the drop (#2240). `ad5x::read_ifs_status_object()` reads the field into `ZColorSilentResult::ifs_available`; a frame without it (older Z-Mod, or a diff frame where it did not change) says nothing, so the IFS stays available until a frame says otherwise.

`AmsBackendAd5xIfs::note_ifs_available()` records the transition and logs it once (warn going down, info coming back); the `IFS_STATUS` poll path feeds it too. Going down also marks the port reading stale. The IFS counts as answering (`ifs_answering()`) only when `available` is true and a port reading has landed since it came back. While it does not answer:

- `get_system_info()` reports its unit(s) `connected = false`, so the filament screens show the existing Disconnected chip (`ams_all_units_disconnected`, `ams_viewed_unit_disconnected`).
- `apply_zcolor_result()` drops the `Ports` and `Chan` of frames that arrive while `available` is false. Lanes read `UNKNOWN`, `slot_insert_presence()` answers nullopt, and `get_slot_filament_segment()` answers NONE, so the tube stubs go neutral. `get_filament_segment()` reads the toolhead the same way. The seated lane is the exception: it stays LOADED, its tube filled to the head, while the toolhead reads filament by `head_filament_` or the head switch pair (`head_reads_loaded_locked()`; the motion sensor alone reads idle on a loaded lane).
- The backend implements `IUnitLink` (`include/ams_unit_link.h`): `link_refusal()` answers `AmsErrorHelper::unit_offline()`, read through `unit_link_refusal()`. It is one classification with three readers. The op gate refuses with it: `AmsSubscriptionBackend::ready_for_locked()` for load, unload, tool change, eject, reset, clear fault and bypass, `plan_job_locked()` for recover, and `claim_filament_op()` also where a backend skips the busy check. A clear fault still drops a failure of our own command from the screen. `read_filament_head_view()` / `compute_machine_op_gating()` gray the sidebar's and the slot menu's actions and put its `user_msg` in the hint under them. `AmsState::collect_available_slots()` puts it in `AvailableSlot::unavailable_reason`, so the preflight check names it instead of calling the lane empty.
- A runout raised while the IFS does not answer offers no Load (`INSERT_PRUTOK_IFS`) and no Recover, and its detail ends with the link refusal. The modal's buttons go straight to `execute_gcode`, past the op gate, so this is where they are kept out. A dialog already on screen when the link drops loses them too: `AmsErrorBridge::refresh_shown_lane_actions()` withdraws every button the standing fault stops offering, and `RecoveryModalPresenter::on_recovery_tapped()` refuses a tap on one with the link refusal as its toast. Going offline raises no ERROR of its own.
- Cancel is not refused for the link. It is refused while a Z-Mod filament change is under way (`can_cancel_operation()`, the rule the Cancel button follows). During a load or unload of ours it stays offered: the command waits behind the running script, but the screen is free at once (`JobPlan::frees_screen`), and the script's answer still ends the operation unless a newer one began. A Cancel while the toolhead homes for the load keeps the load from being sent at all. Z-Mod's `IFS_UNLOCK` is `IFS_F18`, whose `send_command_and_wait` yields to Klipper's reactor and raises a G-code error after its timeout (10 s, then `_recover()`'s `IFS_F112` + `IFS_F18`, each bounded). Klipper never hangs, but its G-code queue is held for about 25 s, so a cancel during a print with the IFS dead stalls the print's motion that long.

When `available` comes back true the lanes stay `UNKNOWN` and refused until a port reading lands: the frame saying so is a diff that does not resend Ports that did not change. The backend queries `zmod_ifs` / `zmod_color` whole (`refresh_zmod_status_objects()`); a failed answer, or one without Ports, is asked again after 2, 5 and 10 s (`kIfsRefreshRetryDelaysMs`), and after that the lanes wait for the next frame that carries Ports.

#### Polling caution: IFS contention and print-time backoff

Two upstream-documented platform properties bound how hard HelixScreen may lean on the
IFS ([upstream-doc]; full write-up incl. attribution in
`printers/FLASHFORGE_AD5X_SUPPORT.md` § "Firmware Quirks and Operating Rules"):

- **The IFS is shared with the native display.** Errors result when the native screen
  and a mod access IFS simultaneously; most IFS settings only work with the native
  screen disabled (`DISPLAY_OFF`), and `DISPLAY_OFF_TIMEOUT=10` mitigates. HelixScreen
  runs in alternative-screen mode (`DISPLAY_OFF HELIX=1`), which is the supported
  configuration — but the constraint is why this backend polls where it can and never
  drives the IFS from two paths at once.
- **Host work during toolhead motion is hair-trigger.** Forge-X's own regression
  harness had to stop screenshotting during motion to avoid 'Timer too close'
  shutdowns (Forge-X commit `46c75cb`, 2026-08-12) — the same TTC cluster that keeps
  the AD5X MCU on Klipper 12.

That is the external rationale for the print-time poll backoff: the
`Adventurer5M.json` freshness poll runs at `kJsonPollIdle` = 5 s but slows to
`kJsonPollPrinting` = 30 s while PRINTING (`include/ams_backend_ad5x_ifs.h`; each
poll is a loopback HTTP GET on a 2-core board that is simultaneously feeding the MCU
step queue). PAUSED deliberately keeps the 5 s cadence — a pause is when a user
actually swaps a spool and relabels it.

#### Pushed by the HelixPrint plugin

Where the HelixPrint Moonraker plugin's `vendor_ad5x` feature is ready
(`moonraker-plugin/helix_vendor_ad5x.py`), the plugin stats the file once a second on the
printer and broadcasts its text as `notify_helix_vendor_state` (vendor `ad5x`, payload
`{"file", "content"}`) only when it changed and parses as JSON; the feature is ready only
once a read has parsed. The periodic poll then drops to a 30 s backstop
(`kVendorPushBackstop`, `should_poll_json(..., pushing)`), which removes most of the
loopback GETs the caution above is about while bounding how long a silent push can leave
the colors stale.

- One function applies a body either way: `apply_json_content(content, reason)` runs
  `note_json_content()`, then `parse_adventurer_json()` and `schedule_zcolor_query()` on a
  change. The poll calls it with `"json_poll"`, a push (`#on_vendor_state`) with
  `"json_push"`, so a push gets the same GET_ZCOLOR / IFS_STATUS follow-up.
- The poll's stand-downs hold for a push too: nothing is applied while the standalone module
  is live, or while the backend polls.
- `handle_status` re-reads the plugin's state each frame (`#refresh_vendor_push`). A plugin
  probe on the current connection that finds the feature ready owes one read of the file (a
  reconnect can have missed a change); anything else, no probe yet since a reconnect, a
  plugin uninstalled or too old for the contract, puts the poll back on its cadence at once.
  `on_started` / `on_stopping` reset the tracker. The rule is `vendor_state_source()`
  (`include/vendor_state_push.h`), shared with the ACE backend.
- The event-driven re-reads (`schedule_json_reread()` on sensor edges and klippy ready)
  are unchanged: they are rare, and they answer "did that edit land" sooner than any push.

#### Unattended runout detection (#1250, reported as #1247)

**What it covers.** A head drop with nothing in flight: the print sits paused with an empty toolhead, and no backup spool has been switched in.

**The authority is the switch pair, never `head_filament_`.** `parse_head_sensor()` writes `head_filament_` from *both* the toolhead switch and `ifs_motion_sensor`, and the motion sensor is device-confirmed to read `filament_detected=false` on a lane that is loaded but idle. The detector uses `head_switch_seen_ && !head_switch_present_` — the same pair as the #1065 row 28 seated head-gate.

**The predicate** (`evaluate_runout_locked()`, run from `handle_status_update()` once the frame's action is settled), all of which must hold:

| Condition | Why |
|-----------|-----|
| A genuine `head_switch_present_` **true → false edge** was seen (`head_empty_since_`) | An edge, not a level: a printer that boots into a paused job with an empty toolhead has no runout to report |
| The edge was armed while nothing was in flight | `note_head_switch_reading_locked()` refuses to arm during a tracked op or a non-IDLE action |
| Print state is **PAUSED** | A real runout stops the job. While PRINTING, the same empty head is the middle of a firmware `A_CHANGE_FILAMENT`. Klipper queues a `PAUSE` behind the running macro, so a swap cannot make the job read PAUSED with the head still empty |
| `action == IDLE` | Neither a job of ours nor anything the firmware started is under way |
| `now - last_filament_op_dispatch_ >= 30 s` | `eject_lane()` and an unload routed to it show no action, so only the dispatch stamp sees them |
| The head has been empty for the confirm dwell | **180 s** where a switchover may be under way: stock zMod, always, and a plugin with `variable_backup` on. That switchover pauses, unloads and loads a replacement lane and must not be talked over. 30 s with a plugin whose setting is off or was never read (`runout_confirm_delay_locked()`) |

On a raise: `runout_active_ = true`, `system_info_.filament_runout = true`, and the action shows ERROR for as long as it lasts. **ERROR is not decorative** — it is the only edge `AmsErrorBridge` watches, so it is the only route to `current_error()` and the recovery modal. It clears when filament returns to the switch, when the print leaves PAUSED (which is what dismisses the modal), or once a `recover()`, `reset()` or `cancel()` has run.

**Fault text.** `current_error()` (`src/printer/ams_backend_ad5x_ifs_ops.cpp#current_error`) titles a runout "Filament Runout" with the backend's own detail. Any other ERROR (a failed load or unload) carries the firmware's `!!` text in `operation_detail`; when `error_wording::classify()` knows it (ZMOD's IFS rows, English and Russian, `src/printer/flashforge_error_wording.cpp`), the dialog's title and detail are that row's summary, cause and fix, the same words the console copy of the line gets. Text no row knows keeps the firmware's words under "Filament System Error". `architecture/06-discovery-capabilities.md` § "Error wording" has the table and how a firmware adds rows.

**Recovery actions** (`build_recovery_actions()` branches on `runout_active_`; the runout set is `runout_recovery_actions()`): while the head switch reads empty, Load (`INSERT_PRUTOK_IFS PRUTOK=<lane that ran out>`, primary, `requires_homed`) when `print_blocks_filament_load()` allows it, then `RESUME` (hot, not primary: zMod's RESUME refuses on an empty head switch), a Purge (hot): `_GOTO_TRASH` + `PURGE_FILAMENT` over the bin when the printer defines zMod's `_G28`, `_GOTO_TRASH` and `PURGE_FILAMENT`, else a plain `M83` + `G1 E50 F600` in place, slowed to what the lane's filament can flow (`runout_purge_gcode()`), and Recover (cold-safe): `IFS_UNLOCK` on Z-Mod, or the module's `IFS_RESET_DRIVER`, which is marked danger. With filament at the head, `RESUME` is primary and there is no Load. The detail text tells the user to load filament to the toolhead, then Resume. A failed operation offers Recover alone, and nothing while the IFS does not answer.

**Purge over the bin.** Every user Purge surface asks the active backend for `IPrintRouting::purge_preamble_gcode(job_holds_machine)` and sends it before the purge macro or raw fallback (`helix::ui::run_after_purge_preamble()`, `src/ui/filament/filament_op_execute.cpp`). The AD5X answers `_G28` + `_GOTO_TRASH` when idle and `_GOTO_TRASH` alone while a job holds the machine, only when discovery saw both `gcode_macro _G28` and `gcode_macro _GOTO_TRASH` (stock zMod); otherwise nothing, so on Forge-X and other firmware the purge runs where the toolhead stands. zMod's `PURGE_FILAMENT` purges in place on the AD5X because the `_T_IN` it calls is an empty stub there.

> **Load while paused needs a homed toolhead.** Every AD5X load path runs `INSERT_PRUTOK_IFS`, whose macro opens with `_G28` and then moves the toolhead on its own authority (`_GOTO_TRASH`, `_SBROS_TRASH`, `_CLEAR_REZINA` nozzle wipe). On the loadcell-Z AD5X a home with a job on the bed probes the nozzle **down into the part**, trips ZMOD's `ZCONTROL_AUTO` and shuts Klipper down (bundle `XWPBR2DX`). zMod's `_G28` is *conditional* on `homed_axes` (`FLASHFORGE_AD5X_IFS_ANALYSIS.md` §12), so `self_home_skipped_when_homed()` answers true on zMod and `print_blocks_filament_load()` lets a PAUSED job load only while `homed_axes` reads `xyz`; `homed_axes` is cleared by a Klipper error, an `M84` or a cold resume, and then the load is refused again. The macro's `_G28` condition is evaluated in Klipper when the macro runs, not when the user taps, so an `idle_timeout` `M84` landing between the tap and execution still homes. A paused load also needs an empty head: `INSERT_PRUTOK_IFS` first unloads whatever the head switch reads present (`_IFS_REMOVE_CURRENT_PRUTOK`: heat, cut, retract), so `load_unloads_toolhead_now()` makes a loaded head refuse a paused load as it refuses an unload. That rule gates the backend (`refuse_load_if_printing()`), every Load button, and the runout dialog's Load, which is built only when homed and re-checked on the tap (`RecoveryAction::requires_homed`), because a recovery button hands its gcode straight to `execute_gcode` where `reject_homing_during_active_print()` never sees the buried `_G28`. The standalone module's `IFS_LOAD` is unverified and keeps the paused refusal. Unload and tool change are refused through a pause whatever `homed_axes` reads. Purge during a job never sends `_G28`, and on zMod it parks over the bin with `_GOTO_TRASH`, the same park zMod's own pause uses.

> **Unverified, flagged rather than assumed:** whether a firmware tool change can make the job read PAUSED with the head still empty. The reasoning above (Klipper queues `PAUSE` behind the running macro) is first-principles, not a device observation, and the fleet's AD5X rig (commissioned 2026-08-23) has not been exercised for this case. A full swap measured about 2 min (bundle `NJB2U558`), so a runout is confirmed after `kRunoutConfirmDelayWithBackup` (180 s) where a switchover may run, and after `kRunoutConfirmDelay` (30 s) elsewhere.

#### Auto-switchover plugin visibility

The `has_ifs_vars_` / `ifs_macro_confirmed_missing_` machinery distinguishes stock zMod from
the lessWaste / bambufy plugin path. #1250 surfaces it because the user needs to know which
system will handle a runout.

**All three modes have automatic slot-to-slot switchover** — verified from source
(`zmod_ifs.py:cmd_ANALOG_PRUTOK`, `bambufy.cfg:_RUNOUT_HEAD`, `lesswaste_src.cfg:_RUNOUT_HEAD`)
and corroborated on-device by raza616 and ninjamida. zmod's own user-facing name for it is
**"Infinite Spool Mode"**.

| Mode | Trigger | Enable flag | Default |
|------|---------|-------------|---------|
| Stock zMod (`!has_ifs_vars_`) | `head_switch_sensor` runout_gcode calls `ANALOG_PRUTOK` (`ad5x_display_off.cfg`) | none — always on | on |
| bambufy | `_RUNOUT_HEAD` (plugin overrides the sensor's runout_gcode) | `variable_backup` (`bambufy.cfg:_IFS_VARS`) | **on** (`variable_backup: 1`) |
| lessWaste | `_RUNOUT_HEAD` (same shape; lessWaste is a fork of bambufy V1.2.10) | `variable_backup` (`lesswaste_src.cfg`) | off (`variable_backup: 0`) |

The match rule is identical across all three: same `ffmType` AND same `ffmColor` AND the
candidate port's presence sensor reads filament. None of the three disables switchover in
multicolor — a report that "bambufy doesn't support multicolor" describes the *de facto*
outcome of multicolor prints typically loading one spool per color (so no same-color backup
exists), not a code restriction.

| Getter | Values |
|--------|--------|
| `AmsBackendAd5xIfs::get_plugin()` | `IfsPlugin::None` / `LessWaste` / `Bambufy`. `None` whenever `has_ifs_vars_` is false, so stale `less_waste_*` rows left behind by an uninstalled plugin never read as installed |
| `AmsBackendAd5xIfs::plugin_backup_enabled()` | `std::optional<bool>` — `nullopt` means the macro dict never carried the key (or no plugin is installed), which is **not** the same as off |
| `AmsBackendAd5xIfs::backup_state_locked()` | The live switchover state as a tri-state, `kBackupUnknown` (-1) / `kBackupOff` (0) / `kBackupOn` (1). Stock zMod reports `kBackupOn` (ANALOG_PRUTOK is always-on); the plugin path mirrors `variable_backup` with `kBackupUnknown` when the key was never read. Feeds both the runout warning log and `get_endless_spool_capabilities()`' `enabled` axis, so the number in the log and the sentence on screen cannot disagree |

**There are no AD5X-specific XML subjects**, since a per-firmware subject can only ever describe one printer's answer.
The state reaches the UI through `get_endless_spool_capabilities()`, which `AmsState` turns
into the backend-neutral `ams_endless_state` / `ams_endless_text` subjects for every backend
— see [Endless Spool](FILAMENT_MANAGEMENT.md#endless-spool-shared-model) § "The status line".

**`variable_backup`.** `gcode_macro _ifs_vars`'s `get_status()` dict flows into `ad5x::parse_ifs_vars_macro()`, which reads `variable_backup` (accepting the jinja int form and a bool). Note this object is **not** in the standing `objects.subscribe` set: the `on_started()` query and `recheck_ifs_vars_macro()` (fired on `notify_klippy_ready`) are the only two places it ever reaches us.

Per `printers/FLASHFORGE_AD5X_SUPPORT.md` § "lessWaste-Specific Variables" and the source
variable dumps in `printer-research/FLASHFORGE_AD5X_IFS_ANALYSIS.md`, lessWaste ships
`variable_backup` defaulting **off** (`lesswaste_src.cfg`) and bambufy ships it defaulting
**on** (`bambufy.cfg:_IFS_VARS`). **Neither has been observed on a device by us** — the
defaults are source-reads, not device observations. Nothing branches on the value except the
wording, the runout-warning log, and the longer confirm delay.

**The matching rule the hint text promises is strict and must stay strict**: a backup port qualifies only when its filament **type** and **color** both equal the active spool's *and* its own port sensor reads filament present (`find_backup_slot_locked()`). This mirrors exactly what `ANALOG_PRUTOK` (zmod_ifs.py:663-667) and `_RUNOUT_HEAD` enforce on the device.

> **PAUSE-reason follow-up, not implemented:** bambufy and lessWaste both emit `PAUSE REASON=` with one of `jam`, `broken`, `runout`, `empty`, `backup`, `loading`, `nobackup` (the last on a backup-enabled runout with no same-type+color match — bambufy-only; verified from `bambufy.cfg`). That is a direct, unambiguous runout signal — but only on the plugin path, which is precisely the case the sensor-based detector above is *not* needed for. Parsing it would let the plugin path skip the dwell entirely. The
zmod analogue would be parsing `_PRINT_HEAD INFO=0` (its "no backup match" respond_raw
marker) as the same kind of direct signal.

### G-code Commands

| Command | Action |
|---------|--------|
| `INSERT_PRUTOK_IFS PRUTOK={port}` | Load filament from port (looks up temp from config) |
| `IFS_REMOVE_PRUTOK` | **Bare, with no `PRUTOK=`: a guaranteed no-op.** `cmd_IFS_REMOVE_PRUTOK` defaults `PRUTOK=0` and returns immediately on `prutok == 0` (zmod_ifs.py:1113). Given an explicit `PRUTOK=N` it forwards to the firmware's `_IFS_REMOVE_PRUTOK` macro for lane N, which is how `IFS_REMOVE_CURRENT_PRUTOK` calls it internally. HelixScreen never sends it, bare or otherwise |
| `_IFS_REMOVE_CURRENT_PRUTOK` | What HelixScreen's Unload sends on native ZMOD: home if needed, heat, cut and retract the lane in `FFMInfo.channel`, nozzle off at the end. `SET_EXTRUDER_SLOT` goes first when that record is 0 (see "Unload with no lane named") |
| `REMOVE_PRUTOK_IFS PRUTOK={port}` | ZMOD's public toolhead unload (heat + retract the currently-loaded filament); HelixScreen does not send it. **Not** a per-port jog — `PRUTOK=N` does not eject an idle lane; see note below |
| `IFS_F11 PRUTOK={port} LEN={mm} SPEED={s} CHECK=0` | Cold per-lane retract — reverse one idle lane's feed motor toward the spool; no heat, and with `CHECK=0` no presence guard. The middle command of the eject (#996), which HelixScreen sends without `CHECK` |
| `A_CHANGE_FILAMENT CHANNEL={port}` | Full tool change |
| `SET_EXTRUDER_SLOT SLOT={port}` | Select slot without loading (native ZMOD) |
| `IFS_UNLOCK` | Lets go of every lane and releases the IFS operation lock; moves no filament. Recover, Reset and Cancel on native ZMOD |
| `IFS_MAP_TOOL TOOL={n} SLOT={m}` | Aim slicer tool T`n` at lane `m` for this print only — `n` 0-based, `m` 1-based. Refused for a lane with no filament; the refusal surfaces as a normal gcode error (HelixScreen does not pre-validate). A hand-typed `IFS_SELECT SLOT=` is never remapped |
| `IFS_MAP_TOOL RESET=1` | Restore the identity tool map |
| `_IFS_VARS key=value` | Persist color/type/external/tool changes (the ZMOD plugin contract; on a Forge-X port machine tool mapping goes through `IFS_MAP_TOOL` instead) |

The module's own commands (`IFS_LOAD`, `IFS_UNLOAD`, `IFS_EJECT`, `T{n}`, `IFS_SET_MATERIAL`,
`IFS_STOP`, `IFS_RESET_DRIVER`) are in "The standalone IFS module" above.

#### Operations

`src/printer/ams_backend_ad5x_ifs_ops.cpp#plan_job_locked` names the command; the filament engine
sends it, shows it and ends it (`FILAMENT_MANAGEMENT.md`).

| Operation | Refused when | Notes |
|-----------|--------------|-------|
| Load | anything is under way, a print runs, or a paused job holds a loaded or unhomed toolhead (native ZMOD); any paused job (module) | The macro takes out the seated lane first, then heats, feeds and purges |
| Tool change | anything is under way, a print runs or is paused, or the tool maps to no port | |
| Unload | anything is under way, a print runs or is paused, or there is nothing to unload | "Unload routing" below picks the toolhead unload or the cold eject |
| Select | anything is under way, or a print runs or is paused; not supported on the module, where selecting a slot loads it | Never shown as busy |
| Eject | anything is under way, or the lane is the one in the toolhead | Never shown as busy, no homing, no heat on native ZMOD |
| Cancel | a Z-Mod filament change is under way | Cancel stays offered during our own load, waits behind the running script, and frees the screen at once |
| Recover | a Z-Mod filament change is under way, or the IFS does not answer | |
| Reset | as Recover, and while anything is under way | Sends what Recover sends: the firmware's hard reset (F15) has no safe macro |
| Clear fault | anything is under way; a driver fault of the module, which only Recover ends | Native ZMOD also gets `IFS_UNLOCK`; the module gets nothing |

Loading several lanes at once, unloading several and parking are not offered.

- **Homing:** a load or a tool change on an unhomed toolhead is preceded by a `G28`, without
  asking. An unload leaves the homing to its macro.
- **Steps shown:** heat, feed, purge for a load or a change, and heat, cut, retract for an unload,
  read off the nozzle temperature, the head sensor and the macros' console lines ("Heating the
  nozzle to N", "Loading filament", "Unloading filament"). After 8 s with no progress
  (`kNoProgressLimit`) the bar turns indeterminate; the operation still ends only with its script.
- **Nozzle:** a finished operation schedules the delayed cooldown. After a load or unload that
  failed or was never answered, native ZMOD gets `M104 S0`, the last line of its own macro, unless
  a print holds the printer. After a failed tool change, and on the module, the nozzle stays hot.
- **After a load or an unload ends**, however it ended, the lanes are read again.
- **A Z-Mod filament change** that HelixScreen did not send shows "Changing filament" while
  `gcode_macro END_CHANGE_FILAMENT` names a channel other than 99. It is released when the macro
  reads idle again, after 180 s (`kZmodChangeLimit`), when the job it belongs to ends, or when
  Klipper goes idle without reaching the end of the change.

**Tool remapping** is served by two adapters, one per firmware stack, each keeping its own contract end to end, and by Z-Mod's print start — they share only the slot model the UI reads. `owns_tool_mapping_table()` answers whether either adapter's signal was detected, `remap_ready()` also when the print start takes the map; with none of them, the UI shows remapping as unsupported and a caller that writes anyway gets a local-only write the firmware ignores.

- **Forge-X port:** the `[ifs]` module's wire table (see State Sources). `set_tool_mapping()` validates the parameters and emits `IFS_MAP_TOOL`; it does **not** write the map locally — the module owns the table and the `printer.ifs.tool_map` echo is what promotes a mapping, so a refused write (a lane with no filament) leaves `get_tool_mapping()` reporting what the printer actually has.
- **ZMOD + lessWaste/bambufy:** the plugin's `save_variables.<prefix>_tools` table. `set_tool_mapping()` applies the mapping locally and persists it with `_IFS_VARS tools=…` (`build_tool_map_value()` emits the whole 16-entry array — the macro replaces, not merges). A lane past the fourth is refused, since that table cannot name it.

- **Z-Mod's print start:** where Z-Mod's Moonraker reads `tools` (`helix::print_start::takes_tool_slots()`: its `server.info` lists `print_start_tools`, or, on builds from before that flag, the built-in AFC is on), it takes the print's map as `printer.print.start`'s `tools` (`"2,,1"`: index the G-code tool, value the 1-based port) and, without it, opens its own color prompt. `print_start_params()` answers it from the print's full map (`helix::print_start`, `include/print_start_params.h`), and it alone readies `remap_ready()`: a pick lands in that print, with no table to write, so `owns_tool_mapping_table()` stays with the two adapters above. With the built-in AFC on (`has_zmod_afc()`) each pick also sends `SET_MAP LANE=lane<port> MAP=T<n>`, which keeps Z-Mod's AFC lane map (what Fluidd and Mainsail show) in step; it does not route the print, and with `AFC=0` there is no `SET_MAP` to send. A Z-Mod build that advertises neither keeps its own prompt.

When both signals exist (stale plugin rows surviving a firmware swap), the wire table wins — it is live firmware state — and the detection logs that precedence rather than silently dropping the plugin signal.

**Variable persistence**: Use the `_IFS_VARS` macro (not raw `SAVE_VARIABLE`) to persist the plugin's data. `_IFS_VARS` updates both in-memory gcode variables AND `save_variables` with the correct prefix (`less_waste_*` for lessWaste, `bambufy_*` for bambufy). bambufy takes `SHOW=0`, which keeps the answer out of the console; lessWaste does not. HelixScreen adds it only when it copies a color or type changed on the printer into bambufy. **The macro ships with those two plugins only** — stock zMod does not define `_IFS_VARS` at all. A slot edit is written to `Adventurer5M.json` on every native ZMOD; the plugin's lists are a second copy.

**The `colors=`/`types=` arrays are indexed differently per plugin (#1247)** — `_IFS_VARS` *replaces* them wholesale, so the payload shape must match the consumer. bambufy keeps 4-entry, **port-indexed** lists (`_RUNOUT_HEAD` iterates `ifs.types` and reads `ifs.colors[port-1]`). lessWaste keeps 16-entry, **tool-indexed** lists projected through `variable_tools` (`build_ifs_list_value()`); its `_RUNOUT_HEAD` scans all 16 tool slots comparing `ifs.colors[ifs.current_tool] == ifs.colors[index]`, so a 4-entry port-indexed push truncates the arrays and no backup lane can ever match — the "filament backup fails to switch the spool" failure. Because `SAVE_VARIABLE` persists the truncation across reboots, `parse_save_variables()` also detects a short lessWaste array and `dispatch_ifs_vars_repair()` pushes a correctly-shaped replacement.

**Plugin compatibility**: HelixScreen auto-detects the variable prefix from whichever `save_variables` are present on the printer. Both lessWaste and bambufy use the same schema, just different prefixes.

**Unload is toolhead-oriented, not per-lane**: `REMOVE_PRUTOK_IFS PRUTOK={port}` runs the toolhead unload sequence — it heats the hotend and retracts whatever filament is currently loaded to the toolhead. The `PRUTOK={port}` argument does **not** select an idle lane to jog independently; observed on a real AD5X (native ZMOD), `REMOVE_PRUTOK_IFS PRUTOK=N` unloaded the currently-loaded filament (in a different slot) and ignored port N. (Bare `IFS_REMOVE_PRUTOK` is not a third way to do this: it is a firmware no-op, see the table above.) The command never errors `No filament N in IFS`: that string lives in `print_result()` on `RET_SILK` (zmod_ifs.py:789), which is reached only from the load paths; the error the unload chain actually raises is `"Failed to extract filament from extruder"` (zmod_ifs.py:1140), when the extruder sensor is still tripped after the retract. A cold per-lane retract, by contrast, **is** available at the gcode layer via `IFS_F11 PRUTOK={n} LEN={mm} SPEED={s} CHECK=0` (core ZMOD — a thin wrapper over raw serial `F11 C{port}…` with no heating and, with `CHECK=0`, no presence guard). This is why HelixScreen keeps the currently-loaded slot unloadable after runout (#995), and why it calls `IFS_F11` directly to eject an idle lane (e.g. a snapped chunk stuck in a lane's feed path — no hot nozzle involved, #996). See `printer-research/FLASHFORGE_AD5X_IFS_ANALYSIS.md` §12.

#### Per-lane eject (`eject_lane()`)

A real per-lane eject — pulling a whole spool's worth of filament back out of an idle lane so the user can remove it by hand — is **not** a single `IFS_F11`. A bare `IFS_F11` defaults to `LEN=90` (zmod_ifs.py `cmd_IFS_F11`, `gcmd.get_int('LEN', 90)`), which barely moves the filament, and an **unclamped** gear doesn't grip at all. On the module `eject_lane()` sends one `IFS_EJECT SLOT={n}` (see "The standalone IFS module"). On native ZMOD it mirrors zmod's own `_REMOVE_PRUTOK_IFS` macro with a three-command sequence:

```
IFS_F24 PRUTOK={port}                          # clamp — the gear now grips
IFS_F11 PRUTOK={port} LEN={tube} SPEED={speed} # cold retract the FULL tube length (no heat, no home)
IFS_F39 PRUTOK={port}                          # unclamp — filament is free to pull out by hand
```

- **`LEN` / `SPEED` are per-material**, resolved from zmod's /mod_data/filament.json keyed by the lane's material type. Fetched once at startup by `fetch_filament_json()` (mirrors `read_adventurer_json` threading; 404 on non-zmod is silent), parsed by `parse_filament_json()` into `filament_eject_params_`. Structure:

  ```json
  { "default": { "filament_tube_length": 1000, "filament_ifs_speed": 1200, ... },
    "PLA":     { "filament_tube_length": 1000, "filament_ifs_speed": 1200, ... },
    "PETG":    { "filament_tube_length": 650,  "filament_ifs_speed": 1200, ... } }
  ```

  Resolution order: per-material entry → file's `default` entry → hardcoded **1000 / 1200** (`filament_eject_default_`). `filament_tube_length` is the PTFE-tube length from the IFS module to the extruder (zmod default 1000 mm) — users with non-stock tubes get the right distance automatically. (Field-confirmed on raza616: `LEN=1000` ran the full retract and ended free after `F39`; his PETG tube is 650.)

- **An ejected lane reads empty at once, and its port is judged after the last command answers** (`EjectHold`). Occupied readings during the retract are ignored. A port still occupied afterward puts the lane back as present and says "Filament is still in Slot 1. Pull it out by hand.", never the same-spool prompt; its next empty reading clears the lane.

- **Eject refuses the toolhead-loaded active lane.** If `system_info_.current_slot == slot_index` and the toolhead is not empty, `eject_lane()` returns `WRONG_STATE` ("Lane is loaded in toolhead / Unload from toolhead first") — a cold backward retract would fight the loaded filament. Unload it from the toolhead first. "Not empty" is `!head_empty_for_unload_routing_locked()`, the same predicate the unload router uses (below), *not* a bare `head_filament_` — the two must agree or the router's empty-head eject gets bounced by this refusal.

#### Unload routing: heated toolhead cut vs. cold lane eject

`unload_route_locked()` picks between `_IFS_REMOVE_CURRENT_PRUTOK` (heat, cut, retract the seated lane) and `eject_lane()` (cold `IFS_F24`/`IFS_F11`/`IFS_F39` on one lane). `slot_unloads_to_toolhead()` asks it for the context-menu label. Order matters — the slot-identity guards run *before* the head test:

| # | Condition | Route | Why |
|---|-----------|-------|-----|
| 1 | Active slot known, tapped slot is neither it nor the IFS_STATUS-seated one | cold eject of the tapped lane | That lane's filament is in the lane, not the nozzle. Otherwise "unload channel 1" heats and backs out channel 3 (raza616 `HKHZFYB2`) |
| 2 | Active pointer lost, seated channel known, tapped slot is not it | cold eject of the tapped lane | Chan is the seated authority; the alternative is a wrong-lane heat+cut (`5HR3HHS6`) |
| 3 | Toolhead reads empty | cold eject (of the tapped slot, else the seated one, else the active one; hard error if none) | `_IFS_REMOVE_CURRENT_PRUTOK` early-returns on an empty extruder sensor, so the cut would home and do nothing (`7AC4SDEX`) |
| 4 | otherwise | heated toolhead cut | Includes the unknown-origin recovery case (both authorities lost, head loaded) |

**Row 4's unknown-origin case is the UI's only door in that state.** When both authorities are lost
(`current_slot == -1` with the head switch present: the power-cycle state, and exactly what
`toolhead_filament_unaccounted()` keys on), the lane context menus withdraw their Unload/Eject
entirely: the lane a menu names may not be the seated one, and a cold eject of the seated lane
grinds un-cut filament. The AMS sidebar's panel-level Unload and the Filament panel's Unload stay
live instead, dispatching `unload_filament(-1)`, which takes the row-4 heated
cut once the lane is known.

Native ZMOD's `_IFS_REMOVE_CURRENT_PRUTOK` finds the channel itself only when
`FFMInfo.channel` names one: with it 0, `IFS_REMOVE_PRUTOK PRUTOK=0` returns at once, so the
printer homes and moves nothing. The standalone module's `IFS_UNLOAD` needs a lane too. The
next section covers how both find it.

#### Unload with no lane named (#1324)

When the head holds filament and `current_slot` is -1, a slotless unload has to find its
lane before it dispatches. `src/printer/ams_backend_ad5x_ifs_ops.cpp#decide_unload_lane` is the
pure rule, over the firmware kind, the records, the per-lane presence bits and the head
sensor; `unload_lane_decision_locked()` feeds it the live state. Top-down:

| # | State | Verdict | What happens |
|---|---|---|---|
| 1 | A record names the lane: the active slot, the seated channel (`ifs_loaded` on the module, Chan/`FFMInfo.channel` on ZMOD), ZMOD's `FFMInfo.channel` alone, or the remembered lane (`remembered_unload_lane_locked()`, the `helix-screen` `ifs_seated` key, only while that port reads present; on native ZMOD only once Adventurer5M.json has been read and states a `FFMInfo.channel`) | `UnloadLane` | Unload it, no question |
| 2 | Module only: `ifs_at_hub = n` and port n reads present | `UnloadLane` | `IFS_UNLOAD SLOT=n`, no question. Only one lane fits in the shared path, and `IFS_LOAD` claims it before the feed, so a load that failed after the feed leaves exactly this record |
| 3 | Exactly one lane reads present | `ConfirmLane` | The lane picker with that one lane. Never dispatched on the inference alone: a runout tail or filament fed from outside the IFS breaks it |
| 4 | Several lanes read present | `PickLane` | The lane picker |
| 5 | No lane reads present (a runout tail) | `ConfirmClear` | A dialog asks to confirm the extruder-only clear |

Only row 2 skips a question it could not otherwise answer. Rows 3-5 hold on both firmwares.
`module_at_hub_` is read from every `save_variables` frame, because that frame can arrive
before the one that latches the module, and is consulted only while the module is live.

The unload acts on the verdict. Anything only the user can answer (rows 3-5) returns
`WRONG_STATE` before anything is sent, so nothing warms up for an unload that cannot run.
On the module a lane always goes out as `IFS_UNLOAD SLOT={n}`, including the active slot: a
bare `IFS_UNLOAD` falls back on the module's own records, which can disagree with the screen.

On native ZMOD with no active slot, `_IFS_REMOVE_CURRENT_PRUTOK` unloads the lane in
`FFMInfo.channel` and does nothing when that is 0. `ffm_file_read_` says the file has been read and
`ffm_file_channel_` holds the channel exactly as it said it (nullopt before the first read or
with no integer channel), apart from `ffm_channel_`,
Helix's working copy, which `clear_seated_if_ejected_locked()` zeroes on an eject while the file
keeps the ejected lane. `native_lane_dispatch()` decides:

| File says | Dispatch |
|---|---|
| not read yet | refused ("Still reading the printer's lane record"), and a re-read is requested |
| read, but no integer `FFMInfo.channel` (or no `FFMInfo`) | no lane can be named to the firmware: refused with "The printer reports no lane record, so only clearing the extruder can unload it.", and `unload_lane_question()` offers only the clear, with that sentence as the confirmation's text (`UnloadLaneQuestion::reason`) |
| 0 | `SET_EXTRUDER_SLOT SLOT={n}` then `_IFS_REMOVE_CURRENT_PRUTOK`, one script. `SET_EXTRUDER_SLOT` is ZMOD's `ad5x.cfg` wrapper over `cmd_SET_EXTRUDER_SLOT` in ZMOD's zmod_color.py, which writes `FFMInfo.channel` and moves nothing |
| lane n | `_IFS_REMOVE_CURRENT_PRUTOK` |
| another lane | refused ("The printer records lane {} in the toolhead, not this one"): declaring would overwrite the firmware's record, and the plain macro would unload the other lane |

The extruder-only clear (`kClearToolheadSlot`) is `clear_toolhead_gcode()`. No lane names a
material, so its temperature `t` is the nozzle target when that is at least 150C, else 220C.

- **module:** `_IFS_SENSOR_RESUME` then `_IFS_CLEAR_EXTRUDER TEMP={t}` with no `SLOT=`: cut,
  wipe and the extruder withdraw, clamping and retracting no lane. The private macro does not
  restore a toolhead sensor an earlier failed op left muted; every public entry point does that
  first, so Helix does too.
- **native ZMOD:** `_REMOVE_PRUTOK_IFS PRUTOK=0 TEMP={t}`, the `prutok == 0` branch of ZMOD's
  `_REMOVE_PRUTOK_IFS` in `ad5x_display_off.cfg`: home, heat, cut, drop the stub in the trash,
  withdraw 60 mm, touching no lane. The public `REMOVE_PRUTOK_IFS` cannot be told a temperature
  (it fills TEMP from the lane's config, and lane 0 has none), and preheating first does not
  help: the macro sets its own TEMP and waits within -2/+4 of it.

Both refuse a clear while the head reads empty, by the same switch-pair predicate as the eject
routing, so a unit whose toolhead switch has published is gated by it. A unit whose switch reads
present with an empty head (row 7 of the research table) cannot be told apart; the clear still
waits for the user's confirmation there. A clear retracts no lane, so the strand that came from
one stays at the hub with no record naming it, and a load of a different lane can feed into
it. That is the price of not guessing: retracting the wrong lane leaves the same strand behind
and also writes records saying the path is clear.

The module's own `IFS_UNLOAD` falls back the same way (ad5m-forgex `macros/ifs.cfg`):
`SLOT=`, then `ifs_loaded`, then `ifs_at_hub` while the toolhead sensor reads filament and that
lane reads present (clearing both records on success), then the extruder-only clear with a
`!!` warning. A bare `IFS_UNLOAD` from Fluidd takes rows 2 and 5 itself. HelixScreen never sends
it bare, so it works on a module without that fallback too.

The UI asks before any of this. `AmsBackend::unload_lane_question()` asks nothing by default;
on this backend it returns the lanes to offer (rows 3-4) or `confirm_clear_toolhead` (row 5).
The AMS sidebar's Unload (`src/ui/filament/ui_ams_sidebar.cpp#"void AmsOperationSidebar::handle_unload()"`)
and the Filament panel's Unload (`src/ui/filament/ui_panel_filament.cpp#handle_unload_button`) both call
`src/ui/filament/ui_unload_lane_choice.cpp#choose_unload_lane` first. Every other slotless unload asks
through `src/ui/filament/ui_unload_lane_choice.cpp#ask_lane_then_unload`, which sends the answer straight
to `execute_filament_unload()`: the runout dialog's Unload
(`src/ui/filament/ui_filament_runout_handler.cpp#dispatch_unload`) and the filament sensor tile's
(`src/ui/panel_widgets/filament_sensor_widget.cpp#dispatch_unload`) when the runout names no
lane, and bed drying's unload-first (`src/ui/filament/ui_bed_drying_modal.cpp#unload_before_drying`),
where a Cancel leaves the drying unstarted. The lane context menus name their lane and withdraw
Unload in this state; the bypass toggle and the external spool unload only with a lane active
or for the bypass spool, neither of which reaches the question. Lanes open the slot picker titled
"Which lane is in the toolhead?" anchored to the Unload button: one row per lane, a "Clear
extruder only" row (`FilamentSlotPicker::Options::extra_choices`, answers `kClearToolheadSlot`)
and a "Cancel" row (`Options::cancel_choice`), even for a single lane, so the harmless way out
is always an explicit row. Row 5 opens a `modal_confirm` "Clear the extruder?" with Clear and
Cancel. Cancel, a backdrop tap and ESC send nothing. The answer re-enters the same handler as an
explicit slot: the sidebar passes `lane_in_toolhead`, so the stepper treats that lane as the
loaded one, and the Filament panel holds it in `chosen_unload_lane_` through its preheat.
`plan_unload()` dispatches `kClearToolheadSlot` under the same unaccounted-toolhead condition
as `kActiveHeadSlot`. With no question, the handler goes on to `unload_filament(-1)`, which
handles rows 1 and 2 itself.

The `ifs-module` mock can stage every row: `HELIX_MOCK_IFS_UNACCOUNTED`, `HELIX_MOCK_IFS_LANES`
and `HELIX_MOCK_IFS_AT_HUB` (`docs/devel/MOCK_ENVIRONMENT_VARIABLES.md`). Unit coverage: the
decision table, the module cases and the no-bare-`IFS_UNLOAD` sweep in
`tests/unit/test_ams_ad5x_ifs_module.cpp`, the native ZMOD cases (file read, eject) in
`tests/unit/test_ams_backend_ad5x_ifs.cpp` and its numbered parts (one file split in its own
order), the picker, dialog and sidebar dispatch in
`tests/unit/test_unload_lane_choice.cpp`, and the Filament panel route in
`tests/unit/test_filament_panel_op_slot.cpp`.

**"Empty" for row 3 is the switch pair, not `head_filament_`** (`head_empty_for_unload_routing_locked()`):

```
head_switch_seen_ ? !head_switch_present_ : !head_filament_
```

Positive switch evidence is required to claim empty, because the errors are not symmetric. A false *empty* cold-ejects seated, un-cut filament and grinds it (raza616 #981). A false *loaded* only reaches a firmware no-op. `head_filament_`'s known failure mode — `parse_head_sensor()` also writes it from `ifs_motion_sensor`, which reads `filament_detected=false` on a loaded-but-idle lane — produces the dangerous direction, so it cannot claim empty on its own. Motion-only firmware never sets `head_switch_seen_`, so there `!head_filament_` decides.

`can_unload_from_toolhead()` deliberately does **not** use the switch pair: it only decides whether the Unload affordance is offered, and its harmful direction is the opposite one (a false empty would hide the #995 recovery affordance for filament that is physically seated).

> **The switch pair is a proxy for a sensor we do not read.** The firmware's actual gate is `get_extruder_sensor()` (zmod_ifs.py:1149), an ADC read of `temperature_sensor filamentValue` (`result = value >= 0.72` when `value > 0.3`, `True` otherwise — a missing reading counts as loaded, zmod_ifs.py:353-361). HelixScreen subscribes to it nowhere. Subscribing is the proper fix; it needs a session on the fleet's AD5X rig (commissioned 2026-08-23) to confirm the object is published.

#### Lane identity: what the firmware holds and what `lane_data` holds

Color and type are the firmware's: `IFS_SET_MATERIAL` on the module, otherwise
`Adventurer5M.json` (`write_adventurer_json`) plus the plugin's `_IFS_VARS colors=`/`types=`
on a lessWaste/bambufy rig. HelixScreen is the `lane_data` writer here (`lane<n>`, writer
`helixscreen`): an edit puts brand, spool name and id, weights, color name and
temperatures in the record, and never the edit's color or type. The record copies color
and type from the firmware when a firmware reading changes on a present lane
(`check_external_color_change` / `check_external_type_change` →
`sync_override_to_firmware_locked`), for OrcaSlicer and other `lane_data` readers; that
copy also triggers the `_IFS_VARS` push that keeps the plugin in step with an LCD edit.
Nothing is copied before the first record read lands. The record is saved once the
edit is taken: on the module when Klipper answers `IFS_SET_MATERIAL`, otherwise as soon as
`Adventurer5M.json` is written. A refusal takes the edit off the lane and out of the record; an
edit Klipper never answers stands. The lane shows the edit (a pending
write) until the firmware echoes it; a type the firmware spells its own way (`Silk PLA`
→ `SILK`) waits for that spelling. An LCD, Mainsail or `CHANGE_ZCOLOR` edit is simply
the firmware's new reading and wins. A weight persist writes only the record.

#### A firmware that writes `lane_data` itself (Kiln OS 1.12 and later)

Some module firmware runs its own `lane_data` writer. Which firmware, from which version,
and how its edit command spells the identity fields is `helix::lane_writer`'s knowledge
alone (`include/firmware_lane_writer.h`, `src/printer/firmware_lane_writer.cpp`);
the backend only asks it. Today's one row is Kiln OS: its `kiln_lanes` Moonraker component
writes the records, and from plugin API 1.12 (`printer.ad5x_plugins.api_version`)
`IFS_SET_MATERIAL` takes `SPOOL_ID=`, `VENDOR=`, `NAME=`, `FILAMENT_ID=` and `BED_TEMP=`
beside `TYPE=`, `COLOR=` and `TEMP=`, and `printer.ifs_materials` states them per slot
(djvalic/kiln-os#101).

- **Waiting for the answer.** When the objects list names such a firmware
  (`firmware_may_write_lane_records()`), the start opens no lane record store. It asks
  for the version (`query_lane_writer`, a 5 s request timeout). A failed ask is retried
  after 2, 5 and 10 s (`kLaneWriterRetryDelaysMs`); a Klipper that is not ready costs no
  attempt, and the ask waits for `notify_klippy_ready`. The subscription carries the
  version too, and the first frame that states it opens the store
  (`apply_lane_writer_status`, at the top of `handle_status`). A reply without the
  version, or failures once the retries have run out, open `lane_data` as on any module
  firmware. Until then an edit is refused as busy ("Still reading the printer's lane
  records"). Once the firmware writes `lane_data`, a lower version later in the session
  changes nothing; a stop forgets the answer, and the next start asks again.
- **API 1.12 or later.** The store is private, `helix-screen-ifs-overrides`
  (`AmsBackendAd5xIfs::kOverrideNamespace`, extras only): color name, catalog pick,
  product name, fingerprint, weights, and vendor and name as a fallback. Every edit goes
  out as one
  `IFS_SET_MATERIAL SLOT= TYPE= COLOR= SPOOL_ID= VENDOR="…" NAME="…" FILAMENT_ID="…" [BED_TEMP=] [TEMP=]`,
  every identity field set or cleared. `FILAMENT_ID` is a product's Orca id
  (`orca_filament_id_for()`: the linked spool's, or the catalog pick's); a Generic preset
  goes out empty, so the firmware names its own profile for the type. `BED_TEMP` and
  `TEMP` (nozzle) go out only when this edit changed the temperature: the new value, or
  empty when the edit cleared it. Left out, Kiln keeps the field, so a temperature set
  on its own screen survives an edit that does not touch temperatures. The bed
  temperature is compared with the one Kiln states (`slots.<n>.bed_temp`), which is
  also the slot's shown bed temperature; Kiln states no user nozzle temperature (its
  `temp` is resolved), so the nozzle one is compared with the slot's record before the
  edit. A nozzle temperature outside the 150-350 the command
  takes is left out, since one out of range gets the whole command refused. Text loses `"`, `\`, `#`, `;`, `*`, which Klipper would cut or unquote,
  `'` and `%`, which Kiln refuses in a value, and control and non-ASCII bytes
  (`lane_writer::sendable_text()`). Nothing of ours reaches `lane_data`, and the
  firmware-to-record mirror stands down on a private store. Each slot's spool id, vendor
  and name come from the `ifs_materials` status (`lane_writer::slot_identities()`,
  `apply_firmware_identities_locked`, every port up to 16, dropped when the count
  shrinks) and join that slot's `Firmware` reading, beside its color and type. A vendor
  or name that is our record's text with the unsendable characters dropped is not a
  reading: the record shows its full text ("Bob's", not "Bobs"). They arrive in the same frame as an edit's type and color, so the
  edit's `Pending` covers the wait for its echo. Frames before the firmware's answer are
  kept too, because the status sends a slot again only when it changes.
- **Carry-over.** `lane_data` is read once, for this (`refresh_backend_keys`). The first
  time the private store reads empty, the extras of the `lane_data` records HelixScreen wrote (signed `writer: helixscreen`, or carrying
  `helix_*` keys under another writer's signature) are written into it once
  (`carry_over_lane_extras_locked`). A slot that already holds a private record, an
  edit made since, keeps it; `lane_data` is left as it is.
- **Below 1.12, or no such object** (Forge-X, Kiln before 1.12, Z-Mod with `helix = 1`):
  HelixScreen is the `lane_data` writer, as above.

`HELIX_MOCK_AMS=ifs-module HELIX_MOCK_IFS_PLUGIN_API=1.12` runs this path in the mock.

#### External-change triggers (the gcode-response listener)

`register_zcolor_listener()` subscribes to `notify_gcode_response`; `on_gcode_response_line()` schedules a `GET_ZCOLOR` re-read when it sees an externally-driven change. The watched signals:

| Token in stream | Why it fires | Notes |
|-----------------|--------------|-------|
| `RUN_ZCOLOR` / `CHANGE_ZCOLOR` | Deliberate external color/material edit (AD5X LCD, Mainsail, zmod COLOR macro). HelixScreen persists colors by writing `Adventurer5M.json` directly and **never** emits these — so they can only be external. | A `CHANGE_ZCOLOR` outside a prompt is an edit (#981): its `TYPE=`/`HEX=` land in the firmware caches at once and the `lane_data` record copies them. `RUN_ZCOLOR` inside an `action:prompt_button` row only reports what a lane holds, and is read as status. |
| bare `Extruder: <N>` | zmod's `_SET_EXTRUDER_SLOT` (zmod_color.py `cmd_SET_EXTRUDER_SLOT`) emits `Extruder: {zslot}` via `respond_raw` at the channel-commit step near the **end** of an operation. This is the marker that catches **external unloads/loads done via zmod's own color macro**, where the stream carries no `RUN_ZCOLOR`/`CHANGE_ZCOLOR`. | Matched by a **strict** regex (`^\s*(?://\s*)?Extruder:\s*\d+\s*$`). |

**Why `IN_ZCOLOR` is NOT watched.** An external unload via zmod's color macro emits `IN_ZCOLOR SLOT=N NAPR=0/1` (load/unload) — but the literal `IN_ZCOLOR` token only appears in the **dialog button *definition* echo** (`action:prompt_button Unload|IN_ZCOLOR SLOT=N NAPR=1…`) at *prompt-render* time, **not** when the unload actually runs. Watching it would false-fire on dialog-open and still miss the real unload. The bare `Extruder: <N>` channel-commit marker is the reliable terminal signal instead.

**Why the bare-`Extruder:` regex is strict.** It must NOT match the `GET_ZCOLOR SILENT` summary (`Extruder: ... | IFS: True`), the interactive prompt (`action:prompt_text Extruder: ... | IFS:`), or per-slot rows (`3: PLA/HEX`) — all of which carry a ` | IFS:` suffix or a different shape. Combined with the `zcolor_query_active_` early-return guard (which buffers our own in-flight `GET_ZCOLOR` response echoes), this keeps the v0.99.51 **self-feedback spam loop** closed: `GET_ZCOLOR` never emits a bare `Extruder: N`, so a re-read can't re-trigger itself. (HelixScreen's own `SET_EXTRUDER_SLOT` *does* emit a bare `Extruder: N`, but a re-read after a Helix-initiated tool change is harmless — `schedule_zcolor_query()` is debounced + idempotent.) The bg-side pre-filter in `register_zcolor_listener()` admits the cheap `Extruder:` substring; the strict regex runs on the main thread in `on_gcode_response_line()`. **If you add a new trigger, update both the bg-side admit filter and the main-thread branch** — otherwise the new token is silently dropped on busy print streams.

#### zmod IFS command reference

The raw IFS commands (zmod_ifs.py registrations + docs/en/AD5X.md). `F##` numbers are thin wrappers over raw serial `F## C{port}…`. Not every raw `F##` the IFS firmware accepts is exposed as a zmod gcode macro — e.g. `F19` is used at the raw-serial layer but has no `IFS_F19` command (community knowledge, ninjamida's multi-IFS project); only the subset ZMOD actually drives is wrapped:

| Command | Action |
|---------|--------|
| `IFS_F10` | Insert filament (`F10 C{port} L{len} S{speed}`) |
| `IFS_F11 [LEN=mm] [SPEED=s] [CHECK=0/1]` | Remove/retract filament. **`LEN` defaults to 90** (barely moves) — pass the tube length for a full eject |
| `IFS_F13` | Query IFS state |
| `IFS_F24 PRUTOK=N` | Clamp the lane (gear grips) |
| `IFS_F39 PRUTOK=N` | Unclamp one lane (filament free to pull) |
| `IFS_F18` | Unclamp **all** lanes at once — no `PRUTOK` needed. ⚠️ zmod's docs/en/AD5X.md mistranslates this as "Filament purge everywhere"; the actual handler (`cmd_IFS_F18`) responds *"Unlocking all filaments"*. Handy for recovery when you don't know which lane is clamped (community tip, ninjamida) |
| `IFS_F112` | Stop filament feed |
| `IFS_STATUS` | Structured JSON state (`State`/`Ports`/`Silk`/`Chan`/…); sent with every `GET_ZCOLOR` query, `Ports` is the presence authority once seen |
| `GET_ZCOLOR SILENT=1` | Per-slot loaded state + active lane as `// `-prefixed text (silk-sensor truth) |
| `REMOVE_PRUTOK_IFS PRUTOK=N` | Toolhead unload (heat + retract); **not** a per-lane jog |
| `IN_ZCOLOR SLOT=N NAPR=0/1` | zmod color-macro load (`NAPR=0`) / unload (`NAPR=1`) — emitted on the AD5X LCD / Mainsail path |

### Path Topology

```
  Port 1 ──┐
  Port 2 ──┤
            ├── Combiner ── Toolhead
  Port 3 ──┤
  Port 4 ──┘
```

`PathTopology::LINEAR` — the lanes merge at a single combiner before the toolhead (4 on one IFS; 8, 12 or 16 behind an IFS Jacker, drawn as one unit per IFS).

### Capabilities

| Feature | Supported | Editable |
|---------|-----------|----------|
| Endless Spool | `Available` in every mode (stock zMod `FirmwareManaged` / plugin `PluginReadOnly`) | `ReadOnly` always - see below |
| Tool Mapping | Yes — `printer.ifs.tool_map` (Forge-X port) or `_IFS_VARS` (ZMOD + lessWaste/bambufy) | Forge-X: `IFS_MAP_TOOL` (one entry per module channel; AD5X: T0–T3 → 4 lanes). ZMOD: `_IFS_VARS tools=` (16-entry table), or the print start's `tools`. None of these: unsupported |
| Bypass Mode | Stock zMod and the plugins report `supports_bypass`; Forge-X only behind "Enable Bypass Controls" | Plugin: `_IFS_VARS external=`. Stock zMod: direct feed via `SAVE_ZMOD_DATA` (below). Forge-X: local flag only. The path draws it as a spool fed straight into the toolhead, under the hub on the head |
| Spoolman | Optional | Works if configured |
| Auto-Heat on Load | Yes, in the firmware's macros | -- |
| Dryer | No | -- |
| Device Actions | No | -- |
| Runout detection | Yes | Sensor-derived, HelixScreen-side — see "Unattended runout detection" above |
| Backup-spool switchover | Firmware-only | `variable_backup` on the `_ifs_vars` macro, read the same way whichever plugin is detected. HelixScreen reports the state, it does not perform the swap |

**Endless spool on IFS is read-only on purpose.** `get_endless_spool_capabilities()`
reports `Available` + `FirmwareManaged` + `provider="zmod"` + `enabled=On` while
`has_ifs_vars_` is false, because stock zMod's `ANALOG_PRUTOK` runs always-on with no toggle
(#1247; `zmod_ifs.py:cmd_ANALOG_PRUTOK`, confirmed on-device by raza616). Once `_IFS_VARS`
answers, availability stays `Available`, `provider` names the plugin (`"lessWaste"` or
`"bambufy"`, from the detected variable prefix), `restriction` becomes `PluginReadOnly`, and
`enabled` mirrors `variable_backup` - including a genuine `Unknown` when the key was never
read, since flattening that to `Off` would promise the user that no swap will happen when we
simply did not read the setting. Editability stays `ReadOnly` + `PluginReadOnly`: `backup` is
never written. The only write path would be `write_ifs_var("backup", …)`, which is a bare
`_IFS_VARS` G-code whose failure surfaces only as the console "Unknown command" latch that
demotes `has_ifs_vars_` for the session - not something to drive a user-facing toggle from.

There is no per-slot relation either, so no backup dropdown appears. What the plugin *will*
switch to is answered instead by `endless_spool_backup_eligibility()`, which IFS overrides
with the rule the firmware enforces: exact material **and** exact color **and** the port
reporting filament present. It shares `backup_eligible_locked()` with
`find_backup_slot_locked()`, so the runout detail text and the eligibility answer cannot
drift apart.

These capabilities are the ONLY path this state takes to the UI. `AmsState` publishes
`ams_endless_state` / `ams_endless_text` from `get_endless_spool_capabilities()` for every
backend.

#### Bypass on stock zMod: direct feed

Stock zMod has no bypass switch. Four of its settings decide whether a print
runs through the IFS, or fails without it; `SAVE_ZMOD_DATA` writes them into `[save_variables]`,
and an absent or out-of-range variable reads as zMod's default. Every
`SAVE_ZMOD_DATA` call ends in `GET_ZMOD_DATA`, which prints about 70 `//`
lines to the console; its `I=` parameter opens a dialog instead, so it is never sent.

| Setting (`save_variables` key) | Default | Values | Read by |
|---|---|---|---|
| `SILENT` (`silent`) | 0 | 0 color dialog at print start; 1 no dialog, IFS on; **2 no dialog, IFS off** (`_IFS_OFF`: `SDCARD_ENABLE_FFM ENABLE=0`, motion sensor off, so the file's `T<n>` lines change nothing) | `_ZSDCARD_PRINT_FILE` (screen off) and `_PRINT_FILE` (native screen) → `SET_ZCOLOR SILENT=` |
| `AUTOINSERT` (`autoinsert`) | 1 | 1 a spool pushed into a port is fed toward the head (`IFS_AUTOINSERT`); 0 nothing | `_IFS_AUTOINSERT`, on the IFS board's insert event |
| `USE_TRASH_ON_PRINT` (`use_trash_on_print`) | 1 | 0 no chute purge; 1 purge into the chute; 2 travel to the chute, the slicer purges | the color-change macros, which an IFS-off print never runs |
| `REMOVE_FILAMENT` (`remove_filament`) | 0 | 0 nothing; 1 unload the head through the IFS at print end (`IFS_REMOVE_CURRENT_PRUTOK`); in direct feed that marks a finished print failed (#2331). `END_PRINT` unloads on any non-zero integer, so HelixScreen reads one as 1 | `END_PRINT` |

Direct feed is `AUTOINSERT=0 SILENT=2 USE_TRASH_ON_PRINT=0 REMOVE_FILAMENT=0`;
`SILENT=2` is the one that decides it. On stock zMod (`SAVE_ZMOD_DATA` defined, no `_IFS_VARS`, no
`[ifs]` module) the backend's bypass is that mode
(`src/printer/ams_backend_ad5x_ifs_ops.cpp#plan_bypass_locked`, `include/zmod_direct_feed.h`):

- Applies only where discovery finds `SAVE_ZMOD_DATA` and no `_IFS_VARS` macro (a plugin
  machine before its first rows still has the macro) and the `[ifs]` module is not live.
- `is_bypass_active()` reads `silent == 2`, so a restart shows the firmware's state, including
  a `SILENT=2` set in zMod's own menu. A write HelixScreen just sent reads as its target until a
  frame shows it, it fails, or a frame after its answer shows otherwise (the plugin's
  `_IFS_VARS external=` write too), so the external spool's Load sees bypass at once.
- `get_system_info()` reports `supports_bypass` wherever the firmware has a mode to switch
  (direct feed here, `external` on a plugin), so the toggle shows without "Enable Bypass
  Controls". On the Forge-X module it reports it only while bypass reads active.
- Enable saves the user's four values in the printer's config section
  (`ams/zmod_direct_feed_saved`) before one `SAVE_ZMOD_DATA` call writes 0/2/0/0. Values
  already at `SILENT=2` are not saved, except `REMOVE_FILAMENT` when the record lacks it
  (disable then sends `SILENT=0` with it), and enable refuses until a `save_variables` frame
  has arrived. A frame out of direct feed with no write pending drops the record: the user
  left direct feed in zMod's menu, so its values are stale.
- Disable writes the saved values back and drops the record once the call succeeds. With
  no record it sends `SILENT=0` alone. A record without `remove_filament` leaves that
  setting as the firmware has it.
- Both refuse while a print runs or is paused, or anything is under way. Enable also refuses
  while the toolhead holds filament ("Unload it before enabling bypass").
- A print start sends no lane map in bypass: zMod's Moonraker adds `SILENT=1` to a start
  carrying `tools`, which turns the IFS back on for that print
  (`src/printer/ams_backend_ad5x_ifs_slots.cpp#print_start_params`).

The lessWaste/bambufy plugins never read these settings (they disable
`_IFS_AUTOINSERT` and replace `_ZSDCARD_PRINT_FILE`); their bypass is
`_IFS_VARS external=`. The Forge-X module has no runtime direct-feed mode.

### Firmware behavior the code relies on

**Three records name the seated lane, and none is always right** (#1065, #995, #981):

| Record | Moves when | Goes wrong when |
|--------|------------|-----------------|
| `FFMInfo.channel` (`ffm_channel_`) | the firmware loads or unloads; its own unload reads it | never blanked on an eject, and just after a load the last file read still names the lane before |
| `IFS_STATUS` `Chan` (`seated_chan_`) | the switching mechanism engages a lane | also moves on a cold eject (`Chan:1` with `Ports:[false,...]` after ejecting idle lane 1) and when a lane is only picked in the color menu; 0 after a power cycle with a lane still loaded |
| `Extruder:` in `GET_ZCOLOR` | filament feeds | reads None on a loaded idle lane, and on some firmware after a runout or a print's end with filament still in the head |

`FFMInfo.channel` outranks `Chan`; a lane the same frame's `Ports` reads empty is not believed; an
empty head *switch* overrules both. The remembered lane fills in after a power cycle.

- **Homing in the macros.** `_INSERT_PRUTOK_IFS` and `_IFS_REMOVE_CURRENT_PRUTOK` open with `_G28`,
  whose body is `{% if "xyz" not in printer.toolhead.homed_axes %} _HOME {% endif %}` (ZMOD 1.7.1
  `mod/_mod/translate/*/base.cfg`, the same in every language). It homes an unhomed toolhead only,
  so homing first never homes twice (#1248).
- **Uploading `Adventurer5M.json` corrupts it.** Moonraker's upload does an `os.rename` from
  `/root/printer_data/tmp` to `/usr/prog/config` (`/opt/config` for ZMOD on Forge-X), which are
  different mounts, and Klipper then fails to boot (`EXDEV`). On the printer itself
  `write_adventurer_json_local()` writes the file directly.
- **An ejected lane's port reads occupied** for another 25 to 100 s, until the retract clears it,
  and the silk sensor lags the end of the retract by about a second.
- **A new color or type can come one parse before `Ports` reads the lane present** when a spool goes
  in, so the change checks hold their baseline until it does.
- **Dialog buttons echo in the console** as `// action:prompt_button <label>|<gcode>|<style>|<hex>`,
  for example `Change color|CHANGE_ZCOLOR SLOT=4 TYPE=SILK|primary|F72224`. They list what could be
  tapped, not what ran: the color grid alone carries 24 `CHANGE_ZCOLOR` commands.
- **A color of `''` breaks ZMOD's own dialog**, so a lane with a type and no color is written as
  `161616`, the default of `gcmd.get('HEX', '161616')` in zmod_color.py's `cmd_RUN_ZCOLOR`.
- **The file rarely changes while printing.** One long session read it 3,902 times for 3 changes,
  hence the 30 s pace.
- **Commands queue behind a stalled IFS command**, for minutes at worst, so `GET_ZCOLOR` can time
  out for no fault of its own and is sent silently.

### Open Issues & Debugging Notes

> **Test devices.** Much of the firmware behavior above comes from users' printers, primarily **raza616**'s; treat that field evidence as ground truth. Our own rig: ZMOD 1.7.2 on stock base 1.1.7, stock Klipper 12 MCU — see `printers/FLASHFORGE_AD5X_SUPPORT.md` § "Firmware Quirks and Operating Rules". Prefer regression tests + the mock backend (`HELIX_MOCK_AMS=ifs`) for anything that can't be exercised on hardware.

**Stuck-purge on load — KNOWN OPEN, UNRESOLVED.** Loading a lane via the multi-filament screen can leave HelixScreen stuck displaying "purging" indefinitely. **No confirmed cause; do not ship a speculative fix.** Dead ends already ruled out:

- *Head-sensor-clobber theory* — **disproved.** raza's live `QUERY_FILAMENT_SENSOR` showed both `head_switch_sensor` and `ifs_motion_sensor` detecting filament when loaded. (Bundle snapshots show `head_switch=false` in all three captures, but that reconciles to "nothing at the head *at capture time*" — raza had already unloaded — not a sensor inversion.)
- *`BlockingIOError [Errno 11]` at `gcode.py:459 _respond_raw`* — **red herring.** It's present in the *not*-stuck bundle too, in a bed-mesh-dump context. It's console-flood backpressure (drops echoed text, not state).

To actually crack it, capture — **while stuck**:

1. A debug bundle whose `log_tail` is **verified fresh** (its last timestamp == the bundle timestamp; see caveat below).
2. A simultaneous live `QUERY_FILAMENT_SENSOR` for both `head_switch_sensor` and `ifs_motion_sensor`.
3. A live `IFS_STATUS`.
4. zmod's own `/var/log/messages` — **the "did the load actually finish inside zmod" answer lives here, NOT in the bundle.**

> **Debug-bundle caveat (cost a whole investigation):** the bundle's `log_tail` can be a **stale ring buffer that predates the incident**. In the stuck-purge bundles the `log_tail` ended *before* the reported event, so the `RUN_ZCOLOR` / `IN_ZCOLOR` / `ActionPrompt` lines "read from the log" were an **old session**, and `klipper_log` was just a 74-second idle window (config dump + bed-mesh table). **Always confirm the `log_tail`'s last timestamp matches the bundle timestamp before trusting any "from the log" claim.** When the bundle is stale, the only valid runtime evidence is live console pastes.

### Key Files

| File | Purpose |
|------|---------|
| `include/ams_backend_ad5x_ifs.h` | Backend class declaration |
| `src/printer/ams_backend_ad5x_ifs.cpp` | Construction, startup, small getters |
| `src/printer/ams_backend_ad5x_ifs_status.cpp` | Status frames and save_variables applied to lane state |
| `src/printer/ams_backend_ad5x_ifs_zcolor.cpp` | G-code console listener and `GET_ZCOLOR` / `IFS_STATUS` results |
| `src/printer/ams_backend_ad5x_ifs_files.cpp` | `Adventurer5M.json`, `user.cfg`, `filament.json` |
| `src/printer/ams_backend_ad5x_ifs_ops.cpp` | Load, unload, change, eject, recovery, bypass, operation phases |
| `src/printer/ams_backend_ad5x_ifs_slots.cpp` | Slot edits, tool map, lane records, `_IFS_VARS` writes |
| `src/printer/ams_backend_ad5x_ifs_runout.cpp` | Runout detection and endless-spool backup |
| `include/firmware_lane_writer.h` / `src/printer/firmware_lane_writer.cpp` | Which firmware writes `lane_data` itself, and its edit command's identity parameters |
| `tests/unit/test_ams_backend_ad5x_ifs.cpp` and its numbered parts, `tests/unit/test_ams_backend_ad5x_ifs_2.cpp` to `tests/unit/test_ams_backend_ad5x_ifs_8.cpp` (their fixtures in `tests/test_helpers/ad5x_ifs_test_fixtures.h`) | Unit tests |
| `docs/devel/printer-research/FLASHFORGE_AD5X_IFS_ANALYSIS.md` | Protocol research |

### Automatic Setup

AD5X users running ZMOD firmware get automatic detection — no configuration needed. When HelixScreen connects to a Moonraker instance with IFS sensors, it:

1. Detects the IFS from the object list (see "Detection" above)
2. Sets `AmsType::AD5X_IFS`
3. Subscribes to `save_variables` and whichever of `ifs`, `ifs_materials`, `zmod_ifs` and `zmod_color` the printer has (`required_status_objects()`)
4. Creates the `AmsBackendAd5xIfs` backend
5. Queries initial state via `printer.objects.query`

---

Part of the filament system - see [FILAMENT_MANAGEMENT.md](FILAMENT_MANAGEMENT.md) for the shared architecture, slot metadata, and endless spool model.
