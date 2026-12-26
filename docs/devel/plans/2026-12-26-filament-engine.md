# One filament engine under eleven backends

**Issue:** prestonbrown/helixscreen#2422. **Date:** 2026-12-26. **Status:** all ten steps built;
every backend but Lane Status is on the engine. Tested on test doubles only, never on a printer.
How to write a backend: `docs/devel/FILAMENT_MANAGEMENT.md` § "Adding a filament backend".
**Goal (Preston):** refactor as much as possible and clean up comments, for a clean, maintainable codebase. Bugs first.

Eleven backends (AFC, Happy Hare, CFS, AD5X IFS, Snapmaker U1, MultiACE, ToolChanger, INDX, ACE,
QIDI, OpenAMS) each carry their own version of the same work: send a command, show it as busy,
decide when it is over, take it back when Klipper refuses, merge a status frame into a lane,
write an edit. This plan moves that work into one class, `AmsEngineBackend`.

Counts are non-blank lines on `audit/backend-fixes` at 14ce0aa2c3, the four bug-fix lanes merged.
That branch lands first; this work starts from it.

**Only what a converted backend uses is in the tree.** The design's full headers (readings, field
rows, device actions, firmware reports, budgets, unwind, nozzle rule) are at commit 15bda1d86b:
`git show 15bda1d86b:include/ams_engine_backend.h`, and `ams_job.h`, `ams_lane_plan.h`,
`ams_field_rows.h`, `ams_action_table.h` beside it. A step takes from there what its backend
needs, corrected by "What step 1 changed" and the sections after it.

## The rule

**A backend answers questions about its firmware; the engine acts.** A backend turns a request
into plain data (this command, this action to show, this is the tail that must run) and a status
frame into what it says of each lane (PLA, red, present). It never locks, sends, emits an event,
sets a busy state, counts a timeout, or repeats a check (started, busy, printing, slot range,
value range, dryer limits). Anything two backends would decide the same way is the engine's.

**A new backend writes:** `handle_status()`, which files what the frame says of each lane, lays the
lane over the slot with `overlay_lane_locked()` and calls `report_action_locked()`; `plan_job_locked()`; `plan_edit_locked()`;
and its traits. If the hardware has them, also its device actions, `dryer_locked()` with
`dryer_start_gcode_locked()` and `dryer_stop_gcode_locked()`, and path segments. OpenAMS writes about 210 lines for jobs, edits and
dryer together.

## The types

In the tree: `include/ams_job.h`, `include/ams_lane_plan.h`, `include/ams_engine_backend.h`, with
`JobRequest`, `JobPlan`, `JobOutcome`, `AmsJob`, `EditPlan` and `EngineDryer`. Three studies each sketched an
engine; this is one, and the last column says which overlap it settles.

| Type | What it is | Choice made |
|---|---|---|
| `JobRequest`, `JobPlan` | What was asked, and the script plus facts about it | One `plan_job_locked(want, plan)` in place of nine `plan_*` virtuals, three `*_gcode_locked` virtuals, `BypassPlan`, and each backend's `eject_lane`. "Is it offered?" is the same call with the plan thrown away, so a button and its command cannot disagree |
| `AmsJob` | The job shown and the firmware's own action beside it | Owns every busy, ERROR and stuck state. Only an action the firmware reports can get stuck; a job of ours always ends |
| `JobOutcome`, `JobVerdict` | How the script ended; what the backend makes of it | Replaces "failure after ok" (CFS only) and "on job done" with one hook every backend has |
| `EditPlan` | How an edit is stored | The state study's, over the capability study's `LaneWrite`. Commands are one script, so Klipper takes the edit up to the refused line and the lane goes back whole. `ack_first` and `after_locked` are gone |
| `DeviceActionSpec`, `ActionState` | A control's command and its value now | Dropped in step 4. The engine only remembers a value the firmware never publishes |
| `DryingRequest` (exists) | Start or stop a dryer | No second request type. `EngineDryer` is a member, so a backend with no dryer has no dryer code |
| Constant facts | Type, topology, remap strategy, "owns the tool map" | **No new struct.** They join `BackendTraits`, which already exists and already feeds the mock |

Besides the table in the next section, the engine deletes every private "operation generation",
both hand-written stuck timers, the separate `*_available()` overrides, and the dead
`reset_tool_mappings()` overrides (74 lines). `AmsEngineBackend` and `AmsSubscriptionBackend`
stay two classes ("What step 10 changed").

## One of each

The bug fixes left the same rule in several forms. Each ends as one, and the step that converts a
backend deletes that backend's copy.

