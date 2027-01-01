# Print Control Buttons

## Overview

`PrintControlButtons` is a singleton controller that centralizes the
pause/resume and stop button logic for an active print. It owns the LVGL
subjects those buttons bind to, drives them from a pure view function, observes
print state to keep them in sync, and runs an optimistic "pending action" state
machine so a tap is acknowledged instantly while the RPC is in flight.

The same buttons appear on the full print-status panel, on the control buttons home
widget, and inside the print status home widget. All bind to the same global subjects with
no duplicated state.

### Key files

| File | Contents |
|------|----------|
| `include/print_control_buttons.h`, `src/ui/print/print_control_buttons.cpp` | The controller: owned subjects, dispatch, observer, pending-action machine |
| `include/print_control_view.h`, `src/ui/print/print_control_view.cpp` | `compute_control_button_view()` - the pure, LVGL-free view function |
| `src/ui/panel_widgets/control_buttons_widget.{h,cpp}` | The home widget: picks its layout for its size |
| `ui_xml/components/panel_widget_control_buttons.xml` | The widget's XML layout + bindings, also embedded by `panel_widget_print_status.xml` |
| `src/ui/print/ui_panel_print_status.cpp` | Delegates paused-overlay visibility to the controller |

---

## Owned Subjects

The controller owns five global subjects, registered into the global XML scope
so any layout can bind to them by name:

| Subject | Type | Initial | Purpose |
|---------|------|---------|---------|
| `print_control_primary_icon` | string | pause MDI glyph | Icon for the primary (pause/resume) button |
| `print_control_primary_label` | string | `"Pause"` | Primary button label (English, run through `lv_tr()`) |
| `print_control_primary_enabled` | int | 0 | Enable gate for the primary button |
| `print_control_stop_enabled` | int | 0 | Enable gate for the stop button |
| `print_pending_action` | int | 0 | In-flight optimistic action (`PendingAction` cast to int) |

### Ownership & lifecycle

The subjects are created in `init_subjects()`, which runs during global subject
initialization (idempotent; guarded by `subjects_initialized_`). The controller
observes the language, to translate the primary label again, and four `PrinterState` subjects (`print_state_enum`, `print_lifecycle`,
`preparing_start`, `preparing_epoch`), each through `observe<int>()` carrying
PrinterState's subjects lifetime token (`get_subjects_lifetime()`), so a
`deinit_subjects()` cycle on PrinterState cannot leave a dangling observer.

Cleanup self-registers with `StaticSubjectRegistry` inside `init_subjects()`,
co-locating init and teardown: the deinit lambda `release()`s all five observers
(not `reset()`: it runs before `lv_deinit()`, while the observed subjects are
already being torn down by their owner) and calls `teardown_subjects()`
(`src/ui/print/print_control_buttons.cpp#init_subjects`).

The two click callbacks (`on_print_control_primary`, `on_print_control_stop`)
are registered as XML event callbacks in the same init.

---

## The Pure View Function

All of the "what should the buttons look like" logic lives in a stateless
function with **no LVGL dependency** - which makes it trivially unit-testable
(`print_control_view.cpp`):

```cpp
enum class PendingAction : int { None = 0, Pausing = 1, Resuming = 2 };

struct ControlButtonView {
    const char* primary_icon  = kControlIconPause;  // MDI glyph pointer
    const char* primary_label = "Pause";            // English; caller runs lv_tr()
    bool        primary_enabled = false;
    bool        stop_enabled    = false;
    StopRoute   stop_route      = StopRoute::Abort; // which mechanism Stop uses
};

struct ControlButtonInputs {
    helix::PrintJobState job_state = helix::PrintJobState::STANDBY;
    PrintState lifecycle = PrintState::Idle;
    bool has_preparing_job = false;
    PendingAction pending = PendingAction::None;
    bool pause_available = false;
    bool resume_available = false;
    bool cancel_available = false;
    bool start_sent = false;        // the preparing job's start went to the printer
    bool cancel_requested = false;  // a cancel is in flight, unanswered
    bool printer_announced_start = false;  // printer_side_pre_start() with no preparing job of ours
};

ControlButtonView compute_control_button_view(const ControlButtonInputs& in);
```

