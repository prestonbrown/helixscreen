# Chamber Heaters (Developer Guide)

How HelixScreen models heated printer chambers: the backend abstraction that keeps vendor knowledge in one place, how a chamber is discovered and wired into subjects, the ceiling rules that cap what the UI will send, and the arbitration semantics when something else is driving the heater.

Chamber heaters come in two very different shapes, and the backend interface is what lets the rest of the app treat them identically:

- **Integrated style** (K2 Plus): the chamber is part of the printer - a `heater_generic` + a `temperature_fan` cooling pair, scripted by the printer's own `M141`/`M191` macros. Diagnostics are just the standard Klipper status fields.
- **External appliance** (DragonBreath, Panda Breath): a separate heated-filtration box with its own firmware, exposing a vendor status object (faults, PTC element temp, filter fan) and vendor commands. These need a backend that speaks their schema.

Part of issue #1290.

---

## Architecture Overview

```
Moonraker objects/list
  |
  |  PrinterDiscovery::parse_objects  (src/printer/printer_discovery_parse.cpp)
  |    try_set_chamber_heater() consults helix::chamber::match()
  v
ChamberHeaterBackend (registry, fixed priority)
  |  generic            - keyword-tier fallback (CHAMBER 100 > ENCLOSURE 90 > CAVITY 85 > BOX 60)
  |  dragonbreath       - appliance, name match at 95
  |  panda_breath       - appliance, name match at 95
  v
PrinterState::set_hardware -> chamber::apply_resolution  (src/printer/chamber_heater_assignment.cpp)
  |  gates on "resolved chamber heater == discovery pick", then:
  |    temperature_state_.set_chamber_diagnostics_source(id, diag_object, filter_pin)
  |    TemperatureController::set_chamber_actions(reset_gcode, filter_pin, conservative_max)
  v
  +-> Subscription builder adds backend surfaces
  |     (src/api/moonraker_discovery_sequence.cpp - chamber::required_status_objects)
  |
  +-> Status frames -> printer_temperature_state.cpp parse block
  |     backend->parse_diagnostics() -> generic ChamberHeaterDiagnostics
  |     -> subjects chamber_heater_* / chamber_filter_fan_*
  |
  +-> TemperatureController::ensure_limits() applies the ceiling
        configfile max_temp  >  backend conservative_max  >  heater default (80)
  |
  v
temp_graph_overlay.xml chamber card (diagnostics in the right column)
  +-> ui_xml/components/chamber_fault_banner.xml (shared one-row banner + Reset)
```

The invariant: **vendor JSON schemas are translated to the generic `ChamberHeaterDiagnostics` struct at the backend border** - subjects, UI, and controllers never see a vendor field name. Adding a brand means one new `.cpp` file and one registry line; nothing else in the tree changes.

---

## Key Files

| File | Purpose |
|------|---------|
| `include/chamber_heater_backend.h` | Backend interface + registry API: `ChamberHeaterDiagnostics` (the only shape subjects/UI see), `match()`, `backend_by_id()`, `required_status_objects()` |
| `src/printer/chamber_heater_backend_generic.cpp` | Generic keyword backend + the registry itself (`registry()`, `match()`, `backend_by_id()`) and the keyword-confidence tiers |
| `src/printer/chamber_heater_backend_dragonbreath.cpp` | DragonBreath appliance backend: `dragonbreath` status parse, `DRAGONBREATH_RESET`, filter pin, 60°C conservative cap. Schema verified live on the U1 rig 2026-08 |
| `src/printer/chamber_heater_backend_panda_breath.cpp` | Panda Breath backend (stock firmware): heater, 60°C fallback ceiling, link state and which control loop holds the heater. No fault surface, no filtration speed, no element temperature |
| `include/chamber_heater_assignment.h` | `chamber::resolve_heater()` and `chamber::resolve_sensor()`: the one rule for which chamber heater and which chamber sensor the printer has, given each role's "auto" / "none" / named-object assignment |
| `src/printer/printer_discovery_parse.cpp` | `try_set_chamber_heater` lambda in `parse_objects()` - first registry consult, records backend id + diagnostics object + filter pin on discovery |
| `src/api/moonraker_discovery_sequence.cpp` | Subscription-builder block adding the backend's diagnostics object + filter pin (`chamber::required_status_objects`) |
| `src/printer/printer_temperature_state.cpp` | Diagnostics parse block: translates backend output to subjects; also owns all `chamber_heater_*` / `chamber_filter_fan_*` subject registration and display-string formatters |
| `src/printer/chamber_heater_assignment.cpp#apply_resolution` | The wiring block, called from `PrinterState::set_hardware`: resolves the heater and sensor, then gates both the diagnostics source and the TemperatureController action surface on resolved-heater == discovery-pick |
| `src/temperature/temperature_controller.cpp` | `set_chamber_actions()`, `reset_chamber_fault()`, `set_chamber_filter_fan()`, and the `ensure_limits()` ceiling fallback |
| `ui_xml/temp_graph_overlay.xml` | Where the diagnostics render: always inside the chamber card, at every size. Landscape is the right column's `chamber_display_card` (fault banner via the shared component, hairline, element row, filter-fan row with a `ui_switch`), compacted at micro landscape (480x272) with a smaller temp readout and tighter padding; portrait is a full-width band between the chart and the preset buttons. The card's border goes `#danger` while faulted/inhibited/offline, and nothing about the heater ever renders under the chart |
| `ui_xml/components/chamber_fault_banner.xml` | Shared one-row banner: reason text (or "Heater offline") plus a compact Reset that hides while the device is offline. Instantiated by both orientation branches of the chamber card and by the print-status panel's printer tile (`ui_xml/components/print_status_printer_tile.xml`); each ships it and the banner self-hides while healthy |
| `ui_xml/components/chamber_dryer_row.xml` | Shared one-row dryer control on the chamber card: Start Drying while idle, the live temp against the target plus the countdown and Stop while a cycle runs. Hidden unless `printer_has_chamber_dryer` |
| `src/ui/filament/ui_chamber_dryer_modal.cpp` + `ui_xml/chamber_dryer_modal.xml` | The start modal: the shared drying presets labeled as the dryer will run them, and the bed-assist switch |
| `src/mock/moonraker_client_mock_temperature.cpp`, `src/mock/moonraker_client_mock_discovery.cpp` | Mock chamber backend shape (`HELIX_MOCK_OBJECTS` dragonbreath trio), registry-based chamber-status key |
| `tests/unit/test_chamber_*.cpp` | Backend match/parse, subjects, ceiling, actions, discovery, mock - tags under `[chamber]` |

