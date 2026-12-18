# Spool Tags, Native LaneTag Integration: Design

Status: draft for Preston, 2026-12-12; DIEHARDave's answers folded in 2026-12-15 (his
Discord reply of 2026-12-13). Tracked in #1861. Replaces the "shared core" direction of
`docs/devel/plans/2026-10-22-spool-tags-design.md`; that doc's goals, anti-goals and
measurements still apply unless this one says otherwise.

## Why

Since the original design, DIEHARDave turned zmod_nfc into **lanetag-klipper** (v0.13.1,
2026-12-11, GPL-3.0): reader drivers, every decoder we listed and more, Spoolman lookup,
binding and spool creation, OpenSpool/OpenPrintTag writing, a network reader API, and a
slot prompt. He also ships **lanetag-helixscreen**, a Lua plugin that puts that onto our
screen. The plugin proves the flow but hits the walls of the plugin API (25 fixed swatch
colors, four slot-menu items, no access to our lane model), and lanetag-klipper writes
`lane_data` on a timer to win races against our lane re-read (`python/lanetag/lane_data.py`
module docstring). A native integration removes both: HelixScreen talks to
`lanetag_klipper` the way a filament backend talks to its firmware, and applies a scan
through the same lane-edit commit a manual edit uses.

**Preston's decisions (2026-12-12):** native integration, not through Dave's plugin; the
no-Spoolman registry is built with Dave, upstream in lanetag-klipper, not in HelixPrint;
phases 1-2 target 1.2, writing too if it fits.

## Agreed with Dave (2026-12-13)

He agreed to all six asks and added one of his own. He ships 1-5 first; the registry schema
comes after, worked out between him and Preston.

| # | Agreed | Effect here |
|---|---|---|
| 1 | A "consumed" call: HelixScreen applied the scan to lane L itself; lanetag closes the pending scan and binds the UID to the spool (Spoolman or registry), and does not touch `lane_data` | HelixScreen-assigned picks close cleanly on every screen |
| 2 | A stable `lane` field (producer lane name) in `choices.slots` and `info.slots` | The who-assigns rule matches by lane name, never by label |
| 3 | RPC endpoints `rescan`, `prompt`, `create_spool`, `write`, `write_cancel` | No `NFC_*` gcode from HelixScreen at all, so no gcode built from tag or user text |
| 4 | lanetag-helixscreen checks `helix.printer.native("lanetag_klipper")` before taking the lease; when true it drops its picker, lease renewal and slot-menu items, and keeps Station Wi-Fi, the scale and the PA card | Never two pickers on a HelixScreen with the native integration |
| 5 | The `helixscreen-native` lease holder is the lane writer under `lane_data: auto` (a `helixscreen` lease from the plugin leaves lanetag writing `lane_data`); the timed rewrites in `lane_data.py` go | One writer per lane record, no race against our re-read |
| 6 | Registry: a Moonraker DB namespace written from the Klipper side, no Moonraker component (Zmod chroot, Kiln, U1 and T1 are four different install stories) | HelixScreen reads the namespace and edits through lanetag endpoints |
| Dave's ask | The native integration leases as `helixscreen-native`, not `helixscreen`: his plugin keeps leasing as `helixscreen`, and lanetag must keep writing `lane_data` for it | Lease client id below; we agree |

