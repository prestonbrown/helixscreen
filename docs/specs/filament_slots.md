# Filament Slot Metadata — `lane_data` Convention

**Status**: Informational, v2.8 (2026-12). See [Changelog](#changelog).

This document describes how HelixScreen reads and writes the `lane_data`
Moonraker database namespace, the per-lane filament records OrcaSlicer and other
tools share. It is published so third parties (firmware vendors, slicers,
scales, spool trackers) can interoperate with the same records without
reverse-engineering HelixScreen's source.

HelixScreen did **not** invent this convention. Since v2.0 this document follows
the **Lane Status Surface RFC**
([prestonbrown/lane-status-spec](https://github.com/prestonbrown/lane-status-spec),
draft 0.1: the `lane_data` half, its §5, and the record fields of its reference,
Part B §7) and records where HelixScreen stands on each of its rules.

---

## 1. Overview

Moonraker exposes a per-instance JSON key/value store at
`/server/database/item`. The `lane_data` namespace, originally introduced by
[AFC (Armored Turtle Filament Changer)](https://www.armoredturtle.xyz/docs/afc-klipper-add-on/features.html),
holds one record per filament lane. OrcaSlicer reads it (it never writes back)
to pick filament presets when sending a print.

The RFC splits a lane's state in two:

- **Live state**: what the firmware reports in Klipper status objects (presence,
  the active lane, errors, and on most filament systems the spool's identity).
- **`lane_data`**: the identity half, one record per lane in the Moonraker
  database, which is what a slicer and a second screen read.

Three rules from the RFC's §5 shape everything below:

- **One writer per machine.** A producer sets `writer` and never overwrites a
  record another live producer wrote. A record with no `writer` is legacy and
  may be replaced.
- **One record per lane**, kept in step with the loaded spool. An unknown value
  is `null`, never a placeholder.
- **Ignore the key.** Keys differ between writers (§4); a reader uses the
  record's `lane` field.

### Where HelixScreen writes and where it only reads

HelixScreen keeps no lane state of its own: a lane shows what the firmware and
Moonraker hold, and an edit is written there before the screen treats it as
saved.

| Printer | `lane_data` writer | What HelixScreen does |
|---------|--------------------|-----------------------|
| AFC | AFC's plugin | Reads only. Edits go to AFC as G-code (`SET_SPOOL_ID`, `SET_COLOR`, `SET_MATERIAL`, `SET_WEIGHT`, `SET_MAP`), and AFC republishes its records. Fields AFC cannot hold (brand, name, color name, catalog pick, total weight, pressure advance, a registry spool's link) live in HelixScreen's own namespace, `helix-screen-afc-overrides`, and so does the external spool's record, which is therefore not published in `lane_data` (§4) |
| Happy Hare | Happy Hare's Moonraker component | Reads only. Edits go to the gate map with `MMU_GATE_MAP`. Fields the gate map cannot hold live in `helix-screen-hh-overrides`, and so does the external spool's record, which is not published in `lane_data` (§4) |
| OpenAMS with `[openams_spoolman]` | The component (a namespace Moonraker protects from clients) | Reads only. Edits go through the component's `server.openams_spoolman.edit` endpoint, and each bay's spool comes from the component's own status, since its records are one per tool, not per bay |
| AD5X IFS on Kiln OS, plugin API 1.12 or later | Kiln's `kiln_lanes` component | Reads only. Every edit goes through `IFS_SET_MATERIAL` with type, color, spool id, vendor, name, a product's Orca filament id and a bed temperature someone set, and Kiln rewrites the record. Fields Kiln cannot hold live in `helix-screen-ifs-overrides`, and so does the external spool's record, which is not published in `lane_data` (§4) |
| ACE on the ACEPRO driver, lane sync on (`moonraker_lane_sync_enabled`, the default in current releases) | ACEPRO, unsigned | Reads and writes nothing there. ACEPRO writes every slot's record when its inventory changes, at Klipper start and at the end of a print, over whatever is there, and deletes any other `lane<N>` key. Edits go to the driver with `ACE_SET_SLOT` (color, material, nozzle temperature). Everything else, a Spoolman link included, lives in `helix-screen-ace-overrides`, and so does the external spool's record, which is not published in `lane_data` (§4). When the sync is switched on or off, HelixScreen copies its own records to the other place and leaves the old ones |
| CFS, AD5X IFS (other firmware, Kiln before 1.12), QIDI Box, Snapmaker U1, ACE (except as below), tool changers, OpenAMS without the component | HelixScreen | Writes the record, after writing what the firmware holds (color, material and the like) with the printer's own commands. On ACE and the QIDI Box, a slot nobody edited gets a **firmware copy** (below) |

The HelixScreen namespaces for AFC, Happy Hare, Kiln and ACEPRO hold records of the same
shape (§3), narrowed to the fields their firmware cannot hold; a spool id,
material or color found there is ignored, because the firmware's value wins.
AFC's are keyed by lane name, `name:<lane>` (a dot written `%2E`), with the
external spool under `bypass`, so a record follows its lane when AFC's units
change.

### Firmware copies

An ACE hub knows the material and color of a tagged spool, and a QIDI Box those
set for each slot, but neither writes `lane_data`. So a slot nobody has edited gets a record holding what the hub
states, marked `helix_firmware_copy: true`. HelixScreen is its only writer.

- **It states nothing a user chose.** A reader that keeps users' choices apart
  from firmware readings must not take a copy for a choice. HelixScreen never
  reads one back as the lane's record. A reader that only wants to know what is
  in the lane, such as a slicer, uses it like any other record.
- **It follows the hub.** HelixScreen compares it with the hub's reading every
  10 seconds, rewrites it when the material or color differs, and deletes it
  when the slot is empty, the hub states no material, or the slot is gone. A QIDI
  Box slot changed to a filament id nothing explains loses its copy too, and a Box
  count of 0 takes every copy back.
- **It never carries a hub's fill-in.** ACEPRO states `Unknown` and black for a
  slot nobody set, and GoKlipper can state `PLA` and black with `source: 3`
  (neither a tag, `1`, nor a user, `2`). Neither is copied.
- **It can outlive the hub.** Only a HelixScreen driving the hub deletes copies.
  Unplug or replace an ACE, or take a QIDI Box out of the printer's config, and its last copies stay until something writes or
  deletes those keys.
- **It yields to any other record,** a blank one included. ACEPRO's lane sync
  replaces a copy with its own unsigned record; HelixScreen then leaves that
  lane alone, so the two never take turns.
- **A real record replaces it.** An edit writes a whole record without the key.
- **Only HelixScreen's signature makes it a copy.** The key counts only with
  `writer: "helixscreen"`. A client that rewrites a copy signs the record itself
  and SHOULD drop the key; if it carries the key through, HelixScreen reads the
  record as that client's and neither rewrites nor deletes it. A user's edit in
  HelixScreen over an unsigned record writes a whole record without the key.

### Producer or interactive client

The RFC (its §5) separates passive sources, such as tag readers and spool
tracker syncs, which hand what they learn to the machine's producer, from
interactive clients, where a user edits a lane. HelixScreen is an interactive
client on every printer:

- **Where the filament system has a producer** (AFC, Happy Hare, OpenAMS with
  the component, Kiln OS from plugin API 1.12), HelixScreen sends edits through that producer's own commands
  and writes no lane records, as the table above says.
- **Where the firmware publishes no lane surface** (the table's last row),
  HelixScreen acts as the producer to fill the gap, for `lane_data` only. It
  sets `writer` to `helixscreen` and follows the RFC's record rules (§3, §5). It
  publishes no `lane_status` object, which needs a Klipper module.
- **A producer of the RFC's `lane_status` object** that no HelixScreen backend
  knows gets HelixScreen's Lane Status backend
  (`include/ams_backend_lane_status.h#AmsBackendLaneStatus`). The producer owns
  every record there: HelixScreen writes no `lane_data`, refuses lane edits,
  and offers Load and Unload only when a `controller` producer lists them.
- **A status-only producer wrapping a system HelixScreen reads natively**, such
  as Z-Mod's AFC-shaped objects on an AD5X IFS or the Creator 5, leaves the
  printer to HelixScreen's own backend (the RFC's §4), and HelixScreen stays the
  writer for that printer's records. A record whose `writer` names another
  producer is still never overwritten, and an edit to that lane is refused
  (§5).

The RFC's `afc` profile, the AFC-named objects that make Mainsail and Fluidd
draw a panel, is a transition profile for status-only producers, and new
producers do not put "AFC" in their own names. HelixScreen does not rely on
either: it tells real AFC from such a producer by the objects around it, as
above.

The convention is permissive in what it carries:

- No schema enforcement. Readers parse what they understand and ignore the rest.
- No locking. The writer rule (§5) is what keeps two writers apart.
- `scan_time` (ISO-8601 UTC) records the last write.

---

## 2. The `lane_data` convention

### Origin and consumers

| Project | Role | Reference |
|---------|------|-----------|
| AFC | Originator, writes from its Klipper plugin | [AFC docs](https://www.armoredturtle.xyz/docs/afc-klipper-add-on/features.html) |
| Happy Hare | Writes from its Moonraker component (components/mmu_server.py, `push_lane_data`), with the `vendor_name` / `name` keys the RFC adopted | Happy Hare source |
| OrcaSlicer 2.3.2+ | Reader only (filament preset sync) | [MoonrakerPrinterAgent.cpp, PR #12086](https://github.com/OrcaSlicer/OrcaSlicer/pull/12086) |
| HelixScreen | Reader everywhere; writer where §1 says | `src/printer/filament_slot_override_store.cpp` |

OrcaSlicer 2.5.0 through 2.5.2 (verified at 2.5.2) read `lane`, `color`,
`material`, `bed_temp`, `nozzle_temp` and a string `filament_id`, and selects the
preset carrying that id
([PR #14423](https://github.com/OrcaSlicer/OrcaSlicer/pull/14423)). 2.3.2
through 2.4.x read the same fields except `filament_id`. Orca reads `lane_data`
first; only when the namespace yields no record does it read Happy Hare's `mmu`
object and then, since 2.5.0, a Creality CFS `box` object. It writes nothing
back.

### Moonraker endpoint

Fetch the whole namespace:

```
GET /server/database/item?namespace=lane_data
```

Response shape:

```json
{
  "result": {
    "namespace": "lane_data",
    "value": {
      "lane1": { "lane": "0", "color": "#FF5500", "material": "PLA", ... },
      "lane2": { "lane": "1", "color": "#10A0E0", "material": "PETG", ... }
    }
  }
}
```

Per-key get / post / delete:

```
GET    /server/database/item?namespace=lane_data&key=lane1
POST   /server/database/item      # body: { namespace, key, value }
DELETE /server/database/item      # body: { namespace, key }
```

### Top-level shape

One JSON object keyed by a per-lane identifier. **The key is advisory; the
record's `lane` field is authoritative** (the RFC's S3). Keys vary in the wild
(the RFC's reference, V-S3, and §4 below), so a reader recovers a lane's index from
`lane` and never by parsing the key. This is how OrcaSlicer reads the namespace:
its MoonrakerPrinterAgent.cpp iterates the values and never inspects a key.

Non-record siblings may sit in the namespace (`seated`, another tool's
`source`). A reader skips any value that is not an object or has no parseable
`lane`, rather than erroring. HelixScreen reads any record with a parseable
`lane` whatever its key.

---

## 3. HelixScreen's record

A record HelixScreen writes follows the RFC's §5 and the field table of its
reference, Part B §7:

```json
{
  "lss_version": "0.1",
  "writer": "helixscreen",
  "lane": "0",
  "lane_name": "lane1",
  "loaded": true,
  "color": "#1A1A1A",
  "colors": null,
  "color_mode": "solid",
  "material": "ASA",
  "filament_type": "ASA-GF",
  "vendor_name": "Polymaker",
  "name": "PolyLite ASA-GF",
  "spool_id": 42,
  "spoolman_filament_id": 55,
  "filament_id": null,
  "bed_temp": 90,
  "nozzle_temp": 250,
  "remaining_weight_g": 850.0,
  "total_weight_g": 1000.0,
  "scan_time": "2026-11-07T12:34:56Z",
  "helix_color_name": "Black"
}
```

Every key in the table below is written on every record; a value HelixScreen
does not know is `null` (the RFC's V-S2), never `""`, `0` or a placeholder.
`spool` and the `helix_`-prefixed keys (the RFC's V-S1) are written only when
they hold a value.

### Field reference

| Field | Type | Meaning |
|-------|------|---------|
| `lss_version` | string | `"0.1"`, the RFC's record version. |
| `writer` | string | `"helixscreen"`. See §5 for what HelixScreen does with another writer's name. |
| `lane` | string | The 0-based lane index, as a JSON string (OrcaSlicer drops a numeric `lane`). Negative values are never written and are rejected on read. |
| `lane_name` | string | The record's key, `laneN` or `T<n>` (§4), or `"bypass"` on the external spool's record. A record with `"bypass"` here belongs to no physical lane, whatever its `lane` says. |
| `loaded` | bool or null | Whether a spool is in the lane; `null` when the lane has never reported. |
| `color` | string or null | `#RRGGBB`. Pure black `#000000` is a color, not an unset one. |
| `colors` | list or null | Every color of a multi-color filament, in order, each `#RRGGBB`, with `color` equal to the first. `null` for one color. A list of fewer than two is read as one color. |
| `color_mode` | string or null | How the colors run: `"solid"` (one color), `"gradient"` (the color changes along the filament's length; Spoolman's `multi_color_direction` `longitudinal`) or `"coaxial"` (the colors run side by side the whole length, as in dual-color silk; Spoolman's `coaxial`). `null` when there is no color, and `null` beside one color from a writer that does not know the count (a firmware mirror): a reader then keeps a list another source holds. The lane spec's names (the Lane Status Surface RFC's REFERENCE.md, which carries the same two fields and `SET_COLOR ... COLORS= COLOR_MODE=`). |
| `material` | string or null | The **slicer-matchable** type. Without a `filament_id`, OrcaSlicer matches a lane to a preset by this string alone. Since 2.5.1 a type no preset carries falls back to its material family's Generic preset (`Generic <family> @System`), and a type outside every family to the first compatible Generic preset, whatever its material. Before 2.5.1 a type no preset carries became the first visible preset, usually PLA. A lane with no `material` reads as empty. So HelixScreen writes the exact library type or its base polymer, and with neither in the library the type as the user or firmware states it (`PEEK`), as AFC and Happy Hare do, with `filament_id` `null`. It is `null` for no type, a placeholder (`?`, `unknown`, `none`, `n/a`) and a type the user's `orca_type_map` maps to `""`. |
| `filament_type` | string or null | The precise type the user chose (`ASA-GF`, `PLA Silk`), which `material` may have reduced for matching. |
| `vendor_name` | string or null | Manufacturer. |
| `name` | string or null | Product name. |
| `spool_id` | int or null | Spoolman spool id. In a record with no `writer` whose `sku` is the same number, it is the tag's SKU (ACEPRO's lane sync), and HelixScreen reads no spool from it. `null` on a lane linked to a registry spool (`spool`). |
| `spool` | object | `{"tracker": "local", "id": "7"}` when the lane is linked to a spool of the printer's own spool registry (lanetag-klipper's `local_spools`), the id a string. Read only when the record states no `spool_id`. Absent otherwise. |
| `spoolman_filament_id` | int or null | The Spoolman filament record behind `spool_id`. |
| `filament_id` | string or null | OrcaSlicer's filament id. On a lane linked to a Spoolman spool whose filament carries the `orca_filament_id` extra (the RFC's §6), HelixScreen writes that id, since the tracker wins on identity, and marks it with `helix_filament_id_source: "spoolman"` (`"local"` for a registry spool). Otherwise it writes the id its catalog records for the user's catalog pick when no other product carries the same id. With no pick, it writes the id of the catalog product whose brand, name and material the spool states exactly, setting aside only the brand and plain color words ("White Rapid PLA+" by Elegoo is Elegoo Rapid PLA+), and marks it `helix_filament_id_source: "name"`. A material more exact than the product's type needs the same word in the name ("PLA+" with "PLA White" is no match), and a non-Latin letter in the name or material means no match. Failing all of these, it writes the id of the material family's Generic preset, the same `Generic <family> @System` preset OrcaSlicer's own fallback targets, and marks it `helix_filament_id_source: "generic"`; that names the material, not a product. With no Generic preset for the family the field is `null`. It never picks a near or partial name match, and never writes a Bambu `GF*` code or a numeric value. |
| `bed_temp`, `nozzle_temp` | int or null | Celsius. From the user's entry, the linked spool's filament, or HelixScreen's material table, in that order; a range is written as its midpoint. |
| `remaining_weight_g`, `total_weight_g` | number or null | Grams. |
| `pressure_advance` | number or null | Klipper's linear pressure advance K in seconds for the spool in this lane, rounded to 4 decimals. Never a nonlinear model's value; writers MUST NOT put `linear_advance` here. A value outside 0 to 2 is read as unset. |
| `pressure_advance_source` | string or null | Where the K came from: `"spoolman"`, `"calibration"` (a tuner or printer measured it), `"tag"` or `"user"`. Written with a K. |
| `pressure_advance_nozzle_mm` | number or null | Nozzle diameter in millimeters the K was found with. A consumer SHOULD NOT apply the K on a nozzle of another size; absent means unknown, and the K applies. One K per lane, not a map per size. |
| `scan_time` | string | ISO-8601 UTC, second precision, stamped on every write. |
| `helix_color_name` | string | The color's own name (`"Galaxy Black"`). A name made only of HelixScreen's derived color vocabulary (`"Dark Gray"`) is read as absent and recomputed from `color`. |
| `helix_catalog_id`, `helix_product_name` | string | The HelixScreen catalog product the user picked. |
| `helix_spoolman_vendor_id` | int | The Spoolman vendor id. |
| `helix_filament_id_source` | string | `"spoolman"` when `filament_id` came from the linked Spoolman spool, `"local"` when from the linked registry spool, `"name"` when the spool's brand and name state one catalog product exactly, `"generic"` when it is the family's Generic preset (above). |
| `helix_fingerprint` | string | The spool identity HelixScreen's swap detection last observed (§6). Not filament metadata; carry it through unchanged on a rewrite. |
| `helix_spool_link` | string | `"adopted"` when the record's `spool_id` came from a link set outside HelixScreen (a tag reader or the firmware) rather than a user edit, so a later outside link to another spool replaces it. Absent on a spool the user picked. |
| `helix_cleared_over` | object | `{"filament_type": "PLA", "color": "#8C8C89"}`. The user cleared the lane on firmware that cannot store "nothing" (Z-Mod on the Creator 5 always holds some type in some color), and this is what the firmware stated then. HelixScreen shows the lane as unset while the firmware still states exactly this pair; any other pair, or an edit, ends it and the key is dropped. Absent otherwise. |
| `helix_firmware_copy` | bool | `true` beside `writer: "helixscreen"` on a copy of the firmware's reading for a lane nobody edited (§1 "Firmware copies"). Not a user's choice. Without that signature it means nothing. Absent on every other record. |
| `helix_external` | bool | How 1.1 beta builds marked the external spool's record. No longer written; `true` is still read as `lane_name: "bypass"`. |
| `helix_translucent` | bool | Whether the filament is translucent or clear, beside a `color`. `color` stays `#RRGGBB` for every reader. HelixScreen also reads an 8-digit `#RRGGBBAA` `color` from another writer as translucent when its alpha is below `FF`, and that alpha outranks a `helix_translucent: false` beside it, which another writer would not have updated. A record without either says nothing about it. |

### Reading records HelixScreen did not write

HelixScreen reads any record, its own older ones included, and accepts the
spellings writers have used: `filament_type`, then `helix_material`, then
`material` for the type; `vendor_name` or `vendor`; `name` or `spool_name`;
`helix_color_name` or `color_name`; `spoolman_filament_id` or
`helix_spoolman_filament_id`, and a **numeric** `filament_id`, which is Happy
Hare's way of writing Spoolman's filament id. A string `filament_id` is
another tool's Orca id and is read back only from HelixScreen's own record with
`helix_filament_id_source: "spoolman"` or `"local"`.

---

## 4. Key mapping and indexing

The outer DB key and the inner `lane` field are two distinct indices for the
same slot. The **inner field is always 0-based and authoritative**; the outer
key's base depends on the writer's key style.

| Key style | Outer DB key | Outer base | Inner `lane` field | Example for slot 0 | Written by |
|-----------|--------------|------------|--------------------|--------------------|------------|
| `laneN` | `"lane" + (i+1)` | 1-based | `std::to_string(i)` (0-based string) | key `"lane1"`, field `"0"` | HelixScreen (filament systems), AFC before its virtual-tools firmware |
| `laneN` (0-based) | `"lane" + i` | 0-based | `str(gate)` (0-based string) | key `"lane0"`, field `"0"` | Happy Hare (components/mmu_server.py `push_lane_data`) |
| `T<n>` | `"T" + i` | 0-based | `std::to_string(i)` (0-based string) | key `"T0"`, field `"0"` | HelixScreen (tool changers), Mainsail #2510, AFC since its virtual-tools firmware |

The `laneN` style matches AFC's on-disk layout (AFC labels its lanes `lane1`,
`lane2`, … in its own config — that config naming is unaffected by AFC's move
to `T<n>` *keys*, which is a `lane_data` change only). The `T<n>` style matches the tool-index naming
Mainsail and OrcaSlicer use (`T0`, `T1`, …). **Both styles carry the identical
0-based stringified inner `lane` field** — the only difference is the outer key
and its base, which readers treat as opaque. Happy Hare's `lane1` is gate 1,
HelixScreen's `lane1` is slot 0; the two never share a printer's namespace,
because HelixScreen writes no records for a Happy Hare backend (§1).

Why a tool changer uses `T<n>`: Mainsail's Spoolman + toolchanger integration
(PR #2510) writes its records keyed `T<n>`. A HelixScreen tool changer that
also wrote `laneN` for the same slot would produce **two records with the same
inner `lane`**, and OrcaSlicer would show whichever key sorts first (§8). Converging on the `T<n>` key makes the two writers overwrite
one shared key instead of colliding.

### The external / bypass spool lane

Where HelixScreen is the `lane_data` writer (§1), it publishes the external
(bypass) spool as a lane of its own, outer key in the writer's normal style for
its index and `lane_name: "bypass"`, so a slicer can offer it beside the physical bays. This is what
makes "print this single-tool file from the external spool" a *selectable*
choice rather than an error.

**On AFC, Happy Hare, and Kiln OS from plugin API 1.12, the external spool is
not in `lane_data`.** Another producer writes that namespace and publishes no
external entry, so HelixScreen keeps the record in its own namespace (§1),
where a slicer does not read it.

The index:

| Printer | Inner `lane` of the external spool |
|---------|------------------------------------|
| No filament system | `"0"`, the only lane |
| CFS on stock Creality firmware | `"16"`, past the four units the firmware allows, whatever is connected |
| CFS on a community Kalico port | the index the firmware states for its external slot, one past the last physical slot |
| Others with a bypass | one past the last physical slot (`lane5` beside `lane1`–`lane4`) |

Rules:

- **Written by HelixScreen only.**
- **Identity-gated.** A record with no Spoolman id, no material, and no picked
  color (default-gray) clears the lane instead of publishing a phantom tray;
  pure black is a real pick.
- Backends with no bypass capability (`supports_bypass` false) never publish
  one. There is no external feed to select.

HelixScreen's writer produces the key via
`format_lane_key(i, style)` (`"T"+i` for Tool, `"lane"+(i+1)` for Lane) and the
inner field via `std::to_string(i)`. Readers recover the 0-based slot index
from the inner `lane` field and use it as the canonical identifier; the outer
key is opaque.

Negative values in the inner `lane` field are rejected on read. OrcaSlicer
skips them too, in its own `fetch_moonraker_filament_data`.

---

## 5. The writer rule and what a lane shows

### Writing

- HelixScreen writes `lane_data` only on the printers §1 names it the writer
  for, and only after the firmware fields of an edit have gone to the firmware.
- **It never overwrites a record whose `writer` names another producer**
  (the RFC's S2). An edit aimed at such a lane is refused, and the screen says
  so; nothing is queued to retry. A record with no `writer`, which includes
  every record older tools and older HelixScreen builds wrote, is legacy and
  HelixScreen may replace it.
- A record is written whole, one key per lane, so edits on different lanes
  never race. A write that fails is reported where the edit was made and is not
  retried later; HelixScreen keeps no local copy to retry from.

### Reading

HelixScreen reads each namespace it uses (`lane_data`, or its own namespace for
AFC, Happy Hare, Kiln OS and ACEPRO, §1)
when it connects, after each of its own writes, and every 10 seconds, since
Moonraker sends no notification when a database key changes. So a second
screen, Mainsail, a scale or a slicer that rewrites a record is seen within
about 10 seconds.

### What a lane shows

For each field, a lane shows the first of these that has a value:

1. an edit made on this screen whose write has not been confirmed yet;
2. what the firmware reports;
3. the `lane_data` record (or the AFC / Happy Hare namespace);
4. Spoolman's details for the spool the lane is linked to.

The linked spool is the one the edit, the firmware or the record names, in that
order. Spoolman's details count only for that spool: a Spoolman record for any
other id fills nothing. Weights follow the same order except that Spoolman's
remaining weight ranks above the firmware's and the record's, and HelixScreen's
own consumption meter fills a weight nothing else states.

An edit stays "unconfirmed" until a firmware report or a record read states the
same value, until its write fails, or for 30 seconds, whichever comes first. In
the last two cases the lane goes back to what the printer holds. A field the
edit clears shows what the printer holds at once.

A tool reading these records does not need to follow this order; it is
documented so third parties know why HelixScreen shows what it shows.

---

## 6. Hardware-event clearing

HelixScreen clears what it wrote about a lane when the hardware shows that the
*physical* spool in it has changed, so details of a spool that is gone do not
survive a swap nobody re-entered.

### The insert rule

One rule decides what a spool going into a slot does to the slot's record
(`prestonbrown/helixscreen#1710`). It is judged on **evidence**: what the
hardware physically read off the spool now in the slot, compared against what
it read off the one before.

| Evidence | What counts |
|----------|-------------|
| Tag UID | A per-spool tag identifier nobody can set through the UI (Snapmaker `CARD_UID`). A reader that has finished with a spool and found no tag counts too: it says the spool is untagged. |
| Material and color | Values decoded from the spool's tag in this insert. A value the firmware remembers across inserts (a color set on the printer's own menu, a saved slot table) is **not** a reading of the new spool. |
| Binding | A spool id the firmware names for the lane (AFC, Happy Hare, CFS flat schema). |

| Verdict | When | What happens |
|---------|------|--------------|
| Different spool | The tag UIDs differ, or a finished read finds a tag where the previous spool had none or none where it had one; or, with no UID on either side, any of material or color read on both sides differs; or the firmware names a different spool id | HelixScreen drops what described the previous spool: an unconfirmed edit, the Spoolman details, the metered weight and the record it wrote. The firmware's own reading stays and paints the lane. Nothing is written to firmware, which already holds the new spool's reading. |
| Same spool | The tag UIDs match; or, with no UID on either side (or a read not yet finished), material **and** color both match | Everything is kept, silently. Two spools of one material and color are interchangeable; a change of manufacturer between them is the user's to correct. |
| No evidence | Anything less, including every untagged spool | Everything is kept, and HelixScreen shows a non-blocking "same spool?" notice whose Clear button runs Clear Spool. The notice is not shown for a slot with no details to clear. |

Materials compare without case or surrounding whitespace; colors compare as
exact RGB. A family match (`PLA` against `PLA-CF`) is a different spool. A
backend that reads no color reports none, never its no-color sentinel as an
RGB, and a multi-color spool contributes its primary color, the one the slot
paints. The verdict does not depend on
the print state: when the hardware says the slot holds a different spool,
keeping the old details would describe a spool that is gone, so a runout
reload mid-print clears too. The "same spool?" notice alone is withheld on
the slot feeding the print, because the Clear Spool it offers is refused
there.

Continuous swap detection is the same rule applied without an insert edge.
Backends whose hardware re-reads a tag while the slot stays occupied compare
each reading against the stored one (the fingerprint below) and treat a change
exactly as a different-spool verdict, so the fingerprint must be built from
the same evidence fields: a fingerprint that includes a field the rule
ignores would call a same-spool insert a swap.

### Per backend, under the insert rule

| Backend | Tag UID | Material and color read off the spool | Binding | Verdict for an untagged insert |
|---------|---------|----------------------------------------|---------|-------------------------------|
| Snapmaker U1 | `CARD_UID` | From the tag | - | No evidence |
| CFS | - | `material_type` and `color_value` from the RFID lookup, when a tag was read | Flat schema only | No evidence |
| QIDI Box | - | The filament and color table ids from the tag; the vendor id is not evidence | - | No evidence |
| ACE | - | From the tag, for tagged spools only | - | No evidence |
| AD5X IFS | - | None: the IFS color and type are firmware memory, set on the printer's menu | - | No evidence |
| AFC | - | None | Per-lane `spool_id` | No evidence, unless the plugin names a different spool |
| Happy Hare | - | None: the gate map is user-maintained | Per-gate `spool_id` | No evidence, unless the MMU names a different spool |
| OpenAMS | - | None: the manager reports only `ready` and `loaded` | - | No evidence |
| Tool changer | - | - | - | No insert signal; the rule never runs |

Two rows carry caveats the table cannot hold. Every AD5X IFS insert is No
evidence; one its port sensor sees raises the notice, and one inferred only
from `Adventurer5M.json` (no port sensor) raises none. Stock CFS waits up to 3
frames for the RFID probe before judging an insert. The
wait does not count down while the box is busy and the probe is deferred; it
restarts when the probe runs. A finished read (`vender` past `"unknown"`) that
restates the pulled spool's material and color is the same spool, and stays
silent.

Clearing is a `DELETE` on the slot's `lane_data` key. The first observation
after startup establishes the baseline fingerprint and is NOT treated as a
swap; otherwise every app launch would wipe overrides. For backends whose
fingerprint is hardware-read (Snapmaker `CARD_UID`, CFS and QIDI composites),
the baseline travels with the record as `helix_fingerprint` (§3), so the first
observation after a restart is a comparison against the stored value: a match
is the same spool, a mismatch is a swap made while HelixScreen was not running
and clears the record. Records without the key, including everything written
before it existed, keep the first-observation-is-a-baseline rule.

Where the firmware holds the spool's identity, it decides what an eject keeps
(AFC's per-lane `remember_spool`, Happy Hare's gate map, the CFS and ACE
units' own tables); HelixScreen shows the result. A lane with
`remember_spool` off that empties drops HelixScreen's AFC namespace record too.
A firmware-reported *different* positive `spool_id` is the firmware's link and
the lane follows it on any backend.

Third-party writers do **not** need to implement this behavior. It is
documented so readers understand why a record HelixScreen wrote may disappear.

---

## 7. Third-party adoption

### If you want to read records

Fetch the namespace in a single GET:

```
GET /server/database/item?namespace=lane_data
```

Iterate the returned object. For each value:

1. Confirm it's a JSON object.
2. Read `lane` (string or integer). Reject negative values.
3. Pull whichever fields you need (`color`, `material`, `vendor_name`,
   `spool_id`, `bed_temp`, `nozzle_temp`, etc.).
4. Silently ignore any keys you don't recognize — the namespace is shared
   and future schema extensions are expected.

The `scan_time` field is your conflict-avoidance signal: if you cache records
locally, compare `scan_time` to your cached copy before overwriting.

### If you want to write records

Follow the RFC's §5. A minimal record, as `POST /server/database/item`:

```json
{
  "namespace": "lane_data",
  "key": "lane1",
  "value": {
    "lss_version": "0.1",
    "writer": "my-tool",
    "lane": "0",
    "lane_name": "lane1",
    "loaded": true,
    "color": "#1A1A1A",
    "material": "ASA",
    "vendor_name": "Polymaker",
    "name": "PolyLite ASA",
    "spool_id": 42,
    "bed_temp": 90,
    "nozzle_temp": 250,
    "scan_time": "2026-11-07T12:34:56Z"
  }
}
```

Guidelines:

- **Set `writer`, and respect another one.** Do not overwrite a record whose
  `writer` names another live producer; a record with none is legacy and may be
  replaced. HelixScreen follows the same rule, so a record you stamp is never
  overwritten by it.
- **Always emit `lane` as a string.** OrcaSlicer requires it and drops a
  numeric one.
- **Emit a slicer-matchable `material`.** A string outside OrcaSlicer's
  material families resolves to the first compatible Generic preset, whatever
  its material (wrong temperatures), so reduce a type to its family where it
  has one and put the precise type in `filament_type`. Send a type with no
  family as it is: `null` reads as an empty lane.
- **Write `null` for unknown values**, never `""`, `0` or `"NONE"`.
- **Use `vendor_name` and `name`**, Happy Hare's keys, which the RFC adopted.
- **Stamp `scan_time`** on every write, ISO-8601 UTC with second precision.
- **Keep one key per lane.** OrcaSlicer shows one record per `lane`, the one
  whose key sorts first, so a second key for the same lane can hide the current
  record (§8). The RFC has not settled a key style yet (its unresolved question
  5); HelixScreen uses `laneN` (1-based key) for filament systems and `T<n>`
  (0-based key) for tool changers, and the `lane` field is 0-based either way
  (§4).
- **Prefix your own keys** with your tool's name (the RFC's V-S1), and carry a
  record's `helix_`-prefixed keys through unchanged when you rewrite it, except
  `helix_firmware_copy`, which only HelixScreen writes (§1).

---

## 8. Interoperating readers and writers

`lane_data` is a **shared, cooperative namespace**: several tools write to it
and several read from it, with no central coordinator. This section documents
the three-way contract as ground truth — every claim below was verified against
the tools' source, **not** their PR or release descriptions (a PR broadening a
TypeScript type is not evidence the wire format changed). When in doubt,
re-verify against the cited source lines rather than this table.

### Writers

| Writer | Key style | Notes |
|--------|-----------|-------|
| **HelixScreen** | `T<n>` on tool changers, `laneN` otherwise | `format_lane_key(i, style)` in `filament_slot_override_store.cpp`. Style is derived from the AMS type (`lane_key_style_for`), not hardcoded per backend. |
| **AFC** (AFCProject) | `T<n>` since the virtual-tools firmware (DEV 2026-08, Klipper-Add-On #832); `laneN` before | AFC_lane.py `send_lane_data` writes one record **per T(n) mapping**, so a multi-mapped lane appears once per tool. Inner `lane` field is the tool number string. See below. |
| **Happy Hare** | `laneN`, 0-based (`lane0` for gate 0) | components/mmu_server.py `push_lane_data`; also emits `vendor_name` / `name` / `filament_id` inner fields, `filament_id` being Spoolman's numeric filament id. |
| **Mainsail #2510** | `T<n>` | Writes `lane_data` records for plain Spoolman + tool changer setups, keyed by tool (`T0`, `T1`, …). This is why HelixScreen tool changers converge on `T<n>`. |

#### Shipped: AFC moved from `laneN` to `T<n>` (virtual-tools firmware)

**Status: on upstream `DEV` as of 2026-08-16** (Klipper-Add-On #832, which
also became the 1.3 release line). Verified in AFC's own source: AFC_lane.py
`send_lane_data` now iterates `_mapped_keys()` and POSTs one record per `T(n)`
currently mapped to the lane, keyed by that `T(n)` — a lane mapped to
`T16,T17` produces two records with identical contents. A lane-name key cannot
express that, which is why the key changed. The inner `lane` field changed
meaning with it: it now carries the **tool number** string
(`key.replace("T", "")`), not a lane index. Stale `T(n)` keys are removed
incrementally when no lane claims them anymore (`_sent_lane_data_keys`), in
addition to the boot-time full-namespace wipe (AFC.py `delete_lane_data`).

Same firmware, same records: #808 adds `vendor_name`, `name`, and
`initial_weight`, using Happy Hare's spelling for the first two. That closes
the gap where Spoolman knows a lane's brand but `lane_data` only carried its
material.

Consequences, in order of importance:

1. **Readers that join on the inner `lane` field are unaffected on 1:1
   mappings** — tool *n*'s record says `"lane": "<n>"`, which is where a
   sequential mapping put it anyway. Upstream verified OrcaSlicer's filament
   sync still works against this shape. On remapped or virtual-tool setups the
   tray grid follows the *tool* numbering, which is the correct behavior for a
   slicer-side view.
2. **A reader must not treat a `T(n)` outer key as a lane name.** A reader
   that bootstraps its slot model from the namespace's keys would create
   "slots" named after tools. HelixScreen's live-data reader resolves `T(n)`
   keys through the tool mapping the firmware reports in its status objects,
   and parks (replays later) any payload that arrives before a mapping does.
   Its record reader (`from_lane_data_record`) is key-agnostic, and HelixScreen
   writes no `lane_data` records on AFC printers (§4).
3. **The upgrade window is self-clearing.** The boot-time
   `delete_lane_data()` removes every key in the namespace before
   republishing, so stale `laneN` records cannot linger alongside new `T<n>`
   ones and produce the duplicate-tray collision described in §8.
4. **Key-space overlap with tool-changer writers.** `laneN` and `T<n>`
   previously kept AFC and the tool-changer writers (Mainsail, HelixScreen) in
   disjoint key spaces. With AFC on `T<n>`, an AFC lane and a tool-changer slot
   with the same index become the *same key*, and AFC's boot-time delete will
   remove a foreign `T<n>` record. Unlikely to bite in practice (an AFC user is
   not also running a tool-changer writer on the same printer) but it is a
   failure mode that did not exist before.

### Readers

| Reader | Behavior (verified against source) |
|--------|-----------------------------------|
| **OrcaSlicer** (2.5.2) | `MoonrakerPrinterAgent::fetch_moonraker_filament_data`, in OrcaSlicer's own MoonrakerPrinterAgent.cpp (not in this repo). **Key-opaque**: iterates the namespace's values and never reads the outer key; the slot index comes from the inner `lane` field. The inner `lane` **must be a JSON string**: `safe_json_string()` is `is_string()`-guarded with no coercion, so a record with an integer `lane` is silently dropped. **No deduplication**: every record becomes a tray, and `build_ams_payload` binds each slot to the first tray with that `lane`, in nlohmann's alphabetical key order. Color parsing (`normalize_color_value`) strips a leading `#`, so `#RRGGBB` is fine. Orca does not read Spoolman or the `gcode_macro` namespace. |
| **HelixScreen** | `reload_async` in `filament_slot_override_store.cpp`, at connect, after each of its own writes and every 10 seconds. **Key-agnostic**: reads any record whose inner `lane` parses, regardless of outer key. **Canonical-preferring on duplicates**: when two keys describe the same lane, keeps the record whose key is canonical for this backend's own style. This is order-independent and agrees with Orca's alphabetical first-wins in every case that can occur. |

### The collision rule

Because Orca keys off the **inner** `lane` field and does **not** dedup, two
records that share the same inner `lane` under two different outer keys (e.g. a
stale `lane1` and a fresh `T0`, both `"lane": "0"`) leave Orca showing **one
of them, chosen by key order**: `"T0"` sorts before `"lane1"`, so Orca shows the
`T0` record. When the record that sorts first is the stale one, the slot shows
stale data with no sign of the other record.

The fix is not on the reader side (readers cannot know two keys mean one slot):
**writers must converge on one key style per slot.** HelixScreen does this by
writing `T<n>` on tool changers (matching Mainsail), and by writing a slot whose
record it read under another key back under that key. Two third parties that keep
rewriting different keys for the same slot will produce a permanent duplicate that no
reader can resolve. The RFC's writer rules remove the second writer instead: a
tag reader or tracker sync hands its data to the producer rather than writing
its own record (§1).

---

## 9. Reference implementations

| Project | File | Role |
|---------|------|------|
| HelixScreen | `src/printer/filament_slot_override_store.cpp` | Reader, and writer where §1 says. `to_lane_data_record` / `from_lane_data_record` for the record shape; `reload_async` / `save_async` / `clear_async` for namespace I/O. |
| OrcaSlicer 2.5.2 | OrcaSlicer's own src/slic3r/Utils/MoonrakerPrinterAgent.cpp (`fetch_moonraker_filament_data`, `build_ams_payload`) | Reader (filament preset auto-sync on print send). Canonical reference for AFC-standard field semantics. 2.3.2 through 2.4.x read the same fields except `filament_id` (§2). |
| AFC (Armored Turtle) | Klipper plugin | Native writer. See [AFC docs](https://www.armoredturtle.xyz/docs/afc-klipper-add-on/features.html). |
| Happy Hare | components/mmu_server.py (`push_lane_data`) | Native writer. Writes `lane_data` records keyed with `vendor_name` / `name` / `filament_id`. OrcaSlicer prefers this Moonraker source over the live `mmu` Klipper object (`fetch_hh_filament_info`, in OrcaSlicer's own MoonrakerPrinterAgent.cpp) when the namespace is populated. HelixScreen mirrors HH's `vendor_name` / `name` key convention as aliases. |

---

## Changelog

- **v2.8 (2026-12)**: §3: new key `spool`, a link to a spool of the printer's
  own registry, with `helix_filament_id_source: "local"`; `lane_name` is
  `"bypass"` on the external spool's record, and `helix_external` is read only.
  §1: AFC's private records are keyed by lane name.
- **v2.7 (2026-12)**: §1: HelixScreen no longer writes `lane_data` while ACEPRO's
  lane sync is on. §3: a `spool_id` that only repeats the `sku` beside it, in a
  record with no `writer`, is read as no spool.
- **v2.6 (2026-12)**: §1, §3: new key `helix_firmware_copy`, on a record that
  copies the firmware's reading of a lane nobody edited (ACE). §3, §7:
  `material` carries a type outside OrcaSlicer's library as it is stated, where
  it was `null`. Records without the key are unaffected.
- **v2.5 (2026-12)**: §3: new keys `pressure_advance`, `pressure_advance_source` and
  `pressure_advance_nozzle_mm`, a lane's linear pressure advance K. Records without
  them read as unset. §1, §4: the external spool is not in `lane_data` on AFC,
  Happy Hare or Kiln OS, and stock CFS publishes it at lane 16.
- **v2.4 (2026-12)**: §3: new key `helix_cleared_over`, a cleared lane on
  firmware that cannot store "nothing", with the type and color the firmware
  stated at the clear. Records without it are unaffected.
- **v2.3 (2026-11)**: Follows the Lane Status Surface RFC, which carries no
  number. §1: HelixScreen as an interactive client, the producer only where the
  firmware publishes no lane surface, and what it does beside a `lane_status`
  producer. §2, §3, §7, §8, §9: OrcaSlicer as of 2.5.2: `filament_id` read since
  2.5.0, the family Generic fallback since 2.5.1, and two records for one `lane`
  shown as the one whose key sorts first. The wire format is unchanged.
- **v2.2 (2026-11)**: §3: new key `helix_translucent` (a translucent or clear
  filament), written beside a `color` whenever the record states one; an
  8-digit `color` with an alpha below `FF` from another writer reads as
  translucent. Records without either say nothing about it.
- **v2.1 (2026-11)**: §3: new fields `colors` (a multi-color filament's list,
  `color` its first entry) and `color_mode` (`"solid"`, `"gradient"`,
  `"coaxial"`), in the lane spec's names. Records without them read as one
  color; a `null` `color_mode` beside one color says nothing about a list another
  source holds.
- **v2.0 (2026-11)**: Aligned with the Lane Status Surface RFC. §1: the
  writer per printer, and the printers where HelixScreen only reads (AFC, Happy
  Hare, OpenAMS with `[openams_spoolman]`). §3: HelixScreen's records carry
  `lss_version`, `writer`, `lane_name` and `loaded`, the precise type moves
  from `helix_material` to `filament_type`, the Spoolman filament id to
  `spoolman_filament_id`, and the color name and catalog keys take the
  `helix_` prefix; unknown values are `null`. The legacy `vendor`,
  `spool_name`, `helix_material`, `color_name`, `helix_locked_*` and
  `helix_declared` keys are no longer written (the first four are still read).
  §5: the authorship merge is replaced by the RFC writer rule and a fixed order
  (unconfirmed edit, firmware, record, Spoolman for the linked spool), read at
  connect, after each write and every 10 seconds. §6: an eject on firmware that
  holds identity follows the firmware. §7: writer guidance follows the RFC.
- **v1.17 (2026-10-27)**: §3: new optional field `filament_id`, OrcaSlicer's
  preset id for the slot's catalog product, which OrcaSlicer builds carrying
  PR #14423 use to select the exact preset. An id more than one catalog product
  carries is never written. §2/§4/§8: Happy Hare's `laneN` keys
  are 0-based (`lane0` is gate 0), not 1-based.
- **v1.16 (2026-10-22)**: §7: an outside writer writes `vendor_name` and
  `name`, never the legacy `vendor` / `spool_name` that mark a record as
  HelixScreen's own (§5); the write example now uses `vendor_name`. The wire
  format is unchanged.
- **v1.15 (2026-09-27)**: §5: a record AFC's plugin wrote (`td`, no
  `vendor_name`) is a firmware reading and never promotes, whether or not the
  plugin build writes `extruder_index`. §6: stock CFS judges a finished read
  that restates the pulled spool as the same spool, and holds its insert wait
  while a busy box defers the probe (`prestonbrown/helixscreen#1710`).
- **v1.14 (2026-09-25)**: §5 amendment: newest edit wins whoever made it
  (prestonbrown/helixscreen#1632). A shared-namespace record carrying none of
  our authorship marks (`helix_` keys, or the legacy `vendor` / `spool_name`
  spellings) is another tool's replacement of ours and files as the lane's
  statement, unstamped outright or stamped only over an older statement,
  instead of as a memory below whatever a person said. A `scan_time` in the
  JavaScript or Python spelling (fractional seconds, numeric offset) orders
  the same as a `Z`-suffixed one. §6: Snapmaker U1, ACE and AFC moved onto
  the insert rule (prestonbrown/helixscreen#1710).
- **v1.13 (2026-09-24)**: §6 states one insert rule for every backend: a
  spool going into a slot is judged on what the hardware read off it (tag UID,
  or material and color decoded from the tag, or a firmware-named spool id).
  A different spool drops HelixScreen's record of the old one; the same spool
  keeps it; no evidence keeps it and asks the user
  (`prestonbrown/helixscreen#1710`). The wire format is unchanged.
- **v1.12 (2026-09-23)**: New optional extension key `helix_spoolman_filament_id` (§3): the
  Spoolman filament definition ID behind the `spool_id`, persisted with the binding so the
  definition survives HelixScreen restarts and every poll of a box that replaces its parsed
  slots wholesale (`prestonbrown/helixscreen#1632`). Filed with the spool id and dropped with
  it. The `helix_` prefix is load-bearing: Happy Hare writes its own unprefixed
  `filament_id` inner field, a different value with the same name, which HelixScreen does
  not read. Omitted when zero; records written by earlier versions and by other tools are
  unaffected.
- **v1.11 (2026-09-22)**: A name in `helix_declared` stands only over a value
  the record carries (§3, §5). Clearing a field is not a declaration of
  emptiness: HelixScreen no longer names a field in the set when a user clears
  it, and a stored record naming a field it holds no value for - written by an
  older build - now reads as claiming nothing for that field, so firmware's
  value reaches the lane again (`prestonbrown/helixscreen#1661`).
- **v1.10 (2026-09-22)**: New optional extension key `helix_fingerprint` (§3):
  the slot identity HelixScreen's hardware-swap detection last observed,
  persisted so a restart can compare rather than treat every first observation
  as a baseline (§6). Omitted when empty; absence keeps the old
  first-observation rule, so records written by earlier versions and by other
  tools are unaffected.
- **v1.9 (2026-09-15)**: `helix_declared` names `color_rgb` and `material` as
  well, and `helix_locked_color` / `helix_locked_material` are written from it.
  A reader takes a lock key only for a field `helix_declared` does not name, on
  a record with no `spool_id`, where a true key beside a value is the user's
  declaration (§3, §5).
- **v1.8 (2026-09-14)**: Documented the three authorship keys HelixScreen
  writes into every record it authors and which this document had never
  described: `helix_locked_color`, `helix_locked_material` and `helix_declared`
  (§3), each always emitted so that `false` and the empty array stay
  distinguishable from an absent key, with a note asking other writers to
  preserve them across a rewrite (§3, §7). §5 restated accordingly: the merge
  is ranked by what a record claims about authorship, not by whether a field
  holds a value. Also corrected the `color` row, which said the field was
  emitted only for a non-zero RGB. `#000000` is a real filament color and is
  emitted like any other.
- **v1.7 (2026-08-17)**: §5 amendment — firmware-authoritative re-bind: when
  firmware reports a per-lane `spool_id` that differs from a stored override,
  HelixScreen drops its whole override record for that lane instead of
  shadowing the external write. The rule fires on any backend whose firmware
  reports a positive id (AFC, Happy Hare, and flat-schema CFS firmware that
  publishes a per-slot `spool_id`). §6 gained the AFC and Happy Hare rows —
  their firmware-reported spool id doubles as the hardware-event signal
  (different positive id → §5 re-bind clear; `0`/absent → eject, there
  user-configurable via HelixScreen's "Keep Spool Info on Eject", default on).
- **v1.7 (2026-08-18)**: Documented the **external / bypass spool lane**
  (§4): HelixScreen publishes the extern spool as the lane one past the last
  physical slot (`lane == num_gates`) on backends whose bypass it controls
  (CFS, AD5X IFS via their mirror stores; AFC and Happy Hare via dedicated
  shared-namespace stores). No third-party plugin publishes its own extern
  entry, and both AFC's boot-time namespace delete and Happy Hare's boot-time
  `lane >= num_gates` cleanup are documented as expected, self-healing
  ephemerality. No wire-format change.
- **v1.6 (2026-08-16)**: AFC's virtual-tools firmware (Klipper-Add-On #832, on
  `DEV`, 1.3 release line) switched its `lane_data` keys from `laneN` to
  `T<n>`, one record per mapped tool, with the inner `lane` field now the tool
  number string. The "announced" subsection became "shipped", re-verified
  against AFC's upstream source (AFC_lane.py `send_lane_data` /
  `clear_lane_data` / `_mapped_keys`). Also records #808: AFC now publishes
  `vendor_name`, `name`, and `initial_weight` in the same records.
- **v1.5 (2026-07-20)**: Split filament material identity into two fields.
  `material` is now the **slicer-matchable** string (OrcaSlicer matches a lane
  to a preset by it alone; an unmatched value resolves to a Generic PLA preset,
  not a near miss), and HelixScreen derives it from the user's precise type —
  emitting a reduced string or omitting the field rather than a string the
  slicer would mismatch. The new `helix_material` extension field carries the
  **precise** identity (e.g. `ASA-GF`); HelixScreen's reader prefers it, so the
  on-device display keeps the exact type while the slicer still matches on
  `material`. HelixScreen also one-shot **heals** its own pre-existing records
  to this two-field form on load. Also bumped the status header (it lagged the
  changelog at v1.3).
- **v1.4 (2026-07-16)**: Documented the `T<n>` tool-changer key style alongside
  `laneN`, made the top-level shape (§2) and key mapping (§4) key-agnostic, and
  added §8 "Interoperating readers and writers" (the three-way writer/reader
  contract, verified against source). Corrected the previously-wrong normative
  claim that "breaking the 1-based key / 0-based field correspondence silently
  desyncs every other reader" — OrcaSlicer never reads the outer key
  (its own MoonrakerPrinterAgent.cpp:780), so the outer key is opaque; the real
  hazard is the same inner `lane` under two outer keys (Orca does not dedup).
  HelixScreen now writes `T<n>` on tool changers (converging with Mainsail
  #2510) and migrates its own stale `laneN` records to `T<n>` on load.
- **v1.3 (2026-06-18)**: Corrected the Happy Hare description — HH's Moonraker
  component (components/mmu_server.py, `push_lane_data`) writes `lane_data`
  records directly (keys `vendor_name` / `name` / `filament_id`), and
  OrcaSlicer prefers that Moonraker source over the live `mmu` Klipper object.
  HH is now documented as a `lane_data` writer alongside AFC and HelixScreen,
  not an out-of-scope separate path. HelixScreen now emits `vendor_name` (alias
  of `vendor`) and `name` (alias of `spool_name`) to mirror HH's key
  convention for forward-compat (Orca ignores unknown keys), and its reader
  accepts either spelling. HelixScreen still does **not** write `lane_data` for
  AFC / Happy Hare backends — those plugins own their own records.
- **v1.2 (2026-06-09)**: Verified against OrcaSlicer's own 2.4.0-beta source
  (MoonrakerPrinterAgent.cpp): the `lane_data` namespace and the five consumed
  fields are unchanged from 2.3.2, and OrcaSlicer reads the namespace read-only
  (never writes back). Corrected the Happy Hare entries — HH lanes reach
  OrcaSlicer through Orca's live `mmu`-object reader (2.4.0+), not `lane_data`.
- **v1.1 (2026-04-28)**: HelixScreen now emits `bed_temp` and `nozzle_temp`
  on every save. Source priority: explicit user entry > bound Spoolman
  spool's filament profile > internal material database default (looked up
  by `material` name at write time). For `nozzle_temp` derived from a
  Spoolman min/max range, the midpoint is emitted as a single integer to
  match the AFC wire format.
- **v1 (2026-04)**: HelixScreen's initial adoption of the `lane_data`
  convention. AFC-standard fields (`lane`, `color`, `material`, `vendor`,
  `spool_id`, `scan_time`, `bed_temp`, `nozzle_temp`) plus HelixScreen
  extensions (`spool_name`, `spoolman_vendor_id`, `remaining_weight_g`,
  `total_weight_g`, `color_name`). `bed_temp` / `nozzle_temp` documented
  but not yet emitted (lifted in v1.1).
