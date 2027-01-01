# Filament Slot Metadata: Implementation Notes

HelixScreen-internal notes on how a lane's record is read from and written to
Moonraker's database. For the wire format a third-party reader or writer needs
(the `lane_data` namespace), see [`../specs/filament_slots.md`](../specs/filament_slots.md).
This doc describes the code that puts records there and reads them back, and
assumes familiarity with the public spec.

---

## 1. Overview

A lane shows what Moonraker holds. HelixScreen keeps no local copy of any lane
record: there is no cache file, no queue of writes waiting for a connection and
no migration of older formats. Each backend reads its lane records from
Moonraker's database, files them on the lane model as `Record` observations, and
writes a user's edit back as a whole record. What the last read returned is all
the app knows about a lane's record.

Records follow §5 of the Lane Status Surface RFC: every RFC key is present,
an unknown value is `null` rather than a placeholder, and keys only HelixScreen
reads carry the `helix_` prefix. OrcaSlicer 2.3.2 and later read the same namespace for
"Sync filaments from Printer", so a slot edit reaches the slicer with no extra
configuration. The flow is one-directional: OrcaSlicer never writes `lane_data`.

**Two-string material identity.** OrcaSlicer matches a lane to a preset by the
`material` string alone when a record has no `filament_id`, and a string outside
every material family resolves to the first compatible Generic preset, whatever
its material (wrong temperatures), not a near miss. So `to_lane_data_record()`
(`src/printer/filament_slot_override_store.cpp#to_lane_data_record`) emits
`material` as a slicer-matchable string from `filament::orca_match_type()`
(`src/printer/filament_variants.cpp#orca_match_type`): explicit
`orca_type_overrides` entry, then exact `orca_library_types` entry, then the base
polymer with the type's one filler (`PA12-CF` to `PA-CF`), then the
`extract_base_material()` base polymer. With no match it emits the type as stated
(`filament::lane_record_material()`), since Orca reads a lane with no material as
empty; `null` is left for no type, a placeholder and a type `orca_type_map` maps to
`""`. It writes
the precise identity (`ASA-GF`, `PLA Silk`) as `filament_type`.
`from_lane_data_record()` reads `filament_type` first and the legacy
`helix_material` after, so HelixScreen's own screen keeps the exact type even
though Orca sees the reduced `material`. The library-type set and override table
are generated into `assets/filaments.json` by `scripts/import_orca_filaments.py`
and pre-warmed on the main thread at startup (`filament::warm_orca_tables()`), so
the first lookup never parses the asset on a WebSocket background thread. See
[`FILAMENT_MANAGEMENT.md`](FILAMENT_MANAGEMENT.md) § "Two-string identity" for the
full resolution order.