The inputs are a struct rather than positional parameters because the row is
gated on **two** axes - the printer's job state and the UI lifecycle - and a
defaulted trailing bool is exactly the shape that silently drops a dimension at
one call site.

Logic:

```cpp
const bool printer_has_the_job = helix::printer_has_job(in.job_state);
const bool preparing = (in.lifecycle == PrintState::Preparing);

const bool unclaimed = in.has_preparing_job && !printer_has_the_job;
if (unclaimed)
    v.stop_route = in.start_sent ? StopRoute::CancelSentStart : StopRoute::RetirePreparing;
const bool printer_started =
    in.printer_announced_start && !in.has_preparing_job && !printer_has_the_job;
if (printer_started)
    v.stop_route = StopRoute::CancelSentStart;
v.stop_enabled = !in.cancel_requested &&
                 (unclaimed || printer_started || (printer_has_the_job && in.cancel_available));

const bool slot_ok = (in.job_state == PrintJobState::PAUSED) ? in.resume_available
                                                             : in.pause_available;
v.primary_enabled = printer_has_the_job && !preparing &&
                    in.pending == PendingAction::None && slot_ok;

switch (in.pending) {
case PendingAction::Pausing:  v.primary_icon = kControlIconHourglass; v.primary_label = "Pausing...";  break;
case PendingAction::Resuming: v.primary_icon = kControlIconHourglass; v.primary_label = "Resuming..."; break;
case PendingAction::None:
    if (in.job_state == PrintJobState::PAUSED) { v.primary_icon = kControlIconPlay;  v.primary_label = "Resume"; }
    else                                       { v.primary_icon = kControlIconPause; v.primary_label = "Pause";  }
    break;
}
```

### Why the lifecycle is an input (#798)

Affordance is a function of `PrintState` alone. It must not depend on whether
pre-print work runs **in front of** the job (a host-side forced bed mesh, where
`print_stats` still describes the previous job for minutes) or **inside**
Klipper's `PRINT_START` (where the job state already reads `printing`). The user
gets the same controls either way; only the mechanism differs, and that is hidden.

Keying on `job_state` alone cannot express this, because the two architectures
report different job states for the same user-visible moment:

| | Host-side pre-print | Firmware-side pre-print |
|---|---|---|
| Job state | STANDBY / COMPLETE | PRINTING |
| Pause | disabled | disabled (PAUSE mid-macro lands at the next print move) |
| Cancel | enabled, retires the preparing job (or cancels a sent start, below) | enabled, routes to `AbortManager` |

`stop_route` is computed here rather than at the call site so the button's
enablement and the handler's routing cannot disagree about which mechanism
applies:

| Route | When | What Stop does |
|---|---|---|
| `RetirePreparing` | preparing, no start in flight or accepted | `retire_preparing(Cancelled)`; every start send first checks its preparing epoch, so nothing reaches the printer |
| `CancelSentStart` | preparing, a start in flight or accepted, printer not reporting the job; or a start the printer announced itself with no preparing job of ours (`printer_side_pre_start()`, #2054), whose cancel goes out at once | Requests a cancel and disables Stop; the state table below decides when `printer.print.cancel` goes out and what settles it |
| `Abort` | the printer reports the job | `AbortManager` |

`CANCEL_PRINT` sent to an idle printer is worse than useless: it is answered at
once, and the start that follows prints. But once a start has been sent,
retiring locally stops nothing either. Some firmwares run the whole print-start
sequence inside `SDCARD_PRINT_FILE`, so `print_stats` stays idle while the
printer homes, heats and probes (prestonbrown/helixscreen#1890), and the start
RPC answers only once that sequence ends. Klipper cannot interrupt a running
macro, so the start sequence finishes either way.

**The ordering rule: `CANCEL_PRINT` goes out only after the start RPC has
answered OK.** Then the cancel always queues behind a start the printer has
actually received, whichever path sent it (plain `printer.print.start`, a staged
copy, the plugin's `print_edited` or `print_modified`, the on-screen rewrite
fallback). The cost: on a firmware whose start answers only after its sequence,
the cancel lands a round trip after the file starts rather than before its
first line, so the first commands of the file can run. A macro is one line to
`virtual_sdcard`, so if the file's first line calls the slicer's own start macro
(`START_PRINT ...`), that whole macro runs before the cancel lands: homing,
heating, possibly a bed mesh, and a purge line on the bed.

`PrinterPrintState` tracks the preparing job's start hand-over
(`PreparingStart`: `None` -> `InFlight` on send -> `Accepted` on an OK answer,
or back to `None` on a refusal, or `Unanswered` when the answer is lost). A
start whose RPC times out is held, not retired as failed
(`hold_unanswered_start()`, every start path's one rule): a start sequence
longer than the RPC ceiling is still running, and only the printer's own report
settles the job: `Confirmed` once it reports the job, or the preparing watchdog
(prestonbrown/helixscreen#1898). A dropped connection is held only while a
cancel is requested, since a start refused for a link that is down never
reached Moonraker; without one the start fails. A cancel sent while a start is
held queues behind it. `PrintControlButtons` tracks the cancel
(`CancelState`: `Idle`, `Requested`, `Sent`, `Answered`). Stop is disabled in
every state but `Idle`.

| Cancel state | Event | Next | Action |
|---|---|---|---|
| `Idle` | Stop confirmed, start `Accepted` or `Unanswered` | `Sent` | send `printer.print.cancel`; notify "Cancel sent" |
| `Idle` | Stop confirmed, start `InFlight` | `Requested` | notify "Cancel sent"; nothing goes to the printer yet |
| `Requested` | start answers OK (`Accepted`) | `Sent` | send `printer.print.cancel` |
| `Requested` | start loses its answer (`Unanswered`; job held) | `Sent` | send `printer.print.cancel`: it queues behind the start |
| `Requested` | the printer reports our job (retired `Confirmed`) | `Sent` | send `printer.print.cancel`: the printer has the start |
| `Requested` | start refused (`None`), job still preparing | `Idle` | `retire_preparing(Cancelled)`, no cancel sent |
| `Requested` | job retired any other way (start failed) | `Idle` | nothing: the job is gone and nothing reached the printer |
| `Sent` / `Answered` | job state `cancelled` / `complete` / `error` | `Idle` | retire as `EndedByPrinter` if still ours; the completion observer reports once |
| `Sent` | cancel answers OK | `Answered` | if the job state already reads terminal, settle now (no transition will come) |
| `Sent` | cancel answers with a real error | `Idle` | notify "Failed to cancel: ..."; Stop comes back |
| `Sent` | the client refuses the cancel before sending it (not connected) | `Idle` | notify "Failed to cancel: Not connected to printer"; Stop comes back |
| `Sent` | cancel times out or the connection drops | `Sent` (lost) | nothing: the cancel may still be queued, so only the job state settles it |
| `Sent` (lost) / `Answered` | printer holds the job (`printing` / `paused`) | same | arm the `kCancelConfirmMs` timer |
| `Sent` (lost) / `Answered` | confirm timer fires, printer still holds the job | `Idle` | warn that the printer kept printing; Stop routes to `Abort` |
| any but `Idle` | a different job starts preparing (new epoch) | `Idle` | drop the request |
| any | `set_api()` with a different API, or teardown | `Idle` | drop the request |

`standby` is never an answer: `SDCARD_PRINT_FILE` passes through it while
loading the file. `printing` while the cancel is out and unanswered is expected:
it waits behind whatever line the file is running. A `printing` report right
after the cancel's OK is not proof the cancel failed either: status notifications and RPC answers reach the main
thread through different queues, so a frame from before the cancel can land
after its answer. That is why `Answered` waits `kCancelConfirmMs` before it
judges a printer still holding the job.

`EndedByPrinter` leaves the heaters to the printer's own cancel gcode, the same
as `Abort`. A printer whose `CANCEL_PRINT` is `[pause_resume]`'s built-in, with
no `TURN_OFF_HEATERS`, keeps the start sequence's targets until Klipper's
`idle_timeout`.

Inputs → outputs at a glance:

- **Print state + pending action** decide icon and label.
- **Macro availability** (pause/resume/cancel configured?) gates the enable
  flags. A missing macro disables the relevant button.
- **A pending action disables the primary button** even when the macro is
  available - this prevents re-triggering while an RPC is in flight, and shows
  the hourglass + transitional label.

Icon constants: `kControlIconPause`, `kControlIconPlay`, `kControlIconHourglass`
(MDI glyphs, defined in `print_control_view.h`).

---

## Controller Wiring

### Observer on print_state_enum

```cpp
print_state_observer_ = observe<int>(
    get_printer_state().print_state().get_print_state_enum_subject(), this,
    [](PrintControlButtons* self, int) {
        self->settle_cancel_from_job_state(
            get_printer_state().print_state().get_print_job_state());
        if (self->pending_action_ != PendingAction::None)
            self->clear_pending_action();  // a real transition supersedes the optimistic state
        else
            self->recompute();             // macro availability may have changed
    },
    get_printer_state().get_subjects_lifetime());
```

The `print_lifecycle`, `preparing_start` and `preparing_epoch` observers
recompute too, after advancing the cancel state below: during a host-side
pre-start block the printer keeps reporting the previous job, so
`print_state_enum` alone would not re-evaluate for the whole window.

`recompute()` reads the current print state and the `StandardMacros`
availability, calls `compute_control_button_view()`, and copies the result into
the five subjects (`lv_subject_set_string` for icon/label, `lv_subject_set_int`
for the flags). It is the single place subjects are written.

### Dispatch

- **Primary button** (`handle_primary_button()`): if PRINTING, validates the
  `Pause` macro, calls `start_pending_action(Pausing)`, and executes the
  `Pause` macro with an error callback that clears the pending action on
  failure. If PAUSED, calls `request_resume()`, which runs the shared
  `dispatch_prepared_resume()` (prepare-for-resume → Resume chain) and clears
  pending on failure. When the chamber is above the firmware's alarm temperature in a
  cooling chamber mode, `request_resume()` first asks "Chamber too hot"
  (`chamber_air::chamber_too_hot_to_resume()`).
- **Stop button** (`handle_stop_button()`): shows a cancel-confirmation modal;
  on confirm, `confirm_stop()` switches on the view's `stop_route` (above), and
  the `Abort` route hands off to `AbortManager::start_abort()`, which owns its
  own progress UI.

**Every cancel affordance confirms.** The Stop button is not the only way to end a
print: the runout guidance dialog and the home "Filament Sensor" tile both offer
**Cancel Print** while paused, and a filament recovery dialog can offer a cancel too. All
route through the shared
`dispatch_cancel_print()` (`src/ui/print/ui_resume_dispatch.cpp`), which raises its own
confirmation before running the `Cancel` standard macro. Keep any new cancel
entry point on `dispatch_cancel_print()` rather than calling the macro directly, and
the confirmation comes with it.

Note the modal ordering that implies: the confirmation stacks *above* the runout
guidance dialog, which is itself a modal. `RunoutGuidanceModal::on_tertiary()`
deliberately does **not** hide on press - declining must return the user to the
guidance dialog with Load/Unload/Purge intact, so closing it is the confirmed
branch's job.

---

## Optimistic Pending-Action State Machine

When the user taps pause or resume, the controller immediately shows an
hourglass + "Pausing…"/"Resuming…" rather than waiting for Klipper to confirm
the state change (which can take many seconds, especially resume on auto-feed
backends).

```cpp
void PrintControlButtons::start_pending_action(PendingAction action) {
    clear_pending_action();         // supersede any in-flight action
    pending_action_ = action;

    // Backstop timer; the print-state observer is the authoritative clear.
    const uint32_t timeout_ms = pending_action_backstop_ms(action);
    pending_action_timeout_ = lv_timer_create(/* warn + clear_pending_action */, timeout_ms, this);
    lv_timer_set_repeat_count(pending_action_timeout_, 1);
    recompute();                    // publish hourglass state to subjects
}
```

- **Set** when a pause/resume is dispatched.
- **Cleared** authoritatively when the `print_state_enum` observer sees the real
  transition (PRINTING↔PAUSED).
- **Cleared on failure** via the dispatch error callback, unless the printer may
  still be running the macro (`MoonrakerError::command_may_still_run(sent)`): an
  RPC timeout, or a socket that dropped after the request went out. Then the
  pending state stays and no failure toast is shown, so a WiFi blip mid-reheat
  cannot re-enable Resume and queue a second RESUME. A client that refuses the
  request before sending it (not connected) still releases the button and toasts.
  Each Resume press carries a sequence number (`resume_seq_`), so a late answer
  or failure from an earlier RESUME never settles a newer press.
- **Cleared on a Klipper error** (`notify_printer_error()`, called by
  `GcodeErrorRouter::process_line` for every `!!` line). A macro can refuse by
  printing `!!` and returning normally, so the RPC still answers `ok` and the
  error path never runs. A pending Pause is released at once. A pending Resume
  is released only once its RESUME has also answered `ok`, in either order (`!!`
  then `ok`, or `ok` then `!!`), and even then not at once: the `ok` can reach
  the UI before the status update that turns the print to printing, so a
  one-shot settle timer (`kResumeSettleMs`, 1.5 s, several Moonraker status
  intervals) releases the button only if the same press is still pending and
  the print is still paused when it fires. The print-state observer clearing
  first deletes the timer. A `!!` alone does
  not end a macro (`RESPOND TYPE=error` prints one and carries on, for example
  while RESUME reheats), and a Resume re-enabled mid-macro lets the user queue a
  second RESUME, which on a firmware without an `is_paused` guard (Z-Mod) runs
  its wipe moves mid-print. A `!!` followed by an RPC timeout or a dropped
  socket stays pending until the print state or the backstop settles it.
  `clear_pending_action()` resets the answered and error-seen flags and deletes
  the settle timer (as do the destructor and the subject teardown), so every
  action starts clean.
- **Backstop** - if Klipper never confirms, the timer fires a warning toast and
  clears (`pending_action_backstop_ms()`: 25 s for pause; for resume the same
  5-minute ceiling the RPC waits on, `IMoonrakerAPI::kMacroTimeoutMs`). A resume
  can take minutes before paused->printing fires: an auto-feed backend heats,
  feeds and flushes, and a firmware whose PAUSE turns the nozzle off (Z-Mod)
  reheats it first. The timer starts at the press, before any backend prepare
  and before RESUME is sent, so it bounds the whole press-to-printing window; a
  long prepare followed by a long reheat can outlast it.

`pending_action_` is mirrored into the `print_pending_action` subject so other
UI (the print-status panel's paused overlay) can react to the optimistic state.

---

## The Home Widget

`ControlButtonsWidget` (`control_buttons_widget.{h,cpp}`) is a `PanelWidget`
subclass that hosts the XML component `panel_widget_control_buttons`: Pause/Resume and
Stop. State, labels and clicks belong to the controller's global subjects and callbacks.
The widget owns only its layout.

`on_size_changed()` calls `decide_control_buttons_layout()`
(`src/ui/panel_widgets/control_buttons_widget.cpp#decide_control_buttons_layout`) and writes
three per-instance subjects the XML binds to:

| Instance subject | 1 when |
|---|---|
| `column` | the tile is taller than it is wide, so the buttons stack |
| `fill` | stacked, or two cells tall, so the buttons take the tile's height |
| `labels` | two cells wide or more, not the Tiny breakpoint, and each button fits its widest label |

A language change re-runs the decision, since it can change what fits.

XML bindings (`panel_widget_control_buttons.xml`):

- Primary button: `bind_icon="print_control_primary_icon"`,
  `bind_text="print_control_primary_label"`,
  `bind_state_if_eq subject="print_control_primary_enabled" state="disabled" ref_value="0"`,
  `event_cb clicked → on_print_control_primary`.
- Stop button: `variant="danger"`,
  `bind_state_if_eq subject="print_control_stop_enabled" state="disabled" ref_value="0"`,
  `event_cb clicked → on_print_control_stop`.
- Skip button: hidden unless the host publishes a `skip` subject as 1, which the print status
  home widget does. `event_cb clicked → on_print_control_skip`.

---

## Print-Status Panel Delegation

`PrintStatusPanel` does not manage the pause/resume icon, label, or enable
state - those are owned by the controller. The panel observes the controller's
`print_pending_action` subject to drive its paused-overlay visibility
optimistically:

```cpp
pending_action_observer_ = observe<int>(
    helix::ui::PrintControlButtons::instance().pending_action_subject(), this,
    [](PrintStatusPanel* self, int) { self->recompute_paused_overlay_visibility(); });
```

`recompute_paused_overlay_visibility()` blends the real print state with the
pending action: it shows the paused overlay while `Pausing` (even though the
state is still PRINTING) and hides it while `Resuming` (even though the state is
still PAUSED), so the tap feels instantly acknowledged.

---

## Rows the More Menu Adds While Paused

The Print Status **More** menu adds up to five rows to a paused print: **Load Filament**,
**Unload Filament** and **Purge** from the standard macro slots, and two macros the user picks in
**Macro Buttons** settings (**Paused Menu Macro 1** and **2**).

- `include/paused_more_rows.h#decide_paused_more_rows` is the rule. A filament system drops the
  three filament rows, because it loads by lane or tool. A picked macro shows only while the
  printer lists it. A resume in flight counts as not paused.
- A filament row runs through `FilamentPanel::run_for_host()`, and a macro through
  `run_home_macro()`. Both check the rows again when the command is about to go out, since a
  dialog or a preheat can outlast the pause.

## Testing

| Test file | Tags | Covers |
|-----------|------|--------|
| `tests/unit/test_print_layer_pause.cpp` | `[print_control][slow]` | Controller integration - subject registration, label tracks state, macro-gated enable, pending publishes hourglass, pending cleared on state arrival, Klipper `!!` release rules. |
| `tests/unit/test_cancel_sent_start.cpp` | `[print_control][preparing_cancel]` | Stop on a start already sent: the cancel states and what settles each. |
| `tests/unit/test_resume_refusal_report.cpp` | `[resume]` | Real dispatch through the mock: refusal reporting, RPC timeout and socket loss keeping the action pending, `!!` before and after RESUME answers, a late answer to an earlier RESUME. |
| `tests/unit/test_z_offset_helpers.cpp` | `[zoffset]` | Tune/Z-offset: `build_z_adjust_gcode` (incl. the `MOVE=1` suffix and the `Z=` vs `Z_ADJUST=` branch), `format_delta`, displayed-offset resolution. |
| `tests/unit/test_timelapse_state.cpp` | `[timelapse_state]` | Timelapse control state. |

> The print-status **light** button's `on_led_state_changed` handler
> (`src/ui/print/ui_panel_print_status.cpp`) has no direct test. LED
> backends themselves are covered - see `docs/devel/LED_CONTROL.md`.

```bash
make t F='[print_control]'
```

---

## References

- `docs/devel/PRINT_STATE_MACHINE.md` - print lifecycle states the controller observes
- `docs/devel/MACROS_PANEL.md`, `docs/devel/STANDARD_MACROS_SPEC.md` - `StandardMacros` slots that gate the buttons
