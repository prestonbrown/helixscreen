# Filament Environment Zones (Developer Guide)

How HelixScreen models the heated and passive enclosures a filament system puts spools in: the
`EnvironmentZone` type, the three paths a zone is discovered by, the folding rules that turn
per-gate firmware states into one answer per zone, and the presentation split that decides
whether the user gets a tab strip or a list.

**Vocabulary.** **Box** is the word that ships in the UI. The live translation keys are
`View all boxes`, `Units: %d   Boxes: %d   Dryers: %d` and `Waiting for another box to finish.`
**Zone** is the internal type name and reaches no screen. Use "box" in anything a user reads,
and "zone" in code, comments, tests and this doc. There is no "zone" spelling in the catalogs to
fall back on.

**Two other things in this tree are called "humidity" and neither is this.** The home-screen
humidity widget (`src/ui/panel_widgets/unit_tile_widget.cpp`) reports the printer **chamber**
through `HumiditySensorManager` and binds `chamber_humidity` through its own tile subject; it has no connection to the
filament system. `helix::config::EnvironmentConfig` (`include/environment_config.h`) is a generic
environment-**variable** parser and shares nothing but the word. Neither belongs in a search for
zone code.

---

## Architecture Overview

```
Backend hardware state
  |
  |  AmsBackend::get_environment_zones(unit)   (include/ams_backend.h)
  |    default: walk AmsUnit::environment / SlotInfo::environment + dryer_info()
  |    Happy Hare: derive_environment_zones() over its per-gate lists
  |    Mock: default walk, plus a simulated cap in "capped" mode
  v
std::vector<EnvironmentZone>          (include/ams_environment_zone.h)
  |    id / label / heater_name / sensor_name / gates / unit_index
  |    env (EnvironmentData)   +   dryer (DryerInfo)   +   state (ZoneDryingState)
  |
  |  select_zone_presentation(zones)  ->  Single | Tabs | List
  v
open_environment_for_unit(unit)       (src/ui/filament/ui_ams_environment_overlay.cpp)
  |
  +-> AmsZoneOverviewOverlay  (List)     one zone_row per zone, drill into detail
  |     ui_xml/ams_zone_overview_overlay.xml + ui_xml/components/zone_row.xml
  |
  +-> AmsEnvironmentOverlay   (Tabs / Single)
        ui_xml/ams_environment_overlay.xml + ui_xml/components/zone_tab.xml
        readouts, material comfort strip, dryer controls, queued banner
          |
          v
        IDryer::start_drying_request / stop_drying_gates (unit = the shown zone's unit_index)
```

The invariant: **a zone is what the UI selects, renders and controls.** Nothing above the
backend border asks which vendor produced a zone, how many units the printer has, or whether a
heater is shared or per-lane.

---

## Key Files