| Rule | The one form | Deleted (step) |
|---|---|---|
| A refused edit goes back | `EditUndoLog` (`include/ams_edit_undo.h`) and `undo_edit()`, used only by the engine's `apply_user_edit()`. The edit shows and is recorded at once. What a backend keeps beside the lane moves in `on_edit_started_locked()`, which returns what puts it back | Happy Hare `send_gate_edit()`, `gate_edits_` (6, gone). The hand-written calls in AFC (4, gone), ToolChanger and INDX (5), AD5X (7, gone), U1 (9, gone). `record_once_written()`, `withdraw_edit_if_rejected()`, `defer_clear_to_firmware_write()`, `FirmwareEditFate`, `firmware_edits_out_` (10, gone) |
| The record's temperatures on a repainted lane | `apply_record_temps_locked()`, called only by the engine, in both the frame and the repaint. `firmware_holds_nozzle_temp_locked()` says that the firmware takes the nozzle's from an edit | OpenAMS's two calls (1). ACE `user_temps_`, `forget_user_temps_locked()` (2). AD5X `paint_record_temps_locked()` (7, gone). CFS's repaint hook (8, gone) |
| A stop clears state once Klipper ran it | `send_dryer()`, `settle_dryer()` and one counter, `dryer_commands_`: a stop answered late never ends a cycle started after it. State where heat is concerned does not rest on the order of answers | QIDI `dry_starts_` and its refusal rollback (3, gone). Happy Hare `send_heater_stop()`, `dry_starts_`, `dry_end_epoch_` (6, gone). CFS `bypass_request_` (8, gone) |
| A failed script does not leave the nozzle hot | `JobPlan::ends_nozzle_off`, sent by `finish_job()` once the script is over, unless a print holds the printer | QIDI `send_nozzle_script()` (3, gone). AD5X had its own tail (7, gone), CFS has one (8) |
| A timeout is not an end | `run_job()` calls `wait_out_script()`; the job then ends as `Unanswered`: idle, with neither the done event nor a reason | The calls in OpenAMS (1), ACE (2), CFS (8). The early returns in AFC's dispatch (4, gone), ToolChanger's (5), AD5X `fail_op_after_macro()` (7, gone) |
| A setting the firmware never reports | `sent_values_`, by device action id, for every backend | AFC `runtime_settings_`, `send_runtime_setting()` (4, gone) |
| Started, busy, printing | `ready_for_locked(Need)`, under `mutex_`, in the critical section that also plans | `check_preconditions()` and its 27 calls, `state_preconditions_unlocked()`, `FilamentOpGate` (10, gone) |

**The check has one locking rule:** the caller holds `mutex_`, and plans in the same lock. An operation
asks for *Idle*, plus the print gate where it moves the toolhead; a command that is no job asks for
*NoPrint* when it moves the machine; Recover, Reset and the dryer ask only for *Started*.

**Two forms differ today, so merging them changes something:**

- *Temperatures:* a record that names only its material's default says nothing in AD5X, but is
  painted by the shared form when the firmware states none. The AD5X reading wins: painted as one
  number it would narrow the material's range. `apply_record_temps_locked()` does so since step 7.
- *Edits:* the record is saved before Klipper answers, not after. A refusal restores it, and Clear
  Spool no longer waits for the answer: its own edit is what a refusal takes back. If the app dies
  between send and refusal, the record keeps an edit the firmware never took. An edit whose answer
  timed out is now recorded, where four backends dropped it.

### What the hard cases changed

Written against the headers: the OpenAMS pilot, CFS change-tool in its three dialects, AD5X
unload and eject. All compile. The first drafts did not fit in seven places:

- **CFS:** the box can stop a command itself and say why. That is neither success nor failure, so
  the ended hook returns a verdict (Done, Stopped, Failed) and not a string.
- **CFS:** the module's own fault text is better than Klipper's line, so a verdict may word a refusal.
- **AD5X:** a cold eject runs unseen while the rest stays usable. A plan whose action is IDLE is
  such a job; there is no "quiet" flag.
- **AD5X:** the unclamp must run even if the retract fails. That is the same thing as CFS's fan
  restore: the `unwind` tail. The three separate eject sends become one script plus that tail.
- **AD5X:** "record not read yet" refuses and also re-reads the file. The status poll reads
  it every 5 s (less often with the HelixPrint plugin), so the refusal alone is enough and planning
  stays free of side effects.

- **CFS bypass and AD5X eject:** nobody waits for an unseen job, so on a timeout it ends at once. Its
  end can then never arrive after a newer command's and undo it.
- **U1 and ToolChanger edits:** both keep state beside the lane that has to move before the send,
  since the firmware's echo can beat Klipper's answer. A hook after the write could not do that, so
  it became `on_edit_started_locked()`, which also removes the separate undo.

The three dialects of CFS differ only in data: the box.py plan sets `failure_report`, the K1 and
K2 plans set `home_first` and `unwind`, and the script comes from the existing builders. For AD5X
the menu word (Eject or Unload) and the command now read one function, `unload_route_locked()`;
today they are two copies kept equal by a test.

### What step 1 changed

Writing the engine for real found these faults in the design. The tree has the right-hand side.

| The design | Wrong because | Now |
|---|---|---|
| Undoing an edit always puts the lane record back | An edit that wrote no record would rewrite or delete one: with `openams_spoolman`, a record in the component's own namespace | `EditUndo::recorded` |
| `send_edit()` gets a `written` callback | The pilot passed an empty `SharedCallback`, and calling one aborts | Gone. OpenAMS acknowledges its own answer |
| Every frame files a `LaneReading` | OpenAMS states no identity, so its empty reading would wipe what the Spoolman component filed | Never built (step 3) |
| `temp_c` 0 on `DryingRequest` is a stop | A start with a missing temperature would become a stop | Two calls, two hooks |
| No dryer counter | See "One of each" | One counter, in the engine |
| `Unanswered` counts as run | It would announce a load nothing proved | No event |
| A restart clears dryer cycles | A frame already says whether it runs; clearing only lost the length | Kept |
| Reset asks for *Idle* | On OpenAMS it works while busy today | Reset asks for *Started*. A backend that refuses it while busy today brings the check with it |
| `operation_stopped` stays in the system view | A backend that rebuilds the view each frame loses it | `AmsJob::stopped()` |
| A failure hides when the user acts again | A Reset that ran left the old ERROR standing, and one outlived later toolchanges of a print | A Recover or Reset that ran clears it, and so does work the printer starts itself |

