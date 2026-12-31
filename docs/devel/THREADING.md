# Threading & Lifecycle

The single source of truth for HelixScreen's threading, async-callback, and object-lifetime
rules. **Every rule here exists because something crashed in production** - issue numbers
are cited so you can read the original failure.

Threading violations in `src/network/`, `src/bluetooth/`, and `src/printer/`, plus lifecycle
bugs in `src/ui/`, account for the majority of field crashes on K1/AD5M/CC1 targets. Those
devices are 32-bit, memory-constrained, and single-core enough that races which are
theoretical on a desktop are reproducible on hardware.

Read this before writing code that crosses a thread boundary, observes a subject, or
destroys a widget. `ARCHITECTURE.md` describes what the system *is*; this doc describes what
you must *do*.

## Invariants at a glance

Each of these fails **silently at compile time** and crashes later, usually on a customer's
printer rather than your desk.

| # | Invariant | Failure mode if violated | Refs |
|---|-----------|--------------------------|------|
| 1 | Never call `lv_*` or `lv_subject_set_*` from a background thread | LVGL assertion → infinite `while(1)` on ARM; app hangs | - |
| 2 | Never write bare `if (tok.expired()) return;` on a bg thread, then touch `this` | TOCTOU use-after-free | L081, #707 |
| 3 | Never delete a widget synchronously inside a queued callback | Event-list corruption → SIGSEGV in `lv_event_mark_deleted` | #776, #190, #80 |
| 4 | Never observe a dynamic subject without passing its `SubjectLifetime` to the `observe_*` factory | Use-after-free on reconnect/rediscovery | #705 |
| 5 | Never `std::thread(...).detach()` for one-shot work | `EAGAIN` → `std::system_error` → `std::terminate` | #724, #837, L083 |
| 6 | Never `ObserverGuard::release()` in normal cleanup - use `reset()` | Leaks `LambdaObserverContext`, corrupts rendering | #579 |
| 7 | Never delete container children inside an input event handler | Child-list iteration corrupted → SIGSEGV | - |
| 8 | Every `init_subjects()` self-registers its `deinit_subjects()` | Crash in `lv_observer_delete` at shutdown | - |
| 9 | A raw `lv_timer_t*` canceled in `cleanup()` must also be canceled in the destructor | Armed timer firing on a freed `this` | #1173, #750, #751 |

Invariants 2 and 9 have automated gates (`scripts/check_l081_anti_pattern.py`,
`scripts/check_timer_destructor_cancel.py`), run by `scripts/quality-checks.sh` on every
commit. The rest are reviewed by humans.

---

## 1. LVGL is single-threaded

**LVGL is not thread-safe.** All widget creation and modification must happen on the main
thread.

The dangerous misconception is that `lv_subject_set_*()` is safe because it only updates a
value. It is not:

```cpp
// ❌ DANGEROUS - looks safe, isn't
void update_from_websocket_thread(int temp) {
    lv_subject_set_int(temp_subject, temp);  // Triggers observers!
}
```

Subject updates trigger bound observers, and those observers call widget APIs -
`lv_label_set_text()` → `lv_obj_invalidate()`, `lv_obj_set_hidden()` → `lv_obj_invalidate()`.
Any widget modification while `lv_timer_handler()` is rendering trips the
`!disp->rendering_in_progress` assertion, which on embedded targets is an infinite loop.

Real case: a WebSocket callback called `FilamentSensorManager::discover_sensors()`, which
called `lv_subject_set_int()`. When LVGL happened to be mid-render, the app hung and stopped
answering pings.

### The safe bridge: `queue_update()`

```cpp
#include "core/update_queue.h"

// ✅ CORRECT - defers to the main thread
void update_from_websocket_thread(int temp) {
    helix::ui::queue_update([temp]() {
        lv_subject_set_int(&temp_subject, temp);
    });
}

// With owned data - unique_ptr overload for RAII transfer
auto data = std::make_unique<MyData>(value, text);
helix::ui::queue_update(std::move(data), [](MyData* d) {
    lv_subject_set_int(&my_subject, d->value);
    // d is deleted automatically after the callback
});
```

`UpdateQueue` is a mutex-protected queue of tagged callbacks (`std::queue<TaggedCallback>`). Lambdas are enqueued from any
thread and drained on the main thread by an LVGL timer that `UpdateQueue::init()` creates with
LVGL's default refresh period, `LV_DEF_REFR_PERIOD` (33 ms)
(`include/core/update_queue.h#UpdateQueue/init/"LV_DEF_REFR_PERIOD"`), the period LVGL gives the
display refresh timer (`lib/lvgl/src/display/lv_display.c#lv_display_create/"LV_DEF_REFR_PERIOD"`).
One pass of `src/application/application.cpp#main_loop`:

```
1. process_notifications()   ← dequeue Moonraker JSON
2. lv_timer_handler()        ← runs every LVGL timer whose period has elapsed:
     UpdateQueue::process_pending()   drains all queued lambdas, once per period
     display refresh timer            renders invalidated widgets
     input reads, animations, the rest
3. sleep until the next timer is due (5 ms floor, 33 ms cap while the display is awake)
```

The period is not shorter because the drain timer sets how often an idle loop wakes:
`lv_timer_handler()` returns the time until the soonest timer and the loop sleeps that long, so
a sub-frame drain period holds an idle loop at its 5 ms floor
(`tests/unit/test_update_queue.cpp#"drain timer does not wake the main loop faster than a frame"`).
A lambda waits up to one period for its drain, and a render can land in between. What the
queue guarantees is serialization: the drain runs inside the same timer walk as rendering, so a
queued `lv_subject_set_*()` never interleaves with a render in progress. Do not write code that
depends on which of the two runs first in a given pass.

**Why not LVGL's native `lv_async_call()`?** It does not cross threads. It creates a one-shot
LVGL timer (`lib/lvgl/src/misc/lv_async.c#lv_async_call`), and `lv_timer_create()` links it
into LVGL's timer list without taking the LVGL lock
(`lib/lvgl/src/misc/lv_timer.c#lv_timer_create`), so a background thread calling it races the
main thread's timer walk.

### When you need it

Always, when on a background thread and you:
- create or modify widgets (`lv_obj_*()`)
- update subjects (`lv_subject_set_*()`) - subjects trigger observers
- are in a WebSocket callback (libhv event loop thread)
- are in a network or file-I/O completion handler
- are in a timer callback from a non-LVGL timer

Not needed when:
- already on the main thread (LVGL event handlers, `lv_timer_create()` callbacks)
- doing pure computation with no LVGL calls
- only logging, or updating non-LVGL state

**Key heuristic:** if you're in a callback from libhv, `std::thread`, or any networking
library, assume you are on a background thread.

### Threading model

```
MAIN THREAD              LIBHV THREAD           UTILITY kThreads
─────────────            ─────────────          ───────────────
main_loop()              libhv Event Loop       UpdateChecker
  ├ process_notifs()       ├ WebSocket conn     TelemetryManager
  └ lv_timer_handler()     ├ JSON-RPC parse     CrashReporter
     ├ process_pending()   ├ Auto-reconnect     ───────────────
     └ display refresh     └ HTTP transfers            │
         ▲                        │                     │
         │                        │ queue_update(λ)     │ queue_update(λ)
         │                        ▼                     ▼
         └──────────────── UpdateQueue (mutex) ◄────────┘
```

### Reference implementations

- `src/printer/printer_state.cpp` - the `set_*_internal()` pattern (`set_klippy_state()` →
  `set_klippy_state_internal()`, and likewise for `set_klipper_version()`,
  `set_printer_connection_state()`)
- `src/network/wifi_manager.cpp` - every event handler parses on the background thread, then
  marshals to main:

```cpp
void WiFiManager::handle_scan_complete(const std::string& data) {
    auto networks = parse_networks(data);   // kBg thread - no LVGL calls
    helix::ui::queue_update([networks = std::move(networks), cb = scan_callback_]() {
        cb(networks);                        // Main thread - widgets now safe
    });
}
```

### Multi-backend coordination (AmsState)

`AmsState`'s own state is main-thread only, with no lock: its methods assert
`helix::ui::is_main_thread()`. A backend emitting an event on a background thread only posts a
`queue_update()`; the queued body reads backend state and writes subjects on the main thread.
Each backend's callback captures its index at registration time, and only backend 0's events
write the slot subjects. The queries background threads do make go to state with
its own guard: `AmsBackendRegistry` (backend list, `std::mutex`, held across calls into a
backend, so the order is registry -> `AmsBackend::mutex_`), `RunoutGrace` (unload grace, leaf
mutex) and the action atomic.

Slot subjects are the flat `slot_colors_[]` / `slot_statuses_[]` arrays, written for backend 0
only. Because all subject writes happen on the LVGL thread, the subject values themselves need
no further synchronization.

---

## 2. Async callback safety: `AsyncLifetimeGuard`

Background-thread callbacks that touch UI must be guarded against the owning
modal/overlay/panel being dismissed before the callback fires. `AsyncLifetimeGuard`
(`include/async_lifetime_guard.h`) is a generation-counter utility for exactly this.

**Who has one already:**
- `Modal` - `lifetime_` member; `hide()` calls `invalidate()` automatically
- `PanelBase` and `OverlayBase` - both inherit two guards from `ViewLifecycleBase`
  (`include/panel_lifecycle.h`). `lifetime_` is screen-scoped: every deactivation
  invalidates it, so park work there whose result only matters while the view is on
  screen. `object_lifetime_` is object-scoped: it survives deactivation and dies at
  `cleanup()`/destruction, for work the view owes the machine rather than the screen
  (an abort the printer must acknowledge, a settings write, a power-off handshake)
- **Standalone classes** - declare your own: `helix::AsyncLifetimeGuard lifetime_;`

### Two correct forms

**Short form - `lifetime_.bg_cb(tag, fn)`.** Preferred when there is no background-side
parsing worth keeping off the main thread. It returns a callable that auto-defers the whole
body, so no `expired()` check ever appears on the background thread:

```cpp
api_->rest().get_strips(
    lifetime_.bg_cb("LedController::on_strips", [this](const Resp& r) {
        // runs on the main thread; safe to touch this->member
        wled_.add_strip(r);
        emit_event(EVENT);
    }),
    [](const Err& e) { spdlog::warn("get_strips failed: {}", e.message); });
```

**Long form - `tok.defer(tag, fn)`.** Use when you have real background-side work (a large
JSON parse) worth keeping off the main thread. Do the parsing into **local** objects, then
defer only the mutation:

```cpp
auto tok = lifetime_.token();
api_->rest().get_strips(
    [this, tok](const Resp& r) {
        // kBg: parse, validate, build LOCAL objects - no `this` access
        Local out = parse(r);
        // MAIN: only the mutation
        tok.defer("LedController::on_strips_apply",
                  [this, out = std::move(out)]() mutable {
            wled_.set_all(std::move(out));
        });
    },
    [](const Err& e) { spdlog::warn("get_strips failed: {}", e.message); });
```

### FORBIDDEN: bare `if (tok.expired()) return;` on a background thread

This is L081 Mechanism C (cluster `pstat-async-delete`) - a TOCTOU race. The owner can be
destroyed between the check and the access:

```cpp
// ❌ BANNED - UAF if `this` is destroyed after the check
api_->rest().get_strips([this, tok](const Resp& r) {
    if (tok.expired()) return;
    member_ = r;            // race with the destructor
    emit_event(EVENT);
});

// ❌ ALSO BANNED - `lifetime_.defer` is a member access on `this`
api->fetch([this, token]() {
    if (token.expired()) return;
    lifetime_.defer([this]() { update_ui(); });
});
```

The fix is never "add a check" - it is to defer, so the guard is evaluated atomically on the
main thread. Use `bg_cb` or `tok.defer` as shown above.

**Enforcement, in three layers:**

1. **Lint gate** - `scripts/check_l081_anti_pattern.py` flags an `expired()` check followed
   within 10 lines by a `this` access (`this->`, `api_->`, `emit_event(`, any
   `member_trailing_underscore` deref, member mutex locks). Runs on every commit via
   `scripts/quality-checks.sh`. An `expired()` check followed *only* by `return;` or
   local-only work is permitted.
2. **Runtime detector** - lives inside `LifetimeToken::expired()`, so it fires on both
   `.expired()` and `->expired()`. Emits a `cluster:pstat-async-delete Mechanism C` warning
   once per callsite.
3. **Strict mode** - native/dev builds with `HELIX_STRICT_BG_THREAD_CHECK=1` abort on hit, so
   a new instance fails the test suite. `HelixTestFixture` opts in by default.

**Release builds are exempt from the abort.** `HELIX_RELEASE_BUILD` (defined by the
`mk/cross.mk` cross-targets) compiles out the abort branch and ignores the env var. The
detector still emits the telemetry anomaly and a debug log, but it never crashes a user.
Don't "fix" a missing abort in a release build.

**Per-line opt-out** (rare - only for dtor-joined worker threads with thread-private state):

```cpp
if (tok.expired()) return; // L081_OK: synchronous wait wrapper, dtor joins this thread
```

See `src/camera/camera_stream.cpp` for legitimate examples.

**The comment silences the lint gate, not the runtime detector.** For a site that runs on a
background thread every launch, that leaves the anomaly channel emitting a hit per launch
forever. Use `expired_no_lvgl()` there - same atomic load, no report:

```cpp
// L081_OK: loop condition on the thread the owner joins; no LVGL below.
while (!poll_token.expired_no_lvgl() && running_.load()) { ... }
```

It is legitimate only where nothing after the check touches LVGL: a loop condition on a
dtor-joined thread, a buffer exclusive to that thread, or a sweep over some *other* object's
token. Anything that mutates a widget still owes you `expired()` + `defer()`. The lint gate
matches this spelling too, so it keeps watching the site - and it still wants the
`// L081_OK: <why>` note next to it.

Why it exists: the detector cannot distinguish these from the real anti-pattern, and such
legitimate sites (the WiFi state-observer sweep, `CameraStream`) would otherwise drown a
genuine Mechanism C hit in `bg_tok_expired_check` telemetry.

### TOCTOU rule: `tok.defer()` vs `lifetime_.defer()`

- **From a background thread:** always `tok.defer()`. The token holds its own `shared_ptr` to
  the generation counter, so it is safe even while the owner is being destroyed.
- **From the main thread:** `lifetime_.defer()` is fine - `this` is guaranteed valid.

`lifetime_.defer()` on a background thread reads `this->lifetime_`, which is the #707 race.

### Cancel-and-retry

```cpp
lifetime_.invalidate();            // expire all outstanding tokens
auto tok = lifetime_.token();      // fresh token for the new attempt
api->test([this, tok]() { ... });
```

### Key properties

- `defer()` queues via `queue_update()` and silently skips if invalidated before it runs
- `token()` returns a `LifetimeToken` for non-queue callbacks (timers, state-machine handlers)
- Safe after owner destruction - tokens hold a `shared_ptr` to the counter, not a pointer to
  the owner
- The destructor calls `invalidate()` automatically

### A token guards the owner, never the widget: `WidgetRef`

`AsyncLifetimeGuard` tokens, and `observe<int>`'s `weak_alive`, expire with their
**owner**. A widget runs on a different clock: a raw `lv_obj_delete()` of the tree, a
hot-reload rebuild, or a backdrop tap dismissing a modal frees it while the owner, and every
token keyed on the owner, stays valid. A deferred callback that null-checks a cached raw
`lv_obj_t*` member then walks freed memory with its guard reading "alive".