| File | Purpose |
|------|---------|
| `include/ams_environment_zone.h` | `EnvironmentZone`, `ZoneDryingState`, `ZonePresentation`, `kMaxZoneTabs`, and the four pure functions |
| `src/printer/ams_environment_zone.cpp` | `derive_environment_zones()`, `fold_zone_drying_state()`, `queue_zones_waiting_for_the_cap()`, `select_zone_presentation()` |
| `include/ui_zone_presentation.h` | `ZoneVerdict`, the humidity thresholds, `zone_display_label()`, `zone_slot_text()`, `zones_span_units()` |
| `src/ui/filament/ui_zone_presentation.cpp` | Their implementations. LVGL-free and translation-free: callers pass translated words in |
| `include/ams_backend.h`, `include/ams_dryer.h` | `get_environment_zones()` on the backend; the `IDryer` capability and `dryer_info()` beside it |
| `src/printer/ams_backend.cpp` | `AmsBackend::get_environment_zones` - the default walk every backend gets for free |
| `src/printer/ams_backend_happy_hare_dryer.cpp` | The one hardware override, plus `heater_suffix_locked()` and the `MMU_HEATER` command shapes |
| `src/printer/ams_backend_mock.cpp` | Zone-shape rigs for the `HELIX_MOCK_AMS_ENV` modes; the only caller of `queue_zones_waiting_for_the_cap()` |
| `include/ui_ams_environment_overlay.h`, `src/ui/filament/ui_ams_environment_overlay.cpp` | Detail overlay + tab selector, `open_environment_for_unit()`, the dryer control call sites |
| `include/ui_ams_zone_overview_overlay.h`, `src/ui/filament/ui_ams_zone_overview_overlay.cpp` | The zone list, its status text and unit grouping |
| `ui_xml/ams_environment_overlay.xml`, `ui_xml/components/zone_tab.xml` | Detail layout and the segmented selector |
| `ui_xml/ams_zone_overview_overlay.xml`, `ui_xml/components/zone_row.xml` | List layout and one row |
| `tests/unit/test_ams_environment_zones.cpp` | The pure functions - `[ams][dryer][zones]`; the default walk and backend overrides - `[ams][zones][source]` |
| `tests/unit/test_zone_presentation.cpp` | Verdicts, labels, presentation choice - `[ams][zones][presentation]` |
| `tests/unit/test_ams_environment_overlay_zones.cpp` | Overlay behavior over a zone set - `[ams][zones][overlay]` |
| `include/dryer_summary.h`, `src/ui/panel_widgets/dryer_model.{h,cpp}` | `summarize_dryers()`, `ChamberCycle`, the live `dryer_model` behind the Dryer home widget - [The dryer summary](#the-dryer-summary) |
| `tests/unit/test_dryer_summary.cpp`, `tests/unit/test_dryer_model.cpp` | The aggregation and the model - `[dryer][summary]` |

---

## The model

### Why the zone, and not the unit

Hardware does not divide environments the way it divides units:

- A **QuattroBox** is one heated enclosure over four gates. One heater, one sensor, four lanes.
- An **EMU** rig gives every lane its own sealed box with its own sensor, and possibly its own
  heater.
- A **QIDI** rig is one box per unit, so unit and enclosure happen to coincide.

The zone is the granularity all three share. A caller that reasoned in units would have to ask
which of the three shapes it was looking at before it could render anything; a caller that
reasons in zones renders the same way for all of them.

### `EnvironmentZone`

Declared in `include/ams_environment_zone.h`.

| Field | Meaning |
|-------|---------|
| `id` | Stable across polls, derived from the objects behind the zone. The overlays re-match a refreshed fetch against a held set by this |
| `label` | What the backend calls this zone. Empty is normal; `zone_display_label()` has fallbacks |
| `heater_name` | Klipper object, empty when the zone is passive |
| `sensor_name` | Klipper object, empty when nothing is monitored |
| `gates` | Global gate indices, ascending |
| `unit_index` | The unit the gates fall in, `-1` when they span several or match none |
| `env` | `EnvironmentData` - live temperature, humidity, `has_humidity` |
| `dryer` | `DryerInfo` - `supported == false` on a passive zone |
| `state` | `ZoneDryingState`, folded from the zone's gates |

**`env` and `dryer` are independent.** A passive EMU lane reports humidity with
`dryer.supported == false`: something to watch, nothing to drive. The reverse also happens - the
QIDI box has a heater and no humidity sensor, so `dryer.supported` is true while
`env.has_humidity` is false, and the detail card hides both the humidity readout and the material
comfort strip rather than printing a fabricated all-clear.

`unit_index == -1` is not a display problem, it is a **control** problem. A read that only shapes
a display value may treat it as "no data for this unit"; the start/stop call sites refuse rather
than guess which box to command (`src/ui/filament/ui_ams_environment_overlay.cpp#acting_unit_index`, and
the two `unit < 0` branches in `AmsEnvironmentOverlay::handle_start_stop`).

### `ZoneDryingState`

```
Idle = 0   Queued = 1   Active = 2   Complete = 3   Cancelled = 4
```

`Queued` is its own answer rather than a shade of `Active`. Firmware that caps simultaneous
heaters leaves later boxes waiting and says so per gate, and a waiting box drawn as idle reads as
a control that did nothing when the user pressed it. `Cancelled` and `Complete` likewise differ:
one answers "someone stopped it", the other "it finished".

The integer values are the contract with XML. `zone_tab.xml` picks one of four state icons by
comparing its `state_subject` (the overlay passes `env_zone_tab_state_${i}`) against 1..4, and `ams_environment_overlay.xml` shows the
queued banner on `env_zone_state == 1` and hides the progress bar on the same value.

---

## Discovery: three paths

### `derive_environment_zones()` - the pure collapse

`src/printer/ams_environment_zone.cpp#derive_environment_zones` takes a per-gate heater list, a
per-gate sensor list, a gate count and (optionally) a per-gate firmware state list, and returns
zones. It is the whole vendor-independent half of discovery, with no locks, no backend and no
LVGL.

- **Gates naming the same (heater, sensor) pair are one zone.** That is what makes a shared
  enclosure come back as a single zone even though its one heater name has to be repeated once
  per gate. Pass a shared enclosure as lists repeating the one name and both the shared and the
  per-gate shape take this single path.
- **The key is `heater + '|' + sensor`.** Klipper object names are unique and cannot contain
  `|`, so the pair separates unambiguously and two boxes can never collide on the key.
- **Gates naming neither a heater nor a sensor are dropped.** They have no environment, so they
  form no zone rather than accumulating into an anonymous one.
- **Ordering is by lowest gate, for free.** The loop runs ascending, so first appearance is
  already lowest gate and no sort is needed to satisfy the ordering contract.
- **A short list reads as empty.** A backend sizes its lists to the lanes it configured, which
  need not reach every gate the system reports (`at_or_empty`).
- `dryer.supported` is set from `!heater.empty()`. Everything else on `dryer` is the caller's to
  fill in.
- Each zone's `state` is folded as part of the walk. The gate-to-zone mapping the fold needs
  exists only here; a caller holding the finished zone cannot rebuild it.

### The default backend walk

`src/printer/ams_backend.cpp#get_environment_zones` is what every backend gets without writing a
line. It walks `get_system_info().units`, and for each unit (or only the requested one when
`unit >= 0`):

- **Per-slot sensors win.** If any slot in the unit carries `SlotInfo::environment`, each such
  slot becomes its own zone, `gates = { first_slot_global_index + slot_index }`, `id` of the form
  `<unit name>#<global gate>`. Slots with no sensor of their own are skipped. Only Happy Hare
  fills `SlotInfo::environment`, for a gate with its own sensor, and its zones come from its own
  override below. The mock reports climate per unit only.
- **Otherwise the unit is one zone**, if it has `AmsUnit::environment` or a supported dryer.
  Its gates are the unit's whole slot range.
- **A unit with neither a sensor nor a dryer contributes nothing.**
- Every zone on the unit carries that unit's `DryerInfo`, so a unit-level dryer is claimed by
  each of its per-slot zones.
- The state is `dryer.active ? Active : Idle`; `Queued` needs a firmware report the base class
  does not receive. The exception is a per-slot zone whose dryer reports
  `supports_gate_selection`: it takes the slot's own `SlotInfo::drying_state`.

The unit zone's `id` falls back to `"unit-" + index` when `AmsUnit::name` is empty. `AmsUnit::name`
carries no non-empty invariant, and two empty names would otherwise both produce `id == ""`,
which lets the overlays' id-matched refresh bind one zone's fresh values onto the other. (The
per-slot form needs no such fallback: the global gate number is already unique.)

**The default cannot express a per-lane heater.** It reads one `DryerInfo` per unit, so a rig
whose lanes each have their own heater has to override.

### Backend overrides

Two backends override `get_environment_zones()`. Everything else takes the default walk.

`AmsBackendHappyHare` (`src/printer/ams_backend_happy_hare_dryer.cpp#get_environment_zones`) snapshots
`filament_heaters_`, `environment_sensors_`, `gate_drying_states_` and `heater_temp_` under its
mutex, then:

- Falls straight through to `AmsBackend::get_environment_zones(unit)` when both per-gate lists
  are empty. The scalar `filament_heater` / `environment_sensor` form names one heater and one
  sensor for the whole machine, which the generic walk already models correctly.
- Otherwise runs `derive_environment_zones()` over the lists and fills in what the pure collapse
  cannot know: `unit_index` from `unit_index_for_gate()`, and the `DryerInfo` behind each heater
  (with `active` taken per zone from its folded state, and `current_temp_c` from that heater's
  own live reading).
- Filters to the requested unit last, so every zone has a resolved `unit_index` by the time the
  filter reads it.

`AmsBackendMock` (`src/printer/ams_backend_mock.cpp#get_environment_zones`) runs the default walk
and, in `"capped"` mode only, applies `queue_zones_waiting_for_the_cap()`. Its six
`HELIX_MOCK_AMS_ENV` modes exist to rig one zone shape each - see
[MOCK_ENVIRONMENT_VARIABLES.md](MOCK_ENVIRONMENT_VARIABLES.md) § `HELIX_MOCK_AMS_ENV` for the
mode-to-presentation table.

---

## Folding and the cap

### `fold_zone_drying_state()`

Reduces a zone's gates to one state. Precedence is **Active > Queued > Cancelled > Complete >
Idle**: live states outrank finished ones because they describe what is happening now, and
`Cancelled` outranks `Complete` so a partly-canceled zone does not report as cleanly finished.

That precedence lives in its own table (`precedence()` in the anonymous namespace), deliberately
not the enum's own ordering - the enum's integer values are a storage and XML contract and stay
put.

Gates outside `per_gate_state`, negative gates, and states the firmware does not define all read
as `Idle`.

`zone_drying_state_from_firmware()` accepts **both** `"canceled"` and `"cancelled"`. Happy Hare emits the
one-l spelling while its own header documents the two-l one; taking both keeps an upstream
correction from silently reading as `Idle`.

### `queue_zones_waiting_for_the_cap()`

**Real backends do not run this.** On hardware, `Queued` arrives from the firmware's own per-gate
drying state and reaches a zone through `fold_zone_drying_state()` - Happy Hare writes the literal
string `"queued"` into `gate_drying_states_`, and the fold does the rest. Nothing in the backend
layer infers a cap.

The helper exists so the mock can **simulate** one. It marks every zone that can dry but is not
the one running as `Queued`, and is a no-op when nothing is `Active` - idle heaters with no cycle
running are not waiting on anything. `AmsBackendMock` calls it in `"capped"` mode and is the only
production caller; `tests/unit/test_ams_environment_zones.cpp` is the other.

Reach for it only if a real backend turns up whose sole signal is a global "something is drying"
flag with no per-gate detail behind it. None of the ones here are in that position.

The overlay names the blocker rather than saying "waiting". When the shown zone is `Queued`, it
searches everything the backend reports - not just the zones on screen - for the `Active` one,
because the cap is a printer-wide resource and a badge opened on the queued unit alone never has
the running unit's zone in its own set.

---

## Presentation

### `select_zone_presentation()`

```
zones.size() <= 1                       -> Single
any zone disagrees on dryer.supported   -> List
zones.size() > kMaxZoneTabs (4)         -> List
otherwise                               -> Tabs
```

Count alone would be the wrong rule. Zones that differ in whether they can dry are not
interchangeable, and a tab hides a heated box and a passive box behind a selection the user has
to make before they can see that the two differ at all. So any capability split goes to the list
whatever the count, and only the count question is left for `kMaxZoneTabs` - which is a width
constraint: above four, a segmented selector stops fitting the narrow breakpoints.

`open_environment_for_unit()` (`src/ui/filament/ui_ams_environment_overlay.cpp#open_environment_for_unit`)
is the one caller. The branch lives there rather than inside either overlay, so neither overlay
has to decide that the other one should have been opened.

`AmsEnvironmentOverlay::show_zone()` re-applies the tab ceiling itself: `with_selector_` is only
true when the caller asked for a selector **and** the set is 2..`kMaxZoneTabs`, so an oversized
set handed in with `with_selector = true` still renders without tabs rather than overflowing the
strip.

### `ui_zone_presentation.h`

Pure classification for display. The overview row, the selector tab and the detail header all
need the same answers about a zone and render them differently, so what is shared is the
**decision** and never the drawing. LVGL-free and translation-free: callers pass translated
words in.

**`ZoneVerdict`** - `Ok` / `Marginal` / `TooHumid` / `Unknown`, with the bands as shared
constants so the row and the detail strip cannot disagree:

| Verdict | Band | Reading |
|---------|------|---------|
| `Ok` | `<= kZoneHumidityOkMax` (35%) | Dry enough for everything the user is likely storing |
| `Marginal` | `<= kZoneHumidityMarginalMax` (55%) | Fine for PLA, not for ASA or ABS |
| `TooHumid` | above that | Above threshold for everything |
| `Unknown` | `!env.has_humidity` | No sensor, so no verdict |

A zone with no humidity sensor is `Unknown` and never `Ok`. An unmeasured box is not a dry box,
and the passive rigs this serves exist to answer exactly that question.

**The verdict is not the word on the row.** `zone_status()` classifies a row once and returns
both halves of what it renders - a `ZoneStatusKind` for the word and a `ZoneVerdict` for the
color band - so a row cannot name one state while coloring for another:

1. `dryer.active` -> `Drying`, severity `Ok`. An active cycle is the machine already acting on
   the humidity, so a wet reading mid-cycle is the cycle working rather than something to flag.
2. `!dryer.supported` -> `Passive`, severity from `zone_verdict()`. A box nobody can drive is
   exactly the one whose color is the only signal the row gives, so it keeps its verdict.
3. Otherwise `Verdict`, severity from `zone_verdict()`.

`zone_status_text()` in the overview (`src/ui/filament/ui_ams_zone_overview_overlay.cpp`) turns the kind
into a word: "Drying", "passive", or the verdict itself as "OK" / "Marginal" / "Too humid", with
`Unknown` rendering `--`. The severity feeds `verdict_pool_` and the `bind_style_if_eq` rules in
`zone_row.xml`, which style only `Marginal` (1) and `TooHumid` (2). So a heated box with no
humidity sensor shows a neutral `--`, and a damp passive box shows "passive" in the danger color
because that is the one thing the row can still tell you.

**`zone_display_label(zone, unit_word, slot_noun, type_name)`** - three cases, in order:

1. A zone the backend named uses that name.
2. A single-gate zone with no name is one slot, `lane_label(slot_noun, gate)` (the backend's
   noun, one-based on the global gate index).
3. Anything else is `type_name + " " + unit_word + " " + (unit_index + 1)`, or `type_name`
   alone when the unit index is unresolved.

Case 1 matters on rigs that name their boxes ("Box Turtle 1", "Night Owl"): an ordinal against
the system type cannot tell one from another on the very screen where you pick between them.

**`zone_slot_text(zone, noun)`** - the slots a zone covers as the user
reads them: one-based, contracted to a range (`"Slots 1-4"`, or `"Slot 3"` when first == last).
Slots are contiguous within a zone on every shape we serve, so a range is honest. An empty zone
gets an empty string rather than a range of nothing.

**`zones_span_units(zones)`** - whether a set covers more than one unit, which is when the
overview's grouping headers earn their space.

### The two overlays

`AmsEnvironmentOverlay` is the detail view: readouts, the material comfort strip, dryer controls
and the queued banner, with an optional tab strip above them. It holds the zone set it was shown
with (`zones_`) and a selected index.

- `select_zone(index)` changes only values. The widget tree stays exactly as it was built; the
  tab pools and the detail subjects are re-published.
- `refresh()` re-fetches **every** zone on the printer and matches by `id` into the held set.
  Re-deriving by a single unit would narrow a cross-unit set to one, and `on_activate()` calls
  `refresh()` in the tick the overlay opens. A zone that has gone away keeps its last values
  rather than shifting the view under whoever is looking at it.
- Its own `ams_env_overlay_humidity_visible` subject gates the humidity readout and the comfort
  strip. Binding a per-unit indicator subject here would mean picking a unit index at
  XML-authoring time, which answers for whichever unit that index names and not the one on
  screen.
- Three `IndexedSubjectPool`s back the tab strip (`env_zone_tab_label/state/active`), reclaimed
  in `on_ui_destroyed()` rather than `on_deactivate()`.
- On a dryer reporting `supports_gate_selection` the lane line gives way to a row of lane chips
  (`env_dry_gate_label/selected`, one per heated gate on the shown zone's unit; each lane's
  state is on the zone tabs and the slot badges) and, with `supports_rotation`, a Rotate chip. Every chip starts selected
  on each showing and the last selected one cannot be cleared. While every chip is selected,
  Start and Stop send no gates at all, so the dryer gets exactly the command it gets with no
  selection; a subset goes out as `DryingRequest::gates` / `stop_drying_gates()`. On such a
  dryer the button and countdown follow the unit's cycle, not the shown lane's, since the cycle
  belongs to the unit. Each chip is `#touch_target_min` square; while they show, the comfort
  list wraps 2x2 at every breakpoint, and at Micro the comfort strip hides (the humidity readout
  stays). A Stop on a subset names what it stopped ("Stopped drying Gate 2, Gate 3",
  `stopped_lanes_text()`). The slot drying badges are read-only state and show on every dryer.
- The cross-unit affordance ("View all boxes") appears only when the printer reports more zones
  than this view is showing **and** no overview already sits beneath the overlay - reached from
  the list, Back is already the way there, so a second route would stack a duplicate.

`AmsZoneOverviewOverlay` is the list: one `zone_row` per zone, a subtitle counting units, boxes
and dryers, and a unit grouping header on the first row of each unit (suppressed entirely when
the set sits inside one unit). Its status column is `zone_status()`, whose three-way order is
above. It re-pulls and re-matches by `id` in `on_activate()`, because a row that was drilled
into can go stale while the list sits paused underneath.

Both overlays register their repeated component (`zone_tab`, `zone_row`) before their own XML is
parsed, and both self-register their overlay XML so they are safe to open without first visiting
a host panel.

---

## The dryer summary

The Dryer home widget needs one answer to "what is drying filament right now" across three
independent things that can: box dryers (the zones above), the chamber heater's drying cycle
([CHAMBER_HEATER.md](CHAMBER_HEATER.md)) and drying on the heated bed ([BED_DRYING.md](BED_DRYING.md)).
`summarize_dryers()` in `include/dryer_summary.h` is the only place they are folded together.
It takes a `DryerSummaryInput` (the backend's zones, a `ChamberDryerReading`, a
`BedDryerReading`) and returns a `DryerSummary`: a vector of `DryerSource` (boxes, then chamber,
then bed), `drying_count`, `highest_rh_pct` and `available`. It is pure and LVGL-free, with its own
tests (`tests/unit/test_dryer_summary.cpp`, `[dryer][summary]`).

- **One source per dryer, not per zone.** A unit whose sensors are per lane yields one zone per
  lane over one dryer, so zones with no `dryer.supported` are skipped for sources and boxes are
  de-duplicated by heater name (or by unit index when there is none). `highest_rh_pct` is the
  highest reading among zones with a dryer, every lane of a shared one included. A passive box's
  humidity is left to the Humidity widget: shown on a tile whose only dryer is the chamber or
  the bed, it reads as that dryer's humidity.
- **A source that is not drying carries no cycle numbers.** Remaining time, progress and target
  are filled only while `drying` is set; the current temperature and humidity are always filled.
  Unknown numbers are -1.
- **Progress is one function.** `progress_pct_from(remaining_min, duration_min)` is the percent
  elapsed, -1 when either number is unknown. A box uses its zone's duration; the bed uses the
  run record's (`bed_drying_progress_pct`, [BED_DRYING.md](BED_DRYING.md#subjects)).
- **The chamber has no duration, so its progress is observed.** The appliance reports minutes
  left and nothing else. `next_chamber_cycle()` tracks a `ChamberCycle`: a cycle is `counted`
  only when this session saw it begin (a reading that was inactive, then active), and its total
  is the longest remaining time seen since. A cycle already running when the first reading
  arrives has no known total, so its `progress_pct` stays -1 and the widget draws no ring: a ring
  at 0 for an unknown progress would read as a cycle that has not started. Before a real status
  frame has reported (`chamber_dryer_reported`), the default "inactive" reading is not a
  baseline and `next_chamber_cycle()` returns the previous state unchanged; the first real
  frame is the baseline.
- **`primary_source()` picks the source a single-number rung shows**: the drying one whose cycle
  ends first, sources with no known time last.
- **Taps resolve in the same header.** `tap_for_source()` maps a row to the environment overlay
  (a box), the chamber modal or the bed modal; `tap_for_tile()` picks the box that is drying (or
  the first box), then the chamber, then the bed. The widget never starts or stops a cycle.

`helix::dryer_model` (`src/ui/panel_widgets/dryer_model.h`) is the live side. `init_subjects()`
registers `home_dryer_available` (the widget's gate) and `home_dryer_version`, attaches observers to
every source and refreshes; the dryer widget's subject hook calls it, so the gate exists before the
panel widget manager resolves gates. Sources notify far more often than the summary changes, so an
observer only requests a refresh, and a burst becomes one `refresh_now()` on the UpdateQueue; the
chamber and bed temperatures request one only when the whole-degree value changes. The version
subject bumps only when the new summary differs from the last. The bed controller is built after
the widget subjects, so the next refresh that finds it attaches its observers.
`publish_for_test()` pins a summary for a widget test until `release_for_test()`.

---

## Backend matrix

| Backend | `get_environment_zones()` | Zones produced |
|---------|---------------------------|----------------|
| Happy Hare | **Override** | Heated per-gate zones from `filament_heaters` / `environment_sensors`; passive zones for gates with a sensor and no heater; falls back to the default walk on the scalar form |
| Mock | **Override** (default walk, plus a simulated cap in `"capped"` mode) | Whatever `HELIX_MOCK_AMS_ENV` rigs, one reading per unit: passive, dryer, mixed, capped or a heater per lane |
| QIDI Box | Default walk | One heated zone per box - per-unit `environment` plus per-unit `DryerInfo` |
| ACE | Default walk | One heated zone per ACE unit. Temperature always; humidity only on firmware variants that publish a top-level `humidity` |
| MultiACE | Default walk | One heated zone per ACE unit, with humidity where the unit reports it |
| OpenAMS | Default walk | One zone per unit the manager reports climate for: heated when it offers a dryer, passive with only a sensor |
| CFS | Default walk | Passive zones, one per box. The backend never touches `DryerInfo`, so `dryer.supported` stays false on every zone |
| AFC | Default walk | A heated zone per ACE unit AFC runs (`AFC_ACE_DRY`, `AFC_ACE_DRY_STOP`) and per Bambu AMS that says it has a heater (`AFC_BAMBU_HEATER_START`, `AFC_BAMBU_HEATER_STOP`); a passive zone for a Bambu AMS without one and for a unit whose `[AFC_OAMS]` controller reports temperature or humidity; none otherwise. The Bambu units are untested on hardware |
| Tool Changer | Default walk | None |
| AD5X IFS | Default walk | None |
| Snapmaker U1, INDX, lane-status producers | Default walk | None |

A backend in the "None" rows costs nothing: the default walk finds neither a sensor nor a dryer
on any unit and returns an empty vector, which `open_environment_for_unit()` renders as the
overview's empty state.

---

## Happy Hare specifics

Happy Hare is the only shipping backend that overrides `get_environment_zones()`, and the only
one with per-gate firmware state to fold. (The mock overrides too, to rig shapes no real backend
here produces.)

**Zones are per-gate; the dryer clock is not.** `target_temp_c`, `duration_min` and
`remaining_min` are the unit's on every zone the override produces. Happy Hare tracks one target
and one clock per cycle, not one per box, so a per-zone value for those would be invented
rather than reported. Only `current_temp_c` and `active` are resolved per zone - the first from
that heater's own live reading, the second from the zone's folded state. The temperature
**ceiling** is likewise one global `heater_max_temp`, so a Happy Hare rig's zones share a
ceiling even though `env_temp_range` is published per zone.

**`heater_suffix_locked(unit)`** builds the target of an `MMU_HEATER` command that names no
chosen gates:

- On a Happy Hare 4 install with more than one unit it starts with `" UNIT=<unit>"`: v4
  refuses `MMU_HEATER` without one there. Start and stop with `unit < 0` are refused there as not
  supported, since `UNIT=ALL` stops at the first unit without a heater.
- `unit < 0`, or a single-unit MMU, adds no `GATES=`, so Happy Hare targets all non-empty
  gates - the whole-MMU behavior.
- Otherwise it adds `" GATES=g,g,g"` listing **every** gate on that unit, empty gates
  included. Per-gate occupancy filtering is a refinement we cannot verify: nobody here owns an
  EMU rig.

**A chosen set of gates.** On a Happy Hare 4 unit whose `filament_heaters` give each gate its own
heater, `get_dryer_info(unit)` reports `supports_gate_selection`, and `supports_rotation` as well
when `printer.mmu.espooler` names an eSpooler on one of the unit's gates (`''` means none). From
4.2 a gear that turns its spool counts too, and a shared heater can rotate as well.
`start_drying_request()` with `gates` sends one `MMU_HEATER` with `GATES=` naming those of them on
the request's unit; none left is refused. `rotate` adds `ROTATE=1`. A rotation with no selection
names every gate on a unit with a heater per gate, and none on a shared heater, which then turns
the spool of every empty gate.
`stop_drying_gates(unit, gates)` sends `MMU_HEATER STOP=1 GATES=...`, which cancels just those
gates and leaves the rest of the cycle running. A temperature-only update names the gates that
are drying or queued now, from their `drying_state`: `MMU_HEATER TEMP=` is raw heater control in
Happy Hare and would heat a stopped gate outside any cycle. With no gate drying it is refused as
not running. Happy Hare refuses `DRY=1` while a unit is
already drying, so one cycle per unit is all there is: the gates are chosen before Start, not
added to a running cycle. A shared-enclosure unit and every v3 install report no gate selection
and refuse one. Each slot also carries its gate's `drying_state` as
`SlotInfo::drying_state` (short lists leave later gates Idle), which AmsState publishes as
`ams_slot_<n>_drying` for the slot's drying badge.

**The commands**, all in `src/printer/ams_backend_happy_hare_dryer.cpp`:

| Operation | Command |
|-----------|---------|
| `start_drying` | `MMU_HEATER DRY=1 TEMP=<t> TIMER=<minutes>`, `HUMIDITY=<percent>` when a target is asked for (v4), `ROTATE=1` for rotation, + gates suffix |
| `stop_drying` | `MMU_HEATER STOP=1` + gates suffix |
| `update_drying`, temperature only | `MMU_HEATER TEMP=<t>` + gates suffix |
| `update_drying`, any duration change | none: `NOT_SUPPORTED`, and the overlay stops the cycle and starts it again |

`TIMER` is minutes (float, `minval=0`), which is why the overlay's duration field is a minutes
field and sub-hour cycles are valid. There is no `FAN` parameter, so `fan_pct` is ignored.

`TIMER` is read only on the `DRY=1` path and `DRY=1` mid-cycle is refused, so moving the clock
means a fresh cycle. That is exactly what `DryerInfo::supports_live_temp = true` /
`supports_live_duration = false` encode, and both are set the moment a heater is named - on the
scalar form and the per-gate form alike.

---

## Per-backend `update_drying` differences

The environment overlay calls `update_drying()` when the user changes a running cycle. Every
backend with a dryer answers through one function, `AmsEngineBackend::update_dryer()`
(`src/printer/ams_engine_backend.cpp#update_dryer`), which goes by what `DryerInfo` says can
change live:

| `supports_live_temp` / `supports_live_duration` | Backend | Behavior |
|---------|---------|-----------|
| yes / no | Happy Hare | A temperature alone sends the retarget command and leaves the timer alone; outside the heater's range it is refused before anything is sent. A duration change is `NOT_SUPPORTED` |
| yes / yes | QIDI Box without its own drying timer, with the `HELIX_BOX_DRY` helper macro | The start command again, with the running target or time left filled in for what did not change |
| no / no | ACE, MultiACE, AFC, OpenAMS, QIDI Box with its own timer | `NOT_SUPPORTED` |

On `NOT_SUPPORTED` the overlay asks "Restart drying?", then stops the cycle and starts it again,
on `remaining_min` rather than `duration_min` when the duration was not touched, so time already
served is not handed back.

Temperature and duration are checked once for every backend, in `AmsEngineBackend::start_dryer()`:
`classify_dryer_request()` (`include/dryer_request.h`) judges them against the unit's own
`DryerInfo` limits, and a refusal names those limits.

`DryerInfo::supports_live_temp` and `supports_live_duration` both default to **false** so a
backend that has not been checked against real hardware forces the stop-and-restart path rather
than silently dropping an adjustment.

---

## Adding environment support to a new backend

`get_environment_zones()` is on `AmsBackend`, not `IDryer` (`include/ams_dryer.h`), because a zone
needs no dryer. It has a working default, so most backends should never override it.

**To get a passive zone from the default walk**, publish an `EnvironmentData` on the unit
(`AmsUnit::environment`) or on each measured slot (`SlotInfo::environment`). Set `has_humidity`
only when a real humidity channel exists; leaving it false with `humidity_pct == 0` is what makes
the verdict `Unknown` instead of a fabricated `Ok`.

**To get a heated zone**, hold an `EngineDryer` (`include/ams_engine_backend.h#EngineDryer`) and
publish it as the backend's `IDryer`, return `DryerInfo{.supported = true, ...}` from
`dryer_locked(unit)` and fill `dryer_start_gcode_locked()` and `dryer_stop_gcode_locked()`; the
engine checks, sends and tracks the cycle. Fill `min_temp_c`,
`max_temp_c` and `max_duration_min` from the hardware - the overlay clamps the keypad and the
Start command to exactly those, so a wrong ceiling shows the user a number the command will
silently replace. Set `supports_live_temp` / `supports_live_duration` only where the hardware
has been checked.

**Override `get_environment_zones()` only when the default cannot express your hardware.** In
practice that means a per-lane heater, or a firmware that reports a per-gate drying state you
want folded. If you do override, `derive_environment_zones()` does the collapse for you: build a
per-gate heater list and a per-gate sensor list (repeating one name across the gates of a shared
enclosure), then fill in `unit_index`, `label` and the `DryerInfo` fields the pure function
cannot know.

`AmsState::sync_dryer_from_backend()` mirrors one unit's `DryerInfo` into the scalar `dryer_*`
subjects other surfaces read; the detail overlay retargets that mirror to the shown zone's unit
via `AmsState::set_dryer_mirror_unit()`. A zone that spans units leaves the mirror on its last
target rather than following a bad guess. No other `AmsState` wiring is needed.

---

## Zone hosts and standalone dryers

A zone has a host: whoever reports it and takes its dryer commands (`include/zone_host.h`).
The filament system is one host, a stateless adapter over `AmsState::get_backend()` that holds
no pointer. The other is the standalone-dryer registry
(`include/standalone_dryer.h`, `src/printer/standalone_dryer_registry.cpp`), for dryers that
stand beside the printer instead of inside its filament system. `EnvironmentZone::host` says
which, and a surface asks `zone_host_of(zone)` instead of the backend.

- `all_environment_zones()` lists the filament system's zones first, then native standalone
  dryers, then plugin dryers in registration order. `same_device()` keys on `device_id` for a
  standalone zone and on `unit_index` for a filament-system one.
- A standalone zone's `unit_index` is a **handle**: assigned once per registered zone and never
  reused in the process. A surface holding the handle of a zone that has gone gets an error,
  never a different dryer. Surfaces re-match by `EnvironmentZone::id`
  (`sd/<owner>/<dryer id>/<zone id>`), which is stable across a plugin reload.
- Owners register through `IStandaloneDryerSink`: native provider rows
  (`include/standalone_dryer_providers.h`, the only file that names a dryer's Klipper object or
  commands) and the `helix.dryer` plugin API. Everything above the registry is vendor-blind.
- The registry validates every spec and reading before storing it, refuses (never clamps) a
  start outside the zone's limits or while `DryerInfo::start_blocked()`, and bumps one coalesced
  version subject, one bump per update-queue drain, that surfaces observe.
- A dryer that reports only time left gets a progress ring only for a cycle the registry saw
  begin (`next_chamber_cycle()`), or from the duration a start sent through it recorded.
- Native dryers' commands are allowed through the spool latch's G-code allowlist
  (`StandaloneDryerRegistry::native_command_tokens()`, pushed to the print state whenever the native dryers change, so it holds across a restart with the latch already set), since a dryer beside the printer is not on the bed.
- A spec may claim keep-dry (`DryerSpec::supports_keep_dry`), and then supplies
  `DryerControl::set_keep_dry`.

### Spool places

No standalone dryer reports which spool sits where, so the user says
(`include/dryer_spool_positions.h`). Each spool place either feeds a filament-system lane,
and shows what that lane holds, or holds a spool of its own, or is unassigned. A dryer's
places are split evenly over its zones. They are saved per printer in Moonraker's database,
namespace `helix_dryer_spools`, one key per dryer, and never in `lane_data`.

## Boundaries

- **Control is per unit unless the dryer reports `supports_gate_selection`.** `start_drying` /
  `stop_drying` take a unit index, and on Happy Hare that becomes `GATES=` over every gate on that
  unit. Only a per-gate-heater Happy Hare 4 unit takes a chosen subset (see "A chosen set of
  gates"); there is no per-gate countdown.
- **Per-gate occupancy filtering is unwritten and unverifiable here.** `heater_suffix_locked()`
  lists empty gates along with loaded ones. The per-gate paths are unit-tested against synthetic
  status frames only.
- **Nothing infers a concurrency cap.** `Queued` is only ever a firmware report folded by
  `fold_zone_drying_state()`. `queue_zones_waiting_for_the_cap()` exists to let the mock simulate
  a cap and has no production caller outside it.
