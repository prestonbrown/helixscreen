# ACE (Anycubic ACE Pro) Filament Backend

The Anycubic ACE Pro is a 4-slot dryer-equipped multi-material hub (8 slots in Rinkhals
"Combo" setups), surfaced through four different software stacks: native Anycubic
GoKlipper via Rinkhals (primary), community ValgACE/BunnyACE REST, the ACEPRO Klipper
driver (one unit per daisy-chained ACE), and multiACE on the Snapmaker U1 (driven by its
own backend, not this one). Topology is `PathTopology::HUB`; WebSocket on the native and
ACEPRO paths, REST fallback.

## ACE (Anycubic ACE Pro)

The ACE backend supports the Anycubic ACE Pro multi-material hub. The same hardware
shows up behind **several different software stacks**, and they expose *different*
Klipper/Moonraker interfaces. "ACE support" is therefore not one integration — it is
whichever of these the printer is running:

| # | Stack | Klipper / Moonraker surface | Transport | Audience | Backend status |
|---|-------|-----------------------------|-----------|----------|----------------|
| 1 | **Native Anycubic GoKlipper (via Rinkhals)** | `filament_hub` printer object (config `[ace]`) | WebSocket query/subscribe | **Primary real user base** — stock Kobra 3 / 3 V2 / 3 Max / S1 / S1 Max (Combo) flashed with [Rinkhals](https://github.com/jbatonnet/Rinkhals) | ✅ Handled (parses `filament_hub`) |
| 2 | **Community ValgACE / BunnyACE / DuckACE** | `ace` printer object + `ace_status.py` | `/server/ace/*` REST bridge | ACE Pro bolted onto a **non-Anycubic DIY printer** (niche; DuckACE abandoned) | ✅ Handled (REST fallback) |
| 3 | **ACEPRO driver** ([`Kobra-S1/ACEPRO`](https://github.com/Kobra-S1/ACEPRO), a Klipper extras module) | manager `ace` object (also registered as `ace_state`) + one `ace_instance_N` object per unit + `ace_status` Moonraker component | WebSocket query/subscribe + `/server/ace/*` REST | Kobra S1 / Kobra X / Kobra 3 family on vanilla Klipper or Kalico (often on an external Pi), one or more ACE Pro / ACE 2 units | ✅ Handled (object path: one unit per instance + manager `current_index`; REST: one unit, `/status` `ace_manager`) |
| 4 | **multiACE / SnapAce** ([`decay71/multiACE`](https://github.com/decay71/multiACE)) | `ace` printer object, but a **multi-unit** `aces[]` status shape | WebSocket only (no REST bridge) | **Snapmaker U1** with 1-4 ACE Pro / ACE Pro 2 units bolted on | ➡️ **Another backend** - recognized at detection; the Snapmaker U1 backend keeps the printer and `AmsBackendMultiAce` reads the `aces[]` shape ([FILAMENT_BACKEND_MULTIACE.md](FILAMENT_BACKEND_MULTIACE.md)) |

**How to think about the four:**

- **Path 1 (native)** is what almost every actual ACE user runs — it ships inside
  Anycubic's own GoKlipper firmware and is surfaced when the printer is reflashed with
  Rinkhals. This is the path the backend is built around.
- **Path 2 (community)** is ACE-on-a-DIY-rig: ValgACE (active), plus the BunnyACE/DuckACE
  forks (DuckACE abandoned). Integrates through Moonraker macros/endpoints rather than a
  native Klipper object.
- **Path 3 (ACEPRO)** is a Klipper extras driver, not a firmware fork: it runs on the
  Kobra S1 / Kobra X / Kobra 3 family under vanilla Klipper (or Kalico), drives one or
  more daisy-chained ACE Pro / ACE 2 units, and ships its own `ace_status.py` bridge
  beside its toolchange macros. Its live status surface is confirmed (user captures,
  #1069, captured on the `klipper-kobra-s1` firmware) and handled — see the Path 3
  section below. `ACE_CHANGE_TOOL` matches what the backend sends; its slot commands
  (`ACE_FEED`, `ACE_RETRACT`, `ACE_ENABLE/DISABLE_FEED_ASSIST`) need `INSTANCE=` beside
  `INDEX=` (see G-code Commands below). Full teardown:
  [`printer-research/ANYCUBIC_ACE_KOBRA_S1_LOG_ANALYSIS.md`](printer-research/ANYCUBIC_ACE_KOBRA_S1_LOG_ANALYSIS.md).
- **Path 4 (multiACE)** is ACE Pro hardware on a **Snapmaker U1**, and it is the one path
  the ACE backend is deliberately kept away from - see the section below.

> **Not on this table because another backend reads them:** an ACE run as an AFC unit
> (`AFC_ACE <name>` / `AFC_ACE2 <name>` on AFC's DEV branch) belongs to `AmsBackendAfc`
> ([FILAMENT_BACKEND_AFC.md](FILAMENT_BACKEND_AFC.md)). Forks of the Path 3 driver
> (ducati1198/acepro-any-klipper, Yheffe/KLIPPACE) publish the Path 3 surface, but KLIPPACE
> also registers a Happy Hare `mmu` shim that detection currently hands to the Happy Hare
> backend. ace2k (replacement ACE 2 firmware, `ace2k*` objects) has no backend. The project
> family tree and per-project notes:
> [printer-research/ANYCUBIC_ACE_DRIVER_LANDSCAPE.md](printer-research/ANYCUBIC_ACE_DRIVER_LANDSCAPE.md).

> The sections below (`filament_hub` schema, REST endpoints, etc.) document Paths 1-3,
> which the backend handles today. Path 4 is documented in its own section; detection
> recognizes it and hands the printer back to the U1 backend, so the schema work below
> does not apply to it.

### Path 4: multiACE (Snapmaker U1 + ACE Pro)

> **Not this backend's.** A U1 that gains [multiACE](https://github.com/decay71/multiACE)
> keeps its Snapmaker backend and its four-toolhead UI, and `AmsBackendMultiAce` adds the ACE
> units upstream of the heads. Its status shape, commands and data model:
> [FILAMENT_BACKEND_MULTIACE.md](FILAMENT_BACKEND_MULTIACE.md). This section covers only why
> `AmsBackendAce` stays away from it (prestonbrown/helixscreen#1426).

**The detection collision.** A U1 running multiACE reports *both* marker objects:
`filament_detect` (stock U1) sets `has_snapmaker_`, and `ace` (multiACE) sets `has_mmu_` +
`mmu_type_ = ACE`. The registration chain tests `has_mmu_` **first**, by design, since a real
aftermarket MMU should beat the U1 fallback. Here that would hand the printer to
`AmsBackendAce`, which requires a **top-level non-empty `slots` array**
(`src/printer/ams_backend_ace.cpp#select_ace_object`); multiACE nests its slots per unit under
`aces[]`, so the backend would find no status and fall back to a REST bridge
(`src/printer/ams_backend_ace.cpp#on_started`) that does not exist on a U1.

**What detection does about it.** `parse_objects()` treats ACE plus `filament_detect` on one
printer as multiACE, clears `has_mmu_`, and the chain falls through to the Snapmaker U1 backend
(`src/printer/printer_discovery_parse.cpp#parse_objects`). The ACE object names stay recorded
(they reach the hardware fingerprint), but this backend never subscribes them.

The discriminator is co-presence rather than multiACE's own `aces[]`/`device_count` markers,
because `printer.objects.list` carries object names without status: the backend decision is
made at discovery step 3, and status content does not arrive until the subscribe at step 7
(the timeline in `include/moonraker_discovery_sequence.h`). Co-presence is sound because
`filament_detect` is published by U1 firmware alone, and no ACE stack this chain matches runs
on an unmodded U1. The yield is scoped to `AmsType::ACE`, so a U1 carrying a filament system we
*can* read (Happy Hare, AFC) still hands that system the printer.

> **Do not confuse multiACE with the other U1 + ACE Pro mod.**
> [DnG-Crafts/U1-Ace](https://github.com/DnG-Crafts/U1-Ace) registers `ace_device`, which
> matches none of our ACE patterns, so `has_mmu_` stays false and the Snapmaker backend keeps
> that printer (its unload path: `src/printer/ams_backend_snapmaker_jobs.cpp#plan_job_locked`,
> #974). multiACE registers plain `ace`, which we do match, and reaches the U1 path only because
> detection then declines it. Worth checking which mod a U1 reporter has, because their
> ACE-side symptoms differ.

### Path 3: the ACEPRO driver

Confirmed from a live rig (#1069: Kobra-S1/ACEPRO driver @ c89fe17 on Kalico, 1x ACE Pro,
fw `V1.3.856`) — real captures — with the multi-unit surface read from the driver's source
(its `extras/ace` manager and instance modules). The defining property: **the surface
is split in two.** The top-level `ace` Klipper object is a *manager* with no slots (the
driver registers the same object a second time as `ace_state`); each unit publishes its
own `ace_instance_N` object, a separate Klipper object, so a notify frame carries any
subset of them; and **no slot is ever reported "loaded"** — the manager's `current_index`
is the only seat signal.

**Manager — `ace.get_status()`:**

| Field | Meaning |
|-------|---------|
| `ace_instances` | Unit count |
| `current_index` | **The loaded-tool signal.** The driver's tool number across every unit (`tool = instance*4 + local_slot`; each slot also publishes its own `tool`); `-1` = nothing loaded. This is the fourth and last explicit seat signal `src/printer/ams_backend_ace.cpp#parse_ace_object` arbitrates, via `seat_from_tool_locked`, which finds the slot by the `tool` each slot publishes |
| `toolchange_in_progress` | `true` only while a toolchange runs. A failed one leaves `target_index` set for RESUME, so without this flag set the target shows as neither busy nor pending. Drivers from before 2026-10-29 lack it: there a target counts only during a running print or our own load (`src/printer/ams_backend_ace.cpp#driver_changes_tool_locked`) |
| `target_index` | Tool number being changed *toward* mid-swap (`-1` when idle). While a toolchange runs and it names an unseated tool it is `pending_target_slot` and an idle hub reads as a driver-raised action: LOADING from an empty head; swapping out a seated tool, UNLOADING (path on the outgoing lane) until `rdm_sensor` clears, then LOADING on the target lane. The sensor is made again by the incoming strand, so a per-swap latch, not the sensor alone, holds the phase (`src/printer/ams_backend_ace.cpp#report_firmware_action_locked`). |
| `endless_spool_enabled`, `endless_spool_match_mode` | Endless-spool config (`false` / `"exact"` captured) |
| `ace_pro_enabled` | Master switch; presence is the capability |
| `toolhead_sensor`, `rdm_sensor` | Path sensors (toolhead, hub). With nothing seated, or during a driver-started swap, they place the strand: toolhead made = `TOOLHEAD`, hub only = `OUTPUT` (`#get_filament_segment`). A seated tool outside a swap answers `NOZZLE` once `target_index` is `-1` or the toolhead sensor is made; while the driver still targets it short of the toolhead (a retried feed keeps `target_index` on the current tool) the sensors place the strand. The driver persists `target_index` and can leave it latched on a loaded tool, which is why the toolhead sensor alone ends the retry. A seated tool with both sensors clear is a feed the driver paused on: `current_tool`/`current_slot` keep naming it, but it is published as not loaded and its slot is not stamped LOADED (`#path_empty_under_seat_locked`) |

**How the backend reads it** (`src/printer/ams_backend_ace.cpp#on_started`): the bootstrap
queries every `ace_instance_N` that discovery found (`ace_instance_0` to `3` when it found
none) beside `ace` and `filament_hub`. It commits to the object path when an instance carries
slots; every instance is then unit N, parsed in ascending N, and a manager-shaped `ace` in the
same response or notify frame is parsed after the units
(`#parse_instances_then_manager`), so the seat stamps onto populated slots. A manager-only
frame clears or moves the seat and nothing else. Notify frames hold only the units that
changed (`#handle_status`); a unit's frame may leave out slots, humidity or its link, and a
field a frame does not restate keeps its last value.

**Unit — `ace_instance_N.get_status()`** (the captured rig exposes `ace_instance_0`; an ACE 2 publishes the same keys plus the ones marked ACE 2):

| Field | Meaning |
|-------|---------|
| `status` | Unit state string (`"ready"` captured); same loading/unloading/error vocabulary the backend maps to `AmsAction` |
| `dryer_status` / `dryer` | The dryer, `{status, target_temp, duration, remain_time}` — same nested shape as Path 1's `dryer`. A unit that has answered a status poll states it as `dryer_status`; before its first answer the driver's default carries `dryer`. Both spellings are accepted (`src/printer/ace_slot_parse.cpp#read_dryer_state`) |
| `humidity` (ACE 2) | The unit's humidity sensor; an ACE Pro states none. Kept on the unit's environment through frames that omit it |
| `status_code` (ACE 2), `slots[].status_code` / `slots[].status_detail` | Device fault detail; not read |
| `temp` | Ambient/unit temperature (top-level; feeds `DryerInfo.current_temp_c`) |
| `slots[4]` | Per-slot inventory; each entry carries `index`, **`tool`** (its own global tool index), `status` (**inventory only** — `"ready"`/`"empty"`, never `"loaded"`), `color` (`[r,g,b]`), **`material`** (not `type`; the backend reads `material` first with `type` as the ValgACE fallback), `temp` (print temp), `rfid` |
| `slots[].park_state` | `"unknown"` / `"parked"` / `"loaded"`, not persisted: every slot reads `"unknown"` after a driver restart. Parsed on both the object path and `/server/ace/slots` (`src/printer/ams_backend_ace.cpp#apply_slot_delta_locked`). An absent field or any other string is `unknown`, which draws as before. An idle slot (not the seat, `target_index` `-1`, action idle) with filament present and `park_state` `"parked"` draws its strand at `OUTPUT`, the segment the hub sensor uses (`#slot_parked_at_hub_locked`). `"parked"` covers an RDM-verified park just short of the hub and a fixed-length toolhead-only unload that need not reach it; the driver does not tell them apart yet, so both draw at the hub. `"loaded"` adds nothing: the seat and the sensors place that strand. The sensors, the seat and the toolchange phase rules always win |
| `instance` | N, the unit's place in the chain |
| `protocol` | `"ace1_json"` (ACE Pro) or `"ace2_proto"` (ACE 2) |
| `model`, `firmware`, `boot_firmware`, `usb_port`, `usb_path` | Identity/telemetry (`"Anycubic Color Engine Pro"` / `"V1.3.856"` captured). An ACE 2 whose device reports no model gets the driver's own label (`"ACE2 (Shared Bus)"` or `"ACE2 (<port>)"`) |
| `connection_state` | `connected`, or `initializing` / `connecting` / `reconnecting` / `disabled`; read as the unit's link |
| `feed_assist_slot` | The unit-local slot the driver is feed-assisting, `-1` for none. The driver turns it on at the end of a load and keeps it on through a print. The Feed Assist toggle shows it for the loaded slot (`src/printer/ams_backend_ace.cpp#feed_assist_action_locked`), carries no value until the unit has stated it, and is disabled with nothing loaded, where `ACE_ENABLE/DISABLE_FEED_ASSIST` would have no slot to mean |


**Units** (`ace_instances` of them; observed with an ACE Pro and an ACE 2). The driver
numbers its instances in USB daisy-chain order, ACE Pro units first and ACE 2 units on the
shared bus after them, and `ace_instance_N` is unit N here, its slots numbered globally
after the units before it (`#index_units_locked`). A delta for one instance updates that
unit only, looked up by its number (`#ace_instance_objects`, numeric order, instances
below `kMaxUnits`). Only an instance that carries `slots`, or the bootstrap's pick, puts
the backend on this path: a slotless delta on a rig the REST bridge serves is ignored. A
unit named before the ones below it have reported leaves them as four disconnected
placeholder slots, so numbering never shifts; a placeholder no instance has reported is
`absent` and takes no dryer or slot command, since no instance answers to its
`INSTANCE=`. The bootstrap answer names every unit there is, so units it does not name
are dropped (`#keep_units`), as on a restart onto a shorter chain or another driver.
A unit created after the manager's last sensor frame takes the sensor readings already
in hand. Every ACEPRO lane names the `extruder` and the hub `ace`: all units feed one
toolhead through the one hub `rdm_sensor` watches.

- **Names** (`#apply_unit_identities_locked`): a unit shows the short product name for
  its `protocol`, `ACE Pro` (`ace1_json`) or `ACE Pro 2` (`ace2_proto`; anything else
  reads `ACE Pro`), numbered `#2`, `#3` when a name repeats. Product names, so not
  translated. The `model` string stays the unit's `name`, never its display name, and the
  protocol words never reach the screen. Model, protocol and
  firmware are kept per unit, apart from the units, so identity a frame states before the
  unit's slots arrive is not lost; each unit carries its own `firmware_version`, and the
  system version is unit 0's.
- **Tools**: a slot's tool is the `tool` it publishes, taken only as an integer below
  `kMaxUnits * kSlotsPerUnit` (`src/printer/ace_slot_parse.cpp#read_slot_tool`) and kept
  as the slot's `mapped_tool`, which `sync_tool_map_from_slots` publishes in both
  directions (`#slot_for_tool_locked`, `#tool_for_slot_locked` read it). `ACE_CHANGE_TOOL
  TOOL=` sends that number. A slot the
  driver has named no tool for refuses a load. A `current_index` naming a tool whose unit
  has not reported is stated with no slot marked, and every instance frame resolves the
  seat again, so it lands once that unit's slots arrive.
- **Status**: each unit's `status` word is kept apart, so one unit reading `ready` does
  not end another's `loading` (`#report_firmware_action_locked`). While a load or unload sent from the
  screen runs, the driver's words only move it between its phases; its own answer ends it,
  and a unit's error shows from then on. `connection_state` sets the unit's link.
- **Dryer**: each unit keeps its own dryer and environment, and the dryer commands name
  it: `ACE_START_DRYING INSTANCE=N TEMP= DURATION=` and `ACE_STOP_DRYING INSTANCE=N`
  (`#dryer_instance_locked`). **Without `INSTANCE=` the driver acts on every unit**, so
  the backend never omits it once it has seen this driver. The limits are the ACE Pro
  defaults (`src/printer/ace_slot_parse.cpp#ace_pro_dryer_info`): the driver checks each
  unit against its configured `max_dryer_temperature` (60 by default) but does not
  publish it.

**REST surface** (`ace_status.py`; used when no slot-bearing object answers the initial
query). **The REST path shows one unit only**: instance 0, at unit 0. The backend polls
`/status?instance=0` and `/slots?instance=0` (`#kRestStatusPath`; the ValgACE bridge
ignores the argument), reads each REST slot's `tool` as the object path does, and names
the instance `/status` reports serving in its slot and dryer commands
(`#ace_instance_for_unit_locked`). A chain with no instance 0 answers those polls with HTTP 200 and a
result carrying only `error`; that counts as a failed poll (`#rest_result_answered`): the
inventory stands, and with no data ever the missing-bridge error surfaces.

**Pushed by the HelixPrint plugin.** Where the plugin's `vendor_ace` feature is ready
(`moonraker-plugin/helix_vendor_ace.py`), the plugin calls the same two endpoints in-process
and broadcasts their answers as `notify_helix_vendor_state` (vendor `ace`, payload
`{"status": ..., "slots": ...}`, `error` answers included, plus `failures` while reads are
failing) only when it changed. The
plugin reports the feature ready only after a read returned data, and unavailable again
after three failed reads in a row. While it pushes, the polling thread drops to a 30 s
backstop (`#rest_data_poll_due`, `kVendorPushBackstop`), and `#on_vendor_state` hands each
answer where a poll's would go: data to `#apply_rest_status` / `#apply_rest_slots`, a status
error to `#note_rest_status_failure` (the failure count and the missing-bridge toast).
Status frames are the tick that re-reads the plugin's state (`#refresh_vendor_push`): a
probe on the current connection that finds the feature ready owes one poll of both
endpoints, and anything else (no probe since a reconnect, the feature gone) puts the thread
back on its own cadence. `on_started` / `on_stopping` reset the tracker. The rule is `vendor_state_source()` (`include/vendor_state_push.h`),
shared with the AD5X IFS backend; the plugin side is in
[HELIXPRINT_PLUGIN.md](HELIXPRINT_PLUGIN.md).

| Endpoint | Behavior |
|----------|-----------|
| `GET /server/ace/status[?instance=N]` | One instance's `get_status()` verbatim **plus** an envelope: `instance_index` (the instance served), `instances[]` (every unit's get_status), `ace_manager` (the manager fields — **`current_index` seats here**, `#parse_status_response`), `ace_instance_count`. With `?instance=N` it serves instance N. **Without it the bridge picks the instance whose number equals `current_index`** (a tool number, not an instance), else instance 0, so the served unit would change with the seat, which is why the backend always asks for instance 0. The top-level `status` field is the action alias for the bridge's `action` |
| `GET /server/ace/slots[?instance=N]` | `{slots: [...]}` — the slots of the instance `/status` would serve for the same arguments, each with its `tool`; `material` key confirmed live |
| `GET /server/ace/info` | **404 — this driver's bridge has no such endpoint.** The backend treats /info as optional and identifies the hardware from /status's model + firmware |
| `POST /server/ace/command` | Passes `ACE_*` gcode through — `ACE_CHANGE_TOOL TOOL=`, `ACE_START_DRYING [INSTANCE=] TEMP= [DURATION=]`, `ACE_STOP_DRYING [INSTANCE=]` are source-confirmed, matching what the backend sends |

### Detection

ACE is detected from `printer.objects.list`: `filament_hub` (native Anycubic/Rinkhals), `ace` (community drivers, and the ACEPRO manager) **or** any `ace_instance_N` (ACEPRO units).

### Native `filament_hub` Status Schema

The native GoKlipper `filament_hub.get_status()` is **flat and single-hub** (one hub, 4 slots). Multi-unit "Combo" configurations (8 slots) are a Rinkhals-layer abstraction stacked above this single-hub GoKlipper object.

| Field | Type | Meaning |
|-------|------|---------|
| `status` | string | Overall hub status |
| `dryer.status` | string | Dryer running/idle |
| `dryer.target_temp` | int | Dryer target temperature |
| `dryer.duration` | int | Configured drying duration |
| `dryer.remain_time` | int | Remaining drying time in seconds on both generations; `duration` is minutes on the ACE Pro and seconds on the ACE 2 Pro (`src/printer/ace_slot_parse.cpp#dryer_duration_minutes`) |
| `temp` | int | Hub temperature |
| `slots[]` | array | Per-slot state (4 entries) |
| `slots[].index` | int | Slot index |
| `slots[].status` | string | `empty` / `ready` / `preload` / `running` / `runout` |
| `slots[].sku` | string | Filament SKU |
| `slots[].type` | string | Filament material type |
| `slots[].color` | `[r, g, b]` | Slot color |
| `current_filament` | string | Loaded slot as `"<unitId>-<localIndex>"` (e.g. `"0-2"`); empty/absent = nothing loaded |

### G-code Commands (native `ACE_*`)

These are the native verbs from GoKlipper `extras_ace.go` (ValgACE mirrors them); the backend drives the native path with exactly these:

| Command | Action |
|---------|--------|
| `ACE_CHANGE_TOOL TOOL={n}` | Load slot (or `-1` to unload) |
| `ACE_FEED INDEX={i} LENGTH={mm} SPEED={s}` | Feed filament from a slot |
| `ACE_RETRACT INDEX={i} LENGTH={mm} SPEED={s}` | Retract filament to a slot |
| `ACE_ENABLE_FEED_ASSIST INDEX={i}` | Enable feed assist on a slot |
| `ACE_DISABLE_FEED_ASSIST INDEX={i}` | Disable feed assist on a slot |
| `ACE_START_DRYING TEMP={t} DURATION={m}` | Start drying |
| `ACE_STOP_DRYING` | Stop drying |

Load, Select and a tool change all send one `ACE_CHANGE_TOOL TOOL=<n>`: Select loads the slot,
and with another tool seated the driver retracts that one first. Unload sends `TOOL=-1`. None is
homed first. `ACE_CHANGE_TOOL` blocks Klipper's G-code queue until the change is over, so nothing
sent meanwhile can stop it: a `TOOL=-1` would run after a load and unload it again. Hence
no Abort is offered, and `cancel()` during a change, ours or one the driver started, refuses as
not supported (`#plan_job_locked`). With nothing under way it succeeds and sends nothing. A refused change ends in an error with
Klipper's own words and leaves the nozzle hot for a retry; one that ran, or whose answer was
lost, starts the delayed nozzle cooldown (`JobPlan::nozzle_done`). When its answer times out
(300 s), the action stands until Klipper has finished the script (`wait_out_script()`), and the
seat is left to the driver's frames.

> The ACEPRO driver resolves the unit for `ACE_FEED`, `ACE_RETRACT` and
> `ACE_ENABLE/DISABLE_FEED_ASSIST` (and `ACE_SET_SLOT` and the other slot verbs) from
> `T=<tool>` or `INSTANCE=<unit> INDEX=<local slot>`, and rejects `INDEX=` alone ("Must
> specify either T=<tool> or INSTANCE=<inst> INDEX=<slot>", prestonbrown/helixscreen#1821).
> Once the backend has seen an `ace_instance_N` object or the REST bridge's `ace_manager`,
> `src/printer/ams_backend_ace.cpp#slot_command_locked` sends the `INSTANCE=` form with the slot's
> own unit's instance and its local index (on the REST path, the instance `/status`
> serves); GoKlipper and ValgACE keep `INDEX=`. With nothing seated the commands address
> the first slot of the first unit present, as slot 0 is on every driver; a slot on an
> `absent` placeholder refuses them. A seated tool whose unit has not reported
> its slots refuses them, since slot 0 would feed a second strand into its path.

> Note: `ACE_RECOVER` and `ACE_RESET` are **not** native GoKlipper commands — do not send them on the native path.
> When discovery lists `filament_hub`, `reset_available()` and `recover_available()` answer false
> and `reset()` / `recover()` refuse with `NOT_SUPPORTED`, sending nothing.

`reset()` sends `ACE_RESET` only once the backend is started and not busy
(`JobPlan::needs_idle`); `recover()` sends `ACE_RECOVER` once it is started, busy or not, since a stuck operation is what
recovery is for. So an ACE wedged in `LOADING` or `PAUSED` refuses the sidebar Reset and Device
Operations' Home as busy, while Recover still goes out.

### REST Endpoints (community fallback only)

These belong to ValgACE's Moonraker component (`ace_status.py`) and are used **only** on the community fallback path; the native Rinkhals deployment never uses them. BunnyACE/DuckACE users must install ValgACE's `ace_status.py` separately to get this bridge.

| Endpoint | Method | Description |
|----------|--------|-------------|
| `/server/ace/info` | GET | System information (model, version, slot count) |
| `/server/ace/status` | GET | Current state (dryer, loaded slot, action) |
| `/server/ace/slots` | GET | Slot information (colors, materials, status) |

### Threading

- **Native path (`filament_hub`):** WebSocket query + subscription. State is held under `mutex_`; updates arriving on the WebSocket background thread are deferred to the main thread via `token.defer(...)` (L081-safe — never mutate UI state directly from the WS callback).
- **Community fallback path (`ace`):** a background polling thread passes every ~500 ms while the backend is active. It polls `/status` and `/slots` on every pass during a filament operation, a drying run or a print, and for 10 s after a start, a command or a changed answer; otherwise every 2 s (`#rest_data_poll_due`, `#refresh_rest_busy`). The thread never takes `mutex_`, because `#on_stopping` joins it with `mutex_` held. While the HelixPrint plugin pushes the bridge's state, the thread keeps running but polls `/status` and `/slots` only every 30 s (`VendorStateTracker::pushing()` is atomic); pushes arrive on the WebSocket thread and are deferred to the main thread like every other callback.

### Tag reading

`tag_reading()` keeps a bay's last frame whose `rfid` says identified (`true`, or `2` in
the integer form): material, color, and `temp_min`/`temp_max` when the frame carries them.
A finished read that found no tag (`1`), a frame stating the hub's own memory (`false`) or an emptied bay drops it; `0` and
`3` are a read not finished yet and leave it standing. Both parse paths, the subscription
and the REST bridge, record it (`src/printer/ams_backend_ace.cpp#note_tag_frame_locked`).

### Slot edits

Where an edit goes depends on the driver:

- **ACEPRO** (an `ace_instance_N` object, or the REST bridge's `ace_manager`): the driver keeps
  each slot's color, material and temperature in its inventory, so `apply_user_edit()` writes
  them with `ACE_SET_SLOT INSTANCE=<unit> INDEX=<local> COLOR=R,G,B MATERIAL="<m>" TEMP=<t>`
  (all three required by the driver; TEMP is the edit's nozzle midpoint, else the material's
  default, 1-300; an edit with no color re-sends the one the inventory holds, else the "no
  color" gray `kAmsDefaultSlotColor`), and the lane shows the edit as Pending until the hub restates it. An edit
  naming no material is refused through the editor's inline error, except one that also clears
  the color, which is `ACE_SET_SLOT ... EMPTY=1`: Clear Spool's cleared edit sends that, once
  (`clear_slot_override()` is the lane half); the slot's presence comes back from the hardware
  on the next heartbeat. The slot shows the edit at once, and it goes back when the driver
  refuses the write; a write nothing answered keeps it
  (`src/printer/ams_engine_backend.cpp#apply_user_edit`). A record in `lane_data` is saved once
  the driver has answered; one in the private namespace is saved at once and put back on a
  refusal (`src/printer/ams_subscription_backend.cpp#hold_record_save_locked`). The driver's single per-slot `temp` is read as the slot's
  temperature, so an edit that does not move it re-sends what the hub holds. The hub's color
  and material outrank the lane record. Parameters read from the driver source
  (Kobra-S1/ACEPRO, `cmd_ACE_SET_SLOT` in its ace commands module, commit 92ecc1ca); not run on hardware.
  A material holding `%`, an apostrophe or a control character is refused with nothing sent:
  the driver saves its inventory through Klipper's `SAVE_VARIABLE`, whose ConfigParser raises
  on `%` and shuts Klipper down, and releases before d9b927b1 single-quote that value
  unescaped (`src/printer/ams_backend_ace.cpp#ace_material_refusal`).
- **Every other driver** (GoKlipper's `filament_hub`, ValgACE/BunnyACE `ace`, the REST bridge
  without `ace_manager`): nothing writes a slot, so the lane record is the edit. The color,
  material and brand the record states stand over the hub's memory
  (`src/printer/ams_backend_ace.cpp#file_hub_reading_locked`, `helix::ace::yield_to_record`);
  a different spool going in clears the record and the hub's reading shows again. A record
  that comes, changes or goes between two `slots` frames (Clear Spool, another client's write
  or delete) files the kept reading again beside it, so the slot follows at once
  (`src/printer/ams_backend_ace.cpp#refile_hub_reading_locked`). The repaint drops every field
  no source states any more and keeps the seated slot LOADED
  (`src/printer/ams_backend_ace.cpp#repaint_locked`).

Either way the lane record carries the rest: brand, spool, weights, temperatures.

**Where the record lives.** ACEPRO's lane sync replaces every `lane_data` record at each
Klipper start, print end and inventory change, and deletes `lane<N>` keys it does not know,
the external spool's among them. So on a printer with `ace_instance_N` objects no lane record
opens until Klipper has said what the driver's config is
(`src/printer/ams_backend_ace.cpp#ask_lane_sync`, asked at start and whenever Klipper gets
ready, again every 10 s without an answer):

| `configfile.settings.ace` | Records in |
|---------------------------|------------|
| `moonraker_lane_sync_enabled` true, `moonraker_lane_sync_namespace` `lane_data` (the defaults since v0.7.2) | `helix-screen-ace-overrides`; no firmware copies |
| Sync off, on another namespace, or no such option | `lane_data` |
| No `[ace]` section | `helix-screen-ace-overrides`, since the sync is on by default |

Klipper lists options left at their default too, so this answers for releases whose status has
no `lane_sync_enabled` (V0.8.1 and earlier), and that status field also reads false when the
driver fails to build its status. `FILAMENT_SLOT_METADATA.md` § "Extras namespaces: AFC and
Happy Hare" has the move between the two. The private record has no color, material,
temperature or multi-color list: the first three are the driver's.

**Another material from the hub.** The record's `helix_fingerprint` holds the material the hub
stated for the spool the record describes: an edit sets it, and a record without one takes the
first material it meets. After every read of the records
(`src/printer/ams_backend_ace.cpp#compare_hub_materials`), on every driver, a hub material that
names another polymer, filler or finish
(`src/printer/ams_backend_ace.cpp#names_another_material`; ASA for ABS counts) asks the
same-spool question, so an `ACE_SET_SLOT` from Fluidd or a swap while HelixScreen was off does not
leave the old spool linked unnoticed. Nothing is cleared without the user, and Clear here drops
HelixScreen's record alone (`src/printer/ams_state.cpp#drop_slot_record`): the hub's new values are
the truth, so no `ACE_SET_SLOT ... EMPTY=1` goes out.

- Silent: a color alone, an empty or `Unknown` material, an empty bay, an edit of ours the hub has
  not restated, and a plain name beside its own finish or rating (PLA, PLA+).
- Silent: the tag's material coming back after an edit. ACEPRO keeps the material we send as it
  is, but `ACE_SET_SLOT` marks the slot unread, so a tagged spool is read again and the tag's
  material replaces ours (`src/printer/ams_backend_ace.cpp#tag_put_back_locked`).
- The notice stays until it is answered, and an unanswered question comes back after a restart. Its X
  says the spool is the same and makes the material the record's, if the hub still states it. An edit does that too when it changes the
  material or the spool link; a saved pressure advance answers nothing. On the lane feeding a print
  the question waits for the end of the print.
- Each slot has its own notice, so two changed slots are two questions.
- An insert read before the records open is judged once they are, against the spool the bay held
  first (`src/printer/ams_backend_ace.cpp#judge_waiting_inserts`).
- Inserts are judged on the object path only. A spool put in on a rig read through the REST bridge
  asks nothing unless the hub's material changes.
- An insert that asked leaves the material as it was, so another material set for that spool next is
  asked about as well.

In `lane_data`, a slot nobody edited gets a firmware copy instead, which no read takes for an edit
(`FILAMENT_SLOT_METADATA.md` § "Firmware copies"). Clear Spool on a slot whose hub still states
a material therefore leaves a copy at the next poll, from the reading kept in
`hub_readings_`; no new `slots` frame is needed. A slot whose `tool` differs from its index
gets none: behind a printer-side tool changer ACEPRO numbers its lanes by tool, so a copy under
the slot's index would describe another tool's lane.

What each driver states for a loaded slot with no tag that nobody set:

| Driver | Material, color | Copied |
|--------|-----------------|--------|
| GoKlipper `filament_hub` | `PLA`, black, with `source: 3` (seen on an empty slot; 1 is a tag, 2 a user) | No: read as no material and no color (`SlotDelta::identity_is_default`), so the slot shows the gray "?" spool |
| ACEPRO | `Unknown`, black, temperature 0 | No: a placeholder |
| ValgACE, and its bridge | The hub's own answer; before one, `""` and black | No while the type is empty |
| BunnyACE, DuckACE | No `slots` published; the ValgACE bridge | No while the type is empty |

Black beside a real material is copied: every fill-in black comes with one of the
materials above, except an ACEPRO tag that carries a material but no color.
A write that does not reach the printer refuses the edit and leaves the record as it was.

**Temperatures.** ACEPRO's per-slot `temp` is the slot's nozzle temperature, over the record's
(`#firmware_holds_nozzle_temp_locked`). Other drivers take no edit, so the lane record's nozzle
temperature stands over the `temp_min`/`temp_max` their bridge reports, across restarts too, until
the record is cleared. The bed temperature is always the record's.

### Capabilities

| Feature | Supported | Editable |
|---------|-----------|----------|
| Endless Spool | Once the driver publishes `endless_spool_enabled` (ACEPRO) | On/off (`ACE_ENABLE_ENDLESS_SPOOL` / `ACE_DISABLE_ENDLESS_SPOOL`) and the match mode (`ACE_SET_ENDLESS_SPOOL_MODE MODE=exact`, `material` or `next`, a device action); the driver picks the swap target from its match mode, so there is no per-slot backup (`src/printer/ams_backend_ace.cpp#get_endless_spool_capabilities`) |
| Tool Mapping | No | `T<n>` loads the slot whose published `tool` is n, else slot n; no editable table |
| Bypass Mode | Where the rig publishes `ace_pro_enabled` and has bypass macros | The macros (`ACE_BYPASS_ON` / `ACE_BYPASS_OFF` by default, user-overridable in settings) throw the ACE master switch, only while nothing is under way; turning it on also refuses with a tool seated; with no macros `enable_bypass()` refuses (prestonbrown/helixscreen#1677, `src/printer/ams_backend_ace.cpp#plan_job_locked`) |
| Spoolman | No link in the firmware; the lane record carries the spool | Yes, in HelixScreen |
| Auto-Heat on Load | No | -- |
| Dryer | Yes | Built-in hardware dryer |

### Dryer Control

ACE is the primary backend with integrated dryer support. The `DryerInfo` struct provides:

- Current/target temperature
- Duration and remaining time
- Whether the fan speed can be set (`supports_fan_control`, false on an ACE)
- Hardware capability limits (min/max temp, max duration)

Drying presets are derived from the filament database via `get_default_drying_presets()`.

On the native path, live dryer state (status, target temp, duration, remaining time) is parsed directly from `filament_hub.dryer`. On the ACEPRO driver each unit has its own dryer, addressed by `INSTANCE=` (Path 3 above). A start is refused while filament moves (`src/printer/ams_backend_ace.cpp#dryer_start_gcode_locked`). A running cycle is not changed in place: the screen asks, then stops and starts it.

---

Part of the filament system - see [FILAMENT_MANAGEMENT.md](FILAMENT_MANAGEMENT.md) for the shared architecture, slot metadata, and endless spool model.