---

## The Two Styles

### Integrated style (K2 Plus)

The chamber ships with the printer. Klipper exposes the pair directly:

- `heater_generic chamber_heater` - the heating element (HEATING setpoint)
- `temperature_fan chamber_fan` - chamber cooling (MAINTAINING setpoint)

The printer's own `M141`/`M191` macros split the setpoint across the pair: above 40°C the target lands on the heater, at or below 40°C it parks on the cooling fan with the heater at 0. `M141 S0` resets the fan to its **configured resting target** (`target_temp` in the fan's config section - 35°C on our K2), not to literal 0. `M141 S0` and a deliberate set equal to the resting value are **byte-identical on the wire** (heater target 0, fan target at resting), so HelixScreen labels that state `Resting` rather than guessing: the target number always displays, and the status glyph is the circled-A auto indicator instead of the Maintaining check - the machine's standing behavior, not a deliberate set. HelixScreen mirrors this split in `chamber_effective_setpoint()` (`include/temperature_rules.h`) and routes chamber sets through `M141` when the printer defines the macro and it is not known to leave the chamber heater alone (`chamber_uses_m141()`), falling back to raw `SET_HEATER_TEMPERATURE` / `SET_TEMPERATURE_FAN_TARGET` otherwise. Where `configfile` exposes the macro's body, `MacroParamCache::macro_sets_target()` reads it, following the macros it calls: a body that never sets the chamber heater is some other macro named `M141` (a Voron macro set uses it for an exhaust-fan target alone), and routing a heater set through it never heats. A body Klipper hides, as the K2's is, keeps `M141`.

These printers need no diagnostics backend - the generic backend matches by keyword and provides no diagnostics surface; the standard status fields are the diagnostics.

### External appliance style (DragonBreath, Panda Breath)

A separate box with its own firmware bolts onto the printer. The Klipper side is a thin glue module exposing:

- a vendor status object (e.g. `dragonbreath` - 24 fields: `ptc_temp`, `fault`, `inhibited`, `fan_percent`, `fan_reason`, `mode`, `source`, `lease_owned`, ...)
- vendor commands (`DRAGONBREATH_RESET`) and a filter-fan `output_pin`

The backend translates that schema to the generic struct. Vendor names appear **only** in `chamber_heater_backend_*.cpp` - anywhere else is a vendor-leak bug (see the VENDOR_OK rule in the root `CLAUDE.md`).

---

## Discovery and Arbitration

`chamber::match(object_name)` runs every discovered `heater_generic` / `temperature_fan` bare name past the registry:

- Every backend scores the name; highest confidence wins, ties resolve by registry order.
- Appliance backends claim their own names at **95** - they always beat the generic keyword tiers on the object that is actually theirs.
- The generic backend carries the keyword tiers: `CHAMBER` 100 > `ENCLOSURE` 90 > `CAVITY` 85 > standalone `BOX` 60; -1 for compound names, -40 for air-quality tokens (`TVOC`, `CO2`, `HUMIDITY`, ...), floored at 1. `BOX` must stand alone between `_`/whitespace separators, so a numbered filament-box dryer (QIDI Box `heater_generic heater_box1`) scores 0 and is never the chamber heater; those heaters are graphed as auxiliary heaters instead ([SENSOR_MANAGEMENT.md](SENSOR_MANAGEMENT.md)).
- `try_set_chamber_heater` additionally breaks ties by object type: a settable `heater_generic` (weight 2) beats a `temperature_fan` (weight 1) at equal keyword confidence. The losing `temperature_fan` is still recorded as the **chamber cooling fan** so the integrated-style Maintaining readout works.
- `try_set_chamber_sensor` scores the sensor pick by keyword alone: a chamber-named `temperature_fan` competes as a sensor candidate - a printer whose only chamber thermistor is such a fan still gets a chamber sensor - and an equal-keyword tie resolves to the passive `temperature_sensor` (weight 2 over the fan's 1) in either iteration order.
- That pick only stands when nothing heats the chamber. Objects are classified in one pass and the three picks cannot consult each other, so a post-pass at the end of `parse_objects()` releases the sensor pick whenever a chamber heater was resolved - the heater measures its own chamber, so it supplies the reading and no probe holds the sensor role beside it. The released probe keeps its own role and stays listed. The reconciliation sits with the AFC and multiACE yield-backs, which revoke in-loop decisions the same way.

### Which heater the printer has

The chamber-heater assignment (`heaters/chamber` in the printer's settings, edited from Sensor
settings and seeded by model presets before the wizard runs) is `"auto"`, `"none"`, or a Klipper
object name. `chamber::resolve_heater()` (`include/chamber_heater_assignment.h`) is the only code
that turns it into a heater:

- `"auto"` takes the discovery pick; `"none"` means no chamber heater.
- A named object counts only while Klipper reports it in its object list. A preset seeds its model
  family's heater name, so a family member without that heater carries a name for hardware it
  lacks; that name falls back to the discovery pick, whatever type it is, including a
  chamber-named `temperature_fan`. A base K2 that reports `temperature_fan chamber_fan` and no
  heater therefore gets a fan-driven chamber control, exactly as a K1C does; a printer with
  neither a chamber heater nor a chamber fan resolves to no chamber heater.

`PrinterState::set_hardware` publishes the result once per discovery as
`temperature_state().chamber_heater_name()` and the `printer_has_chamber_heater` capability.
Before discovery lands the capability is 0, and each later discovery re-resolves it, so it
follows Klipper in both directions. Consumers read what was published and never discovery's pick:
`TemperatureController::resolved_name()` refuses a chamber target when it is empty, the filament
panel builds Cool Down and material chamber targets from it, and the material temps hint reads the
same capability its chamber column binds.

There is no macro-only chamber heater. `M141` is a transport for the resolved heater
(`chamber_uses_m141()`), and the chamber target is read from that heater's own status object, so
every working chamber heater is a `heater_generic` or `temperature_fan` object Klipper reports.
The reading comes from the same object unless a sensor has been assigned to the chamber role by
hand; `chamber_temperature_source()` is the one rule, so every readout and graph series names the
same probe.

The matched backend id survives on `PrinterDiscovery` (`chamber_heater_backend_id()`) and is re-consulted in `PrinterState::set_hardware`: the diagnostics source and the action surface apply **only while the resolved chamber heater is the discovery pick** - a manual override to another heater (or "none") detaches both, and the actions revert to no-ops.

### Which chamber sensor the printer has

The chamber-sensor assignment (`temp_sensors/chamber` in the printer's settings, edited from Sensor
settings) is `"auto"`, `"none"`, or a Klipper object name. `chamber::resolve_sensor()`
(`include/chamber_heater_assignment.h`) is the only code that turns it into a sensor, and it applies
the heater's rule against discovery's sensor pick:

- `"auto"` takes the discovery pick, which is empty whenever a chamber heater was resolved;
  `"none"` means no chamber sensor.
- A named object counts only while Klipper reports it in its object list. A saved name the printer
  does not report, such as one a model preset seeded, falls back to discovery's sensor pick, so the
  chamber reads the sensor the printer does have. The fallback is always discovery's sensor pick,
  never its heater pick; the heater keeps its own type-blind fallback above. A sensor absent for one
  boot (a disconnected MCU, a config being edited) resumes its authority on the discovery that
  reports it again.
- A named object that is not the heater is a deliberate choice of probe, and it outranks the heater
  for the chamber **reading**. The heater goes on supplying the target either way. This is the one
  way a probe wins against the heater that measures its own chamber, and it is what makes the
  assignment meaningful on a printer that has both.

`PrinterState::set_hardware` publishes the result as `temperature_state().chamber_sensor_name()`
and the `printer_has_chamber_sensor` capability, and re-resolves it on every discovery (each klippy
ready and reconnect), so a named sensor that appears or disappears is followed without a restart.
Consumers read what was published. The one reader of discovery's own sensor pick is the chamber
sensor dropdown in Sensor settings (`src/ui/settings/ui_settings_sensors.cpp#populate_chamber_assignment`),
whose "Auto" entry names the sensor `auto` takes.

---

## Subjects

All registered by `PrinterTemperatureState`; display strings are formatter subjects (XML has no deci/percent formatter).
Raw vendor strings - the fault code and the filter-fan reason - are logged at the backend border and classified into the
generic kinds above; they are deliberately not subjects, so nothing can bind a vendor word.

| Subject | Type | Meaning |
|---------|------|---------|
| `chamber_heater_fault` | int 0/1 | Latched fault |
| `chamber_heater_inhibited` | int 0/1 | Heater refusing commands (e.g. post-fault cooldown) |
| `chamber_heater_fault_reason_text` | string | Translated phrase for the backend's generic `FaultReason` kind ("" when none) - what the banner binds |
| `chamber_heater_offline` | int 0/1 | Device unreachable on its own link. 1 only on an engaged "not connected" report; a backend with no link state (generic) leaves it 0 - unknown is not offline. While 1 the card banners the offline message and hides Reset (`DRAGONBREATH_RESET` cannot reach a device that is not answering). The vendor `protocol_error` string behind a link drop is log-only, and so is the raw vendor fault code |
| `chamber_heater_externally_controlled` | int 0/1 | Another controller is driving the heater (display-only, see below) |
| `chamber_heater_element_temp_text` | string | Heating-element temp ("--" = unknown). The number stays a private member: nothing graphs, thresholds or colors the element, so no int subject is registered |
| `chamber_filter_fan_percent_text` | string | Filtration-fan speed ("--" = unknown). The number stays a private member, as with the element temp |
| `chamber_filter_fan_requested` | int | Our output_pin request (-1 unknown / 0 / 1) - what the toggle click inverts |
| `chamber_filter_fan_device_driven` | int 0/1 | Device runs the fan on its own (heater warmup / thermal purge); the card badges the readout and disables the switch |
| `chamber_filter_fan_on` | int | Fan RUNNING state: reported speed when the backend has one, the pin otherwise |
| `printer_has_chamber_heater_diagnostics` | int 0/1 | Capability: the diagnostics surfaces (card block / strip) are built at all |
| `printer_has_chamber_filter_fan` | int 0/1 | Capability: filter-fan toggle and its readout column |
| `printer_has_chamber_element_temp` | int 0/1 | Capability: element readout column, from the backend's `reports_element_temp()` |
| `chamber_dryer_active` | int 0/1 | A drying cycle is running on the appliance |
| `chamber_dryer_text` | string | The running cycle's readout, "41/55°C  3:12 left" ("" when idle): live chamber temp against the cycle's target, then the appliance's own countdown |
| `chamber_dryer_reported` | int 0/1 | The appliance has reported whether it is drying on this connection; the home dryer widget reads it when tracking a cycle |
| `printer_has_chamber_dryer` | int 0/1 | Capability: the dryer row, from the backend's `dryer_capabilities().supported` |
| `chamber_heater_command_rejected` | int 0/1 | The heater turned down the last target we sent and has not taken one since (see "Refused Targets") |
| `printer_has_chamber_target_route` | int 0/1 | Capability: the backend names a set-target route around the gcode queue (`set_target_method()`) |
| `chamber_heater_rejection_text` | string | Translated sentence for the classified rejection ("" when none): what the banner and the chamber prompt show |

Capability setters round-trip through `PrinterCapabilitiesState`; `set_hardware` raises them exactly when the backend provides the corresponding surface. Backends differ in what they publish, so each readout column on the card follows its own capability - a permanently blank row tells the user nothing. The External badge sits in its own Mode column rather than beside the element temperature, so it survives a backend that reports no element.

---

## Ceiling Rules

What the chamber keypad and presets will offer, in precedence order:

1. **`configfile` `max_temp`** for the resolved heater section - the printer's own limit (read via `query_configfile` in `TemperatureController::ensure_limits()`). Example: the K2's `heater_generic chamber_heater` declares `max_temp: 80`.
2. **Backend `conservative_max_temp()`** - used only when configfile is silent, and a declared `max_temp` always wins. DragonBreath and Panda Breath both return 60, the chamber temperature the appliances are sold for. Real configs sit above it (DragonBreath's usually says 75; Snapmaker's shipped Panda Breath heater fragment says 80), so the fallback is deliberately the low end.
3. **Heater default** (`keypad_max_default`, 80 for chamber) - generic backend returns 0 = no clamp, so an unconfigured generic chamber keeps the default.

The fallback snapshot is taken **before** the configfile query fires - the parse callback runs on the WebSocket thread and must not read `this` members (see `THREADING.md`).

---

## Arbitration: Who Is Driving the Heater?

Two distinct mechanisms, both informational in v1 - HelixScreen never fights another controller for the chamber:

- **DragonBreath lease semantics.** SET_HEATER_TEMPERATURE commands round-trip with a lease: while our lease is held the status reports `lease_owned` / `source: klipper`. When another controller (device web UI, physical button) takes over, the firmware invalidates our lease and the status keeps reporting authoritative state. `parse_diagnostics()` derives `externally_controlled = (mode == power_on) && !(lease_owned || source == klipper)` - heating that is neither ours nor Klipper's. The UI shows this as an annotation only.
- **Stock-firmware autonomous mode (Panda Breath).** `device_autonomous_control()` returns true: the device's own Auto mode follows the bed temperature with no host involvement. The binding publishes which loop is holding the heater as `work_mode` (1 = the appliance's own auto cycle, 2 = the target Klipper set, 3 = a filament-drying run) alongside `work_on` for its output stage, so `parse_diagnostics()` derives `externally_controlled = work_on && work_mode != 2`. `work_mode` latches at its last value after the output stops, which is why `work_on` is what makes the answer present-tense. Beyond the badge this is still informational - no policy (e.g. dimming the setpoint UI) acts on it.

