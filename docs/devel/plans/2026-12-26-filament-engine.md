# One filament engine under eleven backends

**Issue:** prestonbrown/helixscreen#2422. **Date:** 2026-12-26. **Status:** design and headers, nothing converted.
**Goal (Preston):** refactor as much as possible and clean up comments, for a clean, maintainable codebase. Bugs first.

Eleven backends (AFC, Happy Hare, CFS, AD5X IFS, Snapmaker U1, MultiACE, ToolChanger, INDX, ACE,
QIDI, OpenAMS) each carry their own version of the same work: send a command, show it as busy,
decide when it is over, take it back when Klipper refuses, merge a status frame into a lane,
write an edit. This plan moves that work into one class, `AmsEngineBackend`.

Counts are non-blank lines at 0304a368ad. The four bug-fix branches (`audit/fix-heat`, `-afc`,
`-ace-cfs`, `-rest`) land first and this work starts from the result.

## The rule

**A backend answers questions about its firmware; the engine acts.** A backend turns a request
into plain data (this command, this action to show, this is the tail that must run) and a status
frame into plain data (this lane reads PLA, red, present). It never locks, sends, emits an event,
sets a busy state, counts a timeout, or repeats a check (started, busy, printing, slot range,
value range, dryer limits). Anything two backends would decide the same way is the engine's.

**A new backend writes:** `handle_status()`, which fills a `LaneReading` per lane and calls
`converge_lane_locked()` and `report_action_locked()`; `plan_job_locked()`; `plan_edit_locked()`;
and its traits. If the hardware has them, also a device action table, `dryer_locked()` with
`dryer_gcode_locked()`, and path segments. OpenAMS writes 181 lines for jobs, edits and dryer
together.

## The types

Headers: `include/ams_job.h`, `include/ams_lane_plan.h`, `include/ams_field_rows.h`,
`include/ams_action_table.h`, `include/ams_engine_backend.h`. Three studies each sketched an
engine; this is one, and the last column says which overlap it settles.

| Type | What it is | Choice made |
|---|---|---|
| `JobRequest`, `JobPlan` | What was asked, and the script plus facts about it | One `plan_job_locked(want, plan)` in place of nine `plan_*` virtuals, three `*_gcode_locked` virtuals, `BypassPlan`, and each backend's `eject_lane`. "Is it offered?" is the same call with the plan thrown away, so a button and its command cannot disagree |
| `AmsJob` | The job shown and the firmware's own action beside it | Owns every busy, ERROR and stuck state. Only an action the firmware reports can get stuck; a job of ours always ends |
| `JobOutcome`, `JobVerdict` | How the script ended; what the backend makes of it | Replaces "failure after ok" (CFS only) and "on job done" with one hook every backend has |
| `LaneReading` | One frame's word on one lane | As the state study drew it, less one flag |
| `EditPlan` | How an edit is stored | The state study's, over the capability study's `LaneWrite`. Commands are one script, so Klipper takes the edit up to the refused line and the lane goes back whole. `ack_first` and `after_locked` are gone |
| `DeviceActionSpec`, `ActionState` | A control's command and its value now | The capability study's, plus: the engine remembers a value the firmware never publishes |
| `DryingRequest` (exists) | Start or stop a dryer | No second request type. `EngineDryer` is a member, so a backend with no dryer has no dryer code |
| Constant facts | Type, topology, remap strategy, "owns the tool map" | **No new struct.** They join `BackendTraits`, which already exists and already feeds the mock |

What the engine deletes when the last backend is converted: `record_once_written()`,
`withdraw_edit_if_rejected()` and `firmware_edits_out_` (the undo from `audit/fix-rest` does it
for all), every private "operation generation", both hand-written stuck timers, the separate
`*_available()` overrides, and the dead `reset_tool_mappings()` overrides (74 lines). At the end
`AmsEngineBackend` and `AmsSubscriptionBackend` become one class again; two exist only so that
converted and unconverted backends can live side by side.

### What the hard cases changed

Written against the headers: the OpenAMS pilot, CFS change-tool in its three dialects, AD5X
unload and eject. All compile. The first drafts did not fit in five places:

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

The three dialects of CFS differ only in data: the box.py plan sets `failure_report`, the K1 and
K2 plans set `home_first` and `unwind`, and the script comes from the existing builders. For AD5X
the menu word (Eject or Unload) and the command now read one function, `unload_route_locked()`;
today they are two copies kept equal by a test.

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

The full pilot, both hard cases, and an implementation of the engine that compiles (509 lines)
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

The order for one job: claim and print gate (unchanged, `run_filament_op`), plan, begin, started
hook, unlock, event, G28 if asked, script, answer, ended hook, state, event, then the unwind or
the cooldown.

## What the engine decides, once

| Rule | Settled by |
|---|---|
| State changes when Klipper ran a command, not when it was sent (dryer stop, bypass off, a setting) | `send_then()` |
| A timeout is not an end. The engine sends `M400`, which is answered only behind the script, and asks again until it is | `wait_out_script()` from `audit/fix-ace-cfs` |
| A homing failure ends the job, since nothing of it was sent | `JobOutcome::NotSent` |
| A refused edit goes back whole: lane, record, link. A newer edit keeps the lane | `undo_edit()` from `audit/fix-rest` |
| A script that turns the nozzle off in its last line gets that line sent when it fails, unless a print holds the printer | `NozzleHeat::ScriptTurnsOff` |
| A Klipper restart ends every job, drops remembered setting values and dryer cycles | `on_klipper_restarted()` |
| An action the firmware reports for longer than its budget reads as an error | `AmsJob::expire()`, 15 min default |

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