He also asked for the HelixScreen contract (status object, choices, endpoints, lease) written
into the Lane Status Surface spec, versioned (see [Contract versioning](#contract-versioning)),
and asked whether Preston would back lanetag-klipper in PAXX as a third RFID option beside
OpenRFID: yes (decision P7).

Pressure advance without Spoolman (lanetag-klipper 0.14, unreleased, not hardware-tested):
namespace `lanetag_pa`, keyed by OrcaSlicer filament preset (read from the print file) plus
nozzle, with recording, PA override, "measure only missing", `NFC_PA_CALIBRATE`, and OrcaSync
both ways with migration to and from Spoolman. The key is built to move to a registry filament
id later. HelixScreen does not read `lanetag_pa`; when lanetag's override is on, HelixScreen's
own apply on spool activation steps aside (decision P8).

## What exists

| Where | What |
|---|---|
| lanetag-klipper `klipper_plugin.py` (`LaneTagKlipper`) | Klipper extra. Status object `lanetag_klipper`; `NFC_*` gcode; webhooks endpoints `lanetag_klipper/{scan,assign,cancel,info,screen}`; platform rows (`platforms/`: generic Klipper incl. AFC, Zmod IFS, Snapmaker U1, FLSUN T1, Kiln) decide what a "slot" is and how a spool is assigned |
| lanetag-klipper `lane_tags.py` (`LaneTags`) | `lane_tags lanetag_klipper`, the reader part of our Lane Status Surface spec (SPEC.md section 2.4) |
| lanetag-klipper `python/lanetag/tag_writer.py` | OpenSpool (NTAG, one JSON NDEF record), OpenPrintTag (ISO 15693, with used weight in aux). Refuses vendor and locked tags |
| lanetag-klipper `spoolman.py` (`Spoolman`) | Lookup by Spoolman tag table (0.27+), `card_uids` extra field, `nfc_id`; `bind_uid`, `create_spool` |
| HelixScreen `include/lane_tags.h#Board` | Already subscribes every `lane_tags <name>` object and parses `readers`, `lanes`, `pending` (`src/printer/ams_backend.cpp` adds the objects). Nothing shows `pending` yet |
| HelixScreen `include/spool_tag_pairings.h#ISpoolTagPairings`, `include/tag_spool_pairing.h#SpoolTagPairingTracker` | UID to Spoolman spool pairing for per-lane readers; skipped for shared readers |
| HelixScreen `include/ams_tag_reading.h#TagReading` | Per-slot tag fields, provenance badges in the lane editor, `reset_to_tag()` |
| HelixScreen `include/ui_filament_slot_picker.h#FilamentSlotPicker`, `src/ui/filament/ui_ams_context_menu.cpp#scan_qr_into_slot` | The lane picker (heading, slot rows, extra row, Cancel) and the slot menu's "Scan QR" flow |

## Goals

1. A tag tapped on a LaneTag reader opens HelixScreen's own lane picker, drawn from our lane
   model with real colors, and the pick lands through our lane-edit path on every filament
   backend we drive, not only the ones lanetag-klipper's platforms know.
2. Slot menu: "Scan tag for this slot" and "Write tag", beside "Scan QR".
3. Without Spoolman, spools are remembered with remaining weight that goes down as jobs
   print (registry in lanetag-klipper, built with Dave).
4. One owner per printer for the prompt: never two pickers, never a web prompt and ours.
5. Dave's plugin keeps working on HelixScreen versions without the native integration, and
   steps aside on versions with it.

## Non-goals

- Reader drivers, decoders, Spoolman binding, network readers: lanetag-klipper's.
- A second codec in C++. HelixScreen never parses tag bytes; it consumes decoded summaries.
- LaneTag Station Wi-Fi talked to directly, pressure advance per spool: these stay in Dave's
  plugin and lanetag-klipper. The scale is a phase 4 item (see Phases).
- IFS empty-blink, plugin swatch colors, slot-menu cap (fixed separately).

## Architecture

| Part | Home | Responsibility |
|---|---|---|
| Capability module `helix::spool_tags` | `include/spool_tag_providers.h`, `src/printer/spool_tag_providers.cpp` | Provider table, one row today (`lanetag_klipper`): detection predicate, required status objects, status parse into a vendor-neutral `TagScanState`, command builders. Shape of `helix::standalone_dryer` providers |
| `TagScanState` (pure) | same | Reader (type, alive, error), pending scan (uid, title, material, color, brand, temps, spool ref, format), choices, write job, version |
| `SpoolTagController` | `src/printer/` | Owns the lease, decides who assigns (below), drives the picker, holds the last scan. Main thread only; RPC callbacks via `queue_update` |
| UI | existing components | `FilamentSlotPicker` for the pick; slot menu rows; the lane editor's tag badges; a reader row in Spoolman settings |
| Registry | lanetag-klipper (phase 2) | Spools without Spoolman, remaining weight, deduction. HelixScreen is a client |

The only names that say "lanetag" are the provider row and its parser. Generic code asks
`spool_tags::active_provider(hw)`, `spool_tags::read(status)`, `spool_tags::assign_call(...)`.
A second tag source later (a box backend's shared reader, another Klipper tag plugin) is one
more row.

### Data flow

```
reader tap -> lanetag_klipper decodes, looks up Spoolman -> status {pending, last, choices}
  -> HelixScreen (lease holder) opens FilamentSlotPicker: heading = last.title,
     rows = our slots, extra row "Add to Spoolman" when choices.create_spool
  -> pick lane L:
       lanetag's choices has L (matched by `lane`)  -> printer.lanetag_klipper.assign
       else                                         -> our lane-edit commit for L
                                                       + printer.lanetag_klipper.consumed
  -> status pending=null -> picker closes on every screen
```

**Who assigns.** lanetag-klipper's platform rows assign natively on AFC, Zmod/Kiln IFS,
FLSUN and a single toolhead, and they do it right (AFC `SET_SPOOL_ID` order, weight checks).
On Happy Hare, CFS, ACE, QIDI Box, OpenAMS, INDX and toolchangers its platform offers one
slot, "The toolhead". Rule: if lanetag's `choices.slots` contains a slot whose lane name
equals the backend's `tag_lane_name(slot)` (`include/ams_subscription_backend.h`), lanetag
assigns; otherwise HelixScreen applies the scan through `AmsState::commit_slot_edit` (the
Spoolman link via `link_spool_to_slot` when the scan has a spool id, else material, color,
brand and temps as a user edit), then tells lanetag the scan was consumed. Matching uses the
agreed `lane` field in each choices slot; a slot without one never matches (no label match),
and HelixScreen assigns.

## lanetag_klipper interfaces HelixScreen consumes

Floor: **the first lanetag-klipper release with contract 1.0** (Dave's items 1-5; see
[Contract versioning](#contract-versioning)). Detection reads `lanetag_klipper.contract`; a
missing field or a major other than 1 leaves the provider row off, so 0.13.x and older
installs (`ff_nfc`, `zmod_nfc`, `kiln_nfc`) stay with Dave's plugin, which keeps working there.
0.13 has no consumed call, no `lane` field and no RPCs; supporting it would need a gcode path
and label matching that contract 1.0 makes unnecessary (decision P5).

| Interface | Fields / call | Use |
|---|---|---|
| Klipper object `lanetag_klipper` | `contract` (new), `enabled`, `reader`, `state`, `error`, `pending` (bool), `last` (scan summary: `uid`, `tag`, `format`, `title`, `material`, `color`, `spool_id`, `time`, `filament{brand, modifiers, nozzle_min/max, bed_temp, weight, ...}`), `screen`, `choices{hint, create_spool, slots[{slot, lane, label, material, color, loaded}]}`, `write{state waiting/done/failed, title, format, spool, timeout, message, written}`, `slot_reader`, `registry_revision` (phase 2) | Picker content, reader row, write progress, version gate |
| Klipper object `lane_tags lanetag_klipper` | `version`, `tags.readers`, `tags.pending{uid, spool{tracker,id}}` | Already parsed by `lane_tags::Board` |
| `printer.lanetag_klipper.info` | `api`, `contract`, `object`, `slots[{..., lane}]`, `toolchanger`, `current` | Once at discovery |
| `printer.lanetag_klipper.screen` | `{"client": "helixscreen-native", "lease": 300}`, renewed every 240 s, `lease: 0` on shutdown and printer switch | Suppresses the web prompt; makes this screen the `lane_data` writer under `lane_data: auto` |
| `printer.lanetag_klipper.assign` | `{"slot": n}` | lanetag-assigned picks |
| `printer.lanetag_klipper.consumed` (name Dave's) | `{"lane": "<lane>", "uid": "<uid>"}` plus the spool HelixScreen linked, if any | HelixScreen-assigned picks: closes the scan, binds the UID, no `lane_data` write |
| `printer.lanetag_klipper.cancel` | `{}` | Cancel row, back gesture |
| `printer.lanetag_klipper.{rescan, prompt, create_spool, write, write_cancel}` | JSON params | Slot-menu scan, "Add to Spoolman", write (phase 3) |

Not consumed: `scan` (that is for network readers), `pressure_advance`, `backup_lanes`,
`qr_*` (our own QR scanner stays).

## What HelixScreen shows, and where

| Moment | Where | Built from |
|---|---|---|
| A scan is pending, this screen holds the lease | `FilamentSlotPicker` over the current screen, heading "Spool detected: <title>" with a `ui_swatch` of `last.color`; one row per our slot (our colors, materials, empty state); extra row "Add to Spoolman" when `choices.create_spool`; Cancel | `TagScanState` + `AmsState` slots |
| A scan is pending, another screen holds the lease | toast "Spool tag read: <title>", tap opens the same picker | |
| Slot menu | "Scan tag for this slot" (empty or any slot; arms the next scan for that lane, 60 s, same overlay pattern as `scan_qr_into_slot`); "Write tag" (phase 3; hidden when `slot_reader`) | |
| Lane editor | existing tag badges and "Reset to tag", fed a `TagReading` built from the scan that was assigned to the lane, for lanes whose backend reports none | `spool_tags::tag_reading_from(scan)` |
| Spoolman settings overlay | one row: "Tag reader: PN532, connected" or the error; a switch "Pick the lane on this screen" (default on) that controls the lease | `reader`, `state`, `error` |
| Without Spoolman (phase 2) | Spoolman panel lists registry spools (same rows, same edit modal; vendor/filament catalog actions hidden) | registry endpoints |

No home tile in phase 1: the picker and toast cover the flow, and Dave's tile stays available.

## Detection and the capability module

Detection is from Klipper objects, not the HelixPrint `features` map: LaneTag is not a
HelixPrint feature, and it works with no HelixPrint plugin installed. The provider row's
predicate is "`lanetag_klipper` is in the object list and its `contract` major is 1".
`spool_tags::required_status_objects(hw)` adds `lanetag_klipper` to the subscription (the
`lane_tags` object is already subscribed). The settings row and slot-menu items bind to one
subject, `spool_tags_available`, which is also what `helix.printer.native("lanetag_klipper")`
answers, so the plugin stands down exactly when the native rows appear.

## Coexistence with lanetag-helixscreen

**Native wins.** When the provider row is active, HelixScreen holds the lease and draws the
picker. The plugin learns this through a capability-neutral form of the existing
`helix.dryer.native(object)` rule, which stays as an alias: `helix.printer.native("lanetag_klipper")`
returns true, and the manifest's `hidden_when_native` works for any object, not only dryer
objects (decision P3). With that true, the plugin stops renewing the lease, stops drawing its picker, and hides "Send last tag
here", "Scan a spool for this slot" and "Write tag"; its tile, page, Station Wi-Fi, scale and
pressure-advance card stay (Dave's item 4).

**Two client ids.** The native integration leases as `helixscreen-native`; the plugin keeps
`helixscreen`. lanetag tells them apart because they need opposite things from
`lane_data: auto`: a `helixscreen-native` lease means the screen commits lane edits itself and
lanetag writes no lane record; a `helixscreen` lease means the plugin relies on lanetag
writing it. A plugin version without the native check on a HelixScreen with it leaves both
leases live; what lanetag does then (native wins the writer role, one picker or two) is open
question D2.

**Several HelixScreens on one printer.** Only the instance `fallback_sender_role()` makes the
Sender (`include/helix_plugin_features.h`, the local screen when one is present) takes the
lease and opens the picker unprompted; others show the toast. The first assign wins; every
picker closes when `pending` goes null.

## Registry

**Location (agreed):** a Moonraker DB namespace written from the Klipper side, like
`lane_data` today. No Moonraker component. Screens read the namespace directly and change it
only through lanetag's endpoints, so lanetag is its one writer.

| Lives in lanetag-klipper | Stays in HelixScreen |
|---|---|
| Spool records without Spoolman (fields below) | Which spool is in which lane: the lane record (`lane_data` via `FilamentSlotOverrideStore`), referencing the spool as `{"tracker": "lanetag", "id": "<id>"}` (SPEC.md section 6 `spool` ref) |
| Deduction, Klipper-side so it runs with the screen off: the active lane plus filament used on the platforms he models | Display, editing through the existing Spoolman views (renamed tracker-neutral, decision P2 below) |
| UID lookup for its own scans (registry first when Spoolman is absent) | The feed-signal record, as an input for platforms lanetag does not model (below) |
| Export to Spoolman | |

Keep it light (the original anti-goals hold): a bounded table (cap, say 200 live spools;
archived ones pruned oldest first), no per-print history rows, a weight write coalesced to at
most once a minute while printing plus at job end. When Spoolman is present the registry steps
aside entirely; Moonraker's `[spoolman]` stays the only deductor, so nothing counts twice.

Registry API (names Dave's call): `spools` (list, compact), `spool` (get one), `spool_set`
(create or edit), `spool_archive`, `export_spoolman`, and `registry_revision` in the
`lanetag_klipper` status so screens refetch only on change. Never the spool list in status.

### The feed-signal record, as it is today

Moonraker DB namespace `helix-screen`, key `filament_spools`. Not a Klipper status object.
Built by `src/printer/filament_accounting.cpp#filament_spools_record`, written by
`src/printer/filament_accounting_controller.cpp#write_record`.

```json
{"version": 1,
 "manages_active_spool": false, "printer_switches_active_spool": false,
 "macros_set_active_spool": false,
 "signals": [{"object": "toolhead", "path": ["extruder"],
              "values": {"extruder":  {"tool": 0, "lane": -1, "spool_id": 11, "grams_per_mm": 0.00298},
                         "extruder1": {"tool": 1, "lane": -1, "spool_id": null}}}]}
```

| Field | Type, unit | Meaning |
|---|---|---|
| `signals[].object`, `path` | string, list of strings | A Klipper status field that says what feeds now |
| `values` key | string | The field's value spelled as a key: an integer as its digits, a string as itself |
| `tool` | int, -1 for none | Tool index feeding |
| `lane` | int, -1 for none | Backend slot index, 0-based. Not a lane name |
| `spool_id` | int or null | Spoolman spool id; null when unlinked. No tracker ref |
| `grams_per_mm` | float, g/mm, absent when unknown | From the slot's material density |
| `manages_active_spool`, `printer_switches_active_spool`, `macros_set_active_spool` | bool | Who else switches Moonraker's active spool |

The first signal whose current value maps wins. Limits that matter to lanetag:
- **Signals today:** the backend's `feed_slot_signals()` (only INDX:
  `save_variables.variables.active_tool`) plus `toolhead.extruder` on printers with more
  than one tool, each extruder used by exactly one tool. A one-extruder lane system (Happy
  Hare, AFC, CFS, ACE, QIDI Box, IFS) publishes no signal, and the record is not written.
- **Written only** by the `fallback_sender_role()` Sender, only when the HelixPrint plugin is
  installed, only when there is a signal, and only when it changed.
- **Spoolman-shaped:** `spool_id` cannot name a registry spool, and `lane` is an index.

So as it stands it helps lanetag on multi-extruder toolchangers and INDX, and not on lane
systems. For producers of the Lane Status Surface, `lane_status.current_lane` (SPEC.md
section 2.1) is the better signal. If Dave wants the record as an input, version 2 would add
`lane_name` (the producer lane name, `tag_lane_name()`), `spool: {tracker, id}`, a signal for
one-extruder lane backends from their own current-lane field, and writing without the
HelixPrint plugin when the lanetag registry is active (open question P6).

### First-cut field list

Home (decision P10): the Lane Status Surface spec, as a tracker-neutral "local spool record"
section beside section 6's spool ref, with the export-to-Spoolman mapping next to it. The
spec draft (lane-status-spec PR #12, SPEC.md section 6.1)
supersedes the table below where they differ: the record keeps Spoolman's spool object nesting
and names (`filament.*`, `filament.vendor.*`, `color_hex` without `#`, ISO 8601 dates), `id`
is a string, remaining weight is derived and not stored, and export bookkeeping such as a
Spoolman id is a vendor-prefixed tracker key, not a spec field.

| Field | Type | Spoolman source | Notes |
|---|---|---|---|
| `id` | int | spool `id` | Registry-assigned, never reused; tracker ref id is its string |
| `registered`, `first_used`, `last_used` | float or null | spool, same names (ISO there) | |
| `archived` | bool | spool `archived` | |
| `vendor` | string or null | vendor `name` | |
| `name` | string or null | filament `name` | Product name, e.g. "PLA+ Dark Blue" |
| `material` | string | filament `material` | |
| `color_hex` | string or null | filament `color_hex` | |
| `multi_color_hexes`, `multi_color_direction` | list, string or null | filament, same names | `coaxial` / `longitudinal` |
| `density` | float | filament `density` | Default from material |
| `diameter` | float | filament `diameter` | Default 1.75 |
| `extruder_temp`, `bed_temp` | int or null | filament `settings_extruder_temp`, `settings_bed_temp` | |
| `filament_weight` | float or null | filament `weight` | Net weight of a full spool of this product |
| `spool_weight` | float or null | spool `spool_weight` (else filament `spool_weight`, else vendor `empty_spool_weight`) | Tare |
| `initial_weight` | float or null | spool `initial_weight` | Net filament at registration |
| `used_weight` | float | spool `used_weight` | The one number deduction changes. Remaining = initial - used, derived as Spoolman does |
| `location`, `lot_nr`, `comment` | string or null | spool, same names | |
| **Extras** | | | |
| `tags` | list of `{uid, format}` | Spoolman tag table (0.27+) or `card_uids` extra | Several stickers per spool; UID uppercase hex, no separators |
| `orca_filament_id` | string or null | filament extra `orca_filament_id` (SPEC.md section 6) | Also the future key for `lanetag_pa` |
| `last_lane`, `last_lane_at` | string, float or null | none (spool `location` gets a copy on export) | Advisory history; `lane_data` stays the truth for what is loaded now |
| `source` | string | none | `tag`, `manual`, `import` |
| `spoolman_id` | int or null | spool `id` after export | Makes export idempotent |
| `updated` | float | none | Newest write wins between two editors |

Left out on purpose: price, article number, external ids, per-print usage rows, and pressure
advance. PA belongs to the product and the nozzle, not the spool, and already has `lanetag_pa`;
when that key moves to a registry id, it should key on `orca_filament_id` (or a registry
filament key derived from vendor, name, material and color) plus nozzle.

**Export to Spoolman.** Vendor by `vendor` name, found or created. Filament by (vendor,
`name`, `material`, `color_hex`), found or created, with density, diameter, weight, temps,
colors, `spool_weight` and the `orca_filament_id` extra. Spool with `initial_weight`,
`spool_weight`, `used_weight`, dates as ISO, `location`, `lot_nr`, `comment`, `archived`, tag
UIDs into the tag table (or `card_uids` before 0.27), and an extra `lanetag_registry_id`.
Then `spoolman_id` is written back, every `lane_data` record whose `spool` is
`{"tracker": "lanetag", "id": "<id>"}` becomes `{"tracker": "spoolman", "id": "<spoolman_id>"}`
with `spool_id` set, and the registry steps aside.

## Contract versioning

Dave asked for the contract in the Lane Status Surface spec, versioned. Proposal:

- **Where (decision P10).** SPEC.md: section 2.4 (`tags`), section 6 (`spool` ref, with
  `lanetag` added to the tracker vocabulary in REFERENCE.md Part C), and a new tracker-neutral
  "local spool record" section beside section 6 holding the registry field list and the
  export-to-Spoolman mapping. REFERENCE.md, as a lanetag producer interface section: the
  storage layout (namespace, keys, meta), the endpoints (including the registry ones), object
  `lanetag_klipper` (`choices`, `last`, `write`, `registry_revision`, `pa_override`), the
  lease and its two client ids, and the `contract` field. That part goes in REFERENCE.md
  because SPEC.md section 7 requires vendor keys to be prefixed and these are one producer's
  names. If a second tag source ever shows the same prompt, the
  section moves into SPEC.md under neutral names.
- **Version field.** `lanetag_klipper.contract`, a `major.minor` string present from the first
  status (SPEC.md section 2.2), echoed in `info.contract`. Minor adds optional keys or
  endpoints; anything else is a major. Contract 1.0 is items 1-5 above. HelixScreen reads major
  1 only; any other major, or none, turns the provider row off and the plugin carries on, so a
  drift fails safe instead of half-working.
- **Drift.** Golden vectors in the spec repo (`vectors/lanetag/1.x/`: status frames, partial
  frames, each endpoint's request and reply). lanetag-klipper's tests replay them against its
  producer; HelixScreen keeps a copy under `tests/fixtures/lanetag/` and its parser tests read
  it. A contract change is a spec PR with new vectors, a changelog line and a minor bump; both
  sides see it in review before a release ships it.

## Tag writing

His writer supports OpenSpool on NTAG and OpenPrintTag on ISO 15693, single format per tag,
with read-back and refusal of vendor and locked tags. Our multi-record idea (OpenTag3D +
OpenSpool + a state record) adds OpenTag3D readers and carries remaining weight on NTAG.

**Recommendation:** phase 3 ships his writer as it is (the `write` RPC, `format: "auto"`),
from the slot menu and the lane editor. Remaining weight on the tag rides OpenPrintTag's aux
region where the tag is SLIX2, and is not on NTAG for now. The multi-record default becomes a
proposal to Dave, gated on the check the original doc required (a stock U1 and one OpenTag3D
reader accept a multi-record tag); if it passes, he adds `format: "multi"`, and we only change
the default we send.

## Phases

Order agreed with Dave: he ships contract 1.0 (items 1-5) first; then he and Preston settle the
registry schema; then he builds the registry.

| Phase | Ships | Needs from Dave | Target |
|---|---|---|---|
| 0. Contract | Contract section and vectors in the spec repo | Items 1-5 in a lanetag release with `contract: "1.0"`; the plugin's native check | Before our phase 1 lands |
| 1. Read | Provider row, status parse, lease as `helixscreen-native`, picker, who-assigns rule, consumed call, slot-menu "Scan tag for this slot", reader row, toast, mock mode, PA step-aside under lanetag's override (P8) | Contract 1.0; the step-aside needs `pa_override` (a 1.x minor; missing reads as off) | 1.2 |
| 2. Remember | Registry spools in the renamed spool views, lanes linked by tracker ref, remaining weight shown, export button | Registry schema (joint), registry + deduction + endpoints | 1.2 if Dave's lands by the 1.2 cut |
| 3. Write | "Write tag" in slot menu and lane editor, progress from `write` | `write` RPC (agreed) | 1.2 if it fits |
| 4. Later | Box readers (CFS, ACE, U1) feed UIDs to the registry; multi-record format; per-lane LaneTag readers via `tags.lanes`; scale weight shown whenever a scale is attached, read from `lanetag_klipper.scale` | Format work; the `scale` field in a tagged release (reported over USB through a lanetag-bridge, no Station Wi-Fi; tested so far only with a Bluetooth scale on the bridge) | after 1.2 |

Each phase is useful alone: phase 1 already beats the plugin on non-AFC backends and colors.

## Threat check

HelixScreen adds no listener; it calls Moonraker as an authenticated client. Notes:
- **Tag text is untrusted.** `title`, `brand`, `name` come off a sticker anyone can write.
  Clamp lengths (64 chars), require valid UTF-8, accept colors only as 6 hex digits, temps
  only in the existing slot-edit ranges, before anything reaches a subject or a lane record.
  Registry records get the same checks on read: any Moonraker client can write the namespace.
- **No gcode from text.** Contract 1.0 gives every action a JSON RPC, so HelixScreen builds no
  `NFC_*` command. Should a gcode fallback ever return, one quoting function rejects newline,
  `;`, `#` (Klipper cuts at `#`), `=` and leading spaces.
- **Any LAN client can post a scan** to `lanetag_klipper/scan` within Moonraker's auth, and a
  scan naming `slot` assigns with no tap; any client can also call `consumed`. That is
  lanetag's surface, not ours; HelixScreen only displays what results.
- **The lease is a string any client can claim.** Worst case: the web prompt is suppressed
  while no screen draws a picker, or a false `helixscreen-native` lease stops lanetag's
  `lane_data` writes for a plugin user; the lease expires (300 s) and the scan times out
  (`prompt_timeout`). Acceptable.
- **Revert:** the provider row off (one predicate) removes every native surface, the native
  lease lapses, and the plugin works as today.

## Test plan

- **Parser** `[spool_tags]`: the contract vectors from the spec repo under
  `tests/fixtures/lanetag/`, plus golden status frames from real printers (AD5X IFS, an AFC
  Voron, single toolhead), including partial frames (Klipper sends changed fields only), null
  `last`, `write` in each state, a frame without `contract` and one with major 2 (must not
  detect), and an old-name (`ff_nfc`) object list (must not detect).
- **Who-assigns rule**: table test over backend kinds and choices with and without `lane`.
- **Mock**: none today. `lane_tags mock_reader` (`src/mock/moonraker_client_mock_lane_status.cpp`)
  covers per-lane readers only. Add `HELIX_MOCK_LANETAG=1`: publishes both objects with
  `contract: "1.0"`, answers every `printer.lanetag_klipper.*` endpoint above, and implements
  `NFC_TEST_SCAN TEXT=PLA:FF0000` (Dave's own no-reader test command) so `ctl` can raise a scan.
  Combines with every `HELIX_MOCK_AMS` mode, which exercises both assign paths.
- **Replay**: a captured scan, pick and write sequence through `HELIX_MOCK_REPLAY` for the UI
  timing (picker opens, closes on `pending` null).
- **Device**: one AFC printer and one non-AFC backend with a USB reader and lanetag-klipper
  installed; `NFC_TEST_SCAN` on the printer works without a reader.

## Open questions

**For Preston** (P1, P2, P3, P5, P7, P8 and P10 are decided; see Decisions below)
- **P4.** Should HelixScreen refuse to draw its picker when the `lanetag` plugin is enabled at a
  version without the native check, or rely on Dave's release timing?
- **P6.** Feed-signal record v2 for lanetag (lane names, tracker refs, lane-system signals,
  written without HelixPrint), or point Dave at `lane_status.current_lane` and the native
  objects his platforms read? (Draft: ask Dave which platforms he needs it for first.)
- **P9.** The local spool record in lane-status-spec PR #12 (SPEC.md section 6.1, which
  supersedes the field table above) is a first cut for the joint schema talk: anything to add
  or drop before it goes to Dave?

**For Dave** (asks 1-6 of the first draft are agreed; see the table at the top)
1. The consumed call's name and params: `{"lane", "uid"}` plus the linked spool ref?
2. Both leases live (`helixscreen` from an old plugin, `helixscreen-native`): native takes the
   writer role and suppresses the plugin's picker, or does the plugin just keep its own?
3. Contract versioning as proposed (REFERENCE.md section, `contract` field, shared vectors)?
4. Registry: the local spool record and export mapping in lane-status-spec PR #12 (SPEC.md
   section 6.1) as the starting point; cap and pruning;
   namespace and key layout (one key per spool plus a meta key with `next_id` and revision).
5. Which platforms need the feed-signal record as a deduction input?
6. A status field saying the PA override is on (`pa_override: bool` in `lanetag_klipper`), so
   HelixScreen knows when to step aside (decision P8). It can arrive in any 1.x minor: a
   missing `pa_override` reads as the override off.

## Decisions

**Preston, 2026-12-15**
- **P1, picker:** on a pending scan the picker opens by itself on the screen holding the
  lease; other screens show the toast.
- **P3, plugin API:** `helix.dryer.native` generalizes to `helix.printer.native(object)` in
  1.2, and `hidden_when_native` works for any object. `helix.dryer.native` stays as an alias.
- **P5, floor:** contract 1.0. lanetag-klipper 0.13.x stays on Dave's plugin; no gcode path,
  no label matching.
- **P7, PAXX:** Preston backs lanetag-klipper in PAXX as a third RFID option beside OpenRFID.
  The reply names the packaging (an overlay like `64-app-openrfid`, the module link made at
  image build so it survives firmware updates and Reset Extended, an update story) and PAXX
  testing's move of SpoolLink to Spoolman's native tags (#867, #992), which lanetag's UID
  binding should follow.
- **P8, pressure advance:** lanetag owns PA when its override is on. HelixScreen then skips its
  own apply on spool activation (`pa::should_auto_apply_on_activation` answers no) and shows
  the extruder's PA read-only, with lanetag named as the source. With the override off,
  HelixScreen's PA works as today. Needs the status field in Dave question 6; a contract 1.x
  without `pa_override` reads as the override off, so the 1.0 floor holds.
- **P10, where the registry schema lives:** the field list is a tracker-neutral "local spool
  record" section in the Lane Status Surface spec, beside section 6's spool ref, with the
  export-to-Spoolman mapping beside it. Storage layout, endpoints, the lease and the `contract`
  field go in lanetag's REFERENCE.md section.

**Preston, 2026-12-12**
- **P2, spool panel:** registry spools may appear in the spool panel, but only once that panel is renamed to something tracker-neutral ("Filament Tracking" or "Filament Management"); it is not Spoolman-only any more. Phase 2 includes the rename (title, nav entry, settings label, docs, every locale).