### What step 2 changed

| The design | Wrong because | Now |
|---|---|---|
| A running job shows its own action until it ends | The ACE's one script retracts, cuts and feeds, and the driver says which it is doing | `JobPlan::firmware_phases`: a busy action the firmware reports shows in place of the job's, and ends with the script |
| `report_action_locked(action)` | A toolchange the driver runs by itself also has a target lane | It takes the target slot too |
| No job kind for bypass | Turning it on and off is one script each, with the same refusals and answer | `JobKind::BypassOn`, `BypassOff`; `enable_bypass()` and `disable_bypass()` are the engine's |
| Reset asks for *Started*, and an ACE brings its own check | Bypass needs the same check | `JobPlan::needs_idle` |
| `LaneReading` and `converge_lane_locked()` land here | Only the ACE would use them: OpenAMS states no identity. The ACE's two parse paths became one loop without them | Not built, nor for QIDI (step 3) |
| A device action table lands here | Four of the ACE's six actions carry a live value or a list from discovery, which a constant row cannot | Not built; step 4 dropped it |
| `on_edit_started_locked()` runs after the write | A refusal then has nothing to put back, and the hub's echo can beat the answer | It runs before the slot takes the edit and gets both the old and the new slot |
| `record_temps_locked()` answers for nozzle and bed | No firmware takes the bed's from an edit | `firmware_holds_nozzle_temp_locked()` |
| The engine clears any fault | A fault the firmware still reports would come back with the next frame | `clear_fault()` answers *not supported* while one stands |
| A stop leaves the job | The answer of a stopped backend is dropped, so it stayed busy | A stop forgets the job |
| A lane repainted from its record keeps the temperatures it shows | They may be a record's that is gone | The backend puts the firmware's last ones back in `prepare_lane_repaint_locked()` |

**Left in the ACE:** the seated slot's LOADED mark (derived from a seat the driver names; OpenAMS
reads it per lane, and CFS is the next that derives it), the wait for a late tag read and the
comparison of two reads, the question about another material from the hub, and where the lane
records live. None of these has a second user on the engine yet; step 3 looked for one in QIDI.

**A gap found, unchanged:** a spool put into an ACE read through the REST bridge is never compared
with its record.

### What step 3 changed

| The design | Wrong because | Now |
|---|---|---|
| `LaneReading`, `converge_lane_locked()` and `ams_field_rows.h` land with QIDI | The two that state an identity share only the last call, `ingest()`. QIDI compares row numbers, defers a product id nobody has described, and leaves an unknown row's last paint alone. The ACE compares finished tag reads and waits for late ones. A common struct would carry both sets of flags, and neither parse gets shorter | Dropped. What they do share moved up: `tag_readings_` with `tag_reading()`, and `stated_temps_` with `show_stated_temps_locked()` |
| One helper builds the tool map | OpenAMS reads it from the lanes, the ACE from the driver, QIDI from saved variables through `SlotRegistry` | Not built |
| The standard gate refuses a second operation | QIDI's gate skips the busy check on purpose: its busy state is a saved variable that can be stale | `run_job()` refuses a second job of ours behind every gate |
| `EditPlan` says how to store an edit | The Box cannot store the edit as made: a color snaps to its palette, a product name becomes its material. Undone or recorded as made, the lane shows what the printer will never echo | `EditPlan::stored`: shown, recorded and awaited in place of the pick |
| The nozzle goes off when the job is refused | A script that timed out may also have stopped before its last line | Also once an unanswered script is over |
| `dryer_locked()` returns a pointer | QIDI's reading is made on the spot, from the clock | Returned by value |
| A backend keeps no dryer state beside the frames | The Box has no timer on some firmware, and the app's own late off needs the end of a cycle no frame has shown yet | `on_dryer_settled_locked()` |
| A running cycle is changed by the backend | It is a start with the missing half filled in | `update_dryer()`, for a dryer that can change both live |

The step table asked for "field rows, nozzle rule": only the second was built.

**Left in QIDI:** its gate, the id tables and fingerprint, the eject (not a job: nothing shows it
as busy and nothing waits for it), and `end_overrun_heat()`.

**A gap found, unchanged:** an echo of our own edit that comes more than 30 s after the edit and
after Klipper's answer reads as another spool, and the record goes.

**For AFC:** `home_first`, `ends_nozzle_off`, `firmware_phases` and `EditPlan::stored` are there. A
slot that keeps its values between frames puts the firmware's temperatures in `stated_temps_`.

### What step 4 changed

| The design | Wrong because | Now |
|---|---|---|
| A table of device actions, `DeviceActionSpec` and `ActionState` | AFC's actions exist per head, per lane, or only when a config file has the key. Six are a fixed command, and they take six lines in a list of AFC's own. In the ACE four of six did not fit either | Dropped. What backends share is a setting the firmware never reports: `send_unreported()` and `sent_values_` |
| `FirmwareReport` | AFC, QIDI and OpenAMS already answer through `classify_error()`, `current_error()` and `fault_event_locked()`. The struct would have no caller | Dropped |
| `ends_nozzle_off` covers a failure | AFC heats the nozzle itself, leaves it hot on success and on failure, and answers most failures with *ok*, telling the error in a frame that may come before or after the answer | `JobPlan::heats_nozzle`: off when Klipper refuses the script, and when the firmware reports an error with it or within 2 s of its end |
| One budget for every firmware action | AFC's run from 2 minutes to 5 by action, and its status words change while one action goes on | `action_budget(action)`; `report_action_locked()` takes the word too, and a new word restarts the clock |
| An action expires with a frame | A silent printer sends none | `get_system_info()` checks too |
| Parking a tool stays the backend's | It is one script with an answer | `JobKind::Park` |
| The record holds the edit as made | AFC with `SET_FILAMENT_INFO` keeps a lane's brand and spool name itself. A record of those would stand over a later change at the printer | `EditPlan::recorded`: what the record keeps |
| An edit is stored or refused | AFC takes the rest of an edit whose material name cannot go into a command | `EditPlan::left_out`: stored, and the caller still tells the user what was not |

