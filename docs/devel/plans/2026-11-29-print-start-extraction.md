# Print-start extraction: design and the TickOutcome note

Status: design only, nothing implemented. Written 2026-11-29 against main at 20890eb0e8 for
the maintainer to decide whether to start. This code starts real prints on real printers,
so every step below names what it could break on a machine and what already pins it.

The goal is narrow. The decisions that start a print (which route a start takes, whether a
late acknowledgment may still start a job, when Preparing ends) move out of `src/ui` into
small pure functions under `src/print`, where tests reach them without a display and the
layering gate can see them. The widgets, modals and navigation stay where they are.

## 1. What the three classes do today

Counts are from the tree at 20890eb0e8. "lv_ calls" counts every `lv_*(` token; most are
`lv_tr` (a translation lookup, not widget work), so each row also says what the real
LVGL use is.

| File | Lines | lv_ calls | Real LVGL and UI use | Locks |
|---|---|---|---|---|
| `src/ui/print/ui_print_preparation_manager.cpp` (+ 1,185-line header) | 2,857 | 32 (18 `lv_tr`) | 10 subject reads and writes, one `lv_timer` (macro-analysis retry), 11 `BusyOverlay` calls, 29 toast sites | none |
| `src/ui/print/ui_print_start_controller.cpp` (+ 598-line header) | 2,249 | 28 (14 `lv_tr`) | `can_print_subject_`, gate modals, `nav::go_back`/`is_on_top`, one stall `lv_timer`, 16 toast/modal/nav sites | none |
| `src/print/print_start_collector.cpp` (+ 1,317-line header) | 3,768 | 69 (33 `lv_tr`) | 28 `lv_subject_get_int` reads of `PrinterState`, the `lv_timer` that drives the tick | 85 lock sites on `state_mutex_` |

### PrintPreparationManager (`src/ui/print`, owned by the file detail view)

One instance per `PrintSelectDetailView`
(`include/ui_print_select_detail_view.h#prep_manager_`); a queued start borrows one through
`src/ui/print/queued_job_start.cpp`. Its responsibilities, in file order:

| Responsibility | Where | Touches |
|---|---|---|
| Option rows and their state, the pre-print estimate subject | `get_option_state` to `publish_macro_option_count` (~500 lines) | subjects, `PrinterState`, the predictor |
| PRINT_START macro analysis | `src/ui/print/ui_print_preparation_manager.cpp#analyze_print_start_macro_internal` (108) | Moonraker, an `lv_timer` retry |
| Scan cache and start waiters | `src/ui/print/ui_print_preparation_manager.cpp#request_scan` (154), `keep_scan`, `when_ready_to_start`, `notify_start_waiter` (~330 total) | HTTP download, `HttpExecutor`, files |
| The start decision | `src/ui/print/ui_print_preparation_manager.cpp#start_print` (260) | Moonraker (`execute_gcode`, timelapse), the collector, toasts |
| Pre-start block and skip params | `collect_pre_start_gcode_lines`, `collect_macro_skip_params`, `pre_start_block` (~700 with the option helpers) | the printer database options |
| The late-acknowledgment guard | `src/ui/print/ui_print_preparation_manager.cpp#continue_print_start` (80), `begin_pre_start_completion_wait` (60) | the preparing epoch subject, the idle-timeout subject |
| Rewrite routes | `modify_and_print` (95), `modify_and_print_with_remap` (96), `src/ui/print/ui_print_preparation_manager.cpp#rewrite_and_print` (183), `src/ui/print/ui_print_preparation_manager.cpp#start_staged_print` (179) | download, local rewrite, upload, plugin edits, temp files, `BusyOverlay`, HTTP-thread callbacks |
| Archive (.3mf) plates and the direct start | `print_archive_plate`, `archive_route`, `src/ui/print/ui_print_preparation_manager.cpp#start_print_directly` (76) | `print_3mf::Route`, `printer.print.start` |

### PrintStartController (`src/ui/print`)

| Responsibility | Lines | Touches |
|---|---|---|
| Setup, `initiate`, the busy refusals | ~135 | subjects, toasts |
| Dispatch: `src/ui/print/ui_print_start_controller.cpp#execute_print_start` (244) and `send_backend_preprint_then` (93) | ~405 | `begin_preparing`, navigation, `IPrintRouting`, timelapse, material Z offset |
| Reprint (`reprint_impl`, `start_reprint`, the stall watchdog) | ~440 | file reads, an `lv_timer`, the preparing epoch |
| Gate pipeline driver (`run_gates_from` 121, `on_gate_*`) | ~290 | the gate modals; the gates themselves are already pure in `src/printer/print_start_checks.cpp` |
| Tool-map remap and restore (`src/ui/print/ui_print_start_controller.cpp#apply_filament_remaps` 190, the restore observers, `persist_remap_state`, `recover_pending_remap`) | ~915 | `AmsState`, lifecycle observers, a JSON file that survives restarts and updates |