ToolChanger's feed run and U1's batch override `do_load_filament()` and its siblings, which is why
those are not `final`.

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
| 1 | OpenAMS | jobs, edits, dryer, readings | 1,201, 960 | 180, 130 |
| 2 | ACE | device actions, insert check, bypass | 2,847, 2,430 | 1,004, 650 |
| 3 | QIDI | field rows, nozzle rule | 1,703, 1,400 | 594, 400 |
| 4 | AFC | `FirmwareReport`, budgets, remembered values | 6,812, 5,660 | 3,154, 2,050 |
| 5 | ToolChanger, INDX | none | 4,891, 4,280 | 1,770, 1,170 |
| 6 | Happy Hare | gates on `EngineDryer` | 5,093, 4,240 | 1,382, 950 |
| 7 | AD5X | none | 5,081, 4,470 | 3,472, 2,200 |
| 8 | CFS | none | 4,923, 4,270 | 2,793, 1,850 |
| 9 | Snapmaker, MultiACE | none | 5,379, 4,770 | 2,144, 1,470 |
| 10 | Shared base folded into one class | removes the old hooks | 3,635, 3,185 | 3,357, 2,400 |
| | The engine itself | | 0, 1,050 | 0, 250 |

"After" for OpenAMS jobs and for AFC, ACE and QIDI samples comes from written-out rewrites; the
rest is estimated and good to about a third of each saving. Files: `include/ams_backend_<name>*.h`
and `src/printer/ams_backend_<name>*.cpp`; step 10 is `ams_backend` and `ams_subscription_backend`.

What could break on hardware, and what pins it today (`tests/unit/`):

| # | Could break | Pinned by | Gap to close in the step |
|---|---|---|---|
| 1 | Wrong FPS lane unloaded; dryer left on | `test_ams_backend_openams.cpp`, `_2` | Failure tests change from idle to ERROR. A refused dryer stop |
| 2 | Load on the wrong unit; feed assist on the wrong slot | `test_ams_backend_ace.cpp`, `_multiunit` | |
| 3 | Nozzle left hot; wrong material row written | `test_ams_backend_qidi.cpp`, `_2`, `_3` | Busy at dispatch |
| 4 | An Idle echo ends a running job; ERROR held over a later Idle; `SET_SPOOL_ID` must stay first in an edit | `test_ams_backend_afc*.cpp`, `test_afc_lane_info_commands.cpp`, `test_afc_toolchanger_mount_state.cpp` | |
| 5 | A swap reported done while the carriage moves | ToolChanger and `test_ams_backend_indx*.cpp` | |
| 6 | Gate map overwritten; a gate's heater left on | `test_ams_backend_happy_hare*.cpp`, `test_dryer_backend_equivalence.cpp` | |
| 7 | Cold eject of seated filament (grinds it); heating the wrong lane | `test_ams_backend_ad5x_ifs*.cpp` (the menu word against the route) | A lane left clamped after a failed retract |
| 8 | A cut on an empty nozzle; fan or G-code state not restored; a bad argument shuts Klipper down | `test_ams_backend_cfs*.cpp`, `test_ams_cfs_failed_command.cpp`, `test_ams_cfs_flat_schema.cpp` | |
| 9 | A write during a print resets pressure advance; a batch overlaps a print start | `test_ams_backend_snapmaker*.cpp`, `test_snapmaker_batch_filament_ops.cpp`, `test_ams_backend_multiace.cpp` | |
| 10 | Anything | All of the above and `test_ams_backend_conformance.cpp` | |

Every step also runs `test_ams_backend_conformance.cpp`, `test_ams_paused_filament_ops.cpp`,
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
  shared function if the size gate shows it. No measurement exists yet; step 1 gets one from a
  `train/**` push before it lands. Expect growth in steps 1 to 3 and a net loss from step 4.
- **Memory per printer:** an `AmsJob` is roughly 130 bytes and three small maps are empty until
  used. One plan is alive per running job.
- **Ratchets:** `ams_backend.h` gains no virtual. The engine adds 14, two of which every
  backend must write, in place of the `do_*`, availability and dryer overrides.

## The honest total

| | Today | After | |
|---|---|---|---|
| Code | 42,726 | about 37,900 (36,500 to 39,500) | -11% |
| Comments | 20,009 | about 13,700 (12,500 to 15,000) | -32% |
| Both | 62,735 | about 51,600 | -18% |

Half the code is not reachable. Most of it reads eleven firmwares that really differ, and no
engine removes that. What changes is where a rule lives: a fix like the four now in flight, each
made in three to six backends, becomes one fix. The tree grows by a few hundred lines in step 1
and is smaller than today from about step 3.

## Unproven

- Nothing was built or run: headers and proofs pass `scripts/syntax_check.py` only.
- That `M400` waits out every script, including ones that pause inside. It is `audit/fix-ace-cfs`'s
  rule and has not been on hardware.
- That ERROR in place of idle on CFS stock firmware does not show a second dialog beside the
  decoded console one. `fault_surface_correlation` matches exact text; check it in step 8.
- The after-numbers for the seven backends nobody rewrote a sample of.
- That U1, ToolChanger and INDX can move their edit side state to `on_edit_written_locked()`.
- That joining AD5X's three eject commands behaves as three sends do on native ZMOD.
- That no firmware has a cancel that skips Klipper's queue. Each step checks its own.