**Left in AFC:** the eject queue, the narration of a tool change, the mount state, the hold between
the halves of a tool change, the strand watch, and the tip-forming values, which live in a macro's
variables. The record's temperatures stand over AFC's also where AFC took them from an edit:
AFC states none for a linked lane, and the lane would flicker until the echo.

**Files:** AFC's backend is one class in eleven files, each with one subject. The split adds about
130 lines of includes.

**A gap found, unchanged:** a nozzle AFC heated for a load it then refuses with a message only (no
error state, answer *ok*) stays hot, since nothing it reports tells that from success.

**A lost answer is quiet:** when Recover, Reset or Cancel is never answered, nothing on screen says
so any more. The engine waits until Klipper is through, and the next frame shows the state.

### What step 5 changed

ToolChanger and INDX moved together, since INDX is a tool changer and sent through its code.

- `JobPlan::firmware_ends`: the firmware says itself when it is done, so a busy action it still
  reports outlives the script and an error it reports shows during it. With it unset nothing
  changed for the backends already here.
- Job kinds `LoadMeasured`, `LoadBatch`, `UnloadBatch` (and `Park`), with their `do_*` overrides;
  `JobRequest::slots`; `JobPlan::operations`, which stretches the answer's timeout over a batch.
- The `do_*` operations, `can_cancel_operation()` and `apply_user_edit()` are open: the
  mount-to-feed run overrides them, and the tool number is mapped after the edit.
- `on_job_started_locked()`: what the changer said before a job is about something else.
- `record_edit_locked()`: the firmware holds color and type, the record the rest.
- An edit the printer takes in part goes through `EditPlan::left_out`, as for AFC.
- An edit the printer rounds waited for the picked color on a lane with a linked spool, until the
  timeout. It waits for the rounded one now, on QIDI too.
- `get_system_info()` publishes the step's action. The dryer hooks default to no dryer.
- The changer keeps its own word (`report_changer_locked()`) beside the job instead of writing
  `system_info_.action` from six places. The mount-to-feed run stays hand-written.

### What step 6 changed

- `JobKind::Eject` and `run_eject()`. A failed job's nozzle goes off also when the backend itself
  judges the answer a failure: Happy Hare answers *ok* to a command it ignores.
- `map_tool_with_edit_locked()`: a tool remap inside an edit goes back with the edit, on AFC too.
- `kEventOperationIgnored` and its subject are gone: an ignored operation is a failed job.
- The dryer: a request naming gates, rotation or a humidity target the dryer lacks is refused.
  `stop_dryer_gates()` stops some gates. A dryer that takes a new temperature in place, but no new
  length, states the command in `dryer_retarget_gcode_locked()`.
- Happy Hare keeps `OwnDryClock` per unit beside the engine's cycle: three sources tell the time
  left, and the engine's `dryer_cycles_` knows only one.
- A whole-machine dryer request on a unit of version 4 is gone; no screen sent one.
- The backend is six files: status and recovery, configuration, dryer, edits, jobs, device actions.

### What step 7 changed