**What OrcaSlicer reads.** Orca's `MoonrakerPrinterAgent` (2.3.2 through
2.5.2) reads `lane` (a string, 0-based tool index), `color`, `material`,
`bed_temp` and `nozzle_temp` per record; 2.5.0 and later also read a string
`filament_id` (the lane loop of `fetch_moonraker_filament_data` in
[MoonrakerPrinterAgent.cpp](https://github.com/SoftFever/OrcaSlicer/blob/v2.5.2/src/slic3r/Utils/MoonrakerPrinterAgent.cpp)). It never reads `vendor_name`. With a
`filament_id` it syncs the tray to that preset. Without one it takes the first
visible preset whose `filament_type` equals `material`, of whatever brand comes
first, then `map_filament_type_to_generic_id`, the family's
`Generic <family> @System` preset. The first-visible pick is how an uncataloged
Eryone ASA got Generic ABS's 105C bed on a U1 capped at 100C, so a record with
no product id carries its family's Generic id instead (§2). A printer profile on
Orca's `Snapmaker` agent
([SnapmakerPrinterAgent.cpp](https://github.com/SoftFever/OrcaSlicer/blob/v2.5.2/src/slic3r/Utils/SnapmakerPrinterAgent.cpp)) reads the firmware's
`print_task_config` object and never sees lane_data. The library-type table is
regenerated with `make regen-filaments ORCA_TAG=<tag>`, and a newer tag can add
types older Orca releases lack (2.5 adds `PLA Silk`, `PETG HF`, `PA6`, `PE-CF`,
`TPU-AMS`). Mapping a precise type onto one of those makes it match on the new
release and stop matching on the old ones, so `orca_type_overrides` targets only
types every supported Orca release carries.

---

## 2. The record

`to_lane_data_record(slot, override, style)` writes one record in the shape of the RFC's §5:

| Key | Value |
|-----|-------|
| `lss_version` | `"0.1"` (`kLaneDataLssVersion`) |
| `writer` | `"helixscreen"` (`kLaneDataWriter`) |
| `lane` | the 0-based slot index as a string (Orca drops a numeric lane) |
| `lane_name` | the outer key (`laneN` or `T<n>`, below); `"bypass"` on the bypass spool's record |
| `loaded` | whether the lane holds filament, or `null`. A user's edit writes what the slot reads; a lane that empties writes `false`; the U1 also follows its lane both ways (`FILAMENT_BACKEND_SNAPMAKER_U1.md`) |
| `color` | `"#RRGGBB"`, or `null` when `color_set` is false (pure black is a color) |
| `colors`, `color_mode` | a multi-color filament's list (`FilamentSlotOverride::multi_color_hexes`, two or more `#RRGGBB`) and `"gradient"` or `"coaxial"`; for one color `colors` is `null` and `color_mode` is `"solid"` only when the write knew the count (`colors_stated`: a user's edit, a mirror replacing a stale list), else `null`; both `null` with no color (`include/filament_color_mode.h`, `src/printer/filament_slot_override_store.cpp#to_lane_data_record`) |
| `helix_translucent` | `FilamentSlotOverride::translucent` beside a `color`, omitted while the record states none; read back with an 8-digit `color` below `FF` alpha as the other spelling (`docs/devel/COLOR_SWATCHES.md` § "Translucent filament") |
| `material`, `filament_type` | the Orca match string and the precise type |
| `vendor_name`, `name` | brand and product name |
| `spool_id`, `spoolman_filament_id`, `filament_id` | numbers or `null`; `filament_id` is the linked spool's Orca id, else one the catalog records for the picked product or, with none picked, for the one the brand and name spell out (`FilamentCatalog::orca_id_for_name`), else the material family's Generic preset (`FilamentCatalog::generic_orca_id_for`: the bundled `Generic <type>` product, else `Generic <orca_match_type>`), else `null`; `helix_filament_id_source` says `"spoolman"` or `"generic"` for the first and third |
| `spool` | `{"tracker": "local", "id": "<number>"}` when the lane is linked to a spool of the printer's own registry (§7 "Registry spools"), with `spool_id` `null`; omitted otherwise. Read only in that shape, and only when the record states no `spool_id` (`src/printer/local_spool_ref.cpp#parse_local_ref`) |
| `bed_temp`, `nozzle_temp` | numbers resolved from the material at write time, or `null` |
| `remaining_weight_g`, `total_weight_g` | numbers or `null` |
| `pressure_advance`, `pressure_advance_source`, `pressure_advance_nozzle_mm` | the lane's linear K (seconds, 4 decimals, `null` when unset or outside 0 to 2), where it came from (`spoolman`, `calibration`, `tag`, `user`) and the nozzle it was found with (mm, `null` = unknown, the K applies). Spool identity: Clear Spool, a spool link change and the insert rule drop all three. On AFC, Happy Hare and IFS-with-writer the extras namespace keeps them, since no firmware holds them |
| `scan_time` | `null` |
| `helix_color_name`, `helix_catalog_id`, `helix_product_name`, `helix_spoolman_vendor_id`, `helix_fingerprint`, `helix_filament_id_source` | HelixScreen's own keys, omitted when empty |
| `helix_firmware_copy` | `true` on a copy of the firmware's reading (`FilamentSlotOverride::firmware_copy`, §5 "Firmware copies"); omitted otherwise |
| `helix_cleared_over` | `{"filament_type", "color": "#RRGGBB"}`: the lane was cleared while firmware with no "nothing set" value stated this pair, and reads unset while it still does (`FilamentSlotOverride::cleared_over`); omitted otherwise |

`from_lane_data_record()` reads the RFC spellings first and the legacy ones
(`vendor`, `spool_name`, `helix_material`, `helix_spoolman_filament_id`, a numeric `lane`) after, so a record
written by an older HelixScreen, AFC, Happy Hare or Mainsail still reads. A
stored color name made only of `describe_color()`'s own words ("Dark Gray",
"Light Soft Blue", each with or without a "Translucent" prefix; "Clear" is kept:
`helix::is_derived_color_name`) is dropped on read, because
it caches the hex under whatever naming wrote it; the display derives it
afresh and the next write omits it. A product's name ("Galaxy Black") stays. A
record with no valid `lane` field does not parse, and costs its slot only.

### Outer key style

The outer Moonraker DB key is not always `laneN`. `format_lane_key()` picks
between two shapes with different bases, and the store's style comes from
`lane_key_style_for(AmsType)` (`include/filament_slot_override_store.h#lane_key_style_for`):

| Style | Key | Base | Used by |
|-------|-----|------|---------|
| `LaneKeyStyle::Lane` | `laneN` | 1-based (`lane1` is slot 0) | every filament-switching system: AFC, Happy Hare, ACE, CFS, IFS, QIDI, OpenAMS |
| `LaneKeyStyle::Tool` | `T<n>` | 0-based (`T0` is slot 0) | tool changers: Snapmaker, generic `TOOL_CHANGER`, INDX |

The inner `lane` field is 0-based in both, so the offset between the outer key
and the inner field is deliberate for `laneN` and absent for `T<n>`. Records are
matched to slots by the inner `lane` field, never the key (the RFC's Part B S3):
`parse_namespace_document()` (`src/printer/filament_slot_override_store.cpp#parse_namespace_document`)
parses a whole namespace, and when two records name one slot the one under the
store's canonical key wins. A save or clear goes to the key the slot's record was read under, and
to the canonical key only for a slot without one: a tag reader that writes `lane4` on a tool changer
keeps one record per slot, where a second one under `T3` would outrank its later scans. Non-object siblings (an AD5X `seated` scalar an older build wrote) are
skipped.

---

## 3. The store

| File | Role |
|------|------|
| `include/filament_slot_override.h` | `FilamentSlotOverride`, one record's fields, and `user_override_from_slot_info()` / `stage_user_override()`, which turn an edited `SlotInfo` into the record to write |
| `include/filament_slot_override_store.h` | `FilamentSlotOverrideStore`, the wire shape (`to_lane_data_record`, `from_lane_data_record`, `extras_only`, `parse_namespace_document`), the shared persist tail and the fingerprint tracker |
| `src/printer/filament_slot_override_store.cpp` | the implementation |
| `include/ams_subscription_backend.h` | `open_lane_record_store()`, `refresh_lane_records()` and the persist helpers every backend calls |

`FilamentSlotOverrideStore` (`include/filament_slot_override_store.h#FilamentSlotOverrideStore`)
reads and writes one backend's records:

| Method | Purpose |
|--------|---------|
| `reload_async(cb, on_failure)` | One `server.database.get_item` for the whole namespace. `cb` receives the parsed records (narrowed by `extras_only()` on an extras namespace); a namespace nothing has written yet is an empty read. A failed read calls `on_failure`. Callbacks capture nothing of the store |
| `adopt_read(records)` | Remember each slot's `writer` from the last read, for the writer rule. Main thread |
| `save_async(slot, record, cb)` / `clear_async(slot, cb)` | Write or delete one slot's record. Refused with an error under the writer rule. On success the store calls the owner's `set_on_written()` callback, which re-reads |
| `save_key_async` / `clear_key_async` / `load_key_async` | HelixScreen's own plain values, in the `helix-screen` namespace rather than among the lane records (whose every value OrcaSlicer reads as a record): the CFS bypass declaration (`cfs_bypass_declared`) |
| `save_seated_slot_async` / `clear_seated_slot_async` / `load_seated_slot_blocking` | AD5X IFS's seated lane (`<backend>_seated` through the key calls above): the 0-based lane loaded to the toolhead; a `seated` scalar left in `lane_data` moves there on load |

**The writer rule** (the RFC's Part B S2). A record whose `writer` names another producer
is never overwritten or deleted: `writer_refusal()` checks the writer the last
read saw for that slot, and `save_async` / `clear_async` answer an error instead
of sending. A record with no `writer` is legacy and replaceable.
`written_by_another_producer()` is the same test on a wire record.

Each backend owns one store, keyed by its `backend_id`:

| Backend | `backend_id` | Namespace |
|---------|--------------|-----------|
| `AmsBackendAd5xIfs` | `ifs` | `lane_data`; `helix-screen-ifs-overrides` (extras) where the firmware writes `lane_data` (`helix::lane_writer`) |
| `AmsBackendSnapmaker` (and `AmsBackendMultiAce`) | `snapmaker` | `lane_data` |
| `AmsBackendAce` | `ace` | `lane_data`; `helix-screen-ace-overrides` (extras) while the ACEPRO driver writes `lane_data` |
| `AmsBackendCfs` | `cfs` | `lane_data` |
| `AmsBackendQidi` | `qidi` | `lane_data` |
| `AmsBackendToolChanger` (and `AmsBackendIndx`) | `toolchanger` | `lane_data` |
| `AmsBackendOpenAms` | `openams` | `lane_data` |
| `AmsBackendAfc` | `afc` | `helix-screen-afc-overrides` (extras) |
| `AmsBackendHappyHare` | `happyhare` | `helix-screen-hh-overrides` (extras) |

### Extras namespaces: AFC and Happy Hare

AFC and Happy Hare own `lane_data`: their Klipper plugins write it themselves (AFC
wipes the whole namespace at the start of every PREP and refills it a lane at a
time), so HelixScreen never writes there on those printers and keeps its own
values in a private namespace (`kOverrideNamespace`, prestonbrown/helixscreen#1158).
A store on any namespace other than `lane_data` holds extras only
(`holds_extras_only()`): `extras_only()` (`src/printer/filament_slot_override_store.cpp#extras_only`)
keeps what the firmware cannot hold, which is brand, name, color name, catalog
pick, pressure advance, total weight and a registry spool's link, plus HelixScreen's
bookkeeping. `ExtrasFields` narrows or widens that per firmware: Happy Hare's gate map holds the
name, the brand on v4 and both weights from 4.2. A spool id, material or
color in an extras record is ignored on read and never written, because the
firmware's value is the lane's: AFC and Happy Hare state those through their own
status, filed as `Firmware`.

**AFC's records belong to a lane's name.** The slot an AFC lane has depends on the units
present, so a number would hand its record to another lane after a restart with a unit more or
less. `FilamentSlotOverrideStore::name_lanes()` tells the store which lane is which slot
(`NamedLanes`), and from then on:

- a lane's record is under `name:<lane>` (a dot in the name is written `%2E`), and the bypass
  record under `bypass`, at `kNamedBypassIndex` in memory;
- a record whose lane has no slot is not shown, written or deleted;
- the inner `lane` is only the number the slot had at the last write, for an older HelixScreen,
  which goes by it.

Records under a number (`lane<n+1>`), which older versions wrote, move once AFC's unit list is
complete: record n belongs to the lane at slot n of that first numbering. The copy under the
name is written first and the old one deleted after it lands. A move cut short leaves two equal
records, which the next read recognizes and finishes. A number no slot has stays where it is. A
numbered record written later than the named one (`scan_time`) is an older version's edit after
a downgrade, and wins.

AD5X IFS takes the same model on a firmware that writes `lane_data` itself (Kiln OS
from plugin API 1.12; `include/firmware_lane_writer.h`): its private store keeps
brand and name too, as a fallback for text the edit command cannot carry, and the
firmware's `ifs_materials` status gives the spool id, brand and name as `Firmware`
(`FILAMENT_BACKEND_AD5X_IFS.md`).

ACE takes it while the ACEPRO driver's lane sync is on. That driver holds no spool
link, so `ExtrasFields::spoolman_link` keeps it in the record; it is off for the
others, whose firmware states the link itself. The sync can be switched, so the
records move between the two namespaces with it: `bring_lane_records()`
(`src/printer/lane_record_home.cpp#bring_lane_records`) runs before the store opens.

- The key `ace_lane_records` in `helix-screen` names the namespace that holds the
  records; no key means `lane_data`. It names a namespace only after every record is
  written there, so a move cut short is done again whole. While a move into the
  private namespace runs it reads `moving`: either place may hold the only good copy.
- Only records HelixScreen wrote move. Where both places hold one of ours for a
  slot, the later `scan_time` wins.
- Once the key says `lane_data`, the private copies are deleted, so a slot cleared
  there does not get its old spool back at the next move. A copy left by a failed
  delete goes the next time the store opens on `lane_data`, or before the next move out of it. A record whose slot
  another writer holds in `lane_data` stays private.
- Going back to `lane_data`, a record takes the type and color of the one standing
  there, ACEPRO's last.
- What HelixScreen last read before Klipper left ready fills in for records the
  driver writes over at its next start.

---

## 4. Reading: `refresh_lane_records()`

`AmsSubscriptionBackend::refresh_lane_records()`
(`src/printer/ams_subscription_backend.cpp#refresh_lane_records`) is the one read
path. It runs:

- at connect: `open_lane_record_store()` (`src/printer/ams_subscription_backend.cpp#open_lane_record_store`)
  builds the store from a backend's `on_started()` and reads at once;
- after each write of ours: the store's `set_on_written()` callback defers a
  refresh, so the lane shows the echo;
- every `kLaneRecordPollPeriod` (10 s): Moonraker sends no database-change
  notification, so a record another client rewrote shows on the next poll. The
  timer is an `LvglTimerGuard` (`lane_record_poll_`) created in `start()` and reset
  in `stop()` and the destructor; the poll first withdraws expired Pending edits
  (`poll_lane_records()`), then refreshes;
- on a user resync (`request_resync()`), a Klipper restart, and from a backend
  whose parse saw a lane restated (`schedule_lane_refresh()`, safe from any thread).

One database get per refresh. A read already in flight takes the request with it,
and one more read follows when it lands (`refresh_in_flight_` / `refresh_again_`).
The reply is deferred to the main thread through the backend's lifetime token.

`adopt_lane_records()` (`src/printer/ams_subscription_backend.cpp#adopt_lane_records`)
then, under `mutex_`, hands the read to the store (`adopt_read()`), replaces
`overrides_`, and calls `on_lane_records_read_locked()`, the hook for a backend
that keeps state derived from the records (CFS, Snapmaker and QIDI seed their
fingerprint baselines there). Outside the lock it files every record whole as its
lane's `Record` observation (`record_observation()`, `src/printer/lane_translation.cpp#record_observation`),
drops the `Record` of a slot whose record vanished, and repaints every slot and
emits `EVENT_STATE_CHANGED` when the records changed since the last read, a
Pending edit was echoed, or this is the store's first read (sources filed before
it, such as a Spoolman fetch, were never painted). A read for a store a reconnect
has since replaced is dropped. The bypass spool's record (below) is not a slot's
record: the primary backend (index 0) files it on the bypass lane instead.

A failed read is logged at debug and changes nothing; the next poll retries.

### The bypass spool's record

The bypass (external) spool is a lane record like any other, told apart by
`lane_name: "bypass"` rather than by its index (`helix_external: true` on a
1.1 beta record reads the same way). There is no other store: no settings key,
no in-memory copy.

- **Where it lives.** The primary backend holds it when it answers
  `AmsBackend::holds_bypass_record()` (every `AmsSubscriptionBackend`): in its
  own lane-record store at `bypass_lane_index_locked()`, one past its lanes by
  default (CFS: the Fork's external slot, or 16 on stock firmware). On AFC and
  Happy Hare that store is the extras namespace, so HelixScreen still never
  writes `lane_data` there; `extras_only()` keeps a bypass record whole, since
  no firmware holds the bypass spool. With no such backend (no filament system,
  or the mock), AmsState keeps it in `lane_data` at lane 0 (`lane1`) and reads
  it itself: at connect, after each write, and every 10 seconds.
- **Reading.** Either read path files the record as the `Record` source on
  `kBypassLaneId` (`file_bypass_record()`).
  `AmsState::raw_external_spool_info()` is that record with any pending edit
  laid over it; `get_external_spool_info()` adds the Spoolman details and the
  meter, which rank above the record's weights.
- **Writing.** `AmsState::set_external_spool_info()` files the edit as the
  bypass lane's Pending source and writes the whole record
  (`external_lane_record()`); the read that follows echoes it, and a failed
  write withdraws it. `AmsSubscriptionBackend::publish_external_spool_lane()`
  is the one writer on the backend side: it deletes a record of ours left at an
  earlier index and never overwrites a slot's record at the index.
- **Never a lane.** AmsState's key `lane1` is also the name of a real lane on
  AFC, which names lanes from 0. Every reader of a lane namespace asks
  `is_bypass_record()` (`include/filament_slot_override_store.h#is_bypass_record`)
  before matching a record to a lane: the shared store parse and AFC's own
  `lane_data` read (`src/printer/afc_status_parse.cpp#parse_lane_data`).
- **Moving with its holder.** A backend that keeps its records in an extras
  namespace (`AmsBackend::lane_records_private()`) cannot see AmsState's
  `lane_data` copy, so the record moves when that holder arrives. A holder that
  reads `lane_data` already reads AmsState's record as its own, and nothing
  moves. `AmsState::hand_bypass_record_to_holder()` runs after every sync and on
  AmsState's poll, once the new holder has read its lane records. A holder with
  a bypass record of its own keeps it: AmsState never writes over it, and its
  own copy goes as stale. A holder with none gets AmsState's record. Until the
  holder's own read shows it (`same_bypass_spool()`), `bypass_record()` answers
  with the carried record and files it, so the bypass spool never blanks, and it
  is published again once per holder read (`lane_record_reads()`): a refused or
  failed write retries. AmsState's copy goes once the holder shows the record,
  after a fresh read confirms the key still holds it. A write through
  `write_bypass_record()` ends a pending move: the carried record is dropped and
  never published after the user's edit.
- **Back from a departed holder.** When discovery finds no filament system,
  `AmsState::reclaim_orphaned_bypass_record()` reads the private namespaces
  (`AmsBackend::private_lane_record_namespaces()`, a column of `kBackendRows`)
  with a plain database read, once per connection. If its own store holds none,
  the first bypass record found is copied through `write_bypass_record()`, so a
  poll already out cannot file over it. The private copy is never deleted: AFC
  wipes `lane_data` at every Klipper boot, and that copy is what survives when
  the system returns. Bypass reads key on a per-connection generation, so a
  reply from an earlier connection is never filed.

### Editing waits for the first read

`AmsBackend::lane_records_ready()` (`include/ams_backend.h#AmsBackend/lane_records_ready`)
is false on a subscription backend from the moment its store opens until the
first read lands; a failed read leaves it false. A backend that never opened a
store is always ready. An edit made before the read would overwrite records nobody
has seen, and nothing is held to send later, so editing waits:

- `AmsState` publishes `ams_lane_records_ready` (`get_ams_lane_records_ready_subject()`),
  1 once every backend is ready over a live connection, from each
  `sync_from_backend()` and on the connection-lost edge.
- The context menu's **Edit Spool** button binds its disabled state to it
  (`ui_xml/ams_context_menu.xml`), and both the menu and the spool editor show an
  inline "Loading lane details…" line while it is 0.
- The empty page's Same Filament, New Spool is disabled by a `bind_state_if` cond in
  `ui_xml/ams_edit_overlay.xml` over the ready subject and a save in flight. It is a
  view-time `cond` because both subjects come from `init_subjects()`, after the component
  registers (`docs/devel/LVGL9_XML_GUIDE.md` § "Which phase registers the subject"). Save
  binds only the editor's own gates (`ams_edit_save_ready`, `ams_edit_save_state`); before
  the first read the commit below refuses it.
- `AmsState::commit_slot_edit()` (`src/printer/ams_state.cpp#commit_slot_edit`)
  refuses an edit that reaches it another way: with no printer connection it
  answers `AmsErrorHelper::not_connected()`, and before the read a
  `NOT_CONNECTED` error saying the lane details are still loading.

---

## 5. Writing: Pending edits

`AmsBackend::commit_user_edit()` (`src/printer/ams_backend.cpp#commit_user_edit`)
is every editor's commit. It files the edit on the lane as `Pending`
(`file_pending()`, `include/lane_source_store.h#file_pending`) before
`apply_user_edit()` writes it, so the lane shows the edit at once.

`AmsEngineBackend::apply_user_edit()` (`src/printer/ams_engine_backend.cpp#apply_user_edit`)
is the one implementation. The backend's `plan_edit_locked()` answers with an `EditPlan`
(`include/ams_lane_plan.h`): a refusal, or the firmware command (empty when nothing in the
machine holds the edit) and whether it goes on the lane record.

- No command: the record is staged (`stage_user_override()`) and saved at once.
- A command: the record is staged, but its save waits for the printer's answer
  (`hold_record_save_locked()`, `answer_record_save()`).
- The printer refuses, or the command cannot be sent: `undo_edit()` withdraws the Pending edit
  and puts the slot and the record back as they were, keeping anything that changed since.
- No answer: Klipper may still run it, so the edit stays and the record is saved.

`user_edit_observation()` (`src/printer/lane_translation.cpp#user_edit_observation`)
builds the Pending observation from the two editor snapshots: only fields the
edit moved are engaged, so values seeded into the editor from firmware are not
restated (#965). `spoolman_id` is engaged exactly when the binding changed. On a
Spoolman-linked lane the spool's own identity is not the person's to move
(`keep_spool_owned_identity()`); a changed binding first drops what described the
previous spool (`drop_previous_spool_declarations()`).

A Pending value is withdrawn by whichever comes first:

| Event | Where |
|-------|-------|
| **Echo.** A `Firmware` or `Record` reading states the same value | `ingest()` strips the echoed fields (`strip_echoed_fields()`, `include/lane_source_store.h#strip_echoed_fields`). Weights compare within 0.1 g, colors on their RGB. A cleared Pending field is echoed by a `Record` that leaves the field unset, since a record states "none" as `null`; firmware silent on a field is no echo, because most firmware never holds it. A `Metered` reading answers nothing, except where its producer knows it is the firmware's own word and hands it to `echo_pending()` (`include/lane_source_store.h#echo_pending`): AFC does that with its lane `weight`, which `SET_WEIGHT` writes |
| **Write failure.** The record write fails, or the firmware refuses the command | `save_override_async()` withdraws the lane's Pending and logs at warn; `undo_edit()` does for a refused command, on every engine backend. No toast: the spool editor, which waits on the lane (`await_pending()`), stays open with "Not saved: <reason>." under Save and keeps the user's values. The store's `set_on_write_failed()` hook repaints the lane |
| **Refusal.** `apply_user_edit()` fails outright | `commit_user_edit()` withdraws at once and returns the error; a partially applied edit keeps what reached firmware |
| **Timeout.** Neither echo nor failure within `kPendingWriteTimeout` (30 s) | `expire_pending()`, run by the poll and lazily on read, withdraws it with a warn log; the lane shows what Moonraker holds. No popup |

**Clears.** A cleared text field or zeroed id travels engaged-empty, and filing it
withdraws the field's earlier Pending value instead of standing as an empty one:
the clear hands the field back to what Moonraker holds at once
(prestonbrown/helixscreen#1661). Two clears stay engaged: an unlink
(`spoolman_id` 0), which must displace the link Moonraker still holds until the
write lands, and a color name cleared beside a new color, which must displace a
name describing the old color. An edit that only clears leaves an empty Pending record: it
shows nothing, but stands for the write, so a waiter still hears the outcome.
Only a `Record` reading (the read after the write) answers it; firmware frames
arrive whether or not the write landed.

**Offline.** An edit while disconnected is refused before anything is filed
(§4). A write that fails is reported through the log and the lane falls back; it
is never queued.

### Firmware copies

A backend whose `publishes_firmware_copies()` is true (ACE, QIDI Box) also publishes the lanes
nobody edited, so OrcaSlicer sees them. `helix_firmware_copy` under HelixScreen's own
`writer` marks such a record (`is_firmware_copy()`), and
`parse_namespace_document()`, which every reader of the namespace goes through, keeps
marked records out of what it returns: they reach no override map, no `Record` source
and no swap rule. They come back apart, as `FirmwareCopies`.

`sync_firmware_copies()`
(`src/printer/ams_subscription_backend.cpp#sync_firmware_copies`)
runs on the read that follows each 10-second poll, never on a write's own re-read, so a
failing write is tried once a poll. It compares what the firmware last stated
(`firmware_identity_locked()`: the lane's `Firmware` source lacks what a record outranks) with the copy just read, by type and color only: the derived ids and temperatures can differ
between two HelixScreen versions, which would then rewrite each other's copy. A lane
with a record, a Pending edit or a firmware edit out is skipped (HelixScreen's own
record that states nothing, left by an eject, does not count: `is_blank_own_record()`), and so is one whose
presence is unknown.

### The shared persist tail

| Helper | Use |
|--------|-----|
| `save_override_async(store, slot, record, tag, noun, lane)` | Save, and on failure withdraw `lane`'s Pending |
| `persist_staged_override(...)` | Snapshot `overrides_[slot]` under the backend mutex and save it |
| `AmsSubscriptionBackend::persist_override(slot, noun)` | The same from a backend, taking `mutex_` |
| `AmsSubscriptionBackend::persist_user_record_locked(slot, info[, material])` | Stage an edited `SlotInfo` as the slot's record and save it |
| `persist_override_weight()` | Put a metered weight on the record |
| `persist_override_external_identity()` | Amend a linked slot's record with what Spoolman now states (color only when the record has none) |
| `mirror_firmware_to_lane_data(..., MirrorPolicy)` | Mirror firmware-detected color and material into the record on backends whose firmware does not publish `lane_data` (IFS, Snapmaker and tool changers whose firmware states a head's filament `OverwriteAlways`, through `mirror_firmware_identity_locked()`; CFS `FillUnsetOnly`) |
| `clear_persisted_override()` | Erase a slot's record in memory and on the printer |

**Color lists across sources.** A firmware mirror names a color, never how many the spool has, so
its record writes `color_mode: null` and leaves a tag's or Spoolman's list standing. A mirror that
changes the record's color replaces a list the record held (another color is another filament)
and states one color. On read, `resolve()` (`src/printer/lane_resolver.cpp#resolve`) keeps the
strongest source's list unless a stronger source names a color other than the one the list's own
source stated beside it; a source naming the same color (a backend that snaps a pick to its
palette states that color in both places) keeps the list.

---

## 6. Per-backend integration

The parse hook is where a frame's readings are filed and the resolved lane is laid back on the
slot, through the engine's `paint_lane_locked()` or `overlay_lane_locked()`
(`src/printer/ams_engine_backend.cpp#paint_lane_locked`), which call `apply_resolved_lane()`.

| Backend | Parse hook | Hardware-event signal | Record-only fields |
|---------|------------|-----------------------|--------------------|
| `AmsBackendAd5xIfs` | `update_slot_from_state` | `Adventurer5M.json` color or type change on a present lane (`check_external_color_change`, `check_external_type_change`) runs the mirror | brand, spool name, Spoolman ids, weights, color name |
| `AmsBackendSnapmaker` | `converge_lanes_locked` | `filament_detect.info[ch].CARD_UID`, canonicalized | spool name, Spoolman ids, remaining weight |
| `AmsBackendMultiAce` | `rebuild_units_locked` per-bay loop | heads: the base's `CARD_UID` path; bays: the engine table's uid, else material plus color, through the same tracker | spool name, Spoolman ids, remaining weight |
| `AmsBackendAce` | `apply_slot_delta_locked`, once per slot of `parse_ace_object` | an insert whose tag reading is another spool's (`judge_insert_locked`); an insert with nothing to compare keeps the record and asks "same spool?" | brand, spool name, Spoolman ids, weights, color name |
| `AmsBackendCfs` | `converge_box_lanes_locked` | composite `material_type\|color_value` fingerprint | spool name, Spoolman ids, remaining weight |
| `AmsBackendQidi` | `parse_save_variables` | the slot's saved ids, as a fingerprint (`check_hardware_event_clear`) | spool name, Spoolman ids, weights, color name |
| `AmsBackendOpenAms` | `parse_snapshot_locked` | none | every field, without `[openams_spoolman]` |
| `AmsBackendToolChanger` | `paint_lanes_locked` | none (below) | every field, unless the firmware states a head's material and color |
| `AmsBackendIndx` | `ingest_tool_records_locked` | none | brand, spool name, weights, color name |
| `AmsBackendAfc` | `apply_lane_status`, `apply_lane_data` | AFC's own firmware clears | brand, name, color name, catalog pick, total weight (extras) |
| `AmsBackendHappyHare` | `converge_mmu_locked` | the gate's spool id moving drops the departed spool's weights (`retire_departed_weights_locked()`); the frame's repaint drops its record-only fields | brand, name, color name, catalog pick, total weight (extras) |

"Record-only fields" are the fields a user can edit on that backend but the
firmware never supplies: they come from the `Record`, a Pending edit or Spoolman,
never from firmware.

### Tool Changer is the odd one out

Every other backend has something the machine reports. klipper-toolchanger does not:

- **The record is the sole source of filament identity.** `parse_tool_state()`
  reads `mounted` and `active` and nothing else, so every identity field comes
  from the record. The exception is changer firmware that keeps a material and color
  per head (`helix::toolchanger_addon::MaterialReading`): `file_head_statement_locked()`
  files those as `Firmware`, and the record copies them after each read.
- **There is no hardware-event clearing.** Nothing on a tool changer can tell
  that a user swapped a spool: no RFID, no presence transition, no color reading.
  Inventing a clear signal would throw away user data on an event that does not
  mean what it would have to mean. The user's Clear Spool drops the record, the
  only record there is.
- **`initialize_tools()`** resets every slot to `kAmsDefaultSlotColor` with the
  tool name as a placeholder `spool_name` on every `set_discovered_tools()`, so it
  ends by laying the resolved lane back on (`paint_lanes_locked()`), and the store's
  first read repaints every slot.
- **`T<n>` outer keys** are shared with Mainsail #2510's records rather than
  duplicating them.

---

## 7. Tag readings

A backend with a tag reader (an RFID chip, or an inline color scanner) answers
`AmsBackend::tag_reading(slot)` with what the tag reported for the spool now in the
slot, as a `helix::ams::TagReading` (`include/ams_tag_reading.h`): material, brand,
product, color with any multi-color, nozzle min/max, bed temperature and total
weight, each optional. Every other backend answers `nullopt`. The reading is the
tag's own, kept while a user's edit overrides it.

`AmsBackend::tag_provenance(slot)` compares `get_slot_info()` against the reading:
a field is from the tag when the tag states it and the slot shows that value (text
case-insensitive; color needs the multi-color to match too).
`helix::ams::reset_to_tag(slot, reading)` is the edit that restores it, which also
clears the color name and a catalog pick the tag's identity no longer matches.

| Backend | Reading | How it is kept |
|---|---|---|
| Snapmaker U1 | `filament_detect.info` with a real `CARD_UID` | the firmware keeps it (edits go to `print_task_config`) |
| CFS | the box's latched record plus the catalog temps for its code; a Spoolman id from the stock record's serial | `keep_tag_reading()`; the id is re-read each frame |
| QIDI Box | the saved RFID ids resolved through the Box tables, plus the profile temps | `keep_tag_reading()` |
| ACE | a frame whose `rfid` says identified | per bay, until a read finds no tag or the bay empties |
| AFC (ACE, CFS units) | the unit's tag on the lane | the firmware keeps it |

`helix::ams::keep_tag_reading()` (`src/printer/ams_tag_reading.cpp#keep_tag_reading`)
keeps what one frame of a box's tag reader states as that slot's reading, with
the nozzle range the backend's tables give the material; the slot's reading is
erased when the frame states nothing. A value typed on the printer's own screen
is indistinguishable from a tag read.

A user override survives the tag reader's next poll through the lane resolve: a
Pending edit outranks `Firmware`, and once echoed the edit is what firmware or the
record states. A tag's multi-color is not filed as a `Firmware` reading,
so a backend lays it onto the slot only while the lane has no color of its own,
and `SlotInfo::assign_filament_fields` carries it through an edit.

### Lane Status Surface tag readers

A tag reader on a Lane Status Surface printer reports only a tag's identity, per
lane, under `tags`: in `lane_status` from the producer, or in a `lane_tags <name>` object from a
reader that is not the producer (lane-status-spec SPEC.md §2.4). Every filament
system subscribes each `lane_tags <name>` object on the object list
(`AmsBackend::required_status_objects`), and `AmsSubscriptionBackend` folds every
frame into a `helix::lane_tags::Board` (`include/lane_tags.h`) before the
backend's own parse. `AmsBackend::lane_tag(slot)` answers with the lane's
`LaneTag` (`present`, `uid`), looked up by the name the backend's
`tag_lane_name()` gives the lane: `lane_name()` by default, AFC's config name on
AFC. A backend whose lanes have no name answers nullopt. Where several sources
report one lane, the first by name with a tag present answers, else the first
that reports it.

### Registry spools

On a printer without Spoolman, lanetag-klipper can keep the spools itself
(`local_spools`, SPEC.md §6.2), and a lane can be linked to one of them.
`SlotInfo::local_spool_id` holds that link beside `spoolman_id`; a lane has one or
the other, and `set_spool_link()` (`include/linked_spool.h`) is the one place that
writes them. Code that asks "does a tracker hold this lane's spool?" calls
`has_tracked_spool()`; only code that talks to Spoolman reads `spoolman_id`. A
local id never goes to Spoolman or to firmware.

- **What the lane shows.** The registry's record files as the same source a Spoolman
  record does (`ObservationSource::Spoolman`, through
  `SpoolmanManager::show_spool_on_slot()`), so it ranks and persists the same way.
  The registry's owner does the deducting; HelixScreen's meter skips a linked lane.
- **Who keeps them in step.** `LocalSpoolLinks` (`src/spoolman/local_spool_links.cpp`)
  follows each list read: a changed record repaints its lane, and a full list without
  the spool drops the link and leaves the description, if that list was asked for after
  the link was first seen: an older one may predate the spool, so the link stays and the
  list is read again. An inactive registry, a failed read or a list with no spools in it
  drops nothing. A `meta.revision` that goes down means a restored registry, read whole.
- **What the owner hears.** Each link or unlink not made by the registry goes out as
  `spool_lane`, and a weight typed on a lane as `spool_set`. A refused `spool_lane`
  goes again on the registry's next change, if the lane still holds that spool. One not
  yet heard survives a reconnect to the same printer, and never reaches another.
- **AFC, Happy Hare and AD5X IFS on a firmware that writes `lane_data`.** The
  firmware's record cannot hold the link, so it lives in the extras record and in the
  registry's `lanes` map. A change in that map moves the lane's link, which is also how
  a lane gets it back after a restart. A link change the backend refuses for good is asked
  of it once; one refused because it is busy or not connected goes again.
- **After a copy to Spoolman.** `LocalSpoolExport` (`src/spoolman/local_spool_export.cpp`)
  points each lane still on a copied spool at the Spoolman spool it became, whoever started
  the copy and however far it got. It reads the registry when its revision moves or a copy
  ends, and the session's tick repeats only a read that failed or a lane not ready.
- **Scans.** A pick for a tag with no spool sends `create_spool` first, so every scanned
  spool is remembered, and a known tag's spool is linked with the weight the registry
  has, not the tag's. If that fails the tag's own data goes on the lane.

The ESP32 build leaves the registry out (`app_srcs_excluded.txt`): a scan there puts the
tag's data on the lane, and a `local` link in a lane record is kept.

### Tag pairings

A tag whose contents name no spool can still be paired with one (#1861). The
store is `helix::ams::ISpoolTagPairings` (`include/spool_tag_pairings.h`);
`AmsState::set_moonraker_api()` sets the app's, from
`helix::ams::make_spool_tag_pairings()`. It reads Spoolman's version
(`GET /v1/info`, one read shared by every call waiting on it) to pick where
pairings live:

| Spoolman | Pairings live in | Pair | Look up |
|---|---|---|---|
| 0.27.0 and later | Spoolman's tag table, shared by every printer and tool on that Spoolman | unlink the UID from any spool holding it, then `POST /v1/spool/{id}/tag` | `GET /v1/spool?tag=<uid>`, then the database below; a pairing found there moves into the table |
| older | Moonraker's database, namespace `helix-screen-spool-tags`, key the UID, value `{"spool_id": <id>}` | `server.database.post_item` | `server.database.get_item` |
| empty, or not a version number | the database, for this call; the next call reads the version again | | |

A UID is normalized the way Spoolman stores it
(`helix::spoolman_tags::normalize_uid()`, `include/spoolman_tag_uid.h`: no
separators, no `0x`, upper case, hex only), so a database key moves to the tag
table unchanged. Spoolman answers an unlink with 204 and no body, which
Moonraker's proxy reports as an error, so an unlink error is checked against
the table. A link Spoolman refuses with 409 (the tag belongs to a filament) is
`PairResult::Conflict`: the pick stays and the UID reads as unpaired.

The policy is `helix::ams::SpoolTagPairingTracker`
(`include/tag_spool_pairing.h`), driven from `AmsState::sync_tag_pairing` on every
frame `sync_tag_spool_link` reads, while Spoolman is available:

| Event | Effect |
|---|---|
| a tag present on an occupied lane, UID not looked up | look it up once; an unanswered lookup is retried after `kLookupRetryFrames` frames |
| the UID's first answer on this insert | the lane's resolved spool until the UID changes or the lane empties; AmsState hands it to `TagSpoolLinkTracker` as the tag's spool id, so a paired tag links on an insert under the rules above |
| the user links the lane to a spool in HelixScreen (`SlotEditOrigin::User`) while the tag is seated | pair the UID with that spool, replacing its pairing; the lane's resolved spool does not move, so the pick stands |
| the pairing write fails | the pick stays; the UID is looked up again later |
| a link from anywhere else (Spoolman's active spool, an import, a tag, the firmware, another client) | never a pairing |
| the lane's reader serves several lanes (`LaneTag::shared_reader`) | no UID is read: nothing is linked or paired |
| the tag names its spool itself (`TagReading::spoolman_id`) | no UID is read and nothing is paired |

### Tag-declared Spoolman links

Some tags name a Spoolman spool. `TagReading::spoolman_id` carries it, and only a
backend's own decoder fills it: each tag format has values that name no spool (a
CFS stock tag's factory serial `000001`, a blank), and the decoder drops them, so a
set id is always one to look up. It is a binding, not a property the slot shows,
so provenance and `reset_to_tag()` ignore it. `ISpoolmanTagLinks::tags_name_spoolman_spools()`
says whether a backend's tags can carry one; it gates the setting's row and
nothing else.

The policy lives in `helix::ams::TagSpoolLinkTracker` (`include/tag_spool_link.h`),
a pure per-lane tracker driven by `AmsState::sync_tag_spool_link` on every
primary-backend sync. It acts on transitions of the id, never on a frame that
repeats it:

| Frame | Effect |
|---|---|
| lane reads empty | forget the lane's tag: whatever is seated next is a new insert |
| occupied, no id (unread, untagged, a default serial) | nothing |
| first id this session | link only a lane linked to nothing, so a link made before a restart stands; a spool Spoolman does not have is logged, not toasted |
| same id as last seen | nothing, so a spool picked while that tag stays seated is kept |
| a different id, or an id after empty | link the lane to it |

A wanted link waits across frames while Spoolman is unreachable and is dropped
when the tag changes or the lane empties. When Spoolman is available AmsState
looks the spool up (`get_spoolman_spool`, completion deferred to the main thread
through `async_lifetime_`), re-checks that the lane still wants it, and links
through `AmsState::link_spool_to_slot`, the same commit a QR scan uses. A spool
Spoolman does not have gets one warning toast. A lookup that gets no answer is
retried after `TagSpoolLinkTracker::kLookupRetryFrames` frames. The per-printer
setting `ams/tag_links_spoolman` (default on) settles every want without a lookup,
so turning it on never links a spool already seated.

The tracker lives for the session, so a restart cannot tell a spool that sat in
the lane from one put in while HelixScreen was off, and the first frame only links
a lane linked to nothing. A lane in an absent unit (`AmsSystemInfo::slot_absent()`)
is skipped: a box dropping off the bus is not a removal.

---

## 8. Clear semantics

Clear Spool erases what HelixScreen and the printer's firmware remember about that
slot; what is left afterwards is what the hardware can read right now. How close
each backend gets is set by what its firmware can be told to forget:

- **AD5X IFS, AFC, CFS, Tool Changer and Happy Hare** reach it: the
  first four through write paths that cover the firmware-held fields (the tool
  changer's record is the only record there is), Happy Hare through one
  `MMU_GATE_MAP GATE=n MATERIAL= COLOR= NAME= VENDOR= SPOOLID=-1` that empties the
  gate map. In Spoolman pull mode the gate map is Spoolman's, so Happy Hare refuses
  the write (a partial failure naming Spoolman as the owner).
- **QIDI Box** writes `VALUE=0` to `filament_slot{n}` / `color_slot{n}` /
  `vendor_slot{n}` (row ids start at 1, so 0 reads as no identity), mid-print too,
  because `SAVE_VARIABLE` moves nothing. A tagged spool re-populates its ids on the
  next insert, boot or RFID read.
- **Stock CFS** writes `-1` for the bay's material and color. A flat box HelixScreen could
  not identify has no verified write command and refuses.
- **ACE** on the ACEPRO driver sends `ACE_SET_SLOT ... EMPTY=1`. On the other drivers nothing
  writes a slot, so what the ACE reports survives a clear.
- **Snapmaker** has no empty spelling for a head's material and color, so those survive; a
  spool the extended firmware holds on the head is unlinked.
- **OpenAMS** clears its record, the only one there is. With `[openams_spoolman]` it refuses:
  the component owns the link.

The gesture refuses while its lane feeds an active print
(`clear_spool_blocked_by_print()` in `include/filament_op_slot_resolver.h`): the
job holds the machine and the lane is the one at the toolhead. The context menu
grays the button with the reason (`ams_slot_can_clear` / `ams_slot_clear_hint`);
the dispatch guard in `ams_dispatch_backend_action()` is the authority for a menu
rendered before the print started.

The paths that clear:

- **User-initiated clear.** The context menu's Remove button
  (`MenuAction::CLEAR_SPOOL` in `src/ui/filament/ui_ams_detail.cpp`) is a commit first and a
  clear second. `AmsState::commit_slot_edit()` carries the Spoolman active-spool
  unlink, the identity-cache invalidation and the ToolState clear, and hands the
  backend a slot with nothing on it; Happy Hare recognizes that shape
  (`is_full_clear()`) and answers with the gate-map wipe above. Only when the commit
  succeeded, or was applied in part, does the gesture call `AmsBackend::clear_slot_override(slot)`, which resets
  the lane to machine readings (`reset_lane_to_machine_readings()`: drops `Record`,
  `Pending`, `Spoolman` and `Metered`), erases the slot's record and fires
  `clear_async`. What the slot shows goes through one list,
  `src/printer/lane_apply.cpp#blank_slot_filament`; each backend's `kept_on_clear()`
  names what its firmware states and the parse will say again (color, material and
  temperatures by default; the brand too on CFS; brand, translucency and total weight too on
  the U1; nothing on the tool changer, OpenAMS and QIDI Box). AFC's commit also empties them in firmware
  (`SET_MATERIAL LANE=x MATERIAL=`, `SET_COLOR LANE=x COLOR=`, `SET_WEIGHT LANE=x WEIGHT=0`).
- **Hardware-event clear.** Each backend watches its own signal (§6) and clears
  when it transitions to a different spool. The baseline is recorded on first
  observation after startup and never triggers a clear on its own. Backends on the
  fingerprint tracker seed that baseline from the record (below), so a swap made
  while HelixScreen was off is caught on the first frame after start.
  Another HelixScreen's edit reaches this one as the same change of reading, and that
  screen saves its record only once the printer has taken the edit (one second later on a
  K2). So a changed reading holds the clear first (`clear_after_reread_locked()`,
  `src/printer/ams_subscription_backend.cpp#clear_after_reread_locked`): the record stays in
  memory and in Moonraker, and neither the mirror nor the fingerprint sink writes it. After
  `kHeldClearDelay` (3 s) the records are read again and `settle_held_clears()` decides:
  - the record names another color, material, brand or product than when the reading moved:
    another client edited the lane, and its record stays;
  - it does not, or it is gone: a real swap, cleared with the backend's usual follow-ups.

  A failed read decides nothing, and the next poll tries again. A further change of reading
  starts the delay over. A user's edit ends the hold once it is saved, a clear at once.

  | Reading | Held? |
  |---|---|
  | CFS fingerprint, QIDI ids | Yes, unless the record already states the reading, which keeps it at once |
  | Snapmaker tag entry or MultiACE bay with no UID | Yes: another client can write one |
  | Snapmaker tag or MultiACE bay with a UID | No: only a reader finds one |
  | An insert (ACE, CFS fork firmware), an emptied CFS bay | No: no edit causes one |
  | A stock CFS insert waiting for the RFID probe | Yes: an edit before the answer looks like it |
  | Snapmaker's firmware names the linked spool on another head | No: the spool has left this lane whichever client moved it |

  A write or delete decided from a reading also passes `WriteCause::Reading`
  (`src/printer/filament_slot_override_store.cpp#write_record`): the store reads the record
  first and drops the write when the record is no longer the one it last read or wrote, or
  when a newer write of ours has begun, then reads the records again and adopts what is
  there. The firmware mirror and the fingerprint sink write the same way. A user's own edit
  or clear passes `WriteCause::User` and goes straight out.
- **Spoolman link moved by firmware.** On AFC and Happy Hare the firmware states
  the spool id, filed as `Firmware`, so the lane's link is whatever firmware says
  now; Spoolman's details count only for that id (`linked_spool_id()`,
  `include/lane_resolver.h#linked_spool_id`), and `SpoolmanManager` drops a
  fetched record for any other id.

### Swap fingerprints across restarts

CFS (stock and flat schema), Snapmaker and QIDI Box run their hardware-event clear
through `SlotFingerprintTracker` (`include/filament_slot_override_store.h#SlotFingerprintTracker`).
Each observed identity string classifies as a `FingerprintEvent`: `NoSignal`,
`Baseline`, `Unchanged` or `Changed`. Only `Changed` can clear the record, and only when
`classify_insert()` (`include/lane_binding.h`) says the two readings are
different spools. The echo of our own write is the backend's to recognize: a
lane with a Pending edit in flight is hearing its own write.

`bind_fingerprints_locked()` (over `bind_fingerprint_persistence()`) ties the tracker to
the records, called from each of those backends' `on_lane_records_read_locked()`:

- **Seeding.** Every record with a `helix_fingerprint` seeds the baseline, so the
  first observation after start compares against the last fingerprint seen before
  shutdown.
- **Recording.** The baseline sink writes the current fingerprint onto the record
  on `Baseline` and `Unchanged`, never `Changed` (the caller may be about to erase
  the record), only for a slot that has a record, and never while its clear is held.
- **The store.** The sink is handed the backend's own pointer to its lane record
  store and reads that pointer on every call, so a start that replaces the store
  leaves no freed one for it to write through. Until the new store has read, its
  write gate refuses the save.
- Records without the key seed nothing: first observation is `Baseline`, no clear.

---

## 9. Testing patterns

Tests live in `tests/unit/test_filament_slot_override_store.cpp`,
`tests/unit/test_lane_record_refresh.cpp`, `tests/unit/test_lane_pending.cpp` and
the per-backend `test_ams_backend_*.cpp` files.

- **Friend-class test access**: `Ad5xIfsTestAccess`, `SnapmakerTestAccess`,
  `AceTestAccess`, `CfsTestAccess` and `ToolChangerTestAccess` reach private
  hooks (`call_on_started`, `refresh_lane_records`) without a live Moonraker. Their `call_on_started` drains
  `UpdateQueue`, so the first read has landed when it returns.
- **Mock hooks for the database** on `MoonrakerClientMock`: `mock_db_set`,
  `mock_db_get`, and the generic `fail_next`, `defer_next` + `fire_deferred` /
  `fire_deferred_error`, and `call_count`. `fail_next("server.database.get_item")`
  fails a read; `fail_next("server.database.post_item")` fails a write.
- **Drain until quiet.** A write's success queues a read and the read's answer
  queues its filing, so a case drains `UpdateQueue` several times before asserting
  (`settle()` in `test_lane_record_refresh.cpp`).
- **Tags**: `[filament_slot_override]` covers the store; `[lane][refresh]`,
  `[lane][pending]` and `[ready]` the read path, the Pending overlay and the editing gate.

---

## 10. References

- **Public spec**: [`../specs/filament_slots.md`](../specs/filament_slots.md): wire format, field semantics, third-party adoption guidance.
- **Related dev doc**: [`FILAMENT_MANAGEMENT.md`](FILAMENT_MANAGEMENT.md): backend architecture, UI panels, per-backend details.
- **Lane model**: [`architecture/07-filament-ams.md`](architecture/07-filament-ams.md) § "Lane identity by source".
- **Source anchors**:
  - Record: `include/filament_slot_override.h#FilamentSlotOverride`
  - Store: `src/printer/filament_slot_override_store.cpp#to_lane_data_record`, `src/printer/filament_slot_override_store.cpp#from_lane_data_record`, `src/printer/filament_slot_override_store.cpp#extras_only`
  - Read path: `src/printer/ams_subscription_backend.cpp#refresh_lane_records`, `src/printer/ams_subscription_backend.cpp#adopt_lane_records`
  - Pending: `include/lane_source_store.h#file_pending`, `include/lane_source_store.h#strip_echoed_fields`, `src/printer/lane_source_store.cpp#expire_pending`
  - Lane sources to `SlotInfo`: `src/printer/lane_resolver.cpp#resolve`, `include/ams_backend.h#AmsBackend/apply_resolved_lane`
  - Tag-declared Spoolman links: `src/printer/tag_spool_link.cpp`, driven by `src/printer/ams_state.cpp#sync_tag_spool_link`
