# Filament Management (Developer Guide)

Multi-material system support in HelixScreen: architecture, backend implementations, mock testing, and extension guide.

**User-facing doc**: [docs/user/USER_GUIDE.md](../user/USER_GUIDE.md) (filament panel usage, slot operations, troubleshooting)

---

## Contents

- [Architecture Overview](#architecture-overview)
  - [Key Files](#key-files)
  - [Path sensors](#path-sensors)
  - [Data Flow](#data-flow)
  - [SlotRegistry (Per-Slot State)](#slotregistry-per-slot-state)
  - [Per-Slot Load Authority](#per-slot-load-authority)
  - [Threading Model](#threading-model)
  - [Status Frame Shape: Parse, Apply, Dispatch](#status-frame-shape-parse-apply-dispatch)
- [One Filament System per Printer](#one-filament-system-per-printer)
  - [What that means for AmsState](#what-that-means-for-amsstate)
  - [Tool-Backend Integration](#tool-backend-integration)
- [Persistence of slot metadata](#persistence-of-slot-metadata)
  - [Material names as G-code parameter values](#material-names-as-g-code-parameter-values)
  - [CFS: telling Creality's daemon about an edit](#cfs-telling-crealitys-daemon-about-an-edit)
  - [Gcode Tool Remapper](#gcode-tool-remapper)
  - [AD5X IFS material/color reconcile (insert, #1065/#1071)](#ad5x-ifs-materialcolor-reconcile-insert-10651071)
  - [OrcaSlicer compatibility: by backend](#orcaslicer-compatibility-by-backend)
  - [`lane_data` interoperability (outer-key contract)](#lane_data-interoperability-outer-key-contract)
- [Filament Catalog (`filaments.json`)](#filament-catalog-filamentsjson)
  - [Material types](#material-types)
  - [Schema](#schema)
  - [Type inheritance](#type-inheritance)
  - [The `codes` map (scheme-keyed, open-ended)](#the-codes-map-scheme-keyed-open-ended)
  - [`FilamentCatalog`: transient, on-demand access layer](#filamentcatalog-transient-on-demand-access-layer)
  - [User overlay format](#user-overlay-format)
  - [Regenerating the catalog](#regenerating-the-catalog)
  - [Licensing and attribution](#licensing-and-attribution)
- [How a lane presents itself](#how-a-lane-presents-itself)
  - [The mini status strip's spool layouts](#the-mini-status-strips-spool-layouts)
  - [The mini status strip's bar layout](#the-mini-status-strips-bar-layout)
  - [The bypass on the mini status strip](#the-bypass-on-the-mini-status-strip)
  - [Insert prompts](#insert-prompts)
- [UI Panels](#ui-panels)
  - [AMS Panel (`ui_panel_ams`)](#ams-panel-ui_panel_ams)
  - [AMS Overview Panel (`ui_panel_ams_overview`)](#ams-overview-panel-ui_panel_ams_overview)
  - [Filament Mapping Card (`ui_filament_mapping_card`)](#filament-mapping-card-ui_filament_mapping_card)
  - [The Tool Map editor (`ui_ams_tool_map_overlay`)](#the-tool-map-editor-ui_ams_tool_map_overlay)
  - [The lane spool editor (`ui_ams_edit_overlay`)](#the-lane-spool-editor-ui_ams_edit_overlay)
  - [Remaining weight: one formatter](#remaining-weight-one-formatter)
  - [Error State Visualization](#error-state-visualization)
  - [Clog / flow meter](#clog--flow-meter)
  - [AFC buffers: switched vs FPS_PSF](#afc-buffers-switched-vs-fps_psf)
  - [Filament buffer reading](#filament-buffer-reading)
  - [Two error channels](#two-error-channels)
- [Filament Op Dispatch: Which Surface Owns What](#filament-op-dispatch-which-surface-owns-what)
  - [The dispatch surfaces](#the-dispatch-surfaces)
  - [Backend-neutral filament operations](#backend-neutral-filament-operations)
  - [The dispatch ladder](#the-dispatch-ladder)
  - [Stock load macros that are one step of a wizard](#stock-load-macros-that-are-one-step-of-a-wizard)
  - [Manual load: heat, push, prime](#manual-load-heat-push-prime)
  - [One deliberate asymmetry between load and unload](#one-deliberate-asymmetry-between-load-and-unload)
  - [CFS bypass: why the two vendor macros are not symmetric](#cfs-bypass-why-the-two-vendor-macros-are-not-symmetric)
  - [Load-vs-swap exists only on the load side](#load-vs-swap-exists-only-on-the-load-side)
  - [Shared policy vs per-surface presentation](#shared-policy-vs-per-surface-presentation)
  - [The lifetime hazard in tier 2](#the-lifetime-hazard-in-tier-2)
  - [Rules for contributors](#rules-for-contributors)
- [Swap Preheat: Hold Previous Filament Temp](#swap-preheat-hold-previous-filament-temp)
  - [The material in the toolhead](#the-material-in-the-toolhead)
- [Supported Backends](#supported-backends)
  - [AmsType Enum](#amstype-enum)
- [Endless Spool (shared model)](#endless-spool-shared-model)
  - [Three axes, not one bool](#three-axes-not-one-bool)
  - [Groups, and the single projection](#groups-and-the-single-projection)
  - [The status line](#the-status-line)
  - [What the base owns, what a backend supplies](#what-the-base-owns-what-a-backend-supplies)
  - [`endless_spool_enabled` is a carrier, not a second answer](#endless_spool_enabled-is-a-carrier-not-a-second-answer)
  - [Per-backend state](#per-backend-state)
  - [Continuing a runout on another head](#continuing-a-runout-on-another-head)
- [Dryer / Box-Heater Control](#dryer--box-heater-control)
  - [Data Flow](#data-flow)
  - [Backend Virtual Interface](#backend-virtual-interface)
  - [Shared Dryer Decisions](#shared-dryer-decisions)
  - [Backend Support Matrix](#backend-support-matrix)
  - [QIDI Box Specifics](#qidi-box-specifics)
  - [Happy Hare Specifics](#happy-hare-specifics)
  - [Standalone dryers, keep-dry, faults and offline](#standalone-dryers-keep-dry-faults-and-offline)
  - [Adding Dryer Support to a New Backend](#adding-dryer-support-to-a-new-backend)
- [Context Menu Actions](#context-menu-actions)
- [Lane Settings in the Spool Editor](#lane-settings-in-the-spool-editor)
- [Device Operations Overlay](#device-operations-overlay)
  - [Fixed Actions (all backends)](#fixed-actions-all-backends)
  - [Statistics and maintenance counters](#statistics-and-maintenance-counters)
  - [Pause deadlines](#pause-deadlines)
  - [Unit Type](#unit-type)
  - [The Bypass Toggle row: one shared policy for every surface](#the-bypass-toggle-row-one-shared-policy-for-every-surface)
  - [Filament at the toolhead that no lane claims](#filament-at-the-toolhead-that-no-lane-claims)
  - [Bypass visibility and the force override](#bypass-visibility-and-the-force-override)
  - [Bypass suppresses the pre-print filament gates](#bypass-suppresses-the-pre-print-filament-gates)
  - [A backend that presents no filament system](#a-backend-that-presents-no-filament-system)
  - [Bypass companions: runout arming and the external lane](#bypass-companions-runout-arming-and-the-external-lane)
  - [Dynamic Actions (backend-specific)](#dynamic-actions-backend-specific)
- [Mock Mode for Testing](#mock-mode-for-testing)
  - [Activation](#activation)
  - [Environment Variables](#environment-variables)
  - [Mock Mixed Topology Mode](#mock-mixed-topology-mode)
  - [Mock Realistic Mode](#mock-realistic-mode)
  - [Mock-Specific Test Methods](#mock-specific-test-methods)
- [Adding a filament backend](#adding-a-filament-backend)
- [Filament backend reference](#filament-backend-reference)
  - [1. Define the AmsType](#1-define-the-amstype)
  - [1a. Declare the status objects and the runout traits](#1a-declare-the-status-objects-and-the-runout-traits)
  - [1b. Declare the firmware default routing (only if it is not lane-per-tool)](#1b-declare-the-firmware-default-routing-only-if-it-is-not-lane-per-tool)
  - [2. Add Detection in PrinterDiscovery](#2-add-detection-in-printerdiscovery)
  - [3. Implement the Backend Class](#3-implement-the-backend-class)
  - [4. Wire into the Factory](#4-wire-into-the-factory)
  - [5. Add Mock Support](#5-add-mock-support)
  - [6. Update AmsState (if needed)](#6-update-amsstate-if-needed)
  - [7. Add Tests](#7-add-tests)
- [Spoolman Management & Spool Wizard](#spoolman-management--spool-wizard)
  - [Spool Wizard Architecture](#spool-wizard-architecture)
  - [Key Files](#key-files)
- [Spool tags and the local spool registry](#spool-tags-and-the-local-spool-registry)
- [Troubleshooting](#troubleshooting)
  - [Common Issues by Backend](#common-issues-by-backend)
  - [Debug Logging](#debug-logging)
  - [Error Result Codes](#error-result-codes)

---

## Architecture Overview

HelixScreen uses a backend abstraction layer to support multiple multi-filament and multi-tool systems through a single UI. The `AmsBackend` interface hides all backend-specific protocols and exposes a uniform API for the UI layer.

```
                         ┌─────────────┐
                         │  AmsState   │  Singleton LVGL subject bridge
                         │ (ams_state) │  Thread-safe subject updates
                         └──────┬──────┘
                                │ the printer's one backend (AmsBackendRegistry)
                      ┌─────────▼──────────┐
                      │     AmsBackend     │  Abstract interface
                      │  (ams_backend.h)   │  Factory: create() / create_mock()
                      └─────────┬──────────┘
              ┌─────────────────┴──────────────────┐
              ▼                                    ▼
  ┌─────────────────────────┐              ┌──────────────┐
  │ AmsSubscriptionBackend  │              │AmsBackendMock│  In-memory simulation
  │ Moonraker, lane records │              └──────────────┘
  └───────────┬─────────────┘
       ┌──────┴───────────────────┐
       ▼                          ▼
  ┌───────────────────┐   ┌─────────────────────┐
  │ AmsEngineBackend  │   │AmsBackendLaneStatus │  lanes another program runs
  │ jobs, edits, dryer│   └─────────────────────┘
  └────────┬──────────┘
           ▼
  AFC, Happy Hare, OpenAMS, ACE, CFS, QIDI Box, AD5X IFS,
  ToolChanger (parent of INDX), Snapmaker U1 (parent of MultiACE)

                         ┌─────────────┐
                         │  ToolState  │  Singleton: tool abstraction
                         │(tool_state) │  Maps tools ↔ AMS backends
                         └─────────────┘
```

### Key Files

| File | Purpose |
|------|---------|
| `include/ams_backend.h` | Abstract interface with factory methods |
| `include/ams_subscription_backend.h` | `AmsSubscriptionBackend`: the connection to Moonraker, the check and claim, lane records |
| `include/ams_engine_backend.h` | `AmsEngineBackend`: runs the jobs, edits and dryer commands a backend plans ([§ Adding a filament backend](#adding-a-filament-backend)) |
| `include/ams_types.h` | Shared types: `SlotInfo`, `AmsAction`, `PathTopology`, `kAmsTypeTraits`, etc. (`AmsType` itself is in `include/ams_type.h`) |
| `include/ams_error.h` | Error types with user-friendly messages |
| `include/ams_state.h` | LVGL subject bridge (singleton) |
| `include/ams_environment_zone.h` | `EnvironmentZone`: the filament-box model the environment UI selects, renders and controls ([FILAMENT_ENVIRONMENT_ZONES.md](FILAMENT_ENVIRONMENT_ZONES.md)) |
| `include/slot_registry.h` | SlotRegistry: single source of truth for per-slot state |
| `src/printer/slot_registry.cpp` | SlotRegistry implementation (name/index mapping, reorganize, tool map) |
| `include/ams_backend_happy_hare.h` | Happy Hare MMU implementation |
| `include/ams_backend_afc.h` | AFC (Armored Turtle / Box Turtle) implementation |
| `include/ams_backend_openams.h` | klipper_openams through its versioned `oams_manager` API; `include/openams_api.h` holds the contract's "supported" test |
| `include/ams_backend_ace.h` | ACE (Anycubic ACE Pro) implementation |
| `include/ams_backend_toolchanger.h` | Physical tool changer (viesturz/klipper-toolchanger) |
| `include/ams_backend_ad5x_ifs.h` | FlashForge AD5X IFS (Intelligent Filament Switching) |
| `include/ams_backend_cfs.h` | Creality Filament System (K2 series, RS-485) |
| `include/ams_backend_qidi.h` | QIDI Box |
| `include/ams_backend_snapmaker.h`, `include/ams_backend_multiace.h` | Snapmaker U1, and the U1 with ACE Pro units in front of it |
| `include/ams_backend_indx.h` | Bondtech INDX, on top of the tool changer |
| `include/ams_backend_lane_status.h` | A generic `lane_status` producer; not an engine backend |
| `include/ams_backend_mock.h` | Mock backend for development and testing |
| `src/printer/ams_backend.cpp` | Factory methods, plus the shared endless-spool validation / reset / eligibility base |
| `src/printer/ams_endless_spool.cpp` | Backend-agnostic endless-spool model: restriction text, group builders, the one group-to-edge projection ([§ Endless Spool](#endless-spool-shared-model)) |
| `include/printer_discovery.h` | Hardware detection from Klipper object list |
| `include/tool_state.h` | Tool abstraction: `ToolInfo`, `ToolState` singleton, tool-backend mapping |
| `include/printer_temperature_state.h` | `ExtruderInfo` struct, multi-extruder dynamic subjects |
| `include/preflight_validator.h` | Pre-print tool-vs-slot validation; takes bypass as a required input ([§ Bypass suppresses the pre-print filament gates](#bypass-suppresses-the-pre-print-filament-gates)) |
| `include/print_start_checks.h` | Print-start gate pipeline pure core (context, rules, ordered gate list) |
| `include/ui_ams_context_menu.h` | Slot context menu: filament actions (load, unload or eject, purge, check, preload, clear error), tool actions (pick up, park) and spool actions (select, scan, edit, remove) |
| `include/ui_ams_lane_settings.h` | A lane's Assigned Tool and Runout Backup: what the editor's two dropdowns offer, refuse and write |
| `include/ui_ams_edit_overlay.h` | The lane spool editor: one overlay, six pages on the `ams_edit_page` subject, the model in `include/spool_editor.h` ([§ The lane spool editor](#the-lane-spool-editor-ui_ams_edit_overlay)) |
| `include/spool_assign.h` | The editor's pure decisions: which page a lane opens on, spool sizes and steps, the archive threshold, list ranking, Undo |
| `include/spool_remaining_format.h` | How every screen states what is left on a spool ([§ Remaining weight](#remaining-weight-one-formatter)) |
| `include/ui_ams_device_operations_overlay.h` | Device operations overlay (home, recover, bypass, etc.) |
| `include/ams_path_sensors.h` | `IPathSensors`: every sensor on the filament path, its reading and the backend's expectation; `classify_path_truth()` / `PathTruthTracker` decide how far the drawing may show filament and when a sensor contradicts it ([§ Path sensors](#path-sensors)) |
| `include/ui_ams_path_sensors_overlay.h` | The path sensors readout: a `sensor_row` per sensor, a switch where the firmware lets one be turned off |

### Path sensors

A backend that knows its path sensors implements `IPathSensors` (`as<IPathSensors>()`):
`path_sensors()` lists each with its place (lane entry, lane exit, hub output, extruder entry,
toolhead, tool end), lane or unit, live state (Triggered, Empty, Disabled, Unknown), and
`expected` where the backend's own position says whether filament should be there.
`set_path_sensor_enabled()` switches one where the firmware can; `can_toggle` says which.
Happy Hare publishes all of them with expectations and v4 switches
([FILAMENT_BACKEND_HAPPY_HARE.md](FILAMENT_BACKEND_HAPPY_HARE.md#path-sensors)); AFC publishes
prep, load, hub, tool_start and tool_end read-only, without expectations (its position is read
from those same sensors). A head of several is on no lane's route (`shared_route` false).

`AmsState::sync_path_sensors()` runs on every sync: it takes the active lane's route
(`route_sensors()`), runs `PathTruthTracker` over it and publishes `path_sensors()`,
`path_truth()`, `ams_path_sensor_count`, `ams_path_sensor_conflict` and the
`ams_path_sensors_version` counter, arming a one-shot timer when a pending conflict needs to
cross its window without another frame. The rule (`classify_path_truth()`):

- The tip is drawn no further than just short of the first sensor reading empty downstream of
  the furthest triggered one, and never short of a triggered one. A disabled or unknown sensor
  bounds nothing.
- A conflict is the most downstream sensor whose reading contradicts `expected`:
  TrackedPastEmpty (expected filament, reads empty) or SeenBeyondTracked (reads filament
  where none is expected).
- It is shown once it has lasted 2 s with the system idle for 2 s, or 15 s regardless (a
  load passes sensors faster than frames report them). The clock restarts whenever the
  sensor or kind changes, so a flip at 14 s and back never shows.

The detail canvas clamps the tip and marks the bands
([FILAMENT_PATH_CANVAS.md](FILAMENT_PATH_CANVAS.md)); the device operations page has a
Sensors row (count, disabled count, amber on a conflict) opening the readout, which a tap on
the canvas's "!" opens too. A build with `HELIX_HAS_PATH_SENSORS=0` (the K-Touch image) leaves
all of it out: no `IPathSensors`, no rule, no marks, no readout. The canvas draws the tracked
position alone, and the Sensors row hides on `ams_path_sensor_count`, which stays at 0.

### Data Flow

1. **Discovery**: `PrinterDiscovery::parse_objects()` scans Klipper's `printer.objects.list` for `mmu`, `AFC`, `toolchanger`, `ace`, `AFC_stepper lane*`, `AFC_hub *`, `tool T*`, and `filament_switch_sensor _ifs_port_sensor_*` objects. A system whose name cannot decide the claim (`oams_manager`) is settled from its status by `claim_status_query()` / `settle_status_claims()` before the hardware callback fires ([FILAMENT_BACKEND_OPENAMS.md](FILAMENT_BACKEND_OPENAMS.md)).
2. **Backend Creation**: `AmsState::init_backend_from_hardware()` calls `AmsBackend::create()` with the detected `AmsType` and Moonraker dependencies.
3. **Slot State**: AFC, Happy Hare and AD5X IFS (and the mock) store per-slot state in a `SlotRegistry` instance (`slots_`), which provides indexed access, name lookup, and multi-unit reorganization; the other backends hold their slots in `system_info_.units` (see [SlotRegistry](#slotregistry-per-slot-state)). Moonraker status updates write to the slot store under the backend's mutex.
4. **State Sync**: Backend emits events (`STATE_CHANGED`, `SLOT_CHANGED`, etc.) which `AmsState` translates to LVGL subject updates.
5. **UI Binding**: XML widgets bind to subjects (`ams_type`, `ams_action`, `current_slot`, `slots_version`, etc.) for reactive updates.

### SlotRegistry (Per-Slot State)

`helix::printer::SlotRegistry` (`include/slot_registry.h`) holds a backend's per-slot state in one indexed container. Four backends own one as `slots_`: Mock, AFC, AD5X IFS and Happy Hare. ACE, CFS, Qidi, Snapmaker, ToolChanger and OpenAMS keep their slots in `system_info_.units` and reach them through `AmsSystemInfo::get_slot()` / `get_slot_global()`; the backends built on `AmsSubscriptionBackend` validate a slot index through its `validate_slot_index_locked()` either way.

**What SlotRegistry manages:**
- Slot names and bidirectional name-to-index lookup (`index_of`, `name_of`, `find_by_name`)
- Each slot's `SlotInfo` and endless-spool backup
- Units and each unit's slot range
- The tool-to-slot map, in both directions, with `firmware_mapping_generation()` advancing only on firmware-sourced writes
- Multi-unit reorganization that keeps slot data when the unit topology changes

It does not hold sensor readings: a backend parses its own sensors and keys them the way it addresses slots (AFC's `AfcLaneSensors` by lane name, Happy Hare's `HappyHareGateSensor` by gate index).

**How backends use it:**

```cpp
// Initialize (once, when the slot list is known)
slots_.initialize("IFS", slot_names);          // one unit
slots_.initialize_units(unit_slot_names);      // several units

// Read and write under the backend's mutex
int idx = slots_.index_of("lane3");
auto* entry = slots_.get_mut(idx);
entry->info.color_rgb = 0xFF0000;

// Multi-unit reorganization (AFC topology changes)
slots_.reorganize(unit_lane_map);

// Snapshot for get_system_info()
AmsSystemInfo info = slots_.build_system_info(system_info_);
```

**The snapshot rule.** `build_system_info(base)` starts from the backend's own `system_info_` and replaces only what the registry owns: `total_slots`, `tool_to_slot_map`, and each unit's index, slot range and slots. Every other field, unit metadata included, passes through, so a field a backend writes reaches the UI without being copied by name. A backend then applies only what it genuinely computes on top (AD5X IFS's 16-entry tool map, Happy Hare's per-unit environment, the mock's environment data). A base unit past the registry's count is dropped; a registry unit the base lacks takes the registry's name.

**Key design decisions:**
- SlotRegistry holds no mutex; the owning backend's mutex protects every access
- `reorganize()` takes an ordered list of units and their slot names, so the caller controls unit order
- Slot names stay backend-specific ("lane1" for AFC, "0" for a Happy Hare gate); the registry does not interpret them

### Per-Slot Load Authority

Two `AmsBackend` predicates answer "is *this* slot loaded?" and everything the user can
tap about a slot is derived from them: the active-lane highlight, the Load/Unload gate on
the filament panel, and the context menu's Unload/Eject/Recover choice.

| Predicate | Question | Default |
|-----------|----------|---------|
| `slot_is_actively_loaded(i)` | Firmware considers this slot seated at the toolhead | see below |
| `slot_has_filament_at_toolhead(i)` | A per-slot toolhead sensor is tripped | `false` |
| `can_unload_from_toolhead(i)` | Offer Unload (and suppress Load) | `status == LOADED`, or `is_present()` on PARALLEL |
| `slot_unloads_to_toolhead(i, hint)` | The unload is a heated toolhead unload, not a cold eject | `hint` |

`slot_is_actively_loaded()` has **two** rules, chosen by
`has_per_slot_loaded_authority()` (default `false`):

- **`false`**: derive from the aggregate pair `get_current_slot() + is_filament_loaded()`.
- **`true`**: read the slot's own `SlotStatus::LOADED`.

The aggregate rule is only as good as our tracking of a single active-slot pointer. When
that pointer names the wrong slot or lags a toolchange, every affordance above inherits
the wrong answer: Load stays enabled on a lane the firmware already seated, and Recover
is offered on a lane that only reached the hub (#1194).

**Opting a backend in is not free.** The per-slot rule believes `get_slot_info(i).status`,
so a backend that never stamps `LOADED` on its seated slot would report *every* slot
unloaded and blank the active-lane highlight. Before flipping a backend to `true`, confirm
its parse sets `SlotStatus::LOADED` on the seated slot on **every** path that also sets the
aggregate, and add a test that fails if it stops.

| Backend | Authority | Basis |
|---------|-----------|-------|
| AFC | `true` | `AFC_stepper.<lane>.tool_loaded` (#1194) |
| OpenAMS | `true` | `oams_manager.units[].slots[].loaded`, plus each lane's `current_slot` |
| Snapmaker | overrides outright | returns `status == LOADED` verbatim |
| AD5X IFS | `true` | firmware active-lane pointer + head sensor (#1199) |
| QIDI Box | `true` | `save_variables slot<N> == 2` (#1199) |
| CFS | `true` | `T{n}.filament` letter + toolhead switch (#1199) |
| ACE | `true` | arbitrated seated slot, stamped every parse path (#1199) |
| Happy Hare | `false` | `mmu.gate` / `mmu.filament` *are* the firmware truth |
| Toolchanger, INDX | overrides outright | the slot is the tool on the carriage, and the dock sensors are not faulted (`slot_is_mounted_locked()`) |
| Lane Status | `false` | the producer's own loaded lane |

Every backend that opted in derives its stamp from the same inputs the aggregate pair is
assigned from, so the per-slot and aggregate rules cannot disagree. That is deliberate: it
makes "believing the per-slot status blanks the highlight" structurally impossible rather
than merely tested against. What opting in buys is that
`can_unload_from_toolhead()`, which keys on `status == LOADED` for serial topologies,
reads true on a seated slot.

AFC's opt-in rests on `AFC_stepper.<lane>.tool_loaded`, which upstream's `set_loaded()` /
`set_unloaded()` assign in lockstep with `AFC.current_load` and
`AFC_extruder.lane_loaded`. Note that AFC's lane `status == "Loaded"` means *loaded to
hub*, not to the toolhead, only `tool_loaded` answers the toolhead question, which is why
`apply_lane_status` maps `"Loaded"` to `AVAILABLE`.

**Which lane a parked head holds.** `build_ams_topology()` asks `slot_is_actively_loaded()`
of every tool's lane and hands the answers to ToolState as `ToolTopology::tool_seated`.
Where a hub feeds several lanes into one head, `PhysicalHead::seated_tool` is the lane that
head holds, and `PhysicalHead::representative_tool()` prefers it over the head's lowest
lane. The home tool switcher's head tap and the preheat widget's head target both resolve
through it, so selecting a parked head keeps its filament instead of swapping lanes on the
way (prestonbrown/helixscreen#1811). Two lanes claiming one head decide nothing, and the
lowest lane stands.

AD5X IFS derives its stamp from the same two inputs `system_info_.filament_loaded` is
assigned from, so the two cannot disagree, but only after dropping the lane's own port
sensor from the condition. A runout clears `port_presence_` while the filament that lane
fed is still at the toolhead (#995, the state `can_unload_from_toolhead()` keeps the unload
gate open for); requiring the port sensor would demote the lane to `EMPTY` at exactly the moment
the user needs to recover it.

QIDI Box is the opposite shape: `slot<N> == 2` is the Box's own per-slot statement and
needs no active-slot pointer, while the aggregate pair is written *only* from
`last_load_slot`, so a Box that never writes that variable would report nothing loaded at all.
`parse_save_variables()` reconciles the stamp against the aggregate at the end of every
pass, since the `slot<N>` loop runs before the `last_load_slot` block and would otherwise
demote the seated slot on a payload that repeated one without the other.

Happy Hare deliberately stays on the aggregate rule. `mmu.gate` and `mmu.filament` are
Happy Hare's own values parsed verbatim from one object, so the aggregate is already
firmware truth; `gate_status` carries fill state, not seating, so the per-gate stamp is
derived *from* the aggregate and believing it back would only add staleness. It would also
drop the highlight on a gate that ran out (`gate_status 0`) while its filament is still at
the toolhead. The stamp itself is re-derived on every `printer.mmu` frame
(`refresh_gate_statuses_locked()`) because `gate_status`, `gate` and `filament` arrive in
independent deltas: a toolchange typically carries the latter two alone.

Toolchanger answers a different question: *which tool is on the carriage*. klipper-toolchanger
states no filament, so `slot_is_actively_loaded()` and `can_unload_from_toolhead()` are both
overridden with `slot_is_mounted_locked()`: the slot is `current_slot`, and the dock sensors
are not faulted (a fault keeps the last known tool on the screen, which nobody can vouch for).
On a plain changer the load and unload verbs are `SELECT_TOOL` / `UNSELECT_TOOL`: mount and
unmount, of which exactly one tool at a time is the subject. Two kinds of machine say more:

- With a filament switch per head and an unload command for it (WonderMaker ZR),
  `slot_has_filament_at_toolhead()` reads that switch.
- Where a load mounts the head and feeds it, or the heads are fixed,
  `slot_filament_parked_in_toolhead()` offers Unload on a docked head too, since the unload
  picks that head up first.

`tool <name>.mounted` is emphatically *not* that authority. It arrives on a separate
Moonraker object from the one that writes the aggregate, and an all-tools-mounted payload is
a shape HelixScreen emits itself in mock mode (`moonraker_client_mock_objects.cpp` gives
every `tool T<n>` `mounted: true`). Writing `mounted ? LOADED : AVAILABLE` straight into
`slot.status` from that object alone would mark every tool `LOADED` on such a payload: the
exact state that would make an opt-in report every tool as the active one. So
`refresh_slot_statuses_locked()` derives the stamp from the carriage tool on every parse
path, and the two writers cannot disagree; opting in would be safe but pointless, since the
stamp is derived *from* the aggregate.

The `PARALLEL` arm of `can_unload_from_toolhead()` needs an override here.
`is_present()` is true for every tool in the machine: a slot here is a physical toolhead,
`EMPTY` only where a dock sensor reads vacant for a tool that is not on the carriage. So the
base rule would read true nearly everywhere. Through
`decide_can_load()`'s inverted `!toolhead_unload` factor that would leave **Load disabled on
every tool**, and through `decide_unload_mode()` it would offer Unload (`UNSELECT_TOOL T=<n>`)
on tools parked in their docks.
`slot_unloads_to_toolhead()` stays on the base rule: an unmount *is* a toolhead operation,
and with no lane eject or lane recovery a docked tool correctly lands on
`UnloadMode::Unavailable`.

CFS earns it differently, and the difference is worth naming: its firmware publishes no
per-slot loaded flag at all. The seated bay is the intersection of two signals that arrive
on separate notifications: the per-unit `T{n}.filament` letter ("A".."D") naming the
engaged lane, and `filament_switch_sensor filament_sensor.filament_detected` at the
toolhead. `handle_status()` derives `SlotStatus::LOADED` from that pair at the end
of every frame, so the per-slot status can never disagree with the aggregate rather than
being independently authoritative. Without the stamp CFS would write only
`AVAILABLE`/`EMPTY`, and `can_unload_from_toolhead()` (`status == LOADED` on a HUB
backend) would never offer Unload (#1199). The
stamp is applied even over a bay firmware calls `EMPTY`: a spool pulled while still
threaded leaves filament at the toolhead the user has to be able to unload. Removing it
restores the status the parse wrote, not a guessed `AVAILABLE`.

ACE derives it the same way, and its opt-in is a case study in *not* believing a firmware
string. The per-slot `"loaded"` token that its `slot_status_from_string()` maps to
`AVAILABLE` exists only in the community ValgACE dialect, where it sits in the same
enumeration as `"available"` and `"ready"`: the same slot-local trap as AFC's `"Loaded"`
meaning loaded-to-hub. Native Anycubic GoKlipper has no per-slot `"loaded"` at all; its
vocabulary is `empty`/`ready`/`preload`/`running`/`runout` and it answers the seated
question with the separate top-level `current_filament` (`"<unitId>-<localIndex>"`). So the
vocabulary map is left alone. Instead `apply_seated_slot_stamp_locked()` stamps whichever
slot the parse *arbitrated* to: the ValgACE `"loaded"` scan, `loaded_slot`,
`current_filament`, then the ACEPRO manager's `current_index`, the last one a frame states
winning, and a HUB backend has exactly one. The REST
fallback needs both ends of the stamp because `/status` owns `loaded_slot` while `/slots`
owns the slot vector: without it, each `/slots` poll (every 500 ms while the unit works, 2 s
while idle) would demote the seated slot and report a spurious change.

ACE's Kobra-S1 driver also states a per-slot `park_state` (`unknown` / `parked` / `loaded`).
It drives one thing: an idle slot (not the seat, no toolchange or load in flight) the driver
calls `parked` draws its filament staged at the hub (`PathSegment::OUTPUT`, what the hub
sensor shows) instead of at the spool. `parked` means an RDM-verified park just short of the
hub or a fixed-length toolhead-only unload, which is not necessarily at the hub; until the
driver separates them both draw at the hub. A missing field or unknown string draws at the spool,
and the seat, the path sensors and the toolchange phases outrank it
(`docs/devel/FILAMENT_BACKEND_ACE.md`).

`slot_has_filament_at_toolhead()` stays at its `false` default unless the sensor genuinely
exists *and* is attributable to one slot. AFC's `AFC_extruder` carries
`tool_start_status` / `tool_end_status` plus the `lane_loaded` that owns them; a trip with
no owning lane reads `false` rather than being blamed on an arbitrary lane.

### Threading Model

RPC response callbacks arrive on a libhv background thread, and backends marshal them to the main thread before touching state. `notify_status_update` frames are marshalled the same way: `AmsSubscriptionBackend` defers every one through its lifetime token, so `handle_status` runs on the main thread, under the backend mutex. `AmsState` posts subject updates to the LVGL thread via `helix::ui::queue_update()`. The UI never directly accesses backend state.

### Status Frame Shape: Parse, Apply, Dispatch

Moonraker status frames are deltas: a frame names only the fields that changed. The Snapmaker, Happy Hare and CFS backends therefore split `handle_status` into three steps:

1. **Parse** (`snapmaker_status_parse`, `happy_hare_status_parse`, `cfs_status_parse`): pure functions over the frame that return structs of `std::optional` fields. An omitted, null or mistyped field reads as `nullopt`, so a parse can never reset state. Per-lane arrays read through `ams::read_indexed` / `ams::read_array` (`include/ams_status_json.h`). The parse runs before the backend mutex is taken.
2. **Apply**: named `apply_*_locked` steps run under `mutex_` in a fixed order, each overlaying only what its slice of the frame carried onto the state the backend holds. The order is load-bearing (for example the Snapmaker RFID step runs before the feed step, and the Happy Hare fault edge reads `reason_for_pause` before the selector step rewrites it).
3. **Dispatch**: anything that reaches outside the backend mutex (`AmsState` calls, `queue_update`, gcode, `emit_event`) is collected in a `FrameEffects` / `MmuFrame` struct while locked and run after the lock is released.

A new status field means a new optional in the parse struct, and an overlay in the owning apply step.

---

## One Filament System per Printer

A printer gets exactly one filament backend. `PrinterDiscovery::register_detected_ams_systems()`
(`src/printer/printer_discovery_parse.cpp#register_detected_ams_systems`) fills
`detected_ams_systems_` with at most one `DetectedAmsSystem`, picked in this order:

1. A real MMU (`has_mmu_`: AFC, Happy Hare, OpenAMS, ACE, CFS, QIDI Box, AD5X IFS), even on a
   Snapmaker U1 or a tool changer.
2. The Snapmaker U1's own system.
3. Bondtech INDX.
4. A generic `lane_status` producer.
5. A tool changer, or several hot ends with no filament system (one slot per tool).

Machines that carry two kinds of hardware are modeled inside one backend, never as two:

| Hardware | Backend |
|---|---|
| AFC over a tool changer (`AFC_Toolchanger` unit; Reforge on the Creator 5 Pro) | AFC: see [FILAMENT_BACKEND_TOOLCHANGER.md](FILAMENT_BACKEND_TOOLCHANGER.md) |
| Snapmaker U1 with ACE Pro units (multiACE) | `AmsBackendMultiAce`, the Snapmaker backend with the units upstream ([FILAMENT_BACKEND_MULTIACE.md](FILAMENT_BACKEND_MULTIACE.md), #1426) |
| Snapmaker U1 with Happy Hare or AFC | The MMU's backend (#779) |
| OpenAMS beside several extruders or a tool changer | OpenAMS ([FILAMENT_BACKEND_OPENAMS.md](FILAMENT_BACKEND_OPENAMS.md)) |

`tests/unit/test_multi_backend_discovery.cpp` pins the rule.

### What that means for AmsState

`AmsState` holds the printer's one backend: `AmsState::init_backend_from_hardware()` creates it
from the one detected system and `get_backend()` returns it (nullptr with none). It lives in
`AmsBackendRegistry` (`registry_`) as backend 0. Its slots publish through the flat per-slot subject arrays (`slot_colors_[kMaxSlots]`, `slot_statuses_[]`,
`slot_fills_[]`, ...) that the XML binds as `ams_slot_<n>_*`. The token'd accessors
(`get_slot_color_subject(slot, SubjectLifetime&)` and its siblings) return those same subjects
with `get_subjects_lifetime()`, which dies in `deinit_subjects()`.

The registry can still hold a second backend a test registers with `add_backend()`: it gets an
index and slot sinks, but only backend 0's events reach `on_backend_event()`, and every
AmsState reader asks backend 0. The registry's own "any backend" queries
(`any_bypass_active()`, `any_operation_running_here()`, `any_filament_batch_in_flight()`,
`before_disconnect()`) still ask every registered backend. Indices outside AmsState stay where
a value means "the filament system or not": `ToolInfo::backend_index` (0 fed, -1 direct drive),
`AvailableSlot::backend_index` and `ToolMapping::mapped_backend` (rows naming another backend
are skipped), and `PendingToolMapRestore::backend_index`, which the pending remap record stores.

The AMS panel has no backend selector: there is never a second system to pick.

### Tool-Backend Integration

The `ToolState` singleton (see `tool_state.h`) maps tools to specific AMS backends via two fields on `ToolInfo`:

```cpp
struct ToolInfo {
    int backend_index = -1;  // Which AMS backend feeds this tool (-1 = direct drive)
    int backend_slot = -1;   // Fixed slot in that backend (-1 = any/dynamic)
    // ... other fields
};
```

- `backend_index = -1` means the tool uses direct-drive filament (no AMS).
- `backend_index >= 0` maps the tool to a specific AMS backend; with one filament system per printer that is backend 0.
- `backend_slot` pins the tool to a specific slot within that backend, or `-1` for dynamic slot selection (e.g., Happy Hare tool-to-gate mapping).

`ToolState` and `AmsState` coordinate through `PrinterDiscovery`: tools are discovered from `tool T*` Klipper objects, and the mapping between tools and AMS backends is established during `init_backend_from_hardware()`.

---

## Persistence of slot metadata

HelixScreen writes user-edited slot metadata (brand, spool name, Spoolman
link, weights, color/material) to the Moonraker `lane_data` namespace,
following the AFC-originated convention. This is the same namespace
OrcaSlicer 2.3.2+ reads for filament sync, so user edits automatically
flow to the slicer on Moonraker-based printers. The flow is one-directional:
HelixScreen writes, OrcaSlicer reads (it never writes `lane_data` back), so
"round-trip" here means the user's edit reaching the slicer's filament
panel, not a slicer-to-printer write.

- **Wire-format spec (public):** [`../specs/filament_slots.md`](../specs/filament_slots.md)
- **Implementation notes (internal):** [`FILAMENT_SLOT_METADATA.md`](FILAMENT_SLOT_METADATA.md)
- **Lane source model (the read path):** [`architecture/07-filament-ams.md`](architecture/07-filament-ams.md) § "Lane identity by source" - the per-source `Observation` / `resolve()` model that carries where a value came from instead of inferring it from the value's shape. Every backend files its readings there, the lane records read from Moonraker are filed whole as `Record`, a human slot edit is filed as `Pending` until its write echoes, fails or times out, and every backend's parse ends by laying the resolved lane back onto the `SlotInfo` it just built, so what a user sees is what `resolve()` ranked. `FilamentSlotOverride` is the shape a record is read into and written from; there is no local copy of it. Editing is disabled until a backend's first lane-record read lands (`ams_lane_records_ready`): [`FILAMENT_SLOT_METADATA.md`](FILAMENT_SLOT_METADATA.md) § "Editing waits for the first read".

### Material names as G-code parameter values

Some backends persist the material by putting the name on a G-code line rather
than writing a database record, so it has to survive Klipper's argument parser.
Two validators exist and they are **not** interchangeable:

| Helper | Charset | Use for |
|--------|---------|---------|
| `IMoonrakerAPI::is_safe_gcode_param()` (`is_safe_identifier()`) | `[A-Za-z0-9_ ]` | Lane names, macro names, object names - identifiers Klipper itself constrains |
| `IMoonrakerAPI::is_safe_material_param()` | alphanumeric plus `+ - _ . ( ) /` and space | Material names |

`is_safe_material_param()` is deliberately the wider of the two. `PLA+`, `PA6-CF`,
`PETG-CF`, `PC-ABS` and `Silk PLA` all ship in `include/filament_database.h`, so
gating a material send on the identifier charset would make the app offer materials its
own persistence layer refuses to send: the write would be dropped, a warning nobody
reads logged, and the save reported as a success.

What it still rejects, and why each one matters: CR/LF (Moonraker runs a
`printer.gcode.script` body line by line, so a newline is the one real
multi-command vector), `;` and `#` (Klipper's comment characters - they truncate
the rest of the command silently), `*` (checksum separator), `"` and `\` (both
meaningful to the quoting pass below, so letting them through would let a value
escape its own quotes), `=`, control characters, and non-ASCII bytes.

**Quoting is mandatory, not cosmetic.** Klipper parses an extended command's
arguments - anything that is not a bare `G`/`M` code, which `SET_MATERIAL` and
`MMU_GATE_MAP` both are - with `shlex.shlex(posix=True, whitespace_split=True,
commenters="#;")`, then splits each token on its first `=` (verified in Kalico
klippy/gcode.py, the extended-command parameter parser). An unquoted `MATERIAL=Silk PLA`
therefore arrives as two tokens, the second with no `=` anywhere in it, and
Klipper answers "Malformed command" - the value never reaches firmware at all, so
a space in a material name was never merely dropped, it broke the whole command.
`IMoonrakerAPI::gcode_param_value()` quotes a value only when it contains
whitespace, so every value that worked before goes out byte-for-byte unchanged.
Its precondition is a validator that rejects `"` and `\`; pair it with
`is_safe_material_param()`, never use it on unvalidated input.

Per backend:

| Backend | Command | Protection |
|---------|---------|------------|
| AFC | `SET_MATERIAL LANE={lane} MATERIAL={material}` | `is_safe_material_param()` + `gcode_param_value()` |
| Happy Hare | `MMU_GATE_MAP GATE={n} … MATERIAL={material}` | same pair |
| CFS (Fork) | `_BOX_SLOT_SET SLOT={n} MATERIAL=… BRAND=… NAME=…` | `is_safe_material_param()` on the material (letters, digits, space and `+ - _ . ( ) /` only), `is_safe_text_param()` on brand and name (printable ASCII except `" \ # ; *`), every value always quoted (`slot_set_gcode`). The command requires a material, so a refused one sends nothing; a refused brand or name goes out empty and the lane record keeps it |
| ACE (ACEPRO driver) | `ACE_SET_SLOT INSTANCE={i} INDEX={n} COLOR=r,g,b MATERIAL=… TEMP=…` | `ace_material_refusal()`: `%` (the driver's `SAVE_VARIABLE` shuts Klipper down on it), an apostrophe (older drivers single-quote that value unescaped) and control characters are refused; any other text, UTF-8 included, goes out through `quoted_gcode_param_value()`, which escapes `"` and `\` (`set_slot_gcode_locked`). MATERIAL is required, so a refused one sends nothing |
| AD5X IFS | `IFS_SET_MATERIAL SLOT={n} TYPE={material} COLOR={RRGGBB}` with Kiln OS's module, else a write to `Adventurer5M.json` | `normalize_material()` maps into the firmware's own type list, so no free text goes out. A lessWaste or bambufy plugin also gets a mirror, `_IFS_VARS types="['PLA', …]"`, whose already-quoted Python list literal `build_type_list_value()` emits |
| Snapmaker U1 | `SET_PRINT_FILAMENT_CONFIG … FILAMENT_TYPE={material} FILAMENT_SUBTYPE={line}` | `is_safe_material_param()` + `gcode_param_value()`; a material that fails it stays in the lane record only |
| INDX | its own set-material line | `is_safe_material_param()`, one word (`src/printer/indx_contract.cpp`); a refused type is left out and the rest of the edit goes on |
| Tool changer (Z-Mod) | `CHANGE_ZCOLOR SLOT={n} HEX={RRGGBB} TYPE={material} SILENT=1` | `SLOT` is 1-based: the backend's 0-based slot index plus one. `HEX` and `TYPE` are both required for a prompt-free write, so the send always carries the slot's current color too, snapped to the firmware palette first; `normalize_material_to()` maps into `zmod_color.valid_types` by compat group, then `is_safe_material_param()` + `gcode_param_value()` (`src/printer/ams_backend_toolchanger.cpp#plan_edit_locked`). See [FILAMENT_BACKEND_TOOLCHANGER.md](FILAMENT_BACKEND_TOOLCHANGER.md#z-mod-on-the-creator-5-pro) |

A backend whose edit lives only in the lane record (ACE on a driver that stores no edit, a
plain tool changer, OpenAMS), or that writes a numeric id (QIDI Box's
`SAVE_VARIABLE VARIABLE=filament_slot{n}`), never puts the string on a G-code line and needs
neither helper.

The same shlex mechanism bites `SDCARD_PRINT_FILE FILENAME=` on the power-loss
resume path, which needs a *blocklist* rather than an allowlist because a slicer
filename legitimately carries characters no material name would - see
[`POWER_LOSS_RECOVERY.md`](POWER_LOSS_RECOVERY.md). Do not merge the two.

**A rejected material is an error, not a silent skip.** The AFC and Happy Hare edit plans
(`EditPlan::left_out`) send every *other* write, then
return `AmsErrorHelper::material_not_sendable()`, a partial success naming the material.
ACE and the CFS Fork, whose one command requires the material, refuse the edit
(`EditPlan::refusal`): nothing is sent or recorded, and the lane shows what the unit holds.
A partial edit keeps the color, weight and Spoolman link, and the user is told which part
did not land.

### CFS: telling Creality's daemon about an edit

On Creality OS printers a daemon serves a WebSocket on `127.0.0.1:9999`. Creality Print
and the Creality Cloud app read slot state from it, and it does not watch Klipper's
`tn_data`, so an edit made with `BOX_MODIFY_TN_DATA` leaves both apps showing the old
material and color. Once Klipper acknowledges the write, `AmsBackendCfs` sends the
daemon the one-frame notice Creality Print sends for an edit. The frame's wire example
and the rules that build it live in `include/cfs_daemon_sync.h`; provenance and the K1C
captures are in #2048 (from a community contributor).

| Field | Meaning |
|---|---|
| `boxId`, `id` | Unit T1..T4 = 1..4 and bay A..D = 0..3; the external holder is 0, 0 |
| `rfid` | The 5-char catalog code written, `""` when the write carried no known code |
| `type`, `vendor`, `name` | Material family, brand and product label |
| `color` | `"#"` + the `0RRGGBB` value written to `color_value`, lower-case |
| `minTemp`, `maxTemp` | Nozzle range as floats (`190.0`) |
| `pressure` | The lane's K to three decimals when it holds a valid one, else `"0.04"` (`kDaemonUnsetPressure`) |

Behavior:

- **Best effort.** The Klipper write stays the source of truth; the notice never
  delays, fails or changes it.
- **When.** Only for a write that sets both a material and a color. A write that empties
  either, a rejected write and a failed dispatch send nothing. A color-only write
  describes the catalog product of the code the box keeps; a bay holding no known
  material sends nothing.
- **How.** One connection per edit on an `HttpExecutor::fast()` worker: 150 ms to
  connect, 750 ms for the whole exchange, no reply read. Every failure is a debug line.
- **Last write wins.** Notices for one bay reach the daemon in posting order, and a
  notice a newer one has overtaken drops itself.
- **ESP32.** There is no socket transport, so nothing is sent.

### Gcode Tool Remapper

`helix::GcodeToolRemapper` (`src/rendering/gcode_tool_remapper.cpp`, `include/gcode_tool_remapper.h`) rewrites the tool numbers inside a sliced G-code file when a logical tool must print from a different physical head. It stays generic: pure text in, changed lines out, no `AmsBackend`, Moonraker, or LVGL dependency, because the problem lives at the file level, not the backend level. A slicer bakes tool numbers into several command families, and a remap that moves one but not the others runs the right filament at the wrong temperature, or from a head nothing heated.

**What it rewrites.** Four families, each matched conservatively so comment lines and unrelated commands never change:

1. Prestart macros: `SM_PRINT_AUTO_FEED` / `SM_PRINT_EXTRUDER_PREHEAT` / `SM_PRINT_FLOW_CALIBRATE` with `EXTRUDER=<n>` (the Snapmaker U1 family)
2. Body: bare `T<n>` toolchange lines
3. Temperatures: `M104` / `M109` lines carrying a `T<n>` token
4. Tool parameters: an `INITIAL_TOOL=<n>` or `TOOL=<n>` parameter on any command line. The whole key must match, case-insensitively (Klipper parameters are), the value must be all digits, and nothing after a `;` is read, so `XTOOL=`, `TOOLS=`, `TOOL_TEMP=` and `TOOL=T0` are left alone. `INITIAL_TOOL` is the name of the OrcaSlicer placeholder (`[initial_tool]`) a start macro is handed the first tool by; `TOOL=<n>` is how tool-changer macros commonly name a tool (`SET_TOOL_TEMPERATURE TOOL=1`). Both are read as a tool number with no other plausible meaning. Several on one line are each mapped from their original value.

**What it does not rewrite.** Everything else, deliberately:

- Other per-tool parameters passed to a start macro: `EXTRUDER_TEMP`, `EXTRUDER1_TEMP`, `T0_TEMP`, `TOOL_TEMP`, `EXTRUDER=` and the like. Their names are the user's own macro convention. `EXTRUDER_TEMP` is tool 0's temperature in one config and "the print temperature for whichever tool starts" in another, and a permutation applied to the wrong reading heats the wrong head. Guessing is worse than saying so, so these are reported instead (below).
- `SET_PRESSURE_ADVANCE EXTRUDER=...`, `ACTIVATE_EXTRUDER EXTRUDER=...`, `SET_GCODE_VARIABLE` and any other command naming a tool that is not in the list above.
- Anything inside the user's Klipper macros. The rewrite sees only the file.

Each line is transformed from its ORIGINAL text and no line needs to see any other, so a swap (`1<->2`) cannot chain. That independence is what lets the rule run file to file: `apply_to_file(in_path, out_path, remap)` holds one line at a time, so a 400MB job costs what a 4KB one does. `apply_to_string()` runs the same per-line rule over content a caller already holds; a file being printed goes through `apply_to_file()`. Byte-for-byte contract either way: unmatched lines pass through untouched, CRLF survives, and a final line with no trailing newline keeps it that way.

**The warning for what it leaves.** `GcodeToolRemapper::unremapped_tool_params(line)` returns the keys of the tool-naming `KEY=VALUE` parameters on a line that the rewrite leaves alone: any key containing `EXTRUDER` or `TOOL`, a bare `T` key (MedusaHC's own `MHC_SET T=<n>`), or a `T<digits>` key. `INITIAL_TOOL` and `TOOL` are reported only when their value is not a plain number (`TOOL=T0`), because that is exactly when the rewrite leaves them. It lives beside the rewrite so the two read one key list (`kToolParamKeys`): a key the rewrite learns to handle stops being reported in the same change. `helix::printer::start_params_remap_leaves()` (`include/ams_remap.h`) adds the strategy half: only `GcodeRewrite` edits the file, so only it can leave a stale tool number there, and every other strategy answers empty. `PrintSelectPanel::start_macro_remap_note()` feeds it the `PRINT_START`/`START_PRINT` line the ops scan already cached for the selected file (`PrintPreparationManager::print_start_for()`, which answers only for the file the scan was built for, and which the pre-print temperature pass reads too), and the Filament Mapping page shows the result as a warning banner above the tool rows (`FilamentMappingOverlay::set_start_macro_note()`, `ui_xml/filament_mapping_overlay.xml`). No scan for this file, no start line, or no reported keys means no banner.

The banner also follows the picks. The key list is computed once per open, but whether it shows is decided by `helix::printer::start_macro_note_shown()`, true only while the page's current picks move at least one tool off its own number. Those picks are read through `helix::printer::gcode_rewrite_remap()`, the same function `PrintSelectPanel::apply_remap()` builds its rewrite map with, so an auto or unmapped pick (`mapped_slot` -1) is not a move here for the same reason the rewrite leaves it alone. Identity picks rewrite no tool number and leave the start line consistent with the body, so they show nothing. `FilamentMappingOverlay::rebuild_rows()` publishes the visibility, and every change to the picks (a row pick, the auto-color toggle, a recalculation, a show after Cancel restored the originals) ends there. The banner is advisory: it does not block the remap, because a macro that already heats every tool it is handed is correct as sliced.

The detector is a name heuristic. It reports `EXTRUDER=285` on a line where that is a temperature, and it cannot see a macro that heats a tool it looks up some other way. The first costs one unnecessary warning; the second is why the user guide recommends putting tool heating in plain `M104`/`M109 T<n>` lines the rewrite does move.

Backends are consumers, not implementers: `AmsBackend::get_remap_strategy()` routes (`include/ams_backend.h`). `Native` (Happy Hare, AFC, CFS on Creality's own module, AD5X IFS, Tool Changer with klipper-toolchanger, QIDI Box) and `PrePrintSend` (the U1 emits firmware-native `print_task_config` gcode, a CFS Fork with `BOX_PRINT_MAP` the map of the next print, no file rewrite) never reach the remapper. AFC firmware that maps tools per print itself, and a Fork without a print map, answer `None`. `GcodeRewrite` is the generic fallback for firmware with no internal routing table. A tool changer driving swaps with its own `T<n>` commands rather than klipper-toolchanger takes it (`AmsBackendToolChanger::get_remap_strategy`), because `ASSIGN_TOOL` does not exist there and Klipper answers an unknown command by logging it and carrying on, so a remap sent to such a machine reads as applied and prints the firmware's own mapping. Every MedusaHC takes it, with or without klipper-toolchanger beside its controller, because its own `T<n>` macros do the swap and `ASSIGN_TOOL` never changes them ([FILAMENT_BACKEND_MEDUSAHC.md](FILAMENT_BACKEND_MEDUSAHC.md#tool-mapping)). ACE will adopt it once its `ACE_CHANGE_TOOL` family is implemented and validated, and until then ACE stays `None` (`include/ams_backend_ace.h`).

When it runs, the production path is `PrintSelectPanel::apply_remap()` -> `PrintPreparationManager::modify_and_print_with_remap()` (`src/ui/print/ui_print_preparation_manager.cpp`), file to file at every stage: download the original to a temp file, rewrite it to a second temp file through `apply_to_file()`, upload that, and print it via the HelixPrint plugin under the ORIGINAL filename. No stage holds the job in memory. A remap that changes no line prints the original directly, no copy. When the plugin reports its `server_edits` feature ready, nothing is downloaded or uploaded: the remap travels as a one-edit `tool_remap` list to `server.helix.print_edited`, and the plugin applies the same per-line rule beside the file (`moonraker-plugin/helix_edits.py`), pinned to `apply_to_file()` byte for byte by `tests/fixtures/gcode_edits/` ([PRINT_START_INTEGRATION.md § How a choice reaches the sliced file](PRINT_START_INTEGRATION.md#how-a-choice-reaches-the-sliced-file)). That copy prints even when it changes nothing. The staged upload path is built by `helix::gcode::make_rewritten_gcode_path()`, the one spelling of that name, because the post-print cleanup, the startup sweep and `resolve_gcode_filename()` all recognize a staged copy by its prefix, and a path built any other way is invisible to all three at once.

The strategy is guarded in `open_remap_modal()` (`include/ui_panel_print_select.h`), which declines on the detail view's `current_remap_block()`; that asks `gcode_rewrite_block()` (`include/gcode_rewrite_block.h`) rather than testing for the plugin itself: rewriting a file before printing is the same act the pre-print options perform, and two copies of "may we modify this file" is how one of them ends up offering a picker the other would refuse. `tests/unit/test_gcode_tool_remapper.cpp` pins the four families, the detector and the swap collision-safety; `tests/unit/test_start_macro_remap.cpp` pins the strategy half, the pick rule, the scan lookup and the note text; `tests/unit/test_filament_mapping_overlay.cpp` pins that the banner tracks the picks and never leaks into a show that set no note (the subjects behind it are process-wide).

User-facing counterpart: [Filament Mapping § Printers that map filament by rewriting the file](../user/guide/filament.md#printers-that-map-filament-by-rewriting-the-file).

### AD5X IFS material/color reconcile (insert, #1065/#1071)

Native ZMOD has no per-port spool identity: color and material are firmware's, and brand,
spool name, the Spoolman link and weights exist only in the lane's record, which survives an
eject and insert (#1071). `check_external_color_change()` and `check_external_type_change()`
copy a firmware color or type change into the record, and hold their baseline while the lane
does not read present, so a change that arrives before presence is not lost (#1065).
[FILAMENT_BACKEND_AD5X_IFS.md § "Lane identity"](FILAMENT_BACKEND_AD5X_IFS.md#lane-identity-what-the-firmware-holds-and-what-lane_data-holds)
has the full write and read rules.

**Spool retention on eject.** On AFC and Happy Hare the firmware states the
lane's spool id, so a lane's link is whatever firmware says now, and Spoolman's
details count only for that id. **Firmware that has its own retention setting
owns it.** AFC reports a per-lane `remember_spool`; a lane at `false` that
empties drops every HelixScreen record of its spool
(`AmsBackendAfc::forget_lane_spool_locked()`), so the screen shows what AFC and
Mainsail show. Once every lane reports it,
`ISpoolRetention::firmware_owns_spool_retention()` (`include/ams_spool_retention.h`) is true and the overlay shows a
switch bound to `ams_device_ops_printer_retains_spool_info`
(`printer_retains_spool_info()`, true when every lane remembers) that writes
through `set_firmware_spool_retention()` (`AFC_SET_REMEMBER_SPOOL` per lane).

### OrcaSlicer compatibility: by backend

Every printer gets an AFC-standard `lane_data` record for each edited lane, written by
HelixScreen or by the firmware, so every one of them reaches OrcaSlicer with no
additional configuration. **Verified against OrcaSlicer upstream/main
(post-2.4.0-beta nightly)**, source MoonrakerPrinterAgent.cpp
`fetch_moonraker_filament_data()`.

| Backend | Writer | Key style | How OrcaSlicer picks it up |
|---------|--------|-----------|----------------------------|
| AD5X IFS | HelixScreen (`FilamentSlotOverrideStore`); Kiln OS from plugin API 1.12 (`src/printer/firmware_lane_writer.cpp`) | `laneN` (1-based) | `lane_data` namespace |
| QIDI Box | HelixScreen (`FilamentSlotOverrideStore`) | `laneN` (1-based) | `lane_data` namespace |
| Snapmaker U1 | HelixScreen (`FilamentSlotOverrideStore`) | `T<n>` (0-based): tool changer | `lane_data` namespace |
| ACE (Anycubic ACE Pro) | HelixScreen (`FilamentSlotOverrideStore`), or the ACEPRO driver where its config has it sync `lane_data` | `laneN` (1-based) | `lane_data` namespace |
| CFS (Creality K2) | HelixScreen (`FilamentSlotOverrideStore`) | `laneN` (1-based) | `lane_data` namespace |
| OpenAMS (klipper_openams) | HelixScreen (`FilamentSlotOverrideStore`) | `laneN` (1-based) | `lane_data` namespace |
| AFC / Box Turtle | AFC's own Klipper plugin | `T(n)` per mapping (virtual-tools firmware, #832); `laneN` (1-based) before | `lane_data` namespace (AFC is the originator) |
| Happy Hare | Happy Hare's own Klipper plugin (components/mmu_server.py `push_lane_data`) | `lane<gate>` (0-based: `lane0`) | `lane_data` namespace: Orca prefers it over the live `mmu` object |
| Tool Changer | HelixScreen (`FilamentSlotOverrideStore`) | `T<n>` (0-based) | `lane_data` namespace |

The key style is derived from the AMS type (`lane_key_style_for(get_type())`),
not hardcoded per backend: tool changers (Snapmaker U1, generic
klipper-toolchanger) write `T<n>`, filament systems write `laneN`. See the
interoperability subsection below.

All HelixScreen writers share the `FilamentSlotOverrideStore`; AFC and Happy Hare each write
`lane_data` via their own Klipper plugins, and so do the ACEPRO driver and Kiln OS where
they are its writer. Beside such a firmware HelixScreen keeps what the firmware has no field
for in a private namespace. **HelixScreen never writes
`lane_data` for the AFC or Happy Hare backends**: those plugins own their
records, and HelixScreen's AFC/HH backends route user edits through G-code
(`SET_COLOR`/`SET_MATERIAL`, `MMU_GATE_MAP`) only. The reason is stronger than
clobber risk: AFC deletes every key in the namespace on each Klipper boot
(AFC.py `delete_lane_data()`) and rebuilds it lane by lane as PREP advances,
so a record we wrote there would vanish on reboot, and a *read* landing in that
window sees a partial namespace. Treat `lane_data` as neither durable nor
atomic for AFC. User overrides go to a private namespace instead (#1158).
(HH's `push_lane_data` writes the namespace and Orca prefers it; the live `mmu`
Klipper object is the fallback.)

**AFC moved its outer key from `laneN` to `T<n>`** (shipped on upstream `DEV`
2026-08-16, Klipper-Add-On #832: the 1.3 release line). One lane can answer
to several `T` commands under virtual tools, which a lane-name key cannot
express, so each mapping gets its own record and the record carries no lane
identity. So the live AFC reader
(`apply_lane_data` in `ams_backend_afc_status.cpp`) joins `T(n)` keys through the
firmware-asserted tool mapping (parking a payload that lands before any
mapping and replaying it once one arrives: the DB query is one-shot). The override-store
reader needed nothing: it is key-agnostic and HelixScreen authors no records
on AFC printers. Full analysis, including the new key-space overlap with
Mainsail, is in
[`../specs/filament_slots.md` § "Shipped: AFC moved from `laneN` to
`T<n>`"](../specs/filament_slots.md#shipped-afc-moved-from-lanen-to-tn-virtual-tools-firmware).

#### Schema lineage and what Orca actually matches on

- **AFC pioneered the base schema**: keys `color` / `material` / `bed_temp` /
  `nozzle_temp` / `scan_time` / `td` / `lane` / `spool_id`, DB key 1-based
  (`lane1`…), inner `lane` field 0-based. Older AFC emits **no** vendor field.
- **Happy Hare extended it** with `vendor_name`, `name`, and `filament_id`
  (`push_lane_data`, authored by `ammmze`). HH's `filament_id` is a **Spoolman**
  DB id, not an OrcaSlicer preset id.
- **AFC then adopted HH's two keys verbatim**, plus `initial_weight`
  ([AFCProject/AFC-Klipper-Add-On#833](https://github.com/AFCProject/AFC-Klipper-Add-On/pull/833),
  closing #808). `lane_data` is a shared namespace, so the deliberate call was
  one spelling per value across backends rather than each writer using its own
  attribute names. **`lane_data` and AFC's `get_status` therefore disagree on
  purpose**: status reports the same brand as `spool_vendor` (and the name as
  `filament_name`), because that dict mirrors `AFCLane`'s attributes and is
  AFC's own surface, not a shared one.
- **OrcaSlicer reads only `lane` / `material` / `color` / `bed_temp` /
  `nozzle_temp`**, and matches a lane to a filament preset **by the `material`
  type string alone** (`filament_id_by_type`, falling back to generic
  OrcaFilamentLibrary ids like `OFDSrzZ8`, Generic PLA). It ignores `vendor_name` and
  `filament_id` today, and never writes `lane_data` back. So brand has no
  effect on the slicer's preset pick: "Generic PLA" and "Elegoo PLA+" both
  resolve to a generic PLA preset. Emit canonical material strings (`PLA`,
  `PETG`, `ABS`…); marketing names won't match. (Vendor-aware matching for the
  generic Moonraker sync is proposed upstream on
  `feat/moonraker-vendor-aware-filament-match`; until it lands, assume the
  type-only behavior above.)

#### Two-string identity: `material` (Orca wire) vs `filament_type` (HelixScreen)

A lane's display type and its Orca match string are **not the same string**.
HelixScreen stores the precise identity the user chose: `ASA-GF`, `PLA Silk`,
`PPS-CF`, but Orca can only match a type string its own library carries. Writing
the precise string verbatim gives the wrong preset: OrcaSlicer resolves an
unmatched `material` to **the first library preset whose name contains "PLA"**
(Preset.cpp:3300), and because that bogus id then resolves cleanly it
**short-circuits the similarity search** that would otherwise have found a closer
type (PresetBundle.cpp:3320-3346). So `ASA-GF` synced as *Generic PLA*: PLA
temperatures on a glass-filled ASA, while the color came through untouched.
(Verified against the pinned OrcaSlicer source, not secondhand docs.)

`to_lane_data_record()` therefore emits two keys:

- **`material`**: the Orca wire string, derived by `filament::orca_match_type()`
  (`filament_variants.cpp`): explicit `orca_type_overrides` entry → the type itself
  if Orca's library carries it → the base polymer with the type's one filler
  (`PA12-CF` → `PA-CF`) if the library carries that → `extract_base_material()`
  base polymer if the
  library carries *that* → otherwise the type as stated, since Orca shows a lane
  with no material as empty (`filament::lane_record_material()`). The library-type set and the override table
  are generated into `assets/filaments.json` (`orca_library_types`,
  `orca_type_overrides`) by `scripts/import_orca_filaments.py`.
- **`filament_type`**: the precise identity. Orca ignores it; HelixScreen's
  reader (`from_lane_data_record()`) prefers it over `material`, then the legacy
  `helix_material` older HelixScreen records carry, so the on-device AMS screen
  still shows `ASA-GF` even though the same lane synced to Orca as `ASA`.

Nothing rewrites an older record in place: it reads through the legacy
spellings, and the next edit writes the Lane Status Surface RFC's shape. The Orca tables are
pre-warmed on the main thread at startup (`filament::warm_orca_tables()`, called
from `SubjectInitializer`) so the first match never parses the asset on a
WebSocket background thread.

#### Vendor / product-name aliases (`vendor_name` / `name`)

Brand and product name have **one agreed spelling in `lane_data`**: HH's
`vendor_name` / `name`, which AFC adopted in #833, plus the legacy keys we
emitted before that settled:

| Value | `lane_data` (AFC + HH) | HelixScreen legacy | AFC `get_status` only |
|-------|------------------------|--------------------|-----------------------|
| Brand | `vendor_name` | `vendor` | `spool_vendor` |
| Product name | `name` | `spool_name` | `filament_name` |

The third column is **not** a `lane_data` spelling: it is what AFC's status
dict calls the same values, and `AmsBackendAfc` meets it only on the status
path.

HelixScreen's writer (`to_lane_data_record()` in
`filament_slot_override_store.cpp`) emits the shared keys only. Its reader
(`from_lane_data_record()`) reads the shared keys first and falls back to our
legacy ones, so records an older HelixScreen wrote still read.
AFC's status parse (`read_vendor()` in `src/printer/afc_status_parse.cpp`) runs a wider ladder because it serves both
surfaces: `vendor_name` (lane_data), `spool_vendor` (status), then `vendor` /
`brand` defensively. **`filament_id` is never guessed:** it carries the linked
spool's own Orca id, else an id the catalog records for the one product picked,
else `null`. There is no deterministic (vendor, material) to Orca `setting_id`
mapping (the ids number in the hundreds and churn across releases).

### `lane_data` interoperability (outer-key contract)

`lane_data` is a **shared namespace with multiple writers and multiple
readers**. The authoritative, source-verified contract lives in the public
spec: [`../specs/filament_slots.md` § "Interoperating readers and
writers"](../specs/filament_slots.md#8-interoperating-readers-and-writers).
Read that section before touching key formatting or the read path. The
summary:

- **Writers and their key style**: HelixScreen (`T<n>` on tool changers,
  `laneN` otherwise), AFC (`T(n)` per mapping since the virtual-tools firmware,
  `laneN` before), Happy Hare (`lane<gate>`, 0-based), Mainsail #2510
  (`T<n>` on Spoolman + tool changer).
- **Readers**: OrcaSlicer is **key-opaque** (reads the inner `lane` field, never
  the outer key: MoonrakerPrinterAgent.cpp:780), requires the inner `lane`
  to be a JSON **string**, and does **no deduplication**. HelixScreen's reader
  is **key-agnostic** and prefers the canonical key for its own style on
  duplicates (`parse_namespace_document` in `filament_slot_override_store.cpp`).
- **The collision hazard is not a wrong outer key**: it is the **same inner
  `lane` under two different outer keys**, which Orca renders as two trays for
  one slot. A tool changer converges on `T<n>` (matching Mainsail) to avoid
  exactly this, and a slot whose record was read under another key is written
  back under that key.

Verify a wire-format claim against the tools' **source** (Orca's
MoonrakerPrinterAgent.cpp, the AFC plugin), never their PR or release text.

---

## Filament Catalog (`filaments.json`)

HelixScreen ships one data file, `assets/filaments.json`, holding two tables:
the material **types** (PLA, ABS, PETG, … with their temperature, drying,
density and compat-group data) and the **branded** products that inherit from
them. The catalog is generic infrastructure, not CFS-specific: the CFS backend
decodes material ids through it, and the catalog picker, the AMS edit overlay
and the material settings manager all read it (consumers below).

### Material types

The `types` array is the only copy of the per-type table. It is hand-maintained
inside the generated file: `scripts/import_orca_filaments.py` reads it back from
the existing output, uses its nozzle ranges to fill products that carry none,
and writes it through unchanged (it refuses to write an output with no `types`).

```json
{"name": "PLA", "category": "Standard", "nozzle_min": 190, "nozzle_max": 220,
 "bed": 60, "chamber": 0, "dry_temp": 45, "dry_time": 240, "density": 1.24,
 "compat_group": "PLA", "note": "why a value is what it is (ignored at runtime)"}
```

At runtime `filament::materials()` (`include/filament_database.h`,
`src/printer/filament_database.cpp`) is the effective table: the shipped
`types` with the user overlay's `types` merged in (below). It is an immutable
`shared_ptr` snapshot swapped under a mutex, safe to read from any thread, and
every `const char*` a `MaterialInfo` carries points into an append-only intern
pool, so a name handed out before a reload stays valid after it.
`filament::shipped_materials()` is the shipped rows alone, the defaults a user
override is measured against. `find_material()`, the category and compat-group
helpers and the drying presets all read `materials()`.

- **Loading.** First use loads it; `SubjectInitializer::init_core_and_state()`
  warms it on the main thread next to the Orca tables. A parse callback discards
  every top-level key but `types`, so the products are never materialized.
  `reload_materials()` re-reads both files after an overlay write.
- **Missing or unparseable asset.** The table is empty and an error is logged.
  `find_material()` misses for every name, so temps read 0 and compatibility
  reads "unknown, compatible": visibly wrong rather than confidently wrong. A
  broken install is the only way to get here (fonts and XML live beside it).
  There is deliberately no compiled-in fallback copy: two copies drift.

### Schema

Each entry in the `filaments` array is one branded product:

```json
{
  "id": "creality-cr-abs",     // stable slug; user overrides target this
  "brand": "Creality",
  "name": "CR-ABS",            // display = "{brand} {name}"
  "type": "ABS",               // resolves to a `types` entry
  "nozzle": 260,                // recommended nozzle temp (°C)
  "bed": 60,                    // recommended bed temp (°C)
  "nozzle_min": 240,            // OPTIONAL - only emitted when it differs from the type's range
  "nozzle_max": 280,            // OPTIONAL
  "density": 1.24,              // OPTIONAL - else inherit type
  "codes": { "cfs": "07001" },  // OPTIONAL, open scheme-keyed map (see below)
  "orca_id": "OGF...",          // provenance: OrcaSlicer filament_id (NOT a CFS code)
  "source": "orca"              // provenance: orca | cfs-seed | helix-seed | vendor-spec | user
}
```

Most Orca-derived entries are **thin**: just `id, brand, name, type, nozzle,
bed, source`. Everything else (nozzle range, bed if unset, chamber temp, dry
temp/time, `compat_group`, density) **inherits from the base `type`**, the
same way a product does at runtime (see `EffectiveFilament` below). A field is
only written to the file when it *differs* from what the type would already
supply: keeps the catalog small and keeps regen diffs meaningful.

### Type inheritance

Products don't duplicate physical data: they carry deltas over their base
material type:

```
EffectiveFilament = filament::find_material(product.type)   // type (shipped ◀ user `types`)
                     ◀ product's own JSON fields              // product overrides
                     ◀ user overlay entry (same id), if any    // user overrides
```

`nozzle_min` / `nozzle_max` / `bed` / `density` / `chamber_temp_c` /
`dry_temp_c` / `dry_time_min` / `compat_group` all come from the type unless
the product JSON explicitly sets them. Every product's `type` must resolve to
a type in `filament_database.h` (directly or through an alias); the data-integrity
checks in `tests/unit/test_filament_data_invariants.cpp` fail on one that does not.

### The `codes` map (scheme-keyed, open-ended)

Hardware/RFID codes live in a scheme-keyed map so multiple, possibly-colliding
namespaces coexist and a new decoder drops in with **no schema change**:

| scheme | meaning | status |
|--------|---------|--------|
| `cfs` | Creality Filament System numeric hardware code | **live**: decodes CFS box-reported material codes |
| `rfid` | future vendor-neutral / generic RFID standard | reserved (not populated) |
| `snapmaker` | Snapmaker U1 `filament_sku` | reserved: U1 exposes a real per-material SKU (`print_task_config.filament_sku`), but no seed table exists yet |
| `bambu` | Bambu `filament_id`/RFID (`GFA00`…) | reserved: could auto-derive from `orca_id` later |

Each scheme is indexed independently (`by_code[scheme][code] -> product`), so
a `cfs` code can never collide with an `rfid` or `snapmaker` code that happens
to share the same digits.

### `FilamentCatalog`: transient, on-demand access layer

`include/filament_catalog.h` / `src/printer/filament_catalog.cpp`. **No
`::instance()` singleton**: unlike the rest of the printer-state layer, this
is a scoped value type: construct it, query it, let it fall out of scope. Idle
RAM footprint is zero; nothing is parsed until something asks for it.

```cpp
// Small slice: only products carrying a code in one scheme. Used by CFS decode.
// Shared and cached until a save changes the user overlay.
auto cat = FilamentCatalog::load_codes_cached("cfs");
const EffectiveFilament* mat = cat->resolve_code("cfs", mat_id);

// Whole catalog + user overlay merged in. What the catalog picker browses;
// transient for the lifetime of a picker session, not resident otherwise.
auto full = FilamentCatalog::load_full();
```

Other query methods: `resolve_id(id)`, `products_for_type(type)`,
`products_for_brand(brand)`, `all_brands()`, `all_products()`. The one resident
piece is the coded slice: `load_codes_cached()` keeps it per scheme and rebuilds it
when a save bumps `user_overlay_generation()`, so a CFS poll parses nothing.
`load_codes()` is the uncached build behind it.

**Consumers.** The CFS code decodes material ids through
`FilamentCatalog::load_codes_cached("cfs")`
(`src/printer/cfs_status_parse.cpp`, `src/printer/ams_backend_cfs_edits.cpp`). On the UI side,
`FilamentCatalogSelector` (`src/ui/filament/ui_filament_catalog_selector.cpp`) is the
vendor/type/product browser; `FilamentCatalogPickerOverlay`
(`src/ui/filament/ui_filament_catalog_picker.cpp`) is a thin `OverlayBase` panel over it, where a tap
on a product row is the pick and closes the panel (Back picks nothing),
which the spool editor opens from "Browse catalog..." (§ "The lane spool editor"). The editor's
Material list reads the pure family queries `all_families()` (or `families_allowing()`
under a firmware list) and `variants_in_family()`, its Brand list `all_brands()` and its
Product list `products_for_brand()`, keyed on `filament::display_family()`; a recycled grade (`rPLA`) files under its
polymer there as the Recycled variant, while `extract_base_material()` keeps it a
material of its own for compatibility and temperatures. `FilamentProductEditOverlay`
(`src/ui/filament/ui_filament_product_edit_overlay.cpp`) is the production author of the
user overlay: its form handler builds the product objects and calls
`FilamentCatalog::save_user_products()`. `material_settings_manager.cpp`,
`filament_variants.cpp` and the subject/XML registration path round out the
reader list.

**Favorites.** Catalog rows can be starred (#1100). The ids persist globally
in Config at `/filament/favorite_ids` - a root-level path, deliberately
outside the per-printer prefix, because a starred filament is a user
preference that follows the user across printer profiles
(`include/filament_favorites.h`). `load_favorite_ids()` re-reads Config on
every selector rebuild with no cache, so a star toggled anywhere is visible
everywhere; `toggle_favorite()` persists immediately, with no separate save
step. In the selector, favorites surface as a pseudo-vendor row that leads
the vendor list (a control byte in its internal name keeps it from colliding
with a real vendor), and starred rows float to the top of their vendor's
list. The picker can open on a given vendor, the Favorites view included
(`FilamentCatalogPickerOverlay::set_seed_vendor()`,
`FilamentCatalogSelector::favorites_vendor()`): the spool editor's **Favorites ★**
brand entry opens it there. The spool editor reads the same ids for its spool tiles
and stars a product from its Filament page (§ "The lane spool editor").

### User overlay format

user_filaments.json (resolved through `writable_path()`, so it follows
`HELIX_CONFIG_DIR`, and linked into `printer_data` by the installer) is the one
file for everything a user contributes about filaments: material types,
products, and Orca-type hints. It is also the file users hand-edit, and the user
guide documents its shape (`docs/user/guide/settings/printing.md` § "Editing
materials and brands by hand"), so treat field names as a public format.

```jsonc
{
  "types": [
    // A name matching a shipped type (any case, aliases resolved) is a sparse
    // merge_patch over it; the shipped spelling stays canonical. A new name
    // defines a type: category defaults to "Custom" and compat_group to its own
    // name, so endless spool never cross-matches it. Entries with no name are
    // skipped. preheat_macro / macro_handles_heating live here too.
    // Hand edits are sanitized: a known numeric field holding a non-number
    // (a quoted "205", or null, which merge_patch reads as delete) is dropped
    // with a warning so the shipped value stands, and a new type without
    // nozzle_min > 0 && nozzle_max >= nozzle_min is skipped with a warning.
    {"name": "PLA", "bed": 65},
    {"name": "PEKK", "nozzle_min": 330, "nozzle_max": 360, "bed": 120}
  ],
  "filaments": [
    // Product entries: override built-ins by id, or add new ones. Merged by
    // FilamentCatalog::load_with_overlay(). See the "effective filament"
    // structure in include/filament_catalog.h for the full field set.
    {"id": "polymaker-abs-pro", "nozzle_min": 265, "nozzle_max": 285, "source": "user"},
    {"id": "acme-custom-petg", "brand": "Acme", "name": "Custom PETG",
     "type": "PETG", "nozzle": 240, "source": "user"}
  ],
  "orca_type_map": {
    // Helix display name -> Orca wire string. Single map by design - users
    // contribute *overrides*, not library-type membership, which stays a
    // shipped-asset concept (assets/filaments.json's `orca_library_types`).
    // Resolution at orca_match_type() step 1 makes user entries always win
    // over shipped ones. An empty-string value is the documented "suppress"
    // case: emit nothing for this type rather than a wrong match. See the
    // spec's § Drift for the safety rationale.
    "PLA-BioTough": "PLA",
    "WeirdResin": "",
    "CustomASA": "ASA"
  }
}
```

**Material overrides.** `MaterialSettingsManager` is the sparse view of the
overlay's `types` (which of `nozzle_min`, `nozzle_max`, `bed`, `chamber`,
`preheat_macro`, `macro_handles_heating` the user set) and their writer: the
Material Temperatures screen calls `set_override()` / `clear_override()`,
which read-modify-write only those six keys of one entry, keep any other key a
user hand-authored, drop an entry left with nothing but its name, then reload
the table. `clear_override()` on a user-defined type does nothing (its temps
are its definition) and the screen hides Reset for it. Quick-button choices
(`preset_materials`) stay in `settings.json`: they are a UI choice, not material
data.

**The preset's macro mark and the picker's row.** A preset whose material names a macro
(`MaterialOverride::names_a_macro`) shows the `script_text` glyph, bound to
`preset_material_<slot>_has_macro` from `src/settings/preset_materials.cpp#refresh_subjects`; the spool
preset's is bound to `filament_spool_preset_has_macro`. The glyph sits before the name while the
name fits beside it, and before the temperature line in a narrower button (480x320 and 480x272):
`src/ui/filament/ui_panel_filament.cpp#preset_fit_temps` measures both with
`helix::ui::label_width`, asks `fits_beside()` in `include/helix/ui/text_metrics.h` (the rule
`show_label_that_fits()` uses too) and publishes `preset_material_<slot>_mark_beside_name` (the
spool preset has its own), the markup shows one glyph or the other from it, and the same fit
leaves the temperature line only the room the glyph takes. Both rows are `clickable="false"`, so
neither takes
a press from the button. A hold on a preset still opens `filament_catalog_picker`; for
that caller the panel shows a row bound to `catalog_picker_macro_shown`, `catalog_picker_macro_set`,
`catalog_picker_macro_heats` and `catalog_picker_macro_name`, and its click opens the material's edit
view through `MaterialTempsOverlay::show_material`. The selector sits in a host that fills what the
body has left, so the product list gives the row its height and ends above the buttons. Whether a
macro heats is `MaterialOverride::macro_heats`, asked by
`src/printer/macro_executor.cpp#plan_material_preheat`, by the edit view's `material_macro_heats`
subject, and by the row.

**The rule every material preset runs.** `src/printer/macro_executor.cpp#plan_material_preheat`
and `src/printer/macro_executor.cpp#execute_material_preheat` serve the Filament screen's preset
buttons, the Home preheat tile and the nozzle presets of the temperature graph screen
(`src/ui/controls/ui_overlay_temp_graph.cpp#on_temp_graph_preset_clicked`). Every graph preset
button, in the grid, in the portrait strip and in the small twin, carries the mark through the
shared button's own icon, `icon="script_text"`, hidden while
`preset_material_<slot>_has_macro` is 0. Its name is capped at what the button holds beside
the mark, so a name that fits shows whole and a longer one ends in dots inside the button
(`src/ui/controls/ui_overlay_temp_graph.cpp#fit_preset_names`). The room is the button's width
less 2px at each edge, because the centered row sets a group wider than the content box into
the padding: ABS/ASA beside its mark fills the 72px twin's button at 480x320 to that. The cap
is set when the overlay opens, when a preset's name changes or its mark appears or leaves, on
a language switch and whenever a button resizes.

A preset aimed at a tool that is not mounted sends its
temperatures itself, because a heating macro heats the mounted tool. A refused plan sends nothing: `MACRO_MISSING` publishes a notice naming the macro, and
`MACRO_UNCONFIRMED`, planned until `PrinterDiscovery::objects_reported()`, says the printer is
not ready, because an empty macro list is no observation. A caller makes its plan before it
moves its own selection: a refused tap leaves the Filament screen on the material it had.

**Migration from `settings.json`.** `MaterialSettingsManager::init()` moves any
`material_overrides` left in `settings.json` into the overlay's `types`
(`bed_temp` becomes `bed`, `chamber_temp` becomes `chamber`; a field the overlay
already has wins), writes the overlay, and only then erases the key and saves
settings. It is keyed on the key's presence rather than a `config_version`
bump: a versioned migration would bump the version even when the overlay
write failed and never retry, while this one leaves settings holding the only
copy and retries next start. An overlay that exists but does not parse blocks
the migration the same way (an empty or whitespace-only file is no overlay yet,
for every reader and the writer alike), since saving over it would replace the user's hand
edits with the migrated entries alone. A settings restore from the rolling
backup brings the key back, and the merge is idempotent. The move is one-way: an
older build reads only `settings.json`, so a downgrade loses these overrides.

The sections are independent: a user can carry any of `types`, `filaments`
and `orca_type_map`, or none. A bare array is a product-only overlay (the
installer seeds `[]`). The shipped asset
(`assets/filaments.json`) keeps its own split between `orca_library_types`
(list) and `orca_type_overrides` (map) because the importer generates those
two differently: that distinction does not propagate to the user overlay.

**Wiring.** `SubjectInitializer::init_core_and_state()` warms the Orca tables
on the main thread (`warm_orca_tables()`), then immediately calls
`FilamentCatalog::load_user_orca_type_map()` and feeds the result to
`filament::merge_user_orca_overrides()`. The merge runs under
`g_orca_mutex`, so it is safe against concurrent `orca_match_type()` callers.
User entries land in `g_orca_overrides`, where resolution step 1 picks them
up before any shipped lookup. An empty `orca_type_map` (the common case when
no user overlay exists) is a no-op.

**Writing the overlay.** `FilamentCatalog::save_user_products(products)` and
`save_user_types(types)` each replace one section through one writer, a
temp-file + `rename` (POSIX rename is
atomic within a filesystem, so a **process** crash mid-write never leaves a
partial overlay: the rename either fully happens or doesn't). It does **not**
`fsync`, so this is not a power-loss durability guarantee; on the rare power
cut mid-save a filesystem could still surface a truncated file. That trade is
deliberate: the overlay is written only on user filament edits, and the
original is never modified until the rename succeeds. It performs
read-modify-write to preserve the other sections, migrates legacy
bare-array overlays to object form on first save (keeping their products), recovers from a corrupt
existing file rather than blocking the save (preserving the unparseable
original as `<path>.bak` for hand-recovery), and creates missing parent
directories. On a fresh install where no overlay exists yet, the write target
falls back to the primary path, `writable_path("user_filaments.json")`, so the first save can
create the file. The caller supplies pre-built
`nlohmann::json` product objects (one per entry, minimum field `id`) -
typically the modal's form-handler builds these. `orca_type_map` has no
write API today: contributing Orca-type hints is a power-user hand-edit
concern (see issue #1120 and the design spec's § Drift for the rationale -
a UI that invites "add Orca type" misleads users into thinking HelixScreen
can teach Orca new presets, which it cannot; Orca only matches against
types already in its own library).

### Regenerating the catalog

```bash
make regen-filaments                     # ORCA_TAG and ORCA_ID_TAG default to pinned tags in mk/filaments.mk
make regen-filaments ORCA_TAG=v2.4.1 ORCA_ID_TAG=v2.5.0-beta
```

This shallow-clones OrcaSlicer's `resources/profiles` at `ORCA_TAG` into
`build/orca-profiles` and at `ORCA_ID_TAG` into `build/orca-id-profiles` (sparse
checkouts, blob-filtered), runs
`scripts/import_orca_filaments.py` to resolve `inherits` chains, extract
facts, and union them with the preserved CFS-code seed
(`scripts/fixtures/filament_seed.json`), carries the hand-maintained `types` table
through from the existing file, writes `assets/filaments.json`, and discards the
cloned Orca checkout. Nothing from the Orca clone is committed, only the
derived output. Bump `ORCA_TAG` to refresh against newer Orca data.

Products come from the shared `OrcaFilamentLibrary` and from the vendor packs
named in `VENDOR_PACKS` (`scripts/import_orca_filaments.py`), for filament
brands Orca profiles only under their own printers (Eryone). To add a brand
whose pack is `resources/profiles/<Vendor>/filament`, add `<Vendor>` there and
regenerate. A pack's `@<nozzle>` and `@<printer>` variants are skipped in favour
of the base profile, and a profile that changes material from its template
keeps only the temps, range and density it sets itself. Pack types never join
`orca_library_types`: Orca shows those presets on that vendor's printers only.

A product's `orca_id` is the `filament_id` its profile declares, or the one it
inherits from a template when no other product inherits that same id. A
template shared by several products (Elegoo's `PLA @base` under fourteen PLA
variants) names none of them, so those products carry no `orca_id` and Orca
matches them by material type. The shipped catalog takes its temps from v2.4.1
and its `orca_id`s from v2.5.0-beta (`_attribution` says so): `ORCA_TAG` gives
the products and temps, and `ORCA_ID_TAG` replaces every product's `orca_id` with
the one the same (brand, name) carries at that tag
(`scripts/import_orca_filaments.py#overlay_orca_ids`). A product the ids tag has
no id for carries none. The importer refuses to overwrite a catalog whose
`_attribution` names a different ids tag than the one passed; moving to a new ids
tag is `make regen-filaments ORCA_ID_TAG=<tag> ALLOW_ID_TAG_CHANGE=1`.

Products that Orca does not profile live in `scripts/fixtures/filament_seed.json`
(`source` `cfs-seed`, `helix-seed`, `vendor-spec`), never only in
`assets/filaments.json`: a regen rebuilds every row from Orca plus the seed, so a
row added to the catalog by hand is gone after the next one.

`assets/filaments.json` is **generated but committed** (same pattern as fonts
and translations): cross-compiled targets need the file present without
running Python/git-clone during the build.

### Licensing and attribution

OrcaSlicer is AGPL-3.0; HelixScreen is GPL-3.0-or-later. HelixScreen never
ships OrcaSlicer's profile files: the importer clones them into scratch,
derives **facts** (nozzle/bed temps, density, not copyrightable expression),
and discards the clone. `filaments.json` carries a top-level `_attribution`
field naming OrcaSlicer, its repo URL, the pinned tag, and its license, e.g.:

```json
"_attribution": "Factual filament data derived from OrcaSlicer (github.com/SoftFever/OrcaSlicer, tag v2.4.1, filament ids from tag v2.5.0-beta, AGPL-3.0). No OrcaSlicer profile files are shipped."
```

---

## How a lane presents itself

Every surface that draws an AMS lane answers the same question first: does this
lane have filament, did it keep an identity after being ejected, or is it simply
unused. That question has one implementation: `classify_lane()` in
`include/ams_lane_state.h`, and three answers:

| `LaneState` | Meaning | Spool rendering | Bar rendering |
|-------------|---------|-----------------|---------------|
| `Present` | has filament | spool at fill level | bar at fill level |
| `Ghosted` | ejected, identity retained (#1071) | whole cell dimmed, last known fill | same |
| `Empty` | no filament, no identity | placeholder + "Empty" | nothing: the gap is the signal |

Two things about this are deliberate and easy to undo by accident:

**Ghosting dims the whole cell, never one element.** The spool, the material
label and the percent fade together, applied with `lv_obj_set_style_opa()` on the
widget root using the `ghost_opacity` token. A per-element opacity produces a
ghost too faint to read: a bar's fill is only a pixel or two tall at the sizes
bar mode actually runs at, so the dimming has to be what carries the signal.

**A ghosted lane shows its last known fill.** Drawn at full strength, an emptied lane's
bar would read as loaded. It is safe only
because the whole cell is dimmed: the dimming is the disclaimer. Do not reuse
`lane_fill_level()`'s ghosted value on a surface that does not dim.

`UNKNOWN` is classified as `EMPTY`, so it inherits the identity split, except that a lane
with a configured weight is `Ghosted`. Most `SlotStatus::UNKNOWN` assignments are skeleton
construction before firmware data lands, and a few last: an AD5X whose IFS does not answer,
a `lane_status` lane with no presence reading, a QIDI or ACE state word the parser does not
know. Treating it as `Present` would show filament nobody reported.

Loaded-ness and error are **decorations** layered over a base state, from their
own subjects. A blocked lane still has filament; an active lane is still
`Present`.

The classification is published per lane as `ams_slot_<n>_lane_state`;
`ams_lane_bar` consumes it. The mini status strip is built from XML components
(`ams_mini_status_frame`, `ams_mini_spool_cell`, `ams_lane_badge`, `ams_tool_badge`, the
`ams_mini_bypass_*` parts, `ams_mini_unit_row`, `ams_mini_unit_group` and `ams_mini_spools_row`
in `ui_xml/components/`); C++ keeps its
measured layout, sets each lane's text with `set_row_label_text()` and marks ghost and active
lanes as states. Converting the remaining surfaces (`ui_panel_ams_overview` mini-bars,
`ams_slot`) is tracked in prestonbrown/helixscreen#1368, which also carries the
open question of how much of the per-lane loop can be expressed in XML.

### The mini status strip's spool layouts

Spool mode never draws a lane below a usable size: a spool of `kAmsUsableSpoolPx` (36 px, `include/ui_ams_slot_layout.h`),
its number whole in its badge, its material and remaining line whole in their font
(`include/ui_ams_mini_status.h`). Lanes that do not fit at that size scroll sideways instead of
shrinking:

- **Every lane fits**: the lanes wrap into the rows that give the largest spool.
  `helix::ui::plan_ams_mini_grid()` is the packing rule: each unit's lanes stay together, a
  unit wider than a line wraps into even rows, and the line width that gives the largest spool
  wins. The type follows the cell: the largest name font that keeps every name whole and
  every percent beside its tool chip.
- **They do not**: `helix::ui::plan_ams_mini_scroll()` keeps the widget's full height, lays
  the lanes in as many rows as fit at the usable size (spools capped at 56 px so more lanes
  stay in view), and scrolls sideways, the box at the edge cut off and the scrollbar under it.
  Unit boxes sit in one line and snap as they scroll.
- **Not even one usable row**: the bar view.

The remaining line reads grams when the lane knows them, else the percent, and is the first
thing dropped for a usable spool. Each lane shows its tool (`ams_tool_badge`, when
`slot_tool_badges_informative()`), and the active lane's cell is tinted. The XML attribute
`fill` (`helix::ui::AmsMiniFill`) sets how far the spools grow: `"true"` (Print Status's
lane tray) and `"auto"` (the Home tile) to 120 px. Only `"auto"` puts each unit of a
multi-unit rig in a box titled with `unit_display_name()`, unless the boxes cost the spool more
than a third when every lane fits (`ams_mini_grid_prefers_flat()`) or half the rows when they
scroll.

### The mini status strip's bar layout

The bar view (tiles narrower than `w_normal()`, and the spool view's fallback) draws one
`ams_lane_bar` per lane, sized by the room it has rather than capped at a lane count.
`helix::ui::plan_ams_mini_bars()` is the rule: each unit's lanes stay together and in order,
the units break into as many lines (`ams_mini_unit_row`) as gives the largest bars, and every
bar is one size, its width capped at an eighth of the tile and its height at four times that.
A bar is at least half again as tall as it is wide. One line of bars keeps a margin (80% of the tile's height);
stacked lines use all of it.

- **Two or more units**: each unit sits in an untitled `ams_mini_unit_group` box, and the unit
  holding the active lane is checked, drawn in the shared `chip_active` highlight.
- **Too tight for every box**: only the active unit keeps its box, hugging its bars.
- **Too tight for readable bars** (narrower than 4 px or shorter than 8 px): whole units drop
  from the end, never the active one, and "+N" counts their lanes. A lone unit too wide even
  alone (a 12-gate ERCF on a micro tile) shows the lanes that fit and counts the rest: its first
  lanes, or a window ending on the active lane when that lane lies past them, with one "+N" on
  the right for the lanes on either side.

Units past the eighth (`kMaxUnitRows`) are not drawn in either view.

### The bypass on the mini status strip

`ui_ams_mini_status` (the Home panel's Multi-Filament System Status widget and the
Filament panel's strip) draws the bypass exactly where the AMS panel's path does:
`bypass_node_visible_for()` (`include/ui_bypass_spool_widget.h`) decides whether it is on
the strip at all, so the **Always Show Bypass Spool** setting applies here too. It sits after
every unit's lanes, past a thin vertical divider, and reads the external spool
(`BypassView` in `src/ui/filament/ui_ams_mini_status.cpp`: shown, the spool, whether it is
the node feeding the toolhead).

- **Bar mode** (1x tiles): one lane-width `ams_lane_bar` past the divider, in its own
  column (`ui_xml/components/ams_mini_bypass_column.xml`); on a strip whose units take several
  lines the bar spans every line. The bar layout counts it as one more bar beside every line
  (`AmsMiniBarMetrics::side_bars`).
- **Spool mode** (2x and wider): one more spool cell labeled with the external spool's
  material, or "External" when none is recorded. It is pinned at the right, outside the
  lanes' horizontal scroller, so it stays visible however far the lanes scroll; when the
  lanes overflow, they stand above their scrollbar rather than under it.

An engaged bypass wears the active ring (`ams_draw::set_active_ring()` on its spool, the active flag on its bar) that the loaded lane otherwise wears. None of
the bypass inputs (`ams_supports_bypass`, `ams_bypass_active`, the external spool, the
always-show setting) bumps `slots_version`; each has its own observer, and the strip
redraws only when the `BypassView` it derives changes.

---

### Insert prompts

`FilamentInsertWatcher` opens the slot editor on a lane's `slot_insert_presence()`
going empty to present, unless the lane's tag reader names the spool
(`slot_insert_identity()`, `lane_insert_action()` in `include/filament_insert_policy.h`).
While it waits on the reader or holds the editor open it claims the lane
(`claim_insert_prompt()`, `include/ui_insert_notice.h`), and the "Same spool?"
notice stays quiet for a claimed lane. That suppression only works when the
reader answers after the presence edge, as on the U1's Pending path. A backend
that queues the notice from the same parse as the edge can still show both.

## UI Panels

### AMS Panel (`ui_panel_ams`)

The detail panel showing slots, path visualization, hub sensors, and the currently loaded filament for a single backend. Opened as an overlay from the Filament nav panel or from the AMS Overview Panel.

Key features:
- Slot grid with overlap layout for >4 slots (shared via `ui_ams_slot_layout.h`)
- Path canvas showing filament routing from slots through hub to toolhead. On a PARALLEL
  path a tap on another tool's head offers to switch to it through `offer_tool_change()`
  (`TOOL_ABSTRACTION.md` § "Requesting a Tool Change from the UI"); a tube, spool, the
  mounted head or a head mapped to no tool opens the slot context menu
  (`FILAMENT_PATH_CANVAS.md` § "Cache & Invalidation" has the hit-test)
- Unit scoping: can display a subset of slots for a single unit within a multi-unit backend

#### The dry-box unit (`ams_detail_update_tray`)

A backend with a physical tray draws its slots as spools standing on the floor of a
box, under a glass lid when it has any climate data. The pure math is
`include/ams_tray_projection.h` (`helix::ui::tray`, tested by `[ams][tray]`); the
drawing is `src/ui/filament/ui_ams_detail.cpp`.

- **One camera.** `proj(x, y, z) = (x + K*z, y - RISE*z/DZ)`: x along the row, y
  screen-down at the front plane, z depth from the front wall (0) to the back wall (DZ).
  `K = kDepthSkew = 0.45` is also the spool flanges' ellipse ratio, so spools, box and
  lid share one projection. `DZ = box_depth(spool)` is a spool diameter plus 10%,
  `RISE = box_rise(DZ)` 9% of it; the back wall is `space_md` taller than the front.
- **Box.** Behind the spools (`slot_grid` `DRAW_MAIN`): back wall, floor, left wall.
  In front (`slot_tray` `DRAW_POST`): the translucent front wall, the right side face,
  the edges. Its x extent comes from the slot row: the outer lane lids
  (`lane_lid_half_width`) meet its corners. Spools stand on the floor, flange bottom
  `kSpoolFloorGap` above the floor's front edge, drawn at mid-depth; up to four slots
  stand at `spool_pitch()` (72 px at 800x480) from the left, and the slot layout
  (`ams_detail_slot_layout`) reserves the box's overhang.
- **Lid.** `lid_mode()`: no physical tray, no lid; a unit reading or a supported dryer
  gets one lid over the row; per-lane readings get one lid per lane, and each lane
  shows its humidity behind a droplet above its material label instead of the unit
  readout. The lid is a half ellipse on the chord from the front-wall top to the
  back-wall top whose crest clears the spool tops by `kLidGap`. Behind the spools a
  tinted shell (the back wall repainted over it); in front clear glass, a denser right
  cap, one diffuse sheen (`sheen_rows`: a blurred 7 px band at profile angle 112°,
  fading in from the left cap and out before the right), the silhouette edge and the
  cap rims. `reduced_effects()` keeps outlines only.
- **Labels.** Lane labels sit `space_md` above `unit_top_y()` (the lid's top) or,
  without a lid, above the back-wall top and the spool tops. What a label reads is
  `src/printer/filament_display_name.cpp#slot_card_lines`, applied by
  `src/ui/filament/ui_ams_slot.cpp#apply_slot_label`. With up to four lanes
  (`kSlotCardMaxTwoLineCount`) a named spool shows its name over its material: the name
  is `slot_card_name()` (`spool_name`, then the Spoolman identity's `filament_name`, then
  `color_name`, with no algorithmic color fallback), and the lower line is
  `ui::lane_material_text()` ("Empty", "--" or the material). The label drops to one line
  for an empty lane or a lane nothing names (the material text), and for a name that
  already states the material (`helix::name_states_material`: case-insensitive, every
  material token contained in the name, so "PLA+ Bone White" states "PLA+") or a lane with
  no material (the name). With five or more lanes the label is always the material line
  alone, and a non-Empty material is cut to `kSlotCardCrowdedMaterialBytes` (4) bytes.
  Up to four lanes share one row. Five or more stagger so neighbors never share a row
  (`include/ui_ams_slot_layout.h#ams_stagger_row`): below the medium breakpoint they
  alternate between two rows (odd lanes nearest the spools) in `font_xs`, one line
  apart (`ams_stagger_row_height`), each ellipsized to its two-lane span
  (`ams_stagger_label_width`); from medium up seven or more lanes take three rows and
  five or six two, 1.5 lines apart, running high, mid, low, mid. A dashed leader runs
  from a raised label down to its spool. The narrow label band is what keeps the
  toolhead whole at 480x272 with eight lanes: the path canvas reports the glyph's drawn
  box (`ui_filament_path_canvas_get_toolhead_box()`), and `[ams][tray]` pins it inside
  the canvas there.
- **Labels over a drawn unit** (a unit's art or the drawn tray, labels on `labels_layer`).
  Each label stands over its own spool and drops a short straight dotted tick to the spool
  top (`src/ui/filament/ui_ams_detail_labels.cpp#place_unit_labels`). An empty lane shows no label and no tick: its
  "+" badge says it, and the backend's slot status decides, so the label comes or goes the
  moment a lane fills or empties (the lane spool's listener, `unit_view_lane_changed`,
  lays the labels out again without placing the tray). Labels take the fewest rows, up to
  three (two on a compact screen, Tiny and below; `ams_over_lane_label_rows`), that show
  every name whole, else at least three characters before the ellipsis, cycling label by
  label; at the most rows a label with no room for three characters is left out. Each keeps clear of its same-row
  neighbors and of the ticks of labels in higher rows, and stays inside the unit's row
  (`ams_over_lane_label_spans`); centered where the room allows, it slides off a crowded side
  with its tick still under it.
- **Badges.** Each lane's number badge stands on the box's front face
  (`tray::lane_badge_origin`): its right edge inside the lane's lid edge, or centered on
  the lane when the pitch is too tight, never below the box. The per-slot tool badges
  (T0, T1, ...) show only when they add something to the lane numbers
  (`include/display_numbering.h#tool_badges_add_information`): an identity map in index
  space (tool N feeds slot N, which displays as lane N+1) hides them; a remap, a tool
  with no lane, or an empty map shows them. Under a unit's art each number stands right of
  its lane's tube, level with the lane's sensor band under the drawing's slanted foot
  (`art_lane_band_drop`), all in one row: readable where the lanes leave room, as dots
  where they do not. An empty lane's number carries no "+" there, since the drawing marks
  the bare bay (`src/ui/filament/ui_ams_detail.cpp#ams_detail_update_tray`).
- **A drawing too tall for its path.** Under a unit's art the path keeps the height it
  needs at full size (a full-size head, the buffer on the trunk), found by the planner
  itself (`ui_filament_path_canvas_required_height()`). Where the path falls short, or the
  diagram runs past the screen, the unit's spools are capped for that unit, slot count,
  width and screen, and the panel lays it out again (`ams_detail_sync_lane_entry()` returns
  true); a unit that fits is untouched. The drawing keeps at least half the size its width
  gives it; past that the head gives up the rest (OpenAMS at 480x272). In portrait both
  AMS panels scroll, the diagram whole on screen and the sidebar's actions below it at
  their own height (`ams_sidebar.xml` binds its height: full in landscape, content in
  portrait).
- **Environment pill.** `ams_env_pill.xml` (instance `env_indicator` in
  `ams_unit_detail.xml`) floats over the unit view, so where it stands never sizes the
  row (the row's height feeding the pill's place would never settle). Beside a unit with
  no drawing the row keeps its width as right padding: the box narrows to make room and
  box and pill center as one. `ams_detail_update_tray()` records a plan
  (`EnvPillPlan`: against the box's right end, `tray::pill_left_x`, at the box's height,
  unit top to front bottom; under a drawn unit, its bottom right corner), and
  `update_env_pill()` (`src/ui/filament/ui_ams_detail_env_pill.cpp`) is its one writer:
  it places the pill from the plan, the labels and the bypass spool's room through the
  pure `env_pill_spot()`. It holds two rows, a thermometer beside the temperature over a droplet beside
  the humidity (color-coded by the material comfort range); the box is too short at
  the small sizes to stack each icon over its value. While the unit dries the
  temperature row turns to the heat icon and the dryer's short status (time left) in the
  warning color. It hides with no environment data, and the box gets the width back.
  Tapping it opens the environment overlay for its unit.
- Face and glass colors are `ams_unit_detail.xml` tokens (`tray_*_dark` and
  `tray_*_light`).

#### The operation sidebar (`ams_sidebar.xml`)

The right column, shared by the AMS panel and the overview's unit view
(`AmsOperationSidebar`), top to bottom:

- **Loaded strip** (`ams_loaded_card.xml`), a ghost card (the plain `ui_card` on the panel
  background, like the print status temperature card): a color bar (`loaded_swatch_narrow_w`) beside
  two lines, `ams_current_slot_text` ("Current: Gate 1") with the remaining weight, then the
  filament's name on one line (`ams_loaded_name_line_h`), ellipsized. The clog and buffer
  meters sit under the lines in landscape and on their right in portrait while the unit is
  idle, and hide during any operation (`ams_action ne 0`). From the medium breakpoint up they keep their full form (arc over
  reading over source; slider over reading over label); below it they shrink to one small
  row (a small arc beside its reading, the `swap_vertical` icon beside the buffer reading).
  While a lane is loaded (`ams_filament_loaded`) a tap on the strip opens that lane in
  `AmsEditOverlay` (`AmsOperationSidebar::handle_loaded_card_tap`): the editor when the lane
  links a Spoolman spool or Spoolman is absent, the spool picker when Spoolman is up and the
  lane links none. With nothing loaded the strip takes no taps. Its inner containers are
  `clickable="false"`, so a press anywhere on it reaches the strip.
- **Status** (`status_section`): the action detail in `text_body`, on its own line at every
  size. While the sidebar preheats for a load it reads "Heating nozzle"
  (`preheat_status_text`): the step list's heat step carries the live "current / target"
  reading, so the reading appears once. Only with no step list does the status carry it.
- **Step progress** (`progress_stepper_container`): shown during an operation, in the room
  the hidden meters and action buttons leave. A four-step swap load fits without scrolling
  at 480x272.
- **Actions** (`action_buttons_container`): the bypass row, then the buttons two to a row
  at every size, icon over label in landscape (`stacked_subject="ams_actions_stacked"`,
  a `<subject_expr>` in the sidebar). The grid is `styles.action_grid` on
  the container and `styles.action_cell` on each button (48% wide, height pinned to
  `touch_target_min`: a stacked `ui_button` asks for 100% of a content-height parent, which
  in a wrapping row never settles). Each row is centered, so a row the buttons do not fill
  (AFC's Unload, Home, Settings leaves Settings alone) keeps the cell width and stands in
  the middle. The whole action area hides during any operation.

With the bypass row and four buttons (Unload, Home, Check slots, Settings, the most any
mock backend shows) the column does not scroll at 480x272, 480x320 or 800x480. A backend
that shows a fifth button adds a third row, which scrolls at 480x272.

#### Portrait

`ams_panel.xml` and `ams_overview_panel.xml` are one tree each, restyled on `ui_is_portrait`
(`bind_style_if_eq` pairs on the panel, its content column, the left column, the path
containers and the right column). In portrait the panel is a column, top to bottom: the
header; the loaded strip with the status line and the Bypass toggle (its icon alone) at the
end of its row, so they cost the diagram no row of their own (below medium the strip stands
as two lines at the status line's height: the lane and its filament across the first, the
weight and meters on the second, the toggle over the status text at the end; from medium up
one row, its lines truncating first); the
diagram full width, filling the height the right column leaves, the canvas tucking 12 px
under the box instead of 8; and the right column as the bottom section at its own height,
holding the actions and, during an operation, the step progress. Nothing scrolls: the unit's
spools size down until the toolhead and the actions stand whole on screen
(`src/ui/filament/ui_ams_detail_labels.cpp#ams_detail_fit_unit_to_path`).

The strip and the status line are one instance each. They live at the top of the sidebar,
and `AmsOperationSidebar` moves them into the panel's `portrait_summary_slot` in portrait
and back on rotation (`src/ui/filament/ui_ams_sidebar.cpp#place_summary`). The
meters are constructed from the strip itself and the swatch is looked up in it, so they
follow it; the slot carries the sidebar instance in its user data, so the Bypass toggle's
callback (`bypass_inline`, shown only in portrait, hidden during any operation like the
landscape `bypass_row`) routes from either place.

The portrait header names the system instead of the screen: [back] [logo] NAME on both
panels (the AMS panel's `ams_system_name`/`ams_system_logo`, the unit view's
`ams_page_unit_name`/`ams_page_unit_logo`), the "Multi-Filament" title and ":" hidden, the
logo and name centered in the header's height (`flex_track_place` center, the name at
content height). The logo hides when the system has none (`ams_system_has_logo`,
`ams_page_has_logo`). The name is the unit's (`unit_display_name`) when the system is one
unit with a display name, else the backend's type name, else its type, so it is never empty while a backend
exists; the logo is always the system's. Landscape keeps its rule: title, then ":" + logo + name from
SMALL up.

The full-width box takes the same rules as landscape at the same breakpoint: two label rows
below medium, three from medium up; the environment pill still costs the row its width.
The sidebar tightens for portrait: its gaps drop to `space_xxs` and the status line's
vertical padding to 0. The strip's meters stand on the right of its two lines and follow
the breakpoint like landscape: the small row below medium (the strip stays 37 px), the full
form from medium up (the clog arc's growth is capped by `ams_clog_arc_max`). From medium up
the text column is wide, so the weight follows the position (`position_hug`, at most 70% of
the column) instead of ending the line beside the meters; below medium it ends the line.
Below medium, where the bottom section is about 70 px, the four
actions sit in one row (`styles.action_cell_quarter`, stacked icon over label: a 60 px cell
has no room for both side by side), and the step progress is a row instead of a list
(`include/ui_ams_slot_layout.h#ams_stepper_horizontal`): a four-step list needs about 90 px
there. The row shows only the current step's label, centered under its dots
(`ui_step_progress_set_current_label_only`), because a label under each of four 66 px steps
collides; the row is 39 px. The portrait 2x2 cells (480x800 and up) lay each button's icon beside its
label: the longest, "Check slots", takes 126 px of a 223 px cell at 480x800. In the overview's unit view the page dots take
their own row under the path, which the unit sizer counts below the diagram
(`on_screen_bottom`), and the unit view's row gap is `space_xxs`, so the unit view fits 272x480
and 320x480 without scrolling. `[portrait]`
pins the 272x480 panel: the strip and status above the diagram, the bottom section under
it, the capped canvas with the toolhead whole, eight lane badges apart.

### AMS Overview Panel (`ui_panel_ams_overview`)

Grid of unit cards showing all units across the system, above the system path canvas. Each card is a miniature visualization of the unit's slots. Clicking a card zooms inline into the **unit view**, which pages through the units starting on the tapped one (see "The unit view" below). Back from the unit view returns to the cards; Back from the cards leaves the panel, and reopening the panel opens the cards.

Key files:
| File | Purpose |
|------|---------|
| `include/ui_panel_ams_overview.h` | Class with the overview's cards and the unit view's page state |
| `src/ui/filament/ui_panel_ams_overview.cpp` | Card creation, the unit view, paging, slot layout |
| `ui_xml/ams_overview_panel.xml` | Two-column layout: cards and system path, or the unit view, on the left; loaded info right |
| `ui_xml/ams_unit_card.xml` | Mini unit card with slot bars and hub sensor dot |
| `include/ams_unit_pages.h`, `src/ui/filament/ams_unit_pages.cpp` | The page model: `build_unit_pages()`, `page_of_unit()`, `initial_unit_page()`. Pure data, no LVGL |
| `src/ui/filament/ui_filament_path_plan.cpp` | Off-page chip placement (`offpage_chip_rect`) |

**The one model**: every overview draws chains of `units -> hub -> buffer -> toolhead`. A hub joins the paths of every unit on it (units naming the same non-empty `AmsUnit::hub_id`; a unit with none is a hub of its own). A hub has at most one buffer (the FPS of an OpenAMS lane), and a buffer belongs to exactly one hub. `ams_draw::compute_system_tool_layout()` computes `SystemToolLayout::hub_groups` (each hub's units and toolhead). A hub is a combiner, so the overview draws a hub box only where two or more lines enter one toolhead and one leaves: a unit card stands for the merge of its own lanes, a line that is the only one into its toolhead has no box, and every line into a shared toolhead (any unit, any topology, a shared hub or several hubs of their own) meets in ONE box above it. `syspath::nozzle_feed()` makes that call for the plan and the canvas. With several toolheads the tube router (`include/tube_router.h`) lays every line out: a drop from its card, one diagonal jog at the steepest slope the height allows, and a drop into its nozzle or junction slot, in card order so no two lines cross or come within a haloed tube's width (a PARALLEL unit's lines jog as one ribbon). When the router cannot fit them, each line instead runs across at its own height, the heights chosen to the same rule. Cards scrolled off one side share one line per destination from that edge (the active unit's when it is among them), those lines a tube pitch apart under a "+N units" chip that counts the units past the edge; tapping it (or within a finger's reach of it) scrolls the card row toward them. A box stands only where two or more lines visibly enter it: when the units sharing a hub are all off-screen, their one line runs on to its toolhead with no box, the merge implied off-screen. Overview lines carry no hub-sensor bands; sensor detail stays on the unit pages, and the one-toolhead trunk keeps its own toolhead band. The one-toolhead drawing is the case where every unit feeds the one toolhead. A hub box reads HUB. A hub at a junction may carry its buffer: the box then holds the buffer's mini meter at its right end, the same meter the unit view's hub carries (`include/hub_buffer_meter.h`), its fill colored by the buffer's state; a buffer on a lone line is a box on that line holding only the meter. The meter shows what `ams_detail_buffer_box()` reports for the unit; the one-toolhead drawing shows the system reading the same way. A toolhead badge names the extruder (`E<n>`), or its position when the backend publishes no extruder, never a filament group. Bypass stays system-level in the one-toolhead drawing.

**Scope**: The overview panel queries `get_backend()` and displays all units from that one backend's `AmsSystemInfo` (e.g., AFC with several Box Turtle units). A printer has one filament system ([One Filament System per Printer](#one-filament-system-per-printer)).

#### Per-unit environment subjects and the `kMaxUnits` cap

Every unit card binds its temperature/humidity badge to a set of seven per-unit
subjects named `ams_env_ind_<unit>_{temp_text, humidity_text, humidity_status,
humidity_visible, visible, drying_active, drying_text}`. `AmsState` allocates
those statically, one set per unit, up to `AmsState::kMaxUnits` - **16**. That value is
`helix::kAmsMaxUnits` (`include/ams_types.h`), which also sizes
`SystemPathData::kMaxUnits`, so the widest rig the path canvas draws always has a
badge to bind. Each unit adds 11 registered subjects and 64 bytes of text buffers.

Cards are created for **every** unit the backend reports, cap or no cap.
`AmsState::env_indicator_subject_names(unit_index)` is the single place that
decides which names a card gets: the unit's own set below the cap, and the
always-off placeholders `ams_env_ind_off_flag` / `ams_env_ind_off_text` at or
above it. Past the cap the badge is simply hidden - slots, hub dot and error badge
all still render - and `create_unit_cards()` logs one line naming the cap.

**Do not expand the `ams_env_ind_%d_*` names at the call site.** Every card past
the cap would then bind seven names nothing has registered: seven `No subject was
found` parser warnings each, plus a permanently dark badge with nothing in the log
explaining it. `AmsState` owns the cap and the registrations, so it owns the naming
as well; raising the cap stays a one-constant change (`kAmsMaxUnits`).

The badge is per **unit** because a unit card is; what it opens is not. Tapping it
calls `open_environment_for_unit(unit)`, which resolves that unit's environment
**zones** and picks the detail view, a tab strip or the list from their shape - a unit
whose lanes each have their own box opens a list of boxes, not one card.
[FILAMENT_ENVIRONMENT_ZONES.md](FILAMENT_ENVIRONMENT_ZONES.md) has the model.

#### The unit view: one unit per page

Tapping a unit card zooms into the unit view (the container `unit_detail_container`; the
cards row and the system path hide while it shows). It shows **one unit per page**: the
unit's spool box above the filament path drawn the whole way, lanes through the hub and
buffer to the toolhead, as `AmsPanel` draws it. Paging swaps the unit and its lanes and
leaves everything downstream where it is. The overview itself is unchanged by it:
`AmsState::set_unit_view_active()` (`ams_unit_view_active`) is the one switch between
the two, and the header, the cards row, the system path area and the unit view bind it.

**Pages.** `build_unit_pages(info, is_drying)` turns the backend's units into pages. Units
naming the same non-empty `AmsUnit::hub_id` are consecutive pages (one group per hub, in
the order of each group's first unit); a unit with no `hub_id` is a group of one. Only
`AmsBackendOpenAms` publishes a `hub_id` (from the unit's FPS lane), so every other
backend gets one page per unit and no stubs: that is the honest picture, and generic code
never invents a hub. Absent units (an address held for a box not on the bus) get no page.
So the cards (in nozzle order) and the pages (grouped by hub) can list the units
differently; a card names its unit, and the view opens on that unit's page.
`UnitPage::unit_index` is the unit's **position** in `AmsSystemInfo::units`; the unit's own
number (`AmsUnit::unit_index`, which some backends never assign) is what
`AmsState::set_viewed_unit()` and `set_detail_env_unit()` are keyed on, so the panel
converts explicitly. A page is recognized across a rebuild by its unit's name (its first
slot when it has none), since neither a unit's position nor its first slot survives a
backend that sorts its units.

**Opening and updating.** The view opens on the page of the tapped card's unit and never
jumps pages on later state changes: when the system changes shape (units appear late, one
goes absent) the pages are rebuilt, the shown unit stays shown while it still has a page,
and the page number is clamped when it does not. A panel covered by an overlay and
reactivated keeps its page; closing the panel returns it to the overview. A closed panel's
observers skip everything; the next open syncs once. The drying flag on the stubs follows
`AmsState::get_units_dryer_version_subject()`, which bumps whenever the *set* of units with
a running dryer changes (a unit on another page has no subject of its own to watch).

**Declarative surface.** `AmsState` publishes `ams_page_count`, `ams_page_current`
(0-based), `ams_page_has_prev`, `ams_page_has_next` (1 only when a neighboring page
exists), `ams_page_unit_name` and `ams_page_unit_logo` through `set_unit_page()` and
`set_unit_page_header()`. The arrows hide with `bind_flag_if_eq` on the has-prev/has-next
subjects and click through `on_ams_page_prev_clicked` / `on_ams_page_next_clicked`; the
dots are `<repeat count="ams_page_count">` in their own container, each styled by
`bind_style_if_eq ... ref_value="$i"` against `ams_page_current` (white from the text
token, the current page's in the accent). An action that is unavailable is hidden, never
disabled. The header reads "Multi-Filament", a colon, the unit's logo and its name; below
the SMALL breakpoint the title and the colon give way to the logo and name.

**The hub on a page.** Each unit's lanes converge into a hub sized for them, as on the
single-unit panel. The hub stands on the centered unit's center line, so paging changes
only its width, and only where the lane counts differ.

**Measured layout (C++).** The arrows are 48 px touch targets at every breakpoint
(`ams_page_arrow_hit`, with a smaller disc drawn inside where room is tight). They float
over the path canvas's left and right edges, level with the hub box, which only the canvas
knows (`ui_filament_path_canvas_get_hub_box()`); the panel repositions them on every page
and whenever the canvas resizes. On a canvas so narrow that the hub box leaves no room for
an arrow beside it (480x272 and 480x320, where the hub spans the spools) they sit just
below the box, either side of the trunk, and the stubs get the room the arrows no longer
claim. The dot pitch starts at `space_sm` and closes toward a
floor of `space_xxs` as pages are added, so the row keeps fitting. Past the floor the row
keeps that pitch and scrolls to keep the current page's dot in view.

**Swipe.** A horizontal swipe anywhere over the unit view pages: left is next, right is
previous, ignored where that arrow is hidden. `unit_detail_container` is declared
`gesture_bubble="false"` because LVGL sends a gesture to the first ancestor that does not
bubble it; every child bubbles by default, so taps on spools, the environment pill and the
canvas are untouched. Only the unit view listens: a swipe over the overview pages nothing, and the
cards row scrolls as before. The plain swipe direction (`lv_indev_get_gesture_dir`) does not need
`LV_USE_GESTURE_RECOGNITION`, which gates only the multi-touch recognizers. The handler
calls `lv_indev_wait_release()` so the release that ends a swipe is not a click on the spool
it began on.

**Off-page stubs.** When other units of the shown unit's hub lie on earlier pages, a chip
on the hub's left edge says so (`+1 unit`, `+N units`, or `+N` where the full text has no
room), and units on later pages put one on its right edge. A tap on a chip pages toward
those units. While one of them is drying the chip carries the heat glyph the environment
pill shows. The canvas takes the counts through `ui_filament_path_canvas_set_offpage_units()`
and the tap through `ui_filament_path_canvas_set_offpage_callback()`. The chips stand beside
the hub on its rows, so they cross no tube. LINEAR, MIXED, PARALLEL and on-toolhead hubs draw
no chip.

**Bypass.** The bypass spool floats beside the path as on `AmsPanel`
(`bypass_spool_sync_from_state()` is the shared state push); the canvas draws the
connecting tube. The overview keeps its own overlay on the system path canvas.

**The environment pill follows the unit on screen.** The pill on the spool box's end binds
the `ams_env_ind_detail_*` subjects, which `AmsState::set_detail_env_unit()` points at one
unit and re-mirrors on every sync. The mirror is computed straight from that unit's data
(`compute_unit_env_indicator`), so it is right for any unit number, including those past
`AmsState::kMaxUnits` that have no per-unit subjects. The environment overlay watches the
unit's per-unit subjects and, for a unit without them, the same mirror.

### Filament Mapping Card (`ui_filament_mapping_card`)

The FILAMENTS card on the print detail view: one chip per used G-code tool, each a header
band in the file's color labeled with the file's material, over a body with the mapped
slot's spool dot, its label and a caret. The body carries no words, which would clip in a
52-80 px chip in other languages: an unmapped tool is an empty dashed spool
(`filament_outline`) and the caret inside the red outline; the dropdown keeps its words. The outline carries the only warning signal; the
card header has no lamps.

| Piece | Where |
|-------|-------|
| What a chip says (pure, no LVGL) | `include/filament_chip_model.h`, `src/printer/filament_chip_model.cpp` |
| Chip row and chip | `ui_xml/components/filament_chip_row.xml`, `ui_xml/components/filament_swatch.xml` |
| Publishing the chip subjects | `src/ui/filament/ui_filament_mapping_card.cpp#publish_chips` |
| The slot dropdown | `include/ui_filament_slot_picker.h`, `ui_xml/components/filament_slot_picker.xml` (+ `_row`, `_choice`) |
| Recording one pick | `src/printer/filament_mapper.cpp#pick_slot` |
| The tap gate | `include/ui_print_select_detail_view.h#PrintSelectDetailView/remap_tap_allowed` |

**The model.** Every decision a chip shows is a pure function in `filament_chip_model.h`,
and every match question inside them is answered by `FilamentMapper` (`materials_match`,
`classify_mismatches`, `color_distance`); nothing re-implements one.

- `chip_severity(tool, resolved)` -> `ChipSeverity`: `Block` (red) for no slot, an empty
  slot or a material mismatch; `Warn` (amber) for a color mismatch, only when the file's
  color is known; `Ok` (gray) otherwise, including Auto once it resolves.
- `chip_slot_label(slot, all_slots)`: the 1-based slot number ("3") when the slots span one
  unit, else unit and slot joined by `kUnitSeparator` ("2·1"). Units are counted by
  (backend, unit) in the order the slots first appear, which is the order the dropdown lists
  them, so "2·1" and the dropdown's "Turtle 2 · Lane 1" name the same lane. The G-code side
  is always `tool_label()` ("T4"), never renumbered.
- `rank_slots_for_tool()` / `slot_fit_text()`: the dropdown's order (Exact, ColorDiffers,
  MaterialDiffers, Empty; physical order inside a tier; an unknown file color never demotes)
  and its translated reasons ("exact match", "color differs", "material differs", "empty",
  plus ", also T0" for every other tool mapped to the slot).
- `used_materials_text()`: the details row's material, the used tools' materials
  deduplicated by exact spelling in tool order and joined by ", " ("PLA, PETG"); every
  material in the file until the used-tools set is known. The detail view publishes it
  (`PrintSelectDetailView::publish_material_text`) whenever the used tools or the palette
  change, so the row and the chips never disagree. The list view's per-file material is
  untouched.
- `loaded_severity()` / `LoadedRole`: the no-filament-system comparison, below.

**Subjects, not widgets.** The card creates no widget. It publishes
`filament_chip_count`, the per-chip indexed subjects `filament_chip_<i>_material`, `_slot`,
`_file_color`, `_file_color_known`, `_ink` (header text: 0 theme, 1 black, 2 white, from
`theme_manager_get_readable_on`), `_slot_color`, `_slot_colors`, `_slot_finish`,
`_slot_state` (0 no slot, 1 loaded, 2 empty, 3 swap, 4 unknown loaded filament) and `_severity` (the `ChipSeverity` value),
plus `filament_chip_more_count` and `filament_chip_more_text`.
`filament_chip_row.xml` repeats `filament_swatch` over `<repeat count="filament_chip_count">`
in a container of its own, then the "+N" pill. Severity drives `bind_style_if_eq` outlines,
and the colors bind through `<swatch_paint bind_color>` and `<color_dot color_subject>`
(`docs/devel/COLOR_SWATCHES.md`). Bound properties live in the component's `<styles>`, never
inline, because an inline `style_*` outranks a bound style. Subjects exist for
`kMaxFilamentChips` chips; past the row's fit (`chips_that_fit`, never below
`kMinVisibleChips`) the pill stands in. The chip width is the `#filament_chip_width` token
(52 to 80 px by breakpoint) and the header font the `#font_chip_material` ladder (bold from
the medium breakpoint, light 10 below, where a bold "ABS-GF" does not fit).

**A chip tap.** The chip's `filament_chip_clicked_cb` reaches the detail view's
`on_chip_clicked`, which passes the same gate the card's header tap does,
`remap_tap_allowed()`: `NeedsPlugin` opens the install help modal, any other
`RemapBlock` does nothing, `None` opens the picker. The caret binds
`color_card_remappable`, so it hides exactly when the tap would be refused. The header tap
still opens the full mapping modal.

**The dropdown.** `FilamentMappingCard::open_slot_picker()` shows the card's own
`FilamentSlotPicker` under the chip, headed "T2 · PLA", with Auto first, the ranked rows and
reasons, the current pick highlighted, and "More options…" as the extra row, which takes the
header tap's path (so it is gated the same way) into the modal. A pick goes through
`FilamentMapper::pick_slot`, the one path the modal's row picker uses too (slot, backend,
`is_auto`, `user_picked`, re-classification), then `set_mappings()` republishes the chips.
The picker is the same declarative component everywhere it appears (mapping modal rows, the
unload lane choice): it publishes `filament_picker_title`, `_row_count`, `_offer_auto`,
`_auto_selected`, `_has_extra`, `_has_cancel` and friends, and per row
`filament_picker_row_<i>_label`, `_material`, `_reason`, `_color`, `_colors`, `_finish`,
`_selected`, `_lane` (a `helix::ui::LaneState`: 0 present, 1 ghosted, 2 empty), `_warn`, up to
`FilamentSlotPicker::kMaxPickerRows`. Taps arrive on
one `filament_picker_row_cb`. One picker shows at a time, since the subjects are global.

**No filament system.** On a printer with one toolhead (`ToolState::has_multiple_toolheads()`
false) and no filament system, `filament_mapping::shows_loaded_for()` shows the card
whenever a used tool names a material; `shows_mapping_for()` and the print-start gate are
unchanged, so the bypass dead-control rule still holds. Chips compare the file against the
external spool (`get_external_spool_info()`): the first used tool's body is just the spool dot
in the loaded filament's color (a `help_circle` icon with a gray outline when nothing says
what is loaded), and later tools show a `swap_horizontal` icon and are always gray.
`current_remap_block()` returns `NoStrategy` in this mode, so the caret hides and a tap
does nothing, even on a backend that has a remap strategy but presents no filament system.

### The Tool Map editor (`ui_ams_tool_map_overlay`)

`AmsToolMapOverlay` (`include/ui_ams_tool_map_overlay.h#AmsToolMapOverlay`) edits the
printer's standing tool-to-lane table and its Endless Spool backups as one draft. It opens
from the **Tool Map** row in AMS device operations, shown when
`AmsToolMapOverlay::can_edit()` holds: the backend's `tool_map_tools_editable()` or an
editable Endless Spool. It is not Filament Mapping, the per-print choice a print start
offers. `HELIX_HAS_TOOL_MAP_EDITOR=0` (the K-Touch firmware) compiles out the editor, the
draft and the backend half below.

- **Tools** page: one `ams_tool_map_cell` per tool, painted with the lane it feeds. A ring
  marks a tool routed away from `tool_map_defaults()` (or from the opened state when the
  backend states no defaults); a warning marks a tool on an empty lane. **Runout** page: one
  cell per lane, lettered by Endless Spool group (Happy Hare) or numbered by backup (AFC,
  the mock).
- A tap opens `FilamentSlotPicker` on the cell. Every pick is a step in
  `helix::printer::ToolMapDraft` (`include/tool_map_draft.h`): **Undo** steps back,
  **Reset** stages `tool_map_defaults()` (hidden when the backend has none, as on AFC),
  **Back** drops the draft after a confirm.
- **Apply** compares `tool_map_state()` with the draft's base first. When the printer's map
  moved while the draft was open, a confirm offers Apply anyway or Reload.
  `AmsBackend::apply_tool_map()` then validates every change before sending any, and sends
  the tools half and the Endless Spool half as one batch each:
  `apply_tool_mapping_batch()` and `apply_endless_spool_batch()`. Happy Hare sends one
  `MMU_TTG_MAP MAP=` and one `MMU_ENDLESS_SPOOL GROUPS=`; AFC sends a `SET_MAP` per lane
  whose tool changed and a `SET_RUNOUT` per changed backup; the default sends one
  `set_tool_mapping_impl()` per changed tool.
- A remap's shape comes from `BackendTraits::remap_swaps_lanes`: AFC's `SET_MAP` trades the
  two lanes' tools, so the draft models a swap there and an assignment elsewhere.
- `EndlessSpoolCapabilities::edits_need_enabled` says the firmware drops a backup edit while
  Endless Spool is off (Happy Hare 3). The base refuses such an edit, single or batched,
  rather than send one the printer ignores.

### The lane spool editor (`ui_ams_edit_overlay`)

`AmsEditOverlay` (`include/ui_ams_edit_overlay.h#AmsEditOverlay`,
`src/ui/filament/ui_ams_edit_overlay.cpp`) is one NavigationManager overlay that shows
one page at a time. The `ams_edit_page` int subject picks the page (the `kPage*`
constants), and every page is a child of `overlay_content` in
`ui_xml/ams_edit_overlay.xml` hidden by a `bind_flag_if_not_eq` on that subject, so a
page switch is a subject write and nothing is rebuilt. The overlay is a destination
(`is_destination()`): full width, never a modal. It edits one **holder**: a lane, the external
spool, or a dryer place. The opener hands it a `SpoolPlace` (`include/spool_place.h`,
`lane_place()` / `external_place()`) carrying the holder's read, commit and undo.

#### The model: one draft, one Save

What the editor does is decided by a model with no widgets, `SpoolEditor`
(`include/spool_editor.h#step`). Each tap, printer read and save outcome is an `EditorEvent`;
`step()` is the only writer of `EditorState` and returns the effects (ask, toast, submit,
load the list, close, switch holder) the overlay carries out. After every step `render()`
derives the page, the footer note and the button states from the model, so no subject is
written from two places.

A holder holds a spool when one is assigned to it, a Spoolman link or a material, whatever its
sensor reads (`holder_holds()`). The draft is the `SpoolForm` (`include/spool_form.h`); edits
change the draft and nothing else, and **Save** sends them as one change. The screen follows
from the holder and the draft (`include/spool_editor.h#screen`):

| State (`EditorScreen`) | When | Shows |
|---|---|---|
| Empty | The holder holds nothing and there is no draft | The empty page |
| Showing | The holder holds a spool and the draft equals it | The summary; no Save; Back closes |
| Editing | The draft is a new spool, or differs from what the holder records | The summary with **Save**; Back asks **Discard changes?** |
| Saving | One change is in flight (the only stored state) | The summary with the form locked; the footer says what the save waits on |

The spool list and the form pages (Filament, Lane Settings, Spoolman Details) are sub-screens
(`SubScreen`) that sit over the state: they edit the same draft, and Back returns to the
state the draft now gives. The list never touches the draft. The footer's note says why Save is
disabled (`SaveBlock`: no filament, no color, no material, or a linked spool the holder no longer
records), "Not saved until you tap Save" for a new spool, or "Changes not saved".

The durable transitions (`include/spool_editor.h#step`, one `EditorEvent` each):

| From | Event | To | Does |
|---|---|---|---|
| any | Open | Empty or Showing by `holder_holds()` | Reads the holder; fetches its Spoolman record when linked; opened from the list entry it also loads the list |
| Empty, Showing | OpenList (Choose a Spool, Change Spool) | the same state + list | Loads the list |
| Empty, or the list | New, Same Filament | Editing (new spool) | A blank or full 1 kg draft; nothing is written |
| Showing | tap a field | the same state + page | Opens the panel or page |
| Showing | Remove, confirmed | Saving (Clear) | Submits the clear as the dialog saw it |
| Editing | Save, blocked | Editing | Button disabled; the note says why |
| Editing | Save, filament of a linked spool changed | Editing + **Different filament?** | Update in Spoolman or Unlink; dismissing keeps the draft |
| Editing | Save | Saving | Submits; the op follows the holder (`save_op()`): Edit while the holder still records the draft's spool, else Take (linked) or Untracked |
| Editing | Back | Editing + **Discard changes?** | Discard closes the editor, or moves to the holder a lane chip chose |
| Empty, Showing | Back | closed | |
| Empty, Showing | list pick, scan | Saving (Take or Untracked) | The spool goes in at once; the queue's toast offers Undo |
| Editing | list pick, scan | Editing | Refused: Save or discard first |
| Saving | any form event | Saving | Locked |
| Saving | saved | closed after a Save, a pick or a scan; else Showing | It closes once the change holds; a Remove and a one-tap fix stay open |
| Saving | failed | Editing with the draft kept (rebased onto the read), reason shown; after a pick, a Remove or a fix, the state before | Another spool now in the holder drops the draft instead |
| Saving | Back | closed | The queue toasts the outcome |
| any but Saving | lane chip | the other holder | Editing asks **Discard changes?** first |
| any | lane chip, save still running for that holder | unchanged | Toast "Still saving this spool…" |

**Leaving.** Back, Escape and the system Back are the same event (`hold_user_back()`): a page or
the list closes first, then a draft asks. Home, a lost connection and a printer switch take the
editor away without asking: a draft is lost with the toast "Lane 3: changes not saved", a save
in flight is reported by the queue. There are no parked drafts. Another opener over an editor with a draft asks the same
**Discard changes?** question ("Save or discard your changes first" while a page covers the draft).

**Reads under each state** (`EditorEvent::Kind::Read`, fed by `AmsEditOverlay::feed_read()`
from `AmsState`'s `slots_version` and `backend_generation()`):

- A read from another backend generation (the printer switched or was retargeted) closes the
  editor, toasting "changes not saved" over a draft.
- Showing or Empty: the holder's record refreshes. The same spool with only its weights or
  status changed keeps the record's details on screen; anything else drops to the holder as it
  reads and refetches the record.
- Editing: the same spool changed elsewhere rebases the draft (untouched fields follow, the
  changed ones stay). A spool pulled or run out keeps the draft, and Save puts that spool back
  in (`Take`, or `Untracked` for a spool no tracker knows). **A different spool** in the holder
  drops the draft with a toast naming both: "Lane 3 now holds Sunlu ASA Black; your changes to
  PolyLite PETG were not saved." A new spool is kept: it was going in over whatever is there.
- Saving: the read is noted; the queue follows the holder and the outcome brings the read.

A holder with a spool assigned shows its summary whatever its sensor reads, noted "Not loaded"
on a lane whose sensor reads empty. The empty page is only for a holder with nothing assigned.
The mock scenarios `lane2_filled` / `lane2_empty` flip a lane to watch it
([MOCK_ENVIRONMENT_VARIABLES.md](MOCK_ENVIRONMENT_VARIABLES.md#lane-sensor-scenarios)).

The save rule for the whole app is in `UI_CONTRIBUTOR_GUIDE.md` § "When a change saves".

#### Pages

| Page | `kPage*` | What it holds | Reached from |
|------|----------|---------------|--------------|
| Summary | `kPageSummary` (0) | The lane strip, the Filament, Color and Remaining fields, the temperatures, the lane settings row, the Spoolman Details row on a linked spool | Opening a holder that holds a spool or has a draft; Back from any page |
| Empty | `kPageEmpty` (1) | What the holder last held, **Same Filament, New Spool**, **New Spool**, **Choose a Spool**, **Remove** | Opening a holder with nothing assigned; a Remove that took |
| Spool list | `kPageList` (2) | The user's spools, titled **My Spools**; **New Spool** in the footer | **Choose a Spool**, **Change Spool**, the lane menu's **Select Spool** |
| Filament form | `kPageFilament` (3) | Brand, Product or Material, Color, Temps, and the spool tiles of a new spool | A tap on the Filament field when the catalog did not load |
| Lane Settings | `kPageLane` (4) | **Assigned Tool**, **Runout Backup**, Pressure advance, the runout sentence | The summary's lane settings row |
| Spoolman Details | `kPageDetails` (5) | Price, Location, Lot/Batch Nr, Notes, Print Label | The summary's **Spoolman Details** row, on a linked spool |
| Filament panel | its own overlay, `AmsEditFilamentPanel`, covering the header | Brands on the left, the chosen brand's products on the right, **Other** last | A tap on the summary's Filament field |
| Color page | `ColorPickerPage` over the overlay (`COLOR_SWATCHES.md` § "The color picker") | The picker, color chips, the multi-color row | A tap on the Color field |

The summary's footer carries **Remove** (outlined, danger color), **Print Label** where a label
printer is set up, and **Change Spool**; a draft replaces them with **Save**. The empty page's
footer carries **Same Filament, New Spool** and **New Spool**, or **New Spool** alone where the
holder has no last spool. The list's footer carries **New Spool**.

**Which page opens.** `show_for_place()` resets every per-session field and dispatches Open: the
holder opens on the summary when `holder_holds()` and on the empty page otherwise, so a tagless
spool is described on the summary rather than called empty. A lane its sensor reports empty
whose record is gone opens on the empty page, titled "Lane 3 is empty", or "Lane 3 has no
filament type set" when the sensor reads filament nobody described. `open_on_picker` (the lane
menu's **Select Spool**, the sidebar for an unlinked lane when Spoolman is set up) opens the
list over that state, and Back returns to it. The title follows the page
(`update_page_title()`): the holder's name on the summary and the empty page ("Lane 3", with its
unit when there is more than one: "Lane 3 · Turtle 1"; **External Spool** for the external
spool, `slot_index_ == -2`, which has no lane settings), **New Spool** while a new spool is the
draft, **My Spools** on the list, **Filament**, "Lane 3 Settings" and **Spoolman Details**.

The header's actions are `header_action`s: **Confirm** on the color page and **Scan Label** on
the first three pages where Spoolman is set up (never on the ESP32 build, which has no camera).
On the list the header also carries the search field.

#### The summary

A holder in a printer with more than one lane starts with the **lane strip**: a chip per lane
(its number and a color dot), the edited one lit, scrolling sideways
(`refresh_lane_strip()`, the `ams_edit_lane_*` subjects). A tap on a chip moves the editor to
that lane in place (`switch_lane()`); saves running for the lane left behind finish in the queue.
A holder outside the lanes (the dryer, the external spool) has no strip.

Under it, three fields in one row: **Filament** (brand and product, "Not set" for a lane nobody
has described, never a generic PLA), **Color** (the swatch and its name; the swatch alone at the
tiny and micro tiers) and **Remaining** ("850 g"). A field the draft changed carries "· changed".
Each opens its own panel: Filament the two-column panel below, Color the color page, Remaining the
shared numeric keypad. Under the fields the product's temperatures read, read-only
(`ams_edit_temp_text`, with the from-tag badge).

The Remaining keypad carries four preset buttons, 250, 500, 750 and 1000 g
(`ui_keypad_config_t::presets`); a tap types the weight and confirms it into the draft, and Save
writes it. Every weight comes from one answer, `shown_spool_weight()`: a spool going in reads the
size staged for it, a spool in the lane reads its own weights, a size the lane never recorded is
`spool_assign::kDefaultSpoolGrams` (1 kg) and an unknown remaining weight is a full spool of that
size. A typed weight above the size raises the size with it (`stage_weight()`).

The **lane settings** row is titled with the system's lane noun ("Lane Settings", "Slot
Settings", "Gate Settings") over what the lane does now ("Assigned T0 · Pauses on runout",
"Continues from Lane 4 on runout"). It shows where the Lane Settings page has something to edit
(Assigned Tool, Runout Backup or Pressure advance) or the firmware states what a runout does
(`update_lane_line()`, and the `bind_flag_if` on `lane_line`). Where the row only states a
runout and the unit has an Endless Spool switch, it is titled **Endless Spool** and a tap opens
the switch (`spool_assign::lane_tap()`); with neither, it is read-only. A linked spool shows **Spoolman Details** beside it; when both show
they share one line, so the page still fits.

**Remove** shows when the holder carries something to clear
(`AmsContextMenu::should_show_clear_spool()`) and the backend does not refuse the clear
(`AmsBackend::clear_spool_refusal()`). On the lane a print draws from (`lane_feeds_print()`, the
lane menu's rule, `include/filament_op_slot_resolver.h#clear_spool_blocked_by_print`) it is
disabled, with the reason beside it: "Lane 2 is feeding the current print. Clear it after the
print ends." One line at a time says "Loading lane details…", why a save is waiting ("Saves when
the load on Lane 2 finishes.", `save_wait_reason()`, else "Saving..."), or why it failed.

When the linked spool's record contradicts the lane (CFS, below), a note above the card names the
spool's values with **Unlink** and **Re-apply spool**. Each is a one-tap fix of the spool as it
is stored (`EditorEvent::Kind::Fix`), allowed only on the summary with no draft; the editor
stays open.

#### The empty page

The same card, ghosted (70% opacity, no fill): "Lane 3 is empty" (or "has no filament type
set") over "Last held: Polymaker PolyTerra" and its material and color, from `last_held_`, the
holder's record when the editor opened or the spool a remove on this page just took out
(`update_empty_page()`).

- **Same Filament, New Spool** (`handle_same_filament()`, shown when the holder last held a
  material) starts a draft of a full 1 kg spool of that filament: the identity of `last_held_`
  with its Spoolman link and spool name dropped. Nothing is written until Save.
- **New Spool** starts a blank draft (`handle_start_new_spool()`), full 1 kg.
- **Choose a Spool** opens the list.
- **Remove** shows for a holder that still carries a record or Spoolman link.

#### The spool list

With Spoolman the rows are its spools in recency order, searchable from the header by name,
brand, color or `#ID` (`filter_spools()`); without it they are the filaments this printer's
lanes have held (`include/lane_spool_history.h`: the printer's own Moonraker database, namespace
`helix-screen`, key `lane_spool_history`, most recent first, deduped, at most 12, recorded on
every saved assignment, one read-modify-write at a time, and never over a history whose read
failed), so the list follows the printer across screen reinstalls and other clients. The holder's
own spool leads with **Current** in place of **Use**, and the list builds at most
`spool_assign::kMaxListedSpools` rows (`render_spool_list()`; search reaches the rest). Each row
(`ui_xml/spool_assign_row.xml`) draws the spool at its remaining weight over the name and
`#12 · 850 g · 85% · 3 days ago` ("Full" for an unused spool), plus "in Lane 2" for a spool
another lane holds, or "in Lane 2, feeding the print".

A tap on **Use**, or anywhere on a row that has one (`handle_row_use()`), puts the spool in at
once as a `ListPick`; a scanned label does the same (`apply_scanned_spool()`). The lane's staged
settings go first. Then:

- A spool another lane links moves here, and that lane is cleared once this one holds it
  (§ "Saving"). A lane a print draws from, or whose clear is refused, stops the move before
  anything is written, and **Use** is disabled for a spool the print draws from.
- A Spoolman spool links the lane (`apply_spool_to_slot()`); a lane-history entry describes the
  lane with no link, and a catalog id it carries brings its product's temperatures back. The
  history keeps no spool's weight, so a lane holding a spool keeps the weight it reads and an
  empty one takes the size staged for it (`spool_assign::size_for_history_pick()`).
- The editor closes once the spool is in; the queue's toast names the lane and the spool and offers
  **Undo**, which puts the lane back while it still holds what the pick put in
  (`spool_assign::undo_still_applies()`).

Putting a chosen spool in a place needs no editor: `assign_spool()`
(`src/ui/filament/spool_place.cpp#assign_spool`) builds the same change (`pick_change()`) and hands it to
the queue, refusing a place whose change is still saving. A scan and a spool tag pick do not use
it: they link through `AmsState::link_spool_to_slot()`.

The list's states ride `edit_picker_state`: loading, a failed fetch (a tap retries), the rows, no
match and no spools. **New Spool** (the footer) starts a blank draft over the list's state
(`handle_start_new_spool()`).

#### The Filament panel

Brands in the left column, the chosen brand's catalog products in the right one, **Other** last
(the brand with no catalog product, keeping the material). Brands on this lane, then on the
printer's other lanes, then recent picks, then the favorites lead; the rest follow
alphabetically. A lane nobody described starts with nothing picked, a described one with its
brand and product marked. One tap on a product (or Other) puts it on the draft and returns to the
summary (`confirm_brand_panel()`); a second tap while the panel slides out does nothing. Back
drops the panel's pick only (`drop_brand_panel_pick()`). Each tap logs the lane, brand, product
and material at info level.

#### The Filament form

Rows read as sentences, a label column on the left and the controls on the right. The page opens
from the Filament field only when the catalog did not load; the same lists feed the panel.

**Filament** is Brand, then what the spool is, so a material is picked in exactly one place
(`rebuild_option_lists()`):

- **Brand**: **Favorites ★** while the user has starred any product, then Generic, then the
  recent brands (from Spoolman's spools), then every other catalog maker, then "Browse
  catalog...". **Favorites ★** opens the catalog picker on its Favorites view
  (`FilamentCatalogPickerOverlay::set_seed_vendor()` with
  `FilamentCatalogSelector::favorites_vendor()`), and a pick there applies as any catalog pick
  does (`apply_catalog_pick()`). A value the catalog lacks stays in the list, selected, so an
  untouched open rewrites nothing.
- **Product**, under a named brand: that brand's catalog lines the firmware accepts, then
  "Other…". A product carries its own material and type, so a product pick sets both. Firmware
  that names a product without a catalog id (the CFS fork's `NAME`) opens on the line of that
  name, or on the name itself when the catalog has none. A star beside the Product list
  (`btn_favorite`, on the `ams_edit_star_state` subject: 0 hidden, 1 outlined, 2 filled;
  `update_star_state()`) adds the selected product to the favorites or takes it out
  (`filament_favorites::toggle_favorite()`, `handle_star_toggle()`). It shows only for a product
  the catalog resolves, never under Generic, "Other…" or a product named without a catalog id.
- **Material**, under Generic, under "Other…", or for a product the catalog does not know: one
  flat list of precise types ("ASA", "ASA-CF", "Silk PLA"), each family's catalog variants in
  order, spelled by `filament::compose_family_type()`. The families lead with the recent ones,
  else with PLA, PETG, ABS, ASA, PA, TPU and PC. One pick sets the family and the variant
  together and drops the product. It ends in "Browse catalog...".

Changing the brand drops the product; "Browse catalog..." opens `FilamentCatalogPickerOverlay`,
and a pick there sets brand, product, family and variant at once. Re-picking the selected option
is a no-op. The pure rules stay statics on the class: `selection_from_slot()`,
`apply_family_change()`, `selected_type()`.

A "from tag" pill under the Filament label shows while the brand, product or material is the
tag's (`ams::tag_provenance()` over the form's current values), and the Color and Temps rows
carry their own `tag_badge`. The outlined NFC button at the row's end shows while the form differs
from what the spool's tag states (`update_tag_reset()`) and puts every tag field back
(`ams::reset_to_tag()`).

**Color** is the draft's dots, then as many recents and palette colors as the page has room for,
then the rainbow tile. `size_color_row()` measures the row's width and `color_row_rows()` the rows
the page has height for, and runs again on every switch to this page, because the push sets the
overlay's final width after the editor was built.

**Temps** is read-only and follows the selection live (`update_temp_display()`): a picked
product's range, else the material database's range once the selection moved, else the slot's
stored values. A lane with no material shows none.

A new spool also shows the spool tiles (`spool_assign::spool_tiles()`, rebuilt by
`refresh_spool_tiles()` with every option rebuild): the user's favorites in star order, each a
star and its name, then the common spools (`common_spools()`) a color at a time, every material
in Black, then White, then Gray, twelve tiles in all. `spool_tile_label()` names the vendor once
("Generic PLA", "Creality CR-PETG", "Bambu ASA" for a Bambu Lab product already named after its
maker). A favorite tile fills the form as a catalog pick does; a common one sets Generic, its
material and its color (`handle_spool_tile()`). At the two smallest breakpoints (480x320 and
480x272) the grid is hidden and one row of up to four favorite tiles shows instead, only while
there are favorites (`favorite_spools`, on `ams_edit_has_favorites`).

**Materials the firmware accepts.** A backend whose firmware validates the material against its
own list publishes it through `AmsBackend::get_supported_materials()` (the AD5X IFS whitelist plus
its user-defined types, the tool changer's `zmod_color.valid_types`). The Material and Product
lists then offer only those types, and "Browse catalog..." opens the picker on the same list:
`helix::printer::type_allowed()` (`include/filament_catalog.h`) is the one rule, a
case-insensitive match, and `FilamentCatalog::families_allowing()` keeps a family when one of its
variants is allowed and lists an allowed type no variant carries as its own family. The slot's
current material still shows, selected, when it is off the list. A backend with no list offers
the whole catalog.

#### Color

A recent or palette chip stages its color in the draft at once. Tapping the selected dot or the
rainbow tile pushes the color page (`ColorPickerPage`, `COLOR_SWATCHES.md` § "The color picker"),
which edits the same draft live: Back drops the page's pick, **Confirm** keeps it, and the lane
takes it when Save writes, adding every color to the filament recents in one write
(`ColorRecents::remember_all()`).

Colors, mode and Translucent are offered for **every spool on the external spool**
(`multi_color_capable()` is true there: its record is whole wherever it lives, so they persist
for untracked spools too), on lanes whose backend stores them, and on any lane linked to a
Spoolman spool.

**Spoolman color chips.** With Spoolman set up, the color page shows chips for the records of the
picked product, named `<product> <color>` (`spoolman::color_choices()`; `load_color_choices()`).
A product with no matching record shows no chips. The filament list is fetched once per editor
session and a reply for an older request is dropped. A chip sets the draft color and
`SpoolForm::chosen_filament_id`, so Save files the spool under that record. The id is kept only
while the brand, material and product are the ones it was picked under
(`SpoolForm::live_chosen_filament_id()`); changing the product drops the chip's pick.

**Multi-color.** A lane can keep several colors where `multi_color_capable()` holds:
`AmsBackend::stores_multi_color()` (true where HelixScreen's own full lane record holds them:
`AmsSubscriptionBackend` with a store that is not extras-only, and the mock; false for AFC's and
Happy Hare's narrowed records and for the lane-status backend, whose producer's commands take no
color list yet), the external spool, or a lane linked to a Spoolman spool, whose filament holds
them. Only then does the color page carry the color options row
(`ui_xml/components/ams_edit_multi_color.xml`, passed as the page's `host_controls`); other hosts
of the color page open the bare picker. The row is a Single / Gradient / Coaxial dropdown
(`ams_edit_color_mode`, `kColorMode*`), the colors as dots while there are several, an outlined
"+" while there are fewer than four (`kMaxColors`), and the Translucent checkbox. Gradient or
Coaxial from Single adds a second color to edit; between the two it changes only how they run;
Single keeps the color being edited. Tapping a dot on the page points the picker below at that
color (`edit_selected_on_color_page()`), a long press removes it, and one left makes the spool
single-color. On the summary a multi-color spool shows its colors blended for Gradient
(`swatch_paint blend="on"`), banded for Coaxial. A list longer than four keeps its later colors;
only the first four show as dots. Where the lane cannot store several colors, a multi-color spool
shows its first color as one dot, the spool drawing shows its colors, and a pick replaces them.

A save writes `SlotInfo::multi_color_hexes` and `SlotInfo::color_mode` (`"gradient"` or
`"coaxial"`, empty for one color; `include/filament_color_mode.h`), which the lane record carries
as `colors` and `color_mode` (`FILAMENT_SLOT_METADATA.md`, `docs/specs/filament_slots.md` §3).
The pending edit and the record spell the list one way, `#RRGGBB,#RRGGBB`
(`src/printer/lane_translation.cpp#stored_colors`), whatever the source used: Spoolman lists bare
hex, and a list spelled differently never reads as the edit's echo. The bypass record keeps the
list too. On a linked spool `SpoolmanSlotSaver` (`src/spoolman/spoolman_slot_saver.cpp`) finds or
creates the Spoolman filament with the same list and direction, and a PATCH of a multi-color
filament sends `multi_color_hexes` (normalized, comma-separated), `multi_color_direction`
(`longitudinal` for Gradient, `coaxial`; Gradient when unset) and `color_hex: null`. Going back to
one color sends `multi_color_hexes: null`, `multi_color_direction: null` and the `color_hex`. Lists
that differ only in spelling count as the same filament.

#### Lane Settings

The lane's own settings are not spool data, so they never enter `SlotInfo`, but they save with the
spool. A dropdown pick only stages `SpoolForm::lane_working` (`stage_lane_settings()` redraws the lane
line); the one check made at the pick is `lane_settings::backup_refused()`, which toasts and puts
the dropdown back. A Save writes the difference through `helix::ui::lane_settings`
(`commit_assigned_tool()`, `commit_backup()`) via `commit_lane_settings()`, before the spool's
change is submitted; a list pick does the same. A Save that changed only lane settings writes no
spool edit and closes the editor. A refused write toasts why, puts the lane settings back to
`SpoolForm::lane_original`, and stops the save, so the spool's edits stay on the draft and the save line
says the spool was not saved. Staged lane settings count in `is_dirty()` like any other edit.

- **Assigned Tool** ("The toolhead this lane loads into") shows only where
  `helix::printer::can_write_mapping_table()` says a mapping write lands
  (`lane_settings::show_tool_row()`). A backend that refuses remaps for a reason shows the row
  disabled with that reason under it (`lane_settings::tool_row_refusal()`). None is offered only
  to a lane that has no tool, since no backend write unmaps one.
- **Runout Backup** ("The lane that takes over when this one runs out") follows
  `lane_settings::show_backup_row()`, read-only and disabled where the capabilities are not
  editable; see [Lane Settings in the Spool Editor](#lane-settings-in-the-spool-editor).
- **Pressure advance** is the lane's own K (0 to 2, typed on the keypad; **Use the default**
  clears it). The row shows where the lane's record can be kept (a connected printer, a lane
  backend that has read its records) and Save writes it with the spool
  ([PRESSURE_ADVANCE_TUNING.md](PRESSURE_ADVANCE_TUNING.md)).
- Under them, one sentence says what a runout will do ("When this spool runs out, printing
  continues from Lane 4." or "When this spool runs out, the print pauses."), and the
  `ams_endless_status` line says why the printer will not switch spools (Off, Unknown,
  NeedsPlugin).

#### Saving

**Save** (`handle_save()`) sends the draft. `change_from_form()` fills one `SpoolChange`
(`include/spool_change.h#SpoolChange`): the holder; what it held and which spool it was linked to
as the user saw it; what the user wants; and the operation (`SpoolOp`: Edit, Unlink, Take,
Untracked, CreateSpoolman, CreateRegistry, Clear). A link change is always named by its control,
never read out of two ids. An edit that would put another filament on a tracked spool asks
**Different filament?** first: **Update in Spoolman**
(`SpoolmanSlotSaver::LinkIntent::UpdateLinked`: find-or-create a filament and repoint the spool,
never editing the shared filament record) or **Unlink, keep on this slot** (the logistics fields
are dropped with the link). The answer carries the change itself.

A new spool is filed by the footer's **Add to Spoolman** checkbox where Spoolman is set up:
ticked, Save files it there (`save_new_spool()`, `SpoolOp::CreateSpoolman`) with the
find-or-create (`LinkIntent::CreateAndRebind`) under the chosen filament record (below); unticked,
or without Spoolman, it is assigned to the holder alone (`handle_assign_local()`, which also drops
any link the holder had) or filed in the spool registry. A draft missing the brand, material or
color Spoolman needs says so in a toast ("Spoolman needs a brand for this filament.",
`missing_filament_message()`) and the draft stays. A holder already linked to a Spoolman spool
shows **Spoolman Details** instead and has no checkbox.

**The spool match.** When a new spool goes to Spoolman, the queue asks Spoolman for its spools
before it adds one (`SpoolSaveQueue::offer_existing_or_create()`). If an unarchived spool with
weight left, that no lane holds, is of the same filament, the save asks **Use an existing
spool?**: "Spoolman already has #156 PolyLite PETG Clear (850 g left, or "full"). Use it for Lane 3?" The
filament is the chosen chip's record when one was chosen, else the same brand, material, product
name and color (`SpoolmanSlotSaver::find_unheld_spool()`). Of several matches the one with the
least remaining wins, an unknown weight last, then the lowest id. **Use #156** takes that spool
as a list pick (`use_existing_spool()`), after rechecking at the tap that no lane holds it now;
**New spool** files a new one under the chosen filament record; dismissing declines the save. The
More fields are written only for an Edit of a linked spool, so neither answer carries them for a
new spool.

`SpoolSaveQueue` (`include/spool_save_queue.h#SpoolSaveQueue`) then owns the change. Each holder
has one queue, which outlives the editor:

1. The holder must still hold the spool the user saw (`spool_change::still_holds()`: the same
   link, or for a spool no tracker knows the same material, brand and color). Checked again
   before every later write.
2. The Details fields, then the spool's record in Spoolman or the registry, or a new spool. A
   tracker is asked for its spools before one is added: when an earlier try got no answer, the
   spool it made is taken (`lost_spool()`), and only one newer than that try counts. Its weight
   may differ: the record gets the weight of the later try.
3. The lane is written through the opener's callback and its echo awaited. Fields the user did not
   touch keep what the lane reads now (`lane_write()`).
4. The lane a taken spool came from is cleared, once the new one has confirmed. A clear that fails
   is said with that lane's name. Firmware that refuses a spool another lane holds
   (`IOneLanePerSpool`, AFC) gets the old lane cleared before step 3, after
   `link_spool_refusal()` has said a link can work at all, and the spool is put back when step 3
   fails.

`settle()` is the one way out, and every change ends saved or with a message: in the editor that
confirmed it (`settle_change()`), else as a toast that names the lane. A failure drops the changes
waiting behind it, each with its own message. A printer switch settles everything as not saved,
said once the new printer's screen is up (`abandon_all()` and `show_abandoned()`, both called by
`PrinterSwitchFlow`). A host change (`retarget_printer_connection()`) does the same on the screen
that stays up, app shutdown logs each one, and the end of a registry session fails its open
requests. An editor still open on such a change shows the message and goes back to what the lane
holds.

A filament always has a material, and one the user chose. A lane or external spool without one
shows "Not set", and Save stays off with "Choose a material to save this." An unlink takes the
link off and leaves the lane the filament it holds. A CFS bay with no material keeps its link in
the lane record alone, so nothing is sent to the box. The draft of a new spool starts at PLA. A
spool picked from a tracker is linked as its record states it, also without a material.

The message says what was saved when only a part was: the spool's record or the new spool but not
the lane (`not_saved_message()`), or the lane without something its firmware cannot hold
(`AmsError::partially_applied`). "Try again" stands only where the answer was missing; a refusal
gives its own suggestion. A failed edit keeps the user's values for another try; a failed link
change, or any change whose spool is gone, shows the holder again. A spool that was created but
did not reach its lane is linked by the next try, not created twice.

**After a save** the editor closes on the lane's echo with a toast naming the lane and the spool
("Lane 3: Polymaker PolyTerra PLA"), "Added to Spoolman as #id" under it when the save created the
spool (`announce()`, `include/spool_assigned_notice.h`). A list pick or scan shows the same toast
and stays open. Its buttons are **Undo**, which commits the lane's prior slot back through
`AmsState::commit_slot_edit()` while the lane still holds what the save put in
(`spool_assign::undo_still_applies()`; each toast keeps its own lane), and is not offered after a
save that rewrote a linked Spoolman record, since the lane alone cannot be put back; and, on a
Spoolman spool with a label printer set up, **Print Label** (the toast's optional second action,
`ToastAction`). The toast also carries the lane history entry and the label.

**One closing toast for a new spool's label.** A save that creates a Spoolman spool with a label
printer configured starts that print (`print_new_spool_label()`) and parks its outcome in a
`helix::LabelOutcomeHold` (`include/label_outcome_hold.h#LabelOutcomeHold`). The print and the
closing toast finish in either order: `settle()` records the print's answer, `when_settled()`
hands the toast the outcome at once or when it comes, and only the first presentation runs. The
closing toast then carries "Label printed" or "The label didn't print: <reason>" in its detail
line, and the print's own "Printing label..." / "Label printed" toasts never stack on it. The
toast waits at most `kLabelGraceMs` (1.5 s, `src/ui/filament/spool_assigned_notice.cpp#kLabelGraceMs`):
a slow printer (a sleeping Bluetooth one takes about 25 s) must not hold back the save's toast and
its Undo, so past the grace `stop_waiting()` swaps in the standalone toasts
(`label_outcome_toasts()`) and the closing toast shows alone. A held outcome with no closing toast
to carry it (the lane refused the new spool, or it was filed from the summary) goes the same way
through `report_label_alone()`. A manual **Print Label** tap and the IPP sheet dialog always
report through the standalone toasts.

The Details fields (price, location, lot, notes) PATCH the spool the slot names, and only once
that spool's record has landed: a scan blanks them until the new record arrives, and a late record
for a spool the slot no longer names is dropped. The Details fields are all spool-level, so the
editor never writes the shared filament record. A save with Details edits whose record never
loaded keeps them and says so; with Spoolman offline it commits the slot's own edits and keeps the
Details edits in the editor. A Details PATCH that fails, or lands ahead of a Spoolman save that
fails, is named in the toast.

On a backend whose firmware owns lane identity (`BackendTraits::firmware_owns_lane_identity`, CFS
only) the box wins: when the linked spool's record contradicts the lane's material or color, the
editor keeps the lane's values and a note above the card names the spool's. The note's **Unlink**
drops the link and keeps the lane; **Re-apply spool** writes the spool's identity to the box
through the normal save. Neither asks the identity question, and a save that does not change the
identity never asks either. `AmsBackend::commit_user_edit` leaves such a lane's identity as the
edit states it.

**Lifetime.** One fetch of the linked spool feeds identity and the Details fields; a cover
(keypad, scanner) drops it with `lifetime_`, and `on_activate()` re-arms it. Save outcomes come
from `SpoolSaveQueue`, and one reaches the form only while the session that submitted the change
is still showing. The form is locked while a save runs, so a completion never pops something
pushed on top, and a scan over a running save says "Still saving this spool…". While a save for a
holder is still running, that holder's editor does not reopen ("Still saving this spool…"). A
record landing after Reset to tag leaves the reset alone.

#### Remove and archiving

**Remove** asks first through `ClearLaneModal` (`ui_xml/ams_clear_lane_modal.xml`): "Clear Lane
3?", "The lane forgets this spool. Nothing is unloaded.", and **Clear** / **Cancel**. Where the lane
holds a Spoolman spool and Spoolman is set up, the dialog adds **Spool is empty, archive it in
Spoolman**, pre-checked when the lane's sensor reads empty or the spool
has less than `spool_assign::kArchiveBelowGrams` (20 g) left. Three rules keep the archive safe:

- The clear is built when the question opens (`show_clear_modal()`), so the spool asked about is
  the one cleared and archived. Another spool in the lane by then is refused with a message.
- The queue archives only once the printer has confirmed the clear. A refused or unanswered clear
  says why and archives nothing. An external spool whose record could not be deleted is shown
  again, with the reason (`AmsState::clear_external_spool()`).
- A confirmation left open while the editor closed or moved to another lane does nothing.

The archive is a PATCH of `archived: true` in Spoolman, or the registry's own archive call; a
failure toasts "Couldn't archive the spool" and leaves the clear standing. After a Remove the
editor stays open on the empty page, remembering the spool that came out, so **Same Filament, New
Spool** starts a fresh draft of it.

**Spools in use elsewhere.** One physical spool cannot feed two places, so a spool another lane
links is never linked a second time: **Use** moves it (above). A tool holds no spool of its own.
The external spool's editor treats every lane-linked spool the same way. The Home Active Spool
widget opens that editor whenever no lane is loaded
(`src/ui/panel_widgets/active_spool_widget.cpp#handle_clicked`), and the loaded lane's editor
otherwise. Which spool becomes Moonraker's active spool is `architecture/07-filament-ams.md` §
"Spoolman without AMS".

#### Opening on insert

The editor opens by itself after an insert only under the "Edit filament on insert" setting
(`filament/auto_open_editor`, on by default; `src/application/filament_insert_watcher.cpp`). The
decision is `include/filament_insert_policy.h#should_open_editor_on_insert`: a stated-empty to
stated-present edge, with no print active, no operation busy and no editor open. The first reading
after startup or a reconnect has no prior reading, so a snapshot of an occupied slot is never an
insert.

An edge that only a waiting guard blocks is **held** and opens the editor when the guard clears
(`insert_held()`, re-checked every 250 ms while any insert is held), if the filament is still
there:

- An unload is in progress: the AMS action is UNLOADING or FORMING_TIP
  (`ams_action_is_unload()`), or an app-sent macro whose name contains UNLOAD
  (`gcode_is_unload()`, `AppMacroActivity::unload_active()`). The user feeds the next spool while
  the old one retracts.
- The editor is open on another holder. An editor already open on the inserted holder shows that
  spool, so that edge is dropped.

Any other busy operation (a load, a gate check) owns the filament it moves, so an edge it causes
is dropped; so are the setting and print guards. A lane with a tag reader settles who identifies
the spool (`lane_insert_action()`): a tag names it, so the editor opens only for a spool the reader
found no tag on, and an insert waits for the reader's verdict.

#### Scanning a label

The header's **Scan Label** reads a spool label from the best source the printer has
(`src/api/webcam_selection.cpp#pick_scan_source`), in this order:

1. A barcode scanner (Bluetooth or USB) that is set up and attached
   (`UsbScannerMonitor::configured_scanner_present()`): no camera, no bed move.
2. The camera chosen under **Camera for scanning labels** (`/scanner/camera`, "" = Auto), when it
   is listed and usable. A camera other than the printer's own is held up to the spool by hand.
3. Otherwise the default camera (`auto_pick()`), when it is usable.

Only the default camera moves the bed to hold the spool in view (`ScanSource::move_bed`). With no
scanner and no usable camera there is no source. A scan is a list pick: it goes in at once with
Undo, and is refused over a draft ("Save or discard your changes before scanning a spool") or a
running save. A webcam plugged into the screen's own board with no streamer serving it to
Moonraker is not read.

**Layout.** Every page but the spool list fits without scrolling; the list is the one page that
scrolls. Every non-swatch control reaches 44 px, the row and tag-bar targets through
`ext_click_area`, and swatches use the shared `swatch_grid_*` tokens so each has a 7 mm target
(`COLOR_SWATCHES.md` § "Touch targets").

**Where the decisions live.** The overlay holds state and wiring; the rules it applies are pure
functions with their own tests:

| Decision | Function |
|----------|----------|
| Which screen the editor shows, and what Save writes | `screen()`, `save_block()`, `save_op()`, `step()` in `include/spool_editor.h` |
| The size a spool going in starts from | `spool_assign::size_for_reading()`, `kDefaultSpoolGrams` |
| The keypad's preset weights | `AmsEditOverlay::handle_weight_tap()` (`ui_keypad_config_t::presets`) |
| When Remove pre-checks the archive | `spool_assign::kArchiveBelowGrams` |
| The list's order and close-match notes | `spool_assign::rank_spools()`, `close_note()` |
| The spool tiles: favorites first, then the common spools, and their labels | `spool_assign::spool_tiles()`, `spool_tile_label()`, `common_spools()` |
| Whether a card line repeats the material | `spool_assign::product_names_material()` |
| Whether Undo still applies, and whether a save left anything to undo | `spool_assign::undo_still_applies()`, `save_changed_lane()` |
| What a confirmed change writes, asks and refuses | `include/spool_change.h` |
| Which unfilled spool of a filament a save offers | `SpoolmanSlotSaver::find_unheld_spool()` |
| Whether an insert opens or waits | `include/filament_insert_policy.h` |
| Where a label scan reads from | `webcam::pick_scan_source()` |
| How a remaining weight reads | `include/spool_remaining_format.h` (below) |
| What the lane-setting dropdowns offer, refuse and write | `include/ui_ams_lane_settings.h` |
| Whether a print blocks a clear or a move | `clear_spool_blocked_by_print()` |

### Remaining weight: one formatter

`include/spool_remaining_format.h` is the one rule for stating what is left on a spool,
header-only and free of LVGL so the firmware carries it as is:

| Function | Reads | Where it is used |
|----------|-------|------------------|
| `format_spool_remaining()` | "850 g · 85%"; "850 g" when the size is unknown; "" when the weight is | The Filament panel's external spool line, the Home Active Spool widget, the spool editor's New Spool rows |
| `format_spool_remaining_short()` | "85%" when the size is known, else "850 g" | The AMS loaded card, and `SlotInfo::remaining_summary()` ("75% · 212m") wherever a slot's line is narrow |
| `format_spool_grams()` | "850 g" | The Spoolman list, which shows the percent in a column of its own |
| `spool_remaining_percent()` | 0..100, or -1 when either weight is unknown | The spool editor's weight ("850 g of 1 kg · 85%") and its drag bar |

Where a place is too narrow for both, the percent wins: it says how much is left without
knowing the spool's size. Printed labels and G-code weights keep their own formats.

### Error State Visualization

Per-slot error indicators and per-unit error badges, driven by `SlotInfo.error` and `AmsUnit::buffer_health` from the backend layer.

**Data model** (`ams_types.h`):
- `SlotError`: message + severity (INFO/WARNING/ERROR), `std::optional` on `SlotInfo`
- `BufferHealth` - AFC buffer fault proximity data, `std::optional` on **`AmsUnit`**, not `SlotInfo`. A TurtleNeck sits between the hub and the toolhead, so it belongs to the unit; there is one per unit and it cannot say which lane it is regulating except through its own `active_lane` field
- `AmsUnit::has_any_error()`: rolls up per-slot errors for overview badge

**Detail view** (`ui_ams_slot.cpp`):
- 14px error badge at top-right of spool (red for ERROR, yellow for WARNING), pulled from `SlotInfo` during refresh (same pattern as material/tool badge)

**Path canvas** (`ui_ams_detail.cpp`):
- Buffer fault tint on the hub, from the *displayed unit's* `buffer_health` (green / yellow / red by `distance_to_fault`), with Happy Hare's `sync_feedback_bias` feeding the same three states when there is no AFC buffer
- Buffer presence and compressed/tension state, from that same `buffer_health.state`

**Overview view** (`ui_panel_ams_overview.cpp`):
- 12px error badge at top-right of unit card (worst severity across slots)
- Mini-bar status lines colored by error severity

**Backend integration**:
- AFC: per-lane error from `status` field + buffer health from `AFC_buffer` objects, attributed to units by `apply_buffer_health_to_units()` (see the AFC section)
- Happy Hare: system-level error mapped to `current_slot` via `reason_for_pause`
- Mock: `set_slot_error()` / `set_unit_buffer_health()` + pre-populated errors on the AFC rig profiles

### Clog / flow meter

Three backend sources (encoder, Flowguard, AFC buffer) feed one set of `clog_meter_*`
subjects, derived in `AmsState::sync_clog_meter_from_info()`
(`src/printer/ams_state_clog.cpp`). Source precedence is **flowguard > encoder > AFC
buffer** (then the legacy `clog_detection` flag). Those subjects carry the unconfigured
reading; each Clog Detection widget copy publishes its own reading under its configured
source (0 auto, 1 encoder, 2 flowguard, 3 AFC) and danger threshold through
`AmsState::publish_clog_meter()`, from the inputs of the last sync. A buffer's
position is not clog detection and never reaches these subjects; see
[Filament buffer reading](#filament-buffer-reading).

**Last: a plain Klipper `filament_motion_sensor`** (`ClogMeterMode::Motion`, #1823),
used only when the backend reports none of the three, whatever the override says,
so it also covers printers with no AMS at all. `FilamentSensorManager::clog_motion_sensor()`
picks it among the motion sensors Settings > Filament sensors lists and has enabled (AMS-owned
sensors, `PrinterHardware::is_ams_sensor()`, are excluded): the one on
the active lane, else the first armed one reporting no movement (the worst reading: an
idle encoder keeps reading detected), else the first one Klipper has armed, else the first. It is a state,
not a gauge (`motion_sensor_value()` -> `kMotion*Value`): moving is OK with an empty fill,
a jam is the warning flag with a full fill, and a sensor Klipper has disarmed reads
`ClogMeterStatus::Off`. No movement is a jam only while `print_job_running()` (printing
or paused): outside a print there is nothing to move, and a backend may run the sensor
as a presence switch (the U1's heads), so an idle empty sensor reads OK.
There is no danger band or peak (`clog_meter_is_state()`). Sensor frames reach the meter
without a backend sync through the manager's `filament_motion_signature` subject, which
`AmsState::install_motion_sensor_observer()` watches; the meter also re-evaluates on
every `print_lifecycle` change.

**Two presentations, one model.** `UiClogBar` draws a wide horizontal scale,
`UiClogMeter` a compact arc. Neither owns any interpretation:

| Piece | Where | What it decides |
|-------|-------|-----------------|
| `ClogMeterSample` | `include/clog_meter_geometry.h` | `is_safe()`, `is_symmetrical()`, `status()`: pure, tested without LVGL |
| `clog_bar_geometry()` | same | Track-local pixel layout for the bar |
| `clog_meter_tint()` | same | Indicator color, as token names rather than resolved colors |
| `ClogMeterModel` | `include/clog_meter_model.h` | Subscribes to the five subjects once, publishes whole samples |

Both renderers hold a `ClogMeterModel` and are handed a complete
`ClogMeterSample` on every change, never a single changed field, or a renderer
would position a new value against an old threshold for one frame. Anything both
presentations must answer identically goes on the sample; when it lived in the
renderers they drifted (the arc treated an untracked AFC buffer as "nothing to
report" while the bar drew an empty track).

Construct the model **last**, after the by-name widget lookups, and destroy it
**first**, before clearing those pointers: its callback reads them. It also
suppresses the initial observer fire, which lands while the owning renderer is
still in its constructor.

**One job per text slot.** The subjects are authored so no slot repeats another:
`clog_meter_mode_text` names only the source, `clog_meter_center_text` is the one
number, `clog_meter_label_{left,right}` are the axis ends and are **empty in the
linear modes** (only Flowguard's two directions mean different faults).
`clog_meter_status` is an int driving a glyph, not a status word. The peak is
`clog_meter_peak_pct`, and in the symmetrical mode that is the high (clog) end's while
`clog_meter_peak_lo_pct` is the low (tangle) end's: each end draws its own tick.

> `clog_meter_mode_text` is drawn in `ams_loaded_card.xml` under the arc, in a
> content-sized meter column, from the medium breakpoint up (hidden below it).
> Anything appended to it widens the meter row under the strip's lines. Keep it to
> the source's name.

**Where it renders:** `clog_bar_body.xml` is the bar itself at content height;
`panel_widget_clog_detection.xml` and `buffer_status_modal.xml` embed it directly. The arc lives in
`ams_loaded_card.xml`; `UiClogMeter` finds its named children (e.g.
`clog_safe_icon`) there by name, and silently finds nothing if one is missing.

**Mock scenarios:** `helix-screen ctl scenario <name>` drives the mock *backend*,
so the whole derivation runs: `clog_healthy`, `clog_warning`, `clog_blocked`,
`flowguard_neutral`, `flowguard_tangle`, `flowguard_tangle_boosted`, `flowguard_clog`, `buffer_safe`,
`buffer_fault`, `clog_off`. The buffer-reading scenarios are listed under
[Filament buffer reading](#filament-buffer-reading).

**Note line.** The bar carries a note under its reading (`clog_meter_note_text`, hidden by
`clog_meter_note_kind`): a tripped FlowGuard's reason, else tangle prevention active or boosted.
The firmware reason wraps rather than ellipsizing; the two fixed phrases hold one line.
`helix::ui::clog_meter_note()` holds the precedence.

### AFC buffers: switched vs FPS_PSF

`AFC_buffer` accepts `type: switched` (TurtleNeck, two endstops, the BoxTurtle default) or
`type: FPS_PSF` (AFC v1.2.0+, an analog pressure sensor). How the sensor is read and drawn is in
[FILAMENT_BACKEND_AFC.md](FILAMENT_BACKEND_AFC.md#buffer-objects).
`low_point`, `high_point` and `deadband` are config-only and never published, so the tuning
range cannot be read at runtime.

> **Unverified on hardware.** The FPS key names and scale come from a source read of AFC v1.2.0
> (`a06f14d`); `tests/unit/test_buffer_trace.cpp` and `tests/unit/test_afc_status_parse.cpp`
> pin them. Re-check against a real FPS_PSF buffer before trusting them.

### Filament buffer reading

A filament buffer sits between the feeder (AMS hub motor, Happy Hare gear) and the
extruder and absorbs the speed difference between them. Its **reading** is where the
slack sits right now: the feeder steers it toward a set point, so it moves all the time
in a normal print. That is a different measurement from **clog detection**, which is how
close the printer is to pausing: it accumulates over extruded distance and should sit
near zero. The two never share subjects or widgets, and a printer can have either, both
or neither.

| | Buffer reading | Clog detection |
|---|---|---|
| Measures | Slack position, tight to loose around a set point | Distance toward a pause |
| Sources | OpenAMS FPS (`lanes[].pressure` + `set_point`), AFC `FPS_PSF` buffer (`smoothed_fps` + `set_point`), Happy Hare `sync_feedback_bias_modelled` | Happy Hare encoder (`clog_detection` 1 or 2), Happy Hare FlowGuard (`flowguard.enabled`), AFC buffer fault distance (`fault_detection_enabled`), a CFS fork that publishes `path.buffer.active` |
| Subjects | `buffer_*` | `clog_meter_*` |
| Surfaces | Filament Buffer widget, loaded card slider, path box, Buffer Status modal | Clog Detection widget, loaded card arc, the modal's top bar |

OpenAMS has a buffer reading and no clog detection (klipper_openams publishes none). A
switched AFC buffer (TurtleNeck) has clog detection through its fault distance and a
three-place reading (neutral, compressed, expanded). An `FPS_PSF` buffer has both. Happy Hare has the reading and, with its encoder
or FlowGuard, clog detection.

| Piece | Where |
|---|---|
| FPS to bias | `BufferHealth::fps_to_bias()` (`include/ams_types.h`): AFC `FPS_PSF` carries its sensor as `AmsUnit::buffer_health` and nothing else; no backend writes `sync_feedback_bias` for it. A sensor with `BufferHealth::compression_only` (OpenAMS: 0 none .. 1 full, never tension) never goes through it: `buffer_reading()` makes it a fill reading |
| Gauge kind | `BufferReading::gauge`: `BufferGauge::Bias` (two-ended, tight/loose: Happy Hare, AFC `FPS_PSF`) or `BufferGauge::Fill` (one-sided pressure, `compression_only`). A fill reading has `bias` 0, a `value_pct`, a `target_pct` (or -1) and a rail-based `status`; every consumer branches on `gauge`, never on a backend |
| Which sensor | `buffer_reading(info, unit)` (`include/buffer_reading.h`): a unit's own pressure sensor; a unit with a switched buffer reads it as `BufferSource::Switch`, its bias snapped to 0 or `kSwitchedBufferBias` (0.8) either way; any other unit, and -1, reads the system: the sensor feeding the toolhead (`AmsSystemInfo::feeding_pressure_unit()`), else Happy Hare's `sync_feedback_bias` (only Happy Hare writes it), else the first switched buffer |
| Which unit's rows | `buffer_view_unit(info, unit)`: the unit itself, else the unit the system reading came from, else 0. The path box and the modal both use it, so they name the same unit's AFC rows |
| Bands and color | `pressure_status()`, `pressure_status_of_bias()` and `buffer_status_token()` in `include/clog_meter_geometry.h`, all by `kBufferEndStopPct` (90); `buffer_lean()` for the words. A fill reading uses `fill_pressure_status()` (the same end stop at either rail, the empty one only while loaded) and `pressure_target_side()` (`kPressureTargetDeadbandPct` 5) for "At / Above / Below target" |
| Position | `buffer_position(reading)`: where the buffer sits, -1 fully expanded .. +1 fully compressed. A bias reading's bias; a fill reading's pressure against its set point. The path canvas's tension thumb stands there |
| Subjects | `AmsState` publishes the system-level reading as `buffer_present`, `buffer_slider`, `buffer_bias_pct`, `buffer_status`, `buffer_gauge` (0 bias, 1 fill), `buffer_value_pct` and `buffer_target_pct` (a fill reading's pressure and set point; -1 target without one), `buffer_label`, `buffer_value_text`, `buffer_short_text`, `buffer_target_text`, `buffer_lean_text` (`src/printer/ams_state_buffer.cpp`). `buffer_bias_pct` is 0 for a fill reading |
| Text | `buffer_label()` ("FPS" for a pressure sensor, "Sync" for Happy Hare, "Buffer" for a switched one, whose short text is "Neutral", "Compressed" or "Expanded"), `buffer_value_text()` / `buffer_short_text()` / `buffer_target_text()` ("target N%"), `buffer_lean_text()` |
| History | `AmsState::buffer_trace(unit)`: a `BufferTrace` per unit and for -1, about 60 s stamped on `buffer_clock_ms()` (monotonic). Readings arrive on change, so each point holds until the next (a step line); a reading that never changes still draws across the window. A sensorless unit records the system reading, or a gap when there is none. Main thread only; dropped with the unit |
| Renderer | `UiBufferSlider` (`include/ui_buffer_slider.h`) paints the slider (a bias reading) or the fill gauge (a fill reading), and optionally the trace, into XML-authored objects. Layout is pure: `buffer_slider_geometry()`, `buffer_fill_geometry()`, `buffer_fill_trace_y()`, `buffer_trace_polylines()` and `buffer_trace_unrecorded_x()` in `include/buffer_slider_geometry.h`, tested without LVGL. The trace redraws once a second so it scrolls with no new reading |

**Color rule.** A buffer away from its center is normal operation, so one rule holds on
every surface, the path canvas and the loaded card alike: neutral gray (`text_muted`) until
the reading is at or near an end stop, a bias of 0.9 either way, then `warning`. Where a
reading sits never makes it `danger`; only a fault the backend reports does (AFC's fault
distance, `buffer_fault_status()`). A switched AFC buffer sits short of the end stops, so its
three places are neutral. A pressure reading
with no set point has nothing to center on: a bias reading shows the pressure as text
("Pressure: N%"), with no slider, no trace and no tint. The rule above is the **bias**
rule. A **fill** reading (OpenAMS, `compression_only`) is not judged against its target at
all: it is neutral until the pressure reaches 90% or more, or 10% or less while the lane has
filament loaded, which warns, and the words are "At target" (within 5
points), "Above target" or "Below target"; with no set point it keeps the gauge and the
rail colors and shows "Pressure: N%" with no word.

**The number.** For a pressure sensor (AFC `FPS_PSF`, OpenAMS, source "FPS") it is the
pressure as a percentage, `smoothed_fps * 100` rounded and clamped to 0..100, and the
target is the sensor's set point on the same scale. They are different quantities: 32%
against a 50% target means the sensor reads below where the unit tries to hold it, so
the filament is running tight, and the bias is how far off that is. For Happy Hare
(source "Sync") it is the sync-feedback bias as a signed percentage (-100 tight .. +100
loose) and there is no target.

**Modal liveness.** `BufferStatusModal` re-reads the backend, not the tick that woke it,
on every `ams_data_revision` change and every `backend_count` change, so it follows the
reading while open. When the backend goes away it reads an empty snapshot and falls back
to the "does not report buffer or flow data" message instead of the last backend's rows.

**Known gap.** The CFS clog source reads only the fork's `active` flag
(`src/printer/ams_backend_cfs_parse.cpp#parse_flat_box_status`'s buffer block), because the other
buffer fields are undocumented. The Clog Detection widget can therefore appear with no
distance data behind it.

**The slider.** Drawn upright on every surface, as filament flows top to bottom on the
path canvas: loose up, tight down. A housing on the filament strand with a dashed target
window, faint end zones past 0.7 either way, and a grip block that rides the strand. Only
the block moves and takes the status color, so it cannot read as a progress bar. The
trace is a 2 px step line with no panel behind it (`styles.buffer_trace_area`) over a
very faint dashed target line. Each step is drawn in the color of its own reading's
band (`buffer_trace_segment_status`, the worse end for the step between two), so a
past excursion stays visible in its color. Newest is at the slider side, older readings
run away from it, a status dot marks the newest end, and the part of the 60 s window
with no history yet is a dotted baseline.

**Surfaces.**

| Surface | Content |
|---|---|
| **Filament Buffer** home widget (`filament_buffer`, `src/ui/panel_widgets/filament_buffer_widget.cpp`) | 1x1: the slider beside a big status-colored number over its label. 2x1: the number with "target N%", the trace, then the label and the lean in words ("Running tight", "Running loose", "Balanced"; a compression-only fill reads "At target", "Above target" or "Below target"). No set point: 1x1 keeps the number over the label, 2x1 says "Pressure: N%". Tap opens the modal. Padding is the `buffer_tile_pad` token, so the tile keeps its padding at 480x320 |
| Loaded strip (`ams_loaded_card.xml`) | Under the strip's two lines, while idle, for every backend with a buffer. From the medium breakpoint up a small slider (`buffer_mini_h`) over the short number and the FPS/Sync/Buffer label; below medium the `swap_vertical` icon beside the short number, slider and label hidden. Hidden during any operation. A tap on the meter opens the modal. The color bar is `loaded_swatch_narrow_w` wide |
| Path canvas tension control (`ams_detail_buffer_box()`, `draw_buffer_tension()`) | A capsule across the tube on the trunk's final vertical drop, the tube passing through it, with a thumb at `buffer_position()`: centered at neutral, toward the left (compressed) end or the right (expanded) end, which carry inward and outward chevrons. The thumb is the accent, a lighter tint off center, and the warning or danger token only by the color rule. The detail button, a spring, sits in the capsule's right end; a tap anywhere on it opens the modal on the buffer feeding the toolhead. Where the trunk has no room for it, the hub's or selector's outlet band carries the reading and the tap |
| Buffer Status modal (`BufferStatusModal::show_for`, `buffer_status_modal.xml`) | The clog bar (hidden with no detector), then the tall slider with the reading, target and lean in words beside it, the trace and its caption ("last 60 s"), and the backend's own rows (Happy Hare spool motor, gear sync, flow and the feedback buffer's state two to a line; AFC state, distance to fault). The sync-feedback Flow figure has an (i) that shows what it means in the trace's place, so the dialog never grows. Live while open; closes only with its X |

A fill reading's tall gauge in the modal and the mini gauge on the card and widget share the slider's footprint; the modal's trace caption becomes "last 60 s · pressure, target dashed".

The Clog Detection widget never shows a buffer reading. `show_for(-1)` opens the modal on
the buffer feeding the toolhead.

**No reading.** The widget's hardware gate is `buffer_present`, so with no reading it
stays placed, dimmed and badged like any gated widget (the catalog lists it as
unavailable with "Requires a filament pressure sensor or sync feedback") and comes back
live when a reading appears. See [09-home-widgets.md](architecture/09-home-widgets.md).

**Mock scenarios** (`src/remote/mock_scenarios.cpp`; `helix-screen ctl scenario <name>`),
cataloged in [MOCK_ENVIRONMENT_VARIABLES.md](MOCK_ENVIRONMENT_VARIABLES.md#buffer-reading-scenarios):
`buffer_fps`, `buffer_fps_loose`, `buffer_fps_on_target`, `buffer_fps_danger`,
`buffer_fps_no_target`, `buffer_fps_with_clog` (any mock type but Happy Hare; the
two-ended AFC `FPS_PSF` path), the one-sided `buffer_pressure_on_target`,
`buffer_pressure_below`, `buffer_pressure_above`, `buffer_pressure_full`,
`buffer_pressure_empty_loaded`, `buffer_pressure_empty_unloaded`,
`buffer_pressure_no_target` and `sync_feedback_tight` (Happy Hare).

### Two error channels

A backend fault reaches the user through one of **two independent channels**. They are not alternatives and not a fallback pair: they are fed by different transports, fire at different moments, and a backend may implement either, both, or neither. Getting this wrong is how a fault double-surfaces or vanishes.

| | **Channel A, line driven** | **Channel B, status driven** |
|---|---|---|
| Hook | `AmsBackend::classify_error(raw_line, ctx)` | `AmsBackend::current_error()` |
| Transport | Moonraker `notify_gcode_response` | Moonraker `notify_status_update` |
| Dispatched from | `GcodeErrorRouter::process_line()`, `src/application/gcode_error_router.cpp#on_notify_gcode_response`, **exactly once per line**, before the generic `error_classify::classify()` | `AmsErrorBridge::on_action_changed()`, `src/application/ams_error_bridge.cpp#on_action_changed`, **only on the rising edge** into `AmsAction::ERROR` |
| Pre-filtering | **None.** Every response line is handed to the active backend. The override gates itself | The `AmsAction::ERROR` edge, and a fault standing while the print is paused (below). A backend that never assigns that action is asked only then |
| Presentation | `decide_presentation()` → toast / modal / `MODAL_WITH_RECOVER` | `RecoveryModalPresenter::present()` directly |
| Returning `nullopt` | Defers to `error_classify::classify()` | Falls through to the bridge's last-resort toast (`surface_unhandled_error()`) |

**A fault standing while the print is paused.** Channel B also fires off the pause:
`StandingFaultTrigger` (`include/ams_standing_fault.h`) raises a fault once when
`AmsState::standing_fault()` has one while the print is paused (or, on the firmware, while no
print runs), fed on every action, pause and `print_stop_reason` change, so it does not matter
which came first or whether `error_state` was already set before the load that failed.
`AmsState::standing_fault()` is `current_error()` told by the stop reason (the newest `!!`
line near the pause) or, outside a pause, the newest `!!` line within `kEventCauseWindowS`
(`recent_gcode_error()`), since a queued `AFC.message` can be an earlier fault's; AFC also
takes the faulted lane from it for Eject (`ILaneFaults::current_error_with_cause()`). The desktop presents it through `AmsErrorBridge`
(the ERROR edge covers faults outside a pause); the firmware, which has no bridge, through
`helix::ui::AmsStandingFaultDialog`, the AMS panel's loading-error dialog raised whether the
panel is open or not. The panel's own dialog still stands aside for a backend with
`current_error()` on both targets.

**An operation run during the pause owns its fault.** The stop reason explains the fault that
paused the print, not one a user's own Load in that pause raises on another lane.
`AmsState::track_pause_operation()` notes the stop reason standing when a filament operation
starts during the current pause (`stop_reason_before_op_`; an operation already running when the
pause began does not count). While that stop reason still stands, `standing_fault_cause()`
(`include/ams_standing_fault.h#standing_fault_cause`) answers empty when the backend has text of
its own for the fault (`last_operation_detail_`, the U1's "Toolhead 4: Load failed"), else the
recent `!!` line. A new stop reason in the same pause, and the fault that caused the pause, still
take the stop reason.

**Per-backend gates and recovery sets:**

| Backend | Channel A gate | Channel B gate | Recovery actions (`build_recovery_actions()`) |
|---------|----------------|----------------|-----------------------------------------------|
| **AFC** | `is_bang_line()`, then a `tool_end` jam/break/runout signature, else, while paused, "Hub not clear when trying to load", else any `!!` while paused with `error_state_` | `error_state_` set (the stuck-action latch returns `nullopt`: that fault is ours, not AFC's) | Resume (primary, hot) · Unload (`TOOL_UNLOAD`, hot) while the head's sensors or the loaded flag say filament is there, *else* Eject (`LANE_UNLOAD`, cold) · Recover = `AFC_RESET` (danger). A blocked hub gets Load T`<n>` and an Eject of the lane in the hub instead |
| **Happy Hare** | `is_bang_line()`, then an HH-authored `MMU issue` line (in a print `MMU issue detected. ...\nReason: <reason>`; outside one, where HH never pauses, `MMU issue: <reason>`), or any line while paused with a non-empty `reason_for_pause_`. The detail is the line's own reason (HH keeps only the first in `reason_for_pause`), newlines shown as ". "; when that reason is the stored first one and the status has already reported v4.2's `pause_hint` (what to do next), the hint follows on its own line and `raw_detail` stays the reason | - (HH publishes no Error `action`; a fault is `print_state: pause_locked` plus `reason_for_pause`, which the backend turns into the slot error and path highlight, cleared when the reason goes empty on resume or cancel) | Resume (primary, hot; only while paused) · Recover = `MMU_RECOVER` · Unload = `MMU_UNLOAD` (hot, filament loaded) · Clog Settings after a FlowGuard trip · Unlock = `MMU_UNLOCK` (danger). Title "Filament Runout" when the detail says runout. `duplicates_firmware_prompt()` claims HH's own pause prompt (`Happy Hare Error Notice` through v4.1, `Happy Hare Pause Notice` from v4.2), which the presenter closes when the popup shows |
| **AD5X IFS** | - | `AmsAction::ERROR`: a runout, a failed operation, the module's driver fault, or an operation past its time | Runout: Load = `INSERT_PRUTOK_IFS PRUTOK={n}` (primary; only with the toolhead homed and empty, checked again at the tap, because the macro's `_G28` would otherwise probe into the part) · Resume (hot) · Purge (hot) · Recover = `IFS_UNLOCK`, or `IFS_RESET_DRIVER` with Kiln OS's module (danger). Anything else: Recover alone. An IFS that does not answer gets neither Load nor Recover |
| **CFS** | **inverted**, `is_bang_line()` returns `nullopt`, so `!!` `key8xx` codes stay with the generic classifier. Claims only paused `respond_info` lines matching the auto-refill give-up wording | `AmsAction::ERROR` with a reason: an operation Klipper refused, or the box's own error | Runout: Resume (primary, hot) · Reset CFS (danger, cold; left out where the variant has no reset command). Failed operation: Reset CFS alone |
| **QIDI Box** | A `Code:` fault line whose code `TRY_MOVE_AGAIN` retries, on the Plus 4 and Q2 only | `AmsAction::ERROR`, raised by a negative `slot<N>` state word (blocked lane) | Retry while the print is paused and `retry_step` names that slot; else a lone dismiss, since what clears a blocked slot is not known (#1041) |
| **Snapmaker** | `is_bang_line()`, then a coded `exception_manager` fault (`classify_coded_fault()`: every code worded; a runout with no job waiting is a `leftover` the router drops; a 525 feeder fault while a job waits blocks with its way on), else, while paused or printing, the firmware's `e<N> not edit filament` resume refusal, as "Filament not set" with `command_refusal` set (§ third channel below) | - | Feeder fault: Load or Unload of the fault's head (`load_lane` / `unload_lane` guided flows) or Open Filament, Cancel Print, Close. Filament not set: lone OK dismiss, no one-tap gcode sets a filament type. Runout itself is the generic modal's, as below, plus Use Another Toolhead (§ "Continuing a runout on another head") |
| **MultiACE** | `is_bang_line()` with one of its own exception codes, else the Snapmaker rules | - | Lone OK |
| **Tool changer** | - | Dock sensors that disagree, or the feed shim's own fault text | - |
| **INDX** | - | Macros not recognized, a tool half seated, a fault on the held tool, or INDX's stop record | Tool is seated · Remove tool, each after a confirmation |
| **OpenAMS** | - | The manager's fault text | Reset with its clear script, else OK |
| **Lane Status** | - | The producer's `error_active` | Lone OK |
| **ACE** | - | - | - (generic runout modal owns these; see below) |

**There is a third channel, and it decides whether Channel A speaks at all.** When the fault
originated in a macro *we* sent, the same rejection also comes back as the JSON-RPC error reply
to our `printer.gcode.script` request: a third transport, arriving milliseconds before or
after the `!!` line. `MoonrakerRequestTracker` decides on that reply who owns the report, and
if the answer is "the caller's own UI", it records the message and `GcodeErrorRouter` skips its
`!!` toast: Channel A never runs its presentation. This is why a backend's dispatch path must
declare `caller_surfaces_errors` honestly: a log-only `on_error` that claims the report
silences Channel A for a fault nobody saw. See `RPC_ERROR_OWNERSHIP.md`.

A backend can take the other side of that trade for a refusal it explains better than the
caller can. An `ErrorEvent` with `command_refusal` set is never suppressed as "already
reported via RPC"; instead the caller routes its own report through
`rpc_error_correlation::report_unless_explained()`, which the router claims when the active
backend's `classify_error()` of the `!!` copy is a command refusal it will present. The
caller's report then runs only if the explanation has not surfaced 1.5 s later. Resume
(`dispatch_prepared_resume()`) and recovery-button sends (`RecoveryModalPresenter`) report
this way, so the U1's `e<N> not edit filament` reads as "Filament not set" rather than a
raw "Failed to resume:" toast. `RPC_ERROR_OWNERSHIP.md` § "A refusal the classifier
explains" has the mechanism.

**Why CFS inverts the usual gate.** Creality's box reports coded faults as `!!` lines carrying a `key8xx` JSON payload, which `error_classify::classify()` already decodes into a CRITICAL event (and a "Reset CFS" button for `key840`). Claiming those in `classify_error()` would either duplicate that path or silently replace it. The runout give-up messages ride the *other* half of the same channel, plain `respond_info` output that no classifier looks at, so taking non-`!!` lines and only non-`!!` lines is what keeps the two from colliding.

**Cross-channel dedup: there are TWO ledgers, and they guard different pairs.** Both are exact-string, both prune on read, and confusing them leads to debugging the wrong window.

| Ledger | Window | Guards | Recorded by | Checked by |
|--------|--------|--------|-------------|------------|
| `rpc_error_correlation` (`src/api/rpc_error_correlation.cpp`) | 1.5 s | JSON-RPC error reply ↔ the `!!` broadcast of the same rejection | `MoonrakerRequestTracker::route_response()`, only when `rpc_error_policy::decide()` says someone is definitely reporting it | `GcodeErrorRouter::already_reported_via_rpc()` (`src/application/gcode_error_router.cpp#already_reported_via_rpc`), including a re-check when the deferred toast timer fires |
| `fault_surface_correlation` (`src/ui/notify/fault_surface_correlation.cpp`) | 3 s | Channel A ↔ Channel B | `GcodeErrorRouter` records every detail it surfaces | `AmsErrorBridge`'s fallback toast, and the router's own toast arms (`src/application/gcode_error_router.cpp#process_line`) |

A merely-`silent` request records **nothing** in the RPC ledger. `silent` means "no automatic toast from us", not "the user was told": recording on it would mute the `!!` copy for a failure that reached no one. Only a caller that declared `caller_surfaces_errors`, or the generic fallback actually firing, earns a record. See `RPC_ERROR_OWNERSHIP.md`.

`RecoveryModalPresenter` separately dedups on `detail` **plus** the action set (a `command_refusal` event first clears that memory, since it answers the command just sent): the action set is part of the identity because AFC legitimately emits byte-identical text on both channels with different affordances (#1171). Backends should populate `ErrorEvent::raw_detail` with the firmware's untranslated wording when `detail` has been rewritten, or the ledger has nothing the other channel can match.

**Who owns the runout surface.** Both channels compete with a third surface: the generic sensor-driven modal (`FilamentRunoutHandler` on the pause edge, `PrintStatusWidget` when idle), gated by `RuntimeConfig::should_show_runout_modal()`. A fourth entry point, the home-panel "Filament Sensor" tile (`FilamentSensorWidget`), opens the same `RunoutGuidanceModal` on a deliberate tap while printing or paused, and `SensorSettingsOverlay` when the tracked sensor is disabled - see "The dispatch surfaces" below. The rule is **one surface per printer**: that predicate returns false exactly for the backends in the table above that raise their own runout fault (AFC, Happy Hare, AD5X IFS, CFS), and true for every backend that does not declare `raises_runout_fault()` (ACE, QIDI Box, OpenAMS, Lane Status), for every tool changer, and while bypass is on, so a runout there still gets a surface (#1250).

Note that for AFC, Happy Hare, AD5X IFS and CFS the generic surface is *also* structurally blind: each claims its own sensors through `owns_filament_sensor()`, so `PrinterHardware::is_ams_sensor()` hides them from the wizard's sensor picker, they never get a `FilamentSensorRole`, and `FilamentSensorManager::has_real_runout()` skips them. The suppression above is belt-and-braces for the configs where an AMS lane sensor *does* carry a role (AFC's `...eN_filament` naming is the case `has_real_runout()`'s lane-mapping branch exists for).

Every runout ALERT additionally requires the firmware to be *running* the sensor: Klipper's `filament_switch_sensor`/`filament_motion_sensor` status carries `enabled` (`SET_FILAMENT_SENSOR ENABLE=0/1`), and a stood-down sensor still reports `filament_detected` live but takes no runout action of its own, so `monitors_runout()` (config enabled + role + `state.enabled`) gates `has_any_runout()`/`has_real_runout()` and the edge toasts. Presence queries do NOT honour the firmware flag: `is_filament_detected()`/`is_sensor_available()` answer "is filament physically there" for the pre-print check (which runs between PRINT_END's `ENABLE=0` and PRINT_START's `ENABLE=1` and must still warn "No Filament Detected") and the toolhead load/unload buttons, so they read a stood-down sensor and only require config enabled; with several holders of a role they prefer the firmware-running one, then the first holder. The role subjects use the same pick, so the sensor tile keeps displaying what the hardware reports while the alert decisions ignore it. A sensor that has never reported the field counts as running, and a Moonraker delta omitting it does not reset it (#1714).

---

## Filament Op Dispatch: Which Surface Owns What

More than one screen can start a Load, and the same button must do the same thing on each.
The decision is one shared, display-free layer; the surfaces own only how the answer is
presented.

| Header | Owns |
|--------|------|
| `include/filament_op_dispatch.h` | `plan_load()` / `plan_unload()`, which tier, which backend call, or which refusal. Also `unload_target_is_loaded()`. Header-only, takes plain values (`AmsSystemInfo` + `BackendCaps`), no `AmsBackend*` |
| `include/filament_op_slot_resolver.h` | `resolve_op_button_slot()`, which slot a tool's buttons act on; `compute_op_button_gating()`, whether Load/Unload are enabled |
| `include/filament_op_router.h`, `src/ui/filament/filament_op_router.cpp` | Tiers 2 and 3: `dispatch_filament_macro()` with its `ParamPolicy`, the shared `MacroParamOverlay`, and `filament_load_fallback_gcode()` / `filament_unload_fallback_gcode()` / `filament_purge_fallback_gcode()` |
| `include/filament_op_execute.h` | `execute_filament_load()` / `execute_filament_unload()` / `execute_filament_purge()` - shared EXECUTION of a plan once `plan_load()`/`plan_unload()` has picked the tier: switches over `FilamentTier`, dispatches the configured macro or falls back to raw gcode. Used by every surface; what differs per surface goes in as a `FilamentOpSurface` |

Tier 1 stays with the caller only on `AmsOperationSidebar`: its backend call is inseparable
from its stepper and preheat display. Every other surface, the Filament panel included, hands
its hooks (guard, spinner, refusal copy) to the shared executor as a `FilamentOpSurface`.

### The dispatch surfaces

| Surface | Entry point | Raised by | Dispatches? |
|---------|-------------|-----------|-------------|
| Filament panel | `FilamentPanel::execute_load()` / `execute_unload()` | The Load / Unload buttons on the Filament nav panel | Yes - full ladder, `ParamPolicy::Prompt`, via `filament_op_execute.h` with its own `op_surface()` |
| AMS operation sidebar | `AmsOperationSidebar::handle_load_with_preheat(slot)` / `handle_unload(slot)` | Slot grid + context menu on the AMS panel and the AMS Overview panel (both own a `unique_ptr` to one) | Yes - full ladder, `ParamPolicy::Prompt`; tier 1 is its own, the macro and raw tiers go through `filament_op_execute.h` |
| Mid-print runout dialog | `FilamentRunoutHandler::dispatch_load()` | `RunoutGuidanceModal`'s Load button during a print or runout pause | Yes - full ladder, `ParamPolicy::Suppress`, via `filament_op_execute.h` |
| Idle runout dialog | `PrintStatusWidget::show_idle_runout_modal()` | A real runout detected while STANDBY / COMPLETE / CANCELLED | Yes - `PrintStatusWidget::dispatch_load()` calls `filament_op_execute.h` directly (`src/ui/panel_widgets/print_status_widget.cpp#dispatch_load`); it does not hand off to the Filament panel |
| Home tile | `FilamentSensorWidget::handle_click()` | Tap on the "Filament Sensor" home-panel tile | Depends on state - disabled sensor opens `SensorSettingsOverlay` (no dispatch); printing shows `RunoutGuidanceModal` status-only (no dispatch); otherwise the full Load/Unload/Purge modal dispatches via `filament_op_execute.h`, same as the runout dialogs |

The external-spool menu, the bed-drying dialog, the guided device flows of a fault dialog
(`load_lane` / `unload_lane`), the unload lane choice and the unclaimed-toolhead dialog
dispatch through the same executor. `plan_load()` / `plan_unload()` answer the tier decision
for all of them.

**The head picker** (`HeadPickerOverlay`, `include/ui_head_picker_overlay.h`) is what the
sidebar's Load and Unload open, described in
[§ Backend-neutral filament operations](#backend-neutral-filament-operations). It decides
nothing: it hands the chosen heads back to the sidebar. One head takes the per-slot path
above; several (a backend whose `max_heads_per_filament_op()` is above one, the Snapmaker
U1 today) run through `load_filament_batch()` / `unload_filament_batch()`, which route
through the same `run_filament_op()` executor as a single-slot op. The per-backend script
shapes live in each backend's doc ([Snapmaker U1](FILAMENT_BACKEND_SNAPMAKER_U1.md)).
Where every enabled row fits one run (`show_select_all()`), the list is headed by an All
row (`UiMultiselect::set_select_all_label()`), checked while every enabled row is. A row
names what the sensor knows and no more: `loaded` at the toolhead, `ready to load` or
`empty` by the presence sensor, the material alone where there is no sensor.

### Backend-neutral filament operations

**Load and Unload mean filament on every printer.** They never mount or park a tool:
mounting is the toolhead tap (`offer_tool_change()`, `include/tool_change_request.h`) and
the sidebar's Mount cell, parking is `request_tool_park()`. A backend that needs a tool on
the carriage to feed it mounts the tool inside its own load. The UI never asks which
backend it is on: the `filament-ops-neutral` rule of `scripts/check_source_rules.py` fails a `get_type()` call or an
`AmsType::` name in the filament-op files.

The backend answers per-head questions (`include/ams_backend.h`, "Heads"), none of which
read the current tool or slot:

| Query | Answers |
|-------|---------|
| `filament_head_count()` | Nozzles filament is fed into. 1 on a shared toolhead |
| `head_for_slot(slot)` | The head a slot feeds; nullopt for one routed nowhere (an unrouted multiACE bay) |
| `head_source_slot(head, info)` | The head's Assigned Tool slot: what a Load feeds |
| `head_filament_ops(head)` | `FilamentOpSupport` per direction (Automatic, Manual, Unavailable) with a translated reason for anything but Automatic |
| `head_has_filament(head)` | Filament an Unload would act on; nullopt where nothing senses it |
| `max_heads_per_filament_op()` | How many heads one op may name; above one means a batch |
| `supports_reset()` | Whether the sidebar's Reset means anything (a trait) |

`include/filament_action_set.h` turns those answers into what a surface offers, as plain
values a test can build: `read_filament_head_view()` (`include/filament_op_execute.h`)
reads a `FilamentHeadView` off the live backend, and three pure functions decide.

- `decide_filament_actions()` is the sidebar. Load opens the head picker, unless the machine
  already names the slot (`direct_load_slot()`: the bypass spool while bypass is on, or the
  selected gate with nothing loaded); Unload is one tap on one head and the picker on several. A docking machine
  (`carriage_can_be_empty()`) where no head has an automatic filament op shows **Pick up...**
  and **Park** in their place. Where heads dock and a feed exists, Park stands beside Load
  and Unload. A direction no head can do by machine is disabled with the head's reason,
  shown in the line under the grid.
- `decide_slot_actions(view, head)` is the slot context menu. Load and Unload stay,
  disabled with the head's reason where it is not automatic; a head with no automatic op
  on a docking machine adds Mount (disabled with "Already mounted" on the mounted one) and,
  on the mounted head, Park.
- `decide_head_picker_rows(view, op)` is the picker. A row names the slot the op uses; a
  head with no assigned slot is disabled with "Assign a slot first", or offers each lane that
  feeds it where several do. A loaded head is disabled for Load, an empty one for both. The
  preselection is
  the selected head, else the mounted one, and only when that head can act. It is a
  preselection, never a precondition.

Busy and print gating disable every action with no reason (the stepper or the print says
why). A unit that does not answer disables every action with its own reason. The shared executor (`execute_filament_load()` / `execute_filament_unload()`) and
the sidebar's per-slot handlers refuse a non-automatic head through
`notify_if_filament_op_unavailable()`, which toasts the reason and sends nothing, so a
runout dialog or the sensor tile explains instead of mounting. The runout surfaces take
their head from the runout itself: `FilamentSensorManager::real_runout_lane()` through
`runout_target_slot()`.

| Backend | Heads | Load / Unload |
|---|---|---|
| Happy Hare, AFC (one extruder), ACE, CFS, QIDI, AD5X IFS, OpenAMS | 1 | Automatic. A CFS whose cutter position is not calibrated: Unavailable, both ways |
| Snapmaker U1, multiACE | 4 | Automatic, batch of 4; a U1 head with no working feeder loads by hand; a multiACE bay maps to its routed head |
| INDX | one per tool | Load Automatic with INDX's `LOAD_FILAMENT` macro, else Manual; Unload Manual unless INDX offers one; Unavailable on a tool with no hotend |
| Tool changer whose feed has an unload command (WonderMaker ZR) | one per tool | Automatic both ways |
| Creator 5 with the afclite feed | one per tool | Load Automatic (the feed), Unload Manual (cut at the head) |
| MedusaHC (one extruder drive) | one per tool | Automatic: the backend mounts the tool, heats, prompts the operator, purges and restores the carriage ([FILAMENT_BACKEND_MEDUSAHC.md](FILAMENT_BACKEND_MEDUSAHC.md#loading-and-unloading-filament)) |
| klipper-toolchanger with no feed | one per tool | Manual: the sidebar shows Mount and Park |
| AFC with a toolchanger | one per tool | Automatic: Load is `CHANGE_TOOL LANE=<lane>` and AFC swaps heads itself |

### The dispatch ladder

| Order | What runs | Chosen when |
|-------|-----------|-------------|
| 0 `FilamentTier::Macro` (**user override**) | The macro the user assigned in Settings > Printing > Macro Buttons, via `dispatch_filament_macro()` | `StandardMacroInfo::get_source() == MacroSource::CONFIGURED`. Outranks everything, on load and unload alike |
| 1 `FilamentTier::AmsBackend` | `load_filament()`, `unload_filament()`, or `change_tool()`: carried in `FilamentOpPlan::ams_call` / `ams_arg` | A backend owns the operation (see the asymmetry below) |
| 2 `FilamentTier::Macro` (auto-detected) | The `StandardMacroSlot::LoadFilament` / `UnloadFilament` we pattern-matched, or a `HELIX_*` fallback | No tier 1, and the slot is non-empty |
| 3 `FilamentTier::RawGcode` | `filament_load_fallback_gcode()` (fast bowden move, then a slow push into the melt zone) or `filament_unload_fallback_gcode()` (tip-shape, then a long retract) | Nothing else is configured |
| - `FilamentTier::Refused` | Nothing. `FilamentOpPlan::refusal` says why | See the refusal table |

**Order 0 keys on the SOURCE of the macro, not its presence.** `plan_load()` and
`plan_unload()` take `macro_available` and `macro_user_configured` separately, and only the
latter jumps the backend. The distinction is load-bearing: the auto-detector matches
`QUIT_MATERIAL` for `UnloadFilament`, so on a CFS printer a presence-based rule would hand
every bypass unload to a vendor macro that cannot finish the job (see
[§ CFS bypass: why the two vendor macros are not symmetric](#cfs-bypass-why-the-two-vendor-macros-are-not-symmetric)).

An override **replaces** the backend call rather than running alongside it, so the backend's
bookkeeping goes with it: on AFC that means `TOOL_UNLOAD` does not run, and lane state and
shuttle parking become the macro's responsibility. That is the intended meaning of the
setting: a user with extra steps to run gets to own the whole operation. It is documented for
users in `docs/user/guide/filament.md`.

`AmsCall::ChangeTool` carries a **tool number**, not a slot index: it comes from the target
slot's `mapped_tool`. Every other call takes the slot.

| Refusal | Meaning | Reached from |
|---------|---------|--------------|
| `SelectSlot` | The backend wants a slot and none resolved | Load only |
| `BypassLoaded` | A lane was named, bypass is on and its filament is still in the toolhead: only a hand clears it | Load only |
| `BackendRefused` | `AmsBackend::can_load_lane()` would refuse this lane; `backend_refusal` carries why. Decided before anything heats or homes | Load only |
| `NothingLoaded` | No slot resolved, or nothing at that slot worth pulling | Unload only: its *only* refusal |

### Stock load macros that are one step of a wizard

Some firmware's own screen treats its load macro as the first step of a wizard and sends
the rest itself. Each such macro is a row in `kMacroProfiles`
(`src/printer/filament_macro_profiles.cpp`) carrying a `GuidedLoadProfile`: its temperature
parameter and default, the status that reports the wait, and the step scripts as `{temp}`
templates. Today that is QIDI's `M604`. Generic code never sees those pieces: it asks
`guided_load(macro, sent_params)` for rendered scripts (the profile picks its own temperature
out of the params), sends `guided_load_status_query()`, and reads the reply with
`guided_load_waits()`. When the macro tier's load succeeds and the macro has a wizard,
`start_guided_load()` in `src/ui/filament/filament_op_execute.cpp` does exactly that and opens
`GuidedLoadModal` (`src/ui/filament/ui_guided_load_modal.cpp`). The modal declines, with the
"A print holds the printer." toast, while a job is printing or preparing
(`GuidedLoadModal::opens_during()`, over `print_blocks_filament_op()` with no backend, the
macro tier's own gate), and `execute_filament_load()` asks the same question before the first
macro heats anything. A paused job opens it (#2454): the session re-reads the lifecycle at
every tap and ending (`GuidedLoadSession::job_blocks()`), so a resume that has finished ends it
sending nothing, a canceled print gets the idle ending, and a disconnect ends it. Klipper
reports a job paused until the resume macro ENDS, and QIDI's `RESUME_PRINT` reheats, purges and
wipes first, so `paused_job_busy()` (paused and the raw `idle_timeout` busy flag) means a
resume is running: taps, the sensor's automatic feed and Cancel send nothing, the buttons gray,
the dialog waits it out, and `execute_filament_load()` refuses to start a load, at the tap and
again when Run lands on the parameter page. Extrude and Done bind
`guided_load_motion_blocked` (`GuidedLoadSession::motion_blocked_now()`) instead of
`machine_motion_blocked`: a paused job alone does not gray them, while spools on the bed or a
firmware activity that moves the machine still do. A manual load keeps refusing a paused job,
because its heater is the job's. While a step runs it offers Cancel. For `M604`:

| The printer reports | The modal opens on | Steps |
|---|---|---|
| The waiting value (`push_filamenting`: QIDI 01.01.02.x) | Push filament in | a 0-to-1 edge on `filament_runout_detected`, or Extrude, sends the feed (`bit_filamenting` + `M604 T1`); then the question; Done sends the flush (`M604 T2`) |
| Anything else, or no answer (QIDI 1.1.x: no such object) | Is new filament coming out | Extrude more sends `M604 T1`; Done sends the cleanup only |

Every ending sends the cleanup (`M104 S0`, `ENABLE_ALL_SENSOR`): the macro leaves the nozzle
hot and the filament sensor switched off. A cancel on the waiting generation also releases
the printer's load state (`SET_PRINT_MAIN_STATUS MAIN_STATUS=ready`). On a paused job the
profile's `paused_release` is empty and `paused_cleanup` is `M104 S0` for `M604`: QIDI's `PAUSE`
already turned the nozzle off, and `RESUME_PRINT` reheats to the temperature saved at pause,
re-enables the sensors and purges. The load cools what it heated, the sensors and the job's own
status are the resume's, and Done is the flush (`M604 T2`) then `M104 S0`. That cleanup is
never sent by the session: Klipper reports "paused" until the resume macro ends, so it would queue
behind a resume's reheat and end the print in a cold-extrude error. The session hands it to
`helix::OwedCleanup` (`include/owed_cleanup.h`), which outlives the dialog and sends it once the
raw `idle_timeout` Printing flag has stayed clear for four 250 ms polls and the job is still
Paused. It drops it when the job leaves Paused, the connection is lost, a new load starts or the
app shuts down; `[OwedCleanup]` logs owed, sent and dropped with the reason. Commands only the
waiting generation knows are never sent to the other: an unknown command aborts the whole
script it sits in. `GuidedLoadFlow` (`include/guided_load_flow.h`) makes every decision
without UI or I/O, so `[guided_load]` tests it directly. `GuidedLoadSession`
(`include/guided_load_session.h`) sends what it decides and ends it when a job takes the
machine or the printer goes away; the modal is a view over the session.
`helix-screen ctl demo guided-load` and `guided-load-confirm` open the two starting views on
`guided_load_example()`; `ctl demo manual-load` opens the manual load below on the mock.

### Manual load: heat, push, prime

A Load the user does by hand runs the same modal with a Heating step in front
(prestonbrown/helixscreen#2000): `GuidedLoadModal::show_manual(slot)` builds a
`GuidedLoadSession` on `GuidedLoadFlow::after_preheat(hand_feed_steps())`. It opens in two places:

| Where | Asked how |
|---|---|
| A head whose backend answers `HeadFilamentOps::load == Manual` with `guided_hand_load` | `notify_if_filament_op_unavailable()` opens it in place of the reason toast, so every Load surface gets it. `filament_action_set` enables that Load. Today only `AmsBackendSnapmaker` answers it, for a head the firmware reports with no feeder module or its feeder out of automatic mode (`feeder_absent()`); `AmsBackendMultiAce` keeps the generic answer |
| The Filament panel's Load with no filament system and no load macro (`load_is_by_hand()`: the plan falls to the raw tier) and no job | `FilamentPanel::execute_load()`. During a job the raw tier stays: a paused reload runs at the print's heat |

The steps: heat through `FilamentOpHeater` (the lane's or external spool's material, else the
default load temperature; the user's "allow cold" skips it), then Push, then the feed
(`M83` + `G1 E60 F300`), then the question with Extrude more (`G1 E20 F300`) or Done.
`manual_load_refusal()` refuses, in order: a job holds the machine, the printer is not
reachable, another filament op is heating, a cold pull is running, the slot's nozzle is not
the active extruder (`G1 E` moves the active one). The refusal is a toast and nothing opens.

The heater is `FilamentOpHeater`'s throughout. While the user pushes, the session holds the heat
(`FilamentOpHeater::hold_heat()`), which keeps SIGTERM on the graceful path and makes
`before_disconnect()` turn that heater off and end the session. Done reports
`op_succeeded()`, so the post-op cooldown cools it after the configured delay. Every other
ending reports `op_cancelled()`, which turns the heater off at once: Cancel, Escape, a dismissal
or the app closing the dialog, and a failed extrusion. With the printer unreachable it schedules the
cooldown instead. A job taking the machine ends the session with nothing sent and the heater
left to the job. Tests: `[manual_load]` (`tests/unit/test_manual_load.cpp`).

A second firmware with a wizard of the same shape is one more row in that file. One whose
steps differ grows `GuidedLoad` and the flow, never the callers.

The unload side has the matching question: `filament_macros::restore_after()` names what a
stock unload leaves undone (a column of the same table; `M603`: `ENABLE_ALL_SENSOR`), sent
after the macro tier's unload and appended by `AmsBackendQidi` to its own `M603`.

### One deliberate asymmetry between load and unload

**Bypass falls through on load and stays on the backend for unload.**

`plan_load()` gates tier 1 on `caps.present && caps.requires_slot_selection_for_load`, not on
the backend merely existing. `AmsBackend::requires_slot_selection_for_load()` defaults to
`!is_bypass_active()`, so an active bypass drops past the backend to an auto-detected
`LOAD_FILAMENT` macro: on a stock Creality printer that is `LOAD_MATERIAL`, and it is how a
bypass spool loads at all. A load that names a lane stays on the backend, which ends the
bypass itself; with the bypass filament still in the toolhead it is refused (`BypassLoaded`).

`plan_unload()` gates tier 1 on `caps.present` alone, because the CFS backend has to own the
bypass unload: the vendor's `QUIT_MATERIAL` does not finish it. See the next section.

An unload macro override runs exactly once: order 0 above *replaces* the backend call,
so AFC, which runs the user's unload macro as part of its own unload, does not run it twice.

Load/unload dispatch is not the only thing bypass reaches: it also suppresses both pre-print
filament gates. See [§ Bypass suppresses the pre-print filament gates](#bypass-suppresses-the-pre-print-filament-gates).

### CFS bypass: why the two vendor macros are not symmetric

Creality ships an external-spool pair alongside the `BOX_*` family, and only half of it is
self-sufficient. Both verified on a K2 Plus, 2026-08-19, by watching the extruder axis:

| Macro | What it does | Extruder delta measured |
|-------|--------------|-------------------------|
| `LOAD_MATERIAL` | `BOX_GO_TO_EXTRUDE_POS` / `FILAMENT_RACK_SAVE_FAN` / `FILAMENT_RACK_PRE_FLUSH` / `FILAMENT_RACK_SET_TEMP` / `FILAMENT_RACK_FLUSH` / park + `SET_COOL_TEMP`. Feed and purge both gated on the toolhead switch | **+370 mm**: a complete load |
| `QUIT_MATERIAL` | `BOX_GO_TO_EXTRUDE_POS` / `FILAMENT_RACK_SET_TEMP` / `BOX_MOVE_TO_CUT` / `G0 E-10` / park + `SET_COOL_TEMP` | **-13.99 mm**: filament still gripped by the gears |

The asymmetry is in `[box]` itself: `tn_extrude = 140` against `tn_retrude = -10`. A bay unload
only needs the extruder to break its grip because the box's own feeder motors reel the
remaining ~130 mm back down the tube. **A bypass spool has no feeder**, so the extruder has to
cover the whole path alone.

`AmsBackendCfs::bypass_unload_gcode()` therefore emits `QUIT_MATERIAL` plus an 80 mm retract of
its own; `bypass_load_gcode()` emits `LOAD_MATERIAL` bare, because nothing is missing there.
80 mm because the release point measured near 64 mm (`QUIT_MATERIAL`'s 14 plus 50 more by hand
before the filament came free), and it is the length `filament_unload_fallback_gcode()` already
uses for the same physical job.

This is also why an auto-detected `QUIT_MATERIAL` must not outrank the backend: it is a real
unload macro, it matches the detector, and on bypass it silently leaves filament in the
extruder.

### Load-vs-swap exists only on the load side

A machine with filament already seated cannot simply feed another lane, so when
`needs_unload_before_load(info)` is true and the target slot has a `mapped_tool`, `plan_load()`
rewrites the call to `change_tool(mapped_tool)`. Centralized so the UI and the backend agree
(#968). Three cases stay a plain `load_filament()`: the slot already seated, a backend whose
load feeds a named head (`load_feeds_filament()`: tool changers with a feed), and one whose
load clears the seated lane itself (`load_swaps_seated_lane()`: AFC, Happy Hare). So does a
target with **no** tool mapping, rather than synthesizing an unload: every backend that arm
could reach chains the unload inside its own load. Unload asks none of this.

Neither asymmetry is visible in `plan_unload()`'s signature. Read `include/filament_op_dispatch.h` before "fixing" either.

### Shared policy vs per-surface presentation

**Shared: one answer, in the planner.** A second answer here is a user-visible bug.

| Question | Answered by |
|----------|-------------|
| Which tier does this operation take? | `plan_load()` / `plan_unload()` |
| Is this a fresh load or a swap? | `plan_load()` via `needs_unload_before_load()` -> `AmsCall::ChangeTool` |
| Can this head's Load or Unload run on this printer at all? | `AmsBackend::head_filament_ops()`, asked through `filament_action_set.h` and `notify_if_filament_op_unavailable()` |
| Is there anything at this slot to unload? | `unload_target_is_loaded()`: actively loaded, **or** filament at the toolhead, **or** it is the current slot (the runout-recovery case, #995 / #1199). The `kActiveHeadSlot` sentinel (-1) counts only while the backend reports the toolhead unaccounted (#1324) |
| Which slot do this tool's buttons act on? | `resolve_op_button_slot()` |
| Are Load / Unload enabled right now? | `compute_op_button_gating()`: load state *and* print state |
| How does a plan actually run? | `filament_op_execute.h` - `execute_filament_load()` / `execute_filament_unload()` / `execute_filament_purge()`, shared by `PrintStatusWidget`, `FilamentRunoutHandler`, `FilamentSensorWidget`, the external-spool menu, bed drying, and the panel's and sidebar's macro tiers |
| Must the nozzle heat first, to what, and when is it hot? | `filament_op_heater.h` - `decide_preheat()` (pure rule) and `FilamentOpHeater` (owned by `SubjectInitializer`, `get_filament_op_heater()`). Every `execute_filament_*()` runs through it; the panel's extrude/retract/purge and the sidebar's tier-1 ladder call `run_after_preheat()` directly. It cools down only what it heated for (a hand preheat or a self-heating backend is not its to turn off), and abandons a preheat whose target never lands, that runs past its timeout, whose target is taken away, or that a print start overtakes |

**Per-surface: presentation, and correctly different.**

| Surface | Owns |
|---------|------|
| `FilamentPanel` | `begin_operation_guard()` / `operation_guard_`, the `backend_op_active_` gate on `ams_action_observer_`, the on-button spinner (`op_started` / `op_succeeded` / `op_failed`), and `navigate_to_ams_panel()` on `SelectSlot` |
| `AmsOperationSidebar` | The step model (`start_operation(StepOperationType::LOAD_FRESH / LOAD_SWAP / UNLOAD)`, which marks the operation busy with its first step's projected action, `HEATING` for the legacy bar) and the Heat step drawn from `FilamentOpHeater`'s progress reports (`run_backend_op_after_preheat()`) |
| `FilamentRunoutHandler` | Staying put. Every outcome is a toast; navigating would tear down the dialog the user is standing in |
| `FilamentSensorWidget` (home tile) | No navigation either - toast-only refusals, and the modal stays up for a repeated Purge tap. Also owns the tap-routing decision itself (`decide_tap_destination()` in `filament_widget_tap_policy.h`): disabled sensor vs. printing vs. everything else |
| All of the above | Toast copy, and whether to toast at all. On a *dispatch* failure that is not purely presentational: the send's `caller_surfaces_errors` says whether this surface's `on_error` really shows the user something, and a surface that claims it silences `GcodeErrorRouter`'s `!!` report of the same rejection. A surface that only logs must pass `false`: see `RPC_ERROR_OWNERSHIP.md` |

Consequences worth naming, because they look like bugs and are not:

- **The sidebar says nothing when a load names no slot; the panel toasts.** The AMS grid
  already shows what can be picked. Every other refusal it does say: the backend's own reason,
  "Remove the bypass spool from the toolhead first", "No filament loaded to unload".
- **A backend that heats for itself gets no preheat** (`supports_auto_heat_on_load()`,
  `unload_heats_hotend()`), so the first step the sidebar shows is the backend's own.
- **A preheat outlives the surface that asked.** A dialog can be dismissed and the AMS panel
  closed mid-heat; `FilamentOpHeater` runs the op once the nozzle is hot either way. The same
  request again (op, slot and owning surface) while it waits cancels it (the heater goes back
  off if it was off); a different op from the same surface is refused with a toast, since the
  runout dialog stays open after Load offering Purge; a request from another surface replaces
  it. A reload asked for during a pause is dropped when the pause ends (Resume sits on the
  same open dialog), so it never runs into the resumed print. A surface whose user
  waits on the op's end sets `FilamentOpSurface::on_preheat_ended` (bed drying does), which
  also fires when its own request is not run. The cooldown afterwards turns off the
  extruder that was heated, which need not be the active one.
- **The optimistic action outlives backend silence.** A backend that declares
  `BackendTraits::holds_optimistic_action` (Happy Hare, CFS, Snapmaker U1)
  reports `IDLE` through the UI preheat (the U1 also until its firmware starts), and every sync (the
  sidebar's 1.5s stall watchdog included) would copy that. For those, `start_operation()`
  calls `AmsState::hold_optimistic_action()`, so a backend `IDLE` leaves the action alone
  until the backend reports a busy action of its own, which takes over for the rest of the
  operation. Dispatch restarts the budget (`hand_operation_to_backend()`). The hold ends on
  a refused dispatch, a backend `kEventError` (Happy Hare emits one when its operation or the
  pre-op G28 fails, the U1 when its `AUTO_FEEDING` fails), a backend
  `kEventLoadComplete` / `kEventUnloadComplete` (the U1 raises one when its
  `AUTO_FEEDING` answers OK), an abandoned preheat (sidebar torn down, or the nozzle target taken
  away), a backend swap, or the budget running out (prestonbrown/helixscreen#1057).

Two more where the surface deliberately does **not** use the plan's value:

- An op that waited on a preheat **re-plans** when the nozzle is hot instead of replaying the
  plan computed before heating (the executor's deferred path, the sidebar's
  `dispatch_backend_load()`): the firmware may have picked up or dropped a tool while
  the nozzle came up, which flips load-vs-swap.
- The sidebar passes its caller's raw `slot_index` to `unload_filament()`, **not**
  `plan.ams_arg`: its own Unload button means "whatever is active" and passes `-1`, which the
  AD5X IFS backend keys on to send `IFS_REMOVE_CURRENT_PRUTOK`. The Filament panel does the
  opposite and passes its resolved slot explicitly, because re-resolving `current_slot` inside
  the backend can unload the wrong tool on the U1.

### The lifetime hazard in tier 2

`helix::get_macro_param_overlay()` returns the one `MacroParamOverlay` every prompting surface
shares, a `lazy_global` that lives for the printer session. The panel covers the surface that
asked, so the surface is deactivated before Run answers: a callback handed to it can fire after
that surface left the screen, or after the object that built it is gone. Back and every other
close drop the callback unanswered, and Run fires it once.

| Surface | Lifetime | What tier 2 must capture |
|---------|----------|--------------------------|
| `FilamentPanel` | Immortal singleton | Bare `[this]` is safe, annotated `[L012]` |
| `AmsOperationSidebar` | `unique_ptr` on the AMS / AMS Overview panel: destroyed when the panel closes | **Must** capture `lifetime_.token()` and re-enter through `token.defer(tag, ...)`, which re-checks the generation on the main thread. A bare `this` here is a live use-after-free |
| `FilamentRunoutHandler` | Owned by the print-status panel | Uses `ParamPolicy::Suppress`, so `run` fires synchronously inside `dispatch_filament_macro()` and is never retained |

`ParamPolicy::Suppress` is not only a lifetime dodge: it is required for any surface that
already owns a dialog. A `MacroParamOverlay` raised from the runout dialog would open behind
the live dialog, which stays on top of every panel.

`dispatch_filament_macro()` returns **true when a prompt was raised**, which is exactly the
"your callback outlived this call" signal. `false` means `run` already executed, before the
call returned: with an empty `MacroParamResult` (Suppress, or a macro that takes no
parameters), or with the surface's known values when they fill every parameter a
`KNOWN_PARAMS` macro takes, and no prompt. Tests reach the prompt branch without a screen via
`set_filament_param_prompter()`; pass a default-constructed `ParamPrompter` to restore the
shared modal.

The known values the Filament panel and the AMS sidebar pass are
`nozzle_temp_prefill()`: the hotter of the live extruder target and the material the surface
would preheat for, offered as `EXTRUDER_TEMP` / `NOZZLE_TEMP` / `TEMP` to Load and Unload and
as `PURGE_TEMP` to Purge. It shares `filament_op_nozzle_temp()` with the sidebar's backend load,
but not the temperature that rule is fed: the backend load raises the material to the latched
last non-zero target (Swap Preheat, below), while the prefill raises it only to the live target,
so a nozzle whose target is 0 is offered the material temperature alone.

Load and Unload reach the shared executor with those values through
`FilamentOpSurface::macro_prefill`, which only `FilamentPanel::op_surface()` and
`AmsOperationSidebar::op_surface()` set; the panel's Purge and the sidebar's no-backend Unload
pass them to `dispatch_filament_macro()` directly. Every other executor surface keeps the hook
unset and runs `ParamPolicy::Suppress`, which sends only the saved defaults and the tool
(`MacroRunRequest::tool_number`, `docs/devel/MACROS_PANEL.md`).

Nothing is offered at or below the printer's minimum extrusion temperature
(`temperature::extrusion_floor_c()`, rounded up to a whole degree), or above the hotend's
`max_temp` (`temperature::nozzle_max_temp_c()`). M109 returns within a degree of its target and
Klipper compares its smoothed temperature with the minimum, so a nozzle heated to exactly the
minimum can still be refused; a target above `max_temp` is refused outright. A nozzle parked at a
standby temperature, or a material hotter than the hotend allows, opens the dialog instead.

### Rules for contributors

**Adding a dispatch surface.** Do not write another ladder.

1. Call `execute_filament_load()` / `execute_filament_unload()` / `execute_filament_purge()`.
   They read the caps, plan, preheat, dispatch and report.
2. A surface with state of its own (a spinner, its own refusal copy) passes a
   `FilamentOpSurface` with those hooks.
3. Pick its `ParamPolicy`: `Suppress` if your surface already owns a dialog, `Prompt`
   otherwise. If you pick `Prompt` and you are not immortal, set `guard` and `alive` from a
   lifetime token.
4. Add a case to `tests/unit/test_filament_dispatch_surfaces.cpp`: its whole point is that
   all surfaces answer the same question the same way.

**Adding a new backend.** Do not add a UI branch for it. The plan is driven entirely by
`requires_slot_selection_for_load()`, `needs_unload_before_load()`, `is_bypass_active()`,
`can_load_lane()`, `load_feeds_filament()`, `load_swaps_seated_lane()`,
`toolhead_filament_unaccounted()`, `slot_is_actively_loaded()`, and
`slot_has_filament_at_toolhead()`. If the plan
is wrong for your hardware, the fix is in one of those predicates or in
`filament_op_dispatch.h`, never in a surface. See also "Per-Slot Load Authority" and
"Adding a filament backend".

**Deciding whether a new question is shared policy or presentation.** In order:

1. *Would two surfaces answering it differently be a bug the user could see?* Yes -> shared.

2. *Does the answer depend on the printer, the firmware, or the backend, or on which screen
   the user is standing on?* Printer -> shared. Screen -> presentation.
3. *Does answering it need a widget, a timer, a stepper, or `this`?* If yes it cannot live in
   the planner, which takes plain values by design so the whole decision compiles and runs in
   a binary with no printer and no display (`tests/unit/test_filament_op_dispatch.cpp`). If a question fails 3 but passes 1, split it: the
   *rule* goes in the planner, the *effect* stays in the surface. That split is exactly what
   `plan.ams_call` is.

---

## Swap Preheat: Hold Previous Filament Temp

When a user switches filament, the nozzle must stay hot enough to purge the material already in the melt zone. Dropping straight to the new material's temperature (e.g. ABS 250 → TPU 230) leaves un-purged high-temp filament clogging the path.

**The rule.** A "switching material" send floors the nozzle target at:

```
load_target = max(new_material_temp, last_nonzero_nozzle_target, current_actual_nozzle_temp)
```

- `new_material_temp`: what the load op requested.
- `last_nonzero_nozzle_target`: an **in-session latch** of the last non-zero nozzle target. It **survives the target cooling to 0**, so even a cold swap reheats to the old material's temp to purge it. Latched in `PrinterTemperatureState::update_from_status()` (per-`ExtruderInfo.last_nonzero_target`, per-extruder).
- `current_actual_nozzle_temp`: covers a physically-hot nozzle whose target was already cleared.

**Latch lifecycle.**
- **Set:** every status update with `target > 0` (per extruder).
- **Survives:** cooldown to 0 (the whole point).
- **Reset:** on **unload**: the filament is physically pulled, so nothing is left to purge. Every unload clears it at dispatch, after any preheat (which heats to it): the executor's `dispatch_unload()` and the sidebar's `dispatch_backend_unload()` call `clear_load_latch()`. Also when another nozzle is mounted on a machine whose heads share one heater (`heads_share_heater()`): a different melt zone.
- **Not persisted** across restart: a power cycle means a cold printer that reheats anyway, and persistence is where staleness would bite.

**Where the guard lives.** `TemperatureController::set_target(HeaterType, celsius, opts)` applies the floor when `opts.keep_previous_hot` is set. Nozzle only: bed/chamber and any send without the flag are untouched, so cooldown-to-0 and deliberate manual keypad lowers still work.

**Which calls set `keep_previous_hot`.**
| Call site | Flag | Rationale |
|-----------|------|-----------|
| Material preset tap (`handle_preset_button`, `handle_spool_preset_button`, Home `PreheatWidget`) | ❌ off | a request for that temperature; load/unload apply the floor when the swap happens |
| Filament-op preheat (`FilamentOpHeater::run_after_preheat`: every load/unload/purge/extrude/retract surface) | ✅ on | controller computes the max; `decide_preheat()` folds the latch into the wait too, so a cooled nozzle still reheats to purge |
| Fault-dialog buttons that need a hot nozzle (`RecoveryModalPresenter`), the cold pull's soak | ✅ on | reheat to where the filament still flows |
| Manual keypad entry | ❌ off | deliberate override |
| Cooldown-to-0 | ❌ off | must still reach 0 |

**User feedback.** When (and only when) the guard raises the target above the request, an info toast fires: *"Holding nozzle at N°C to purge previous filament."* (plus an `spdlog::info` line). No toast when the request already clears the floor.

### The material in the toolhead

The latch knows a temperature, and only for this session. The material an op heats for also counts
what is in the toolhead, which a cold start or a lane edit hides from the latch: ASA in the
nozzle, a swap to a PLA lane, has to melt the ASA out first. `FilamentOpHeater::material_for_op()`
answers it for `run_after_preheat()` and for both surfaces' macro temperature prefills, by the
pure `op_preheat_material()` (`include/nozzle_material_memory.h`):

| Op | Heats for the hottest of |
|----|------|
| Load, Unload, Extrude, Retract | the op's lane (else the external spool, else the surface's fallback), and the material in the toolhead |
| Purge | those, and the outgoing material a swap replaced that no purge has cleared yet |

**What is in the toolhead**, per heater: the lane the firmware reports actively loaded on it
(`AmsBackend::slot_is_actively_loaded()`, its mapped extruder by `resolve_op_nozzle()`) when that
lane names a material, else the `NozzleMaterialMemory` record while it says loaded. The memory
learns from the firmware's loaded lanes (on every `slots_version` bump once the heater has been
asked, and at each request, so a swap run by another client or a print counts), from a Load this
app ran succeeding (the only source on a printer with no filament system), from an Unload
succeeding (the material stays as residue, and becomes the outgoing one at the next load), and
from a Purge succeeding (clears the outgoing material). A failed or canceled op changes nothing.
A swap is a change of the loaded lane: the lane still loaded reporting another material is its
record being corrected, so the new material replaces the old one and nothing becomes outgoing.

Unlike the latch it **is persisted**, as JSON at `Config::df() + "filament/nozzle_materials"`
(`FilamentOpHeater::config_material_store()`), so it follows a printer switch and survives a
restart. A switch moves `df()` to the next printer before the old backend is torn down, so the
heater's `PrinterCacheRegistry` invalidator stops all recording until the session's heater is
rebuilt; the slots observer re-attaches when AmsState's subjects are rebuilt. The lane's material is always one of the candidates, so a memory that missed a change
(a load from another client on a printer with no filament system) can only raise an op's
temperature, never take it below the lane's.
Tests: `[nozzle_material]`.

---

## Supported Backends

Each backend has its own leaf doc covering the protocol, data sources, G-code commands, topology, and capability table. This hub keeps what they share: the dispatch ladder, slot metadata, the endless spool model, UI panels, dryer control, device operations, mock mode, and the add-a-backend guide.

| Backend | Hardware | Leaf doc |
|---------|----------|----------|
| Happy Hare | ERCF / Tradrack and other selector-based MMUs (Klipper add-on) | [FILAMENT_BACKEND_HAPPY_HARE.md](FILAMENT_BACKEND_HAPPY_HARE.md) |
| AFC | Box Turtle, HTLF, ViViD, Claymore, OpenAMS, ACE, Bambu AMS and toolchanger units (AFC-Klipper-Add-On, plus BridgeBox) | [FILAMENT_BACKEND_AFC.md](FILAMENT_BACKEND_AFC.md) |
| OpenAMS | klipper_openams on its own, through the `oams_manager` UI API (AFC, when present, keeps the printer) | [FILAMENT_BACKEND_OPENAMS.md](FILAMENT_BACKEND_OPENAMS.md) |
| ACE | Anycubic ACE Pro 4-slot hub (native GoKlipper/Rinkhals; ValgACE REST fallback) | [FILAMENT_BACKEND_ACE.md](FILAMENT_BACKEND_ACE.md) |
| Tool Changer | viesturz/klipper-toolchanger physical toolheads | [FILAMENT_BACKEND_TOOLCHANGER.md](FILAMENT_BACKEND_TOOLCHANGER.md) |
| INDX | Bondtech INDX: docked passive nozzles on one extruder and heater | [FILAMENT_BACKEND_INDX.md](FILAMENT_BACKEND_INDX.md) |
| AD5X IFS | FlashForge Adventurer 5X Intelligent Filament Switching via ZMOD | [FILAMENT_BACKEND_AD5X_IFS.md](FILAMENT_BACKEND_AD5X_IFS.md) |
| CFS | Creality Filament System (K2 built-in; K1/K1C/K1 Max upgrade) | [FILAMENT_BACKEND_CFS.md](FILAMENT_BACKEND_CFS.md) |
| QIDI Box | QIDI PLUS4 / Q2 / MAX4 RFID hub, chainable to 4 boxes | [FILAMENT_BACKEND_QIDI_BOX.md](FILAMENT_BACKEND_QIDI_BOX.md) |
| Snapmaker U1 | SnapSwap 4-toolhead parallel toolchanger with per-channel RFID | [FILAMENT_BACKEND_SNAPMAKER_U1.md](FILAMENT_BACKEND_SNAPMAKER_U1.md) |
| multiACE | Snapmaker U1 with 1-4 ACE Pro units upstream of its heads; the U1 backend plus ACE units, chosen in the factory from the discovered hardware | [FILAMENT_BACKEND_MULTIACE.md](FILAMENT_BACKEND_MULTIACE.md) |
| Lane Status | Any producer of the Lane Status Surface (the Lane Status Surface RFC) that no backend above reads: the `lane_status` object plus its `lane_data` records | [FILAMENT_BACKEND_LANE_STATUS.md](FILAMENT_BACKEND_LANE_STATUS.md) |

### AmsType Enum

Declared in `include/ams_type.h`:

```cpp
enum class AmsType {
    NONE = 0,         // No AMS detected
    HAPPY_HARE = 1,   // Happy Hare MMU (mmu object in Moonraker)
    AFC = 2,          // AFC-Klipper-Add-On (AFC object, lane_data database)
    ACE = 3,          // AnyCubic ACE Pro (ValgACE/BunnyACE/DuckACE Klipper drivers)
    TOOL_CHANGER = 4, // Physical tool changer (viesturz/klipper-toolchanger)
    AD5X_IFS = 5,     // FlashForge AD5X IFS (Intelligent Filament Switching)
    CFS = 6,          // Creality Filament System (K2 series, RS-485)
    SNAPMAKER = 7,    // Snapmaker U1 SnapSwap toolchanger
    QIDI_BOX = 8,     // QIDI Box (PLUS4 / Q2 / MAX4, hub-style, 4 slots chainable to 16)
    OPENAMS = 9,      // klipper_openams through its versioned oams_manager API
    INDX = 10,        // Bondtech INDX: docked passive nozzles, one extruder and heater
    LANE_STATUS = 11  // Any Lane Status Surface producer (the Lane Status Surface RFC)
};
```

Helper functions: `is_tool_changer()` and `is_filament_system()`. They are two questions, not halves of one: the Snapmaker U1 answers yes to both, `NONE` to neither.

---

## Endless Spool (shared model)

Every backend means the same thing by "endless spool" - when a slot runs dry mid-print,
something switches to another slot that can stand in for it - but each firmware answers a
different set of questions about it. The shared model is three things:

| Piece | Where |
|-------|-------|
| `EndlessSpoolCapabilities` - what a backend can do, on three axes | `include/ams_types.h` § "Endless Spool Types" |
| `EndlessSpoolConfig` / `EndlessSpoolGroup` - the relation itself | same |
| Restriction text, the two config builders, the one projection | `src/printer/ams_endless_spool.cpp` |

Nothing in `ams_endless_spool.cpp` touches a backend, a mutex or LVGL, so it is directly
unit-testable (`tests/unit/test_ams_endless_spool.cpp`).

### Three axes, not one bool

| Axis | Type | Values |
|------|------|--------|
| Availability | `EndlessSpoolAvailability` | `Unsupported` / `RequiresPlugin` / `Available` |
| Enablement | `EndlessSpoolEnabled` | `Unknown` / `Off` / `On` / `OnWithoutBackup` |
| Editability | `EndlessSpoolEditability` | `ReadOnly` / `PerSlot` / `Group` |

The axes are independent because real backends occupy the corners. CFS is
available-and-read-only whether auto-refill is on or off, which a single `supported` bool
could not say. `RequiresPlugin` is for a backend whose package can be missing; no backend
answers it. `Unknown` is not `Off`: only
`Off` justifies telling the user that no automatic switchover will happen. `OnWithoutBackup`
(CFS and ACE, #1391) is `On` plus a grouping-derived negative: the setting is on, but no two lanes
currently group, so a runout would stop the print anyway. A flat CFS module answers for the
loaded spool alone and sets `backup_loaded_only`, which picks the matching sentence.

`switchable` is a fourth, separate fact: the UI may turn the feature on and off through
`set_endless_spool_enabled()`. Happy Hare, CFS (except a flat module whose dialect is not
verified), ACE and the U1 set it.

Editability carries a shape, not just a yes/no, because the write shape matters to the UI: a
`PerSlot` write touches one slot (AFC `SET_RUNOUT`), while a `Group` write can move other
slots' relations as a side effect because the transport rewrites the whole partition (Happy
Hare `GROUPS=<csv>`).

`EndlessSpoolRestriction` says **why** editing is restricted, as an enum: `None`,
`FirmwareManaged`, `NotReady`, `PluginMissing`, `PluginReadOnly`, `GroupsFollowSlots`. Display text
comes from `endless_spool_restriction_text()`, which is the only place `lv_tr()` is involved.
The struct's one free-text field is `provider`, the proper noun of the package implementing
the feature (`"lessWaste"`, `"bambufy"`), empty when the backend or firmware implements it
natively - a product name is never translated, which is why it is allowed to be free text.
`available()` and `editable()` are the convenience predicates callers use; `editable()`
implies `available()`.

### Groups, and the single projection

`get_endless_spool_config()` returns **one** `EndlessSpoolConfig` for the whole system,
holding `std::vector<EndlessSpoolGroup>`. A group has `id` (the backend's own group number,
or -1 for one we synthesized), `members` (global slot indices) and `ordered`:

- `ordered = true` - `members[i]` hands off to `members[i+1]`; the last member has no
  successor. An AFC `SET_RUNOUT` edge is a two-member ordered group. Overlapping ordered
  groups are legal: AFC permits 0->2 and 1->2, which is two pairs sharing slot 2.
- `ordered = false` - any member substitutes for any other. Happy Hare's gate group is one
  undirected group of arbitrary size, and an unordered relation is a partition.

Two builders construct it. `endless_spool_config_from_edges(edges)` takes per-slot directed
backups (`-1` or a self-edge is skipped) and emits one two-member ordered group per edge.
`endless_spool_config_from_groups(group_ids)` takes per-slot group ids - Happy Hare's shape -
and emits one unordered group per id, dropping any group with fewer than two members: a group
of one backs nothing up, and emitting it would make "is grouped" and "has a backup" disagree,
which matters because Happy Hare gives every ungrouped gate its own standalone id.

Anything that needs one successor per slot calls the projection and never re-derives it:
`endless_spool_backup_edges(cfg, slot_count)` for a whole system,
`endless_spool_backup_for(cfg, slot)` for one slot. Ordered groups project along their order.
Unordered groups project onto a **ring**: `members[i] -> members[i+1]`, last back to first.
Both entry points agree that the first group to give a slot a successor wins, so they cannot
disagree on a hand-built config with two successors for one slot. The production caller is
`helix::ui::lane_settings::backup_of()` (`src/ui/filament/ui_ams_lane_settings.cpp`), behind the spool
editor's backup dropdown, which can show only one backup per slot.

**Why a ring and not "the first other member".** Pointing every member at the first *other*
member draws a 4-gate group as 0->1, 1->0, 2->0, 3->0, which says "gate 1 is everyone's
backup", and a clique does not say that. A ring gives every member exactly one successor and
visits the whole group, which is the closest a one-target-per-source view can get to "any
member substitutes for any other".

**The AMS panel's chip takes groups, not edges.** The panel header carries one Endless
Spool chip (`endless_chip` in `ui_xml/ams_panel.xml`, an `activity_chip`). It stands in the
header so the diagram below never moves when it shows or hides. AmsState fills its subjects
(`ams_endless_chip_shown`, `_text`, `_tone`) from `helix::printer::endless_spool_chip()`, a
pure function tested in `test_ams_endless_spool.cpp` (`[endless_chip]`):

| State | Chip |
|-------|------|
| On, lanes paired | The pairings by badge number: `1·3` for an unordered group (interchangeable lanes, ascending), `2»4` per hand-off of an ordered group. A lane keeps only its first successor, as in the projection |
| On, nothing paired | Hidden |
| On, loaded spool has no backup | "No backup", warning |
| Off, Unknown, needs a package | "Off", "Unknown", "Unavailable", dimmed |

A tap shows the full `ams_endless_text` sentence in a toast. The spool editor keeps the
sentence as a line of its own (`ams_endless_status`).

### The status line

Capabilities are only worth having if the user can see them. `endless_spool_status(caps)`
(`src/printer/ams_endless_spool.cpp`) is the one place the enums become a sentence. It returns
`{EndlessSpoolStatusKind kind, std::string text}`; `AmsState::sync_endless_spool_from_backend()`
publishes those on two backend-neutral XML subjects, from `sync_from_backend()`: main thread,
because the `EVENT_STATE_CHANGED` handler already marshals through `helix::ui::queue_update()`.

| Subject | Type | Meaning |
|---------|------|---------|
| `ams_endless_state` | int, `EndlessSpoolStatusKind` | `Hidden` 0 / `On` 1 / `Off` 2 / `Unknown` 3 / `NeedsPlugin` 4 / `OnWithoutBackup` 5. A UI contract: append, never renumber. `Hidden` is 0 so one `bind_flag_if_eq ref_value="0"` hides the row |
| `ams_endless_text` | string | The translated sentence, possibly with an embedded newline. Bind to a `long_mode="wrap"` label |

Wording rules, all pinned by tests in `test_ams_endless_spool.cpp`:

- `Unsupported` renders **nothing**. Not "off": a printer with no such mechanism is not a
  printer with the mechanism switched off, and the row disappears rather than asserting
  something about a feature that does not exist.
- `Unknown` is phrased as unknown. Only `Off` says "nothing will switch": that is the whole
  reason enablement is tri-state, and flattening `Unknown` to `Off` is a promise we cannot
  keep.
- `RequiresPlugin` names `provider` when the backend knows the package
  ("Needs the lessWaste package to switch spools") and otherwise falls back to the restriction
  text ("No Endless Spool package is installed"). No backend answers `RequiresPlugin`, so
  neither sentence renders. Stock zMod is `Available` and always on.
- A non-`None` restriction is appended on its own line, from
  `endless_spool_restriction_text()` and never a second copy of that prose. "It will not
  switch" and "and here is why you cannot change that from here" are two different facts.
- A non-empty `provider` is attributed parenthetically ("… on runout (bambufy)"). A proper
  noun needs no translation, so this costs no string.

**Where it renders, and where it deliberately does not.** As a line, in one home
(`ui_xml/components/ams_endless_status.xml`, which registers on first use, wherever it is
nested); the component is entirely subject-driven and needs no C++ of its own. The AMS panel
shows the sentence only on a tap of its header chip, so the diagram never changes height with it.

| Surface | Why |
|---------|-----|
| Spool editor (`AmsEditOverlay`), on the Lane Settings page under `backup_dropdown_row` | Where the disabled-or-absent backup dropdown actually is. The page is reached from the summary's lane settings row. Where the lane page has nothing to edit, that row still states the runout, and the panel's chip explains runout behavior too |

**Not on the filament panel**, despite it being the obvious second home. Its `left_column` is a
fixed height budget with `temp_graph_card` as the flexible remainder
(`FilamentPanel::apply_left_column_sizing()`), so any row added to `spool_card` is paid for
entirely by the temperature graph. Measured with a two-line status: 172 -> 76 px at LARGE,
118 -> 30 px at MEDIUM; and at MICRO it does not fit at all (`spool_card` is 74 px there, 48 of
it `ams_manage_row`).

### What the base owns, what a backend supplies

`AmsBackend::set_endless_spool_backup()` is **deliberately not virtual**
(`src/printer/ams_backend.cpp` § "Endless Spool - shared validation"). It owns every
rejection, in order: feature unavailable; feature read-only (carrying the translated
restriction reason); `endless_spool_slot_count() <= 0`, reported as `NotReady`; `slot_index`
out of range; `backup_slot` out of range; `backup_slot == slot_index`; the feature switched off
where `edits_need_enabled` (Happy Hare 3 ignores an edit made while it is off). A backend never
repeats these guards.

A backend supplies only these:

| Hook | Responsibility |
|------|----------------|
| `apply_endless_spool_backup(slot, backup)` (protected virtual) | Transport only. Reached **after** the base accepted the write, so it must not re-check availability, editability, ranges or self-backup - and must not update a local mirror of the mapping before its transport has accepted the command. |
| `apply_endless_spool_enabled(on)` (protected virtual) | The on/off command, reached through the non-virtual `set_endless_spool_enabled()` only where the capabilities say `switchable`. Happy Hare, CFS, ACE and the U1 override it. |
| `apply_endless_spool_batch(target)` (protected virtual) | Every slot's relation in one go. Happy Hare overrides it, since its command states the whole partition. |
| `endless_spool_slot_count()` (protected virtual) | How many slots the relation spans; drives range validation and the reset loop. Default `get_system_info().total_slots`. Override when the transport's slot space differs, or to report 0 while not ready. |
| `endless_spool_backup_eligibility(slot, backup)` | May this lane stand in for that one? Returns `BackupEligibility` (`Eligible` / `GradeDiffers` / `Incompatible`), not a bool. The base default asks two questions in order: `filament::materials_compatible()` for the polymer (one compat group, except that a `"Support"`-category material such as HIPS or PVA matches only itself; `include/filament_database.h#are_materials_compatible`), then `filament::grades_match()` for the grade, so a filled variant of the right polymer answers `GradeDiffers` - tagged in the dropdown, still selectable, because a swap that keeps the print alive beats a print that dies at a runout. An unknown material on either side stays `Eligible` rather than blocking a slot the user simply has not labeled. AD5X IFS overrides it with the rule its firmware actually enforces - exact material **and** exact color **and** the port reporting filament present - sharing `backup_eligible_locked()` with `find_backup_slot_locked()` so its runout hint text and its eligibility answer cannot diverge, and answering only `Eligible`/`Incompatible` because a lane its firmware will not select is not a choice worth offering. |

`reset_endless_spool()` has a real base implementation: walk
`set_endless_spool_backup(slot, -1)` over every slot, continue past failures so it clears as
many as it can, return the first error. Happy Hare overrides it because its
firmware has an actual primitive.

`get_endless_spool_capabilities()` and `get_endless_spool_config()` overrides take the
backend's own `mutex_`, so callers must not hold it. `set_endless_spool_backup()` holds no
lock and hands off to the hook with no lock held.

### `endless_spool_enabled` is a carrier, not a second answer

`AmsSystemInfo::endless_spool_enabled` is the ENABLE axis only. It exists because the
status parse builds an `AmsSystemInfo` and commits it under the backend mutex, so the
parsed bit needs a home in that struct: CFS `box.auto_refill` (stock) /
`box.runout_swap_enabled` (flat fork), Happy Hare `mmu.endless_spool_enabled`, AD5X
`variable_backup` from the `_ifs_vars` macro's status dict.
`get_endless_spool_capabilities()` is the single source of truth for all three axes and
**derives** `caps.enabled` rather than answering independently, so the two cannot diverge.
Read the capabilities, not the field.

CFS, Happy Hare, OpenAMS and the mock read the field. AD5X IFS keeps a `std::optional<bool>`
(`ifs_backup_variable_`) as its source of truth because a plain bool cannot express `Unknown`,
and mirrors it into the field so `get_system_info()` agrees; ACE does the same with
`endless_spool_on_`. AFC has no enable bit to read at all and reports `On` unconditionally, its
field seeded once from `afc_default_capabilities()`.

### Per-backend state

| Backend | Availability | `enabled` derived from | Editability | Restriction | Per-slot relation? |
|---------|--------------|------------------------|-------------|-------------|--------------------|
| AFC | `Available` | Hardcoded `On` - a lane either names a runout lane or it does not, so there is no on/off switch to read | `PerSlot` (`SET_RUNOUT LANE= RUNOUT=`) | `None` | Yes - `endless_spool_config_from_edges(slots_.backup_edges())` |
| Happy Hare | `Available` | `mmu.endless_spool_enabled`; forced to `Unknown` before `slots_` is initialized | `Group` (any unit count), `switchable`; `ReadOnly` with auto groups | `None`; `GroupsFollowSlots` with `endless_spool_auto_groups`; `NotReady` before the registry initializes | Yes - `endless_spool_config_from_groups()` over each gate's `endless_spool_group` |
| CFS | `Available` | `box.auto_refill` / `box.runout_swap_enabled`; `Unknown` until a frame states it; `OnWithoutBackup` when nothing groups | `ReadOnly`, `switchable` (a flat module only once its dialect is verified) | `FirmwareManaged`; `NotReady` until a frame states the bit | Stock: **no, deliberately**, see below. A flat module that publishes its swap plan: yes, for the loaded spool, while on |
| AD5X IFS | `Available` in all three modes (stock zMod, bambufy, lessWaste) | stock zMod: always `On` (ANALOG_PRUTOK has no toggle); plugin path: `variable_backup`, with a genuine `Unknown` when it was never read | `ReadOnly` | `FirmwareManaged` on stock zMod; `PluginReadOnly` on the plugin path | No |
| Snapmaker U1 | `Available` once `print_task_config`'s Auto-Replenish preference is reported (nothing before) | the Auto-Replenish preference | `ReadOnly`, `switchable` (the one Endless Spool switch writes it through `SET_PRINT_PREFERENCES`) | `FirmwareManaged`: the firmware picks the backup head | No. Continuing a runout on a head the user picks is the chooser below |
| multiACE | As the Snapmaker U1 | | | | |
| ACE | `Available` once the driver reports its endless spool bit (nothing before) | that bit; `OnWithoutBackup` when no two slots pair | `ReadOnly`, `switchable` | `FirmwareManaged` | Yes, computed from the slots |
| OpenAMS | `Available` once the manager reports its groups (nothing before) | whether any group exists | `ReadOnly` | `FirmwareManaged` | Yes - the manager's groups |
| Tool Changer, INDX | `Unsupported`; on Z-Mod's Creator 5, `Available` with provider `zmod` | Creator 5: always `On` | `ReadOnly` | Creator 5: `FirmwareManaged` | No |
| QIDI Box, Lane Status | `Unsupported` (base default) | -- | `ReadOnly` | `None` | No |
| Mock | `set_endless_spool_supported()` | `system_info_.endless_spool_enabled` | `PerSlot` when `set_endless_spool_editable(true)`, else `ReadOnly` | `FirmwareManaged` when read-only | Yes - edges from its `SlotRegistry` |

Stock CFS, and AD5X IFS in every mode (stock zMod, bambufy, lessWaste), report `Available`
with an empty `get_endless_spool_config()`. That is the truthful answer, not an
omission: the firmware picks the backup itself and exposes no per-slot mapping to read, so
the base's empty relation is correct, and it is what keeps the spool editor from drawing a
dropdown that could only ever read "None" (see [Lane Settings in the Spool Editor](#lane-settings-in-the-spool-editor)).

---

### Continuing a runout on another head

A print paused by a runout can finish on another, already loaded head when the firmware can
re-route the rest of the job's tool changes; a plain resume on another head would send the next
tool change straight back to the empty one. `helix::runout_other_head`
(`include/runout_other_head.h`, `src/printer/runout_other_head.cpp`) holds the two questions and
never names a firmware:

- **Which heads may take over:** `assess()`, the same rules on every printer: same nozzle size
  and flow type, fed by its feeder, a fully identified filament whose material the database knows
  and the sliced temperatures suit (a different type or subtype in the same group is eligible with
  a warning, a different color with a warning), the runout head still the active one, the printer
  not busy inside the pause, the routing not already moved. Each refusal has a user-facing
  `refusal_text()`.
- **What the printer must be told:** `build_plan()`, one row per filament system in the provider
  table (`kProviders`: `plan`, `record_usable`, `resume_on`). The U1 is the only row; AFC and Happy
  Hare take a tool remap while paused and are the next candidates. A plan is refused whole, never
  partial.

A backend joins by adding its provider row and implementing `IRunoutOtherHead::runout_other_head_facts()`
(`include/ams_runout_other_head.h`), which returns a `RunoutFacts` snapshot: the runout head, pause state,
active head, each head's nozzle, feeder, record and `load_failed`, the logical-tool routing, and
`printer_busy`. `runout_other_head::supported(type)` gates the whole feature.

The runout dialog (`FilamentRunoutHandler`, `RunoutGuidanceModal`) shows **Use Another Toolhead**
while `RunoutOtherHeadOverlay::available()` (`worth_offering()`: the runout head's feeder cannot
supply it, the printer is idle inside the pause, the routing has not moved) and re-checks every
second while the dialog is up. The button opens the chooser panel (`RunoutOtherHeadOverlay`,
`ui_xml/runout_other_head_overlay.xml`) and the runout dialog closes under it, keeping its state:
one row per head with its verdict, then a confirmation dialog naming what differs. Back brings the
runout dialog back; leaving for another screen parks it as a notice. After the send, `SwitchWatch` judges the outcome by its
target with `judge_switch()` (`Wait` / `Done` / `Diverted` / `Stranded` / `Fail`) while the runout
dialog shows a switching state with every action disabled. The U1's rules, timings and
recovery dialogs are in `FILAMENT_BACKEND_SNAPMAKER_U1.md` § "Continuing a runout on another head".

## Dryer / Box-Heater Control

Some AMS backends include an integrated filament dryer: a heated chamber that removes moisture from hygroscopic filaments (Nylon, PA-CF, TPU, PETG, etc.) before or during a print. HelixScreen exposes a common dryer control UI across all backends that support it.

> The zone model - what a box is, how zones are discovered and folded, and which selector
> shape the user gets - has its own doc: **[FILAMENT_ENVIRONMENT_ZONES.md](FILAMENT_ENVIRONMENT_ZONES.md)**.
> This section covers the dryer half: the `DryerInfo` contract and the per-backend commands.
>
> A chamber appliance can dry too (the stock Panda Breath): it reuses `DryerInfo`, its
> `clamp_temp()` / `clamp_duration()` and the drying presets, but hangs off the chamber-heater
> backend rather than an AMS backend. See **[CHAMBER_HEATER.md § Dryer Mode](CHAMBER_HEATER.md#dryer-mode)**.

### Data Flow

```
IDryer::get_dryer_info(unit)         populates DryerInfo (ams_drying_types.h)
AmsBackend::get_environment_zones()  zones carry a DryerInfo each
        │
        ├──────────────────────────────┐
        ▼                              ▼
AmsState::sync_dryer_from_backend()  select_zone_presentation(zones)
  mirrors ONE unit's DryerInfo to      │
  the scalar dryer_* subjects          ├─ List  ──▶ AmsZoneOverviewOverlay
        │                              │             (ui_ams_zone_overview_overlay.cpp
        │                              │              + ui_xml/ams_zone_overview_overlay.xml)
        │                              │             one row per box, drill into detail
        │                              │                            │
        ▼                              ▼                            ▼
AMS panel env badges          AmsEnvironmentOverlay (Tabs / Single)
                                (ui_ams_environment_overlay.cpp
                                 + ui_xml/ams_environment_overlay.xml)
                                readouts, comfort strip, target temp,
                                duration, start/stop, queued banner
                                             │
                                             ▼
                              start_drying_request / stop_drying_gates (unit = shown zone's unit_index)
```

`DryerInfo` (declared in `include/ams_drying_types.h`, which `ams_types.h` includes) carries:

| Field | Type | Description |
|-------|------|-------------|
| `supported` | bool | Whether this backend has a dryer at all |
| `active` | bool | Dryer is currently running |
| `allows_during_print` | bool | Can the cycle run while printing |
| `current_temp_c` | float | Current chamber temperature (°C) |
| `target_temp_c` | float | Target setpoint (°C, 0 = off) |
| `duration_min` / `remaining_min` | int | Session length and countdown, minutes. `remaining_min` 0 is a time left the dryer does not report: `known_remaining_min()` reads it as -1, and every surface (status line, unit chip, home dryer widget, progress) shows no time for it |
| `fan_pct` | int | Current fan speed, 0-100 |
| `min_temp_c` / `max_temp_c` / `max_duration_min` | float / float / int | Hardware limits. The overlay clamps both the keypad and the Start command to exactly these |
| `supports_fan_control` | bool | Can fan speed be set independently |
| `supports_live_temp` / `supports_live_duration` | bool | Whether a running cycle can be retargeted without stopping. Both default false, so an unchecked backend takes the visible stop-and-restart path rather than silently dropping an adjustment |
| `supports_humidity_target` | bool | Whether a cycle can also end early once the box reads at or below a target %RH. The overlay shows its optional target field only when this is true. Blank sends no target, so the dryer's own default applies; `humidity_target(pct)` turns a field value into the target to send, or none |
| `cycle_humidity_target` | optional float | The running cycle's own target, %RH, when the backend knows it; the overlay fills the humidity field with it while the cycle runs, and an untouched value restarts nothing |
| `default_humidity_target` | optional float | The target, %RH, a start with none applies, when the backend knows it. The blank field's placeholder shows it as `NN%`, or the short `auto` key when unset. Reported only alongside `supports_humidity_target` |
| `supports_gate_selection` | bool | Whether a cycle can start and stop on a chosen subset of the dryer's gates, true only where each gate has its own heater. The overlay offers its lane chips only then |
| `supports_rotation` | bool | Whether a cycle can turn the selected spools while it dries (`DryingRequest::rotate`). Needs `supports_gate_selection` |

> **Humidity is not on `DryerInfo`.** It lives on `EnvironmentData`, carried either per unit
> (`AmsUnit::environment`) or per slot (`SlotInfo::environment`), because humidity is a
> per-enclosure reading from an environment sensor and not a property of a drying session.
> `EnvironmentZone` pairs one `EnvironmentData` with one `DryerInfo`, which is what lets a box
> report humidity with no heater behind it.

> **Per-slot drying state.** A dryer that heats gates one by one (`supports_gate_selection`)
> also reports each gate's part in the cycle as `SlotInfo::drying_state`, a
> `helix::printer::ZoneDryingState` (Idle / Queued / Active / Complete / Cancelled; the enum
> lives in `include/ams_types.h`). It is Idle on every other dryer. `AmsState` publishes it per
> slot as `ams_slot_<n>_drying` (primary backend only), the slot's drying badge binds to it,
> and the generic zone walk (`AmsBackend::get_environment_zones`) uses it as a per-slot zone's
> state instead of the unit's. Happy Hare fills it from the per-gate `drying_state` list; a
> list shorter than the gate count leaves the remaining slots Idle. The capability flags are
> per unit: ask `get_dryer_info(unit)`, never assume one unit's answer holds for another.

`AmsEnvironmentOverlay` shows a **set of zones** with one selected, not a unit. It owns its own
`ams_env_overlay_humidity_visible` subject rather than binding the unit cards'
`ams_env_ind_<i>_humidity_visible`: both the humidity readout and the Material Comfort strip gate
on it, and binding a per-unit-indicator subject would mean picking an index at XML-authoring
time, which answers for whichever unit that index names and not the box on screen. The overlay's
copy is set from the same rule the badge uses - the zone reports an environment **and** that
environment has a humidity sensor. Which unit the dryer controls act on comes from the shown
zone (`src/ui/filament/ui_ams_environment_overlay.cpp#acting_unit_index`), and a zone that cannot be
attributed to one unit refuses to start or stop rather than guessing.

### Backend Virtual Interface

The dryer is the `IDryer` capability (`include/ams_dryer.h`), reached with `backend->as<IDryer>()`. `helix::dryer_info(backend, unit)` reads a unit's state from any backend, unsupported when it has no `IDryer`. `get_environment_zones()` stays on `AmsBackend` and has a working default, since a passive sensor makes a zone with no dryer behind it. The `Default` column is what a backend gets by inheriting `IDryer` and not overriding; `get_dryer_info()`, `start_drying()` and `stop_drying()` have no default.

| Virtual | Default | Description |
|---------|---------|-------------|
| `get_dryer_info(unit)` | none | Read one unit's dryer state |
| `get_environment_zones(unit)` | Derived from `AmsUnit::environment` / `SlotInfo::environment` + `dryer_info()` | The boxes this system exposes ([FILAMENT_ENVIRONMENT_ZONES.md](FILAMENT_ENVIRONMENT_ZONES.md)) |
| `start_drying(temp, minutes, fan, unit)` | none | Begin a drying session |
| `start_drying_to_humidity(temp, minutes, humidity_pct, fan, unit)` | NOT_SUPPORTED | Begin a session that also ends at a humidity target. Only for a dryer reporting `supports_humidity_target`; with no target the overlay calls `start_drying()` |
| `stop_drying(unit)` | none | End the active session |
| `start_drying_request(request)` | `start_drying()`, or `start_drying_to_humidity()` with a target; NOT_SUPPORTED with gates or rotation | The overlay's one start call. `DryingRequest` carries temp, minutes, optional humidity target, unit, and optionally `gates` and `rotate`. Override only to take a selection |
| `stop_drying_gates(unit, gates)` | `stop_drying()` with no gates; NOT_SUPPORTED with some | Stop just those gates; the rest of the cycle keeps running |
| `update_drying(temp, minutes, fan, unit)` | NOT_SUPPORTED | Change temp/time mid-session |
| `set_keep_dry(unit, on)` | NOT_SUPPORTED | Turn a dryer's own keep-dry mode on or off |
| `get_drying_presets()` | `get_default_drying_presets()` | Return material-preset list |

A backend on the engine holds an `EngineDryer`, which answers all of these except `set_keep_dry()` through `AmsEngineBackend` (`include/ams_engine_backend.h#EngineDryer`):

- **Start** needs a started backend and a dryer on that unit. Gates, rotation or a humidity target the dryer lacks are refused, then the temperature and duration limits. ACE, MultiACE and AFC also refuse while the filament system is busy.
- **Update** sends only what a running cycle can take. Anything else answers not-supported, and the overlay stops and restarts the cycle.
- **A lost answer counts as heating.** A start Klipper refused, or that never left, leaves the dryer off; a start with no answer counts as running. A stop counts only once Klipper ran it.

### Shared Dryer Decisions

`include/dryer_request.h` holds what every dryer decides the same way. The engine asks it before it asks a backend for its command.

- `classify_dryer_request(limits, temp, minutes)` returns a verdict: accepted with the temperature and duration to send, or refused with a reason. The temperature must be a finite target above 0 within the unit's range (`dryer_temp_in_range()`; a floor of 0 is unset; a unit stating no ceiling is held to `DryerInfo`'s default one, never left unbounded) and the duration in 1..`max_duration_min`; `dryer_refusal_error()` turns a refusal into the error the overlay shows. Every backend with a dryer refuses before it sends anything: ACE, MultiACE, AFC, the QIDI box, OpenAMS (against a seven-day ceiling) and Happy Hare (its `heater_max_temp`, else `DryerInfo`'s defaults, with the default floor dropped when `heater_max_temp` sits below it; a retarget is judged too). The mock simulates and checks nothing.
- `dryer_countdown(end_epoch, now)` is the time left of a cycle with a known end. The QIDI box and Happy Hare's HelixScreen-started cycles count down with it.

### Backend Support Matrix

**Boxes** is what the backend reports to the environment-zone layer: heated (a sensor and a heater), passive (a sensor, nothing to drive), or none. A passive box still gets a card, a humidity verdict and storage advice; it just has no controls. Zone shapes are [FILAMENT_ENVIRONMENT_ZONES.md](FILAMENT_ENVIRONMENT_ZONES.md) § Backend matrix.

| Backend | Boxes | Drying | Command |
|---------|-------|--------|---------|
| ACE (Anycubic ACE Pro) | Heated, one per ACE | ✅ | `ACE_START_DRYING TEMP=<t> DURATION=<m>` / `ACE_STOP_DRYING`, naming the unit when the driver runs several |
| multiACE | Heated, one per ACE unit; none on the U1's own heads | ✅ | `ACE_DRY ACE=<n> TEMP=<t> DURATION=<m>` / `ACE_STOP_DRYING ACE=<n>` |
| OpenAMS | Heated where the unit offers a dryer, passive where it only reports climate | ✅ units with a dryer | `OAMS_DRYER_START OAMS=<n> TARGET=<t> DURATION=<seconds>` / `OAMS_DRYER_STOP OAMS=<n>`. A unit that needs its bays unloaded refuses while one is loaded |
| Happy Hare | Heated and/or passive, per box or per gate | ✅ | `MMU_HEATER DRY=1 TEMP=<t> TIMER=<mins>` / `MMU_HEATER STOP=1` (TIMER is minutes; see [Happy Hare Specifics](#happy-hare-specifics)) |
| QIDI Box | Heated, one per box | ✅ | `ENABLE_BOX_DRY BOX=<n> TEMP=<t> END_TIME=<h>` / `DISABLE_BOX_DRY BOX=<n>`; END_TIME is whole hours, rounded up. Without `box_extras`: the helper macros `HELIX_BOX_DRY BOX=<n> TEMP=<t> MINUTES=<m> END=<epoch>` / `HELIX_BOX_DRY_STOP`, and a start is refused until they are installed, since nothing else would end the heat. A stop always turns the heater off directly first |
| CFS (Creality K2) | Passive, one per box | ❌ | No drying hardware - CFS reports temperature and humidity only |
| AFC (Box Turtle / OpenAMS / ACE / Bambu AMS) | Heated, one per ACE unit and per Bambu AMS with a heater; passive where a unit only reports climate | ✅ ACE and Bambu AMS units | `AFC_ACE_DRY UNIT=<name> TEMP=<t> DURATION=<m> [ROTATE=1]` / `AFC_ACE_DRY_STOP UNIT=<name>` ([ACE](FILAMENT_BACKEND_AFC.md#ace-pro-units-afc_ace-name-afc_ace2-name)); `AFC_BAMBU_HEATER_START UNIT=<name> TEMP=<t> TIME=<m> [ROTATE=1]` / `AFC_BAMBU_HEATER_STOP UNIT=<name>` ([Bambu AMS](FILAMENT_BACKEND_AFC.md#bambu-ams-units-afc_bambuams-name)) |
| AD5X IFS | None | ❌ | Not supported |
| Snapmaker U1 (SnapSwap) | None | ❌ | Not supported |
| Tool Changer, INDX, Lane Status | None | ❌ | Not applicable |

### QIDI Box Specifics

The QIDI Box dryer uses the printer's standard `heater_generic heater_box<N>` Klipper object: the same safety system (temperature limits, watchdog) that applies to any Klipper heater. The active session timer is tracked via `box_extras.box_drying_state.box<N>` (fields `dry_state` and `end_time`). Remaining time is computed as `(end_time - now) / 60` since there is no native remaining-minutes field.

See [QIDI_BOX_HEATER.md](printer-research/QIDI_BOX_HEATER.md) for full reverse-engineering details: Klipper object schema, firmware command variants, config key spellings, and per-material drying tables.

### Happy Hare Specifics

Happy Hare's filament dryer is driven by the `MMU_HEATER` command and configured under `[mmu_machine]`. HelixScreen reads the dryer's object names from `configfile.settings` once at connect (`query_config_from_printer`, shared with the tip-method, selector-type and defaults readers), then tracks live state over the normal subscription push: **there is no polling**.

**What HelixScreen supports today:**

- **Commands.** `MMU_HEATER DRY=1 TEMP=<°C> TIMER=<minutes>` to start, `MMU_HEATER STOP=1` to stop. `TIMER` is **minutes** (float, `minval=0`), so sub-hour cycles are valid: the duration field in the overlay is a minutes field for this reason.
- **Humidity target (Happy Hare 4).** `MMU_HEATER DRY=1 TEMP=<°C> TIMER=<minutes> HUMIDITY=<%RH>` ends the cycle once the environment sensor reads at or below the target; `TIMER` still bounds it, and `STOP=1` cancels it like any cycle. `HUMIDITY` is a float with `minval=0` and no maximum; left out, Happy Hare applies its own `heater_default_dry_humidity` (25% by default), so a start with no target sends exactly the temp + time command and the cycle is still humidity-bounded, at that default. The backend reads `heater_default_dry_humidity` from the unit's `[mmu_unit_parameters <unit>]` configfile settings (Klipper reports it even when only defaulted) into `DryerInfo::default_humidity_target`, so the overlay's blank field reads e.g. `25%`, and `auto` until the config has loaded. HelixScreen offers no way to send `HUMIDITY=0` (run the full time regardless of humidity); keypad 0 clears the field back to blank. A sensor with no humidity reading makes Happy Hare ignore the target and run the full time. `get_dryer_info()` reports `supports_humidity_target` only on v4, and a duration change (stop and restart) carries the target of a cycle HelixScreen started into the new cycle. Happy Hare publishes only `drying_state` in its status (`mmu_environment_manager.get_status()`); a cycle started elsewhere has its target, length and time left from the `MMU_HEATER` console report, which the backend reads (see [FILAMENT_BACKEND_HAPPY_HARE.md](FILAMENT_BACKEND_HAPPY_HARE.md)), and a restart carries that target. Verified against [mmu_heater.py](https://github.com/moggieuk/Happy-Hare/blob/1ac0303c6f83c09f4ae8254dbebf8b4128e637c5/extras/mmu/commands/mmu_heater.py) and [mmu_environment_manager.py](https://github.com/moggieuk/Happy-Hare/blob/1ac0303c6f83c09f4ae8254dbebf8b4128e637c5/extras/mmu/unit/mmu_environment_manager.py) at Happy-Hare `main` @ 1ac0303c.
- **Box temperature.** Read from the `filament_heater` `heater_generic` object's live `temperature`.
- **Box humidity.** Happy Hare's `mmu` object deliberately does **not** republish temp/humidity (`mmu_environment_manager.get_status()` omits them by design); the client must read the environment sensor object directly. Humidity therefore comes from the **backing humidity chip**: `bme280` / `htu21d` / `sht3x` / `aht10` `<name>`, where `<name>` is the bare second token of the `environment_sensor` value (e.g. `temperature_sensor box` → `htu21d box`). Discovery subscribes these chips and requests the `humidity` field on all temperature sensors (only objects present in `objects.list` are subscribed, so this is safe for printers without them).
- **Per-unit / multi-MMU resolution.** Happy Hare has two mutually-exclusive enclosure forms: a **shared** enclosure (scalar `filament_heater` / `environment_sensor`) or **per-gate** hardware (plural `filament_heaters` / `environment_sensors`, one entry per gate, distributed across units for multi-MMU). `get_system_info()` resolves **each unit's** heater + sensor: the scalar form applies to every unit; the per-gate lists map each unit to the object at its first gate (`first_slot_global_index`). So a multi-MMU rig with distinct box sensors shows the correct temp/humidity per unit in the panel indicator and overlay.
- **Per-gate zones and state.** The per-gate `filament_heaters` / `environment_sensors` lists collapse into `EnvironmentZone`s, and the per-gate `drying_state` array folds per zone, so a box that is waiting behind another shows as Queued rather than idle. `heater_suffix_locked()` appends `GATES=` (and, on a multi-unit Happy Hare 4, `UNIT=`) to every `MMU_HEATER` command on a multi-unit rig. See [FILAMENT_ENVIRONMENT_ZONES.md](FILAMENT_ENVIRONMENT_ZONES.md) § Happy Hare specifics.

**What is NOT yet supported (boundary):**

- **Per-gate countdowns.** Happy Hare tracks one setpoint and one end-of-cycle clock, so `target_temp_c` / `duration_min` / `remaining_min` are the same on every zone. A chosen subset of gates can be dried on Happy Hare 4 per-gate heaters (`GATES=`, `ROTATE=1`; see [FILAMENT_ENVIRONMENT_ZONES.md](FILAMENT_ENVIRONMENT_ZONES.md) § Happy Hare specifics), but with every lane chip selected, the default, the start is the whole-unit command above. Verified against [mmu_heater.py](https://github.com/moggieuk/Happy-Hare/blob/ee30acdd/extras/mmu/commands/mmu_heater.py) at Happy-Hare `main` @ ee30acdd; untested on hardware.

> Note: the per-gate paths are unit-tested against synthetic status frames (scalar + 2-unit per-gate) and unverified on real hardware - we own no EMU rig. The QIDI Box (the common Happy-Hare-on-a-box case) is a single shared sensor.

### Standalone dryers, keep-dry, faults and offline

`DryerInfo` carries what a dryer outside the filament system needs (a zone host, see
[FILAMENT_ENVIRONMENT_ZONES.md](FILAMENT_ENVIRONMENT_ZONES.md) § Zone hosts and standalone dryers):

- `min_duration_min`: the shortest cycle accepted; `clamp_duration()` rounds up to at least it.
- `supports_keep_dry` / `keep_dry` / `keep_dry_off_stops_cycle`: a dryer that starts cycles on
  its own when the box passes a humidity limit. `IDryer::set_keep_dry(unit, on)` toggles it, and a
  surface asks before turning it off while a cycle runs when `keep_dry_off_stops_cycle`.
- `offline` and `faults` (`HeaterFault`, shared with the chamber heater): `start_blocked()` is
  true while offline or while an over-temperature or sensor fault is reported. Other kinds
  (`CommsLoss`, `Other`) show but do not block a start.

### Adding Dryer Support to a New Backend

Hold an `EngineDryer` (`include/ams_engine_backend.h`) and return it from `capability()` for `IDryer`. Write `dryer_locked()`, the dryer as the firmware reports it, and `dryer_start_gcode_locked()` / `dryer_stop_gcode_locked()`; the engine keeps the limits, counts the cycle and settles it once Klipper answers. Call `watch_dryer_locked()` with every frame's reading.

`get_environment_zones()` stays on `AmsBackend`. Its working default derives zones from `AmsUnit::environment` / `SlotInfo::environment` plus `dryer_info()`, so most backends never override it - publishing an `EnvironmentData` is enough to get a box on screen, with or without a heater behind it. [FILAMENT_ENVIRONMENT_ZONES.md](FILAMENT_ENVIRONMENT_ZONES.md) § "Adding environment support to a new backend" has the full recipe and says when an override is actually needed.

Dryer status flows into `AmsState::sync_dryer_from_backend()` the same way slot state does: no additional wiring is required in `AmsState`.

---

## Context Menu Actions

The `AmsContextMenu` (`ui_ams_context_menu.h`) is actions only, so it never scrolls: with
plugin items it goes side by side, and where even that is wider than the screen the groups
that do not fit wrap under the others (`ContextMenu::decide_column_flow()`).
`AmsContextMenu::decide_slot_ops()` decides the load, unload, eject and recover buttons.

| Action | Description | Availability |
|--------|-------------|------------|
| **Load** | Load filament from this slot | The slot has filament, is not at the toolhead, and the backend can load it. A refusal shows its reason under the button |
| **Load and Measure** | Load, measuring as it goes | `supports_measured_load` (INDX) |
| **Unload** | Unload filament from the extruder | The lane is loaded. On a lane parked short of the toolhead the same button reads **Eject** or **Recover** (next rows) |
| **Eject** | Move the lane's filament back to the spool | `supports_lane_eject()`: AFC, Happy Hare, AD5X IFS, and the QIDI Box where its firmware allows the move. A backend that cannot says why instead (`eject_unavailable_reason()`). It stands beside Unload on a loaded lane where `ejects_loaded_lane()` |
| **Recover** | Pull a stranded strand back | `ILaneRecovery::can_recover_lane_position()`, or a force eject on a lane that reads empty |
| **Purge**, **Enable/Disable Bypass** | Purge the external spool, switch bypass | The external spool's menu only |
| **Calibrate PA** | Pressure advance for this lane's filament | Where the printer can run it |
| **Check Slot** | Check this gate's sensor | `supports_gate_check()`; grayed while the system is busy |
| **Preload** | Park the lane's filament ready for a later load | `supports_lane_preload()` |
| **Feed Filament** | Jog a hand-fed strand to the lane's sensor | `ILaneMove::lane_hand_feedable()` (AFC) |
| **Clear Error** | Clear a fault latched on the lane | `ILaneFaults::has_clearable_fault()` (AFC) |
| **Mark Available** | Tell the firmware a gate it marked empty has filament | `IGateSelector::gate_marked_empty()` (Happy Hare) |
| **Pick up** / **Park** | Mount this tool, or dock it | Tool changers |
| **Edit Spool** | Open the spool editor on the lane's summary or empty page; its Lane Settings page holds the lane's Assigned Tool, Runout Backup and pressure advance | Grayed until the lane records have been read (`ams_lane_records_ready`) |
| **Select Spool** / **Scan QR Code** / **Scan Spool Tag** | Open the spool editor on its spool list (**My Spools**), or scan a label or tag, to put a spool in this slot | Select with a spool source (Spoolman or the local spool registry); QR with Spoolman; the tag with a tag reader: the lane's own where the backend has one (`IRfidScan`), else the printer's (`spool_tags_available`) |
| **Remove** | Clear the slot's assignment | When the slot carries one. Grayed, with the reason, while a print draws from the lane or the backend refuses (`clear_spool_refusal()`) |

Moving the selector to a gate is the selector menu's (`ams_selector_menu.xml`), not this one's.

## Lane Settings in the Spool Editor

A pick on the editor's Lane Settings page is staged and written by Save (§ "The lane spool
editor"). Its Assigned Tool dropdown is populated from `backend->get_tool_mapping()`.

The backup dropdown is populated from `backend->get_endless_spool_config()`, which is a
*group* relation, projected to this slot's single successor with
`helix::printer::endless_spool_backup_for()` (see [Endless Spool](#endless-spool-shared-model)). Its row visibility is the pure
predicate `helix::ui::lane_settings::show_backup_row(caps, cfg, slot)`:

- Not `available()` - hidden.
- `editable()` - shown, because there is something to write even before anything is set.
- Read-only **and** there is a relation to display - shown, but the dropdown gets
  `LV_STATE_DISABLED`.
- Read-only with no relation - hidden. This is the stock CFS and AD5X IFS case: the firmware
  picks the backup and publishes no mapping, so a visible dropdown could only ever read "None".
  The CFS fork dialect does publish one (`box.runout.chain`), so with swapping on and a bay
  loaded its row shows `loaded slot -> chain[0]`, disabled (#1464).

Backup options are tagged from `AmsBackend::endless_spool_backup_eligibility()`, so a backend
that tightens the rule (AD5X IFS) tightens the label too. The verdict is tri-state and the two
non-empty answers are tagged differently, because they mean different things to the user:

| Verdict | Suffix | Selectable? |
|---------|--------|-------------|
| `Eligible` | none | yes |
| `GradeDiffers` | `(different grade)` | **yes** - same polymer, filled variant; it will print |
| `Incompatible` | `(incompatible)` | no - `lane_settings::backup_refused()` bounces it with a toast |

`GradeDiffers` is the only verdict where the label and the refusal deliberately disagree, and
it is why the enum exists: refusing a PLA-CF backup for a PLA lane would leave a print dead at
a runout with a usable spool one lane over, while waving it through silently hides that the
swap brings an abrasive, slower filament mid-print with nobody watching.

---

## Device Operations Overlay

The `AmsDeviceOperationsOverlay` (`ui_ams_device_operations_overlay.h`) consolidates device-specific controls:

### Fixed Actions (all backends)

| Action | G-code (varies by backend) | Description |
|--------|---------------------------|-------------|
| Home | `MMU_HOME` / `AFC_RESET` | `reset()`; grayed unless `reset_available()` (label follows `IGateSelector::reset_button_label()`, else `Reset`; AFC sends `AFC_RESET`, not `AFC_HOME`) |
| Recover | `MMU_RECOVER` / `AFC_RESET` | Attempt error recovery; grayed unless `recover_available()`. A backend answering `supports_recover_with_state()` opens `AmsRecoverStateModal` instead, which sends the user's asserted slot and loaded state through `recover_with_state()` |
| Abort | `cancel()` | Cancel current operation; with none in flight it sends nothing. Grayed while there is nothing it could reach (`ams_cancel_reach()`), and while a script of ours runs, which Klipper cannot interrupt. On the AD5X IFS it stays offered during our own load, waits behind the running script, and frees the screen at once |
| Bypass Toggle | `enable_bypass()` / `disable_bypass()` | Toggle bypass mode. Hidden with no bypass; a read-only line where a hardware sensor sets it |

### Statistics and maintenance counters

A backend that keeps lifetime statistics answers `as<IAmsStatistics>()` (`include/ams_statistics_source.h`) with an `AmsStatistics` (`include/ams_statistics.h`): swap totals, average seconds per swap phase, per-lane health and maintenance counters with an optional limit. `include/ams_statistics_view.h` decides what each screen shows from it, so the counter pill, the Statistics screen and the toast agree.

`HELIX_HAS_AMS_STATISTICS` (on by default, 0 on the K-Touch firmware) compiles all of it out: the screen, the toast, the readers and the view, the backends' `IAmsStatistics`, Happy Hare's `save_variables` subscription and AFC's `afc_stats` fetch. The Statistics row's subjects stay, at 0, so the row stays hidden. The pause countdown below does not depend on it.

- **Device Operations** shows a **Statistics** row while `ams_device_ops_has_statistics` is 1, with a danger pill ("1 over limit") from `ams_device_ops_counters_over` / `ams_device_ops_counters_over_text` (`AmsDeviceOperationsOverlay::update_statistics_row`). The row's pill is `setting_action_row`'s `badge` / `badge_count` props.
- **The Statistics screen** (`AmsStatisticsOverlay`, `ui_xml/ams_statistics_overlay.xml`) lists service counters (`ams_counter_row`: value pill colored by `classify_counter()`, **Reset** behind a confirm), totals, average swap time and loading health. A group the system keeps nothing for is hidden; the rows rebuild only when their text changes.
- **The over-limit toast** fires once, when a counter crosses its limit while watched (`counters_newly_over()`). A counter already over when the backend appears (connect, reload, printer switch: a new `backend_generation()`) raises none.
- `src/ui/filament/ui_ams_statistics_watch.cpp` raises the toast, and asks a new backend to fetch its statistics.

Happy Hare fills it from `save_variables` ([FILAMENT_BACKEND_HAPPY_HARE.md](FILAMENT_BACKEND_HAPPY_HARE.md#moonraker-variables)), AFC from its `afc_stats` database namespace, fetched on request ([FILAMENT_BACKEND_AFC.md](FILAMENT_BACKEND_AFC.md#data-sources)). A counter carries a `scope` when the system keeps one per part (AFC: one blade per extruder).

### Pause deadlines

A backend whose firmware publishes when a pause ends things answers `as<IPauseDeadlines>()` with a `PauseCountdown`: seconds until the paused heater goes off and until Klipper's idle timeout. The deadlines are reactor time; `AmsSubscriptionBackend` feeds every frame's eventtime to one `ReactorClock` (`include/reactor_clock.h`), which takes the smallest arrival-minus-eventtime offset seen (arrival is stamped on the WebSocket thread, so a slow main thread does not age a frame) and rebases when eventtime runs backwards or the offset drifts by more than 10 s. `ams_pause_countdown` ("Heater off in 9:59", then "Idle timeout in 19:59:59"; `src/ui/filament/ui_ams_pause_countdown.cpp`) ticks once a second only while a deadline exists, and shows in the recovery fault dialog, the loading error modal and the paused print card. Happy Hare 4.3 is the only source today.

### Unit Type

A **Unit Type** card picks the drawing a unit is shown as, for setups whose backend reports
nothing that identifies the hardware (`docs/devel/UNIT_ART.md` § "The live tray" has the
resolver input). It holds two `setting_row`s with dropdowns bound by `bind_options`: **Unit**
(`ams_unit_type_units` / `ams_unit_type_unit`, hidden unless `ams_unit_type_many_units`),
which opens on the unit whose own number is `AmsState::viewed_unit()`, else the first, and **Unit Type**
(`ams_unit_type_options` / `ams_unit_type_selected`), built by `helix::ui::unit_type_menu()`
(`include/ams_unit_type_menu.h`): Automatic, then `tray::unit_shell_choices()` for the unit.
The overlay keeps the identities it listed and the menu it built, and resolves a tap against
them, so a unit arriving or moving while a dropdown is open cannot redirect the pick. The card hides (`ams_unit_type_available`) when no unit has a drawing to pick,
as on the firmware build, which carries no unit art. A pick saves through
`SettingsManager::set_ams_unit_drawing()` and bumps `slots_version`: the overview redraws
its tiles, and `AmsPanel` and the overview's unit page lay their slots out again when
`unit_art_effective_picks()` differs from the picks they laid out (checked on every bump and
when `AmsPanel` opens). Nothing on the backend side reads the pick.

### The Bypass Toggle row: one shared policy for every surface

The table's last row names the backend calls, not the UI path. Every surface that flips bypass
routes through one shared policy object, `BypassToggleController`
(`src/ui/filament/ui_bypass_toggle_controller.cpp`): the AMS sidebar's toggle (`include/ui_ams_sidebar.h#bypass_toggle_`), the home-panel
Bypass tile (`src/ui/panel_widgets/bypass_widget.h#toggle_`), this overlay's own switch
(`include/ui_ams_device_operations_overlay.h`), the external spool's menu
(`include/ui_external_spool_menu.h`) and the unclaimed-filament prompt below. Each owns an
instance. `toggle()` runs every guard before touching the backend:

- **Print guard**: "Bypass cannot be changed while printing". Asked of the
  print lifecycle via `job_holds_machine()`, not `print_stats.state`: Preparing and Paused
  count too, because filament is already staged mid-path and a pre-start block may be
  homing.
- **Hardware-sensor refusal**: `has_hardware_bypass_sensor` means the sensor sets bypass;
  a tap says "Bypass controlled by sensor".
- **One change at a time**: a tap while a change is still under way says "Bypass is still
  changing".
- **Unload-first chaining**: enabling while a lane is loaded, or while the head still holds
  filament (`load_unloads_toolhead_now()`), on a backend that allows implicit chaining, first
  unloads the active lane and observes `ams_data_revision`. `poll_pending_engage()` sends
  `enable_bypass()` once the backend is idle and the lane and head read clear. An ERROR ends the
  chain without enabling, and so does `kPendingChainMs` of idle with the lane still loaded.

Both switch surfaces (this one and the sidebar's) additionally re-publish
`ams_bypass_active` after `toggle()` returns. A `ui_switch` flips its own CHECKED state
*before* the handler runs, so a refusal leaves the widget claiming a state the backend
never entered, and `lv_subject_set_int()` does not notify when the value is unchanged,
which is exactly the refusal case, hence the explicit `lv_subject_notify()`. Both also bind
`disabled` to `job_holds_machine`, matching the home tile: the binding dims them, the
controller refuses regardless (`helix-screen ctl click` reaches a disabled widget's handler,
and so does a stale tap mid-transition). The switch's checked state follows the live
`ams_bypass_active` subject rather than an overlay-local snapshot, so an enable that
completes asynchronously behind the unload chain shows up when the backend actually gets
there instead of when the gcode was queued.

### Filament at the toolhead that no lane claims

A filament system can see filament at its toolhead sensor while no lane is loaded
and bypass is off: a spool fed by hand before the system was installed, or one
left when bypass was switched off. HelixScreen asks once, in
`UnclaimedToolheadModal` (`src/ui/filament/ui_unclaimed_toolhead_modal.cpp`):
"Filament is in the toolhead, but no lane is loaded", with **Use as bypass** (the
shared `BypassToggleController` engage, so the external spool then feeds),
**Unload** (the toolhead unload, `execute_filament_unload()` on the active head)
and **Not now**, which holds the cancel slot that ESC and the backdrop reach.
Unload shows only where `AmsBackend::can_clear_unaccounted_toolhead()`, the
answer the pre-print warning's advice reads, says the backend clears filament no
lane claims. It asks the lane question first where the backend has one
(`ask_lane_then_unload()`, AD5X IFS), then unloads
`unaccounted_toolhead_clear_slot()`: the bypass slot on CFS, whose lane-free clear
is `bypass_unload_gcode()`. Fork and an unverified flat CFS answer false. AFC's
`TOOL_UNLOAD` does nothing with no lane current, so there the prompt offers Use
as bypass and Not now, with a line to pull the filament out by hand.
Both actions re-check the state at tap time (`AmsState::unclaimed_toolhead_now()`)
and do nothing once it no longer holds.

The inputs are generic: `AmsBackend::toolhead_filament_unaccounted()`,
`is_bypass_active()`, `get_current_action()`, and `supports_bypass &&
!has_hardware_bypass_sensor` (a bypass the hardware sets itself is never asked
about). `AmsState::sync_unclaimed_toolhead()` feeds them to
`ams::UnclaimedToolheadPromptGate` (`include/ams_unclaimed_toolhead.h`) after
every sync. The gate opens the prompt once per occurrence
(`UiRequestKind::OfferUnclaimedToolheadAsBypass`) and closes one still open when
a settled, idle look finds the state cleared (`DismissUnclaimedToolheadPrompt`).
It never asks during a print, nor while the backend is busy: a load trips the
toolhead sensor before the backend names the lane, so a busy look neither opens
nor re-arms the prompt. It waits until the primary backend has read its lane
records and a 15-second startup grace has passed, and a gate reset never stacks a
second prompt over an open one. Every close calls
`AmsState::unclaimed_toolhead_prompt_closed()`. On AFC, unaccounted means a
toolhead sensor up, no current load or `lane_loaded`, no lane `tool_loaded`, and
bypass off.

### Bypass visibility and the force override

Two pure predicates decide whether any bypass UI exists. Neither may be re-derived locally:

| Predicate | Header | Rule |
|-----------|--------|------|
| `bypass_available(supports_bypass, force_override, overridable)` | `ams_bypass_policy.h` | `supports_bypass \|\| (force_override && overridable)` - folds the user's override into the firmware's report, on a kind of system that can bypass at all |
| `bypass_node_visible(supports_bypass, bypass_active, bypass_is_virtual, always_show)` | `ui_bypass_spool_widget.h` | Additionally hides a *virtual* bypass sensor (`AmsBackend::bypass_is_virtual()`, AFC) while disengaged (#1229) unless `always_show` |

`bypass_available_for(const AmsSystemInfo&)` and `bypass_node_visible_for(const AmsBackend*)` gather the live
inputs from `SettingsManager` and the backend; the render sites call the `_for` variants. The
firmware's own `supports_bypass` is never overwritten, so switching the override off restores
reality without a re-parse.

Settings keys (per-printer, under `df() + "ams/"`): `force_bypass_controls`,
`always_show_bypass_spool`. The **Enable Bypass Controls** row in `ams_device_operations.xml`
binds `hidden` to `ams_device_ops_bypass_override_offered == 0` (`bypass_override_offered()`), so
it hides on hardware that already reports a bypass, on a printer with no filament system, and on a
kind of system that can never bypass (`AmsTypeTraits::bypass_overridable`: the U1, tool changers,
the QIDI Box, OpenAMS, INDX and lane_status). Flipping it calls `AmsState::sync_from_backend()` +
`update_from_backend()` because both gating subjects are recomputed from the backend, not from
the setting, and neither moves on its own.

Where the override lands, by backend:

| Backend | `supports_bypass` | Override row shown | `enable_bypass()` with override on |
|---------|-------------------|--------------------|------------------------------------|
| AFC | `afc_defaults` caps, default `true` | no | Consults `bypass_available_for()` |
| AD5X IFS | `true` on stock zMod (direct feed) and the lessWaste/bambufy plugins (`external`); `false` on the Forge-X module (`src/printer/ams_backend_ad5x_ifs.cpp#firmware_switches_bypass_locked`) | Forge-X only | Forge-X: a local flag only, nothing is sent. Every mode refuses while filament is loaded and during a print |
| Happy Hare | Runtime from `[mmu_machine] has_bypass`; `false` until first status | Only when `has_bypass: 0` | Consults `bypass_available_for()`; `MMU_SELECT_BYPASS` runs |
| CFS | Converges on first full box frame: true (Fork: + payload `external` entry) | no | Consults `bypass_available_for()`: real `T<external>` on Fork, sensor-derived declaration on stock |
| ACE | `true` once the rig publishes `ace_pro_enabled` and has both bypass macros (`src/printer/ams_backend_ace.cpp#set_bypass_macros`) | where it is `false` | Runs the macro; refused where there is none |
| Snapmaker | Hardcoded `false` (`src/printer/ams_backend_snapmaker.cpp#AmsEngineBackend`) | no | `not_supported` |
| Tool Changer, INDX | Hardcoded `false` (`src/printer/ams_backend_toolchanger.cpp#AmsBackendToolChanger`) | no | `not_supported` |
| QIDI Box | Hardcoded `false` (`src/printer/ams_backend_qidi.cpp#AmsBackendQidi`) | no | `not_supported` |
| OpenAMS, Lane Status | `false` | no | `not_supported` |

Happy Hare is the one backend where the override changes machine behavior rather than only the
UI: `cmd_MMU_SELECT_BYPASS` never checks `has_bypass`, it deselects the gear steppers and
reports gate -2 either way, while `has_bypass` defaults to `0` for `mmu_vendor: Other` (a QIDI
Box driven through Happy Hare reports exactly that) and is ANDed with the calibrated bypass
offset on type-A selectors.

### Bypass suppresses the pre-print filament gates

An engaged bypass feeds the extruder without passing through any slot, and
`AmsState::collect_available_slots()` deliberately does not emit one for it. Anything reasoning
over that vector therefore concludes that every tool in the file is unfed. Two gates sit on the
same Print tap, and without a bypass input a bypass print would be blocked by
`"T<n> has no filament loaded: this print will run out."` and then, once past it, by the
`"Color Mismatch"` dialog. Each skips its slot checks while bypass is engaged:

| Gate | Where | Input |
|------|-------|-------|
| Pre-flight empty-slot block | `PreflightValidator::validate()`, `bypass_active` parameter | `file_preflight()` (`src/printer/print_start_inputs.cpp`) |
| Unresolved-tool / color-mismatch dialog | `unresolved_tools_in()` (`src/printer/print_start_checks.cpp`), `PrintStartContext::any_bypass_active` | `PrintStartController::gather_print_start_context()` |

Both take the flag as an input (a **required** parameter, or a context field) rather than
reading `AmsState` themselves, so they stay pure and unit-testable.

The input is `AmsState::any_bypass_active()`, which polls every backend's `is_bypass_active()`.
Two things it is deliberately **not**:

- **Not `AmsSystemInfo::current_slot == -2`.** The AFC backend sets that at
  `src/printer/ams_backend_afc_status.cpp#apply_afc_state` while parsing `bypass_state`, but later writes in the same
  file can overwrite it, including the mount-state derivation from #1229, which is
  intentionally unguarded so it cannot re-latch. `is_bypass_active()` returns the firmware's own
  report and is stable.
- **Not the `ams_bypass_active` subject**, which is derived from that same `current_slot == -2`
  and inherits the problem.

Engaging bypass moves no slot, so the per-slot delta scan never bumps `slots_version`, and
`slots_version` is the only thing that re-runs the detail view's cached pre-flight result.
`sync_from_backend()` therefore bumps it on the `any_bypass_active()` edge (both directions), or
engaging bypass with a file already open would leave the stale block in place.

Only the backends whose `is_bypass_active()` can return `true` reach any of this. The kinds of
system that can never bypass (`bypass_overridable` false) show no bypass node, no toggle and no
override row.

> **Adding a backend:** if the override is meant to engage a command the firmware can actually
> run, guard the bypass plan with `bypass_available_for(system_info_)` rather
> than `system_info_.supports_bypass` directly - that is what AFC and Happy Hare do.
> Where no command exists at all, set `bypass_overridable` false in `kAmsTypeTraits`.

**Where the at-tap chain lives.** The dialog half of the table above is the print-start
gate pipeline: `PrintStartController::run_gates_from()` iterates
`default_print_start_gates()` (`include/print_start_checks.h`): pure gates over a single
`gather_print_start_context()` snapshot, in order. The file's own questions come first: a
command this printer treats as an emergency stop (`printer_stopping_command`), then whether the
file fits the printer at all (`fit_check`: travel, heater limits, tools, nozzle and model;
`include/fit_check.h`, documented with the HelixPrint plugin's `fit_check_blocks_autostart`),
then whether it was sliced for another build plate with other bed temperatures (`build_plate`),
then whether the file's materials can share one print (`mixed_temperature_materials`, below).
The filament gates follow:

1. `insufficient_spool_weight`: spoolman remaining weight vs. the file's need; its lane-fed
   twin `insufficient_lane_weight` follows it
2. `bypass_engaged_lane_print`: bypass engaged **and** the file uses more than one tool;
   a single-tool bypass print is the legitimate bypass use and stays silent. "Single-tool"
   is the gcode-scan's used-tool count, not the filament palette size: slicers emit a
   full-profile palette (e.g. `PLA;ASA-GF;ASA-GF;PLA`) even for a file extruding from one
   tool, which made the palette-count form of this gate nag every such file (K2 CFS case).
   How that scan runs: the footer-read fast path and the persistent tools-used cache -
   is covered in `architecture/16-gcode-pipeline.md`
3. `unaccounted_toolhead_filament`: filament in the toolhead that no lane accounts for
4. `required_filament_present`: the empty-lane / runout dialog (at-tap sibling of the
   pre-flight block above); a single-tool bypass print skips lane truth entirely: its
   mapped lanes describe filament that is not being printed with. `shared_lane_remap` follows it
   and blocks a mapping that puts two tools on one toolhead where the printer gives each toolhead
   one tool number
5. `unresolved_tools`: the color-mismatch dialog above
6. `material_compatibility`: file material vs. loaded spool, in two passes. First
   `FilamentMapper::materials_match()` decides whether the **polymer** is right; anything it
   rejects is a material mismatch and shows the "Material Mismatch" dialog. What it accepts
   then goes to `filament::grades_match()`, which decides whether the **grade** is right, and
   a difference there shows the separate "Filament Grade Mismatch" dialog
   (`MaterialMismatchDetail::grade_only`). Under an engaged bypass on a single-tool file both
   passes run against the **external spool** rather than the mapped lanes.

   The grade axis is whether the filament carries solid particles, not what the marketing
   calls it. `kVariantAffixes[]` in `src/printer/filament_variants.cpp` carries a `filled`
   column: CF, GF, AERO, LW, Wood, Marble, Metal and Glow are filled (abrasive and/or
   flow-altering); Silk, Matte, HS, HF, HT and Creality's CR prefix are not. A trailing `+` is
   unfilled too, by a rule of its own. So a file sliced ASA-GF against a
   loaded ASA spool warns, PLA against PLA+ does not. The dialog wording is directional -
   filled filament on an unfilled profile names the hardened-nozzle risk, the reverse only
   notes it will run slower and hotter than needed. Both are click-through warnings, and
   neither changes what the mapper ROUTES: `materials_match()` still treats the two grades as
   interchangeable when picking a lane
7. `filament_fault`: "Print anyway?" while the filament system reports an error now.
   Asked fresh at the tap through `AmsState::standing_fault_summary()`: the backend's
   `current_error()` (told by `fault_cause()`), else its `live_fault_text()` (the U1's feeder
   reports; `current_error()` there would take over the AMS panel's Retry dialog). The ERROR
   action is never read: it can outlast the fault. Nothing is
   remembered, and a fault that clears while the dialog is open changes nothing: Print Anyway
   starts. A backend with neither (Happy Hare) is never asked. It stands down when
   `required_filament_present` found an empty lane, which already asked. Only a start from this
   screen runs the gates: Moonraker, a slicer and the queue running on its own never do.

#### The mixed-temperature materials gate

`mixed_temperature_materials` warns before a print whose materials cannot share one machine:
a high-temperature material printed beside one that softens at the conditions it needs. It is
generic: no printer, firmware or backend name appears in it.

```cpp
// include/print_start_checks.h
[[nodiscard]] bool materials_conflict_in_temperature(std::string_view a, std::string_view b);
struct MixedTemperatureMaterials { std::string cooler; std::string hotter; };
std::optional<MixedTemperatureMaterials> mixed_temperature_materials_in(const PrintStartContext& ctx);
```

- **The rule** (`src/printer/print_start_checks.cpp#materials_conflict_in_temperature`): two
  materials conflict when the hotter one (higher `MaterialInfo::nozzle_recommended()`) needs a
  heated chamber (`MaterialInfo::needs_enclosure()`) and their nozzle ranges are disjoint
  (`cooler.nozzle_max < hotter.nozzle_min`). The chamber term is the multi-nozzle risk and keeps
  open-frame pairs (PLA + PETG, PLA + TPU, PLA + PVA) quiet; the disjoint-range term is the
  single-nozzle risk and keeps overlapping pairs (PETG + ABS, ABS + PC) quiet. There is no tunable
  constant: the filament database's ranges are the threshold, so a material edited in the user
  overlay moves its own verdicts. A single nozzle-gap constant cannot fit the database: PLA + PETG
  and PLA+ + ABS have the same 40°C gap between recommended temperatures and need opposite answers.
- **Resolution**: `filament::find_material()` (aliases included), else
  `find_material(filament::extract_base_material(name))`, so "PLA SnapSpeed" reads as PLA. A name
  that resolves to nothing never conflicts.
- **Which materials**: `materials_in_print(ctx)` (shared with the door-open gate): only tools the file extrudes from, `ctx.tools_used` from the G-code scan,
  else `FileMetadata::filament_weights > 0`. With neither, nothing is reported: a slicer palette
  lists every profile tool, used or not (`print_lane_requirement()` explains the same trap). A
  tool's material is the mapping card's `GcodeToolInfo::material`, else the palette entry.
- **The message** picks its wording from `PrintStartContext::multiple_toolheads`, filled from
  `ToolState::has_multiple_toolheads()`: separate nozzles share the bed and chamber, one nozzle
  runs both materials through the same hotend. Lanes feeding one hotend count as one toolhead.
- **Tests**: `[mixed-temp]` in `tests/unit/test_print_start_gates.cpp` pins the verdict for each
  material pair, base-polymer resolution, the used-tool rule, the cooler-first ordering and both
  message variants.

A printer whose toolhead topology is not reflected in `ToolState` gets the single-nozzle wording;
fixing that belongs in the backend that publishes the topology, not in this gate.

The two bypass suppressions this section describes are entries in that list: gate 4
(`required_filament_present`) and gate 5 (`unresolved_tools`, whose `unresolved_tools_in()`
keeps the `ctx.any_bypass_active` early-out). A gate that warns shows one dialog, and "Start
Anyway" resumes at the next entry.

Gate 2 is the multi-color bypass case: firmware (AFC's
`_check_bypass`, verified) refuses a lane load while bypass filament sits in the toolhead,
so a multi-color file with bypass engaged gets the "Bypass Is Active" warning instead of a
firmware error mid-print.

Gate 3 asks every backend the `toolhead_filament_unaccounted()` capability question. The
`AmsBackend` default returns `nullopt`, cannot determine, and the gate stays silent rather
than guess. AFC, Happy Hare, CFS, and AD5X IFS override it with verified signals; the AD5X
override trusts the extruder switch pair (`head_switch_seen_` / `head_switch_present_`) and
never `head_filament_` alone, which is conflated with the motion sensor and reads false on a
loaded-but-idle lane (see the warning in `include/ams_backend_ad5x_ifs.h`). With no bypass
engaged, any backend answering `true` produces the "Filament In The Toolhead" warning -
pull the stray filament or confirm to start anyway. Drive the scenario against the mock
with `HELIX_MOCK_AMS_STATE=unaccounted` under `--test`.

#### The door-open gate

`door_open` (`src/printer/print_start_checks.cpp#gate_door_open`) comes after every question about
the file and the filament, since a door closes in a second. Only `outer_wall_speed` (a wall speed
in a measured ripple band) and `timelapse_frames` (a layer-mode timelapse the file never triggers)
follow it. It
reads two context fields that `PrintStartController::gather_print_start_context()` fills from
`helix::sensors::InputSensorManager`:

```cpp
bool door_check_enabled = false;     // InputSensorManager::door_check_enabled()
std::vector<std::string> open_doors; // InputSensorManager::open_doors()
```

An open door only matters to a material that needs a warm enclosure; PLA and PETG want the
air. The decision is one pure function, shared with the mid-print warning:

```cpp
// include/print_start_checks.h
std::vector<std::string> materials_in_print(const PrintStartContext& ctx);
std::optional<std::string> enclosure_material_in(const std::vector<std::string>& materials);
std::optional<std::string> door_warning_material(bool door_check_enabled, bool any_door_open,
                                                 const std::vector<std::string>& materials);
```

`materials_in_print()` is the same used-tool rule the mixed-temperature gate reads.
`enclosure_material_in()` resolves each name like that gate does (base polymer fallback) and
returns the one with the highest `MaterialInfo::chamber_temp_c` among those that
`needs_enclosure()`; a name that resolves to nothing needs no enclosure. The gate passes when the
check is off, every door is closed, the print has no file facts, or no material needs an
enclosure. Otherwise it warns "Door Open", naming every open door and that material, with "Start
Anyway"; one door and several doors are separate translated strings, and the names join through
the translated "{}, {}" and "{} and {}" patterns.

Which inputs are doors, how a door reads open, and the check's default (on exactly when the
printer has a Door input) are the input manager's: see "On/off Inputs" in
`SENSOR_MANAGEMENT.md`. The gate names no printer. Tests: `[print-start][gate-pipeline][door]`
in `tests/unit/test_print_start_gates.cpp` (PLA, PETG, unknown and no-file-facts pass; ABS and
PLA + ASA warn; the warmest material is named). Drive it under `--test` with
`HELIX_MOCK_DOOR_OPEN=1` on the `creator5` / `creator5_zmod` personas, or any persona with
`HELIX_MOCK_OBJECTS="gcode_button door"`, and an ABS or ASA file.

### A backend that presents no filament system

A backend can exist and still present nothing to the user: a CFS-ready K2 with no box on the
bus runs `AmsBackendCfs` for the external spool alone
(`FILAMENT_BACKEND_CFS.md` § No CFS on the bus). Its bypass is always active, so every
"bypass engaged" rule above would read it as an AMS user who switched to the external spool,
and every "a backend exists" rule would show AMS UI for hardware that is not there.

The question is `AmsSystemInfo::presents_filament_system()`; `AmsState::is_available()` asks it
of the primary backend. Ask it, not `get_backend() != nullptr` or
`get_type() != AmsType::NONE`, whenever the answer decides what the user sees or is told:

| Surface | What reads it |
|---------|---------------|
| Type, slot count, bypass toggle, device ops | `AmsState::sync_system_subjects()` / `sync_from_backend()` / `sync_bypass()` |
| Bypass gate before a print | `gate_bypass_engaged_lane_print()` on `ams_available` |
| No-filament gate | `gate_required_filament_present()`: the sensor path, through `ams_manages_filament` |
| Too many tools | `current_fit_machine()` passes `is_available()` |
| First-run wizard and expected hardware | `WizardAmsIdentifyStep::should_skip()` |
| Tour | `tour::hardware_has_ams()` |
| Printer image variant | `src/content/printer_image_manager.cpp#detected_hardware_facts` |
| Printer manager chips | `src/ui/printers/printer_manager_chips.cpp#gather_capability_chip_facts` |

A sensor a backend claims by name is the printer's own once that backend reports its
hardware absent: `AmsState::filament_hardware_absent()` (the primary backend's
`external_spool_only`) feeds `PrinterHardware::is_ams_sensor()`. It is false until the
backend has reported, so no claim lapses in the window before the first status frame.

Load and Unload are the exception: they still route through the backend, because it owns the
external-spool scripts.

### Bypass companions: runout arming and the external lane

Two cross-cutting behaviors go with the bypass, each in its own abstraction layer: the
`any_bypass_active()` edge in `AmsState::sync_from_backend()` arms runout sensors, and each write
of the external spool publishes its lane record. AmsState only notifies; no backend class below
`AmsSubscriptionBackend` implements either one.

**Runout arming** (`FilamentSensorManager::on_bypass_active_changed`): filament fed through
the bypass passes no backend lane, so mid-print runout protection falls to the toolhead
sensor alone, and on firmwares that leave that sensor disabled outside their own filament
system (Creality's macros toggle it around every CFS operation; the K2 sits at
`enabled: false` between sequences), a bypass print would run with no protection at all.
Engaging bypass arms every RUNOUT-role sensor the firmware holds disabled
(`SET_FILAMENT_SENSOR SENSOR=<name> ENABLE=1`, bare name, same form the vendor macros use);
disengaging restores exactly what we armed. That is the feature, not a conflict with the
#1714 rule: on these firmwares the sensor is disabled *because* no filament-system sequence
is running, and a bypass print is exactly the window where protection must come back.
Firmware reports of a sensor being disabled behind our back (vendor macro ran mid-bypass)
drop it from the armed set, so the restore never sends a command for state we no longer
own. The user's monitoring switches (master enable, per-sensor enable) gate the arming,
which is a temporary firmware-state change, not a settings change.

**The bypass spool is a lane record** (`lane_name: "bypass"`), so slicers reading
`lane_data` see it as the "next tool over" (T4 beside T0–T3) on the backends where
HelixScreen writes `lane_data`. The primary backend keeps it among its own lane records,
at `AmsSubscriptionBackend::bypass_lane_index_locked()`, and reads it with the same
refresh and poll as its slots:

| Backend | Index | Store |
|---------|-------|-------|
| CFS | Fork: the payload's external slot (`T<that>` is what box.py registers), so `lane5` on one box. Stock: `lane17` (index 16, past every bay) | `lane_data`. The Fork index can be a bay of a box off the bus; a slot's record there is never overwritten or deleted |
| AFC, Happy Hare | Happy Hare: one past the lanes. AFC: `kNamedBypassIndex`, key `bypass`, since its lanes come and go | the extras namespace (`helix-screen-afc-overrides`, `helix-screen-hh-overrides`): HelixScreen never writes `lane_data` on these, so slicers do not see the bypass spool there |
| ACE while the ACEPRO driver writes `lane_data` | one past the lanes | `helix-screen-ace-overrides`, for the same reason |
| Every other `AmsSubscriptionBackend` (AD5X IFS, ACE, QIDI, Snapmaker U1, OpenAMS, tool changers, INDX) | one past the lanes | `lane_data` |
| No filament backend | lane 0 (`lane1`) | `lane_data`, kept and polled by AmsState |

A record of ours left at an earlier index (the Fork's external slot moves with the chain)
is deleted on the next write. `docs/devel/FILAMENT_SLOT_METADATA.md` § "The bypass
spool's record" has the read and write paths.

### Dynamic Actions (backend-specific)

Each backend can expose dynamic device actions via `get_device_sections()` and `get_device_actions()`. The section overlay builds each from the `setting_toggle_row` / `setting_slider_row` / `setting_dropdown_row` / `setting_info_row` components (buttons from `device_action_button`), shows `disable_reason` as the description when an action is disabled, and names a per-tool action's tool from `DeviceAction::tool_index` in the app's tool-label form.

Section ids, labels and icons come from one table, `include/ams_device_sections.h` (`device_section(id, order, description)`): a backend picks ids and writes its own description. Labels and descriptions stay English in the backend (`TR_NOOP` for anything assigned after construction, such as `disable_reason`); the UI translates once.

Values reach `do_execute_device_action()` through `device_action_value<T>()` (`include/ams_device_action_value.h`): numbers by value whatever their type, a missing value refused. An action that moves the printer is marked `with_machine_motion()`: its control grays while motion is blocked (`moves_machine`), and `AmsSubscriptionBackend::execute_device_action()` refuses it during a print with "Printer is busy with a print".

The section lists live in `src/printer/afc_defaults.cpp` (`afc_default_sections()`) and
`src/printer/hh_defaults.cpp` (`hh_default_sections()`):

| Backend | Sections |
|---------|----------|
| AFC | **Setup**, **Speed**, **Toolhead**, **Maintenance**, **Hub & Cutter**, **Purge & Wipe**, **Print Behavior** (7) |
| Happy Hare | **Setup**, **Speed**, **Toolhead**, **Accessories**, **Maintenance** (5) |

There is no separate "Calibration" or "LED & Modes" section on AFC. The calibration
wizard, bowden length, LED toggles and quiet mode all live under **Setup**. AFC's tip
forming values have no section: the tip forming tuner edits `[AFC_form_tip]`
([CALIBRATION.md](CALIBRATION.md#the-tip-forming-tuner)).

Action counts are not fixed. `afc_default_actions()` returns 23 static actions, and
`AmsBackendAfc::get_device_actions()` then adds one **Hub Distance** slider per lane and,
on a multi-extruder rig, swaps the single bowden / toolhead / toolhead-LED entries for
per-extruder ones. On an AFC that registers `AFC_TOOLHEAD_CALIBRATION` (learned from
`printer.gcode.help`), a **Calibrate Toolhead** button leads the Toolhead section. See the [AFC-Specific Features](FILAMENT_BACKEND_AFC.md#afc-specific-features) section for
details.

#### Guided flows

A `DeviceAction` whose `guided_flow` names a registered flow is started through that flow
instead of being executed and toasted. `include/ui_guided_device_flow.h` holds the registry
(`register_guided_device_flow`, `find_guided_device_flow`): a flow supplies `start(label)` and,
optionally, `attach_status(container)` to append status widgets below the section's buttons.
The section overlay (`src/ui/filament/ui_ams_device_section_detail_overlay.cpp`) knows only that
registry. It never names a vendor, and a flow id with no registration is refused with a
warning rather than executed, because the flow is what asks before moving the machine.

The Creality CFS flows (`cfs_purge_chute`, `cfs_cutter`, `cfs_belt_tension`) live in `src/ui/filament/ui_cfs_device_flows.cpp`
and are registered by `register_cfs_device_flows()`, one row of the registrar table behind
`register_builtin_guided_device_flows()` (`src/ui/filament/ui_guided_device_flow.cpp`). Startup calls
that once, before any overlay builds (`Application::register_xml_components()`, and the ESP32
`app_boot.cpp` boot path), and never names a vendor. A new vendor's flows are one new file, one
row in that table, and one `guided_flow` string on its backend's action.

**Recovery flows.** A fault dialog's `RecoveryAction` can name a flow too (`guided_flow`, empty
`gcode`); `RecoveryModalPresenter::on_guided_flow_tapped()` starts it after the dialog closes.
`register_recovery_flows()` (`src/ui/filament/ui_guided_device_flow.cpp#register_recovery_flows`)
registers the vendor-neutral ones, ids in `include/error_event.h`:

| Id | Runs |
|----|------|
| `kOpenFilamentFlowId` (`open_filament`) | Opens the Filament panel, where each head's own Load and Unload live |
| `kCancelPrintFlowId` (`cancel_print`) | The Stop button's cancel confirmation |
| `kLoadLaneFlowId` (`load_lane`) | `execute_filament_load()` on `RecoveryAction::lane` |
| `kUnloadLaneFlowId` (`unload_lane`) | `execute_filament_unload()` on `RecoveryAction::lane`, the lane taken as loaded |

A lane flow supplies `start_on_lane(lane)` in place of `start(label)`, and the presenter calls it
when the action's `lane` is set. Because it runs the same executors as the Filament panel's
buttons, the backend's refusals, the op gate and feed tracking all apply, and a long load
reports through its completion instead of a raw gcode timeout. The U1's feeder faults use them
(`FILAMENT_BACKEND_SNAPMAKER_U1.md` § "A failed load explains itself").

#### Tracked device actions

`AmsBackend::run_device_action(id, value, on_done)` is `execute_device_action()` for an action
that runs for minutes on the printer: the return says whether it was sent, `on_done` how it
ended, once, on the main thread. `AmsSubscriptionBackend` runs both through one gate,
`device_action_refusal()` (not listed, listed disabled, moving the machine while a print holds
it), so a backend cannot skip it. The default `do_run_device_action()` reports success as soon
as `do_execute_device_action()` sends; a backend overrides it to answer from the macro's own rpc
(`src/printer/ams_backend_indx.cpp#do_run_device_action`, which reports a
Moonraker timeout as `AmsResult::TIMEOUT` so the flow can say the printer may still be at it).
`DeviceAction::info()` is the read-only row: its value is a `std::string`, shown as is.

#### Recovery actions that ask first

A `RecoveryAction` with a non-empty `confirm_message` is not sent on the tap:
`src/ui/notify/recovery_modal_presenter.cpp#on_recovery_tapped` opens a confirm
titled with the action's label, and only its primary button continues to the hot-nozzle check
and the send. Cancel and a dismissal send nothing; the fault stays handled either way, so it
does not re-present. For a recovery the user does with their hands (holding a tool while a latch
opens).

#### Edit follow-ups

After a slot edit commits, `helix::ui::offer_edit_follow_up()` (`src/ui/filament/ui_ams_edit_follow_up.cpp`)
asks the backend's `IEditFollowUp::edit_follow_up(slot, before, after)` (`include/ams_edit_follow_up.h`)
whether the edit implies printer state it did not write, and offers it as a confirm; yes runs
`run_edit_follow_up(slot, before, after)`, which `AmsSubscriptionBackend` refuses while a print holds the
printer, paused included, before `do_run_edit_follow_up()`. Every `commit_slot_edit()` call site calls it on
success or a partial apply. A backend without the capability offers nothing. INDX offers its heater-model
update after a material edit. The Snapmaker U1 asks whether to remember a seated card for the spool just
linked, and runs that during a print too, since it moves nothing.

#### Unavailable operations explain themselves

`AmsBackend::unload_blocked_reason(slot)` and `eject_unavailable_reason(slot)` return a
translated one-line reason, or empty. The lane context menu binds them to the
`ams_slot_unload_hint` / `ams_slot_eject_hint` subjects, so the UI never decides which backend
owes the user an explanation. QIDI Box publishes its lane eject distance and speed as two
sliders in its **Filament Control** section (`AmsBackendQidi::get_device_actions`).

---

## Mock Mode for Testing

Most `HELIX_MOCK_AMS` modes are mock HARDWARE: `MoonrakerClientMock` publishes the objects a real
controller does and answers the G-code its backend sends, so `--test` runs the production backend
(`helix::mock::mock_hardware_backend()` in `include/mock_persona.h` is the one list). `AmsBackendMock`
remains for the default Happy Hare when a scenario knob only it serves is set
(`helix::mock::kMockBackendKnobs`), and as a seedable backend for unit tests.

### Activation

Mock mode is activated when `RuntimeConfig::should_mock_ams()` returns true (typically via the `--test` CLI flag). The factory method `AmsBackend::create()` then returns `AmsBackendMock`, or nothing for a mode that is mock hardware, whose backend real discovery builds.

Pass `--real-ams` alongside `--test` to opt back out and drive a real backend (e.g. `AmsBackendHappyHare`) against the mock Moonraker client instead of `AmsBackendMock`. This is what makes backend-specific chokepoints reachable under `--test`: for example `AmsSubscriptionBackend::ensure_homed_then()`'s G28 in front of an unhomed operation, which `AmsBackendMock` never goes near since it doesn't inherit `AmsSubscriptionBackend`. The default persona's Happy Hare is itself mock hardware: `helix::mock::HappyHareSim` (`src/mock/moonraker_client_mock_happy_hare.cpp`) publishes Happy Hare 4 on one unit (an ERCF by default; `ercf`, `tradrack`, `kms` and the `hh_*` modes name another) and answers the `MMU_*` and `T<n>` commands the backend sends, stepping `action` and `filament_pos` through each move, so plain `--test` already runs `AmsBackendHappyHare` unless a knob only `AmsBackendMock` serves is set (`docs/devel/MOCK_ENVIRONMENT_VARIABLES.md` § `HELIX_MOCK_AMS`).

**`--real-ams` seeds Happy Hare only and does not compose with `HELIX_MOCK_AMS`.** The backend comes from mock hardware discovery, not from `HELIX_MOCK_AMS`: that variable is read inside `AmsBackend::create()`'s mock branch (`src/printer/ams_backend.cpp`), which `--real-ams` bypasses entirely. So a knob only `AmsBackendMock` serves (`HELIX_MOCK_AMS_UNITS`, say) combined with `--real-ams` gets the default persona's Happy Hare, not that layout. The modes that are mock hardware (`helix::mock::mock_hardware_backend()`) imply `--real-ams` on their own.

The seed dispatches `handle_status` from the main thread (inside an `UpdateQueue` drain), which is also where production runs it: the libhv WebSocket thread only enqueues the notification. A threading bug in a backend's `handle_status` is therefore about its callers on other threads (RPC responses, UI reads under the mutex), which `--real-ams` does not exercise.

```bash
./build/bin/helix-screen --test --real-ams -vv
```

### Environment Variables

The knobs (`HELIX_AMS_GATES`, `HELIX_MOCK_AMS`, `HELIX_MOCK_AMS_STATE`, `HELIX_MOCK_DRYER*`,
`HELIX_MOCK_AMS_ENV` and the rest), every `HELIX_MOCK_AMS` mode and which of them are mock
hardware driving a production backend (`afc`, `toolchanger`, `ifs` and others) rather than
`AmsBackendMock`, are in [MOCK_ENVIRONMENT_VARIABLES.md](MOCK_ENVIRONMENT_VARIABLES.md).

### Mock Mixed Topology Mode

```bash
HELIX_MOCK_AMS=mixed ./build/bin/helix-screen --test
```

A real-world 6-toolhead toolchanger with mixed AFC hardware, published by the `--test` printer
as AFC's own status objects (`src/mock/moonraker_client_mock_afc.cpp`) and run by the
production `AmsBackendAfc`, as every multi-unit AFC mode is (`multi`, `vivid`, `htlf`,
`torture`, `stealth`, `afc_direct`):

- **Unit 0**: Box Turtle "Turtle_1": 4 lanes, each straight to its own extruder (PARALLEL), T0-T3, a buffer watching for faults
- **Unit 1**: OpenAMS "AMS_1": 4 lanes through its hub to extruder4 (HUB), T4-T7
- **Unit 2**: OpenAMS "AMS_2": 4 lanes through its hub to extruder5 (HUB), T8-T11
- Total: 12 lanes, 6 physical toolheads
- `tests/unit/test_ams_system_tool_layout.cpp` checks the physical tool layout this setup produces

### Mock Realistic Mode

```bash
HELIX_MOCK_AMS_STATE=loading ./build/bin/helix-screen --test
```

Enables multi-phase operation simulation with realistic timing:

- **Load**: HEATING -> LOADING (segment animation) -> IDLE
- **Unload**: HEATING -> CUTTING -> UNLOADING (animation) -> IDLE
- Timing respects `--sim-speed` flag with +/-20-30% variance

### Mock-Specific Test Methods

The mock backend exposes additional methods for unit testing:

| Method | Description |
|--------|-------------|
| `simulate_error(AmsResult)` | Trigger a specific error condition |
| `resume()` | Resume from PAUSED state |
| `set_operation_delay(ms)` | Set simulated operation delay |
| `force_slot_status(slot, status)` | Force a specific slot status |
| `set_endless_spool_supported(bool)` | Availability: `Available` vs `Unsupported`. Also sets `system_info_.endless_spool_enabled`, which is what `caps.enabled` reads |
| `set_endless_spool_editable(bool)` | Editability: `PerSlot` vs `ReadOnly` + `FirmwareManaged` (the shape CFS and a multi-unit MMU have). When read-only, `set_endless_spool_backup()` is rejected by the base with the translated restriction reason, not by the mock |
| `set_device_sections(sections)` | Set custom device sections for testing |
| `set_device_actions(actions)` | Set custom device actions for testing |

---

## Adding a filament backend

A backend answers questions about its firmware; `AmsEngineBackend` acts. It never sends, locks
across a call, shows itself busy, counts a timeout or repeats a check (started, idle, printing,
slot range, dryer limits). Example: `AmsBackendOpenAms`
(`include/ams_backend_openams.h`, `src/printer/ams_backend_openams.cpp`), the shortest one.
Details of each step: [§ Filament backend reference](#filament-backend-reference).

| Class | Holds |
|---|---|
| `AmsBackend` (`include/ams_backend.h`) | The questions and commands the UI knows |
| `AmsSubscriptionBackend` (`include/ams_subscription_backend.h`) | Moonraker: lifecycle, frames in, G-code out, who may act now, lane records |
| `AmsEngineBackend` (`include/ams_engine_backend.h`) | What an operation, an edit, a drying cycle and an unreported setting are, and how each ends |
| Yours | What this firmware says and takes |

In this order; every step leaves a build that runs:

1. **Name it.** The `AmsType`, its rows in `kAmsTypeTraits` and `kBackendRows`, detection in
   `printer_discovery_parse.cpp`, and `required_status_objects()`.
2. **Read it.** `handle_status()`: under `mutex_`, turn the frame into `system_info_`, lay each lane
   over its slot (`overlay_lane_locked()`; `paint_lane_locked()` on a slot the frame did not
   rewrite), and call `report_action_locked()` last. After the lock, `emit_event()`. Merge first:
   a frame holds only what changed (`AmsBackendOpenAms::parse_snapshot_locked()`).
3. **Say what it is.** `get_type()`, `backend_log_tag()`, the four path questions, `kTraits`, and
   `can_set_tool_mapping()`. Open the record store in `on_started()` with `open_lane_record_store()`.
4. **Plan the operations.** `plan_job_locked(want, plan)` fills a `JobPlan` (`include/ams_job.h`):
   script, action to show, slot, event when done, and flags for what is true of the script. Return
   the refusal instead when it cannot run, `not_offered(want)` for a kind the firmware lacks.
   It changes nothing: the engine also asks it whether to offer a button.
5. **Plan an edit.** `plan_edit_locked()` fills an `EditPlan` (`include/ams_lane_plan.h`): the command,
   and what the printer cannot keep as made. An empty plan stores the edit in our record only.
6. **Only if the hardware has it:** `dryer_locked()` with its start and stop commands and an
   `EngineDryer` member returned from `capability()`; device actions, `send_unreported()` for a
   setting the firmware never states; `current_error()`; other capability interfaces.

```cpp
AmsError AmsBackendOpenAms::plan_unload_locked(int slot_index, JobPlan& plan) const {
    if (AmsError accepts = manager_accepts_locked(); !accepts.success()) {
        return accepts;
    }
    std::string lane = loaded_lane_of_slot_locked(slot_index); // else the active, else the only one
    plan.action = AmsAction::UNLOADING;
    plan.target_slot = slot_index;
    plan.done_event = kEventUnloadComplete;
    return unload_lane_gcode_locked(lane, plan.gcode);
}
```

**Every `*_locked` hook runs under `mutex_`, which is not recursive:** a public getter called from
one deadlocks. When the firmware knows more than Klipper's answer, override `judge_job_locked()`
(it said *ok* and did nothing) or `on_job_ended_locked()`. Before writing any other
mechanism, look for it in `JobPlan` and the engine's "What a backend calls".

**Tests:** what your frames mean and which script each request gives. What the engine decides is
tested once, in `tests/unit/test_ams_engine_backend.cpp`; `test_ams_backend_conformance.cpp` runs
over every backend.

## Filament backend reference

### 1. Define the AmsType

Add a new value to `AmsType` in `include/ams_type.h`:

```cpp
enum class AmsType {
    // ... existing values ...
    MY_SYSTEM = 12  // the next free value
};
```

Add its row to `kAmsTypeTraits` in `include/ams_types.h` (names, telemetry slug) and its row to `kBackendRows` in `src/printer/ams_backend.cpp`. The second row is the whole factory entry: the class's traits, `construct`, `needs_http_poll`, `owns_filament_sensor`, `required_status_objects`, the `tool_changer` / `filament_system` classification, the `ams_type_from_string()` spellings and any telemetry feature. A backend that a build can leave out gets one `HELIX_HAS_*` block at the top of that file and is empty when gated out; the row stays.

### 1a. Declare the status objects and the runout traits

A backend names the Klipper status objects it needs; the subscription builder
(`src/api/moonraker_discovery_sequence.cpp#build_subscription_objects`) never does. Add a
static to the backend class:

```cpp
[[nodiscard]] static nlohmann::json required_status_objects(const helix::PrinterDiscovery& hw);
```

It returns `{object: field-array-or-null}` and answers only for its own printer (an empty
map for any other). A field array is a strict allowlist: `null` makes Klipper serialize every
internal field of the object on every notification, so narrow wherever the parser reads a
known set. The backend's row hands it to the merge in `AmsBackend::required_status_objects`
(`src/printer/ams_backend.cpp`). Sensors the backend publishes
under a non-stock object-type prefix get a `ObjectKind::BackendFilamentSensor` row in
`src/printer/hardware_object_table.cpp`.
`tests/unit/test_subscription_parity.cpp` pins the whole subscription map per backend against
`tests/fixtures/subscription_parity/`; add a fixture for a new one.

Who owns a runout is three `BackendTraits` fields on the backend's `kTraits`, all default
false: `raises_runout_fault` (the backend raises its own runout event through
`classify_error()` or `current_error()`, so the generic runout modal stands down),
`raises_runout_fault_during_job` (that event is already on screen while a job runs, so the
sensor-edge toast stands down) and `parks_filament_off_toolhead_when_idle` (the firmware parks the
filament in its hub or box between prints, so an idle head-empty edge is not news). Callers read them through
`AmsBackend::raises_runout_fault()` and friends, or `AmsState::primary_traits()` off the main
thread. A backend with no runout fault of its own leaves them false: the generic modal is then
the only runout surface the user has.

### 1b. Declare the firmware default routing (only if it is not lane-per-tool)

`AmsBackend::firmware_default_routing()` answers which physical head a logical
tool routes to with **no remap applied** - the firmware's own default map. The
base implementation is lane-per-tool (tool N owns lane N), which is correct for
AFC, Happy Hare, klipper-toolchanger, CFS and QIDI, so most backends
override nothing.

Override only when the hardware genuinely disagrees:

```cpp
// Snapmaker U1: four physical heads, up to 32 logical tools -> [0,1,2,3,0,0,...]
[[nodiscard]] helix::FirmwareRouting firmware_default_routing() const override {
    return helix::FirmwareRouting::fixed_heads(kNumTools, 0);
}
```

`AmsBackendAd5xIfs` is the third shape: it publishes an arbitrary 16-entry
tool -> port table, so it builds `FirmwareRouting::head_for_tool` directly (ports
are 1-based there and `5` is the unmapped sentinel). ACE and OpenAMS override it too.

**This is not the live map.** `AmsSystemInfo::tool_to_slot_map` carries what the
firmware is doing right now, and it is not uniformly available - an AFC tracks it,
a U1 freezes `mapped_tool` at 1:1 while its real map lives in
`print_task_config.extruder_map_table`. Seeding from the live map therefore means
different things per backend; seed from the default map instead.

Three consumers read this and they must all agree: the mapping-card seed
(`FilamentMapper::use_current_assignments`), the wire filter
(`FilamentMapper::identity_filtered_remap`), and the runout lane scan
(`FilamentSensorManager`). Answering them differently is a silent bug - a
lane-per-tool identity read as a genuine remap, or a runout watch on lane 0.

**While a print's remap is still on the printer**, the live table a Native
backend reports as its default is that print's map. Print start records the map
it displaced in `AmsState::pending_tool_map_restore()` and keeps it until the
restore is confirmed, even across a deferred (Klipper not ready) or refused
(unit detached) restore and the next print start. While the record is held,
`AmsState::collect_firmware_routing()` answers from it, so the next print's seed
shows the printer's own lanes, and print start sends those lanes for the rows it
did not change. The record is shared by every `PrintStartController` and is
dropped on a printer switch. It names the backend type it was taken from, and
each use (print start, restore, seed) checks that type and ignores or drops a
record that no longer matches; nothing drops it the moment the type changes.
Two things bound how long it lives: a print start that finds an entry's lane
unreported keeps that tool on its live lane and stops restoring it, and a tool
the user maps by hand outside a print takes that mapping as its entry, so no
replay reverts it. `<user-config>/pending_remap.json` holds one entry per printer
id, so a print on one printer never overwrites another's record and startup
replays only the active printer's (prestonbrown/helixscreen#1859).

### 2. Add Detection in PrinterDiscovery

In `src/printer/printer_discovery_parse.cpp`, add detection logic to the object scan behind
`PrinterDiscovery::parse_objects()`. A system that falls back behind others (as Snapmaker,
INDX and Lane Status do) sets a flag there and claims `mmu_type_` in
`register_detected_ams_systems()` instead:

```cpp
else if (name == "my_system") {
    has_mmu_ = true;
    mmu_type_ = AmsType::MY_SYSTEM;
}
```

Add any component discovery (lane names, tool names, etc.) as needed.

### 3. Implement the Backend Class

Create include/ams_backend_mysystem.h and src/printer/ams_backend_mysystem.cpp, listed in
`firmware/helixscreen-esp32/components/helixapp/app_srcs.txt`. Derive from `AmsEngineBackend`, or from the
backend yours extends (`AmsBackendIndx` from `AmsBackendToolChanger`, `AmsBackendMultiAce` from
`AmsBackendSnapmaker`). Two derive from less: `AmsBackendLaneStatus` from `AmsSubscriptionBackend`, since it
shows lanes another program runs and has no jobs or edits, and the mock from `AmsBackend`.

**What the base classes implement.** Do not write these:

- `start()`, `stop()`, `is_running()`, `set_event_callback()` -- Lifecycle and events (`final`). Use the `on_started()`, `on_stopping()`, `on_stopped()` and `additional_start_checks()` hooks instead
- `get_current_action()`, `get_current_tool()`, `get_current_slot()`, `is_filament_loaded()`, `get_system_info()` -- State queries (`final`). A backend that keeps part of the system view elsewhere overrides `system_info_locked()`. `get_slot_info()` is implemented too and stays overridable
- `load_filament()`, `unload_filament()`, `select_slot()`, `change_tool()`, `load_filament_batch()`, `unload_filament_batch()`, `cancel()` -- Filament operations (`final`). Each asks `ready_for_locked(Need::Idle)` and the print gate, claims the one operation, and runs its `do_*` hook, which the engine answers with your `plan_job_locked()`. `cancel()` sends nothing and succeeds with nothing in flight: an action other than IDLE, `AmsSystemInfo::hidden_operation` (work the action does not show: AFC's eject queue, a tool changer's mount-to-feed run), a tracked device action, or a claimed filament op. Device Operations' Abort follows the same inputs through `ams_cancel_reach()`
- `recover()`, `reset()`, `enable_bypass()`, `disable_bypass()`, `clear_fault()` -- Jobs too, planned by the same hook. Whether a button is offered is the same call with the plan thrown away
- `apply_user_edit()` -- Shows and records the edit, sends the command from your `EditPlan`, and takes it all back when the printer refuses it. Every link and identity write is a person's edit through `AmsState::commit_slot_edit()`; a metered weight reaches the live slot through `update_slot_weight_impl()`, which hands a persist to `persist_slot_weight()`

**Who may act now is one question,** `ready_for_locked(Need)`: `Started`, `Idle` (also nothing under way) or
`NoPrint` (also no print the operation would disturb). A command that is no job asks it itself, in the lock
that also reads what it plans from. A backend whose busy state can be stale answers `filament_ops_need_idle()`
false (the QIDI Box): then only the claim and its own running job refuse a second operation.

**Required overrides:** `handle_status()`, `backend_log_tag()`, `get_type()`, `get_topology()`,
`get_filament_segment()`, `get_slot_filament_segment()`, `infer_error_segment()`, `can_set_tool_mapping()`,
`plan_job_locked()` and `plan_edit_locked()`. A backend with a mapping command also writes
`set_tool_mapping_impl()`; `set_tool_mapping()` is non-virtual and calls it.

**Optional `do_*` hooks**, each behind the same gate as its public entry point and each refusing with not-supported by default: `do_execute_device_action()`, `do_run_device_action()` (which by default runs `do_execute_device_action()`) and `do_run_edit_follow_up()`. A backend that implements `IToolPark` answers `park_active_tool()` with `run_park_active_tool(supports_tool_park())`. Override an operation's own `do_*` only to sequence several steps the firmware reports between, as the tool changer's mount-to-feed run does; when one operation is really another, forward to the sibling `do_*`, never to the public entry point.

**Constant capabilities go in `kTraits`, not in overrides.** A capability your backend
answers the same way for its whole life (`has_physical_tray`, `supports_auto_heat_on_load`,
`has_per_slot_loaded_authority`, `lane_noun`, ...) is a field of `BackendTraits` (`include/ams_backend.h#BackendTraits`).
Declare one `static constexpr BackendTraits kTraits` that sets the fields you differ on, and
return it from `traits()`; the predicates of the same names read it and cannot be overridden.
Any field you leave alone keeps the base answer. A capability that depends on discovery,
configuration that arrives later, or live status (`manages_active_spool()`,
`supports_lane_eject()` on QIDI, `delegates_homing_to_printer()` on AFC, ...) is still a
virtual: override it instead.

```cpp
static constexpr BackendTraits kTraits = [] {
    BackendTraits t;
    t.has_per_slot_loaded_authority = true;
    t.supports_auto_heat_on_load = true;
    return t;
}();
[[nodiscard]] BackendTraits traits() const override {
    return kTraits;
}
```

**Operations only one family has go behind a capability interface.** Generic code asks
`backend->as<ICfsCalibration>()` and gets nullptr from every backend that lacks it
(`include/ams_capability.h`). To publish one, inherit the interface and return
`static_cast<I*>(this)` from `capability()` for `helix::type_tag<I>()`, deferring to the base for
any other tag. The interface sits in its own header, so changing it rebuilds only its users.
A hook goes on `AmsBackend` itself only as a generic question with a default every other backend
relies on (#1948). A new virtual there past the ceiling in `scripts/design_ratchets.py`
(`AMS_BACKEND_VIRTUAL_CEILING`) warns as the `ams-backend-virtuals` design ratchet.
A caller spells out what a backend without the interface means: the sidebar's button reads
`"Reset"`, and an operation reports `AmsErrorHelper::not_supported`.

- `IGateSelector` (`include/ams_gate_selector.h`) -- Selector moves and gate probes, preload,
  `recover_with_state()`, the sidebar's `reset_button_label()` (Happy Hare: `"Home"`) and
  `get_bowden_progress()`.
- `IUnitLink` (`include/ams_unit_link.h`) -- A unit that refuses every action for now: `link_refusal()`,
  read through `unit_link_refusal()`, grays every lane action and names why in the sidebar's hint under them.
  `unit_enable_offered()` / `enable_unit()` put the sidebar's **Enable** in Check Slots' cell when the user
  can switch it back on. The AD5X IFS (unit offline) and Happy Hare (`MMU ENABLE=0`) implement it.
- `ILaneRecovery` (`include/ams_lane_recovery.h`) -- `recover_lane_position()`, the physical retract
  of a stranded lane, and the two questions that decide whether to offer it. AFC implements it.
- `IFeederControl` (`include/ams_feeder_control.h`) -- The frame-side gripper that holds the filament:
  `set_feeder_open()`, `feeder_open()`, and `supports_feeder_control()`, which is per machine because
  a controller reports the gripper during discovery. The tool changer backend implements it.
- `IStepOperation` (`include/ams_step_model.h`) -- A step bar from a firmware phase source: the model,
  the subject carrying the current step, the operation the backend knows it is running, each step's
  heater, and which actions the bar follows. The Snapmaker U1, the AD5X IFS, CFS and the tool changer
  implement it. Everything else gets its bar through `operation_step_model()`: the narration template
  below, or the coarse fallback.
- `IInsertSignals` (`include/ams_insert_signals.h`) -- A lane's own insert reading and its tag reader's
  verdict, for the insert watcher (§ Insert prompts). The Snapmaker U1, MultiACE, the AD5X IFS and AFC implement it. Without
  it an insert is the slot status rising on a lane with a prep sensor, and no reader is waited on.
- `IDryer` (`include/ams_dryer.h`) -- Drying cycles and the per-unit `DryerInfo` (§ Data Flow above). ACE Pro,
  MultiACE, OpenAMS, AFC, the QIDI box, Happy Hare and the mock implement it; `DryerInfo::supported` says whether
  this machine's unit has the hardware.
- `IPrintRouting` (`include/ams_print_routing.h`) -- Gcode the firmware gets ahead of a job: the pre-print
  step and its refusal, a reprint's recorded routing, standing options and the purge preamble. The Snapmaker U1,
  MultiACE, CFS, the AD5X IFS and the mock implement it. Without it nothing is sent. Whether a start runs the
  step is `requires_preprint_send()` in `BackendTraits`, and `firmware_default_routing()` (§ 1b) stays on
  `AmsBackend`, since every backend answers it.
- `ISpoolRetention` (`include/ams_spool_retention.h`) -- The firmware's own setting for what an eject does
  to a lane's spool details: whether it is reported on every lane, its value, and the write. AFC implements
  it with `remember_spool`. Without it HelixScreen's "Keep Spool Info on Eject" applies.
- `IClogDetectionConfig` (`include/ams_clog_detection.h`) -- The clog detection mode command and the configured
  manual detection length, for the clog config modal. Happy Hare implements it. Without it the modal's mode and
  length controls hide and nothing is sent.
- `IFirmwarePromptDedup` (`include/ams_firmware_prompt_dedup.h`) -- Whether a firmware prompt is the backend's own
  dialog for a fault the recovery popup shows, and which of its buttons are the dialog's own. The recovery
  presenter closes such a prompt. Happy Hare implements it.
- `ISharedSpoolLanes` (`include/ams_shared_spool_lanes.h`) -- A lane showing another lane's spool, and the badge
  number that counts each spool once. MultiACE implements it. Generic code calls the free `helix::upstream_slot()`
  and `helix::spool_display_number()`, which answer nullopt and the lane's global number without it.
- `IOneLanePerSpool` (`include/ams_one_lane_per_spool.h`) -- Firmware that refuses a spool another lane holds,
  and why it would refuse any link now. AFC implements it. A moved spool's old lane is cleared first there
  (§ "Saving"), and last without it.
- `IFirmwareSpoolLink` (`include/ams_firmware_spool_link.h`) -- The Spoolman spool the firmware names for a lane
  whose record HelixScreen writes, when the lane should follow it. The Snapmaker U1 implements it for SpoolLink.
  AmsState looks the spool up and commits the link.
- `ILaneFaults` (`include/ams_lane_faults.h`) -- Faults that name a lane: the standing fault read with its cause,
  whether the current ERROR is the carriage's, and the lane menu's latched "Clear error". AFC implements it.
  Without it `AmsState::standing_fault()` uses `current_error()` with the cause as its detail, and the tool
  switcher treats every error on a docking machine as a changer error.
- `INarrationMatcher` (`include/ams_narration_matcher.h`) -- What a console line means to the step
  bar; see the toolchange narration seam below. AFC implements it.
- `IRunoutOtherHead` (`include/ams_runout_other_head.h`) -- The `RunoutFacts` snapshot that decides whether a
  runout-paused print can continue on another loaded head (§ Continuing a runout on another head). The Snapmaker U1 and
  MultiACE implement it. Without it the runout flow offers no other head.
- `IRunoutReload` (`include/ams_runout_reload.h`) -- How one head is reloaded after a runout: by Resume, by a Load, or
  by hand, and whether its feeder was refilled since. The Snapmaker U1 and MultiACE implement it. Without it the
  runout dialog follows `recovers_filament_on_resume()` for every head.
- `IPrintAreaIntrusion` (`include/ams_print_area_intrusion.h`) -- Bed Y the mounted hardware makes unprintable,
  which the print-start fit check subtracts. CFS implements it for the K1 upgrade's rear cassette. Without it the
  system takes no bed area.
- `ISpoolmanTagLinks` (`include/ams_spoolman_tag_links.h`) -- Whether tag readings can name a Spoolman spool, which
  gates the Link Spools from Tags setting. CFS implements it (stock schema). Without it the setting is hidden.
- `IToolPark` (`include/ams_tool_park.h`) -- Docking the mounted tool: `supports_tool_park()` per machine and
  `park_active_tool()`, which runs through `AmsSubscriptionBackend::run_park_active_tool()` (print gate and
  claim). The tool changer, INDX, the Snapmaker U1, MultiACE and AFC implement it. Callers ask
  `helix::usable_tool_park()`, nullptr where the machine cannot park.
- `ILoadHeadChoice` (`include/ams_load_head_choice.h`) -- The heads a slot can load into, the one it feeds now
  first, and `load_into_head()` to load it into one of them. Two make the sidebar's Load ask which. AFC
  implements it for a lane behind a filament switch. Without it a load goes where the slot feeds.
- `IEditFollowUp` (`include/ams_edit_follow_up.h`) -- The question a slot edit raises about printer state it did
  not write, and the run on yes (§ Edit follow-ups). INDX and the Snapmaker U1 implement it. INDX's run goes through
  `AmsSubscriptionBackend::run_edit_follow_up()`, which refuses while a print holds the printer.
- Smaller ones, each explained in its own header: `ILaneMove`, `ILoadSensorPlace`, `ITipForming` (AFC);
  `INextSpoolAssign`, `IPathSensors`, `IAmsStatistics` (AFC, Happy Hare); `IPauseDeadlines` (Happy Hare);
  `ISkewSupport` (AFC, CFS, Happy Hare); `ILoadedLaneKey` (AFC, CFS, Happy Hare, ACE, the tool changer);
  `ISlotMaterialCodes`, `ICfsCalibration` (CFS); `ILaneNouns` (MultiACE); `ILoadMaterial`,
  `INozzleHeatCommand` (INDX); `IOwnToolNumbers` (the tool changer).

**Optional overrides (with default implementations):**

- `clear_fault()` -- Clear a latched fault, bookkeeping only (default: forwards to `cancel()`)
- `get_endless_spool_capabilities()`, `get_endless_spool_config()` -- Endless spool state. `set_endless_spool_backup()` is **not** an override point: it is non-virtual and owns every rejection. Supply `apply_endless_spool_backup()` (protected, transport only), `endless_spool_slot_count()` (protected, only if `total_slots` is wrong for you), and `endless_spool_backup_eligibility()` (only to tighten the default polymer-plus-grade rule; return `Eligible`/`Incompatible` only, unless your firmware genuinely has a soft case). `reset_endless_spool()` already works for any editable backend by looping the setter with -1 - override it only if your firmware has a real reset primitive. See § [Endless Spool](#endless-spool-shared-model).
- `get_remap_strategy()`, `remap_ready()`, `owns_tool_mapping_table()`, `get_tool_mapping()` -- Tool mapping. **Three questions, one spelling each.** `get_remap_strategy()` says HOW a user's tool->lane pick is carried out (`Native` writes your table, `GcodeRewrite` rewrites the job, `PrePrintSend` is a firmware pre-print send, `None` means it cannot be). `remap_ready()` says whether that route is usable YET -- default true, override only where discovery gates it, as AD5X IFS does on `_IFS_VARS`. `owns_tool_mapping_table()` says whether you hold a tool->slot table for `ToolState` to adopt; the Snapmaker U1 answers **no** and still honors every pick, through its pre-print send, which is why this is not the same question as the first two. Ask them through `ams_remap.h` -- never by combining them at a call site, which is how one question came to have six answers that could disagree. Three named predicates there, and the difference between them is `GcodeRewrite`: `can_remap()` asks whether the user's pick will be honored at all (yes), `remap_is_persistent()` whether the answer outlives the send (yes, it is in the job file), `can_write_mapping_table()` whether a `set_tool_mapping()` write lands (no, there is no table).
- `get_device_sections()`, `get_device_actions()`, `do_execute_device_action()` -- Device-specific actions. `execute_device_action()` is `final` in the subscription base and refuses an id the two lists do not offer
- `set_discovery()` -- Discovery configuration: pull and resolve what this backend needs from the `PrinterDiscovery` snapshot, before `start()`
- `supports_auto_heat_on_unload` (`kTraits`) -- The unload counterpart: the backend's unload command heats the hotend itself, or (a tool changer's unmount) moves no filament through it. Set only where what the backend sends provably heats: a wrong claim runs a cold extrude, a missing one costs a second wait. A backend whose unloads differ answers per call through `unload_heats_hotend(slot)` (Snapmaker's bare fallback does not heat); CFS makes no claim. Read through `preheat_skip_reason()` like the load claim.
- `supports_auto_heat_on_load` (`kTraits`) -- Auto-heat capability. It is one of three reasons a surface skips its own preheat, and **no surface should read it directly**: ask `helix::ui::preheat_skip_reason()` (`include/filament_op_execute.h`), which also covers the "Allow cold load/unload" setting and a stock macro that heats in its own body (`helix::filament_macros::macro_heats_hotend()`, `include/filament_macro_profiles.h`).
- `supports_lane_eject()` + `eject_lane()` -- Cold retract of a lane's filament back to the spool. Without the predicate the context menu never offers Eject, whatever `eject_lane()` does.
- `has_per_slot_loaded_authority` (`kTraits`) -- Set true only when the firmware reports load state **per slot**. Leave it false when your per-slot answer is derived from an aggregate "current slot" pointer, or a mid-toolchange null will drop the highlight.

**The error seam.** All optional, all defaulted to "nothing", and a backend that skips the
whole group gets **no error dialog at all**, silently. Read § [Two error channels](#two-error-channels)
before implementing any of them:

- `classify_error()` -- Channel A: claim one gcode-response line and return an `ErrorEvent`. The router applies **no line filtering**, so every override must gate itself (AFC and Happy Hare take only `!!` lines via `helix::is_bang_line`; CFS deliberately takes only non-`!!` lines). Return `nullopt` to defer to the generic classifier. Set `ErrorEvent::command_refusal` only for a line that explains why the firmware refused a command the user just sent: the router also asks the hook ahead of the `!!` copy (`GcodeErrorRouter::explains_rpc_error()`), so a refusal override must be side-effect free and log nothing.
- `current_error()` -- Channel B: the current actionable fault derived from backend **status**, consulted only by `AmsErrorBridge` on the rising edge into `AmsAction::ERROR`. Independent of channel A, not an alternative to it: AFC overrides both.
- `build_recovery_actions()` (protected) -- The buttons the user can tap for the current fault. **The caller already holds `mutex_`**, which is non-recursive: an override that locks deadlocks. The base returns an empty vector deliberately: `decide_presentation()` keys off `recovery_actions.empty()` to pick MODAL vs MODAL_WITH_RECOVER, so recovery is strictly opt-in.
- **Your dispatch path must pass `caller_surfaces_errors=false` when its `on_error` only logs.** `AmsSubscriptionBackend::ensure_homed_then()` and `dispatch_payload()` (`include/ams_subscription_backend.h`) take it as `std::optional<bool>`; unset means "derive from `on_error`". That derivation is wrong whenever the callback ends up in `handle_dispatch_error()`'s default -- log the message and reset the action to `AmsAction::IDLE`, which no user ever sees. Claiming the report there records the rejection for RPC dedup and silences Channel A's `!!` copy, so a failed macro reaches nobody. `scripts/check_gcode_error_ownership.py` gates the log-only shape at zero; the escape hatch is `// ERROR_OWNERSHIP_OK: <reason>`. See `RPC_ERROR_OWNERSHIP.md`.

**The toolchange narration seam.** Also optional; leaving it empty falls back to the
sidebar's legacy `AmsAction`-driven hardcoded step list, which is a valid choice:

- `toolchange_phase_template(op)` -- The ordered phase list per `StepOperationType`. Order it by **first narration**, not by macro name: a phase whose line fires twice re-reports the earlier index, and the step bar has no notion of a repeated step.
- `match_narration_phase()` -- Map a `//` narration body to a phase id. Loose substring needles are fine here; the text came from a macro's own `respond_info`.
- `match_bare_narration_phase()` -- Map an **unprefixed** console line to a phase id. Must match anchored line shapes, never loose substrings. The open console carries user-controlled gcode filenames, so a `cut` needle fires on `haircut.gcode`.

**Runout and spool-assignment routing.** Both default to something reasonable; override
only if your hardware model diverges:

- `recovers_filament_on_resume` (`kTraits`) -- True when Resume itself re-feeds filament (Snapmaker U1 runs `AUTO_FEEDING` then `RESUME`). Such backends present Resume as the runout dialog's primary action and demote manual Load/Unload/Purge. Default false, which keeps Load prominent. That is correct for AFC, Happy Hare, and every basic runout sensor.
- `supports_per_tool_spool_assignment()` -- Whether each tool has a lane of its own, so Moonraker's active spool links to the lane feeding the mounted tool. Default is `is_tool_changer(get_type())`; no backend currently overrides it.
- `lane_record_is_only_identity()` -- Whether HelixScreen's lane record is a lane's only identity (tool changers incl. MedusaHC and INDX, OpenAMS without `[openams_spoolman]`, ACE without ACEPRO). Only there does **Keep Spool Info on Eject** apply and show: when a lane stops holding filament, `AmsState::sync_lanes_emptied()` calls `lane_emptied()`, which writes the record's `loaded: false` and keeps its identity (setting on) or clears it (off). Firmware that holds the spool decides an eject itself; AFC's `remember_spool` keeps its own switch.
- `ILaneEmptySettle` (`include/ams_lane_empty_settle.h`, through `as<>()`) -- How long a lane must keep reading empty, with Klipper ready, before `lane_emptied()` runs, for firmware that reports a lane empty for a moment when it is not. Without it, or at 0, the first empty frame empties the lane. Above 0, its `lane_reads_empty()` runs at the empty edge, one deadline covers every waiting lane and a new empty edge restarts it for all of them. A lane that reads filament again inside the settle keeps its record when the firmware states the same color and material as the record named at the empty edge (`remember_lane_spool()`), and is emptied at once when it states another spool (`lane_holds_another_spool()`). An edit that assigns the lane another spool inside the settle replaces the remembered one, so inserting that spool keeps the record. With Keep Spool Info on Eject on, a swap inside the settle keeps the record's identity and turns `loaded` false, as an eject longer than the settle does. A Klipper that leaves ready puts the waiting lanes back, so the next ready frame that reads one empty starts a full settle. A spool swapped while Klipper is down goes unseen: the lane reads filament on both sides of the outage, and nothing compares the spools across it. The tool changer returns 30 s on Z-Mod's Creator 5 (its IFS reads slots empty for a few seconds after Klipper starts).

### 4. Wire into the Factory

Nothing beyond the `kBackendRows` row from step 1: `AmsBackend::create()`
(`src/printer/ams_backend.cpp`) looks the detected type up with `ams_backend_row()` and
builds the class through the row's `construct`.

### 5. Add Mock Support

A new system is mock hardware, so `--test` runs your production backend:

- a row in `mock_hardware_backend()` (`include/mock_persona.h`) that names the `HELIX_MOCK_AMS` mode;
- a simulator in its own `src/mock/moonraker_client_mock_*.cpp` (`moonraker_client_mock_openams.cpp` is
  an example), which publishes the status objects your firmware does and answers the G-code your backend sends;
- the mode in `MOCK_ENVIRONMENT_VARIABLES.md`, and your backend in `tests/unit/test_ams_backend_traits.cpp`.

### 6. Update AmsState (if needed)

If the new backend has special discovery requirements, update `AmsState::init_backend_from_hardware()` accordingly. For example, ACE supports both object-list detection (`ace` in `printer.objects.list`) and a REST probe fallback.

### 7. Add Tests

Write tests for:
- State parsing from Moonraker JSON
- G-code command generation
- Error handling and recovery
- Tool/slot mapping
- Path segment computation

See `tests/unit/test_ams_backend_happy_hare.cpp` and its numbered parts, from
`tests/unit/test_ams_backend_happy_hare_2.cpp` to `tests/unit/test_ams_backend_happy_hare_5.cpp`
(one file split in its own order; their fixtures in
`tests/test_helpers/happy_hare_test_fixtures.h`), `test_ams_per_slot_and_tool_table.cpp`,
`test_ams_endless_spool.cpp`, and `test_ams_device_actions.cpp` for patterns.

---

## Spoolman Management & Spool Wizard

Beyond slot assignment, HelixScreen provides full Spoolman spool management:

- **SpoolmanPanel overlay**: Browse, search, edit, and delete spools with virtualized list (20-row pool)
- **New Spool Wizard**: 3-step guided creation: Vendor → Filament → Spool Details
- **Context menu**: Per-spool actions: Set Active, load next (AFC and Happy Hare), Edit, Print Label, Duplicate, Archive, Delete
- **Edit modal**: Update weight, price, lot number, notes via PATCH

### Spool Wizard Architecture

The wizard (`SpoolWizardOverlay`) is a 3-step overlay:

1. **Step 0: Select Vendor**: Search/filter vendors from Spoolman server, or create a new one in a slide-in panel (`new_vendor_overlay.xml`, Save adds it to the wizard)
2. **Step 1: Select Filament**: Filter filaments by selected vendor (`vendor.id` API param), or create a new one in a slide-in panel (`new_filament_overlay.xml`) with material from `filament::MATERIALS[]` database, color picker, temp ranges, weight
3. **Step 2: Spool Details**: Remaining weight, price, lot number, notes, in a compact 2-column layout

Key patterns:
- **Slide-in panels** for vendor/filament creation (not inline): keeps list scroll area maximized; nothing reaches the wizard until Save
- **Vendor filtering**: Filament API uses `vendor.id=X` (Spoolman's dot-notation filter syntax)
- **Color picker**: HSV picker + preset swatches, launched from the filament creation panel
- **Atomic creation**: Creates vendor → filament → spool in sequence with best-effort rollback on failure
- **Row selection**: `LV_STATE_CHECKED` with `selected_style` (primary left border + elevated bg)

### Key Files

| File | Purpose |
|------|---------|
| `include/ui_spool_wizard.h` | Wizard overlay class declaration |
| `src/ui/filament/ui_spool_wizard.cpp` | Wizard logic, API calls, callbacks |
| `ui_xml/spool_wizard.xml` | 3-step wizard layout |
| `ui_xml/new_vendor_overlay.xml` | New vendor panel (name, website, Save) |
| `src/ui/filament/ui_new_vendor_overlay.cpp` | New vendor panel logic |
| `ui_xml/new_filament_overlay.xml` | New filament panel (material, color, temperatures, weights, Save) |
| `src/ui/filament/ui_new_filament_overlay.cpp` | New filament panel logic |
| `ui_xml/wizard_vendor_row.xml` | Selectable vendor row (lv_button with checked style) |
| `ui_xml/wizard_filament_row.xml` | Selectable filament row (lv_button with checked style) |
| `src/ui/components/ui_color_picker_page.cpp` | Color page and `ColorPickerPanel` (used by filament creation) |

The wizard steps above are the reference for the wizard's behavior.

---

## Spool tags and the local spool registry

A tag reader on the printer host decodes a tapped spool tag and offers the screen a lane to
put it in. Its source also keeps a spool registry, so a printer without Spoolman still has
spools. The wire contract is the Lane Status Surface spec (lane tags and the local spool
records). The one source today is `lanetag-klipper` (its Klipper object is `lanetag_klipper`).
Everything a source publishes comes off a sticker anyone can write, so each field is checked
before it reaches a subject or a lane record.

| File | Holds |
|---|---|
| `include/lane_tags.h` | Parsing of the `tags` key in `lane_status` and of `lane_tags <name>` reader objects |
| `include/spool_tag_providers.h` | The one place that names a source's object and endpoints. A source is one row in `spool_tag_providers.cpp` |
| `include/spool_tag_controller.h`, `include/spool_tag_service.h` | The prompt lease (300 s, renewed every 240 s), the scan and pick flow, subjects `spool_tags_available` and `spool_tags_version` |
| `include/ui_spool_tag_prompt.h`, `include/ui_spool_tag_pick_overlay.h` | The lane picker on the screen that holds the prompt, a toast everywhere else |
| `include/spool_tag_pairings.h` | Which spool a tag UID belongs to: Spoolman's tag table (0.27.0 and later), else a HelixScreen namespace in Moonraker's database |
| `include/spool_source.h`, `include/spool_source_registry.h` | Where the spool screens read spools from: Spoolman, else the source's registry |

**Link Spools from Tags** (AMS device operations, on by default) links a slot to the
Spoolman spool its tag names; it shows only where tags can name a spool
(`ISpoolmanTagLinks`) and Spoolman is set up. The Spoolman settings copy registry spools into
Spoolman.

---

## Troubleshooting

### Common Issues by Backend

#### Happy Hare

| Symptom | Cause | Fix |
|---------|-------|-----|
| "No multi-filament system detected" | `mmu` object not in Klipper | Verify Happy Hare is installed and `[mmu]` section exists in printer.cfg |
| Gate status all "Unknown" | Subscription not receiving updates | Check Moonraker connection, verify `printer.mmu` is subscribable |
| Tool mapping not updating | Stale TTG map | Try reset tool mappings (sends 1:1 mapping for all tools) |
| No bypass switch, only a status line | Hardware bypass sensor detected | The sensor sets bypass; there is no manual toggle |

#### AFC

| Symptom | Cause | Fix |
|---------|-------|-----|
| "No multi-filament system detected" | `AFC` object not in Klipper | Verify AFC-Klipper-Add-On is installed |
| Lane count wrong | Discovery mismatch | Check for both `AFC_stepper lane*` and `AFC_lane lane*` objects in `printer.objects.list` (OpenAMS uses `AFC_lane`) |
| Too many nozzles drawn | HUB unit map values treated as separate tools | Verify topology detection: HUB units always have tool_count=1 regardless of `map` field values |
| Hub sensors not updating | Hub name doesn't match unit name | OpenAMS uses per-lane hubs (Hub_1..Hub_N): check hub-to-unit ownership in `unit_infos_` |
| No filament colors/materials | AFC version too old or no Spoolman | `lane_data` database requires v1.0.32+; assign spools in Spoolman |
| Device actions missing | Backend not returning sections | Verify AFC backend is connected (not mock) |
| Bowden length slider shows wrong range | Default 450mm being used | Hub data may not be received yet; wait for state sync |
| Quiet mode not toggling | G-code not recognized | Verify AFC firmware supports `AFC_QUIET_MODE` command |

#### ACE (Anycubic ACE Pro)

| Symptom | Cause | Fix |
|---------|-------|-----|
| ACE Pro not detected | Object not in list + REST probe failed | Verify a ValgACE/BunnyACE/DuckACE driver is installed; check `ace` in `printer.objects.list` and `/server/ace/info` endpoint |
| Stale state | Polling interval | The REST bridge is polled at 500ms, so state may lag slightly; with the HelixPrint plugin's `vendor_ace` feature ready it is pushed on change instead (`FILAMENT_BACKEND_ACE.md`) |
| Dryer not controllable | Missing REST bridge | BunnyACE/DuckACE users must install ValgACE's `ace_status.py` Moonraker component |

#### Tool Changer

| Symptom | Cause | Fix |
|---------|-------|-----|
| No tools shown | `toolchanger` object missing | Verify klipper-toolchanger is installed |
| Wrong tool count | Discovery mismatch | Check that `tool T*` objects appear in `printer.objects.list` |
| "Uninitialized" status | Tools not homed | Run `T0` or `SELECT_TOOL TOOL=T0` to initialize |

#### AD5X IFS

| Symptom | Cause | Fix |
|---------|-------|-----|
| IFS not detected | Missing or outdated ZMOD firmware | Install ZMOD v1.7.0+ (v1.6.2 hard minimum). Verify zmod_ifs.py is installed and `_ifs_port_sensor_*` sensors appear in `printer.objects.list` |
| Colors/materials empty | `save_variables` not populated | Run IFS calibration wizard in ZMOD to initialize `less_waste_*` variables |
| Slots all EMPTY | Port sensors not subscribed | Check that `filament_switch_sensor _ifs_port_sensor_{1-4}` are present |
| Tool mapping wrong | Stale `less_waste_tools` | Check `save_variables.variables.less_waste_tools`: ports are 1-based, 5=unmapped |
| Bypass stuck on | `less_waste_external` = 1 | Set via ZMOD UI or `SAVE_VARIABLE VARIABLE=less_waste_external VALUE=0` |

### Debug Logging

Run with `-vv` (DEBUG) or `-vvv` (TRACE) to see backend-specific logging:

```bash
./build/bin/helix-screen --test -vv
```

All backends log with prefixes:

| Prefix | Backend |
|--------|---------|
| `[AMS Backend]` | Factory/creation |
| `[AMS HappyHare]` | Happy Hare |
| `[AMS AFC]` | AFC |
| `[ACE]` | ACE (Anycubic ACE Pro) |
| `[AMS CFS]` | CFS |
| `[AMS QIDI Box]` | QIDI Box |
| `[AMS Snapmaker]` | Snapmaker U1 |
| `[AMS multiACE]` | multiACE |
| `[AMS OpenAMS]` | OpenAMS |
| `[AMS ToolChanger]` | Tool Changer |
| `[AMS INDX]` | INDX |
| `[AMS AD5X-IFS]` | AD5X IFS |
| `[AMS LaneStatus]` | Lane Status |
| `[AmsBackendMock]` | Mock |

### Error Result Codes

See `ams_error.h` for the full `AmsResult` enum. What a backend answers:

| Result | Typical Cause |
|--------|---------------|
| `NOT_CONNECTED` | No connection to the printer |
| `BUSY` | Another operation in progress |
| `WRONG_STATE` | The operation cannot run as things stand (a print holds the printer, filament still loaded, lane empty) |
| `NOT_SUPPORTED` | Feature not available on this backend |
| `INVALID_SLOT` | No such lane |
| `COMMAND_FAILED` | Klipper refused the command |
| `TIMEOUT` | No answer in time |

These are refusals and lost commands. A jam or a failed load is not a result code: the firmware
reports it, and it reaches the user through `current_error()` or `classify_error()`.

`AmsErrorHelper` provides factory methods for creating user-friendly error messages with suggestions for each error type.
