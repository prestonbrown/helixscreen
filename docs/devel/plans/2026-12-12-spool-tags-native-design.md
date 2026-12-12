# Spool Tags, Native LaneTag Integration: Design

Status: draft for Preston, 2026-12-12. Tracked in #1861. Replaces the "shared core"
direction of `docs/devel/plans/2026-10-22-spool-tags-design.md`; that doc's goals,
anti-goals and measurements still apply unless this one says otherwise.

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

## What exists

| Where | What |
|---|---|
| lanetag-klipper lanetag-klipper `klipper_plugin.py` (`LaneTagKlipper`) | Klipper extra. Status object `lanetag_klipper`; `NFC_*` gcode; webhooks endpoints `lanetag_klipper/{scan,assign,cancel,info,screen}`; platform rows (`platforms/`: generic Klipper incl. AFC, Zmod IFS, Snapmaker U1, FLSUN T1, Kiln) decide what a "slot" is and how a spool is assigned |
| lanetag-klipper lanetag-klipper `lane_tags.py` (`LaneTags`) | `lane_tags lanetag_klipper`, the reader part of our Lane Status Surface spec (SPEC.md section 2.4) |
| lanetag-klipper `python/lanetag/tag_writer.py` | OpenSpool (NTAG, one JSON NDEF record), OpenPrintTag (ISO 15693, with used weight in aux). Refuses vendor and locked tags |
| lanetag-klipper lanetag-klipper `spoolman.py` (`Spoolman`) | Lookup by Spoolman tag table (0.27+), `card_uids` extra field, `nfc_id`; `bind_uid`, `create_spool` |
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
- LaneTag Station Wi-Fi talked to directly, the scale, pressure advance per spool: these stay
  in Dave's plugin and lanetag-klipper.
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
       lanetag's choices has L (matched by lane name)  -> printer.lanetag_klipper.assign
       else                                            -> our lane-edit commit for L
                                                          + consume call (Q-Dave-1)
  -> status pending=null -> picker closes on every screen
```

**Who assigns.** lanetag-klipper's platform rows assign natively on AFC, Zmod/Kiln IFS,
FLSUN and a single toolhead, and they do it right (AFC `SET_SPOOL_ID` order, weight checks).
On Happy Hare, CFS, ACE, QIDI Box, OpenAMS, INDX and toolchangers its platform offers one
slot, "The toolhead". Rule: if lanetag's `choices.slots` contains a slot whose lane name
equals the backend's `tag_lane_name(slot)` (`include/ams_subscription_backend.h`), lanetag
assigns; otherwise HelixScreen applies the scan through `AmsState::commit_slot_edit` (the
Spoolman link via `link_spool_to_slot` when the scan has a spool id, else material, color,
brand and temps as a user edit), then tells lanetag the scan was consumed. Matching needs a
stable `lane` field in each choices slot (Q-Dave-2); until then, a label match is not
attempted and HelixScreen assigns.

## lanetag_klipper interfaces HelixScreen consumes

Floor: **lanetag-klipper 0.13.0** (objects renamed from `ff_nfc` in 0.12.0; 0.13 is the first
release we read end to end). Detected version comes from `lane_tags lanetag_klipper.version`;
`info.api` must be 1. Older installs (`ff_nfc`, `zmod_nfc`, `kiln_nfc` objects) are not
supported natively; Dave's plugin covers them.

| Interface | Fields / call | Use |
|---|---|---|
| Klipper object `lanetag_klipper` | `enabled`, `reader`, `state`, `error`, `pending` (bool), `last` (scan summary: `uid`, `tag`, `format`, `title`, `material`, `color`, `spool_id`, `time`, `filament{brand, modifiers, nozzle_min/max, bed_temp, weight, ...}`), `screen`, `choices{hint, create_spool, slots[{slot,label,material,color,loaded}]}`, `write{state waiting/done/failed, title, format, spool, timeout, message, written}`, `slot_reader` | Picker content, reader row, write progress |
| Klipper object `lane_tags lanetag_klipper` | `version`, `tags.readers`, `tags.pending{uid, spool{tracker,id}}`, `assign`, `cancel` | Already parsed by `lane_tags::Board`; version gate |
| `printer.lanetag_klipper.info` (RPC) | `api`, `object`, `slots`, `toolchanger`, `current` | Once at discovery: API version check |
| `printer.lanetag_klipper.screen` | `{"client": "helixscreen", "lease": 300}`, renewed every 240 s, `lease: 0` on shutdown and printer switch | Suppresses the web prompt; renewals stay out of the console |
| `printer.lanetag_klipper.assign` | `{"slot": n}` | lanetag-assigned picks |
| `printer.lanetag_klipper.cancel` | `{}` | Cancel row, back gesture |
| `NFC_RESCAN`, `NFC_PROMPT`, `NFC_CREATE_SPOOL`, `NFC_WRITE`, `NFC_WRITE_CANCEL`, `NFC_ASSIGN LANE=` | gcode | Until RPC equivalents exist (Q-Dave-3). `NFC_WRITE` text params pass through one quoting function that rejects newlines, `;`, `#` and `=` |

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
predicate is "`lanetag_klipper` is in the object list and `lane_tags lanetag_klipper`
reports version >= 0.13.0". `spool_tags::required_status_objects(hw)` adds `lanetag_klipper`
to the subscription (the `lane_tags` object is already subscribed). The settings row and
slot-menu items bind to one subject, `spool_tags_available`.