---

## Refused Targets

An appliance can turn a target down: another controller changed it between our read and
our write, it was switched off on the unit, it is faulted or inhibited, or it rejected the
printer's credentials. The glue then zeroes the heater target, and a start gcode that
follows with `TEMPERATURE_WAIT` on the chamber waits forever.

- **Border.** `parse_diagnostics()` fills `rejection` (`CommandRejection`: None, Conflict,
  Refused, Auth), `refusal_cause` (`RefusalCause`: TurnedOff, Fault, Inhibited,
  Unspecified), `rejection_seq` (one per rejection, never reset) and `rejection_target_c`.
  DragonBreath reads `protocol_error_code` (stable codes: `countermanded`, `fault_latched`,
  `inhibited`, `auth_failed`, `conflict_retries_exhausted`, `invalid_command`,
  `missing_lease_id`, `lease_lost`, `heater_busy`, or a raw firmware code),
  `protocol_error_seq` and `protocol_error_target`; the glue clears them on the next target
  intent. A glue that sends only the free-text `protocol_error` never raises a rejection,
  but its clearing does report none outstanding.
- **Latch.** `PrinterTemperatureState` sets `chamber_heater_command_rejected` on the first
  report (logged at warn), bumps an internal event count on every later `seq`, and clears
  when the device reports none outstanding or the heater target follows the requested one
  (any new nonzero target when none was reported).