- **What ends a job is Klipper's answer.** AD5X used to end its own by the module's `activity`,
  `Chan` or an extruder reading, whichever came first. Those only pick the step shown now. What the
  firmware does by itself (a slicer's `T1`, a Z-Mod runout swap) is still reported, and shows while
  no job of ours runs.
- `on_unseen_job_locked()`: a job nobody waits for may have something to remember before it is sent
  (bypass keeps the user's own settings first).
- A plan with an empty script ends as Ran without a send: bypass where the firmware has none.
- The engine sends its jobs silently. A timeout only means it waits on; a refusal still shows.
- `apply_record_temps_locked()`: a recorded temperature equal to the material's default says nothing.
- `unload_route_locked()` is the one answer to what an unload does. The menu's word, the plan and
  the eject's refusal all use it.
- The lane eject is no job. It answers each of its three commands to its own hold on the port, and
  joining them into one script with an `unwind` tail would be new on hardware, so it stays.
- A lane record Z-Mod's file has not given yet refuses the unload, as planned, but
  `do_unload_filament()` still rereads the file, since the poll may be 30 s away.
- Its comments went far below the goal: most repeated `FILAMENT_BACKEND_AD5X_IFS.md`.

### What step 8 changed

- `judge_job_locked()` came with it: the box answers *ok* to a load that moved nothing, so the
  backend turns the outcome into `JobVerdict` Done, Stopped or Failed, the last in its own words.
- `JobPlan::unwind`: the lines that put the fan and the G-code state back, each sent by itself
  when the script may have stopped short.
- `JobPlan::refusal_report` has three values, not two. On stock firmware the coded console line
  is the message (`Console`): the job's ERROR stays up for one sync and settles, so no second
  dialog opens. The Fork's jobs report themselves (`Job`). Every other backend keeps `Both`.
- `send_job()` is one overridable step. The external spool is a load target where `loads_external_spool_locked()` says so.
- An edit the printer keeps under another product name waits for that name's echo.
- `bypass_request_` is gone; the declaration moves when the job ends.
- **No smaller by much.** The estimate took the phase tracking, the box's own command and the
  two status schemas for duplicated rules. They are the firmware's, and stay.
- The old edit answers have no user left and go in step 10: `record_once_written()`,
  `withdraw_edit_if_rejected()`, `defer_clear_to_firmware_write()`.

**Files:** CFS is one class in ten files, each with one subject.

### What step 9 changed

- `JobPlan::operations` also scales the answer time of a job that does not home first, so a batch
  waits 300 s for each head (150 s before). A batch timeout no longer sends ACTION=END into a
  batch that still runs: the job ends once Klipper is through.
- **The engine's own `M104 S0` is not used here.** It names no head, and the U1 has four: after a
  feed another head may be on the carriage. The backend schedules the cooldown for the head
  whose feed finished, by name; a failed feed leaves its nozzle hot for the retry. A backend with several nozzles must not set `ends_nozzle_off`,
  `heats_nozzle` or `nozzle_done` until the engine knows which head a job heats.
- U1 plans set `firmware_phases`, `firmware_ends` and `RefusalReport::Console`: the channel
  states are the phases, and the firmware's own coded line explains a refusal.
- `on_edit_started_locked()` holds what the U1 keeps beside the lane: the edit it still waits to
  see echoed, and the SpoolLink id. The record write plan is asked once, in `plan_edit_locked()`,
  and refuses an edit that needs a write during a print, as before.
- MultiACE's load behind an unload is two jobs. The second goes through `do_load_filament()`, so
  every check runs again.
- A MultiACE unit that states no dryer keeps its last reading. The frame replaced it with "off".
- **No smaller by much.** The estimate counted the U1's channel states, record writes and resume
  rules as duplicates. They are the firmware's, and stay.
- With no user left: `helix::restart_drying()` and `restart_request()`, removed. The environment
  overlay already stops and starts a cycle itself.

**Files:** Snapmaker is one class in nine files, each with one subject.

### What step 10 changed

| The design | Wrong because | Now |
|---|---|---|
| The two classes become one | It makes one class of about 2,800 lines, and `AmsBackendLaneStatus`, which only reads another program's lanes, would have to plan jobs and edits | Two, each header saying what belongs in it. The Moonraker base: lifecycle, frames, G-code and homing, who may act, lane records. The engine: jobs, edits, dryers, unreported settings |
| The edit undo is the base's | Only the engine undoes an edit | Moved, with the record's temperatures and `wait_out_script()`. Its arithmetic is `EditUndoLog` in `ams_edit_undo.*`: values, no backend |
| *NoPrint* when a plan says `moves_toolhead` | No plan has that field. What moves the toolhead is known from the kind of operation, before there is a plan | `Need` has *Started*, *Idle*, *NoPrint*; the print gate of a public operation stays in `run_filament_op()` |
| A gate enum per backend | It had two values and one user of the second | `filament_ops_need_idle()`, false for the QIDI Box |

- ToolChanger's feeder and nozzle-clean commands, AFC's eject and the ACE, MultiACE, AD5X and Happy Hare
  commands that are no jobs ask the check in the lock they plan in.
- `reset_tool_mappings()` is gone from every backend: no screen called it.
- **No file was split:** the longest here is `ams_backend.h`, at about 1,680 lines.

**Left as it is:** a second homing helper, `ensure_homed_then()` in `src/printer/toolhead_homing.cpp`,
serves callers that are no backend.

**A gap found, unchanged:** when a slot is cleared while an earlier edit still waits for Klipper, and
that edit is then refused, the record from before the edit may come back.

### The pilot, in short

```cpp
AmsError OpenAmsPilot::plan_unload_locked(int slot, JobPlan& plan) const {
    if (AmsError accepts = manager_accepts_locked(); !accepts.success()) {
        return accepts;
    }
    std::string lane = loaded_lane_of_slot_locked(slot);  // else the active one, else the only one
    ...
    plan.action = AmsAction::UNLOADING;
    plan.target_slot = slot;
    plan.done_event = kEventUnloadComplete;
    return unload_lane_gcode_locked(lane, plan.gcode);
}
```

The full pilot, both hard cases, and an implementation of the engine that compiles (549 lines)
are in `/mnt/scratch/helix-audit-tmp/backends/engine-proof/`. They are proof of shape, not code
to merge: never run, and logging and some refusals are left out.

## Ownership, locks, threads

- **Main thread:** public calls, every hook, and every answer. Status frames and Klipper's answers
  arrive on the network thread and are already moved to main by `lifetime_.token().defer`.
- **`mutex_`** protects readers on other threads. Every `*_locked` hook runs under it. It is not
  recursive: a hook that calls a self-locking public getter deadlocks. Known cases to give a
  `_locked` form first: `uncalibrated_cutter_reason()` (CFS), `slot_has_filament_at_toolhead()`
  (MultiACE).
- **Never held** across a send, an `emit_event()`, `send_edit()` or `run_action()`.
- **Plan and begin are one critical section**, so nothing can change between the decision and the
  busy state.
- **Lifetimes:** a plan is copied into the job's callbacks by `shared_ptr<const JobPlan>`. A job
  is named by id: a late answer to a job that a restart already ended finds another id and does
  nothing. Callbacks hold the backend's lifetime token, as today.
- **Hooks may schedule** (a timer, a queued query) but not lock.

The order for one job: claim and print gate (unchanged, `run_filament_op`), plan, check, begin, started
hook, unlock, event, G28 if asked, script, answer, ended hook, state, event, then the unwind or
the cooldown.

## What the engine decides, once

| Rule | Settled by |
|---|---|
| The six rules above | "One of each" |
| When it is unclear whether a dryer is on, it is on: only a refused start and a stop that ran count as off | `send_dryer()` |
| A homing failure ends the job, since nothing of it was sent | `JobOutcome::NotSent` |
| A script that turns the nozzle off in its last line gets that line sent when it fails, unless a print holds the printer | `JobPlan::ends_nozzle_off` |
| A Klipper restart ends every job and drops remembered setting values. Dryer cycles stay: the next frame says whether the dryer runs | `on_klipper_restarted()` |
| An action the firmware reports for longer than its budget reads as an error | `AmsJob::overdue()` and `action_budget()`, 15 min default |
| A script that heats the nozzle and fails, by Klipper's word or the firmware's, does not leave it hot, unless a print holds the printer | `JobPlan::heats_nozzle` |

## Behavior that becomes the same

"Assumed" means built this way unless Preston says otherwise.

| Today | Becomes | |
|---|---|---|
| A refused command shows ERROR on CFS and AD5X, a line of text on OpenAMS, plain idle elsewhere | ERROR with Klipper's words, until dismissed or the next operation. The nozzle stays hot for the retry unless the script would have turned it off | assumed |
| CFS and AD5X refuse Recover while busy, others allow it | Recover works while busy. **Except** CFS on K1 and box.py, whose recover is `RESUME`: queued behind a running script it would restart the print unattended | assumed |
| Cancel is offered during our own load on AFC, Happy Hare and AD5X, where it waits behind the load | Not offered while our own script runs. Offered for operations the firmware runs by itself. ToolChanger's feed run keeps its own cancel, which works | **Preston** |
| After success the nozzle cools down later on AD5X, ACE, U1, CFS; elsewhere it depends on the firmware | Every plan that leaves the nozzle hot gets the same delayed cooldown, which the user can turn off | **Preston** |
| Nine backends never notice an action the firmware reports forever | ERROR after 15 minutes; AFC and AD5X keep their shorter times | assumed |
| QIDI shows nothing until the Box reports, so a second tap queues a second load | Busy at once | assumed |
| QIDI loads the slot with the tool's number when a tool has no slot; unloads the wrong slot when asked for one that is not loaded | Both refused | assumed |
| Loading an empty slot, or unloading with nothing loaded, is refused by some backends and sent by others | Refused by all that can tell | assumed |
| A dryer may be started during a load on Happy Hare, QIDI and OpenAMS, not on ACE, AFC and MultiACE | Allowed everywhere (as in the proof): it does not move filament, and Klipper queues it. OpenAMS keeps its rule about loaded bays | **Preston** |
| QIDI, U1, ToolChanger and INDX do not lay the record's temperatures over the firmware's | They do, unless the firmware takes them from an edit | assumed |
| A dryer started behind a running script reads as on at once (QIDI, Happy Hare) | Reads as on once Klipper has started it | assumed |
| A setting out of range is clamped by some, refused by others | Refused, with the range | assumed |
| AFC sends an edit as up to six commands, so half of it can stick | One script; a refusal takes all of it back on our side. Klipper may have kept the lines before the refused one, and the next frame shows them | assumed |
| AFC's lights and quiet mode are pairs of buttons | One toggle each | **Preston** |
| ACE sends a load without checking that the printer is homed | Unchanged until the drivers are read (`home_first` false) | open |

**Kept different on purpose:** ACE's Select loads the slot; CFS may feed an equal spool from
another bay; U1 has no Cancel or Recover.

## What stays hand-written

| Backend | Stays | Why |
|---|---|---|
| ToolChanger | The mount-to-feed run and its cancel | Several stages with a dock check between them: a sequence, not a script |
| INDX | Suite contract, its device actions | A negotiated macro interface with its own versions |
| Snapmaker U1 | Batch interlock with print start, the record write plan, channel states | Writing mid-print resets pressure advance |
| MultiACE | A load that waits for the head | Two feeders decide it, not one answer |
| AD5X | Unload routing decisions, stock files, console and color parsing, runout detector | No single source says where filament is |
| AFC | Eject queue, narration, mount state, toolchange hold | AFC reports these as text and in several objects |
| CFS | Script builders, two status schemas, phase verdict, bypass declaration | The box hides its failures; only the toolhead switch is evidence |
| Happy Hare | Per-gate drying, humidity, rotation, action words | Real extra features, on top of `EngineDryer` |
| QIDI | Id tables, a dryer with no timer | The Box speaks in row numbers |
| OpenAMS | Edits through its Moonraker component | JSON-RPC, through `send_edit()` |

ToolChanger's feed run overrides `do_load_filament()` and its siblings, which is why those are not
`final`.

## Steps

Each step lands by itself with the app working, one backend (or a parent with its child) per
step. A backend moves by changing its base class; the rest keep their `do_*` hooks. Engine code
lands with its first user, so no step adds code nobody calls.

**Pilot: OpenAMS.** It is the smallest backend that has everything a job can have: load, unload,
tool change, recover, reset, cancel, a private generation counter to delete, a two-step script, a
dryer, and the one edit in the tree that is not G-code. QIDI is about as small but has no recover,
no cancel and no busy state, so it would prove less; ACE proves more at more than twice the size.
Its weakness: no OpenAMS hardware here, so step 2 is the ACE. **If the pilot reads worse than what
it replaces, stop there.**

| # | Backend | Engine part that lands | Code now, after | Comments now, after |
|---|---|---|---|---|
| 1 | OpenAMS (done) | jobs, edits, dryer, record temperatures | 1,212, **943** | 182, **106** |
| 2 | ACE (done) | firmware phases, insert check, bypass, cooldown, edit-start hook | 2,871, **2,353** | 1,017, **310** |
| 3 | QIDI (done) | nozzle rule, homing first, stored edit, readings kept | 1,734, **1,283** | 604, **162** |
| 4 | AFC (done) | budgets, remembered values, nozzle off after a failed load, park, partly recorded edits | 6,947, **6,667** | 3,172, **1,301** |
| 5 | ToolChanger, INDX (done) | firmware that ends its own work, batch and park jobs, partly taken edits | 4,921, **4,700** | 1,773, **1,179** |
| 6 | Happy Hare (done) | dryer gates, a new target in place, eject jobs | 5,247, **4,803** | 1,425, **878** |
| 7 | AD5X (done) | unseen jobs with something to remember, jobs with nothing to send | 5,208, **4,744** | 3,497, **847** |
| 8 | CFS (done) | verdict on a job, unwind, who reports a refusal | 4,947, **4,832** | 2,797, **1,101** |
| 9 | Snapmaker, MultiACE (done) | a job of several operations gets their time | 5,397, **5,294** | 2,147, **1,044** |
| 10 | Shared base (done) | one started/idle/printing check; the edit undo joins the engine | 3,932, **3,504** | 3,407, **982** |
| | The engine itself, after step 1 | | 0, **523** | 0, **117** |
| | The engine itself, after step 2 | | 523, **635** | 117, **140** |
| | The engine itself, after step 3 | | 641, **714** | 141, **161** |
| | The engine itself, after step 4 | | 721, **871** | 162, **187** |
| | The engine itself, after step 8 | | 933, **1,137** | 198, **228** |
| | The engine itself, after step 9 | | 1,137, **1,137** | 228, **227** |
| | The engine itself, after step 10 | | 1,137, **1,418** | 227, **277** |

Bold is measured. Step 1 also added 2 lines of code and 3 of comments to the shared base, and step 2
added 7 and 1. Step 2 took another 25 code lines from OpenAMS (918 and 103, now 919 and 103), and step 3 took 15 and 4 from the ACE (now 2,338 and 306). "After" for AFC, ACE and QIDI samples came from written-out rewrites; the
rest is estimated and good to about a third of each saving. Files: `include/ams_backend_<name>*.h`
and `src/printer/ams_backend_<name>*.cpp`; step 10 is `ams_backend` and `ams_subscription_backend`, and the engine is
`ams_engine_backend`, `ams_job`, `ams_lane_plan` and `ams_edit_undo`.

What could break on hardware, and what pins it today (`tests/unit/`):

| # | Could break | Pinned by | Gap to close in the step |
|---|---|---|---|
| 1 | Wrong FPS lane unloaded; dryer left on | `test_ams_backend_openams.cpp`, `_2` | Closed, in `test_ams_engine_backend.cpp` |
| 2 | Load on the wrong unit; feed assist on the wrong slot | `test_ams_backend_ace.cpp`, `_multiunit` | |
| 3 | Nozzle left hot; wrong material row written | `test_ams_backend_qidi.cpp`, `_2`, `_3` | Closed: a second load is refused, an unanswered start is watched |
| 4 | An Idle echo ends a running job; ERROR held over a later Idle; `SET_SPOOL_ID` must stay first in an edit | `test_ams_backend_afc*.cpp`, `test_afc_lane_info_commands.cpp`, `test_afc_toolchanger_mount_state.cpp` | |
| 5 | A swap reported done while the carriage moves | ToolChanger and `test_ams_backend_indx*.cpp` | Closed: the changer's own end is believed over the answer, in `test_ams_engine_backend.cpp` |
| 6 | Gate map overwritten; a gate's heater left on | `test_ams_backend_happy_hare*.cpp`, `test_dryer_backend_equivalence.cpp` | Closed: a refused dryer stop leaves the cycle showing |
| 7 | Cold eject of seated filament (grinds it); heating the wrong lane | `test_ams_backend_ad5x_ifs*.cpp` (the menu word against the route) | Closed: the three sends stay apart, so Klipper runs the unclamp whatever the retract answered |
| 8 | A cut on an empty nozzle; fan or G-code state not restored; a bad argument shuts Klipper down | `test_ams_backend_cfs*.cpp`, `test_ams_cfs_failed_command.cpp`, `test_ams_cfs_flat_schema.cpp` | |
| 9 | A write during a print resets pressure advance; a batch overlaps a print start | `test_ams_backend_snapmaker*.cpp`, `test_snapmaker_batch_filament_ops.cpp`, `test_ams_backend_multiace.cpp` | Closed: a MultiACE dryer out of reach still reads as on |
| 10 | Anything | All of the above and `test_ams_backend_conformance.cpp` | |

Step 10 runs all of them. Every step also runs `test_ams_backend_conformance.cpp`, `test_ams_paused_filament_ops.cpp`,
`test_ams_filament_op_claim.cpp`, `test_ams_klipper_restart_expiry.cpp` and
`test_lane_backend_observations.cpp`. The rules in "What the engine decides" are tested once, on
the engine, and the per-backend copies of those tests go. Steps 2, 7, 8 and 9 want one load, one
unload and one refused command on a real machine before they land; steps 1 and 3 have no machine
here and get the mock only.

Order after the pilot: hardware we can reach (2), then small and proven (3), then the largest
saving (4). CFS is late because it needs both hooks and is among the most used.

## Comments

The comment pass happens in the step that converts the file, never as its own sweep. Test for each:
cut the history; if what is left still explains the code to a new reader, keep only that.

- **Goes:** what the code used to do, which commit or user report changed it, bundle ids and issue
  stories (a bare `#981` may stay), a sentence the code already says, a paragraph defending a past
  edit, everything explaining a private job machine that is gone.
- **Stays, shortened:** what a firmware does and where that was read ("early-returns when the head
  sensor is empty, zmod_ifs.py"), units, why an order matters, why a lock is or is not held.
- **Moves to `docs/devel/FILAMENT_BACKEND_*.md`:** anything over about six lines that describes the
  firmware and not the line below it: command dialects, file formats, sensor truth tables, state
  machines. The code keeps one sentence and the doc's section name.

In the studies' samples about 15% was plain waste and 61% of the comments around operations were
firmware facts, often the only record of them. That is why the target is about a third fewer, not
a tenth of what is there.

## Limits

- **No RTTI, no exceptions:** plain structs, function pointers in tables, `type_tag` for
  capabilities, pointer `any_cast`. JSON through `json_utils.h`.
- **ESP32 flash:** the tables are `constexpr`, so they sit in flash. New templates are
  `read_rows` (one per struct, a loop) and `take_scalar` (one per field): move repeated ones to a
  shared function if the size gate shows it. No measurement exists yet; step 1 needs one from a
  `train/**` push before it lands. Expect growth in steps 1 to 3 and a net loss from step 4.
- **Memory per printer:** an `AmsJob` is roughly 130 bytes and three small maps are empty until
  used. One plan is alive per running job.
- **Ratchets:** `ams_backend.h` gains no virtual. The engine adds 15, two of which every
  backend must write, in place of the `do_*`, availability and dryer overrides.

## The honest total

| | Today | After | |
|---|---|---|---|
| Code | 43,301 | about 38,200 (36,800 to 39,800) | -12% |
| Comments | 20,095 | about 13,800 (12,600 to 15,100) | -31% |
| Both | 63,396 | about 52,000 | -18% |

The issue's count of 42,726 and 20,009 was before the fixes, which added 575 and 86. Both totals
include 1,161 lines of code and 159 of comments in files no step touches.

Half the code is not reachable. Most of it reads eleven firmwares that really differ, and no
engine removes that. What changes is where a rule lives: the last round fixed the same six rules in
three to six backends each, and next time each is one fix. The tree grows by a few hundred lines in step 1
and is smaller than today from about step 3. Measured, step 1 grew it by 256 code lines and 46
of comments; step 2 took 424 code lines and 686 of comments out again, step 3 another 392 and 426, and step 4 124 and 1,893 (AFC's parsers
included). AFC kept about 950 code lines more than its estimate, so the honest code total is nearer
39,200 than 38,200, and its comments about 770 fewer.

**Measured at the end of step 10,** over every `ams_backend*`, `ams_subscription_backend*` and engine
file, the mock included: code 45,215 to 43,420 (-4%), comments 20,868 to 9,036 (-57%). The code came
out well above the estimate and the comments well below it: what the later steps took for
duplicated rules was the firmware's own, as each of them says.

## Unproven

- Step 10 ran against test doubles. It moves every backend's check and homing path without meaning to
  change either; no printer has run a load, an edit or a restart on it.

- Step 1 ran against test doubles and never on an OpenAMS. The hard cases are still only
  syntax-checked.
- That `M400` waits out every script, including ones that pause inside. It is
  `wait_out_script()`'s rule and has not been on hardware.
- That a refused OpenAMS command on the filament panel, whose error dialog now opens, does not
  show beside a console one: `fault_surface_correlation` matches exact text.
- Step 9 ran against test doubles; no U1 or MultiACE has had a load, a batch, an edit or a refused
  command from it.
- Step 8 ran against test doubles; no K1, K2 or community box has had a load, a change, an edit or
  a refused command from it.
- The after-numbers for the seven backends nobody rewrote a sample of.
- That Moonraker answers scripts in the order it got them. Dropping CFS's bypass counter rests on
  it; the dryer does not.
- Step 7 ran against test doubles; no AD5X has had a load, an unload or a refused command from it.
  That joining its three eject commands behaves as three sends do on native ZMOD: not joined.
- Step 2 ran against test doubles; no ACE has had a load, an unload or a refused command from it.
- Step 3 ran against test doubles; no QIDI Box has run a command from it. That `M603` and
  `EXTRUDER_LOAD` raise when they fail, which the nozzle rule rests on, has not been seen.
- Step 4 ran against test doubles; no AFC printer has had a load, a tool change, an edit or a
  refused command from it. Whether AFC's error frame always comes within 2 s of the answer, which
  the nozzle rule rests on, was read in its source and not measured.
- That no firmware has a cancel that skips Klipper's queue. Each step checks its own.