Hold a cached widget as `helix::ui::WidgetRef` (`include/ui_widget_ref.h`). It listens for
the widget's own `LV_EVENT_DELETE` and becomes `nullptr`, whichever path deleted it; assigning
a new widget or `nullptr` unhooks the old one, and so does its destructor. It converts to
`lv_obj_t*`, so call sites stay as they are, but null is still null: an LVGL setter handed a
cleared handle crashes, so a path that can run after the widget dies checks it first. It
neither copies nor moves (the hook carries its address), so it lives as a member or in a
fixed-size array. `safe_delete_deferred()` takes one directly.

A hand-written `LV_EVENT_DELETE` hook is still right when the delete has to do more than
clear a pointer (drop rows, cancel a timer, clear a static owner). Raw `lv_obj_t*` members
are ratcheted by `scripts/check_cached_widget_pointers.py`; opt out with
`// WIDGET_PTR_OK: <reason>`.

### One deferral form per job

| Form | Use |
|------|-----|
| `object_lifetime_.defer(tag, fn)` / `lifetime_.defer(tag, fn)` | main thread, work bound to an object |
| `guard.bg_cb(tag, fn)` | built on the main thread, handed to a background API; it defers and guards |
| `queue_update(tag, fn)` | work bound to no object: singletons reached through `instance()`, process-wide UI such as `BusyOverlay`, work that must run even if its requester is gone |
| `queue_widget_update(obj, fn)` / `queue_invalidate(obj)` | work bound to a widget, skipped once it is deleted. A raw `lv_obj_t*` here is LVGL-thread only; a background thread passes a `helix::ui::WeakWidget` made on the LVGL thread (`include/ui_widget_ref.h`) |
| `run_next_tick(token, fn)` / `run_next_tick(fn)` | needs LVGL's async list (outside the current event dispatch and outside the UpdateQueue batch) |

`lv_async_call(` outside `include/ui_next_tick.h`, the `void*` `async_call`, and
`helix::async::` are lint-gated in `scripts/code_lint.sh`; the opt-out is
`// LV_ASYNC_OK: <reason>`.

### Deprecated - do not use in new code

`shared_ptr<bool> callback_guard_` / `alive_guard_`, `shared_ptr<atomic<bool>> alive_`,
`shared_ptr<atomic<uint64_t>>` generation counters, and `weak_ptr<bool>` for callback
safety. All replaced by `AsyncLifetimeGuard`.

---

## 3. No synchronous widget deletion inside queued callbacks

