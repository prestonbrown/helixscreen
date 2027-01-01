# Spool Tags, Native LaneTag Integration: what is left

Status: tag writing and the later phase are open. Tracked in #1861.

Shipped: reading a tag, the lane picker, who assigns, the lease, pairing, and the local spool
registry (`docs/devel/FILAMENT_MANAGEMENT.md` § "Spool tags and the local spool registry"). The
wire contract is the Lane Status Surface spec and lanetag-klipper's REFERENCE.md.

## Goals

1. Recognize a spool from any tag we can see, by UID first and decoded content second.
2. Remember spools without Spoolman, with remaining weight that goes down as jobs print.
3. Write tags from what the user enters in HelixScreen, so the data travels with the spool.
4. With Spoolman present, keep it in sync without manual linking.
5. Accept a box's own reader, a network reader and a USB reader on the host.
6. lanetag-helixscreen keeps working on versions without the native integration, and stands
   down on versions with it.

Non-goals: writing Bambu or Snapmaker tags (signed, UID only); any cloud service, account or
online lookup on the read or write path; replacing Spoolman; tag codecs or reader drivers in
HelixScreen (lanetag-klipper's).

It would be a failure, even working, if identifying a spool needed an account or internet, if
the Moonraker database grew without bound, if two copies of a tag codec drifted apart, if a
vendor or format name leaked into generic code, or if "TigerTag" became a feature name or its
logo entered the repo (trademark terms).

## What we measured (2026-10-22, two ACR122U readers)

| Spool | Tag |
|---|---|
| Sunlu, eSun, Elegoo, Polymaker | none |
| Snapmaker | MIFARE Classic 1K, contents keyed |
| Bambu | two MIFARE Classic 1K, one per hub side, both read in one placement |
| Blank sticker | NTAG215, NDEF-formatted empty |

Most third-party spools ship untagged, so the main case is a bare spool plus a sticker the user
applies. Writes near the edge of the field fail transiently (APDU `6300`): a per-page retry and
a read-back fix it. A reader needs exactly one owner. The `pn533_usb` kernel driver claims an
ACR122U before `pcscd` can.

## Phase 3: tag writing

lanetag-klipper's writer supports OpenSpool on NTAG and OpenPrintTag on ISO 15693, one format per
tag, with read-back and refusal of vendor and locked tags. To build: "Write tag" in the slot menu
(hidden where the box has its own reader) and the lane editor, calling the `write` RPC with
`format: "auto"`, with progress from the `write` status. HelixScreen parses `write` and calls
nothing yet. Remaining weight rides OpenPrintTag's aux region on SLIX2 tags, and is not on NTAG.

A multi-record NTAG (OpenTag3D + OpenSpool + a state record) would add OpenTag3D readers and
carry remaining weight. Propose it to Dave only after a stock U1 and one OpenTag3D reader accept
such a tag; if they do, lanetag adds `format: "multi"` and HelixScreen changes the default it
sends.

## Phase 4: later

Box readers (CFS, ACE, U1) feeding UIDs to the registry; the multi-record format; per-lane
LaneTag readers through `tags.lanes`; a scale's weight from `lanetag_klipper.scale`.

## Open questions

- **P4.** Refuse to draw our picker when the `lanetag` plugin is enabled at a version without the
  native check, or rely on lanetag's release timing?
- **P6.** A version 2 of the feed-signal record for lanetag (below), or point Dave at
  `lane_status.current_lane` and the native objects his platforms read?
- **Dave:** with both leases live (`helixscreen` from an old plugin, `helixscreen-native`), does
  native take the writer role and suppress the plugin's picker?
- **Dave:** which platforms need the feed-signal record as a deduction input?
- **PAXX:** Preston backs lanetag-klipper there as a third RFID option beside OpenRFID. It needs
  an overlay like `64-app-openrfid` that survives firmware updates and Reset Extended, and
  lanetag's UID binding should follow PAXX's move of SpoolLink to Spoolman's native tags.
- A PN532-on-UART source; NFC-V support for OpenPrintTag; importing a registry into a Spoolman
  added later.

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
systems. Deduction does not use it: the owner reads the lane record or `lanes` (SPEC.md section
6.2). For producers of the Lane Status Surface, `lane_status.current_lane` (SPEC.md
section 2.1) is the better signal. If Dave wants the record as an input, version 2 would add
`lane_name` (the producer lane name, `tag_lane_name()`), `spool: {tracker, id}`, a signal for
one-extruder lane backends from their own current-lane field, and writing without the
HelixPrint plugin when the lanetag registry is active (open question P6).