### PrintStartCollector (`src/print`, owned by MoonrakerManager, replaced on printer switch)

| Responsibility | Approx. lines | Thread |
|---|---|---|
| Lifecycle and arming (`start`, `stop`, `reset_run_locked`, printer-announced starts) | ~610 | main |
| Position samples and the purge-shape check | ~135 | main (tick) |
| The tick, `src/print/print_start_collector.cpp#check_fallback_completion` | 482 | main (tick) |
| Console ingestion (`on_gcode_response` 164, `handle_probe_line` 154) | ~390 | WebSocket |
| Status, macro, phase-object and plan signals | ~640 | WebSocket |
| Phase publication (two `update_phase` overloads, `relabel_heating_phase`) | ~180 | both |
| Heater-wait lines and start-block steps (Moonraker queries) | ~420 | both |
| Progress, ETA, checklist (`update_eta_display` 212) | ~420 | main (tick) |
| Predictor, history, thermal rates (Config writes queued to main) | ~340 | both |

The tick is one `lv_timer` in `src/print/print_start_collector.cpp#"collector->check_fallback_completion();"`,
which runs five calls in a fixed order: `update_eta_display`, `check_printer_start_retirement`,
`check_purge_shape`, `check_fallback_completion`, `flush_deferred_start_block_step`.

### Why the layering gate does not catch this

`scripts/check_layering.py#"LAYERS = ("` judges include edges only. `src/ui` sits above
everything, so workflow code filed there can include any state or network header and the
gate has nothing to say. `lvgl.h` belongs to no layer either, which is why the collector in
`src/print` already calls subjects and timers without a finding.

## 2. The TickOutcome note: what `check_fallback_completion` decides

The name undersells it. Of its decisions, only three end the pre-print (backstop, timeout,
ceiling). The rest choose the phase label shown during Preparing. The other completion
signals (layer edge, first extrusion) are not here at all: they run from observers in
`src/application/moonraker_manager.cpp#maybe_complete_preprint`.

### Stages, in execution order

| # | Stage | Inputs | Outcomes | Exits the tick? |
|---|---|---|---|---|
| 0 | Gate | `active_`, `fallbacks_enabled_`, `current_phase_` | inactive, already complete | yes |
| 1 | Read temps | four temp subjects; writes the `cached_*` atomics and seeds `frame_*_target_` | none | no |
| 2 | Activity | `heater_climbed()` on bed and nozzle (mutates the high-water marks) | `note_inferred_activity()` | no |
| 3 | Backstop | elapsed, `held_for_`, predicted total | Backstop: COMPLETE | yes |
| 4 | Weights | targets vs `weights_*_target_`, first measured rate | `compute_predicted_weights()`, `last_remaining_ = 0` | no |
| 5 | Proactive | `real_signal_seen_`, phase, `homed_axes`, bed/nozzle heating (5C band) | enter Homing, hold Homing, Heating Bed, Heating Nozzle, Initializing, nothing | yes, on every outcome but nothing |
| 6 | Heater correction | `wait_shown`, phase, heating flags, nozzle climb | relabel to bed or nozzle, mesh-to-nozzle relabel, nothing | no |
| 7 | Heater wait | report time vs 3s gap, 2C at-target per heater, chamber temp, target, device wait, refusal, the wait line, two timestamps | end the wait; or request the wait line, pick the heater, relabel or hold | no |
| 8 | Chamber flag | `heater_wait_shown_`, phase, stage 7's heater | `set_print_start_chamber_wait()` | no |
| 9 | Silent progression | profile entries, time since temps ready, phase | zero or more `update_phase()` calls, one per due entry | no |
| 10 | Mesh hold | `mesh_probing_locked()` | hold: no timeout | yes |
| 11 | Timeout | elapsed vs deadline (predicted x1.5, else 300s), temps at target (2C, nozzle target set, neither cooling), 90s quiet, no live step | Timeout: COMPLETE | yes |
| 12 | Ceiling | elapsed minus `held_for_` vs ceiling (max(1800s, predicted x2.5)), 90s without a matched line | Ceiling: COMPLETE | yes |