Every synchronous widget deletion inside an UpdateQueue-drained callback is a latent #776
crash. Multiple sync deletions batched into one `process_pending()` corrupt LVGL's global
event linked list → SIGSEGV in `lv_event_mark_deleted` (#776, #190, #80).

**What counts as "inside a queued callback"** - everything that runs through
`process_pending()`:

- `helix::ui::queue_update(...)` lambdas
- `register_overlay_close_callback(...)` lambdas
- `AsyncLifetimeGuard::defer(...)` / `lifetime_.defer(...)` lambdas
- `LifetimeToken::defer(...)` / `tok.defer(...)` lambdas
- `observe<int>` / `observe<const char*>` callbacks (deferred through `queue_update` since #82)

**Banned APIs and their replacements:**

| ❌ Banned inside queued callbacks | ✅ Use instead |
|-----------------------------------|----------------|
| `safe_delete(ptr)` | `safe_delete_deferred(ptr)` |
| `lv_obj_delete(obj)` | `lv_obj_delete_async(obj)` |
| `lv_obj_clean(container)` | `helix::ui::safe_clean_children(container)` |

**Why the replacements are safe:** they route deletion through `lv_obj_delete_async()`, which
posts to LVGL's *own* async list - processed at the end of `lv_timer_handler()`, after our
`process_pending()` returns. Deletions land one at a time across ticks instead of batched
inside our drain. `safe_clean_children()` reparents each child to `lv_layer_top()` and
async-deletes it, so the container appears empty immediately and callers can add new children
right away.

### `lifetime_.defer` does NOT escape the batch

The generation guard protects `this` against use-after-free. It does **not** move the callback
out of `process_pending()` - the callback runs in the *next* batch, which still contains
whatever else was queued for that tick. If you find a comment claiming
"SAFETY: defer runs outside process_pending()" next to a `lifetime_.defer`, the comment is
wrong; fix it.

```cpp
// ❌ CRASH - sync deletion inside an UpdateQueue batch
helix::ui::queue_update("close", [dialog]() {
    helix::ui::safe_delete(dialog);
});

// ❌ STILL CRASH - lifetime_.defer routes through queue_update
lifetime_.defer([this]() {
    lv_obj_clean(container_);
});

// ✅ CORRECT - replace the inner deletion; the outer defer is fine
lifetime_.defer([this]() {
    helix::ui::safe_clean_children(container_);
    rebuild(container_);
});

// ✅ CORRECT - single owned pointer
helix::ui::queue_update("cleanup", [this]() {
    helix::ui::safe_delete_deferred(overlay_);
});
```

**Rule of thumb:** inside any queued callback, treat sync widget deletion as banned. The outer
queue/defer is not the problem - the inner deletion is.

### True escape routes

These genuinely run outside UpdateQueue batches:

- `safe_delete_deferred()` / `safe_delete_deferred_raw()` (`include/ui_utils.h`)
- `helix::ui::safe_clean_children()` (`include/ui_utils.h`)
- `helix::ui::safe_delete_subtree(obj)` (`include/ui_utils.h`) - teardown-safe deletion of a
  whole grid/flex subtree before a rebuild. Synchronously detaches `obj` into an off-tree,
  layout-less condemned container (so an ancestor relayout of the original parent can no
  longer iterate it), sets `LV_LAYOUT_NONE` on `obj`, then async-deletes the condemned
  subtree. This makes a `grid_update` / `flex_update` pass over a being-deleted subtree
  *structurally impossible* rather than merely time-shifted - the #983 teardown counterpart,
  for relayout racing the teardown of a grid during a modal close or panel rebuild.
- `lv_obj_delete_async(obj)` - raw LVGL
- `helix::ui::run_next_tick(...)` (`include/ui_next_tick.h`), the one wrapper over raw
  LVGL `lv_async_call`

---

## 4. `ScopedFreeze` for drain + destroy

When destroying widgets that may have pending deferred callbacks, freeze the queue. This
closes the race where a background thread enqueues between `drain()` and destruction:

```cpp
auto freeze = helix::ui::UpdateQueue::instance().scoped_freeze();
helix::ui::UpdateQueue::instance().drain();
lv_obj_clean(container);       // or safe_delete(), lv_obj_delete()
// freeze thaws on scope exit
```

### The freeze buffers; it does not drop

`tok.defer(...)` and `queue_update(...)` both route through `UpdateQueue::queue()`. During a
`scoped_freeze()` window, callbacks are diverted into `frozen_buffer_` instead of `pending_`.
When the last `ScopedFreeze` destructs, the buffer is spliced back into `pending_` and the
work fires on the next `process_pending()` tick.

This is safe even though the freeze exists to prevent enqueueing against widgets being torn
down: the apply side gates on `AsyncLifetimeGuard`'s generation counter. If the owner died
during the freeze (drain → destroy → freeze releases → buffer splices into pending), the
deferred body sees `gen->load() != snapshot` and no-ops. The freeze still serializes
background threads against drain+destroy without losing the work.

**There is one path.** Plain `defer` preserves first-fire callbacks (baseline state the rest
of the app waits on) across the freeze window, so there is no separate "critical" variant
that bypasses it.

```cpp
client_->register_notify_frame(
    [this, token = lifetime_.token()](const NotificationPtr& notification) {
        // No special variant needed - plain defer buffers across the freeze.
        // The capture shares the frame; a `const json&` one would copy it.
        token.defer("Backend::notify_update", [this, notification]() {
            handle_status_update(*notification);
        });
    });
```

`shut_down_` still drops, because post-shutdown enqueues are unrecoverable. A warning
`[UpdateQueue] DROPPED (shutdown): <tag>` in a device log means a background thread is
enqueueing after `update_queue_shutdown()` ran - that is a real bug, not noise. The main
thread's own drops during teardown log at debug.

### Drain only when queued work can still reach what you delete

`drain()` runs every pending callback synchronously under your stack frame, whoever queued
it. One of them can free or rebuild the object that called the drain (a page rebuild, a
widget recycle, a panel rebuilt by hot reload), and the caller then carries on through
freed or replaced state. Before draining, ask what the drain protects:

| What is being deleted | Drain? |
|-----------------------|--------|
| Objects only you own, deleted through `safe_delete_deferred()` / `lv_obj_delete_async()` | No, but only when no raw-pointer `queue_update` lambda captured them: then nothing queued can reach them, and the deletion already runs outside the batch |
| Widget data behind `observe<>` callbacks reset in the same teardown | No: the reset expires the callback's `weak_alive` token, so the queued callback no-ops |
| Objects that raw-pointer callbacks queued earlier may still touch | Yes, and check liveness after it (below) |

A caller that keeps using its own state after a drain takes a token from a guard that expires
with that state, and stops when `helix::drain_updates_survived(tok)` answers false:

```cpp
// HomePanel: carousel_lifetime_ is invalidated by every carousel build and teardown.
auto freeze = helix::ui::UpdateQueue::instance().scoped_freeze();
if (!helix::drain_updates_survived(carousel_lifetime_.token())) {
    return;   // queued work replaced the pages this call was filling
}
helix::ui::safe_clean_children(container);
```

Nested drains compose: a drain inside a callback (`UpdateQueue::is_draining()` true) runs
only work queued since the outer batch began, and the token check means the same thing at
any depth. Do not build anything that destroys whole panels or sessions to run inside a
drain: `PrinterSwitchFlow` defers to the next tick when `is_draining()` for exactly that
reason.

---

## 5. Subject lifecycle

- **Creation:** in each class's `init_subjects()` (`PrinterState::init_subjects()`,
  `HomePanel::init_subjects()`, …)
- **Lifetime:** app runtime for static subjects; until hardware changes for dynamic ones
- **Updates:** `lv_subject_set_*()` from the main thread only; background threads go through
  `queue_update()`
- **Cleanup:** each `init_subjects()` self-registers its `deinit_subjects()` (see §7)

### Subject ownership: `helix::Subject`

Every subject is a `helix::Subject` (`include/core/subject.h`), never an `lv_subject_t` held by
value, and is set up through `init_*()`, never `lv_subject_init_*()` / `lv_subject_deinit()`, which
LVGL 9.6 deprecates. The `lvgl-subject-api` rule of `scripts/check_source_rules.py`
(`qc_lvgl_subject_api`) fails any site;
a test pinning LVGL's own subject API takes `SUBJECT_API_OK: <reason>`.

A `Subject` owns one `lv_subject_create()` node whose **address never changes** for the life of
the `Subject`. Cached getters, the XML subject registry, `SubjectDebugRegistry`, the
`ObserverGuard` teardown-exempt set and every guard's subject pointer all key on that address
across a printer switch's teardown and re-init.

| Event | Behavior |
|---|---|
| Construction | Creates the node only when LVGL is up and on the main thread: an INT placeholder, `deinitialized` set, not live. `&member` taken in a constructor is already the final address. Constructed before `lv_init()` (namespace-scope statics), the handle stays null and the first `init_*()` creates it, so `&member` before that is `nullptr` (LVGL's null guards report `observer_null_subject`). |
| `init_*()` | Reuses the node whatever its previous type: type, value, previous value and range are written in place as LVGL's init leaves them, nothing is notified or clamped. Refused (`subject_init_before_lvgl`) before `lv_init()`; off the main thread with no node yet it reports `subject_init_off_main_thread` and creates nothing. |
| `init_*()` while live | Orphans the observers (the list is emptied, nothing freed) and reports `subject_reinit_while_live`. A guard still holding one deletes it later; freeing here would make that a double free. |
| `init_string()` | Points at the caller's buffers and copies the initial value with `memmove`, so a value that aliases the buffer survives. The buffers must outlive the `Subject`. |
| `reset()` | Frees every observer and refuses new ones until the next `init_*()`. Keeps the node. The replacement for `lv_subject_deinit()`. |
| Destructor | Never frees inline: marks the node orphaned and queues `lv_subject_delete()` on the update queue (tag `kSubjectReleaseTag`), which checks `lv_is_initialized()` when it runs. Once the update queue itself is destroyed (the atexit chain) the node is left to LVGL's list, which `lv_deinit()` frees. |
| Move | Transfers the node and re-points its owner back-pointer (`user_data`); a moved-from `Subject` holds none. `std::vector<Subject>` growth keeps every address. |

**Why the free is deferred.** Members die in reverse declaration order. A `SubjectManager`
declared above the subjects it registers runs `deinit_all()` after every `~Subject` in the same
object, and an `ObserverGuard` that outlives its subject deletes its observer after the subject
is gone. Both still reach a valid node because the free waits for the queue to drain; the queue
also moves a free that starts on a worker thread onto the main thread. `subject_reset()` on an
orphaned node resets it in place.

**"Initialized" is `is_live()`, never the type.** A node exists from construction as an INT
placeholder, so `type == LV_SUBJECT_TYPE_INT` reads a never-initialized subject as set. Holding the
`Subject`, ask `is_live()`; holding only the pointer, ask `helix::subject_is_live(ptr)`.
`subject_get_bool_or()` uses the same rule.

**`&member` is the node, so pointer arithmetic is wrong.** `operator&` returns the
`lv_subject_t*` every LVGL call takes, so `&arr[0] + i` and `p - &arr[0]` over an array of
`Subject`s compile and yield garbage: the nodes are separate allocations. Index the container.
`std::addressof()` gives the `Subject` itself.

**`subject_reset(ptr)`** is the pointer form for code that holds only `lv_subject_t*`
(`SubjectManager::deinit_all()`, registries). A pointer no `Subject` owns (helix-xml's own
subjects) is reported as `subject_reset_unowned` and left alone.

`HELIX_LOG_ANOMALIES=1` writes every one of these anomalies to stderr, test binary included.

### Static vs dynamic

**Static subjects** exist for the whole app run and need no lifetime token - e.g. the
primary-fan `get_fan_speed_subject()` (the genuinely no-argument overload). Teardown across a
soft restart is covered by `ObserverGuard`'s invalidation epoch instead (§6).

A subject between `reset()` and its next `init_*()`, or never initialized, refuses new
observers (`patches/lvgl_subject_deinit_refuses_observers.patch`): the attach returns NULL,
the `observe<V>()` factory returns an empty guard, and LVGL logs `Subject is deinitialized;
observer refused`. The refusal stops the next init from orphaning the observer, but the
observer is still missing: that warning in a log means something attached before the subject's
owner re-initialized it, and the attach belongs after that init.

**Dynamic subjects** are destroyed and recreated when hardware is rediscovered after a
disconnect. Observing one without a `SubjectLifetime` is a use-after-free:
`reset()` and the subject's destruction free its observer list, but `ObserverGuard` still holds a
dangling pointer into it.

| Source | Method |
|--------|--------|
| `PrinterFanState` | `get_fan_speed_subject(name, lifetime)` - per-fan speeds |
| `TemperatureSensorManager` | `get_temp_subject(name, lifetime)` - per-sensor temperatures |
| `PrinterTemperatureState` | `get_extruder_temp_subject(name, lifetime)`, `get_extruder_target_subject(name, lifetime)` |

The bed and chamber subjects sit between the two: they are owned directly by
`PrinterTemperatureState` for its whole life, but `init_subjects()` / `deinit_subjects()` do
create and expire real tokens for them, and token'd overloads exist
(`get_bed_temp_subject(lifetime)`, `get_bed_target_subject(lifetime)`, and the chamber
equivalents in `include/printer_temperature_state.h`). Use the token'd overload when you
create an observer; the no-argument one is for one-shot reads.

### The pairing rule: hand the token to `observe_*`

`SubjectLifetime` is `std::shared_ptr<bool>` (`include/core/observer_guard.h`), and every
token'd accessor is an **out-param that hands you a copy of a token the owner keeps**:

```cpp
// src/sensors/temperature_sensor_manager.cpp, TemperatureSensorManager::get_temp_subject()
lifetime = it->second->lifetime;   // copy of the manager's own shared_ptr
```

The same shape is in `PrinterFanState::get_fan_speed_subject()`
(`src/printer/printer_fan_state.cpp`) and `PrinterTemperatureState::get_extruder_temp_subject()`
(`src/printer/printer_temperature_state.cpp`).

Death is signalled by the **value**, not by the refcount. Before deiniting a subject the owner
writes `*lifetime = false` and only then drops its own copy - `printer_fan_state.cpp`
(orphaned-fan sweep), `temperature_sensor_manager.cpp` (`// Signal death (#816)`),
`printer_temperature_state.cpp` (`init_extruders()` / `deinit_subjects()`).
`ObserverGuard::reset()` treats either signal as death:

```cpp
auto locked = alive_token_.lock();
subject_dead = !locked || !*locked;   // include/core/observer_guard.h
```

**The rule that actually matters: if you fetch a token, you must pass it to the `observe_*`
factory.**

```cpp
// ❌ Token fetched, never handed to the observer
SubjectLifetime lt;
auto* s = tsm.get_temp_subject(name, lt);
obs_ = observe<int>(s, this, handler);          // does not compile: no lifetime argument

// ✅
obs_ = observe<int>(s, this, handler, lt);
```

The `lifetime` parameter of `observe<V>` has no default, so omitting it does not compile; pass the
token, or `subject_never_freed()` for a subject that outlives the process. (`AnimatedValue::bind`
still defaults it to `{}`, so a missing token there compiles silently.) Without a token the guard's
`has_alive_token_` stays `false`, `subject_dead` can never become `true`, and `reset()` calls
`lv_observer_delete()` on an observer `reset()` already freed.

### Local or member? Not what decides correctness

A caller-local `SubjectLifetime` paired with a *member* `ObserverGuard` is not a
use-after-free. The owner keeps its copy of the token, so the caller's copy falling off the
stack does not drop the refcount to zero and does not expire the guard's `weak_ptr`.

Correct examples of that shape:
`FanStackWidget::bind_fan_observer()` (`src/ui/panel_widgets/fan_stack_widget.cpp`),
`FanControlOverlay::subscribe_to_fan_speeds()` (`src/ui/controls/ui_fan_control_overlay.cpp`),
`src/ui/widgets/power_device_widget.cpp`.

Parallel **members** are still the shape to reach for, but for weaker reasons than "otherwise it
crashes": it is self-documenting at the declaration site that the observer sits on a dynamic
subject, and it stays correct if the token ever becomes exclusively owned by the observing code
(next section).

### Declaration and reset order: either works, given owner-held tokens

For every token in the tree today, order is **not** load-bearing. The caller's copy is never the
last reference while the subject is alive, so destroying it first does not expire the guard's
`weak_ptr` and destroying it last changes nothing. Both of these shipped shapes are safe:

```cpp
// include/ui/temperature_observer_bundle.h - lifetimes declared FIRST,
// so reverse-declaration order destroys the observers first.
SubjectLifetime nozzle_temp_lifetime_;
ObserverGuard   nozzle_temp_observer_;

// include/ui_panel_controls.h - lifetimes declared AFTER the observers,
// so the tokens are destroyed first.
std::vector<ObserverGuard>   secondary_fan_observers_;
std::vector<SubjectLifetime> secondary_fan_lifetimes_;
```

Order **would** matter for a token the observing code exclusively owns - one it created with
`make_shared<bool>` with nobody else holding a copy. No such token exists today: every
`make_shared<bool>` lifetime token in the tree is created by a subject *owner*
(`grep -rn 'make_shared<bool>' src include`). If you introduce one, destroy the **observer
first, token second** - i.e. declare the token **before** the observer:

- **Observer first (token still alive):** `lock()` succeeds, `*token == true`, so
  `lv_observer_delete()` runs against a live subject. Correct.
- **Token first:** the `weak_ptr` expires, `reset()` *skips* `lv_observer_delete()`, and a live
  observer is left orphaned on a live subject while its `LambdaObserverContext` is freed - UAF on
  the next notify. Same failure family the `created_epoch_` machinery exists to prevent
  (`include/core/observer_guard.h`, #985).

When the subject is already dead, both orders are safe: the owner set `*token = false` before
freeing it, and that flag is visible regardless of who dropped their copy when.

### Collections (carousels, slot lists)

Parallel vectors, kept index-aligned, so the declaration reads as a pair:

```cpp
std::vector<ObserverGuard>   carousel_observers_;
std::vector<SubjectLifetime> carousel_lifetimes_;

// Clear
carousel_lifetimes_.clear();
carousel_observers_.clear();

// Add, in lockstep
auto& lt = carousel_lifetimes_.emplace_back();
auto* s = state.get_subject(name, lt);
carousel_observers_.push_back(observe<int>(s, this, handler, lt));
```

Real usage: `ThermistorWidget::bind_carousel_sensors()` in
`src/ui/panel_widgets/thermistor_widget.cpp`. If a subject lookup fails, `pop_back()` the
lifetime slot so the two vectors stay aligned.

### Read-only access

If you only need to read a value once, use the no-token overload -
`tsm.get_temp_subject(name)` and `ps.temperature_state().get_extruder_temp_subject(name)` exist for exactly that, and
they make the intent obvious at the call site. Taking a token and never observing is harmless,
just misleading.

Real usage: `ThermistorWidget::update_display()` in
`src/ui/panel_widgets/thermistor_widget.cpp`.

### Klippy-volatile subjects

Moonraker sends **delta** status updates - changed fields only. A subject fed by a
delta-only field keeps its last value indefinitely across a Klipper restart, because the
field is simply absent from later payloads until it next changes. When a stale value like
that *gates behavior*, it is a live bug rather than a cosmetic one.

That is #1129: a cached `idle_timeout.state == "Printing"`, captured mid-`G28`, survived a
Klipper restart. `is_blocking_operation_active()` therefore treated a freshly-restarted,
idle printer as busy, routed LED/fan/temp commands down the fire-and-forget queue path, and
left the LED in-flight counter pinned - both light buttons grayed out for the rest of the
session.

Declare such a subject with `INIT_SUBJECT_INT_VOLATILE` instead of `INIT_SUBJECT_INT`
(`include/state/subject_macros.h`). It registers the subject and its default into a
`helix::subjects::VolatileSubjects` member, writing that default exactly once so init and
reset cannot drift apart:

```cpp
INIT_SUBJECT_INT(retract_length, 0, subjects_, register_xml);                     // config-derived
INIT_SUBJECT_INT_VOLATILE(idle_timeout_printing, 0, subjects_, volatile_, register_xml);
```

`PrinterState::set_klippy_state_internal()` is the single chokepoint for every Klippy state
change - the webhooks JSON parse, the deferred `set_klippy_state()`, and
`set_klippy_state_sync()` all funnel through it - and it calls `reset_klippy_volatile()`
on a genuine edge only.

**The reset is edge-triggered, in both directions**, and that is load-bearing: a live
`if (klippy_state != READY)` predicate would *not* have fixed #1129, because the stale value
survived past the return to READY. `READY → dead` means nothing Klipper was doing survives;
`dead → READY` means a fresh Klipper with nothing blocking yet.

**Membership is deliberately narrow.** Two rules:

- Only include a subject if its field is delta-only *and* a stale value gates behavior.
  Continuously-streamed state (temperatures, positions) self-heals within a tick - resetting
  it just causes visible flicker.
- Only include it if the reset value is *more* correct than the stale one. `motors_enabled`
  was tried and removed for exactly this reason: right after a Klipper shutdown the steppers
  are affirmatively de-energized, so the stale `0` was truer than a reset to `1`.

Current members, all on `PrinterCalibrationState`: `idle_timeout_printing`,
`manual_probe_active`, `manual_probe_z_position`.

Real usage: `src/printer/printer_calibration_state.cpp`, dispatched from
`src/printer/printer_state.cpp`.

---

## 6. Observers

Create observers with the factories in `include/core/observer_factory.h` rather than raw
`lv_subject_add_observer()` plus `lv_observer_get_user_data()`:

| Factory | Use |
|---------|-----|
| `observe<int>()` | int subject, callback deferred via `queue_update` |
| `observe<const char*>()` | string subject, callback deferred |
| `observe<V>(..., Dispatch::Immediate)` | either subject type, callback inside the notification |
| `observe_print_state<T>()` | typed `PrintJobState` over the raw `print_state_enum` subject, deferred; `Dispatch::Immediate` as the last argument fires synchronously |
| `observe_print_lifecycle<T>()` | typed `PrintState` over the derived `print_lifecycle` subject |

All return an `ObserverGuard` (`include/core/observer_guard.h`) for RAII removal.

The print factories are not sugar: `PrintJobState` and `PrintState` do not share
numbering past index 0, so pairing a factory with the wrong subject (or hand-casting the
subject's int) compiles and silently answers a different question. That mistake shipped
twice - see `architecture/05-printer-state.md` § "Reading print state: typed accessors,
not hand-cast ints".

### Deferred by default

`observe<int>` and `observe<const char*>` **defer their callbacks** through `queue_update()` to
prevent re-entrant observer destruction crashes (#82). Pass `Dispatch::Immediate` as the last
argument **only** when you are certain the callback won't modify observer lifecycle - no
reassignment, no widget destruction. A handler that wants the value now and UI work later is
`Immediate` plus an explicit `lifetime_.defer()` for the later half.

### `reset()` is the default; `release()` almost never is

- **`reset()`** - for all normal cleanup: panel teardown, `LV_EVENT_DELETE` callbacks,
  repopulate paths. It already handles the shutdown case internally via the
  `s_invalidation_epoch` comparison (bumped by `ObserverGuard::invalidate_all()` after
  `StaticSubjectRegistry::deinit_all()`) and the `lv_is_initialized()` guard. The epoch
  replaced an older global `s_subjects_valid` boolean, which could not distinguish an observer
  created *during* a reinit window - on a live subject, so it must be removed - from one
  created before teardown. The epoch only applies to guards without an owner's lifetime
  token; a guard holding the owner's `get_subjects_lifetime()` trusts that token alone, and
  `subject_never_freed()` (no owner) still falls back to the epoch.
- **`release()`** - *only* for the last pre-deinit cleanup inside
  `StaticSubjectRegistry::register_deinit()` callbacks, where the subject is already
  destroyed.

If you reason *"`release()` skips `lv_observer_delete()`, so it must be safer"* - that is the
exact misconception behind 17 separate #579 reports. Skipping the remove leaks the
`LambdaObserverContext` and corrupts rendering state. Don't write `release()` in new cleanup
code.

---

## 7. Shutdown: registries and ordering

C++ does not guarantee destruction order of statics across translation units. When
`lv_deinit()` runs it deletes widgets, which try to remove their observers from subjects. If
singleton subjects haven't been deinitialized first, that corrupts a linked list and crashes
in `lv_observer_delete`.

Two self-registration registries enforce the order:

| Registry | Purpose | Cleans up |
|----------|---------|-----------|
| `StaticPanelRegistry` | UI panels/overlays with widgets | EmergencyStopOverlay, StatusBar, Keypad, Wizard subjects |
| `StaticSubjectRegistry` | Core state singletons with subjects | PrinterState, AmsState, SettingsManager, FilamentSensorManager |

Order at process exit, in `Application::shutdown()` (steps 1 and 2 run inside
`PrinterSession::teardown_printer_scope()`, step 3 when the display is destroyed):

```
1. StaticPanelRegistry::destroy_all()     ← panels destroy their own subjects
2. StaticSubjectRegistry::deinit_all()    ← core singleton subjects deinitialized
3. lv_deinit()                            ← safe now: all observers disconnected
```

### Self-registration is mandatory

Each component's `init_subjects()` must register its own cleanup. Never register externally
(e.g. from `SubjectInitializer`) - co-locating init and cleanup is what prevents forgotten
registrations.

```cpp
void PrinterState::init_subjects() {
    if (subjects_initialized_) return;
    // ... create subjects ...
    subjects_initialized_ = true;

    StaticSubjectRegistry::instance().register_deinit(
        "PrinterState", [this]() { deinit_subjects(); });
}
```

`SubjectInitializer` only calls `init_subjects()`; it does not register cleanup.

### `deinit_subjects()` pattern

```cpp
void AmsState::deinit_subjects() {
    if (!initialized_) return;
    spdlog::debug("[AMS State] Deinitializing subjects");
    subjects_.deinit_all();   // SubjectManager: reset() on every registered subject
    initialized_ = false;
}
```

Properties that matter: reverse (LIFO) registration order, idempotent via the `initialized_`
guard, panels before singletons, and always log for shutdown debugging.

**Logging in static destructors:** use `fprintf(stderr, ...)`, not spdlog - spdlog may
already be destroyed (the static destruction order fiasco again).

---

## 8. Threads and pools

### No `std::thread(...).detach()` for fire-and-forget work

On AD5M/CC1/MIPS32, `pthread_create` returns `EAGAIN` under thread exhaustion. The
`std::thread` constructor then throws `std::system_error`, which - propagating through an
LVGL C event-dispatch frame or a `noexcept` boundary - aborts the process with
`std::terminate without active exception`. The crashes look like unrelated code paths: #724
(wizard camera probe), #837 (debug-bundle upload), #811-adjacent (HTTP storm on RatOS).

| Workload | Use |
|----------|-----|
| HTTP: REST / API / timelapse / thumbnails / small uploads | `helix::http::HttpExecutor::fast().submit(fn)` (4 workers) |
| HTTP: bundles / gcode / large transfers | `helix::http::HttpExecutor::slow().submit(fn)` (1 worker) |
| Interface, address or radio reads (`getifaddrs`, `/proc/net/wireless`): a hung WiFi driver blocks them | `helix::KernelQuery<T>::ask(fn)` (at most 250 ms, then the last answer), or `HttpExecutor::kernel().submit(fn)` (1 worker) |
| sd-bus / BlueZ DBus call | `helix::bluetooth::BusThread::run_sync(fn)` |
| BT-over-RFCOMM / USB print / QR decode / device discovery | `try { std::thread([...]{}).detach(); } catch (const std::system_error& e) { /* toast + error callback */ }` |
| Long-lived worker (member variable, joined in dtor) | `helix::make_thread` (lint-gated: it installs the thread's signal stack, so an overflow still writes a crash file) |
| Long-lived worker nobody is waiting on (G-code index scan, ghost pass, prefetch) | `helix::make_background_thread`: `make_thread` plus nice 19 on that thread only. Nice, not `SCHED_IDLE`: the UI thread joins these on cancel, and a `SCHED_IDLE` thread can starve indefinitely while Klipper keeps the CPU busy |

The problem is one-shot **detached** spawns, not threads as such. Lambdas submitted to an
executor still run on a worker thread, so their callbacks still need `queue_update()` or
`tok.defer()` for any UI work.

**Before adding a new `std::thread`, grep for an existing managed pool covering that domain.**
Adding a raw detached spawn reintroduces the anti-pattern and will crash on the smallest
device you ship to. See `docs/devel/MOONRAKER_ARCHITECTURE.md` § "HTTP Work Execution
(HttpExecutor)".

### Never hold a subsystem lock across a call into another subsystem

Two managers that each take their own `recursive_mutex` and call each other form an ABBA
cycle the moment one of them calls out while holding its lock. TSan reports it as
`lock-order-inversion (potential deadlock)`. It has happened twice:
`AmsState` <-> `SpoolmanManager`, and `AmsState` <-> `FilamentSensorManager`.

**`AmsState` holds no lock when it calls out.** Its own state is main-thread only, and the
one lock behind it, `AmsBackendRegistry::mutex_`, is held only across calls into a backend.
The sensor layer still takes no lock of its own while it queries AmsState, which keeps the
order one-way.

Two shapes that keep a lock off an outbound call, both in
`src/print/filament_sensor_manager.cpp`:

```cpp
// 1. Hoist: read the other subsystem BEFORE taking your lock. Works when the
//    value is whole-printer rather than per-item.
const bool ams_active = AmsState::instance().is_filament_operation_active();
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    ...use ams_active...
}

// 2. Snapshot: take the lock only long enough to copy what you need, then
//    decide outside it. Works when the query is per-item (has_real_runout()).
std::vector<Candidate> candidates;
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    ...fill candidates from members...
}
for (const auto& c : candidates) { ...ask AmsState... }
```

**A `recursive_mutex` defeats the obvious fix.** Deferring the outbound call to the end of the
locking function does *not* release the lock when a caller above you already holds it:
a function that locks and then calls a sibling that locks again holds the outer acquisition
across the inner one's release, and the cycle stays intact. Any fix anchored to one
scope inside a recursive lock has this hole. Fix the side that can actually guarantee the
invariant.

`make test-tsan` is the gate; a targeted run is `make test-tsan-one TEST="[ams]"`. Note that
both halves of a cycle must execute in the *same process* for TSan to see it, so a filter
narrow enough to exclude one of the two tests reports nothing.

libhv is instrumented too: each sanitizer flavour builds and links its own archive
(`build/lib/libhv-tsan.a`, `build/lib/libhv-asan.a`, objects under `build/libhv-objs-tsan/`
and `-asan/`) next to the plain `build/lib/libhv.a`, so TSan sees accesses and atomics
inside libhv rather than only its interceptors (`mk/deps.mk#LIBHV_FLAVOUR_FLAGS`).

### libhv loop threads: stop, join, then free

`hv::EventLoopThread`, and the two WiFi backends that inherit it, run their callbacks on a
thread of their own. From any other thread the order is fixed: whatever the callbacks still
use is scheduled on the loop or released first, then `stop()`, then `join()`, and only then
are the remaining resources freed. The loop thread is the one that frees the loop, in
`EventLoop::run()` once `hloop_run()` has returned, so handles into it (`hio_t`, `htimer_t`)
are gone after the join: null the pointers that hold them and never use them again.

`stop()` may be called from any thread, while a callback is still running and posting. It
only asks the loop to stop; `patches/libhv-eventloop-stop-race.patch` keeps the loop readable
until its thread has left it. Without it a callback's post could hand libhv a NULL loop and
take the loop thread down with a SIGSEGV: `tests/unit/test_event_loop_stop_race.cpp` forces
that crash under ThreadSanitizer on an unpatched tree.

`EventLoopThread::stop(true)` waits for the loop thread whether or not this call is the one that
asked the loop to stop, and `join()` recognizes the loop thread by the id it stored at its start
(`patches/libhv-eventloopthread-join.patch`). Before it, `stop(true)` asked the loop for its thread
id and got the caller's own back once `EventLoop::run()` had cleared the loop, so it returned without
joining and an owner that then destroyed what a close callback still used raced `hloop_free()`.
`tests/unit/test_event_loop_stop_race.cpp` forces both windows. A callback that must know
whether it runs on the loop thread asks `EventLoopThread::is_loop_thread()`, never the
loop's `isInLoopThread()`: that turns false as soon as the loop is cleared, while the
teardown's close callbacks are still running on that thread. `BeltStreamClient::stop()`
relies on it to leave its join to the owner when a callback stops the stream.

`EventLoopThread` cannot be restarted after `stop()`, because the loop is gone once its
thread has left `run()`. A backend that must survive being disabled keeps its thread running
and tears its connections down instead, as both WiFi backends do in their `stop()`.

---

## 9. No deletion during input event processing

Never call `lv_obj_delete()` on container children inside an input event callback
(`LV_EVENT_CLICKED`, `LV_EVENT_RELEASED`, anything dispatched from `indev_proc_release` /
`indev_proc_press`). LVGL may be iterating the parent's child list; synchronous deletion
corrupts the iteration state and `lv_obj_get_parent` dereferences freed memory → SIGSEGV.

```cpp
// ❌ CRASH - deletes a container child mid-iteration
void on_done_clicked(lv_event_t* e) {
    lv_obj_delete(overlay_);
    overlay_ = nullptr;
    rebuild_widgets();
}

// ✅ CORRECT - drop the reference; let the rebuild's lv_obj_clean() delete it
void on_done_clicked(lv_event_t* e) {
    overlay_ = nullptr;
    rebuild_widgets();
}
```

**When a rebuild follows:** individual `lv_obj_delete()` calls on container children are both
redundant and dangerous. Null the pointers and let `lv_obj_clean()` handle it - that runs
after input processing completes.

**When no rebuild follows:** use `lv_obj_delete_async()` or `helix::ui::safe_delete()`.

**Caveat:** `lv_obj_delete_async()` is *not* safe if a subsequent `lv_obj_clean()` on the
parent runs before the async fires - that is a double-free. Only use it when no parent cleanup
follows.

---

## 10. Timers

LVGL timers created with `lv_timer_create()` are **not** cleaned up automatically. Use
`LvglTimerGuard` (`include/core/timer_guard.h`) for RAII, or delete manually in the destructor
behind an `lv_is_initialized()` guard.

```cpp
#include "core/timer_guard.h"
LvglTimerGuard update_timer_;   // cancelled on destruction
```

### A raw `lv_timer_t*` must also be canceled in the destructor

`StaticPanelRegistry::destroy_all()` runs **before** `lv_deinit()` in `Application::shutdown()`
(§7), so any teardown path that destroys the owner without the explicit stop leaves the timer
armed in LVGL's timer list holding a freed `this` - the callback then fires on freed memory
(#1173, twice: the wizard auto-probe timer and the PID-calibration ETA timer). The rule: **a
raw `lv_timer_t*` canceled in `cleanup()` must also be canceled in the destructor.**

Share one `cancel_*_timer()` helper between both paths, and cancel with
`lv_timer_cancel_safe()` (`include/core/timer_guard.h`) - it self-guards on
`lv_is_initialized()` and neuters the timer instead of unlinking it, so it is safe to call
from a destructor and from inside `lv_timer_handler()` (#750, #751). Exemplar:
`FlyingToasterScreensaver::cancel_timer()` in `src/ui/screensaver/ui_screensaver.cpp`.

A `LifetimeToken`-guarded timer callback is the other valid answer - annotate those
`// TIMER_DTOR_OK: <reason>`.

**Gate:** `scripts/check_timer_destructor_cancel.py`, run by `scripts/quality-checks.sh`
(`--max-allowed 0`). The check is transitive: a destructor that calls a `cleanup()` /
`deinit_subjects()` which cancels the timer counts.

---

## 11. Testing

### Fixture hierarchy

| Fixture | Base | Provides |
|---------|------|----------|
| `HelixTestFixture` (`tests/helix_test_fixture.h`) | - | Drains UpdateQueue, resets `SystemSettingsManager` language, clears `ModalStack` |
| `LVGLTestFixture` (`tests/lvgl_test_fixture.h`) | `HelixTestFixture` | Headless display + test screen |
| `XMLTestFixture` (`tests/test_fixtures.h`) | `LVGLTestFixture` | Per-instance `PrinterState` / `MoonrakerClient` / `MoonrakerAPI`, XML subject registration |

`HelixTestFixture`'s ctor and dtor both call `reset_all()`, which drains the update queue so
queued callbacks can't leak between tests. It also opts into
`HELIX_STRICT_BG_THREAD_CHECK`, so any new L081 instance aborts the suite.

### Off-thread LVGL calls abort

`helix-tests` and `--test` run with the LVGL thread check in abort mode
(`src/core/lvgl_thread_check.cpp`, `patches/lvgl_thread_check_hook.patch`): a subject
write or notify, `lv_timer_create`/`lv_timer_delete`, or `lv_obj_delete`/`lv_obj_clean`
reached from a thread other than UpdateQueue's main thread prints an `[LvglThreadCheck]`
block with a backtrace to stderr and aborts. `HELIX_LVGL_THREAD_CHECK=report` instead
prints one block per call site and carries on, to list every site in one run
(`docs/devel/ENVIRONMENT_VARIABLES.md`). Release builds compile the check out. A sensor
manager in `set_sync_mode(true)` refreshes its subjects inline on whatever thread
published, so a test that publishes from a worker turns sync mode off first and drains
the UpdateQueue on the main thread.

XML subjects register into LVGL's global scope - per-test scopes are blocked by LVGL
internals. Each test's `init_subjects(true)` overwrites prior entries with fresh pointers, and
`XMLTestFixture`'s destructor tears the screen down *before* deinitializing subjects to avoid
dangling observer references.

### Cleanup order

Reverse of creation, and always drain before destroying widgets:

```cpp
~MyFixture() {
    UITest::cleanup();                    // first
    if (panel)   lv_obj_delete(panel);    // then widgets
    if (screen)  lv_obj_delete(screen);
    if (display) lv_display_delete(display);
}
```

Creating multiple LVGL UI instances in sequence segfaults if cleanup is incomplete - each test
must fully release its LVGL objects, subjects, and observers before the next fixture runs.

### Observer gotcha

`lv_subject_add_observer()` fires the callback **immediately** with the current value:

```cpp
lv_subject_add_observer(subject, callback, &count);
REQUIRE(count == 1);          // fired immediately!
state.set_value(new_value);
REQUIRE(count == 2);          // fired again on change
```

### Commands

```bash
make unit-sweep    # parallel, excludes [slow] and hidden
make test-serial   # sequential, for debugging
make test-asan     # AddressSanitizer - UAF, leaks, overflows
make test-tsan     # ThreadSanitizer - data races, deadlocks
```

Always append `"~[.]"` when running by tag, to exclude hidden tests that may hang:

```bash
./build/bin/helix-tests "[connection]" "~[.]"
```

Relevant tags: `[state]` (subjects/observers), `[connection]` (WebSocket lifecycle),
`[application]` (lifecycle/shutdown), `[core]` (must-pass), `[slow]` (>500ms, excluded from
`unit-sweep`).

---

## 12. Symptom index

| Symptom | Cause | Fix |
|---------|-------|-----|
| Crash on reconnect or panel rebuild in an observer callback | Dynamic subject observed with a token that was fetched but never passed to `observe_*` | Pass the token as the factory's `lifetime` argument (§5) |
| `lifetime_.defer()` from a background thread crashes | Reads `this->lifetime_` - TOCTOU (#707) | `tok.defer()` or `lifetime_.bg_cb()` (§2) |
| `std::terminate without active exception` on K1/AD5M/CC1 | Detached `std::thread` hit `EAGAIN` | Managed pool, or try/catch around the spawn (§8) |
| SIGSEGV in `lv_event_mark_deleted` | Sync widget deletion inside a queued callback | `*_deferred` / `_async` / `safe_clean_children` (§3) |
| App hangs, stops answering pings | `lv_subject_set_*()` from a background thread during render | `queue_update()` (§1) |
| Crash on shutdown in `lv_observer_delete` | `init_subjects()` never self-registered its cleanup | Register inside `init_subjects()` (§7) |
| Crash deleting a widget during a button click | Sync deletion during `indev` dispatch | Null the pointer, let the rebuild clean (§9) |
| Timer callback fires after its owner was destroyed | Raw `lv_timer_t*` canceled in `cleanup()` but not the destructor | Share a `cancel_*_timer()` + `lv_timer_cancel_safe()` between both paths (§10) |
| Rendering corrupted / observer context leaked | `ObserverGuard::release()` used for normal cleanup (#579) | `reset()` (§6) |
| `lv_obj_delete_async()` double-free | Parent's `lv_obj_clean()` ran before the async fired | Only async-delete when no parent cleanup follows (§9) |
| `[UpdateQueue] DROPPED (shutdown): <tag>` in a device log | Background thread enqueueing after `update_queue_shutdown()` | Real bug - find the thread that outlived shutdown (§4) |
| Two panel widget instances, only one updates | Per-instance subject registered globally, or XML scope mismatch | Pick one: shared subject in component scope, or filter a shared subject by ID |
| TSan `lock-order-inversion (potential deadlock)` between two managers | One holds its own `recursive_mutex` across a call into the other | Hoist the read above the lock, or snapshot under it and decide outside (§8) |
| SIGSEGV on an event-loop thread in `hloop_post_event()`, reading near address 0, while the loop is being stopped | A callback's post read a loop that `EventLoop::stop()` on another thread had cleared | `patches/libhv-eventloop-stop-race.patch`; stop, join, then free (§8) |

---

## Key files

| File | Contents |
|------|----------|
| `include/core/update_queue.h` | `UpdateQueue`, `queue_update()`, `scoped_freeze()` |
| `include/async_lifetime_guard.h` | `AsyncLifetimeGuard`, `LifetimeToken`, `bg_cb()` |
| `include/core/subject.h` | `helix::Subject`, `subject_is_live()`, `subject_reset()` |
| `include/core/observer_guard.h` | `ObserverGuard`, `SubjectLifetime` |
| `include/core/observer_factory.h` | `observe<V>` (`Dispatch::Deferred` / `Immediate`), `observe_print_state`, `observe_print_lifecycle` |
| `include/ui_utils.h` | `safe_delete_deferred`, `safe_clean_children`, `safe_delete_subtree` |
| `include/core/static_subject_registry.h` | Shutdown cleanup registry |
| `include/core/http_executor.h` | `HttpExecutor::fast()` / `slow()` / `kernel()` pools |
| `src/bluetooth/bt_bus_thread.h` | BlueZ `BusThread` |
| `include/core/timer_guard.h` | `LvglTimerGuard` RAII |
| `include/ui_widget_memory.h` | `lvgl_unique_ptr` / `lvgl_make_unique` |
| `src/printer/printer_state.cpp` | `set_*_internal()` reference pattern |
| `src/network/wifi_manager.cpp` | Backend integration reference |
| `tests/unit/test_event_loop_stop_race.cpp` | The libhv loop-thread stop contract, under ThreadSanitizer |
| `src/application/application.cpp` | Main loop |
| `src/application/application_shutdown.cpp` | Shutdown order |
| `scripts/check_l081_anti_pattern.py` | L081 lint gate |
| `scripts/check_timer_destructor_cancel.py` | Timer dtor-cancellation lint gate |