- **Route around the queue.** `set_target_method()` names a JSON-RPC method taking
  `{"target": °C}` that does not wait on the gcode mutex (DragonBreath:
  `printer.dragonbreath.set_target`). `TemperatureController` sends chamber targets through
  it; a "method not found" answer switches chamber targets to gcode for the session.
  `parse_chamber_route_reply()` reads the answer: `accepted` true, false or null, with
  `pending` true when the route stopped waiting on the device (still trying, not a failure),
  reason `superseded` (a newer target governs, not a failure) and `klipper_shutdown` (the
  printer is shut down). A retry (`retry_chamber_target()`) never falls back to gcode, since
  that would queue behind the wait it is meant to release.
- **Device wait.** A backend may report the device's own wait on the chamber
  (`wait_active`, `wait_target_c`; DragonBreath's `wait_active` / `wait_target`, set
  while its M191 waits and cleared on every exit). `PrinterTemperatureState` exposes them
  as `chamber_wait_active()` / `chamber_wait_target_c()`.
- **Pre-print label.** While a heater wait keeps reporting, `PrintStartCollector` labels it
  "Waiting for chamber <cur> / <target>°C" when the wait is the chamber's. The command at
  the print position settles it when it is one: with a chamber heater configured, `M191`
  or a `TEMPERATURE_WAIT` whose `SENSOR` is the chamber heater itself (`wait_names_chamber_heater()`,
  `include/chamber_wait_line.h`; read again whenever the position moves). With no chamber
  heater, `M191` is some macro's wait and names nothing. Otherwise, with
  the nozzle and bed at target: the device reports its own wait (its target), the chamber
  heater is heating toward a target, or, once the wait has outlasted `kChamberWaitSettle`
  (M109 settling) with the chamber heater at 0 ("Waiting for chamber <cur>°C"), the heater
  refused its target. Any other wait (a heat soak on a chamber sensor, with or without a
  heater beside it, or a probe coil) keeps the announced phase. It raises
  `print_start_chamber_wait` on `PrinterPrintState` while this tick reads the wait as the
  chamber's.
- **Prompt.** `ChamberStallPrompt` (`include/chamber_stall_prompt.h`) asks the pure
  `ChamberStallArbiter`: a chamber wait while rejected prompts once per rejection; a chamber
  wait at target 0 with no rejection prompts once per job; a rejection with no job toasts.
  The prompt closes itself when the job ends, the wait clears (the chamber reached its
  temperature from any source) or the heater takes a target. Try Again resends the
  reported target (else the last chamber target this app sent, else the waiting command's
  own temperature), stays open and shows the route's outcome; it is hidden without a target
  or a route. Keep waiting dismisses.