## Coexistence with lanetag-helixscreen

**Native wins.** When the provider row is active, HelixScreen holds the lease and draws the
picker. The plugin learns this through a capability-neutral form of the existing
`helix.dryer.native(object)` rule: `helix.printer.native("lanetag_klipper")` returns true, and
the manifest's `hidden_when_native` works for any object, not only dryer objects. With that
true, the plugin should stop renewing the lease, stop drawing its picker, and hide "Send last
tag here", "Scan a spool for this slot" and "Write tag"; its tile, page, Station Wi-Fi, scale
and pressure-advance card stay. Both use client name `helixscreen`, so the lease itself never
fights; the risk is two pickers from a plugin version that does not check. Ask Dave to ship
the check before our 1.2 release (Q-Dave-4).

**Several HelixScreens on one printer.** Only the instance `fallback_sender_role()` makes the
Sender (`include/helix_plugin_features.h`, the local screen when one is present) takes the
lease and opens the picker unprompted; others show the toast. The first assign wins; every
picker closes when `pending` goes null.

## Registry split

| Lives in lanetag-klipper | Stays in HelixScreen |
|---|---|
| Spool records without Spoolman: id, UIDs, material, brand, name, color(s), temps, initial and remaining weight, archived | Which spool is in which lane: the lane record (`lane_data` via `FilamentSlotOverrideStore`), referencing the spool as `{"tracker": "lanetag", "id": "<id>"}` (SPEC.md section 6 `spool` ref) |
| Deduction: remaining weight down as filament feeds, Klipper-side so it runs with the screen off | Display, editing through the existing Spoolman views |
| UID lookup for its own scans (registry first when Spoolman is absent) | The `helix-screen` / `filament_spools` feed-signal record, which lanetag may read to know which lane feeds on backends its platforms do not cover (Q-Dave-5) |

