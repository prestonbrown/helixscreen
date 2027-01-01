# multiACE Filament Backend (Snapmaker U1 + ACE Pro)

[multiACE](https://github.com/decay71/multiACE) hangs 1-4 Anycubic ACE Pro units off a
Snapmaker U1's four heads. `AmsBackendMultiAce` (`include/ams_backend_multiace.h`) is the
Snapmaker U1 backend with those units added upstream of the heads: the U1 stays the printer,
the ACE units are inventory feeding it. Tracking issue: prestonbrown/helixscreen#1660.

> **Status: checked against real rigs in both modes.** Written against multiACE 1.27b and its
> engine API document (ENGINE_API.md in its docs), then read against captures from a U1 in multi
> mode with ACE 2 Pro units on community (`ace2k`) and stock (`v2`) firmware, an ACE Pro (`v1`)
> and a CFS Nano (`cfs`), and from a U1 in head mode with one ACE-fed head and one head on its
> side feeder, on multiACE 1.99 (`run5`) and an engine before it (`run4`). The `capture_*`
> fixtures in `tests/fixtures/multiace/` are those captures, anonymized: idle objects and loads
> and unloads as delta frames, the first frame whole. The multi-mode ones carry the `ace` object
> alone; the `capture_run4_head_*` and `capture_run5_head_*` ones carry the whole status (`ace`
> and both `filament_feed` objects), frames that changed only temperatures, humidity or spool
> usage dropped. The other fixtures are synthesised from `get_status()`. Load/unload/select, the dryer,
> coded errors, the path view, spool numbering and bay editing are wired; device actions and
> batch preload are not yet (see [Not yet](#not-yet); plan: `docs/devel/plans/2026-10-17-multiace-1660.md`).

## Detection

Discovery hands a U1 that also reports a plain `ace` object to `AmsType::SNAPMAKER`
(`src/printer/printer_discovery_parse.cpp#parse_objects`, #1426): no new `AmsType`, because
this is still a Snapmaker printer with all its pre-print, preferences and resume behavior.
The variant is chosen in the factory: `AmsBackend::create()` takes the discovered hardware,
and `multiace::present(hw)` (`filament_detect` plus an object named exactly `ace`) builds
`AmsBackendMultiAce`, anything else the plain U1 backend. `ace_device` (DnG-Crafts U1-Ace),
`filament_hub` and `ace_instance_N` are other ACE drivers and do not match.
`AmsBackendSnapmaker::required_status_objects` subscribes `ace` under the same predicate.

The engine contract is checked at run time, from status: until a frame shows
`api_version == 1` and `mode` `multi` or `head`, the backend answers exactly as the plain U1
does (no ACE units, the stock feed path). `normal` mode swaps the stock firmware files back
and drives no ACE. A higher `api_version` is logged once and treated the same way. The mode
can change with no restart (`ACE_RUN_MODE_SWITCH`), so the units are rebuilt on every frame
that carries `mode`, the per-head flags, `head_source` or `aces`.

## Data model

| Global slot | Meaning | Unit |
|---|---|---|
| 0..3 | U1 head h, exactly as the U1 backend has it | unit 0, PARALLEL |
| `4 + 4k + s` | unit k (`aces[k].idx`), bay s | one unit per place, named by `multiace::unit_display_name` |

While the engine contract is in force unit 0 is "Toolheads", not the stock "SnapSwap": the
units feed the heads, and a head is a toolhead. Each lane's word comes from the `ILaneNouns`
capability (`include/ams_lane_nouns.h`, asked through `helix::lane_noun_for()`): a head the
units feed is a Toolhead, a head switched to its own side feeder (`head_feeder` in head mode,
`head_manual` in multi mode, the heads `multiace::head_feed` does not call ACE-fed) is a
Feeder, and a bay is a Slot. Out of the contract every head is the SnapSwap's Feeder, as on a
stock U1. The backend's `lane_noun()` trait stays Feeder, so the surfaces that name the
system's positions in general, and `positions_are_heads()` in AmsState, read as on a stock
U1; every surface naming one lane asks `lane_noun_for()`.

`multiace::bay_global()` / `multiace::bay_of()` (`include/multiace_status.h`) are the only
translation.

From multiACE 1.30b `aces[]` is a unit table with one entry per place (index = place). A place
the user emptied comes with `unit_present` false and no `unit_key`; the parser drops it, so it
shows no unit. An assigned unit that is unplugged keeps its key and shows as a disconnected
unit. A unit is named by its `unit_name` when the user set one, else by its place as the
engine names places, "MMU n" from `unit_place` (`idx` on engines that predate it), whatever
kind of unit sits there. Its `model` ("ACE 2 Pro (ace2k)", "Anycubic Color Engine Pro",
"ACE 2 Pro", "Creality CFS Nano" on the captured rigs) is the unit's `AmsUnit::model`, and the
unit drawing is chosen from the model alone (`src/ui/filament/ams_unit_shell.cpp`, the
`snapmaker` rows): the name is the user's and says nothing about the hardware. Every inherited
per-head array is bounded to the four heads, so bay indices never reach the U1 logic.

Which heads an ACE feeds (`multiace::head_feed`, mirroring multiACE's `head_uses_ace`): a
`head_manual` head never; a `head_feeder` head only outside head mode; every other head
always. Which bay can feed which head (`multiace::candidate_bays`, `head_for_bay`):

| Mode | ACE unit topology | Bays head h can load |
|---|---|---|
| head | HUB, `hub_tool_label` = the head wired to it (`head_ace`) | the four bays of `head_ace[h]`; the engine refuses any other unit (code 207) |
| multi | PARALLEL | bay h of every unit |

A bay's `mapped_tool` and `extruder_name` are the head it feeds. The head's routed bay is
`head_source[h]` (null: unloaded). The engine writes it within seconds of `ACE_LOAD_HEAD`,
a minute or more before the filament reaches the nozzle, and keeps it across a Klipper
restart, which resets the head's channel to `wait_insert`. A side-feeder head never appears in
`head_source`; only `head_feeder` and its `filament_feed` channel describe it. So the routed
bay reads LOADED only once its head is loaded, and the head's loaded state is the engine's
account where it gives one (`AmsBackendMultiAce::head_loaded_override_locked`, through the
U1 base's `head_loaded_override_locked` hook):

| Engine reports | Head is loaded |
|---|---|
| `head_loading[h]` true (multiACE 1.99+, feeder heads included) | no: a load is running; a side-feeder load reaches `load_finish` a frame before it clears |
| `head_loading[h]` false, the head's `filament_at_extruder` false, and the head is not the one a print in progress is using | no: `head_source` outlives an unload that could not verify itself (its retry needs the bay), so the sensor at the extruder decides. An ACE head therefore reads empty once the sensor drops during its unload (`unload_doing`), not at `preload_finish`. On a runout the printing head's sensor clears with filament still in the nozzle, so that head skips this row |
| `head_loading[h]` false, ACE-fed head routed by `head_source` | yes, unless since the route was written this screen saw a load run on it that never reached `load_finish`, or the head's channel end an unload (a stock unload from another client leaves the route standing) |
| anything else: feeder heads, unrouted heads, a head `head_loading` leaves out, an engine without `head_loading` | the channel_state latch the U1 sets at `load_finish` |

`head_loading` is forgotten on a Klipper restart and when a whole `ace` object arrives without
it. The toolhead switch is no load signal here: it still reads filament after an unload and
dips with motion mid-print. On a head the engine answers for, a route that moves to another
bay with no load running moves the loaded bay with it.

The units are rebuilt when that answer moves
(`AmsBackendMultiAce::finish_extension_locked`, run after the U1's own sections of a frame).
The head lane's own color and material stay the U1's, from `print_task_config`, which
multiACE stamps on every load.

## Status parse

`multiace::parse_ace_status` (`src/printer/multiace_status.cpp`) is pure and delta-shaped:
every field optional, an absent key unchanged, a present one replacing what was held.
Per-head dicts are keyed `"0".."3"`; any other key, or a value of the wrong type, leaves that
head at its default. `head_source` color is bare hex: `""` unknown, `"000000"` a declared
black. A bay's raw `[0,0,0]` is black only beside a material. An empty bay states no
identity at all: an ACE Pro keeps the last spool's material, color and sku in an empty bay,
and the parser drops them. A routed bay that states no filament of its own (a CFS Nano
reports a ready bay with no material) shows the type, color and brand `head_source` recorded
for the load. Bay status words go through the
same reader as the ACE backend (`helix::ace::slot_status_from_string`), with `gate_status[s]`
answering presence when the word is unrecognized (an ACE 2 Pro on stock firmware reports
`unknown` for a loaded bay, and its gate says AVAILABLE); the dryer goes through
`helix::ace::read_dryer_state` (`include/ace_slot_parse.h`).

On an ACE-fed head the feed channel's `filament_detected` is the ACE gate (multiACE shadows
the stock filament_feed.py with its own filament_feed_ace.py), not a spool at the head's port, so the
base's `head_is_upstream_fed_locked()` hook turns off that head's PREP sensor, insert presence
and insert notice. The toolhead switch and the `load_finish` latch stay the head's truth.

## Commands

While the engine contract is in force every head goes through the engine's commands,
feeder and manual heads included: the engine owns the feed state machine for all four.

| Operation | ACE-fed head | Feeder / manual head |
|---|---|---|
| Load head lane h, head mode | `ACE_LOAD_HEAD HEAD=h` (the engine picks the wired unit and the head's last bay) | `ACE_LOAD_HEAD HEAD=h` (side feeder) |
| Load head lane h, multi mode | `ACE_LOAD_HEAD HEAD=h ACE=k SLOT=s` from `head_source[h]`; refused when none is recorded, since a bare load takes the globally active unit | `ACE_LOAD_HEAD HEAD=h` |
| Load bay (k,s) into its empty head h | `ACE_LOAD_HEAD HEAD=h ACE=k SLOT=s`, both always sent | n/a |
| Same, h holding filament or with a bay still recorded in `head_source[h]` | `ACE_UNLOAD_HEAD HEAD=h` alone; the load follows once a frame shows the head empty | n/a |
| Load a bay while a print is printing or paused | refused, nothing sent: the engine swaps mid-print as the sliced file asks | |
| Unload h, or its routed bay | `ACE_UNLOAD_HEAD HEAD=h` | `ACE_UNLOAD_HEAD HEAD=h` (tip-pull) |
| Select a bay | `T<h>` when it is h's routed bay, refused otherwise | |
| Batch unload covering every loaded head | `ACE_UNLOAD_ALL_HEADS` | |
| Batch unload, part of the loaded heads | `ACE_UNLOAD_HEAD` per head, one script | |
| Batch load | refused when any selected head is ACE-fed | `ACE_LOAD_HEAD` per head, one script, after every head passes the single-load checks |
| Dry unit k | `ACE_DRY ACE=k TEMP=t DURATION=m`; stop `ACE_STOP_DRYING ACE=k` | |

`ACE_UNLOAD_ALL_HEADS` is sent only when the selection is every loaded head, because the
engine's own loop (the _unload_all_heads command handler in its ace.py module) walks all
four heads and unloads every one whose motion sensor sees filament — ACE-fed, feeder and
manual alike, and it counts a feeder head's tip-pull as a successful unload. Feeder and
manual heads in the selection are therefore covered by the macro, not skipped by it.

`ACE_LOAD_HEAD` answers OK and feeds nothing into a head that already holds filament, and
returns silently for a bay whose gate is empty. So the backend refuses an empty bay before
sending anything, and swaps a bay into an occupied head in two steps: the unload goes
alone, and the load waits (`AmsBackendMultiAce::advance_pending_load`) for a frame showing
`head_source[h]` null and the head's load latch clear. The unload's OK is not that proof;
it (or the end of an unload whose answer was lost) opens a 15 s window, and a head that has not emptied when it closes drops the load, even
if the frame that finally shows it empty arrives later. So does the
engine leaving multi/head mode, or a print holding the heads by the time the head empties
(the shared print-active rule, so a start this screen is preparing counts before the printer
reports it);
each of those raises kEventError naming the bay. A failed unload, or another filament op
that actually dispatches (a tool change and a tool park included), drops it at once; an op
that is refused before sending changes nothing, the pending load included. A head loaded
with no recorded
`head_source` refuses a bay swap outright: the engine has no bay to return that strand to. `ACE_SWAP_HEAD` would do both in one
command, but its behavior outside a print is unconfirmed. `needs_unload_before_load()` is
false for a bay: the screen's swap ladder would send `T<h>`, which loads no bay.

Resume after a failed load is held as on a stock U1 (`FILAMENT_BACKEND_SNAPMAKER_U1.md`,
"Runout and Resume"): an engine-loaded head ends at `load_finish` like a stock one, so that
gate applies unchanged, and the engine's own `head_source[h].load_failed` (rising edge)
marks the head's load unconfirmed too. While the engine is active Resume never loads a head
itself (`resume_may_refeed_locked()`): the stock `AUTO_FEEDING` is not the engine's load, so
a held head is refused with a pointer to the filament panel instead, and so is a runout,
which on a stock U1 refeeds
(`src/printer/ams_backend_multiace.cpp#resume_may_refeed_locked`).

An ACE head's unload ends at `preload_finish`, not `unload_finish`: multiACE's feed unload
leaves the channel there with the filament back in the ACE. The base's
`preload_finish_ends_unload_locked()` hook makes that state close the unload when the
channel's last in-progress state was an `unload_*` one, for the op lifecycle, the
unloaded-lane grace and the batch cursor alike. A feeder head still waits for
`unload_finish`.

The dryer is per unit: unit 0 (the heads) has none, each ACE unit has the ACE Pro's
(35-55 C, 12 h); `AmsEngineBackend::start_dryer` refuses a request outside it. A start is refused while filament
moves; a stop never is. A unit out of reach reports an empty `dryer_status`, and keeps its last
reading, since its heater may still be on. The ACE cannot change a running cycle, so the overlay
stops it and starts it again.

## Errors

multiACE raises its own faults in the U1's coded form, id 525 with a 200-band code and the
head as index (multiACE's `_ace_error` in its ace.py), so they arrive as `!! LLLL-0525-000H-02CC <message>`.
`AmsBackendMultiAce::classify_error` files them as a filament fault on that head, with the
engine's own message. The engine also sends index 0 for a fault tied to no head (a malformed
command, code 200), so index 0 carries a toolhead label only when the message names head 1.
Idle, the fault is a refusal of the command the user just sent. Every other line goes to the U1 backend's classifier.

## Path view and numbering

The overview and the unit view both read one rule, generic in
`compute_system_tool_layout`: a lane or unit naming an extruder a placed nozzle already
belongs to shares that nozzle, whatever topology placed it. Unit 0 places the four head
nozzles from the heads' extruder names, so a head-mode ACE unit (HUB, all four bays naming
one head's extruder) draws onto its head's nozzle and a multi-mode unit (PARALLEL, bay s
naming head s) onto all four: one physical head is one nozzle everywhere (4 on this rig,
never 8 or 20).

A routed head lane's spool lives in its bay, so MultiACE implements `ISharedSpoolLanes`
(`include/ams_shared_spool_lanes.h`): `upstream_slot(h)` answers the routed bay
and `spool_display_number()` resolves through it: a routed head wears its bay's number and
the badges on lanes holding their own spools run 1..N with no gap or repeat. The unit view
draws the upstream lane's name as a small caption on the fed head's column
(`helix::ui::upstream_lane_caption`, "MMU 2" + middle dot + bay number), on the row a prep
sensor would occupy - an ACE-fed head has no prep sensor of its own. The loaded card's header
names the head and the same bay through the same function's `Label` form, "Toolhead 1" +
middle dot + "MMU 2 Slot 1" (`AmsState::set_current_slot_header`), and the Spoolman spool
HelixScreen activates for a routed head is the one linked to its bay (`spool_to_activate`).

Filament use follows the same rule. `slot_for_extruder(h)` is `head_source_slot(h)`, so
what an ACE-fed nozzle extrudes comes off its routed bay's spool, re-read on every
delta so a mid-print swap charges the bay now feeding; a head with several bays wired and
none routed charges no slot. Bays appear with the first engine frame, after the backend
is registered, and `AmsBackendRegistry::ensure_sinks()` gives them consumption sinks then.

## Bay identity

A bay is edited the same way a head is: the editor opens on any bay, the edit
lands on that bay's `SlotInfo`, and Clear Spool clears it. The engine's own
table (`aces[k].slots[n]` in every frame) is the bay's machine reading — the
role a head's RFID tag plays — filed as a vendor-cache record on the bay's lane
and restated on every rebuild. A user edit files its declaration on the same
lane, which outranks the engine's reading for the fields it names, exactly as a
head's edit outranks its tag; after a restart the stored record (the shared
`lane_data` override store, keyed by global slot index) comes back as the
user's own word and still wins. Clearing a bay drops the override and the lane's
records and lets the engine's reading show again — the same clear semantics a
head with a tag has.

A bay edit also clears on the hardware event, the same rule a head's RFID tag
runs: every frame's bay identity (uid, else material and color) goes through
the shared `SlotFingerprintTracker`, and a change the insert rule reads as a
different spool clears the override and lets the engine's table show through.
A bay entry stating no identity — an empty bay, or an entry the frame omits —
is no signal: the record waits for evidence, so a bay that empties and refills
with the same material and color keeps the edit.

`AmsBackendMultiAce::plan_edit_locked`, `record_edit_locked` and `after_override_cleared_locked` route by
unit: an index `multiace::bay_of()` resolves to a bay is stored in its own unit's `SlotInfo` and the
shared lane record (`persist_user_record_locked`); nothing is written to the engine. Its stable
command vocabulary (ENGINE_API.md § 3) has no command that sets a bay's label,
and its slot-overrides file is internal state, not a documented file API. The
engine's table is therefore filed with the color, material and brand the lane
record states taken off (`helix::ace::yield_to_record`), so the record, the
only place the edit lives, stands over it until a different spool clears it. A head index keeps the base's path, which also writes the
head's firmware record. Temps an engine frame never carries are restated from
the stored record, the only place they live.

## Mock mode

`HELIX_MOCK_AMS=multiace` (pair with `HELIX_MOCK_PRINTER=snapmaker_u1`) is mock HARDWARE:
`MoonrakerClientMock` lists the U1 feed objects plus the plain `ace` object and serves
engine-shaped `ace` frames from `HELIX_MOCK_MULTIACE_MODE` (head default, multi),
`HELIX_MOCK_MULTIACE_UNITS` (1-4), `HELIX_MOCK_MULTIACE_KINDS` (each unit's kind and the model
a real rig of that kind reports), `HELIX_MOCK_MULTIACE_FEEDER_HEADS` (heads on their side
feeder) and `HELIX_MOCK_MULTIACE_ENGINE` (`current`, or `legacy` for an engine without
`head_loading`), so real discovery builds this backend and runs against them. In head mode the units wire the heads 1:1 (head h to unit h) and the heads past the
unit count are side-feeder heads; the first head the units feed starts routed and loaded. `ACE_LOAD_HEAD` /
`ACE_UNLOAD_HEAD` answer by routing (or clearing) and walking the head's channel_state, an
unload parking at `preload_finish`; a feeder head loads from its side port (no route) and
`ACE_UNLOAD_ALL_HEADS` unloads every head whose sensor sees filament, feeder heads
included. `tests/unit/test_ams_lane_bar.cpp` pins the frame to the real
parser and backend. Full knob table: `docs/devel/MOCK_ENVIRONMENT_VARIABLES.md` under
`HELIX_MOCK_AMS`.

## Not yet

- A print started from another client (Mainsail, Fluidd, the slicer) while a bay swap's
  unload runs: if its start has not reached a status frame by the frame that shows the head
  empty, the deferred load is still sent, and Klipper queues it behind the start. This screen
  has no signal for a start it did not make until the printer reports it.
- The engine's own spool table does not see a bay edit made here: multiACE documents no
  command or file API that sets a bay's label.
- The `multiace_event` console watcher (`multiace::parse_event_line` exists), the spool
  table and bindings, device actions (quad replenish, head rewiring) and `ACE_PRELOAD`
  batch loads.