- **Which wait, which cancel.** The prompt reads the line the print is executing (a 256-byte
  range of the file starting at `virtual_sdcard.file_position`) with
  `classify_wait_line()` (`include/gcode_wait_line.h`). They end differently, so `chamber_cancel_path()` picks
  Cancel print's sequence:

  | Waiting command | Cancel print |
  |-----------------|--------------|
  | `M191` | target 0 by the route (the module's wait loop ends on it), then `printer.print.cancel` (`AbortManager::Entry::Cancel`, no queue probe, no emergency stop) |
  | `TEMPERATURE_WAIT ... MINIMUM=` | only M112 + FIRMWARE_RESTART end it: a confirmation saying so, then `AbortManager::Entry::EmergencyStop` |
  | anything else (a macro holding the wait, an unreadable file) | as M191; if the cancel then times out, `AbortManager` escalates only per the user's cancel-escalation setting |

  The device's own wait report, when present, counts as `M191` with its target and needs
  no file read.
- **Banner.** `chamber_fault_banner` shows the rejection when nothing faulted is behind it,
  with Retry when the backend has a route (`printer_has_chamber_target_route`). Retry sends
  by the route; gcode only when no job holds the machine. The banner is also on the
  print-status panel's printer tile, at every screen size.

---

## Adding a Chamber-Heater Backend

One file + one registry line + one test + one mock shape. The vendor-abstraction test: adding a second appliance must touch exactly the files below - if you find yourself editing the status parser, the subscription builder, *and* the panel, the abstraction is missing something.

1. **Create `src/printer/chamber_heater_backend_<name>.cpp`** - subclass `ChamberHeaterBackend` (see `chamber_heater_backend_panda_breath.cpp` for the minimal shape, `chamber_heater_backend_dragonbreath.cpp` for the full diagnostics parse). Implement `id()`, `discovery_confidence()`, and the capability questions; return `std::nullopt` from `parse_diagnostics()` until the status schema is hardware-verified. Give the file a `// VENDOR_OK:` header comment.

2. **Register it** in the `kReg` vector in `chamber_heater_backend_generic.cpp` (`registry()`), plus the `<name>_backend_instance()` free-function pattern the existing backends use. The Makefile picks the new `.cpp` up by wildcard; also add it to `components/helixapp/app_srcs.txt` (ESP32 manifest - the pre-commit gate fails the link otherwise).

3. **Add a `parse_diagnostics` test** in `tests/unit/test_chamber_heater_backend.cpp` - a live nominal payload, a faulted/edge variant, and a foreign-payload rejection (mirror the three DragonBreath cases).

4. **Mock shape** - for appliances with a status object, extend `append_chamber_backend_status()` in `moonraker_client_mock_temperature.cpp` with a branch on your backend id, and add any `HELIX_MOCK_*` hooks the interesting states need (`MOCK_ENVIRONMENT_VARIABLES.md`). Two references, both in `test_chamber_heater_backend.cpp`: the dragonbreath trio `HELIX_MOCK_OBJECTS="heater_generic dragonbreath dragonbreath output_pin dragonbreath_filter"` (heater, status object, filter pin) and the stock pair `HELIX_MOCK_OBJECTS="heater_generic panda_breath panda_breath"` (heater, status object, no pin). Synthesize only fields the real binding publishes - inventing one exercises a parse path no device can reach.

Verify with `./build/bin/helix-tests "[chamber]"` and a mock run:

```bash
HELIX_MOCK_OBJECTS="heater_generic dragonbreath dragonbreath output_pin dragonbreath_filter" \
  ./build/bin/helix-screen --test -vv
```

---

## Testing

```bash
./build/bin/helix-tests "[chamber]"          # the whole feature
./build/bin/helix-tests "[chamber][backend]" # registry match + per-backend parse
./build/bin/helix-tests "[chamber][subjects]"# diagnostics subjects + pin mapping
./build/bin/helix-tests "[chamber][ceiling]" # configfile > conservative > default
./build/bin/helix-tests "[chamber][actions]" # fault reset + filter fan gcode
```

Per-file: `test_chamber_heater_backend.cpp` (match/parse), `test_printer_discovery.cpp` (discovery hook, keyword ranking), `test_chamber_diagnostics_subjects.cpp`, `test_chamber_command_rejection.cpp`, `test_chamber_ceiling_actions.cpp`, `test_chamber_panel_diagnostics.cpp`, `test_chamber_temperature.cpp`, `test_chamber_air_modes.cpp`.

---

## Chamber Air Modes

Separate from heating: some enclosed printers route chamber air one of two ways with a set
of fans the firmware drives together, recirculating it (heat retention) or exhausting it
(cooling), plus off. HelixScreen names the mode, sends it, and shows what the firmware
reports back. Everything past "send a mode" is an optional provider field, so a firmware
fills in only what it has.

| Piece | Where |
|-------|-------|
| Capability | `include/chamber_air_modes.h` (`helix::chamber_air`): `AirMode`, `ModeTargets`, `OwnedFan`, `Reading`; `supported`/`modes`/`offers`, `mode_gcode(hw, mode, targets)`, `presence_is_live`, `reports_mode`, `takes_targets`, `owned_fans`, `fan_speed_gcode`, `filter_reset_gcode`, `guard_floor_pct`, `required_status_objects`, `read_status`, `guard_fan_change`, `chamber_too_hot_to_resume`, `accessory_copy` |
| Providers | the provider table in `src/printer/chamber_air_modes.cpp`. Z-Mod on the Creator 5 is macro-only (`AIR_CIRCULATION_INTERNAL` / `_EXTERNAL` / `_STOP`). The Snapmaker U1 Top Cover fills every field (below) |
| Live state | `include/chamber_air_state.h` (`ChamberAirState`, `PrinterState::chamber_air()`): keeps the last answer for each reading and publishes `chamber_air_available`, `chamber_air_mode`, `chamber_air_exhaust_pct`, `chamber_air_recirculate_pct`, `chamber_air_has_targets`, `chamber_air_filter_minutes` and the three target subjects; a presence edge for the notices |
| Targets | `include/chamber_air_settings.h`: stored per printer under `chamber_air`, clamped; edited by the CHAMBER AIR group in Fan settings (`ui_xml/chamber_air_target_row.xml`) |
| UI | the **Chamber air** row in `ui_xml/fan_control_overlay.xml` (hidden while `chamber_air_available` is 0, the reported mode highlighted); owned fans as dials in the same overlay, through `guard_fan_change`; the Maintenance Filter meter (`apply_firmware_filter_hours`); first-fit and removal notices (`src/ui/notify/ui_chamber_air_notices.cpp`); the resume check in `PrintControlButtons::request_resume` |
| Tests | `[chamber_air]`, `[chamber_air_state]`, `[fan_overlay]`, `[notices]`, `[settings]`, `[maintenance]` |

**Optional provider fields.** *Presence*: a detachable accessory the firmware reports fitted;
while it is absent nothing is offered, because the firmware drops the writes. *Mode readback*:
without it a mode is an action (a macro sets several fans once and they stay individually
adjustable, so speeds cannot be read back as a mode) and no button is highlighted. *Targets*:
a ceiling and fan speeds the mode command carries. *Owned fans*: fans kept inside the
provider's own status object, with their own speed command; a firmware that republishes one
as a Klipper fan names it as `equivalent_object` and that fan's own dial is used instead.
*Filter counter*: the filter fan's run time and its reset command. *Guards*: a floor for the
fan the active mode drives, a confirmation below the firmware's speed threshold, a refusal
for the fan the mode keeps off.

**The U1 Top Cover** (`<klipper>/klippy/extras/purifier.py`, firmware 2.x). Presence is
`purifier.power_detected` (shared with `enclosure_top`, the two field lists unioned in one
subscription). Modes: `SET_PURIFIER_MODE MODE=0` off, `1` exhaust with `FAN_SPEED`,
`DESIRE_TEMP` and `ALARM_TEMP` (target + 1), `3` recirculate; `mode` 2 (preheat, which
slicer gcode sends before `WAIT_CHAMBER_TEMP`) reads back as recirculate, as the stock
screen labels it. Fans: `SET_PURIFIER FAN=exhaust|inner SPEED=0..1`, floor 10 %. Filter:
`inner_fan_work_time` seconds, reset `SET_PURIFIER FAN=inner WORK=0`. Older firmware reports
fewer fields and degrades to what it reports.

Adding a firmware is one row in `chamber_air_modes.cpp`.

## Verification Log

### DragonBreath on the U1 rig (2026-08, live)

- `SET_HEATER_TEMPERATURE HEATER=<bare> TARGET=...` round-trips with **lease semantics**: the `dragonbreath` status object reports our lease while we hold it; another controller taking over invalidates it and the object keeps reporting authoritative state.
- The glue module's `M141` is **module-registered, not a macro** - invisible to Moonraker's `gcode_macro` object list. Chamber routing therefore falls back to raw `SET_HEATER_TEMPERATURE` (`chamber_uses_m141()` returns false because no `gcode_macro M141` object exists).
- `configfile` exposes `max_temp: 75` for the heater section - readable, and it wins over the backend's conservative 60.
- The `dragonbreath` status object carries **24 fields**; the backend parse (`chamber_heater_backend_dragonbreath.cpp`) is written against a captured live payload.

### Stock Panda Breath on the U1 rig (2026-09-16, live)

Captured with the appliance flipped to its stock OTA slot and the U1's Klipper
config switched from the DragonBreath fragment to Snapmaker's shipped
`[panda_breath]` one (`firmware: stock`, a WebSocket to `ws://<host>:80/ws`).

- Objects: `panda_breath` (status, 15 fields) and `heater_generic panda_breath`.
  **No filter-fan `output_pin`** - the appliance runs its filter from its own
  auto settings and publishes no speed. `temperature_sensor cavity` is the
  printer's own probe and is unrelated.
- Status fields: `temperature`, `target`, `smoothed_temp`, `connected`,
  `work_mode`, `work_on`, `device_target`, `auto_enabled`, `auto_target`,
  `auto_filtertemp`, `auto_hotbedtemp`, `filament_temp`, `filament_timer`,
  `remaining_seconds`, `filament_drying_active`. No fault, inhibit or element
  temperature anywhere in the schema.
- Chamber temperature arrives in **whole degrees** (23.0 → 24.0 → 25.0).
- Mode transition, measured: at rest the appliance sat in its own auto cycle
  (`work_mode: 1`, `work_on: true`, `auto_enabled: true`, `device_target: 60`)
  while the Klipper target read 0. `SET_HEATER_TEMPERATURE HEATER=panda_breath
  TARGET=30` flipped it to `work_mode: 2`, `auto_enabled: false`,
  `device_target: 30`, and the chamber rose 23 → 25 °C in 16 s at `power: 1.00`.
  Returning to 0 cleared `work_on` but **left `work_mode` at 2** - the mode
  latches, so `work_on` is what makes `externally_controlled` present-tense.
- The binding registers `PANDA_BREATH_AUTO`, `PANDA_BREATH_DRY_START` and
  `PANDA_BREATH_DRY_STOP` without a help description, so **none of them appear
  in `/printer/gcode/help`** - capability detection has to come from the status
  object's presence, not the command list.
- No `gcode_macro M141` with this config fragment, so chamber routing falls
  through to raw `SET_HEATER_TEMPERATURE`, as it does for DragonBreath.
  Snapmaker's optional `panda_breath_heater_auto.cfg` *does* define `M141` (and
  routes it through `PANDA_BREATH_AUTO`), so both shapes occur in the field and
  the existing `chamber_uses_m141()` check picks the right one.