### The ten lock sections

The 1.2 plan said nine; there are ten `lock_guard`s in the body today, plus the locks inside
`update_phase`, `relabel_heating_phase`, `note_inferred_activity`, `end_heater_wait` and
`request_wait_line`. Each section reads state a WebSocket-thread signal may have changed
since the previous one, so they are separate on purpose.

| Section | Stage | Reads | Writes |
|---|---|---|---|
| 1 | 0 | phase, `heater_wait_shown_`, start time, predicted total, `held_for_` (and the unused `print_start_detected_`) | none |
| 2 | 7 | wait report time, at-target per heater | none |
| 3 | 7 | none | `forget_wait_line_locked()` |
| 4 | 7 | `heaters_ready_wait_since_`, `wait_line_` | `heaters_ready_wait_since_` |
| 5 | 7 | `heater_wait_shown_`, phase, `wait_heater_arrived_at_`, report time | `wait_heater_arrived_at_` |
| 6 | 8 | `heater_wait_shown_`, phase (after stage 7's relabel) | none |
| 7 | 9 | phase, once per due entry (after the previous entry's `update_phase`) | none |
| 8 | 10 | mesh probing | none |
| 9 | 11 | at-target per heater | none |
| 10 | 11, 12 | last signal, hold-until, last inferred activity | none |

Sections 6 and 7 read what the tick itself just wrote. That is the reason a single snapshot
at the top cannot replace them without changing behavior.

### The pure shape

New header `include/print_start_tick.h`, implemented in `src/print/print_start_tick.cpp`,
no LVGL, no locks, no clock reads: every time is an argument.

```cpp
namespace helix::print_start {

using Clock = helix::sim::SimulatedClock;

/// Where a tick ended, for the log and for tests. The caller acts on the verdicts below.
enum class TickOutcome {
    Inactive, AlreadyComplete, Backstop, ProactiveEnteredHoming, ProactiveHeldHoming,
    ProactiveHeatingBed, ProactiveHeatingNozzle, ProactiveInitializing,
    MeshProbingHold, Timeout, Ceiling, Continued,
};

struct CompletionInputs {
    Clock::duration elapsed{};           ///< now - printing_state_start_
    Clock::duration held_for{};          ///< time a declared hold covered
    Clock::duration quiet_for{};         ///< since max(signal, hold, inferred activity)
    Clock::duration signal_quiet_for{};  ///< since max(signal, hold)
    float predicted_total_s = 0.0f;
    bool mesh_probing = false;
    bool temps_at_target = false;        ///< nozzle target set, neither cooling, both within 2C
    bool in_live_step = false;
};

enum class CompletionVerdict { None, MeshProbingHold, Timeout, Ceiling };

[[nodiscard]] std::chrono::seconds preprint_ceiling(float predicted_total_s);
[[nodiscard]] bool backstop_due(Clock::duration elapsed, Clock::duration held_for,
                                std::chrono::seconds ceiling);
[[nodiscard]] CompletionVerdict classify_completion(const CompletionInputs& in);

struct ProactiveInputs {
    bool real_signal_seen = false;
    PrintStartPhase current = PrintStartPhase::IDLE;
    std::optional<std::string_view> homed_axes;  ///< nullopt when the subject has no string
    bool bed_heating = false;                    ///< below target by more than 5C
    bool nozzle_heating = false;
};

enum class ProactiveVerdict {
    NotApplicable, NoChange, EnterHoming, HoldHoming, HeatingBed, HeatingNozzle, Initializing,
};

[[nodiscard]] ProactiveVerdict classify_proactive(const ProactiveInputs& in);

/// Stage 6. nullopt: no relabel.
[[nodiscard]] std::optional<PrintStartPhase>
classify_heater_correction(PrintStartPhase current, bool wait_shown, bool bed_heating,
                           bool nozzle_heating, bool nozzle_climbed);

/// Stage 7, one function per lock section so the caller keeps each section's lock.
[[nodiscard]] PrintStartPhase guess_waited_heater(bool nozzle_short, bool bed_short,
                                                  bool chamber_waiting);
struct RelabelPermit { bool may_relabel; Clock::time_point heater_arrived_at; };
[[nodiscard]] RelabelPermit permit_wait_relabel(bool named, bool wait_shown,
                                                PrintStartPhase waited_on,
                                                PrintStartPhase current,
                                                Clock::time_point heater_arrived_at,
                                                Clock::time_point last_report,
                                                Clock::time_point now);

/// Stage 9: the next due entry index, or nullopt. The caller loops, re-reading the phase.
[[nodiscard]] std::optional<size_t>
next_silent_entry(const std::vector<PrintStartProfile::SilentPhaseEntry>& entries, size_t from,
                  long since_ready_s);

} // namespace helix::print_start
```

`check_fallback_completion()` keeps its name, its ten lock sections and every side effect,
fills these inputs where it computes them today, and returns `TickOutcome` instead of
`void` (the timer ignores it; tests read it). `ProactiveVerdict` keeps `homed_axes` as a
view because the subject's string outlives the call; the caller must not store it.

## 3. Target shape

What moves to `src/print`:

- `print_start_tick.{h,cpp}`: section 2, pure.
- `print_start_route.{h,cpp}`: the start decision and the acknowledgment guard, pure:

```cpp
enum class StartRoute { RefuseNoApi, RefuseNoScan, PreStartBlockFirst, Rewrite, Direct };
struct StartRouteInputs {
    bool has_api, has_scan, start_acts_on_scan, has_pre_start_gcode;
    bool has_ops_to_disable, has_macro_skip_params, can_modify;
};
[[nodiscard]] StartRoute plan_start_route(const StartRouteInputs& in);

enum class AckVerdict { Abandoned, RetiredEpoch, Stale, Proceed };
[[nodiscard]] AckVerdict judge_pre_start_ack(bool armed_at_start, bool has_preparing_job,
                                             int sent_epoch, int current_epoch,
                                             std::chrono::steady_clock::time_point sent_at,
                                             std::chrono::steady_clock::time_point now);
```

  `Direct` with modifications that cannot be applied is still `Direct`; the caller warns
  first, as `warn_modifications_dropped` does today. `continue_print_start`'s tail (ops empty,
  can modify, else warn) is the same three-way rule and calls the same function.
- `print_start_executor.{h,cpp}` (late steps only): the staged and direct starts, owned by the
  `PrintPreparationManager` instance that owns it today. No new singleton.

The interface the UI implements, in `include/print_start_presenter.h` (state layer):

```cpp
class PrintStartPresenter {
  public:
    virtual ~PrintStartPresenter() = default;
    virtual void show_busy(const char* label) = 0;                       // main thread
    virtual void busy_progress(const char* stage, size_t done, size_t total) = 0; // any thread
    virtual void hide_busy() = 0;                                        // main thread
};
```

Errors need no new interface: toasts already reach the state layer through `NOTIFY_*` and
`helix::Notice` (`include/core/error_reporting.h`). Navigation needs none either: the
start-confirmed and failed callbacks already go back to the controller, which owns the
unwind. Gate questions that wait for an answer stay in the controller, since
`include/notice.h#publish_ui_request` returns nothing by design.

Existing seams to reuse, not rewrite:

| Seam | What it already owns |
|---|---|
| `src/printer/print_start_checks.cpp` | every pre-print gate, pure over a `PrintStartContext` |
| `include/print_start_inputs.h` | the file half of the gates, for a start with no file view |
| `include/ams_print_routing.h#IPrintRouting` | vendor pre-print gcode, remap refusal, start notification |
| `include/print_start_params.h#"PrintStartParams start_request_params("` | the tool map and plate a `printer.print.start` carries |
| `include/print_3mf.h#Route` and `include/gcode_edit_list.h#"EditTransport choose_edit_transport("` | archive routes and the plugin-or-local rewrite choice |
| `PrinterPrintState::begin_preparing` / `retire_preparing` and the preparing epoch | job intent; the epoch is the only correct cancel test |

What stays in `src/ui`: option rows and their subjects, the detail view's ownership of the
manager, `BusyOverlay` (as the presenter's implementation), the gate modals, navigation
and its unwind (`nav::is_on_top` before `go_back`), `can_print_subject_`, and for now the
whole remap/restore and reprint blocks (section 7).

## 4. Steps

Each step is one commit that lands alone, runs only its tags while building, and goes
through the normal batch finish. Steps 1 to 7 are pure extractions: the same inputs reach
the same calls in the same order. Write the table test first, break one row by hand, see it
go red, restore.

| # | Commit | Could go wrong on a printer | Pinned by |
|---|---|---|---|
| 1 | `print_start_tick`: `preprint_ceiling`, `backstop_due`, `classify_completion`; the two completion sites call them. Exact-boundary table rows (`>` vs `>=`, `held_for` clamped to one ceiling, no prediction) | Preparing ends early on a long K2 Plus start (~1140s) or never ends on a stuck heater | `[timeout]` (24), `[ceiling]` (7), new `[print_start_tick]` |
| 2 | `classify_proactive`; stage 5 calls it, keeping each early return | Homing and heating labels flicker or regress on K1C/AD5M, where proactive is the only source | `[proactive]` (6), `[heating]`, `[snapmaker]` (proves it stays silent once real signals arrive) |
| 3 | `classify_heater_correction` for stage 6 | A K2 M109 latch shows Nozzle while the bed is the long pole | `[heater_correction]`, `[k2]` |
| 4 | `guess_waited_heater` and `permit_wait_relabel` for stage 7, inside the existing sections 4 and 5 | Wrong heater named during a wait, chamber label stuck on or off | `[heater_wait]` (25), `[chamber_wait]` (6), `[wait_line]` (7) |
| 5 | `next_silent_entry` for stage 9, the loop and its per-entry phase re-read unchanged | Silent macros skip or repeat a step label (Voron, COSMOS) | `[silent_voron]` (11), `test_print_start_profile_vendors.cpp` |
| 6 | `check_fallback_completion` returns `TickOutcome`; the fixture's `tick_fallbacks()` exposes it | none (the timer ignores the value) | all 60 cases that call `tests/test_helpers/print_start_collector_fixture.h#tick_fallbacks` |
| 7 | `print_start_route`: `judge_pre_start_ack` used by `continue_print_start`; `plan_start_route` used by `start_print` and `continue_print_start` | A cancelled job relaunches when a backed-up ack arrives, or a slow wanted pre-start block (a K2 mesh, ~494s) drops its print | `[stale]` (4), `[preparing_cancel]`, `test_pre_start_timeout_gate.cpp` (`[pre_start]`), `[plugin_gate]`, `[print_preparation]` (86) |
| 8 | Collector tick reads its subjects through one `read_tick_inputs()` member; the stages take values | A reading taken at a different point in the tick (for example after the weights recompute) | the step 1 to 6 tags |
| 9 | `PrintStartPresenter`; `PrintPreparationManager` implements it with `BusyOverlay`; the rewrite code calls the presenter instead of `BusyOverlay` | The overlay stays up over Stop during a firmware start sequence, or progress is pushed from the HTTP thread unmarshaled | `[remap]`, `[plugin_server_edits]`, `[lifetime]`, `[preparing]` |
| 10 | `print_start_executor`: move `rewrite_and_print`, `start_staged_print`, `start_print_directly`, `print_archive_plate` and their epoch helpers behind the presenter, with their own `AsyncLifetimeGuard` | A use-after-free on a printer switch mid-upload, a temp copy left on the printer, a start sent for a withdrawn job, a plate started under the archive's name | `[print_preparation]`, `test_print_three_mf_route.cpp` (`[three_mf]`), `[print_3mf]`, `[print_start_params]` |
| 11 | `send_backend_preprint_then` becomes a free function over `IPrintRouting` and `IMoonrakerAPI` in `src/printer`, taking its abort and failure callbacks | The U1 config send lands after `PRINT_START` (its firmware errors mid-print), or a refusal starts the print anyway | `test_snapmaker_preprint_gcode.cpp` (`[snapmaker][preprint]`), `[print-start][filament-gate]`, `test_ams_backend_cfs_5.cpp` (`[cfs]`), `test_start_macro_remap.cpp` |

Steps 8 to 11 change where code lives and which object owns a callback; they are not
byte-identical and each needs its own review. Step 10 is the riskiest by far, then step 11.

## 5. Hardware verification

Unit tests drive the mock; none of them proves the order of real sends. Every print on a
device follows the usual rule (camera snapshot, then the maintainer confirms the plate is
clear; never open the U1 camera while it prints).

| Printer | Its own route | Steps that touch it | Check |
|---|---|---|---|
| Snapmaker U1 | Always sends print config before the start (`include/ams_backend_snapmaker.h#"t.requires_preprint_send = true"`); narrates its phases, so proactive must stay silent | 2, 4, 11, and 10 when an option rewrites | one start with a remap and one without: the config send precedes `PRINT_START` in the console; the phase list matches a pre-change capture |
| Creality K2 (Plus) | Pre-start gcode from the database (`LOAD_AI_RUN`, `PREPARE`), CFS pre-send when `include/ams_backend_cfs.h#"t.requires_preprint_send = fork_print_map_"`, the plugin rewrite | 1, 3, 4, 7, 10, 11 | one start with a forced bed mesh (long pre-start block), then one cancelled during that block: the first prints, the second does not relaunch |
| FlashForge AD5X (Forge-X port of Z-Mod) | The tool map as `printer.print.start` `tools` (`include/ams_backend_ad5x_ifs.h#"print_start_params(const std::map<int, int>& tool_slots) const override"`), native .3mf plates, low RAM | 2, 5, 10, 11 | one multi-color start and one .3mf plate start: the tool map and `plateindex` reach the start; Forge-X profile phases match a capture |
| K1C or AD5M | Proactive labels; the streaming rewrite on ~108MB | 2, 9, 10 | one start with a disabled embedded step: the rewrite streams, labels advance in order |

Steps 1, 3 to 6 and 8 can land on their tags and a mock run; their hardware check is the
next ordinary print on the K2 and the U1. Steps 7, 10 and 11 should not land before their
row's check passes.

## 6. What not to do

These look like cleanup and each changes behavior.

- **Do not merge the two `update_phase` overloads**
  (`src/print/print_start_collector.cpp#"void PrintStartCollector::update_phase(PrintStartPhase phase, const char* message,"`
  and the `std::string` one). One takes predictor progress, the other enforces monotonic
  sequential progress capped at 95.
- **Do not fold the ten lock sections into one snapshot.** Sections 6 and 7 read what the
  tick just wrote, and `relabel_heating_phase` re-checks the phase under its own lock so a
  WebSocket signal that moved on is never regressed.
- **Do not unify the two temperature tolerances.** Heating is "more than 5C short"
  (`kTempToleranceDecidegrees`); at target is "within 2C"
  (`src/print/print_start_collector.cpp#heating_target_reached_locked`). Both are pinned.
- **Do not reorder the five tick calls** in the timer callback.
- **Do not replace the preparing epoch with elapsed time**, nor drop the 3-minute bound that
  applies only when no epoch was captured. Elapsed time cannot tell a late ack from a slow
  wanted macro.
- **Do not move `BusyOverlay::hide()` after the start answer** in `start_staged_print`. Some
  firmware answers the start only after its whole start sequence; the overlay would cover
  Stop for all of it.
- **Do not drop `bypass_busy_gate`** on the pre-start send
  (`src/ui/print/ui_print_preparation_manager.cpp#start_print/"bypass_busy_gate"`): a queued
  send never fires the continuation that starts the job.
- **Do not read `start_params_` anywhere but the start itself.** It is consumed with
  `std::exchange` at the send so a later start cannot inherit it.
- **Do not apply timelapse in the controller**; `start_print` owns it in both directions.
- **Do not make the U1 pre-send conditional on a remap.** It also suppresses a spurious-feed
  runout.
- **Do not rename `check_fallback_completion` in a moving commit.** 105 test references and
  the fixture use the name; a rename, if wanted, is its own commit.
- **Do not name a printer in the new modules.** Every vendor difference above already comes
  from a profile, a database row or a backend trait.

The unused `print_start_was_detected` read in section 1 can go in step 1; it is the only
deletion in steps 1 to 7.

## 7. Open questions for the maintainer

1. **A probable data race, found while reading, not proven by a test or TSAN.** Stage 4
   writes `last_remaining_ = 0` with no lock
   (`src/print/print_start_collector.cpp#check_fallback_completion/"last_remaining_ = 0"`),
   while `update_phase`, which also runs on the WebSocket thread, writes it under
   `state_mutex_`. Fix it before step 1 as its own commit, or leave it?
2. **Proactive updates have no compare-and-set.** Stage 5 calls `update_phase` from the
   section 1 snapshot, so a real signal arriving in between can be overwritten by a heating
   label. Separate fix, or accepted?
3. **Should the layer-edge and first-extrusion completion move into `print_start_tick`** so
   every completion rule lives in one file, or stay as observers in `MoonrakerManager`?
4. **What does "no LVGL in `src/print`" mean?** The collector already uses subjects and an
   `lv_timer`. If the goal is "no widgets", step 9 can add a `CLEARED_PAIRS` row for
   `("print", "ui_busy_overlay.h")`. If it is "no LVGL", the tick timer needs a seam too.
5. **Do remap/restore (~915 lines) and reprint (~440) move at all in 1.2?** They change
   the printer's persistent lane table and survive restarts; moving them needs a session on
   every multi-material printer. This plan leaves them.
6. **Main only?** This plan assumes nothing here is ported to the 1.1 line.
7. **Should the step list become a GitHub issue**, since planned work lives in issues, with
   this file deleted by the last landed step?
