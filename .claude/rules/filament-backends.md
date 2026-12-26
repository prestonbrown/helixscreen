---
paths:
  - "src/printer/ams_*"
  - "include/ams_*"
  - "src/printer/filament_*"
  - "include/filament_*"
  - "include/lane_*"
  - "src/printer/lane_*"
---
# Filament Systems

Read `docs/devel/FILAMENT_MANAGEMENT.md` before touching a backend: the multi-backend
architecture, slot metadata, filament-op dispatch, endless spool, mock mode, and the
add-a-backend guide. One leaf doc per backend (`docs/devel/FILAMENT_BACKEND_*.md`)
carries its protocol, data sources, G-code commands, topology and capability table.

- **A backend plans, the engine acts.** It derives from `AmsEngineBackend` and fills `plan_job_locked()`
  and `plan_edit_locked()`; it never sends an operation, shows itself busy, counts a timeout or
  repeats a check by hand. What two backends would decide the same way goes in the engine
  (`FILAMENT_MANAGEMENT.md` § "Adding a filament backend").
- Jobs, edits, dryers: `ams_engine_backend.*`. Moonraker, homing, the started/idle/printing check
  (`ready_for_locked()`), lane records: `ams_subscription_backend.*`.
- `AmsState` never names a backend; vendor knowledge stays inside its `AmsBackend*`
  class (`.claude/rules/vendor-abstraction.md`).
- **CFS on K1:** read `docs/devel/printer-research/CREALITY_CFS_K1_INTERNALS.md` first. `BOX_*` command
  semantics, deferred-failure and resume traps, staged loading, serial timeouts.
- **MedusaHC is not a backend.** `AmsBackendToolChanger` drives it, with or without
  klipper-toolchanger (optional). Swaps go through the machine's own `T<n>` / `DROP_TOOL`;
  the dock sensors (`pin_watch`, `medusahc`) are the carriage truth; a servo feeder holds
  the filament: `docs/devel/FILAMENT_BACKEND_MEDUSAHC.md` with
  `docs/devel/FILAMENT_BACKEND_TOOLCHANGER.md`.
- Slot metadata store: `docs/devel/FILAMENT_SLOT_METADATA.md`. The public wire format
  is `docs/specs/filament_slots.md`.
- **Filament boxes (heated and passive) are their own subsystem:**
  `docs/devel/FILAMENT_ENVIRONMENT_ZONES.md` before touching `ams_environment_zone.*`,
  `ui_zone_presentation.*`, or either environment overlay. Dryer commands and the
  `DryerInfo` contract stay in `docs/devel/FILAMENT_MANAGEMENT.md` § Dryer / Box-Heater
  Control.
- Printer **chamber** heaters are unrelated to filament boxes: `docs/devel/CHAMBER_HEATER.md`.