### K2 Plus, integrated style (2026-08-20, live, non-invasive)

Printer idle-checked first (`print_stats.state: complete`) before any gcode was sent.

| Check | Result |
|-------|--------|
| Chamber objects present | **PASS** - verbatim: `heater_generic chamber_heater`, `temperature_fan chamber_fan`; also `heater_fan chamber_fan` (PTC fan on the heater itself) and `temperature_sensor chamber_temp` |
| `M141`/`M191` macro visibility | **PASS** - `gcode_macro M141` and `gcode_macro M191` are listed objects (macro bodies not exposed via `configfile`; `gcode_macro SET_CHAMBER_FAN` and `gcode_macro CANCEL_CHAMBER_FAN_SWITCH` also present) |
| `M141 S35` readback (cooling range) | **PASS** - heater target stayed 0.0; the setpoint parks on `temperature_fan chamber_fan` (target 35.0). Note: 35 equals this unit's configured resting `target_temp`, so the parking is confirmed by the mode model plus the `S0` behavior below rather than a visible target change |
| `M141 S0` reset | **PASS** (with nuance) - heater 0; the cooling fan returns to its configured resting target (35.0), **not** literal 0. This is exactly the resting semantics `chamber_effective_setpoint()` implements; a literal `SET_TEMPERATURE_FAN_TARGET ... TARGET=0` is a setpoint *below* resting, not the firmware's off state |
| Left clean | **PASS** - restored to the config-defined idle (heater target 0 / power 0, fan target at resting 35.0, fan speed 0) |

