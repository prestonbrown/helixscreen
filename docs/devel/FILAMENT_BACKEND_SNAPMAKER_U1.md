# Snapmaker U1 (SnapSwap) Filament Backend

> HW-VERIFY-PENDING: mostly written from source. Only the items listed under Status were checked on a U1.

The Snapmaker U1 is a 4-toolhead parallel toolchanger: four independent extruders
(`extruder`, `extruder1`-`extruder3`), each with its own filament path from its own
feeder slot to its own nozzle — no hub, no selector, no shared bowden. Topology is
`PathTopology::PARALLEL`; tool N sources slot N directly (fixed 1:1 mapping). Spools
identify per channel via RFID (`filament_detect.info`). Platform context:
[printers/SNAPMAKER_U1_SUPPORT.md](printers/SNAPMAKER_U1_SUPPORT.md).

## Snapmaker U1 (SnapSwap)

> **Status: partly verified on hardware.** Checked on a physical U1:
>
> - the `AUTO_FEEDING` load and unload commands and the pause classification (firmware
>   20260608, #991)
> - the 39 `channel_state` values, captured live from that firmware
> - the pre-print feed skip and the routing reset when a print ends
>   ([Confirmed on hardware](#confirmed-on-hardware))
> - what `SET_PRINT_FILAMENT_CONFIG` and `filament_detect/set` do to a head's record
>   ([Commands the Backend Emits](#commands-the-backend-emits))
>
> Not checked: the RFID read path against physical tags, the resume-after-runout chain end to
> end, and the items marked **hw-verify** or "not yet run". Treat everything else as read from
> source.

### Hardware and Topology

One unit ("SnapSwap"), four Feeders, one per toolhead:

```
  Feeder 1 ── Toolhead 1   (gcode T0)   each feeder has its own path and nozzle
  Feeder 2 ── Toolhead 2   (gcode T1)
  Feeder 3 ── Toolhead 3   (gcode T2)
  Feeder 4 ── Toolhead 4   (gcode T3)
```

Both columns above are what the U1's own firmware UI shows: "Feeder 1".."Feeder 4"
where filament enters, "Toolhead 1".."Toolhead 4" at the printing end, each
numbered from 1. The gcode tool index is the separate, 0-based identity a user
types into a console (`T0`-`T3`, matching `extruder`/`extruder1`-`extruder3`),
which is why it is spelled out per row rather than folded into either column.

- `kNumTools = 4`, slot `i` carries `extruder_name` `"extruder"` / `"extruder{i}"`
  (`src/printer/ams_backend_snapmaker.cpp#AmsEngineBackend`).
- `PathTopology::PARALLEL` on both the unit and `get_topology()`
  (`include/ams_backend_snapmaker.h#AmsBackendSnapmaker`). Because every feeder has an independent
  path, `needs_unload_before_load()` is answered by the base class — the serial
  feeder rule never applies (`include/ams_backend_snapmaker.h#AmsBackendSnapmaker`).
- `tip_method = TipMethod::NONE` — the U1 has no cutter and forms no discrete tip;
  unload is heat + retract, so the unload stepper renders "Heat nozzle -> Retract"
  (`src/printer/ams_backend_snapmaker.cpp#AmsEngineBackend`).
- `tool_to_slot_map` is seeded with identity because that is the literal truth about
  this machine's **physical attachment**: four heads, each permanently holding its own
  spool (`src/printer/ams_backend_snapmaker.cpp#AmsEngineBackend`). Its consumers are the ones that need
  attachment — the Load/Unload slot resolver (`filament_op_slot_resolver.h`) and the
  persisted tool-map ledger (`ams_tool_map_sync.h`).

  It is **not** the print routing, and nothing may read it as such. Which head prints
  logical tool N is a separate question answered by `print_task_config.extruder_map_table`
  and published by `get_tool_mapping()`. The two coincide only when nothing is remapped.
  The gcode viewer resolves colors through `get_tool_mapping()`, so this map has no
  display job (read as routing, it would paint a whole 4-tool model in one head's
  filament).
- A slot select IS a physical tool change: it sends the same `T{n}` and moves the
  carriage (`kTraits.select_slot_moves_toolhead = true`, `src/printer/ams_backend_snapmaker_jobs.cpp#plan_job_locked`).

### Detection

**Wired to one object.** `PrinterDiscovery::parse_objects()` sets `has_snapmaker_` when
the Klipper object list contains `filament_detect` — unique to U1 firmware
(`src/printer/printer_discovery_parse.cpp#parse_objects`). Registration order matters: a real aftermarket
MMU (AFC, Happy Hare, …) wins even on U1 hardware that also reports
`filament_detect`; the Snapmaker backend is the fallback for a stock U1 with no MMU,
and a bare `toolchanger` object alone is not enough (`src/printer/printer_discovery_parse.cpp#parse_objects`).

`AmsType::ACE` is the one exception to that precedence. An `ace` object beside
`filament_detect` is multiACE, whose slots are nested per unit
under `aces[]` rather than in the top-level `slots` array `AmsBackendAce` reads, so
detection declines it and leaves the printer here (prestonbrown/helixscreen#1426). The
factory then builds `AmsBackendMultiAce`, the Snapmaker variant that adds the ACE units
([FILAMENT_BACKEND_MULTIACE.md](FILAMENT_BACKEND_MULTIACE.md)). The other
U1 + ACE Pro mod, DnG-Crafts/U1-Ace, registers `ace_device`, matches no ACE pattern at all,
and reaches this backend without the exception being involved.

`AmsType::AFC` has the same exception for one stub. PAXX ships **AFC-Lite**, a status-only
layer that impersonates [AFC](FILAMENT_BACKEND_AFC.md) so Fluidd and Mainsail will draw their
AFC panel for the U1's four extruders; its own docs call it "a status reporting stub" that
"does not implement actual AFC hardware control", and every macro it defines wraps the U1's
native `AUTO_FEEDING` / `SET_PRINT_FILAMENT_CONFIG`. Its unit reports empty `extruders` and
`hubs`, so AFC infers the unit as `HUB` and the path draws one nozzle behind a hub for a
four-toolhead machine. An `AFC_unit` object beside `filament_detect` is therefore declined and
the printer stays here. The discriminator is exact: real AFC's AFC_unit.py is a base class
with no `load_config_prefix`, so every real unit registers its own hardware type
(`AFC_BoxTurtle`, `AFC_OpenAMS`, `AFC_HTLF`, …) and a Box Turtle genuinely wired to a U1 keeps
its AFC backend.

### Status the Backend Reads

The backend reads the standing whole-frame `notify_status_update` hook every
`AmsSubscriptionBackend` gets (`src/printer/ams_subscription_backend.cpp#start`), and the
parse keys off whatever objects the frame carries. What the frames carry is what
`AmsBackendSnapmaker::required_status_objects` asks for
(`src/printer/ams_backend_snapmaker.cpp#required_status_objects`),
merged by discovery onto its own map. For each extruder that adds `state`, `park_pin`,
`active_pin` and `activating_move` to the heater and nozzle fields discovery already
subscribes, never the whole object, which would stream every internal field on each
temperature tick. `extruder_offset` comes from a one-shot `objects.query` in the nozzle
offset flow; `switch_count`, `retry_count` and `error_count` parse when a frame carries
them, but nothing reads them and they are not subscribed.

| Klipper object | Fields used | Meaning |
|----------------|-------------|---------|
| `extruder`, `extruder1`-`extruder3` | `state`, `park_pin`, `active_pin`, `activating_move`, `extruder_offset`, `switch_count`, `retry_count`, `error_count`, `nozzle_diameter`, `nozzle_volume_type` | Per-tool toolchanger state (`ExtruderToolState`); the last two are the head's fitted nozzle (see [Fitted Nozzles](#fitted-nozzles)) |
| `toolhead` | `extruder` | The last head used. It names the active tool unless that head reads `PARKED`, which means the carriage is empty |
| `filament_detect` | `info` (per-channel RFID array), `state` (`[int x4]`) | Spool metadata per channel; `state` is the entrance/tag reading, which reads 0 once filament is fed through to the toolhead — it is not a lane-presence signal |
| `filament_feed left` / `filament_feed right` | per-`extruder{N}`: `filament_detected`, `filament_at_extruder`, `channel_state`, `channel_action_state`, `channel_error`, `module_exist`, `disable_auto` | Port/buffer presence, the feed state machine and its last outcome, per-channel errors, whether the head has a feeder and its Auto loading |
| `print_task_config` | `filament_exist`, `filament_type`, `filament_vendor`, `filament_sub_type`, `filament_color_rgba`, `filament_color_multi`, `filament_official`, `filament_spool_id`, `extruder_map_table`, `extruders_used`, the print preferences | Firmware-authoritative filament metadata, the print's routing and preferences (see [Firmware API: `print_task_config`](#firmware-api-print_task_config)) |
| `machine_state_manager` | `main_state`, `action_code` | Offset calibration in progress; the firmware busy inside a pause |
| `filament_motion_sensor e{N}_filament` (and the `filament_switch_sensor` form) | `filament_detected`, `enabled` | Per-tool runout encoder, and whether it is switched on |

Slot status arbitration across those sources, in parse order: `park_pin` -> AVAILABLE,
then `filament_detect.state` only when status is still UNKNOWN, then the port sensor, then
`print_task_config.filament_exist`. Last, the head on the carriage reads LOADED when its
load latch is set and its toolhead sensor, once reported, sees filament
(`src/printer/ams_backend_snapmaker_status.cpp#derive_active_tool_loaded_locked`).
The active tool is detected from extruder pin state or `toolhead.extruder`, and
`current_slot`/`current_tool` track the picked-up tool 1:1
(`src/printer/ams_backend_snapmaker_status.cpp#apply_active_tool_locked`).

### RFID (filament_detect.info)

`parse_rfid_info()` reads per-channel tag fields
(`src/printer/snapmaker_status_parse.cpp#parse_rfid_info`):

| Tag field | Maps to | Notes |
|-----------|---------|-------|
| `MAIN_TYPE` | `material` | e.g. "PLA", "PETG"; `"NONE"` skips the whole slot's RFID apply, and with `SUB_TYPE` also absent or `NONE` drops the lane's vendor-cache record |
| `SUB_TYPE` | `spool_name` | Snapmaker product line, e.g. "SnapSpeed"; blank beside a brand other than Snapmaker or empty, where it is firmware's placeholder |
| `MANUFACTURER` (fallback `VENDOR`) | `brand` | |
| `ARGB_COLOR` | `color_rgb` | masked to the low 24 bits |
| `HOTEND_MIN_TEMP` / `HOTEND_MAX_TEMP` / `BED_TEMP` | `nozzle_temp_min` / `nozzle_temp_max` / `bed_temp` | |
| `WEIGHT` | `total_weight_g` | |
| `CARD_UID` | fingerprint string | 4-byte array canonicalized to `"144,32,196,2"`; drives the override-clear hardware event |

The RFID tag exposes no color *name* — `color_name` stays firmware-unset and is
user-editable only. `SUB_TYPE` is recognized as a product line only when it matches one
of eight known literals ("Basic", "Matte", "SnapSpeed", "Silk", "Support", "HF", "95A",
"95A HF"), and those lines name Snapmaker spools: a free-form user `spool_name` is never
round-tripped to firmware as a SUB_TYPE, and neither is a product line beside another
vendor's brand: `build_filament_config_gcode` writes `Basic` instead
(`src/printer/ams_backend_snapmaker_edits.cpp#build_filament_config_gcode`). Nothing this backend
sends reaches `filament_detect.info`, so whatever the reader reports there is the tag's
(`src/printer/ams_backend_snapmaker_status.cpp#apply_rfid_entry_locked`). Every path that names
the spool from the tag (the read itself, a user clear, a swap-detected clear) goes
through `tag_spool_name`, which blanks a known product line beside a non-Snapmaker brand:
`build_filament_config_gcode` writes `Basic` for any slot that names no product line, so
"Generic" + "Basic" names no line.
The vendor-cache record mirrors `filament_detect.info`, so an entry that names no tag
(`MAIN_TYPE` NONE, `SUB_TYPE` absent or NONE) drops it: a clear then cannot restate the
product line, material, brand or color of a tag the reader no longer reports. A slot
field still holding the dropped record's value falls back to what `print_task_config`
last said for that head, or blank/default where it never spoke; the tag's nozzle and
bed temperatures and spool weight go back to SlotInfo's defaults, unless the lane holds a
user's declaration or a bound Spoolman spool. A field something else has written since stays. A `print_task_config` `filament_type` of `NONE` or empty is no
material, never the literal. A repeat of the same silence finds nothing to drop and reports
no change (`src/printer/ams_backend_snapmaker_status.cpp#retract_tag_reading_locked`).

Every row above is code-verified against `parse_rfid_info()` and the apply loop
(`src/printer/snapmaker_status_parse.cpp#parse_rfid_info`, `src/printer/ams_backend_snapmaker_status.cpp#apply_rfid_entry_locked`): tag identity rides
`filament_detect.info[ch].CARD_UID`, and a `MAIN_TYPE == "NONE"` tag skips the field
apply (dropping the cached reading, above) while its UID is still captured for swap
detection (`src/printer/ams_backend_snapmaker_status.cpp#apply_rfid_entry_locked`). Physical
reads from real RFID spools remain rig-pending; code-verified is not field-verified. In
particular, a reader that is disabled, or a restart that does not re-read while a tagged
spool stays loaded, reports `NONE` for that spool: the lane then drops its spool name,
temperatures and weight, and material, brand and color fall back to
`print_task_config`.

**Tag reading.** `tag_reading()` answers the channel's last entry that a real card stands
behind (`has_card`, a nonzero `CARD_UID`): the vendor-cache fields, the temperatures and
weight the tag states (a `0` is one it left out), and the multi-color from `COLOR_NUMS`
and `RGB_1..RGB_5` as `#RRGGBB,#RRGGBB`. A filled entry with no card was written over the
API, not read off a spool, and is no reading. The multi-color is laid onto
`SlotInfo::multi_color_hexes` except while an edit's color is on its way to the head (`src/printer/ams_backend_snapmaker_status.cpp#record_tag_reading_locked`).

### Commands the Backend Emits

| Command / call | Used for |
|----------------|----------|
| `AUTO_FEEDING EXTRUDER=<n> LOAD=1` | Load (`src/printer/ams_backend_snapmaker_jobs.cpp#plan_job_locked`) |
| `AUTO_FEEDING EXTRUDER=<n> UNLOAD=1` | Unload |
| `INNER_FILAMENT_UNLOAD` | Bare unload fallback only when no slot/extruder can be resolved |
| `T<n>` | Tool change / slot select |
| `PARK_EXTRUDER` | Park the head on the carriage; refused as not loaded when no head is on it |
| `SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=<l> MAP_EXTRUDER=<p>` | Pre-print logical->physical map, one per tool the file uses (`src/printer/ams_backend_snapmaker.cpp#preprint_gcode`) |
| `SET_PRINT_USED_EXTRUDERS EXTRUDERS=<csv>` | Pre-print feed gating — always sent, remap or not (`src/printer/ams_backend_snapmaker.cpp#build_preprint_gcode`) |
| `SET_PRINT_PREFERENCES END_UNLOAD_FILAMENT=[...]` | The saved unload-at-end choice, ahead of every print start (`src/printer/ams_backend_snapmaker_device_actions.cpp#end_unload_gcode`; see [`SET_PRINT_PREFERENCES`](#set_print_preferences)) |
| `AUTO_FEEDING_BATCH ACTION=START / DOING EXTRUDER=<n> / END` | Batch load/unload when the firmware macro is present (see Batch Load/Unload) |
| `SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=<head> VENDOR=… FILAMENT_TYPE=… FILAMENT_SUBTYPE=…` + `FILAMENT_COLOR_RGBA=…` | The head's `print_task_config` record, which RESUME requires (below) |
| `FEED_AUTO MODULE=<left\|right> CHANNEL=<0\|1> AUTO=<0\|1>` | A head's Auto loading, from its row (`src/printer/ams_backend_snapmaker_device_actions.cpp#build_preference_gcode`; see [Auto Loading](#auto-loading)) |

The firmware refuses RESUME with `e<N> not edit filament` while a head the task uses has
no `print_task_config.filament_type`. An RFID spool or `SET_PRINT_FILAMENT_CONFIG` fills it.

A user edit writes the head's record with `SET_PRINT_FILAMENT_CONFIG`, the command the stock
screen sends, which leaves `filament_official` False. Only the lines that differ go out:
the identity line when the record names a different type, vendor or subtype, the color
line when it names a different color, both when the record has not been seen and the edit
declared a material, nothing when it already agrees, since every send runs `FLOW_RESET_K`
on the head. VENDOR is `Snapmaker` or `Generic`. FILAMENT_SUBTYPE is a known product line, else
the subtype the head already holds when its type and vendor stay the same, else `Basic`
(`src/printer/ams_backend_snapmaker_edits.cpp#plan_record_write_locked`).

The firmware forgets a head's record whenever filament leaves its toolhead. The
toolhead switch's remove event (an unload, unload-at-end, a runout), and a feeder port
that empties while the toolhead holds nothing, call `filament_detect`'s
`request_clear_filament_info`, which resets the head's `print_task_config` record to
`NONE` / `FFFFFFFF` without a log line. A
tagless spool resting in the feeder after an unload-at-end therefore reads `NONE` to
every other client while its lane record still names it. The backend writes the lane
record's type and color back when the firmware's record reads unset, the lane record holds a
type and names the spool (a link, brand or name, which only an edit or a Spoolman link puts
there; a record that only copied the firmware's type is not written back, since every write
resets the head's flow calibration) or an edit of this session is still waiting for its echo,
the port or the nozzle latch holds filament, no spool has gone into the port since the
declaration, no feed or batch is running, and the heads are free (a print state was read and is
neither `printing` nor `paused`, and no offset calibration runs). It sends
once per drop: the record naming a type re-arms it, and an edit's own write counts as the
restore until the firmware echoes it. A clear the firmware queued before the write
(the toolhead switches' remove events at a print's end) can land just after it, inside one
status tick, so the record never reads the write: one still unset 5 seconds after it went
out is written again, three writes per drop at most. A spool inserted after the declaration is one
nobody has named, so it waits for the next edit
(`src/printer/ams_backend_snapmaker_edits.cpp#record_restores_locked`).

The Extended Firmware's `POST /printer/filament_detect/set` is not used. It fills the same
record, but it also sets `filament_official` True for the head (measured on a rig: the flag
rises within a second of the HTTP 200, a plain `SET_PRINT_FILAMENT_CONFIG` is then refused
with `official filament, not configurable!`, and `FORCE=1` clears it), and nothing the
endpoint accepts clears the flag. The `filament_detect.info` entry it also writes is read by
nothing on the machine but the endpoint itself and spoollink (which looks only at
`CARD_UID` and `CARD_EVENT_TIME`); the stock screen and OrcaSlicer read identity from
`print_task_config`, and OrcaSlicer takes only `BED_TEMP` and `FIRST_LAYER_TEMP` from
`filament_detect`. Temperatures from an edit live in `lane_data`.

Every record write runs `FLOW_RESET_K` on its head, which resets its pressure advance,
and the firmware never refuses one mid-print (Snapmaker's print_task_config.py,
cmd_SET_PRINT_FILAMENT_CONFIG).
An edit that would rewrite the record is refused, and the editor says so ("Printer is busy
with a print"), while the print state (the backend's own `print_stats.state`, else the
app's print job state) reads `printing`; while it reads `paused` and the firmware still
holds a type for the head; while no print state has been read at all; and while the offset
calibration holds the heads. The one paused edit that goes out is the runout reload: the
firmware reset the head's record when the filament left, and the resume must write one
before `RESUME` runs, so naming the new spool costs no reset the resume would not make.
Nothing is held for later, so the lane never shows a type the firmware has not taken. An
edit that leaves the record alone (a spool link, weights, a name) still saves
(`src/printer/ams_backend_snapmaker_edits.cpp#record_writes_held_locked`). A save the record
already agrees with sends nothing, forced head or not. On an official head with no card
behind it the write goes with FORCE=1 (both lines); on a head whose official flag a real
tag backs, nothing is sent (`record_write_needs_force_locked`).

**Lane identity.** Type, vendor, subtype and color are the firmware's
(`print_task_config`), filed as the lane's Firmware reading over the tag's
(`src/printer/ams_backend_snapmaker_status.cpp#file_head_firmware_locked`): its type and color.
Its vendor (Snapmaker or the placeholder Generic) is a category, not the spool's brand, so
the brand stays the tag's or the record's. It outranks the record, so a change from the stock screen or a slicer shows at
once, and an edit stands as pending until it echoes. A record reset to `NONE` states
nothing, and the tag's reading or the record shows. The `lane_data` record (`T<n>`, writer `helixscreen`) holds the
spool id, name, brand, weights and temperatures from an edit, and copies type and color
from `print_task_config` (else the tag the reader names) on every frame for a head that
holds filament, never from the painted slot, so it never names an edit still on its way
(`src/printer/ams_backend_snapmaker_status.cpp#converge_lanes_locked`). Nothing is copied before
the first record read lands. A head whose record the firmware reset to `NONE` is not
copied: the record keeps the last type, which the write-back above restores (the
write-back sends the record's type and color).

An existing record's `loaded` follows whether the lane holds filament, and its identity stays
(`src/printer/ams_backend_snapmaker_status.cpp#follow_record_loaded_locked`). Nothing is written
during a batch or a feed, before the records are read, while a swap clear waits for its re-read,
or into another writer's record. Each change gets one save attempt.

A head an earlier endpoint write left official is repaired once per session: official,
its `filament_detect` entry filled with `CARD_UID` known to be no card, no card seen on
the channel this session, and a record whose type (and color, when both are known)
matches the edit this session last wrote gets a `FORCE=1` rewrite of that edit. It waits for a
`print_stats.state` the backend has read itself that is neither `printing` nor `paused`.
An empty entry (what a reader that is off reports for a real spool), a real card, a
record naming anything else, or a head this session wrote no edit to is never touched
(`src/printer/ams_backend_snapmaker_edits.cpp#official_flag_repairs_locked`).

A filled entry with no card behind it was written over the API, not read off a spool, so
it files no vendor-cache reading and retracts one an earlier tag left
(`src/printer/ams_backend_snapmaker_status.cpp#apply_rfid_entry_locked`).

**hw-verify:** what a `filament_detect/set` written by a 1.0.x build leaves on a head
holding a real Snapmaker RFID spool is unmeasured. The endpoint builds the entry fresh
from the POST body, which carried no `CARD_UID`, so the entry may read as filled with no
card until the reader next reads the spool: a vendor-cache retraction, and an
official-flag repair if the record matches the edit this session wrote and no card was seen this
session. Needs a real RFID spool to check. A `SET_PRINT_FILAMENT_CONFIG` was measured on
the rig to change `print_task_config` only, leaving `filament_detect.info` and
`filament_official` untouched.

`filament_official` therefore does not mean an RFID tag. The backend decides that from
`filament_detect.info[ch].CARD_UID`: the firmware reports it either as a plain integer
(`0` for no card, on every head of a rig with its reader off) or as a byte array. A nonzero
integer or a nonzero byte is a real card; `0` or an all-zero array is known to be none (an
untagged channel, an endpoint write, a reader that is off); an entry with no `CARD_UID` is
unknown (`include/snapmaker_status_parse.h#SnapmakerRfidInfo`). A head with a real card is
never written, apart from a SpoolLink link or unlink (below). A head that is official with no card is written with `FORCE=1`, which the
firmware requires there; with the reader off a real Snapmaker spool also reads `0`, so its
record is overwritten too. A head that is official with no card reading is left alone (`src/printer/ams_backend_snapmaker_edits.cpp#record_write_needs_force_locked`).

A record filled once can still be blank by the time a print pauses (a later firmware
filament operation can clear it). `prepare_for_resume` classifies the pause first on every
path, so a Terminal pause writes nothing. A pause that is not a runout then writes the same
record, under the same card rule, for every used head whose record is blank while the slot
knows its material and the record has been seen; each head goes out as its own request, in
order, and a refused one does not stop the rest. The used heads are the union of
`extruders_used` (which can read all false mid-print), the heads the task's snapshotted
extruder map routes to, and the head paused on. A runout pause writes nothing: the user may
have loaded a different spool, so the material remembered for the old one would be recorded
against it, and the refeed runs alone. A head left blank gets RESUME's refusal, which
`classify_error` explains by naming the head and saying it needs a material
(`src/printer/ams_backend_snapmaker_edits.cpp#resume_record_repairs_locked`).

Why `AUTO_FEEDING ... LOAD=1` and not the obvious alternatives
(`src/printer/ams_backend_snapmaker_jobs.cpp#load_head_gcode`): bare `T{n}` is a no-op when the target tool
is already active; `AUTO_FEEDING EXTRUDER={n}` alone is a silent no-op because
`FEED_AUTO` falls through without a LOAD/UNLOAD parameter; `SM_PRINT_AUTO_FEED` is gated
on `print_task_config.extruders_used`, which sits all-false during a paused print. The
handler is cmd_FEED_AUTO in Snapmaker's filament_feed extension. Unload
must use the same envelope: the bare `INNER_FILAMENT_UNLOAD` leaf skips the feed state
machine and breaks aftermarket feeders that hook `unload_finish` (the DnG-Crafts U1-Ace
ACE-Pro adapter, #974).

### Operations

`AmsBackendSnapmaker` plans each operation and `AmsEngineBackend` sends it, shows it and
decides when it is over (`src/printer/ams_backend_snapmaker_jobs.cpp#plan_job_locked`). What is this firmware's own:

- **What is refused before sending.** A load on a head that is already loaded, whose feeder is
  missing or out of automatic mode, or whose motion sensor is off, each with its reason; a second
  batch while one runs; Park with no head on the carriage. Cancel, Recover and Reset are not
  offered.
- **Tool change and park.** `T<n>` and `PARK_EXTRUDER` do not show as a running operation. The
  requested head counts as on its way for 20 seconds, so the frame with every head parked
  mid-change does not read as an empty carriage. A refusal is Klipper's own `!!` line.
- **The end of a feed.** A feed shows as busy from the moment it is sent until both its answer
  and the channel's terminal state are in, whichever comes last. One action reported for 15
  minutes with no command of ours running shows a timeout error, except a hand feed
  (`manual_sta_*`), which waits on the user.
- **A lost answer.** A timeout ends nothing. The backend waits behind the script with `M400`, so
  a batch's interlock is never ended under a batch that still runs.
- **A failure.** Klipper's own `!!` line explains a refused feed. A `*_fail` channel state shows
  the feeder's reason and stands until the next feed.
- **The nozzle.** `FEED_AUTO` heats the head it feeds, and that head need not be on the carriage
  when it ends. So a finished feed's nozzle is turned off by name after the post-operation delay
  (`PostOpCooldownManager`), never with a bare `M104 S0`. A print that holds the printer keeps it
  hot, and a failed feed leaves it hot for the retry. The bare `INNER_FILAMENT_UNLOAD` fallback names no
  head and does not heat.

### Batch Load/Unload

The U1 answers `max_heads_per_filament_op()` 4 (`include/ams_backend_snapmaker.h#AmsBackendSnapmaker`;
the default is 1, and the mock's Snapmaker persona answers the same). The sidebar's Load and
Unload open the head picker (`HeadPickerOverlay`, `include/ui_head_picker_overlay.h`) with
up to four heads tickable; several ticked run as one call, where `load_filament_batch()` /
`unload_filament_batch()` route through the shared `run_filament_op()` executor, so the
operation bar, error surfacing and skip handling are the same as a single-slot op. One
ticked head takes the per-slot path.

`batch_feed_gcode()` (`src/printer/ams_backend_snapmaker_jobs.cpp#batch_feed_gcode`) builds one gcode
script per batch in two shapes:

- **Legacy firmware:** a chain of per-head `AUTO_FEEDING EXTRUDER=<n> LOAD=1` (or `UNLOAD=1`)
  lines, one per selected head.
- **Firmware with the batch macro**, detected at connect via
  `discovery.macro_config_name(helix::macro_patterns::AUTO_FEEDING_BATCH)`: a single
  `AUTO_FEEDING_BATCH ACTION=START` / `ACTION=DOING EXTRUDER=<n> <LOAD|UNLOAD>=1
  [NEXT_EXTRUDER=<next>]` / `ACTION=END` script. START snapshots the current hotend targets and
  raises the firmware-side `doing` interlock; `PRINT_PRESTART_CHECK` refuses to start a print
  while it is set; END restores the snapshot.

Two recovery paths keep a firmware batch from being stranded half-done:

- **A script that fails mid-batch:** `end_firmware_batch()` sends `ACTION=END` only while heads of
  the batch are still unverified. No second batch starts until the first is over. A Klipper
  restart clears the plan with the interlock.
- **Reconnect:** `batch_feeding::reconcile_on_connect()` (`include/batch_feed_reconcile.h`) sends
  `ACTION=END` at connect when the `doing` interlock is set, no print is in flight, and no local
  batch is active (`filament_batch_in_flight() == false`).

The batch's single RPC gets the time of one operation for each head: a four-head cold batch heats
every nozzle from ambient. The backend
tracks the dispatched heads in its `BatchPlan`, whose cursor advances only as a head reaches the
direction's terminal channel state; a head that hits a `*_fail` state clears the firmware batch
interlock and is reported, not retried silently.

Not yet verified on hardware; both script shapes and both recovery paths are source-derived.

### Per-Filament Load/Unload Temperatures

The firmware keeps load and unload temperatures per spool identity. The provider table has
one row for the U1: detect object `filament_parameters`, files under the `config` root
(`include/filament_temperature_source.h`). The firmware's `filament_parameters` module writes
one JSON file per nozzle config into its snapmaker config dir, `snapmaker/filament_para_<nozzle>.json`
for `standard_02`, `standard_04`, `standard_06`, `standard_08` and `high_flow_04`, once Klipper
is ready, each a flat object keyed
`{vendor}_{main_type}_{sub_type}_{field}`. `capture_on_connect()` runs as the
`filament_temperatures` discovery step, downloads every file through `ITransfersAPI::download_file`,
and publishes the merge of the files that parse as `FilamentTemperatures{load_c, unload_c}`;
the 0.4 standard file leads, so its values win a leaf several files list. A missing or
unparseable file is skipped, and with none readable nothing is published. It never sends
`FILAMENT_PARA_GET_ALL_INFO`: that prints the same tables, about 43 KB, into every client's
console. `lookup_filament_temperatures()` feeds the result into
`ActiveMaterialProvider` as `result.firmware_temps`
(`src/printer/active_material_provider.cpp`). The load temperature wins over the
database-derived preheat when the firmware publishes one
(`include/filament_op_slot_resolver.h`): a firmware that measured a load temperature measured
it for the load, so it outranks a print-range midpoint standing in for one. The unload
temperature is captured and parsed but has no consumer yet. These are load/unload
temperatures only; they are never folded into `nozzle_temp_min`/`max`, which keep describing
the printing range.

### The channel_state Feed Machine

The firmware exposes 39 distinct `filament_feed` channel states (captured live from
firmware 20260608); `classify_channel_state()` maps each to
`{action, phase, terminal, fail, sets_loaded, clears_loaded}` off one table, with a
conservative prefix/suffix fallback for unknown future states
(`src/printer/snapmaker_channel_state.cpp#classify_channel_state`). That single classification drives:

- **The operation step bar.** LOAD/manual/preload share a 6-step model in
  the firmware filament_feed.py's own order (Home -> Select -> Feed -> Heat -> Extrude -> Purge:
  the module pushes filament to the cold toolhead, then the nozzle heats and the extruder
  pulls it in). A load whose head is already picked skips Select; manual feed has no
  Feed and preload stops at Feed. UNLOAD uses 4 steps (Home -> Select -> Heat ->
  Retract). By state, for a load: `load_prepare`/`load_homing` Home, `load_picking` Select,
  `load_feeding` Feed, `load_heating` Heat, `load_extruding` Extrude, `load_flushing` Purge; for an
  unload: `unload_prepare`/`unload_homing` Home, `unload_picking` Select,
  `unload_heating`/`unload_heat_finish` Heat, `unload_doing` Retract. The Heat step shows a live
  nozzle temperature. The current index is published through the
  shared `ams_operation_phase` subject, which the sidebar consumes generically
  (`src/printer/ams_backend_snapmaker_jobs.cpp#get_operation_step_model`). Two traits keep the bar on the right list:
  `holds_optimistic_action`, because `channel_state` stays idle between the firmware
  accepting `AUTO_FEEDING` and its first homing step, and `unloads_stand_alone`, because
  an unload started anywhere else (Filament panel, batch picker, a macro) would otherwise
  read as the first half of a swap and draw the 6-step load list. A single-head
  `AUTO_FEEDING` blocks until the feed is over, so its answer ends the operation, and OK
  raises `kEventLoadComplete` / `kEventUnloadComplete`.
  That covers the loads `FEED_AUTO` declines with an OK and no frame; the ones visible in
  the channel snapshot (already loaded, feeder not in automatic mode, motion sensor
  disabled) are refused before sending
  (`src/printer/ams_backend_snapmaker.cpp#slot_op_eligibility_locked`).
- **The per-tool "loaded at toolhead" latch.** Set on `load_finish`; cleared on
  `unload_finish` / `wait_insert` / `preload_finish`; left unchanged on transient and
  fail states. This latch — not the motion sensor — is the authority for
  `slot_has_filament_at_toolhead()`, `can_unload_from_toolhead()`, and the NOZZLE path
  segment, because the per-tool encoder fails to drop to false after an unload on
  current firmware. That switch is still true after an unload because the firmware retracts the
  tip only about 70 mm, so every Unload gate also ORs `slot_filament_parked_in_toolhead()`:
  Unload stays offered on a just-unloaded head, since a heated unload still has filament
  to act on (`include/ams_backend_snapmaker.h#AmsBackendSnapmaker`,
  `src/printer/ams_backend_snapmaker.cpp#can_unload_from_toolhead`).
- **Action lifecycle and errors.** `*_fail` states and `channel_error` tokens surface as
  `AmsAction::ERROR` with a direction-aware message ("Feeder N: No filament. Load
  filament and retry." for the `no_filament` token), except when the feeder is empty,
  idle, and not the active feeder — the firmware reports `no_filament` for any empty
  feeder, which must not latch a spurious error modal on a deliberately unloaded head in a
  multi-color print (`src/printer/ams_backend_snapmaker_faults.cpp#friendly_channel_error`).
- **Resume refusal.** RESUME is refused while a used extruder's `filament_type` in
  `print_task_config` is empty or `NONE` (a tagless third-party spool), with
  `!! e<N> not edit filament`. `classify_error()` turns it, while paused or printing, into a
  "Filament not set" modal naming the 1-based slot, with a lone OK: no single gcode fixes it,
  and offering Resume would loop. It reaches the user only for a head whose material
  HelixScreen does not know either, or after a runout: on any other pause
  `prepare_for_resume` first writes the record of every used head the slot can answer for
  (see "Commands the Backend Emits"). The event sets
  `command_refusal`, so the resume caller's raw
  "Failed to resume:" toast stands down for it and runs only if the explanation never
  arrives (`RPC_ERROR_OWNERSHIP.md` § "A refusal the classifier explains";
  `src/printer/ams_backend_snapmaker_faults.cpp#classify_error`).
- **`preload_finish` clears the latch and ends only a preload.** A re-unload of a staged
  feeder keeps that state while the nozzle heats, so it leaves an unload running
  (`src/printer/ams_backend_snapmaker_status.cpp#apply_feed_channel_locked`).

A `*_finish` that clears the latch also demotes the slot LOADED -> AVAILABLE, but never resets
`current_slot`/`current_tool`: those track the picked-up tool, and resetting them would route a
bare unload to T0. `filament_loaded` follows the active head's toolhead sensor once it has
reported, else the latch
(`src/printer/ams_backend_snapmaker_status.cpp#apply_channel_outcome_locked`). Feeders reaching `unload_finish` are reported to
`AmsState::mark_slot_unloaded()` after the mutex is released so `FilamentSensorManager`
suppresses the runout modal during the expected pull-out grace window
(`src/printer/ams_backend_snapmaker_status.cpp#dispatch_effects`) — calls into
`AmsState` stay outside the backend mutex because the backend registry takes its own lock
before a backend's (`include/ams_backend_registry.h#AmsBackendRegistry`).

### Runout and Resume

`prepare_for_resume()` (`src/printer/ams_backend_snapmaker_resume.cpp#prepare_for_resume`) classifies the pause first:
dirty-bed exceptions (`{id:532, code:1}`, or the message text) are Terminal and surface
the restart UX; runout (`{id:523, code:0}`, "e{N}_filament runout") is Recoverable
(`include/snapmaker_resume.h#helix` — `sdcard` state deliberately not consulted because
runout also clears it). With the motion sensor reading filament and no failed load on the head,
RESUME needs only the blank-record repair above. With runout latched and the feeder's port
empty, Resume is refused ("Push new filament into Feeder N, then tap Resume."), since
`FEED_AUTO` answers OK there without feeding; a head loaded by hand is refused with "Push
filament into the toolhead by hand". Otherwise the backend drives
`AUTO_FEEDING EXTRUDER=<n> LOAD=1 PRINTING=1` itself — the firmware's own
`INNER_RESUME` auto-feed is gated on `extruders_used`, which stays false mid-print, so a
plain RESUME re-pauses immediately. The chain heats, feeds, and flushes (~86 s measured;
150 s timeout, silent send), raises an info toast for the wait, and hands control back so
the caller dispatches RESUME; `on_ready` always fires on the main thread. What is
recorded as live-verified (#991) is the `AUTO_FEEDING` command itself - it blocks until
`load_finish`, is idempotent, and the ~86 s figure was measured live
(`src/printer/ams_backend_snapmaker_resume.cpp#run_runout_refeed`). The full chain - runout pause ->
runout dialog -> refeed -> RESUME -> print continues - is **not field-tested**.

**A failed load explains itself.** The feeder raises every load, unload and hand-feed failure
as module 525 with the head as index and the failure point as code (`<klipper>/klippy/extras/filament_feed.py`
sets `exception_code[ch]`: 10-15 preload, 30-35 reaching the head, 50-51 at the nozzle, 70
unload, 90 hand feed). `include/snapmaker_exceptions.h#word_fault` gives the cause and fix
for each code (the full map is in `docs/devel/printers/SNAPMAKER_U1_SUPPORT.md`), with a generic load failure for a code it does not know, and the backend
(`src/printer/ams_backend_snapmaker_faults.cpp#classify_coded_fault`) titles it with the head
("Toolhead 1 didn't load"). During a print it is a dialog with the way on, Cancel Print
and Close; idle, a toast with the same words. The feeder's status line meanwhile reads "Feeder N: Load failed"
rather than the firmware's `channel_error` token.

AFC's spool-scan notice (`0001-0529-<channel>-0099`, "Spool Scanned: <name>") is not a fault:
AFC raises it for the stock screen beside the action prompt, which this screen shows.
`snapmaker::is_afc_spool_notice` (`src/printer/snapmaker_exceptions.cpp#is_afc_spool_notice`)
drops it, matched on both code and text.

The way on is the failed operation again, on the fault's head, chosen by
`snapmaker::feed_retry()` (`src/printer/snapmaker_exceptions.cpp#feed_retry`): **Load** for a
preload, load or purge failure and for an unknown 525 code; **Unload** for a failed unload (70)
and for filament already in the feed path (15), which has to come out first; **Open Filament**
for the auto-feed setting (0), a hand feed (90) and a fault naming no head. Load and Unload are
guided flows, not gcode: the action carries `guided_flow = kLoadLaneFlowId` / `kUnloadLaneFlowId`
and `lane = <head>`, and `RecoveryModalPresenter` starts the flow's `start_on_lane(lane)`
(`src/ui/filament/ui_guided_device_flow.cpp#register_recovery_flows`), which runs
`execute_filament_load()` / `execute_filament_unload()`, the same executors as the Filament
panel's buttons. The backend's own refusals (an already loaded head, a feeder out of automatic
mode, Auto loading off, a disabled sensor) and its feed tracking therefore apply, and a load that runs for minutes reports
through the feed's completion instead of timing out a raw gcode send. Cancel Print runs the
`cancel_print` flow (the Stop button's confirmation).

**A head whose load failed holds something.** A channel in `load_fail` whose lane still detects
filament (`load_failed_into_head_locked()`) may have filament the feed pushed into the head,
sometimes a broken stub the toolhead switch cannot see. `slot_filament_parked_in_toolhead()`
(`src/printer/ams_backend_snapmaker.cpp#slot_filament_parked_in_toolhead`) answers true for it,
so the Filament panel, the head picker and the unload executor offer Unload and Purge for that
head. Load is unchanged.

**The fault's text during a pause.** A load the user runs in a runout pause fails on its own head,
which the runout's stop reason does not name. `AmsState` notes the stop reason standing when a
filament operation starts during a pause (`track_pause_operation()`,
`src/printer/ams_state.cpp#track_pause_operation`); a fault after that operation is the
operation's, so `standing_fault_cause()` (`include/ams_standing_fault.h#standing_fault_cause`)
gives no cause and the backend's own text shows ("Toolhead 4: Load failed"), or the recent `!!`
line when the backend has none. The fault that caused the pause, and a new stop reason in the
same pause, still take the stop reason. Operations already running when the pause began do not
count as started in it.

**A runout left over from an ended print.** The U1 keeps a head runout standing in
`exception_manager` after the print it paused is canceled, and replays it on every reconnect.
`classify_coded_fault()` marks a runout with no job waiting as `ErrorEvent::leftover`, and
`GcodeErrorRouter::process_line()` logs and drops it, so no later classifier shows it in the
firmware's raw words. A job waits while `print_stats` reads printing or paused, or
`pause_resume.is_paused` is set: `ClassifyContext::is_job_paused` carries `print_stats` paused,
which Klipper reports before `pause_resume` while a PAUSE is still running, so a runout raised in
that gap is not a leftover. A live idle runout is the filament sensor's own "Filament removed"
notice.

**Resume waits for a confirmed load.** `FEED_AUTO` answers OK without feeding when the
port reads empty under `PRINTING=1`, and raises 525 (`extruder[N]: state: ..., error: ...!`)
when its own test, `channel_state == load_finish` with `channel_error == ok`, fails at the
end. The head presence switch reads present for filament that reached the toolhead and
stopped short of the nozzle, so it vouches for nothing. A load that errors, times out, or
answers OK with the feeder short of that test (the refeed, a Load from the filament panel),
and a feeder frame naming a `*_fail` state or a channel_error fault from any source, mark
the head's load unconfirmed for the current print. The refeed's OK can arrive before the
frame naming `load_finish`, so it is judged on the head's next decisive frame (loaded with
no error, or a failure; `load_finish` can land a frame before its error reads `ok`), or
after 3 s without one. One refeed runs at a time: another Resume meanwhile is answered busy.
A feeder still mid-load or mid-hand-feed on the head (a `load_*` or `manual_sta_*` state in
progress, e.g. started from the printer's own screen) refuses Resume outright. While a head is marked, `prepare_for_resume` never reaches RESUME: on the head
it resumes on it retries the refeed, and on another head the print uses (`extruders_used`)
it refuses, since loading that head would leave it picked up when RESUME runs; a head the
print does not use holds nothing. A Resume after a failed load is the
dangerous action: `INNER_RESUME` extrudes 20 mm (`_CLIENT_EXTRUDE LENGTH=20`) into
whatever jammed. The refusal names the head and points at the hardware ("Toolhead 2 (T1)
didn't load. Check that its hotend is seated and do a test extrude before resuming."),
with tapping Resume to retry the load as the way forward. Even with nothing marked, a head
an automatic feeder serves whose feeder reports a failure runs the refeed first, the motion
sensor's present reading notwithstanding. Settled states that are no failure resume as they
are: `load_finish`, `unload_finish` (filament back at the feeder), `manual_sta_finish` (a hand
load), `preload_finish`. The mark clears when that feeder reaches `load_finish`, or finishes a
hand feed (`manual_sta_finish`), with no error, and when the print leaves printing/paused.
A bare sensor reading clears it only on a head loaded by hand: `FEED_AUTO` returns OK without feeding on an empty
port, and filament stopped at the head switch reads present. For a head already loaded,
`<klipper>/klippy/extras/filament_feed.py`'s `cmd_FEED_AUTO` returns OK at once when
`channel_state` is `load_finish` and `channel_error` is `ok`, changing nothing and sending
no frame, so the refeed judges it on the snapshot it already holds; a hand-loaded head
(`manual_sta_finish`) is not that early return, and its own frame clears the mark before
Resume refeeds anything. The marks live in the app: after the app restarts (not a websocket
drop), a mark from an `AUTO_FEEDING` error or an OK with no `load_finish` is gone, and only
a feeder still reporting a `*_fail` state or an error fault marks the head again. A restart
from the beginning reads the file's tools from Moonraker's metadata, the tools cache and at
most the footer's one range read (`FileRead::Footer`), never downloading the file: Orca's U1
profile leaves `filament_weights` out of the metadata but writes `; filament used [g] = ...`
per filament in the footer. A printer switch during that read drops the restart. The mark survives a reconnect to a print still
running, since the first print state a connection reads is no change of print, and the
subscription's first frame marks any head whose feeder still reports a failure
(`src/printer/ams_backend_snapmaker_resume.cpp#mark_load_unconfirmed_locked`).

**A print started without the task setup.** Orca's upload-and-print (Moonraker's
`/server/files/upload` with `print=true`) and a Fluidd start reach the firmware as a plain
`SDCARD_PRINT_FILE` with no parameters, so `extruders_used` stays all false: the firmware's
prestart feed (`sm_print_auto_feed`), pre-extrude (`SM_PRINT_PREEXTRUDE_FILAMENT`), switch
check and end-of-print unload (`SM_PRINT_END_AUTO_UNLOAD_FILAMENT`) all skip every head.
`SET_PRINT_USED_EXTRUDERS` is refused while printing or paused (`id=531, code=16`), so it
cannot be repaired mid-print. The stock screen says nothing about it, and with its heads
loaded such a print runs fine. What fails is a head the print uses that is not loaded: the
print pauses when it first needs it. So on a print's first printing frame the backend reads
the file's tools (`FileStartFactsLoader`, footer at most) and, for each head they route to
whose feeder reports it not loaded (`feeder_reports_loaded()` false, no load under way) and
that the task does not name in `extruders_used` (the firmware loads those itself), raises
one warning naming the head ("Toolhead 3 (T2) isn't loaded. The print will pause when it
needs it."). Once per print per connection, on the
first frame naming the print's state or file; after a restart that never left the print it
waits for the frame naming the new file, so it reads the file that starts (a restart of the
same file is not checked again); silent when every used head is loaded or the tools cannot be read (`src/printer/ams_backend_snapmaker_resume.cpp#warn_unloaded_used_heads`).

Related capability flags: `recovers_filament_on_resume() = true` (Resume re-feeds, so
the runout dialog presents Resume as primary) and
`should_suppress_idle_runout_modal() = true` (the U1 drives load/unload itself, so an
idle feeder going empty needs no operator action) (`include/ams_backend_snapmaker.h#AmsBackendSnapmaker`).

A motion sensor that reads empty beside a port that reads present is not proof of a stale
encoder: filament preloaded 4 inches short of the gear reads the same, so nothing recovers on
that pair alone. The active tool's port flag goes to
`AmsState::set_active_tool_port_present()` on change (#991), which is what gates Resume in the
runout dialog (`src/printer/ams_backend_snapmaker_status.cpp#handle_status`).

### Pre-Print Remap (RemapStrategy::PrePrintSend)

`SET_PRINT_EXTRUDER_MAP` / `SET_PRINT_USED_EXTRUDERS` error mid-print (firmware id 531),
so the config must land before `PRINT_START`. `requires_preprint_send() = true` is
**always-on, even with no remap**: `SET_PRINT_USED_EXTRUDERS` suppresses the spurious
auto-feed of unused heads baked into every Orca-sliced file, which otherwise feeds an
empty head and cancels the print on runout (`include/ams_backend_snapmaker.h#AmsBackendSnapmaker`,
`src/ui/print/ui_print_start_controller.cpp#execute_print_start`).

Send ordering is guaranteed on our side of the wire. Both start paths gate on
`requires_preprint_send()` and hand the real start step to
`send_backend_preprint_then()` as its completion continuation, then `return` - the
start cannot fire first (`src/ui/print/ui_print_start_controller.cpp#execute_print_start`, reprint
`src/ui/print/ui_print_start_controller.cpp#reprint_impl`). The built gcode goes out as a single
`printer.gcode.script` JSON-RPC with a 15 s timeout
(`src/ui/print/ui_print_start_controller.cpp#send_backend_preprint_then`, dispatched at
`src/api/moonraker_api_controls.cpp#execute_gcode`); the
print-start request is issued only from that request's success callback, and an error or
timeout aborts with a modal so the print never starts half-configured. On the
firmware's side the values are in `extruders_used` before the baked `PRINT_START` block runs
([Confirmed on hardware](#confirmed-on-hardware)).

The routing half is the static `preprint_gcode(tools_used, remap)`, which is pure (no API
access; unit-tested directly): one `SET_PRINT_EXTRUDER_MAP` per tool the file uses, remapped or not, then one
`SET_PRINT_USED_EXTRUDERS` with the deduplicated, ascending physical-head CSV resolved
through the remap. Logical tools 4-31 without an explicit remap fall to head 0, matching
the firmware's default map (`src/printer/ams_backend_snapmaker.cpp#preprint_gcode`).
`build_preprint_gcode(tools_used, remap)` appends the per-print preferences to it, today
the unload-at-end list (`end_unload_gcode()`), which needs no routing. The two callers that have
no routing, a reprint with no recorded task map
(`src/ui/print/ui_print_start_controller.cpp#reprint_impl`) and a restart from the beginning,
send `build_unrouted_preprint_gcode()` (below); the restart appends it after its
`CANCEL_PRINT_BASE` (`src/ui/print/ui_resume_dispatch.cpp#restart_print_from_beginning`). Full command
semantics — logical (0-31) vs physical (0-3) index rules, persistence behavior, the
`filament_official` FORCE gate — live in
[Firmware API: `print_task_config`](#firmware-api-print_task_config) below.

`set_tool_mapping()` itself returns `not_supported`, and the backend declares
`owns_tool_mapping_table() == false`: the physical head-to-spool attachment is fixed 1:1
and cannot be edited, and
remaps happen per-print through the pre-print path above. Routing is not fixed — the
firmware's `extruder_map_table` holds the live logical-to-physical answer for the current
print, and `get_tool_mapping()` publishes it (read-only; the write side is the pre-print
gcode).

**A reprint with no known routing.** A reprint replays the routing the backend saw the
last print configured with (`last_print_tool_mapping()`). When it saw none (a slicer or
Fluidd start, or the app restarted since), no map is written: an identity map is a wrong
answer for a crossover print. The used heads still go out. `<klipper>/klippy/extras/print_task_config.py`'s
`reset_print_info()` sets `extruder_map_table` back to its default at every print end
(complete, cancel, error), so a print whose start writes no map runs tool n on head n, and
`build_unrouted_preprint_gcode()` sends `SET_PRINT_USED_EXTRUDERS` for the file's tools at
those heads, plus the unload choice (`print_routing_resets_to_identity()`). The file's tools
come from `file_tools_used()` (scanned tools, else per-tool weights). Nothing goes when the
tools cannot be read, or when the firmware's live map reads other than its default for a
used tool (a map a start that never printed left behind). A file cannot set its own
routing: `SET_PRINT_EXTRUDER_MAP`, `SET_PRINT_USED_EXTRUDERS` and
`SET_PRINT_TASK_PARAMETERS` all refuse while `print_stats.state` is printing or paused
(`id=531`), which is when a file's lines run
(`src/ui/print/ui_print_start_controller.cpp#reprint_impl`).

### Slot Overrides and lane_data

Per-slot user overrides persist through `FilamentSlotOverrideStore` under the
`"snapmaker"` key style, read in `on_started()`; a frame that arrives before the records are
read is not mirrored (`src/printer/ams_backend_snapmaker.cpp#on_started`). Every parse tail runs the shared convergence:
`check_hardware_event_clear()` first, then `mirror_firmware_to_lane_data()` under
`OverwriteAlways` so OrcaSlicer's MoonrakerPrinterAgent sees the spool, then
`apply_resolved_lane()` laying the lane's resolved identity back over firmware truth
(`src/printer/ams_backend_snapmaker_status.cpp#handle_status`, `include/ams_backend.h#AmsBackend/apply_resolved_lane`).

The swap check judges the tag's `CARD_UID`, else the tag's material and color. The first
reading only sets the baseline. A change that reads as another spool clears the override: at
once when the new reading has a UID, and after a second read of the record 3 s later when it
has none, since another HelixScreen may have written it. A record that client has restated is
kept (`src/printer/ams_backend_snapmaker_status.cpp#check_hardware_event_clear`).

Because the UID is a hardware identifier the UI cannot write, this backend registers no
expected-echo value with the fingerprint tracker — user edits can never masquerade as a
hardware swap (`include/ams_backend_snapmaker.h#AmsBackendSnapmaker`). Clears preserve
firmware-populated fields (`brand`, `total_weight_g`) and reset override-exclusive ones
(`spoolman_*`, `remaining_weight_g`, `color_name`, pressure advance, catalog identity)
(`include/ams_backend_snapmaker.h#kept_on_clear`); `spool_name` and the color
list are reset to what the tag itself states, or blank.

User edits round-trip to firmware through `SET_PRINT_FILAMENT_CONFIG` (see "Commands the
Backend Emits"). The slot shows the edit at once. An edit that sends a command is saved to
`lane_data` once the firmware has answered: a refusal puts the slot, the record and the spool
link back, and a lost answer keeps the edit. An edit that sends nothing is saved at once
(`src/printer/ams_engine_backend.cpp#apply_user_edit`). A record the firmware
later drops to `NONE` is written back from it while the spool stays in the lane.

### Capabilities

| Feature | Supported | Notes |
|---------|-----------|-------|
| Endless Spool | Once `print_task_config.auto_replenish_filament` is reported | The firmware's auto-replenish picks the backup head itself: `FirmwareManaged`, no per-slot backup, but switchable on/off (written with the print preferences' `AUTO_REPLENISH_FILAMENT=<0/1>`, `src/printer/ams_backend_snapmaker_device_actions.cpp#get_endless_spool_capabilities`) |
| Tool Mapping | Per-print only | Physical attachment fixed 1:1 and non-editable (`set_tool_mapping()` = `not_supported`); per-print ROUTING is set via `PrePrintSend` pre-print gcode and read back from `extruder_map_table` by `get_tool_mapping()` |
| Bypass | No | `supports_bypass = false`; both entry points `not_supported` — no external spool on a toolchanger (`src/printer/ams_backend_snapmaker.cpp#AmsEngineBackend`, `include/ams_backend.h#enable_bypass`) |
| Dryer | No | Not supported |
| Recover / Reset / Cancel | No | The plan offers none of them (`src/printer/ams_backend_snapmaker_jobs.cpp#plan_job_locked`) |
| Operation step bar | Yes | Firmware-driven per-direction steps via `ams_operation_phase`; Heat step live |
| Homing and heating | Firmware | `FEED_AUTO` homes and sets its own nozzle target (`load_homing` / `load_heating`, `unload_homing` / `unload_heating`), so `delegates_homing_to_printer()` and `supports_auto_heat_on_load()` are true: no G28 and no UI preheat from us |
| Batch load/unload | Yes | `max_heads_per_filament_op()` = 4; see Batch Load/Unload above |
| Per-slot loaded authority | Override | `slot_is_actively_loaded()` returns `status == LOADED` verbatim (hub table, `src/printer/ams_backend_snapmaker.cpp#slot_is_actively_loaded`) |
| Path visualization | Yes | NOZZLE when the latch is set or the toolhead switch reads filament, PREP when only the feeder's port sensor does (it is each lane's entry sensor, `slot_has_prep_sensor()`), OUTPUT when only an unreported toolhead switch's default says so, NONE otherwise (`src/printer/ams_backend_snapmaker.cpp#slot_segment_locked`). The system segment is the mounted tool's own lane, NONE with no tool on the carriage |
| RFID | Yes | Per-channel tag read; UID change clears the slot override |
| Spoolman | With SpoolLink, both ways | Links live in the lane record. With SpoolLink installed they also go to it and follow what it names (below) |
| Active spool switching | Firmware with SpoolLink, else HelixPrint | See below |
| Mock mode | Yes | `HELIX_MOCK_AMS=snapmaker` (aliases `snapswap`, `u1`): 4 slots, PARALLEL, non-editable mapping ([MOCK_ENVIRONMENT_VARIABLES.md](MOCK_ENVIRONMENT_VARIABLES.md)) |

### Active Spool and SpoolLink

Moonraker charges filament to one active spool, so a four-head print is right only when the
active spool follows the extruder. The paxx extended firmware's SpoolLink feature
(`overlays/firmware-extended/38-feature-spoollink` in paxx12/SnapmakerU1-Extended-Firmware)
does that itself: a Moonraker component `[spoollink]` plus a Klipper extra `[spoollink]`
(webhook `spoollink/set`, macro `SET_SPOOL_ID`) that sets Moonraker's active spool on every
extruder change. It is installed only while Spoolman is configured.

HelixScreen reads a `spoollink` object in `printer.objects.list`, or a `[spoollink]` section in
`configfile.settings`, as "the printer already switches spools"
(`include/filament_accounting.h#printer_switches_active_spool`, from
`PrinterDiscovery::has_spoollink()`). The filament accounting ownership rule then answers
`printer`, and no HelixScreen path switches it: not the plugin, not the app's fallback, and not the lane-load sync (`active_spool_owner_now()`). On stock
firmware the owner is `helix`: the plugin switches the active spool from `toolhead.extruder`
with the spools linked to each head, when the user opted in (`HELIXPRINT_PLUGIN.md`, filament
accounting). Either way the plugin's per-job spool record still counts what Moonraker charged.

#### Spool links and SpoolLink

> **hw-verify:** written from the Extended Firmware's source (develop at 2.1.2-paxx12-25 plus
> later commits) and Snapmaker's print_task_config.py; not run on a U1.

SpoolLink keeps one Spoolman id per head in `print_task_config.filament_spool_id`. The backend
shares it when the `SET_SPOOL_ID` macro is in the objects list (the backend is created before the
configfile is read, so the `[spoollink]` section is not known yet). Without the macro nothing here
runs (`src/printer/ams_backend_snapmaker_spool_link.cpp`).

| Event | What happens |
|---|---|
| A new link on a head with no card, or whose card is already tied to that spool | `SET_SPOOL_ID CHANNEL=<head> SPOOL_ID=<id>`, and no record write of ours: SpoolLink fetches the spool and writes vendor, type, sub-type and color. Allowed during a print, since it runs no `FLOW_RESET_K` |
| A new link on a head with any other card | A record write carrying `FILAMENT_SPOOL_ID=<id> FORCE=1` (that parameter alone when type and color already agree), refused while a print holds the heads. Then the edit follow-up asks "Remember this tag?"; yes sends the `SET_SPOOL_ID` above, which ties the card. "Not now" leaves the card alone, and a card tied to another spool brings that spool back at its next read |
| An unlink or Clear Spool on a head the firmware holds a spool for | `SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=<head> FILAMENT_SPOOL_ID=0 FORCE=1`, refused while a print holds the heads. The card stays tied to its spool, so its next read links the head again |
| A color edit on a linked head | The color line alone, with `FILAMENT_SPOOL_ID=<id> FORCE=1`. Any record write that names no id sets the head's id to 0, so an edit made before the lane follows the firmware's spool sends that spool's id |
| The record resets to `NONE` (every load of a head with no card) | The write-back below carries `FILAMENT_SPOOL_ID=<id>`, before `RESUME` too. A head whose card is tied to another spool gets no id, since SpoolLink resolves the card, and neither does one that took filament since the lane was described |
| The firmware names a spool the lane is not linked to | `firmware_spool_to_link()` offers it, and AmsState looks it up in Spoolman and commits it as the lane's link (`IFirmwareSpoolLink`), so the lane record gets that spool's own details. No gcode goes back. A lane whose record another tool writes is left alone |
| The firmware names a lane's spool on another head | The lane lets go of it. Of two heads naming one spool, the one whose id changed last holds it; at connect, the one whose record already has it |
| The firmware's id is 0 | Nothing: it is forgotten, not unlinked. A spool cleared in the Filament Manager therefore stays linked here |

An id the firmware states while our own link is on its way is ignored until it matches, or for 30
seconds; after that the lane follows the firmware.

`SET_SPOOL_ID` also ties a seated card to the spool in Spoolman, and with 0 unties it (from
2.0.0-paxx12-24), so HelixScreen ties a card only on a yes and never unties one. A card counts as
tied to the spool of a head the firmware flags official, since only SpoolLink fills a head that
way (`card_spool_`). The macro takes `CHANNEL` from 1.6.0-paxx12-22 on.

SpoolLink's Moonraker component acts on `filament_spool_id` whoever wrote it: a changed list runs
its active spool sync, which sets the mounted head's spool active. It resolves a card only when
`filament_detect` reports a new `CARD_EVENT_TIME` (a card read, or its first status after a
Moonraker or Klipper restart), so a head cleared here stays cleared until then.

Moonraker's active spool links no lane by itself here (`try_assign_active_spool_to_tool()` stands
aside when the printer switches it), since the change can arrive before the tool change does.

### Toolhead Offset Calibration

The stock firmware's multi-toolhead offset calibration is the `snapmaker_nozzle_offset` guided flow, started from Controls > Calibration & Tools > Tool Offsets: `helix::tool_offset_calibration::resolve_procedure()` returns it as a `GuidedFlow` for a U1, so the generic entry opens it instead of the macro panel, with no beta gate. It is offered only when `snapmaker::nozzle_offset::supported()` finds `_EXTRUDER_OFFSET_ACTION_PRESTART`, `_EXTRUDER_OFFSET_ACTION_EXIT` and the five per-head hook macros for T0..T3 in the objects list (`include/snapmaker_nozzle_offset.h`); the Calibration tile is `moves_machine`, so it grays out while a print, running or paused, holds the printer.

The commands are registered in Python by `ExtruderOffsetCalibration` in `<klipper>/klippy/extras/probe_inductance_coil.py` (status object `extruder_offset_calibration`), with no `desc=`, so they never appear in `printer.gcode.help`. Each `EXTRUDER_OFFSET_ACTION_<STEP>` is one blocking step that runs the matching `_EXTRUDER_OFFSET_ACTION_<STEP>[_Tn]` macro from `xyz_offset_calibration.cfg`. Every step but PRESTART refuses with coded fault `0003-0530-0000-0009` unless `machine_state_manager.main_state` is `XYZ_OFFSET_CALIBRATE`, which PRESTART enters and EXIT leaves. The stock screen (`/usr/bin/gui`, view source cali_extruders_offset.c) sequences them; its step table and its Next-button handler fix this order:

| # | Command | Who waits |
|---|---------|-----------|
| 1 | `EXTRUDER_OFFSET_ACTION_PRESTART` | enters the state, cavity LED on, bed 55 C and all nozzles 140 C, `G28` |
| 2 | per head n: `HEAT TOOL_ID=Tn` | heats to the loaded filament's print temperature minus 20 C (`HEAT_TEMP` overrides) |
| 3 | `AUTO_CLEAN TOOL_ID=Tn SAFE_MOVE_Y_POS=250` | purges 30 mm (5 mm for soft filament) and wipes at the discard position |
| 4 | `MANUAL_CLEAN TOOL_ID=Tn` | parks the head at X135 Y5 Z150 |
| 5 | user brushes the hot nozzle, taps Next | stock text: "Clean the nozzle with the provided wire brush and maintain a clean docking position." |
| 6 | `WAIT_COOL TOOL_ID=Tn TEMP=140` | fans on until the nozzle reaches probing temperature |
| 7 | user removes the PEI sheet, taps Next | |
| 8 | `DETECT_PLATE PRESENCE=0` | probes a solid and a hole point; fault `0003-0530-0000-0011` while the sheet is on (`screws_tilt::plate_still_on_bed`) |
| 9 | per head n: `PROBE_CALIBRATE TOOL_ID=Tn` | `XYZ_OFFSET_CALIBRATE` against the bed's reference hole; the step that completes the fourth result runs `SAVE_RESULT FORCE_SAVE=0` itself |
| 10 | `EXTRUDER_OFFSET_ACTION_EXIT` | heaters off, idle timeout restored, Z to 150, state back to IDLE |

`snapmaker::nozzle_offset::Runner` walks that plan one RPC at a time. A plate refusal asks for the sheet again; any other failure sends EXIT and stops. A cancel sends EXIT once, after the webhook `printer.extruder_offset_calibration.probe_abort` when a probe pass is in flight, because a Klipper command blocks the queue until it ends and EXIT would wait behind it. The overlay (`ui_snapmaker_nozzle_offset_overlay`) cancels on `NavigateAway` only: a screensaver must not end a 20-minute run. After EXIT it reads each head's `extruder_offset` back for the result screen.

**A run whose driver died.** The state lives in `machine_state_manager.main_state` (`MachineMainState.XYZ_OFFSET_CALIBRATE` = 2 in `<klipper>/klippy/extras/machine_state_manager.py`; IDLE is 0, SCREWS_TILT_ADJUST is 8). If HelixScreen exits mid-run, the firmware keeps the state, the heaters at the run's targets and the idle timeout at its pause value. `AmsBackendSnapmaker::on_started()` therefore calls `snapmaker::nozzle_offset::reconcile_on_connect()`: one fresh `objects.query` of `main_state` (the discovery subscription does not always carry the object), then one EXIT, logged, when the state is held and `run_live()` says no Runner in this process owns it. A websocket reconnect during a live run restarts the backend too, and the live check is what keeps the reconcile from ending that run. The decision is made when the query answers, not when it is sent. A firmware restart clears the state on its own, since `main_state` is not persisted.

**A head with no filament.** Stock runs every step on all four heads regardless: the screen's controller calls HEAT and AUTO_CLEAN with fixed tool indices 0 to 3 and reads no filament sensor or `filament_detect` field anywhere in the offset calibration, and the macro purges `G1 E30` unconditionally (5 mm for soft filament). An empty head just turns its extruder over air. HelixScreen does the same. The heat target comes from the head's `print_task_config` filament record minus 20 C; how the firmware resolves an empty record there has not been checked on hardware.

`EXTRUDER_OFFSET_ACTION_CHECK_TARGET_TEMP` is also called by the stock screen; where in the sequence is not established, and the flow works without it.

Mock: the `snapmaker_u1` persona lists the hook macros, and `MoonrakerClientMock::simulate_nozzle_offset_calibration` answers each step after a beat, models the state gate, and moves the probed head's `extruder_offset`. `HELIX_MOCK_NOZZLE_CAL_PLATE_REFUSE=<n>` refuses the first n plate checks; `HELIX_MOCK_NOZZLE_CAL_FAIL=<n>` fails head n's probe.

### Auto Loading

Each feeder channel has an automatic mode, the stock screen's Settings > Print Preferences >
Auto Loading toggle per toolhead. With it on, a spool pushed into the port is preloaded and
`FEED_AUTO ... LOAD=1` feeds the head. With it off the firmware ignores the port, answers a load
OK without feeding, and leaves that head out of auto-replenish (`<klipper>/klippy/extras/filament_feed.py`
`_port_event_handler`, `cmd_FEED_AUTO`; `<klipper>/klippy/extras/print_task_config.py`). Each channel reports it as
`disable_auto` in its `filament_feed left|right` entry.

The only setter is `FEED_AUTO MODULE=<module> CHANNEL=<channel> AUTO=<0|1>`. It saves the
mode to `<config>/snapmaker/<module>_filament_feed.json` (`SAVE=1` is the default), so it
survives a reboot. It is refused unless the machine's main state is idle, printing, or an
auto load or unload, and it waits behind a feed already running on the module's other channel.
Turning it off sets the channel state to `none` unless the head is loaded, and turning it on
sets `wait_insert` or `preload_finish`. The head's module and channel come from
`gcode_macro _FILAMENT_FEED_VARIABLE` (`module_sequence`, `channel_sequence`), which HelixScreen
subscribes when the printer has it. A head it does not state, or states unusably, takes the stock
wiring: left/1, left/0, right/0, right/1 for heads 0 to 3 (`src/printer/snapmaker_feed_mode.cpp`).

The Print Behavior section shows an **Auto loading** toggle per head whose feeder has reported
`disable_auto`, and the rows open the section by themselves. A head whose feeder reports
`module_exist: false` gets the row disabled with "No feeder attached", and a head mid-load or
mid-unload gets it disabled until the feed ends. A load on a head with Auto loading off is refused
before sending, naming the setting, and the head's Load offers the guided manual load with the
same pointer (`plan_job_locked`, `head_filament_ops`). The mock's U1 feeder takes the command and
ignores `AUTO_FEEDING` loads on a head with it off; `HELIX_MOCK_AMS=multiace` answers both feeder
sides in its query and subscribe, so the rows show from the start.

What the stock screen sends for its toggle has not been captured; `FEED_AUTO ... AUTO=` is read
from Snapmaker's open-source `u1-klipper`, where nothing else changes the mode. Not yet run on a U1.

#### Fitted Nozzles

Each head carries a swappable nozzle, and the firmware keeps what is fitted outside `printer.cfg`: a persistent per-extruder file holds the head's `diameter` and `volume_type` (defaults 0.4 and `standard`). `configfile.settings` keeps the config's `nozzle_diameter`, so a printer with a 0.2, two 0.4 High Flow and a 0.6 nozzle reads 0.4 four times there. The extruder objects report the truth: `nozzle_diameter` (mm, a number) and `nozzle_volume_type` (`standard` or `high_flow`); stock Klipper has neither and answers null.

HelixScreen reads both fields from the subscription into `PrinterState`'s per-extruder info, and everything that needs a head's nozzle asks that one reader (`nozzle_size::inputs_from_state`): the Toolhead settings rows, and the file fit check, which prefers the reported nozzle to the config's and compares the file only against the heads it prints with (`fit_machine_with_live_nozzles`, [HelixPrint plugin doc](HELIXPRINT_PLUGIN.md#file-fits-printer-check-fit_check_blocks_autostart-v1)). The flow-type mismatch only warns, in both directions. The firmware's own check (`<klipper>/klippy/extras/print_task_config.py`, run only for the `SET_PRINT_TASK_PARAMETERS` command Snapmaker's Orca writes) is stricter: it refuses a used head whose diameter differs (code 14) or whose file flow type differs while the head is not `high_flow` (code 19). The backend keeps its own copy in `ExtruderToolState` only for the runout-other-head check.

#### Changing a Head's Nozzle

The firmware takes a nozzle change through the webhook `control/nozzle_properties` (`_handle_control_nozzle_properties` in `<klipper>/klippy/kinematics/extruder.py`), which Moonraker proxies as `printer.control.nozzle_properties` with `{"extruder": <head>, "diameter": <mm>, "volume_type": "standard" | "high_flow"}`. `diameter` is required even to change only the flow type: without it the handler's `get_float` fails and the call is refused with `float() argument must be a string or a real number, not 'NoneType'`. `volume_type` is optional. It refuses while `print_stats.state` is `printing` or `paused`, and accepts only the diameters 0.2, 0.4, 0.6 and 0.8 and the two flow types, compared exactly. A refusal is not a JSON-RPC error: the reply is a successful one whose result is `{"state": "error", "message": "..."}`, so `{"state": "success"}` is the only answer that means the change was made. Setting 0.2 mm on a head whose loaded filament the firmware will not print through that nozzle clears the head's `print_task_config` filament info (`_set_nozzle_diameter`, `FilamentParameters.is_allow_to_print` in `<klipper>/klippy/extras/filament_parameters.py`: a type starting `PA` or `PC`, TPU, PVA, PEBA, any `-CF` or `-GF` type, or the Glow, Marble, Wood, Starlight and Aero sub-types). The firmware has High Flow parameters only for 0.4 mm: `FilamentParameters` uses the standard table at every other diameter, whatever the flow type says.

The **Toolhead settings** overlay (Settings > Printing > Toolhead, also a row in the Multi-Filament settings; `src/ui/settings/ui_settings_toolhead.cpp`) shows a card per head with a **Nozzle size** dropdown of the firmware's list and a **Flow type** dropdown. The card never names the firmware: `helix::nozzle_size` (`src/printer/nozzle_size.cpp`) reports the head as a vendor-call head with `flow_variants`, and `plan_change()` / `plan_flow_change()` build the call from `snapmaker::nozzle::change_params`. The overlay executes a vendor plan through `AmsBackend::change_nozzle()`, which `AmsBackendSnapmaker` sends. The rows are disabled while a print is printing or paused, a plan is refused with "Finish or cancel the print first", and the flow type is read-only with "High Flow needs a 0.4 mm nozzle" on any other diameter, unless the head is on High Flow and needs to leave it. A change away from 0.4 mm sets a High Flow head back to standard (`snapmaker::nozzle::flow_selectable`, `change_params` in `src/printer/snapmaker_nozzle_properties.cpp`). Every change names a diameter, the head's own for a flow change, and a pick of the reported value sends nothing. The 0.2 mm option asks for confirmation first (`nozzle_size::confirm_message`). The reply is read by `snapmaker::nozzle::read_reply`; a refusal, an unrecognized reply or a failed send shows "Nozzle not changed: ...", no answer shows a timeout, and a head with a change out takes no second one. An accepted change moves the card when the firmware's extruder status update arrives.

Mock: `MoonrakerClientMock::set_nozzle_properties` keeps the firmware's checks and their order (a call with no diameter is refused, and a bad flow type is refused after a good diameter in the same call is already applied, as the firmware does in memory), stores the result per head, pushes it as an extruder status update and reports it in the objects query. It does not model the 0.2 mm filament-info reset. Other personas answer "Method not found".

### Key Files

| File | Purpose |
|------|---------|
| `include/ams_backend_snapmaker.h` | Backend class, `ExtruderToolState` / `SnapmakerRfidInfo`, capability overrides, per-slot state arrays |
| `src/printer/ams_backend_snapmaker.cpp` | Lifecycle, the path and eligibility queries, the pre-print builder |
| `src/printer/ams_backend_snapmaker_jobs.cpp` | Loads, unloads and tool changes as engine jobs, the batch, the step bar |
| `src/printer/ams_backend_snapmaker_status.cpp` | One status frame, section by section, and the lanes it paints |
| `src/printer/ams_backend_snapmaker_edits.cpp` | A spool edit, and every write of a head's filament record |
| `src/printer/ams_backend_snapmaker_resume.cpp` | Resume preparation, the runout refeed, the used-heads check, the records a runout head had |
| `src/printer/ams_backend_snapmaker_faults.cpp` | Channel faults and coded errors in the user's words |
| `src/printer/ams_backend_snapmaker_device_actions.cpp` | Print preferences, unload at end, a head's nozzle |
| `src/printer/ams_backend_snapmaker_auto_load.cpp` | Each head's Auto loading row and its command |
| `src/printer/ams_backend_snapmaker_spool_link.cpp` | Spoolman links shared with SpoolLink |
| `src/printer/printer_discovery_parse.cpp` | `filament_detect` detection + registration order (MMU wins over stock U1) |
| `include/snapmaker_resume.h` + `src/printer/snapmaker_resume.cpp` | Terminal-pause matchers (dirty bed vs runout) and coded-error `msg` extraction |
| `include/snapmaker_nozzle_offset.h` + `src/printer/snapmaker_nozzle_offset.cpp` | Toolhead offset calibration: capability check, step plan, `Runner` |
| `include/snapmaker_nozzle_properties.h` + `src/printer/snapmaker_nozzle_properties.cpp` | The per-head nozzle call as pure functions: option text, the params a pick sends (`change_params`), reading the reply (`read_reply`) |
| `include/ui_snapmaker_nozzle_offset_overlay.h` + `src/ui/calibration/ui_snapmaker_nozzle_offset_overlay.cpp` | The guided flow's overlay, registered by `src/ui/filament/ui_snapmaker_device_flows.cpp` |
| `include/batch_feed_reconcile.h` | Connect-time cleanup of a firmware batch left in the `doing` state |
| `include/snapmaker_print_preferences.h` | `PrintPreferences` read/write model for the firmware prefs surfaced as device actions, plus each head's `filament_soft` |
| `include/filament_temperature_source.h` + `src/printer/filament_temperature_source.cpp` | Per-filament load/unload temperature capture (see above) |
| [Firmware API: `print_task_config`](#firmware-api-print_task_config) | The firmware-native remap/feed-gate API this backend's pre-print path emits, in this file |
| `tests/unit/test_ams_backend_snapmaker.cpp` and its numbered parts, from `tests/unit/test_ams_backend_snapmaker_2.cpp` to `tests/unit/test_ams_backend_snapmaker_4.cpp` (one file split in its own order; their fixtures in `tests/test_helpers/snapmaker_test_fixtures.h`) | Parsers, status handling, latch, overrides |
| `tests/unit/test_snapmaker_preprint_gcode.cpp` | The pure `build_preprint_gcode` builder |
| `tests/unit/test_snapmaker_status.cpp` | Pause classification / resume prep |

### Follow-up Work

1. **Hardware verification** on the U1 rig (192.168.30.103): the items the Status note at the
   top does not list.
   Open checks for the filament record: does the official-flag repair's log line
   ("flagged official with no card behind it") appear at an idle start? It depends on
   the backend seeing `print_stats` in the initial status frame; without it the repair
   waits for the next print-state change.
2. A stale motion sensor (motion empty, port present) can be told from a runout only with a
   verifiable "filament at the gear" signal. Checked
   2026-08-21: the status model carries **no dedicated feeder/gear-presence field** -
   lane presence resolves from two signals: the `filament_feed` per-extruder
   `filament_detected` port sensor OR the `filament_feed.channel_state`
   loaded-at-toolhead latch (`load_finish` sets it; `unload_finish` /
   `wait_insert` / `preload_finish` clear it). `filament_detect.state` is the
   entrance/tag reading and reads 0 once filament is fed through, so it backs
   no presence claim; the per-tool motion sensor is a runout signal for the
   active tool, not lane presence. The gear-presence candidate is that same
   channel_state pair: `load_finish`
   (fed to nozzle) vs `preload_finish` (firmware assist stops short of the gear) -
   both already parsed into the channel-state machine
   (`src/printer/snapmaker_channel_state.cpp#classify_channel_state`). What is missing is rig
   confirmation that the state reliably means "filament at the gear".
3. Batch load/unload (both script shapes, the `ACTION=END` recovery after a failed script, and
   `batch_feed_reconcile`) and the per-filament temperature capture are source-derived only -
   none of it has run on the rig yet.
4. The nozzle change is source-derived and mock-tested only: the reply shape through
   Moonraker's proxy, the refusal while printing and the extruder status update after a
   change have not been checked on the rig.
5. The extruder toolchanger fields (`state`, `park_pin`, `active_pin`, `activating_move`)
   are subscribed from source and mock tests only: no frame sequence across a real tool
   change or park has been captured on the rig.

---

Part of the filament system - see [FILAMENT_MANAGEMENT.md](FILAMENT_MANAGEMENT.md) for the shared architecture, slot metadata, and endless spool model.

---

## Firmware API: `print_task_config`

The U1's firmware ships a Klipper extra, /home/lava/klipper/klippy/extras/print_task_config.py
(on the printer), registering ~14 gcode
commands that the stock Snapmaker screen uses for per-slot filament metadata,
**logical→physical extruder remapping** (`SET_PRINT_EXTRUDER_MAP`), and **per-head "used"
gating** (`SET_PRINT_USED_EXTRUDERS`) that the print macros consult before auto-feeding a
head. This is the reference for that API and for how HelixScreen drives it.

Constants: `LOGICAL_EXTRUDER_NUM = 32`, `PHYSICAL_EXTRUDER_NUM = 4`.

**Derived from:** that extra (1351 lines) on the device; a live U1
(read-only SSH + Moonraker); the stock UI binary `/usr/bin/gui` (`strings`, for exact
command format strings); Klipper config macros via
`printer/objects/query?configfile=settings`; the printer's toolhead.py and
kinematics/extruder.py for
`Tn` routing; and a real Orca-sliced file.

### Command reference

All commands are registered in `PrintTaskConfig.__init__` (lines 111–137). Constants:
`LOGICAL_EXTRUDER_NUM = 32`, `PHYSICAL_EXTRUDER_NUM = 4`.

| Command | Signature | Purpose | Blocked while printing? |
|---|---|---|---|
| `SET_PRINT_EXTRUDER_MAP` | `CONFIG_EXTRUDER=<0..31> MAP_EXTRUDER=<0..3>` | Remap one logical tool → physical head | **Yes** (id 531, code 15) |
| `GET_PRINT_EXTRUDER_MAP` | *(none)* | Dump `Tn -> Tm` map table to console | No |
| `SET_PRINT_FILAMENT_CONFIG` | `CONFIG_EXTRUDER=<0..3>` + filament fields (below) | Set per-physical-head filament vendor/type/color | No (but rejects official RFID unless `FORCE=1`) |
| `GET_PRINT_TASK_CONFIG` | *(none)* | Dump the entire `print_task_config` dict | No |
| `SAVE_CURRENT_PRINT_TASK_CONFIG` | *(none)* | Persist current config to print_task.json | No |
| `RESET_PRINT_TASK_CONFIG` | *(none)* | Reset whole config to defaults + persist | No |
| `LOAD_PRINT_TASK_CONFIG` | *(none)* | Reload config from disk | No |
| `SET_PRINT_PREFERENCES` | many flags (below) | Bed-level / flow-calib / timelapse / replenish / entangle prefs | Partially (id 531, code 16) |
| `SET_PRINT_USED_EXTRUDERS` | `EXTRUDERS=<csv of 0..3>` | Mark which physical heads this task uses | **Yes** (id 531, code 16) |
| `SET_PRINT_TASK_PARAMETERS` | bulk (map + prefs + per-tool gcode params) | One-shot "full task setup" the slicer/cloud uses | **Yes** (id 531, code 16/17) |
| `INNER_CHECK_AND_RELOAD_FILAMENT_INFO` | `EXTRUDER=<0..3> IS_RUNOUT=<0/1>` | Internal: restore filament metadata after runout | n/a (internal) |
| `INNER_AUTO_REPLENISH_FILAMENT` | `EXTRUDER=<0..3>` | Internal: find a matching head and continue print | n/a (internal, paused only) |
| `INNER_PRINT_END` | *(none)* | Internal: sets `is_exec_print_end_action=True` | n/a (internal) |
| webhook `print_task_config/set_print_preferences` | JSON-RPC params | Moonraker endpoint mirroring a subset of prefs | n/a |
| JSON-RPC `printer.control.nozzle_properties` | `{extruder, diameter \| volume_type}` | A head's fitted nozzle, from the Toolhead settings overlay (`src/printer/ams_backend_snapmaker_device_actions.cpp#change_nozzle`; reply read by `src/printer/snapmaker_nozzle_properties.cpp#read_reply`) | n/a |

#### `SET_PRINT_EXTRUDER_MAP` — the remap primitive
```python
def cmd_SET_PRINT_EXTRUDER_MAP(self, gcmd):
    config_extruder = gcmd.get_int("CONFIG_EXTRUDER", None)   # logical, 0..31
    map_extruder    = gcmd.get_int("MAP_EXTRUDER", None)      # physical, 0..3
    ...
    if print_stats.state in ['printing', 'paused']:
        raise gcmd.error(message="...not allowed to set extruder map during printing!",
                         id=531, index=0, code=15, oneshot=1, level=1)
    if (config_extruder < 0 or config_extruder >= LOGICAL_EXTRUDER_NUM) or \
            (map_extruder < 0 or map_extruder >= PHYSICAL_EXTRUDER_NUM):
        raise gcmd.error("...invalid extruder index!!!")
    tmp_map_table[config_extruder] = map_extruder
    tmp_reprint_info['extruder_map_table'][config_extruder] = map_extruder
```
- `CONFIG_EXTRUDER` is the **logical/slicer tool index** (0–31); `MAP_EXTRUDER` is the **physical head** (0–3).
- Writes both the live `extruder_map_table` **and** `reprint_info.extruder_map_table` (so a re-print keeps the remap).
- **Does NOT auto-persist to disk** — it only mutates the in-memory dict. The stock screen calls
  `SAVE_CURRENT_PRINT_TASK_CONFIG` (or the bulk `SET_PRINT_TASK_PARAMETERS`, which does persist) to commit.
- Rejected during `printing`/`paused`.

##### What HelixScreen does with it

**Writes.** `AmsBackendSnapmaker::build_preprint_gcode()` emits one
`SET_PRINT_EXTRUDER_MAP` for **every logical tool the file uses** — including the ones
landing on their firmware-default head — followed by `SET_PRINT_USED_EXTRUDERS` derived
from that same resolution. The command sets one entry and resets nothing, so a tool left out
would keep whatever the map holds while the used-heads line assumed the default.

**Reads.** `AmsBackendSnapmaker::get_tool_mapping()` publishes the table as the applied
logical-to-physical routing, and the live gcode preview colors each tool by the toolhead
that will actually print it. Three gating rules, all from observation on a real U1:

- The firmware restores identity when the print **completes** and when it is
  **canceled** — both observed directly (idle after either: `extruders_used`
  `[F,F,F,F]`, `extruder_map_table[0:4]` `[0,1,2,3]`).
- Idle therefore reads `[0,1,2,3]`, which is **indistinguishable from "this print needs
  no remap"** and is flatly wrong for a file whose tools do not line up with the toolheads.
  Observed concretely: after canceling a print whose correct routing was `[2,1,0,3]`,
  the table read identity. So the read is gated on `extruders_used` having at least one
  true — the firmware's own "a task is configured" signal — and answers "no opinion"
  otherwise.
- Power loss and a klippy crash mid-print are **not** covered by those observations. The
  gate above is what makes the read safe on those paths too: it does not depend on the
  reset happening, only on a task being configured.

**Reprint.** That same gate is what makes the table unreadable at the one moment a reprint
needs it: the print has ended, so `extruders_used` is all-false and the table has been reset
to identity. Nothing else on the reprint path can reconstruct the routing either - there is
no detail view, no swatch card and no picker, so there is no color/type match to recompute.
`AmsBackendSnapmaker::last_print_tool_mapping()` is therefore a snapshot of the table taken
on every `print_task_config` frame that arrives with the gate **open**, i.e. the routing the
most recent print actually ran with. `PrintStartController::initiate_reprint()` runs it
through `FilamentMapper::reprint_remap()`, which answers `nullopt` when no configured task
was ever observed - and the reprint then sends no map, only the used heads and the unload choice
(§ "A reprint with no known routing"), because an
empty remap makes `build_preprint_gcode()` write every used tool to its firmware-default head
and erase the crossover the print used. Provenance is the point: a value in the snapshot came
from a frame where the firmware said a task was configured, which is what `reprint_info`
below cannot say about any of its own entries.

#### `SET_PRINT_USED_EXTRUDERS` — the feed-gate primitive
```python
def cmd_SET_PRINT_USED_EXTRUDERS(self, gcmd):
    extruders_str = gcmd.get('EXTRUDERS', None)          # e.g. "0,2"
    if print_stats.state in ['printing', 'paused']:
        raise gcmd.error(message="...not allow to set used_extruders during printing!",
                         id=531, index=0, code=16, oneshot=1, level=1)
    tmp_extruders_used = [False] * PHYSICAL_EXTRUDER_NUM
    used_extruders = [int(value) for value in extruders_str.split(',')]
    for i in range(min(len(used_extruders), LOGICAL_EXTRUDER_NUM)):
        tmp_extruders_used[used_extruders[i]] = True
        tmp_reprint_info['extruders_used'][used_extruders[i]] = True
    self.print_task_config['extruders_used'] = tmp_extruders_used
    ...  # persists to disk
```
- `EXTRUDERS` is a **comma-separated list of PHYSICAL head indices** (0–3) — the heads that are
  actually used by this task. Anything not listed becomes `extruders_used[i] = False`.
- **This is the flag the prestart feed/preheat macros consult** ([Tool routing and prestart feed](#tool-routing-and-prestart-feed)). Setting it persists to disk.
- Rejected during `printing`/`paused`.

#### `SET_PRINT_FILAMENT_CONFIG` — per-head filament metadata
```python
config_extruder        = gcmd.get_int('CONFIG_EXTRUDER')      # physical 0..3 (NOT logical)
filament_vendor        = gcmd.get('VENDOR', None)
filament_type          = gcmd.get('FILAMENT_TYPE', None)
filament_sub_type      = gcmd.get('FILAMENT_SUBTYPE', None)
filament_soft          = gcmd.get_int('SOFT', None)
filament_color         = gcmd.get_int('FILAMENT_COLOR', None)        # 0xAARRGGBB int
filament_color_rgba    = gcmd.get('FILAMENT_COLOR_RGBA', None)       # "RRGGBB" or "RRGGBBAA"
filament_alpha         = gcmd.get_int('ALPHA', None, minval=0, maxval=255)
filament_color_nums    = gcmd.get_int('COLOR_NUMS', None, minval=1, maxval=5)
filament_colors_str    = gcmd.get('COLORS', None)                    # csv of RRGGBB, multicolor
filament_color_multi_mode = gcmd.get_int('MULTI_MODE', 0, minval=0, maxval=255)
force                  = gcmd.get_int('FORCE', False)
```
- `CONFIG_EXTRUDER` here is a **physical head** (0–3), validated against `PHYSICAL_EXTRUDER_NUM`.
- If the slot currently holds an **official (RFID) filament**, the call is rejected unless `FORCE=1`
  (`filament_official[config_extruder] and bool(force) == False` → error).
- Three mutually-exclusive color forms: multicolor (`COLOR_NUMS`+`COLORS`), `FILAMENT_COLOR_RGBA`, or `FILAMENT_COLOR` int.
- Persists to disk and runs `FLOW_RESET_K EXTRUDER=<n>`.
- **Not** blocked during printing (no `print_stats` guard).

#### `SET_PRINT_PREFERENCES`
```python
BED_LEVEL=<0/1>  FLOW_CALIBRATE=<0/1>  FLOW_CALIBRATE_EXTRUDERS=<csv>  SHAPER_CALIBRATE=<0/1>
TIME_LAPSE_CAMERA=<0/1>  AUTO_REPLENISH_FILAMENT=<0/1>  REPLENISH_IGNORE_COLOR=<0/1>
FILAMENT_ENTANGLE_DETECT=<0/1>  FILAMENT_ENTANGLE_SEN=<low|medium|high>
END_LED_TURN_OFF=<0/1>  END_UNLOAD_FILAMENT=<python-list-literal>  FORCE=<0/1>
```
- During `printing`/`paused`, setting `BED_LEVEL`/`FLOW_CALIBRATE`/`SHAPER_CALIBRATE`/`TIME_LAPSE_CAMERA`/`END_UNLOAD_FILAMENT`
  is rejected (id 531, code 16) **unless** `FORCE=1`. The replenish/entangle/LED prefs are always allowed.
- `END_UNLOAD_FILAMENT` is parsed with `ast.literal_eval` and must be a Python list (e.g. `[1,0,1,0]`).
- The values are stored in `<printer_data>/config/snapmaker/print_task.json` on the printer and survive a
  reboot. When a print ends, `reset_print_info()` clears `flow_calibrate`, `auto_bed_leveling`,
  `time_lapse_camera` and `end_unload_filament`, but **not** `shaper_calibrate`: a 1 written once
  stays stored for every print after it.

**Input shaping is never a pre-print option in HelixScreen**, and HelixScreen never sends
`SHAPER_CALIBRATE`. The firmware stores the field and keeps it across prints, but nothing on the
printer consumes it: no macro (`PRINT_START` included) and no klippy extra other than
the `print_task_config` module, which only sets it, reads `shaper_calibrate`. Bed leveling, flow
calibration and timelapse are the U1's pre-print toggles, each sending its own
`SET_PRINT_PREFERENCES` line whether on or off.

HelixScreen surfaces the filament-side subset of these prefs as device actions in the printer's
settings: `get_device_sections()` publishes one "Print Behavior" section (`print_prefs`) and
`get_device_actions()` one row per pref the firmware has actually reported
(`src/printer/ams_backend_snapmaker_device_actions.cpp#get_device_actions`) - replenish-ignores-color,
tangle detect, tangle sensitivity (dropdown low/medium/high), end-of-print LED, and one
"Unload at end" toggle per toolhead, carrying its `tool_index` so the UI names it ("Unload at end - Toolhead 1 (T0)"). A pref with no reported value
renders no row at all: a toggle whose state is unknown would render off and invite "changing" it
to its own value. Auto-replenish is not a row here: it is the Endless Spool switch
(`src/printer/ams_backend_snapmaker_device_actions.cpp#apply_endless_spool_enabled`). Toggles are written back through `build_preference_gcode()`, which emits
`SET_PRINT_PREFERENCES` with only the changed parameter (omitted parameters keep their firmware
value).

**Unload at end is HelixScreen's setting, not the firmware's.** The firmware clears
`end_unload_filament` when every print ends, and its echo of the list lags a tap behind, so
neither can be the record of the user's choice. The record is the per-printer setting
`ams/end_of_print_unload_tools`, a bitmask with bit N for tool N
(`include/settings_manager.h#get_end_of_print_unload_tools`). The toggles read it, and a toggle
writes it first and then sends the whole `END_UNLOAD_FILAMENT` list built from it
(`src/printer/ams_backend_snapmaker_device_actions.cpp#do_execute_device_action`). While printing or paused the
firmware refuses that list without `FORCE=1`, which a toggle never passes, so the send is skipped and the
saved choice goes out with the next start. Every print start from this screen carries the list through
`build_preprint_gcode()` (above). A print some other client started gets it through
`standing_print_gcode()`, the same list with `FORCE=1`, sent just after the job starts by the
HelixPrint plugin's `print_hooks` feature or by the screen (`include/standing_print_options.h`).
That forced write mid-print has not been checked on hardware.

A head whose `filament_soft` is set, or whose slot holds a soft material (TPU and the like), is
never unloaded: the firmware's
`SM_PRINT_END_AUTO_UNLOAD_FILAMENT` skips it, as the stock screen does. Its toggle is disabled
with "Soft filament is never unloaded", reads off whatever is saved, and refuses to be turned on.
The list carries 0 for that head and the saved choice stays, so it reads on again once the head
holds rigid filament
(`src/printer/ams_backend_snapmaker_device_actions.cpp#end_unload_list`).

#### `SET_PRINT_TASK_PARAMETERS` — the bulk one-shot
The "do everything" command. Accepts a superset:
```python
MAP_TABLE=<list of [logical,physical] pairs>   # e.g. "[[0,0],[1,2]]"
BED_LEVEL  FLOW_CALIBRATE  FLOW_CALIBRATE_EXTRUDERS  SHAPER_CALIBRATE  TIME_LAPSE_CAMERA
END_UNLOAD_FILAMENT
LINE_WIDTH  LAYER_HEIGHT  OUTER_WALL_SPEED
NOZZLE_DIAMETER_LIST  NOZZLE_TEMP  FILAMENT_TYPE  FILAMENT_FLOW_RATIO  FILAMENT_MAX_VOL_SPEED
FILAMENT_USED_G  FILAMENT_USED_MM
```
- `MAP_TABLE` is a list of `[logical, physical]` pairs; each pair updates `extruder_map_table[logical]=physical`.
- **`extruders_used` is derived automatically** here (lines 1299–1301):
  ```python
  for i in range(LOGICAL_EXTRUDER_NUM):
      if filament_used_g[i] > 0.0001 or filament_used_mm[i] > 0.0001:
          extruders_used[ extruder_map_table[i] ] = True
  ```
  i.e. any logical tool with nonzero filament usage marks its **mapped physical head** as used.
- Enforces a nozzle-diameter match per used head (code 14) and a flow-calibrate-allowed check (code 18).
- Rejected during `printing`/`paused` (code 16; otherwise code 17 on generic error).
- Persists both print_task.json and print_task_2.json.

#### Internal / runout commands
- `INNER_CHECK_AND_RELOAD_FILAMENT_INFO EXTRUDER=<0..3> IS_RUNOUT=<0/1>` — on runout, restores the
  pre-runout filament metadata for that head from `filament_info_backup`; if the head still has no
  filament type it raises a **pause action** error (`action='pause', id=523, index=<extruder>, code=39`).
- `INNER_AUTO_REPLENISH_FILAMENT EXTRUDER=<0..3>` — when paused on a runout and `auto_replenish_filament`
  is on, searches the other heads for a color/type match, **rewrites `extruder_map_table` so every logical
  tool that pointed at the runout head now points at the replacement**, flips `extruders_used`, records
  `extruders_replenished[old]=new`, then `RESUME REPLENISH=1 REPLENISH_EXTRUDER=<new>`. This is the firmware's
  own live-remap-on-runout path and is the clearest proof the map is the routing authority.
- `INNER_PRINT_END` — sets `is_exec_print_end_action=True`.

##### Continuing a runout on another head

The firmware takes no tool map while paused and has no "resume on head N", so HelixScreen
steers its Auto-Replenish instead (`src/printer/runout_other_head.cpp#u1_plan`). Auto-Replenish
first checks whether the runout head itself can still be fed (feeder present, Auto loading on,
filament at the port, runout sensor enabled); if so it resumes on that head and never looks
further, so no other head is offered then. Otherwise it compares each candidate head's vendor,
type, subtype and `filament_color_multi` exactly against `filament_info_backup` for the empty
head, and `SET_PRINT_FILAMENT_CONFIG` on a head refreshes that backup (`backup_filament_info`).
The plan therefore writes the chosen head's record onto the empty head (multi-color form, the
vendor always quoted, `FORCE=1`), then sends `INNER_AUTO_REPLENISH_FILAMENT EXTRUDER=<empty>`,
wrapped in `AUTO_REPLENISH_FILAMENT=1` and back to `0` when the switch was off. While the
switch state is unreported nothing is offered. The firmware walks the heads in index order and
takes the first that its feeder loaded, whose nozzle diameter and volume type match and whose
record matches exactly, so a lower head holding the identical spool record wins over the choice.
The plan names that head (`continues_on`), passing over only a head whose nozzle is known to
differ: the firmware knows every nozzle, HelixScreen sometimes does not.

Nothing is offered or sent while the firmware is busy inside the pause:
`machine_state_manager.action_code` other than IDLE (0) while paused, which INNER_RESUME holds at
PRINT_RESUMING (130) or PRINT_REPLENISHING (131) through its heat, purge and clean, and which
`RESUME` itself refuses. The firmware's own Auto-Replenish runs in that window. A routing that
already moved every logical tool off the runout head counts the same, since its map write lands
before the action code is set.

The chooser's own material check is stricter than the shared Endless Spool rule: a material the
filament database does not know, on either side, is not eligible, and a different type or
subtype in the same group (PLA Silk for PLA Matte) is eligible with a warning that names both.
The new head prints at the runout head's `last_extruder_temp`, not its own. A head whose record
the plan cannot write (an unsafe vendor, an 8-character `RRGGBBAA` color as `FILAMENT_COLOR=`
stores it, more than five colors) and every head while another one is active are listed with
the reason, never as a tap that does nothing.

`filament_info_backup` is not in the firmware's status, and by the frame reporting the pause the
runout head's published record already reads `NONE` (`filament_exist` false). So the backend keeps
each head's last record that named a filament while the print ran, freezes it when the pause
begins (`src/printer/ams_backend_snapmaker_resume.cpp#note_pause_records_locked`) and compares against
that: a spool swapped in during the pause changes the live record only. The print ending forgets it.
The records are also kept in the printer's settings (`snapmaker/running_records`) with the print's
file and `print_stats.total_duration`, so a HelixScreen restarted during the pause still has them. A
new process trusts them only for the same file with a `total_duration` that has not gone back, and
clears them when it sees no print in progress.

Every refusal inside `INNER_AUTO_REPLENISH_FILAMENT` is log-and-return, so a clean reply proves
nothing, and the pause ending proves nothing either (the firmware also resumes on the runout head
when it refeeds in place). After sending, a `SwitchWatch` (`src/ui/modals/ui_runout_other_head_overlay.cpp`)
re-reads the backend's facts (`IRunoutOtherHead::runout_other_head_facts()`) every second and asks
`runout_other_head::judge_switch()` (`src/printer/runout_other_head.cpp#judge_switch`), which judges
the switch by its target: `extruder_map_table` moved every logical tool of the runout head onto
`continues_on`, and the print left the pause. The firmware writes the routing before its RESUME,
and the print stays paused through the heat, load and purge, so a moved routing alone settles
nothing.

| `SwitchStep` | When | What the watch does |
|--------------|------|---------------------|
| `Wait` | Nothing decisive yet; or the routing moved and the firmware is still busy inside the pause (`printer_busy`, below) and less than `kSwitchBusyGiveUpMs` (15 min) has passed since sending | Keeps watching |
| `Done` | Routing moved onto `continues_on` and the print left the pause | Clears the borrowed label, closes the runout dialog (`on_moved`) |
| `Diverted` | Routing moved onto another head (the firmware found an identical record first) | Warning toast naming both heads; clears the label, closes the runout dialog |
| `Stranded` | Routing moved onto `continues_on`, the firmware no longer busy, the print still paused, and the reply was refused, or settled `kSwitchSettleMs` (5 s) ago, or `kSwitchGiveUpMs` (3 min) passed | Clears the label, closes the runout dialog, then offers Resume on the new head (below) |
| `Fail` | Routing never moved, and the reply settled or 3 min passed. Without a routing reported before sending, only the pause ending counts | Puts the empty head's record back, error toast ("did not switch ... still paused" or "... continued without switching"), restores the runout dialog's guidance (`on_not_moved`) |

`printer_busy` is `machine_state_manager.action_code` other than IDLE while paused
(`src/printer/ams_backend_snapmaker_resume.cpp#runout_other_head_facts`). A load that retries and cleans
the nozzle inside the firmware's replenish can run about five minutes, past both the send's own
150 s timeout and the 3 min give-up, so a busy firmware with the routing moved is waited out
rather than called stranded. The switch send is `silent=true` with
`caller_surfaces_errors=false`, and the stranded Resume is silent too: a timeout is no outcome,
the watch reports the outcome, and the printer's own `!!` line goes to the router. A silent timeout also does not end
the label's life early: the label is cleared only on a decisive step, never mid-load.

**While the switch runs.** From the send (`SwitchHooks::on_sent`) until the outcome, the runout
dialog stays up in its switching state: `RunoutGuidanceModal::set_switch_progress()`
(`include/ui_runout_guidance_modal.h#set_switch_progress`) sets `runout_switch_in_progress` and
`runout_switch_message` ("Switching to Toolhead 3. The printer heats and purges it, then resumes
the print."), which swap the guidance for a spinner row and disable every button, Close and Cancel
Print included; ESC and the backdrop do not close it. The firmware busy inside the pause on its
own (its own resume or Auto-Replenish, `printer_busy` with no switch sent) shows the same state
with "The printer is working on the paused print. Wait for it to finish." and Cancel Print left
live, for up to `kSwitchGiveUpMs`; past that the guidance comes back. Throughout, the guidance's
Resume gate and port reading stay frozen on the runout head (`FilamentRunoutHandler::guidance_current()`):
once the printer is busy or has moved off it, the active tool's port sensor describes another
head. The handler re-reads the printer every second while the dialog is up, so the
**Use Another Toolhead** offer follows the printer (`RunoutOtherHeadOverlay::available()`:
`worth_offering()`). Whatever closes the dialog ends its state with it (`end_guidance()` on the
dialog's `on_hidden`), since the subjects it drives are shared with every runout dialog.

**Stranded, or a failed load.** A routing that moved while the RESUME after it failed (its
preconditions, `CHECK_FILAMENT_RUNOUT` on the new head) leaves the print paused on the new head.
The runout dialog, whose advice is about the old head, closes first, so the next dialog opens over
the print rather than over one on its way out. Then:

- **Stranded:** "Print Did Not Resume" (`show_stranded_dialog()`) names the new head and offers
  `RESUME REPLENISH=1 REPLENISH_EXTRUDER=<new>` (`resume_on_gcode()`), the step the firmware's own
  replenish runs, sent silent.
- **A load that failed during the switch:** the new head's feeder reports `load_fail` and
  `load_failed_by_switch()` (`src/printer/runout_other_head.cpp#load_failed_by_switch`) is true,
  so no stranded dialog shows: the feeder's own 525 fault already reports it, with Load in place
  (§ "A failed load explains itself"). A failure the head already showed when the switch was sent
  is not this switch's and still gets the stranded dialog.

The runout handler applies the same stranded test without a switch of ours: a print whose routing
left the runout head, firmware idle, still paused for more than `kSwitchSettleMs`
(`runout_other_head::stranded_on()`; the firmware writes the routing before it marks itself busy)
closes the runout guidance and offers the same Resume (`RunoutOtherHeadOverlay::show_stranded()`).

The label does not outlive the switch. The firmware replaces a head's record only on an official
RFID read or an edit (a tagless spool is ignored while the vendor is not `NONE`), so a borrowed
label left on the empty head would match a later runout of the chosen head, or the next print.
Once the print has moved off it, the chooser writes the firmware's own clear shape back (`NONE`
vendor, type and subtype, one `FFFFFF` color), which no Auto-Replenish search matches and which
leaves the backup alone. A switch that did not happen writes the original record back first, so
the backup a later Resume compares is the original again, then the head's own record as it read
before (usually `NONE`). Both are sent only while the head still carries the label;
`SET_PRINT_FILAMENT_CONFIG` has no print-state check.

When the plan turned Auto-Replenish on for the switch, the restore is stored in the printer's
settings (`runout_other_head/pending_restore`) before sending, and settled whenever no switch is
in flight: sent while the setting still reads on, forgotten once it reads off. The chooser settles
it when a switch ends, at every print state change, and whenever the setting is re-reported (a
reconnect), so a restart or a lost link mid-switch cannot leave it on. A switch started while one
is pending plans from the user's own value (off), so it restores it too.

The end-of-print unload follows the heads, not the switch: `SM_PRINT_END_AUTO_UNLOAD_FILAMENT`
unloads a head the print used whose own "Unload at end" is ticked, and the switch moves
`extruders_used` to the new head. A user who ticked it only for the head the print started on
keeps the replacement loaded.

**hw-verify** (none of this has run on a real U1 yet):
- the record write and `INNER_AUTO_REPLENISH_FILAMENT` accepted while paused, sent by hand
  rather than from the firmware's runout handler;
- whether `SET_PRINT_PREFERENCES` persists the Auto-Replenish setting across a reboot;
- how long `RESUME REPLENISH=1` really takes (heat, prime, clean) against the 150 s wait;
- whether a filament-entangle pause opens the runout dialog, and so offers the switch;
- that `machine_state_manager.action_code` reaches the subscription during PRINT_REPLENISHING;
- that the `NONE` record write is accepted while printing, as the source reads.

#### Error-id convention
Blocked-during-print errors all use `id=531` with a distinguishing `code` (15 = set map, 16 = used/prefs/params,
17 = params generic, 14 = nozzle mismatch, 18 = flow-calib not allowed). The runout "no filament edited"
pause uses `id=523, code=39`.

---

### Data model

`DEFAULT_PRINT_TASK_CONFIG` (lines 23–61). Per-**physical-head** arrays are length 4
(`PHYSICAL_EXTRUDER_NUM`); the map table is length 32 (`LOGICAL_EXTRUDER_NUM`).

| Field | Shape | Meaning |
|---|---|---|
| `extruder_map_table` | `int[32]` | **logical tool index → physical head index.** Default identity: `[0,1,2,3, 0,0,…]` (indices 4–31 default to 0) |
| `extruders_used` | `bool[4]` | which physical heads this task uses (gates feed/preheat/switch-check) |
| `extruders_replenished` | `int[4]` | per-head: which head replaced it after auto-replenish (default identity) |
| `filament_exist` | `bool[4]` | sensor-derived: filament physically present at head |
| `filament_vendor/type/sub_type` | `str[4]` | filament metadata per head (`'NONE'` = unset) |
| `filament_color` | `int[4]` | `0xAARRGGBB` |
| `filament_color_rgba` | `str[4]` | 8-char `"RRGGBBAA"` |
| `filament_color_multi` | `dict[4]` | `{nums, alpha, mode, colors:[…]}` for multicolor spools |
| `filament_official` | `bool[4]` | true = Snapmaker RFID spool, or any Extended Firmware `filament_detect/set` write (locks `SET_PRINT_FILAMENT_CONFIG` w/o FORCE) |
| `filament_sku`, `filament_soft`, `filament_edit` | per-head | SKU id; "soft" flag (the end-of-print unload skips that head); UI-editable flag |
| `flow_calibrate`, `flow_calib_extruders[4]`, `auto_bed_leveling`, `time_lapse_camera`, `shaper_calibrate` | prefs | task prefs |
| `auto_replenish_filament`, `replenish_ignore_color` | prefs | runout auto-replenish behavior |
| `filament_entangle_detect`, `filament_entangle_sen` | prefs | tangle detection |
| `end_led_turn_off`, `end_unload_filament[4]` | prefs | end-of-print actions. `end_unload_filament` is reset when each print ends |
| `reprint_info` | dict | snapshot of `{extruder_map_table, extruders_used, flow_*, time_lapse, bed_level, end_unload}` for re-print |

A second file print_task_2.json (`DEFAULT_PRINT_TASK_CONFIG_2`) holds **per-logical-tool gcode params**
(`nozzle_temp[32]`, `nozzle_diameter[32]`, `filament_used_g[32]`, etc.) used for validation in
`SET_PRINT_TASK_PARAMETERS`.

`reset_print_info()` (called at construction / new task) resets `extruder_map_table`, `extruders_used`,
`extruders_replenished`, and prefs to identity/defaults — so **each new print starts with an identity map
and all-False `extruders_used` until the screen sets them.** (Verified live: an idle U1 reports
`extruders_used: [False,False,False,False]`, `extruder_map_table[0:8]: [0,1,2,3,0,0,0,0]`.)

The whole struct is exported as a Klipper status object: `printer.print_task_config` (queried via
Moonraker `printer/objects/query?print_task_config`), which is exactly what the macros read.

---

### Tool routing and prestart feed

#### How `Tn` resolves to a physical head
Two distinct paths:

**`T0`–`T3` (physical-range tool commands).** Registered by kinematics/extruder.py as each extruder's
`gcode_id`, dispatching to `cmd_SWITCH_EXTRUDER_ADVANCED`:
```python
def cmd_SWITCH_EXTRUDER_ADVANCED(self, gcmd):
    extruder_map = gcmd.get_int('A', 1, minval=0)        # A defaults to 1 = "apply map"
    if extruder_map != 0 and self.print_config is not None:
        index = int(self.gcode_id.split('T')[1])
        index = self.print_config.get_extruder_map_index(index)   # ← map lookup
        section = 'extruder' if not index else 'extruder%d' % index
        extruder = self.printer.lookup_object(section, None)
        extruder.cmd_SWITCH_EXTRUDER(gcmd)
    else:
        self.cmd_SWITCH_EXTRUDER(gcmd)                    # A=0 → direct, NO map
```
So a bare `T2` **does** route through `extruder_map_table[2]` (because `A` defaults to 1). A `T2 A0`
selects physical head 2 directly, bypassing the map. **The Snapmaker print macros consistently use
`A0`** for deterministic physical addressing (e.g. `SM_PRINT_CHECK_SWITCH_EXTRUDER` emits `T{i} A0`,
preheat emits `M104 ... T{i} A0`).

**`T4`–`T31` (extended/logical tool commands).** These are *macros* — each is literally
`SWITCH_OF_EXTENDED_EXTRUDER INDEX=n`. Implemented in toolhead.py:
```python
def cmd_SWITCH_OF_EXTENDED_EXTRUDER(self, gcmd):
    index = gcmd.get_int('INDEX')                                  # 4..31
    extruder_index = print_task_config.get_extruder_map_index(index)   # ← map lookup
    extruder = lookup('extruder' if extruder_index==0 else 'extruder%d'%extruder_index)
    gcmd._params['A'] = '0'                                        # then direct-select physical
    extruder.cmd_SWITCH_EXTRUDER_ADVANCED(gcmd)
```
So **`T4`–`T31` ALWAYS route through the map** (`get_extruder_map_index`) and then physical-select.

**Net:** `extruder_map_table` is the single routing authority for both ranges (T0–T3 via the default
`A=1`, T4–T31 unconditionally). Remapping with `SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=c MAP_EXTRUDER=p`
genuinely redirects body tool-changes to a different physical head.

#### How the prestart feed and preheat are gated
The Orca slicer bakes an **unconditional** prestart block for **all four heads** into every file. From
the real file `lid_PLA_6m28s.gcode`:
```
PRINT_START
T0
SM_PRINT_CHECK_SWITCH_EXTRUDER
SM_PRINT_EXTRUDER_PREHEAT EXTRUDER=1 TEMP=140
SM_PRINT_AUTO_FEED EXTRUDER=0
SM_PRINT_EXTRUDER_PREHEAT EXTRUDER=2 TEMP=140
SM_PRINT_AUTO_FEED EXTRUDER=1
SM_PRINT_EXTRUDER_PREHEAT EXTRUDER=3 TEMP=140
SM_PRINT_AUTO_FEED EXTRUDER=2
SM_PRINT_AUTO_FEED EXTRUDER=3
```
The `.gcode` file itself contains **no** `SET_PRINT_USED_EXTRUDERS` / `SET_PRINT_EXTRUDER_MAP` (grep-confirmed).
Those are sent **by the screen/cloud BEFORE the file plays** — and they are what make the baked block selective.

**The feed macro gates on `extruders_used`.** `gcode_macro sm_print_auto_feed`:
```jinja
{% set extruder = params.EXTRUDER | default(999) | int %}
{% if filament_feed_vars != {} and extruder >= 0
      and extruder < printer.configfile.settings.printer.max_physical_extruder_num %}
  {% if printer.print_task_config['extruders_used'][extruder] %}          ← THE GATE
    {% set feed_module_seq  = filament_feed_vars.module_sequence[extruder] %}
    {% set feed_channel_seq = filament_feed_vars.channel_sequence[extruder] %}
    FEED_AUTO MODULE={feed_module_seq} CHANNEL={feed_channel_seq} LOAD=1 PRINTING=1 {rawparams}
  {% endif %}
{% else %} … {% endif %}
```
`sm_print_extruder_preheat` has the **same gate**:
```jinja
{% if extruder >= 0 and extruder < max_physical_extruder_num
      and printer.print_task_config['extruders_used'][extruder] %}
  M104 S{temp} T{extruder} A0
{% endif %}
```
And `sm_print_check_switch_extruder` only switches to heads that are used:
```jinja
{% for i in range(max_physical_extruder_num) %}
  {% if printer.print_task_config['extruders_used'][i] %}
    T{i} A0
  {% endif %}
{% endfor %}
```

#### What gates the feed, in practice
**Yes — `SET_PRINT_USED_EXTRUDERS` (sent before `print_start`) is exactly the command that prevents the
firmware from auto-feeding an unused/empty head.** The baked `SM_PRINT_AUTO_FEED EXTRUDER=n` and
`SM_PRINT_EXTRUDER_PREHEAT EXTRUDER=n` lines are no-ops for any head `n` whose `extruders_used[n]` is
False. For the reporter's case — a file whose body uses heads 0+2 but whose baked prestart feeds 0,1,2,3 —
sending `SET_PRINT_USED_EXTRUDERS EXTRUDERS=0,2` before the print causes the macros to **skip** the feed
and preheat for heads 1 and 3, so the empty head never trips a runout.

**Important nuance — which command, and the map interaction:**
- The **physical-head index** in `extruders_used` is what gates the feed. So you must list the *physical*
  heads actually used, after applying any remap.
- `SET_PRINT_EXTRUDER_MAP` alone does **not** set `extruders_used` (it only writes the map table), so a
  remap by itself will not silence the feed of a now-unused head. You need `SET_PRINT_USED_EXTRUDERS` too
  (or the bulk [`SET_PRINT_TASK_PARAMETERS`](#set_print_task_parameters--the-bulk-one-shot), which derives
  `extruders_used` from per-tool filament usage through the map).
- The stock flow uses both: set the map, then set used-extruders to the mapped physical set.

**Confidence:** High from static reading — all three prestart macros explicitly index
`printer.print_task_config['extruders_used'][extruder]`, the gcode file carries the unconditional baked
block, and the file does not self-set the flags. That the flags land before the baked block runs is
confirmed on hardware (below).

---

### How the stock screen sequences it

The orchestration lives in the **local UI binary `/usr/bin/gui`**, not in snapmakercloud.py (grep of the
cloud component for `extruder_map` / `used_extruder` / `MAP_EXTRUDER` returns nothing — the cloud submits
tasks, the local gui issues the gcode). Exact format strings extracted from `/usr/bin/gui`:

```c
"SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=%d MAP_EXTRUDER=%d\n"
"SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=%u MAP_EXTRUDER=%u"
"SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=%u VENDOR=%s FILAMENT_TYPE=%s FILAMENT_SUBTYPE='%s'"
"SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=%u FILAMENT_COLOR_RGBA=%02X%02X%02X%02X"
"SET_PRINT_USED_EXTRUDERS EXTRUDERS=%s"
"SET_PRINT_PREFERENCES BED_LEVEL=%d FLOW_CALIBRATE=%d SHAPER_CALIBRATE=%d TIME_LAPSE_CAMERA=%d"
"SET_PRINT_PREFERENCES FLOW_CALIBRATE_EXTRUDERS=%s"
```
Plus the JSON-RPC preference mirror (via the `print_task_config/set_print_preferences` webhook):
```
{"jsonrpc":"2.0","method":"printer.print_task_config.set_print_preferences",
 "params":{"auto_replenish_filament":%d}, "id":%u}
   (also: end_led_turn_off, filament_entangle_detect, filament_entangle_sen)
```

**Reconstructed pre-print sequence** (from the command semantics + format strings; the gui sends these
before issuing the print, since all the map/used/params commands are rejected once `print_stats.state`
is `printing`/`paused`):
1. Per edited slot: `SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=<phys> VENDOR=… FILAMENT_TYPE=… FILAMENT_SUBTYPE='…'`
   (and a color variant) — sets the per-head filament metadata.
2. Per remap: `SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=<logical> MAP_EXTRUDER=<physical>` — redirect tools.
3. `SET_PRINT_USED_EXTRUDERS EXTRUDERS=<csv of physical heads in use>` — gate feed/preheat.
4. `SET_PRINT_PREFERENCES …` (bed-level / flow-calib / timelapse / flow-calib-extruders).
5. Start the print (the baked `PRINT_START` block then feeds/preheats only the used heads).

The slicer/cloud path can instead use the single `SET_PRINT_TASK_PARAMETERS MAP_TABLE=… FILAMENT_USED_G=… …`,
which sets the map and derives `extruders_used` from per-tool usage in one command.

---

### Constraints this API puts on callers

1. **Timing is hard.** Every map/used/params command raises an error (`id=531`) if
   `print_stats.state` is `printing` or `paused`. These MUST be sent **before**
   `print_start` / `SDCARD_PRINT_FILE`. Mid-print they are not merely ineffective — they
   error and surface a U1 exception modal.
2. **Indices: mind logical vs physical.** `extruder_map_table` and
   `SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER` are **logical** (0–31). `MAP_EXTRUDER`,
   `SET_PRINT_USED_EXTRUDERS EXTRUDERS=`, and `SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER`
   are **physical** (0–3).
3. **Respect `filament_official`.** A slot holding a Snapmaker RFID spool rejects
   `SET_PRINT_FILAMENT_CONFIG` unless `FORCE=1` is passed. Do not blindly overwrite
   official slots. The flag is also set by any Extended Firmware `filament_detect/set`
   write and never cleared by it, so tell a real tag by its nonzero `CARD_UID` (see
   "Commands the Backend Emits").
4. **Read state from `printer.print_task_config`.** A standard Klipper status object,
   subscribed wholesale by the discovery sequence. Fields of interest:
   `extruder_map_table`, `extruders_used`, `filament_exist`,
   `filament_type`/`vendor`/`sub_type`, `filament_color_rgba`, `filament_official`.

### Confirmed on hardware

- **The feed-skip lands in time.** A pre-print `SET_PRINT_USED_EXTRUDERS EXTRUDERS=0,2` is
  reflected in `extruders_used` before the slicer-baked `PRINT_START` block runs. Verified
  with a real 2-color T0/T2 file: the firmware read back
  `extruder_map_table = [2,1,0,3]`, skipped the unused heads, and the print completed.
- **The routing table resets to identity when a print ends** — on normal completion and on
  cancel, both observed directly (idle after either: `extruders_used` `[F,F,F,F]`,
  `extruder_map_table[0:4]` `[0,1,2,3]`).

### Still uncertain

- **Power loss / klippy crash mid-print** are not covered by the reset observation above.
  The read gate described earlier does not depend on the reset, only on a task being
  configured, so this is bounded rather than open.
- **Exact persistence semantics of `SET_PRINT_EXTRUDER_MAP`** (in-memory only) versus
  whether the stock screen always follows it with a save — a save step is inferred but the
  gui's exact call order was not captured live.
- **Whether `reprint_info.extruder_map_table` is re-applied on a firmware-initiated
  reprint**, and whether it appears in the exported status object at all - no live payload
  carrying it has been captured. `SET_PRINT_EXTRUDER_MAP` writes that mirror as well as the
  live table, but where the mirror is consumed was not read. It is the obvious candidate for
  making HelixScreen's reprint routing survive an app restart (the in-app snapshot above does
  not), with one hazard to settle first: both writers only ever set entries and neither
  clears, so the mirror accumulates across prints and an entry carries no evidence of which
  print wrote it. `SET_PRINT_TASK_PARAMETERS` - the bulk path the stock screen and the cloud
  use - is not documented as writing the mirror at all, so a screen-started print would leave
  a previous job's entries in place looking exactly like fresh ones.