Keep it light (the original anti-goals hold): a bounded table (cap, say 200 live spools;
archived ones pruned oldest first), no per-print history rows (per-job usage already lives in
HelixPrint's `helix_filament` records when Spoolman is present), a weight write coalesced to
at most once a minute while printing plus at job end. When Spoolman is present the registry
steps aside entirely; Moonraker's `[spoolman]` stays the only deductor, so nothing counts
twice. Importing the registry into Spoolman when a user adds it later is lanetag's job.

Registry API asked of Dave (names his call): `spools` (list, compact), `spool` (get one),
`spool_set` (create or edit), `spool_archive`, and a `registry_revision` integer in the
`lanetag_klipper` status so screens refetch only on change. Never the spool list itself in
status.

## Tag writing

His writer supports OpenSpool on NTAG and OpenPrintTag on ISO 15693, single format per tag,
with read-back and refusal of vendor and locked tags. Our multi-record idea (OpenTag3D +
OpenSpool + a state record) adds OpenTag3D readers and carries remaining weight on NTAG.

**Recommendation:** phase 3 ships his writer as it is (`NFC_WRITE`, `FORMAT=auto`), from the
slot menu and the lane editor. Remaining weight on the tag rides OpenPrintTag's aux region
where the tag is SLIX2, and is not on NTAG for now. The multi-record default becomes a
proposal to Dave, gated on the check the original doc required (a stock U1 and one OpenTag3D
reader accept a multi-record tag); if it passes, he adds it as `FORMAT=multi`, and we only
change the default we send.

## Phases

| Phase | Ships | Needs from Dave | Target |
|---|---|---|---|
| 1. Read | Provider row, status parse, lease, picker, who-assigns rule, slot-menu "Scan tag for this slot", reader row, toast, mock mode | Nothing to start (lanetag-assigned lanes and HelixScreen-assigned lanes both work; the consume call and lane field improve it) | 1.2 |
| 2. Remember | Registry spools in the Spoolman views, lanes linked by tracker ref, remaining weight shown | Registry + deduction + endpoints | 1.2 if Dave's lands by the 1.2 cut |
| 3. Write | "Write tag" in slot menu and lane editor, progress from `write` | Optional: a `write` RPC with JSON params | 1.2 if it fits |
| 4. Later | Box readers (CFS, ACE, U1) feed UIDs to the registry; multi-record format; per-lane LaneTag readers via `tags.lanes` | Format work | after 1.2 |

Each phase is useful alone: phase 1 already beats the plugin on non-AFC backends and colors.

## Threat check

HelixScreen adds no listener; it calls Moonraker as an authenticated client. Notes:
- **Tag text is untrusted.** `title`, `brand`, `name` come off a sticker anyone can write.
  Clamp lengths (64 chars), require valid UTF-8, accept colors only as 6 hex digits, temps
  only in the existing slot-edit ranges, before anything reaches a subject or a lane record.
- **Gcode built from user text** (`NFC_WRITE BRAND=...`): one quoting function, rejects
  newline, `;`, `#` (Klipper cuts at `#`), `=` and leading spaces; prefer a JSON RPC.
- **Any LAN client can post a scan** to `lanetag_klipper/scan` within Moonraker's auth, and a
  scan naming `slot` assigns with no tap. That is lanetag's surface, not ours; HelixScreen
  only displays what results. Worth naming to Dave.
- **The lease is a string any client can claim.** Worst case: the web prompt is suppressed
  while no screen draws a picker; the scan times out (`prompt_timeout`). Acceptable.
- **Revert:** the provider row off (one predicate) removes every native surface; the plugin
  then works as today.

## Test plan

- **Parser** `[spool_tags]`: golden status frames from a real printer (AD5X IFS, an AFC Voron,
  single toolhead) under `tests/fixtures/lanetag/`, including partial frames (Klipper sends
  changed fields only), null `last`, `write` in each state, and an old-name (`ff_nfc`) object
  list that must not detect. Ask Dave to keep matching vectors in his repo so a change on
  either side shows.
- **Who-assigns rule**: table test over backend kinds and choices with and without `lane`.
- **Mock**: none today. `lane_tags mock_reader` (`src/mock/moonraker_client_mock_lane_status.cpp`)
  covers per-lane readers only. Add `HELIX_MOCK_LANETAG=1`: publishes both objects, answers
  `printer.lanetag_klipper.{info,assign,cancel,screen}` and the `NFC_*` gcodes, and implements
  `NFC_TEST_SCAN TEXT=PLA:FF0000` (Dave's own no-reader test command) so `ctl` can raise a scan.
  Combines with every `HELIX_MOCK_AMS` mode, which exercises both assign paths.
- **Replay**: a captured scan, pick and write sequence through `HELIX_MOCK_REPLAY` for the UI
  timing (picker opens, closes on `pending` null).
- **Device**: one AFC printer and one non-AFC backend with a USB reader and lanetag-klipper
  installed; `NFC_TEST_SCAN` on the printer works without a reader.

## Open questions

**For Preston**
1. Picker unprompted on a pending scan, or toast first? (Draft: unprompted on the lease holder.)
2. Phase 2 UI: the Spoolman panel listing registry spools (one view, two trackers) or a
   smaller separate list? (Draft: the Spoolman panel.) This decides whether `SlotInfo` grows
   a tracker ref beside `spoolman_id`.
3. Generalizing `helix.dryer.native` to `helix.printer.native` and `hidden_when_native` to any
   object: OK as a plugin API change in 1.2?
4. Should HelixScreen refuse to draw its picker when the `lanetag` plugin is enabled at a
   version without the native check, or rely on Dave's release timing?

**For Dave**
1. A "consumed elsewhere" call: HelixScreen applied the scan to lane L itself; lanetag closes
   the scan, binds the UID to the spool in Spoolman (or the registry), and does not write
   `lane_data`.
2. A stable `lane` field (producer lane name) in `choices.slots` and `info.slots`.
3. RPC endpoints for `rescan`, `prompt`, `create_spool`, `write` (JSON params) and
   `write_cancel`, so screens leave the console alone and never build gcode from user text.
4. Will lanetag-helixscreen check `helix.printer.native("lanetag_klipper")` and stand down
   its picker, lease and three slot items?
5. Registry: where it lives (Moonraker DB namespace via the Klipper side, as `lane_data`
   writes today, or a Moonraker component), how deduction learns which lane feeds where his
   platforms do not know (our `filament_spools` signal record?), and the cap and pruning.
6. When HelixScreen holds the lease, can `lane_data: auto` treat it as the lane writer, so
   the timed rewrites in `lane_data.py` are not needed?

## Decision (Preston, 2026-12-12)
Registry spools may appear in the spool panel, but only once that panel is renamed to something tracker-neutral ("Filament Tracking" or "Filament Management"); it is not Spoolman-only any more. Phase 2 includes the rename (title, nav entry, settings label, docs, every locale).