Config facts captured: `heater_generic chamber_heater` - `max_temp: 80`, watermark control, `verify_heater`; `temperature_fan chamber_fan` - `max_temp: 80`, `target_temp: 35` (resting), watermark, `max_delta: 0.5`.

---

## Dryer Mode

A chamber appliance that can dry filament answers three backend questions:
`dryer_capabilities()` (a `DryerInfo`: supported, temperature range, longest run,
and `duration_step_min`, the granularity the firmware takes a length in),
`dryer_start_gcode(temp, minutes)` and `dryer_stop_gcode()`. All three default to
"no dryer", so only a backend with a drying surface overrides them. The running
cycle arrives through `parse_diagnostics()` like every other surface
(`drying_active`, `drying_remaining_s`, `drying_target_c`, `drying_duration_min`).

| Backend | Dryer |
|---------|-------|
| Stock Panda Breath | `PANDA_BREATH_DRY_START TEMP= HOURS=` / `PANDA_BREATH_DRY_STOP`; 35-60°C, whole hours 1-12. Status from `filament_drying_active`, `filament_temp`, `filament_timer` (hours), `remaining_seconds` |
| DragonBreath | None. The glue exposes no drying command or status, though the appliance itself can dry |
| Generic `heater_generic` | None. A hold-N°C-for-M-hours loop on a plain heater would be a deliberate new UX, not a side effect of the heater panel |

`TemperatureController` owns the actions (`start_chamber_drying`,
`stop_chamber_drying`) and clamps every request through
`DryerInfo::clamp_temp` / `clamp_duration`, the same clamp the modal's preset labels
and the AMS environment overlay use, so the value shown is the value sent. A start
is refused while a job holds the machine (`allows_during_print` is false for the
stock cycle).

**Nothing waits on the target.** An appliance alone often plateaus below the
drying temperature, especially with the bed off, so the readout pairs the live
chamber temperature with the target and the appliance's own `remaining_seconds`
ends the cycle. `DryerInfo::is_at_temp()` has no caller on this path.

`remaining_seconds` is not a live countdown from the start: on the U1 rig a
45°C/1h run reported `filament_drying_active: true`, `work_mode: 3`,
`filament_timer: 1` and `remaining_seconds: 0` for all seven minutes watched,
including after the chamber reached the 45°C target. The module updates the field only when the device
sends one. The readout therefore omits the countdown while it reads 0, and nothing
may treat 0 during an active run as "finished"; `filament_drying_active` is the
only end signal.

**Bed assist.** `start_chamber_drying(..., heat_bed)` also sets the bed to
`chamber_dryer_bed_assist_c()`: 70°C, capped at the bed's ceiling. Spools may sit on
the bed during a run, and a spool in contact with the bed must not be held above its
drying temperature: plastic spool flanges soften around 60-70°C. Drying a spool placed
on the bed on purpose is a separate feature ([BED_DRYING.md](BED_DRYING.md)). The controller
observes `chamber_dryer_active` and turns the bed off when the cycle ends on the
appliance's side (only after it has seen the cycle running, so the idle frames
before the appliance picks up the start end nothing), on Stop, and on a refused
start. It leaves the bed alone if a job holds the machine by then, or the bed
target is no longer the one it set. It never moves any axis.

**Idle timeout.** A dry run moves nothing, so Klipper's `idle_timeout` would fire
mid-run and run its gcode (`TURN_OFF_HEATERS` and `M84` on most printers, 300 s on the
U1), zeroing the bed assist and the appliance's own `heater_generic`. The start reads
`idle_timeout.timeout` from `configfile` (Klipper's default 600 when the section is
absent) and sends `SET_IDLE_TIMEOUT TIMEOUT=<run seconds + 1800>`; every end path above
sends the configured value back, unless a print owns the machine by then. When the
configfile cannot be read nothing is held, since there would be no value to restore.
The hold applies with or without the bed assist.

Measured on the U1 (stock firmware, bed assist at 70°C): without the hold,
`idle_timeout` fired five minutes after the start, the bed target went to 0 and the
appliance left its run (`work_mode` 3 to 2, `work_on` false,
`filament_drying_active` false). With `SET_IDLE_TIMEOUT` held, both ran on
untouched past seven minutes. With the bed assist the chamber climbed 25 to 40°C in
five minutes and held 44-45°C.
