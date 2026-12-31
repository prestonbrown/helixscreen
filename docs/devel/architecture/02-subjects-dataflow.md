# 02 - Subjects & Data Flow

Chapter 01 covered the XML side of the declarative contract; this chapter covers the data side. A **subject** is an `lv_subject_t` - a named reactive value (int, string, or pointer) owned by a C++ state class and registered where XML bindings can find it. Writing a subject with `lv_subject_set_*()` stores the value and synchronously fires every observer attached to it; XML bindings are just observers that write into widgets, so one call updates every bound label, bar, and flag on every visible panel. All printer data moves through this one pipe: WebSocket JSON → main-thread state classes → subjects → observers → invalidated widgets → next render.

The hard part is not the pipe, it is the thread boundary. Moonraker traffic arrives on a libhv event-loop thread, and LVGL is strictly single-threaded - so everything below is organized around two bridges: a mutex-protected notification queue that hands JSON to the main thread, and the `UpdateQueue` that lets any background worker schedule main-thread work.

```mermaid
flowchart TD
    subgraph REMOTE["Klipper host"]
        KL["Klipper MCU<br/>(temps, motion, fans)"]
        MR["Moonraker server"]
        KL -->|"status objects"| MR
    end

    subgraph kBg["Background thread (libhv event loop)"]
        WS["MoonrakerClient<br/>WebSocket + JSON-RPC"]
        NQ["m_notification_queue<br/>mutex-protected JSON queue"]
        WS -->|"register_notify_frame()<br/>push raw notification"| NQ
    end

    MR <-- "JSON-RPC / WebSocket frames" --> WS

    subgraph MAIN["Main thread - one iteration of Application::main_loop()"]
        DEQ["MoonrakerManager::process_notifications()<br/>dequeue + dispatch_status_frame() (before lv_timer_handler)"]
        UPD["PrinterState::update_from_status()<br/>fan-out to state components"]
        SET["set_*_internal()<br/>change-gated lv_subject_set_*()"]
        TH["lv_timer_handler()"]
        UQ["UpdateQueue drain timer (refresh period)<br/>process_pending()"]
        REFR["display refresh timer<br/>renders invalidated widgets"]
        DEQ --> UPD --> SET
        TH --> UQ
        TH --> REFR
    end

    NQ -->|"dequeue on main thread"| DEQ
    kBg -->|"queue_update() from any<br/>HTTP/Bluetooth worker"| UQ

    subgraph REACT["Reactive layer (ch. 01)"]
        SUBJ["subjects: bed_temp, klippy_state,<br/>print_progress, fan_speed, ..."]
        BIND["bind_text / bind_value / bind_flag_if_eq<br/>/ bind_current on temp_display"]
        W["bound widgets invalidate"]
        SUBJ -->|"observer fires"| BIND --> W
    end
    SET --> SUBJ
    W -->|"dirty areas"| REFR

    BTN["button clicked"] -->|"event_cb callback"| CTRL["C++ handler<br/>(temps via TemperatureController)"]
    BTN --> SUBJ
    CTRL -->|"gcode / JSON-RPC"| WS
```

## Key files

| File | Role |
|------|------|
| [`src/application/moonraker_manager.cpp`](../../../src/application/moonraker_manager.cpp) | Owns the client/API; queues WebSocket notifications for the main thread and dispatches them |
| [`src/printer/status_dispatch.cpp`](../../../src/printer/status_dispatch.cpp) | `dispatch_status_frame()`: hands one status frame to every status consumer |
| [`include/printer_state.h`](../../../include/printer_state.h) | `PrinterState`: the domain-component accessors and the frame envelope (`StatusFrame`, `parse_status_notification()`) |
| [`src/printer/printer_state.cpp`](../../../src/printer/printer_state.cpp) | The printer data model: `update_from_status()` fan-out and the `set_*()` → `set_*_internal()` marshalling pattern |
| [`include/core/update_queue.h`](../../../include/core/update_queue.h) | `UpdateQueue` and `queue_update()` - the any-thread-to-main-thread bridge |
| [`src/application/application.cpp`](../../../src/application/application.cpp) | The main loop ordering (notifications, then `lv_timer_handler()`) and startup subject init |
| [`src/application/subject_initializer.cpp`](../../../src/application/subject_initializer.cpp) | `SubjectInitializer` - sequences every `init_subjects()` in dependency phases |
| [`include/state/subject_macros.h`](../../../include/state/subject_macros.h) | `INIT_SUBJECT_INT` / `INIT_SUBJECT_STRING` / `INIT_SUBJECT_INT_VOLATILE` |
| [`include/subject_managed_panel.h`](../../../include/subject_managed_panel.h) | `SubjectManager`: owns a class's subjects, `publish()` registers one by XML name, `deinit_all()` withdraws and frees them |
| [`include/state/volatile_subjects.h`](../../../include/state/volatile_subjects.h) | `VolatileSubjects` - reset table for Klippy-volatile subjects |
| [`include/core/observer_factory.h`](../../../include/core/observer_factory.h) | `observe<int>()` and friends; the sanctioned way C++ observes subjects |
| [`include/core/observer_guard.h`](../../../include/core/observer_guard.h) | `ObserverGuard` (RAII observer cleanup) and `SubjectLifetime` (dynamic-subject death signal) |
| [`include/core/static_subject_registry.h`](../../../include/core/static_subject_registry.h) | Self-registered subject cleanup; guarantees deinit before `lv_deinit()` |
| [`src/printer/printer_temperature_state.cpp`](../../../src/printer/printer_temperature_state.cpp) | Representative state component: `bed_temp` and friends |
| `lib/lvgl/src/core/lv_observer.c` | The upstream subject engine: set, notify-if-changed, observer list |

## How it works

### From WebSocket to subject

Moonraker pushes status as JSON-RPC notifications (`notify_status_update` carrying changed Klipper status objects). The WebSocket frame lands on the libhv event-loop thread inside `MoonrakerClient`; HelixScreen's registered callback ([`src/application/moonraker_manager.cpp#register_callbacks`](../../../src/application/moonraker_manager.cpp)) does exactly one thing and returns:

```cpp
// Register notification callback to queue updates for main thread
m_client->register_notify_frame([this, alive](const helix::NotificationPtr& notification) {
    if (!alive->load())
        return;

    std::lock_guard<std::mutex> lock(m_notification_mutex);
    // Stamped on the WebSocket thread, the thread that resets the klippy
    // freshness on close, so a frame always carries the session it arrived in.
    m_notification_queue.push(
        {notification, get_printer_state().network_state().klippy_epoch()});
});
```

(verbatim from [`src/application/moonraker_manager.cpp#register_callbacks`](../../../src/application/moonraker_manager.cpp); the `alive` flag is the manager's destruction guard, and the klippy epoch keeps a frame from a closed connection from moving the klippy-state freshness guard). Connection-state changes ride the same queue as synthesized `_connection_state` marker objects (`src/application/moonraker_manager.cpp#register_callbacks/"m_notification_queue.push({std::make_shared<const json>(std::move(state_change)), 0})"`). Nothing on that thread touches LVGL. The queued frame is the parsed message itself, a `NotificationPtr` (`std::shared_ptr<const json>`) shared read-only with every other consumer that keeps it (the filament backends do), so a frame is parsed once and never copied; `register_notify_update()` is the same subscription for a consumer that is done with the frame when its callback returns.

The dequeue happens on the main thread. `Application::main_loop()` ([`src/application/application.cpp#main_loop`](../../../src/application/application.cpp), entered once from `run()`) iterates: heartbeat and input housekeeping, `check_timeouts()`, then `process_notifications()` ([`src/application/application.cpp#main_loop`](../../../src/application/application.cpp)), and only then `lv_timer_handler()` (`src/application/application.cpp#main_loop/"time_till_next = lv_timer_handler()"`) where rendering happens. `MoonrakerManager::process_notifications()` ([`src/application/moonraker_manager.cpp#process_notifications`](../../../src/application/moonraker_manager.cpp)) takes the whole queue in one swap each pass and applies it with the queue unlocked, so the WebSocket thread never waits for observers: `_connection_state` markers go to `PrinterState::set_printer_connection_state()`, while `notify_status_update` frames are unpacked into a `StatusFrame` (the status object, Klipper's `eventtime`, and the cached-snapshot and whole-objects markers) and dispatched:

```cpp
if (auto frame = helix::parse_status_notification(notification)) {
    helix::dispatch_status_frame(*frame, klippy_epoch);
}
```

(abridged from [`src/application/moonraker_manager.cpp#process_notifications`](../../../src/application/moonraker_manager.cpp)). While the screen sleeps, `set_status_hold()` holds telemetry-only frames in a `StatusCoalescer` ([`include/status_coalescer.h`](../../../include/status_coalescer.h)) and applies the latest at most once per `kAsleepStatusIntervalMs` (1000 ms); any other frame flushes the held one first. `parse_status_notification()` ([`src/printer/printer_state.cpp#parse_status_notification`](../../../src/printer/printer_state.cpp)) is the one reader of the envelope, and `make_status_notification()` ([`include/moonraker_status_notification.h#make_status_notification`](../../../include/moonraker_status_notification.h)) the one writer of a synthetic one. `dispatch_status_frame()` ([`src/printer/status_dispatch.cpp#dispatch_status_frame`](../../../src/printer/status_dispatch.cpp)) is the list of status consumers: `PrinterState::update_from_status()`, `ToolState`, the by-material Z offset state, the lane pressure advance applier (not on ESP32), the standalone dryer registry, the spool tag controller, `LedController`, and every sensor manager through `sensors::sensor_managers()`. It also works out which fans belong to which tool. A new consumer of raw status joins that list rather than registering its own notification callback. The freshness pair matters: `eventtime` is monotonic per connection, so a stale replayed snapshot cannot overwrite a newer live reading.

`update_from_status()` ([`src/printer/printer_state.cpp#update_from_status`](../../../src/printer/printer_state.cpp)) runs on the main thread only, takes no lock, and fans out to its domain components: temperature, motion, print, fan, excluded objects, calibration, and the webhooks parse in `PrinterNetworkState::apply_webhooks()`, which gates klippy state on frame freshness. `PrinterState` is a facade over sixteen such components, each owning its own subjects. Consumers reach a domain through its accessor (`get_printer_state().fan_state()`, `.print_state()`, `.temperature_state()`, `.network_state()`, ... in [`include/printer_state.h#PrinterState`](../../../include/printer_state.h)); only the setters the WebSocket thread calls stay on `PrinterState` itself, because they defer to the main thread. Each component parses its slice of the JSON and writes subjects through small setters that are change-gated: `PrinterNetworkState::set_klippy_state_internal()` ([`src/printer/printer_network_state.cpp#set_klippy_state_internal`](../../../src/printer/printer_network_state.cpp)) returns early if `lv_subject_get_int()` already equals the new value, and only otherwise calls `lv_subject_set_int()`. That matters because of how the subject engine behaves: `lv_subject_set_int()` (`lib/lvgl/src/core/lv_observer.c#lv_subject_set_int`) stores the previous and current value, then notifies **only if changed**. Equal-value writes are silent no-ops - which is why `PrinterTemperatureState` explicitly calls `lv_subject_notify()` when a temperature is unchanged ([`src/printer/printer_temperature_state.cpp#update_from_status`](../../../src/printer/printer_temperature_state.cpp)) to force observers to re-run.

The full worked path for one value: `heater_bed.temperature` arrives in a delta frame → `PrinterTemperatureState::update_from_status()` converts to decidegrees (all temps are stored ×10 for 0.1 °C resolution) → `lv_subject_set_int(&bed_temp_, temp_deci)` fires observers → the `bind_current="bed_temp"` on a `<temp_display>` ([`ui_xml/temp_graph_overlay.xml#"size=\"lg\" show_target=\"true\" trailing_target=\"true\" bind_current=\"bed_temp\""`](../../../ui_xml/temp_graph_overlay.xml), [`ui_xml/components/print_status_temp_row.xml#ps_bed_temp`](../../../ui_xml/components/print_status_temp_row.xml)) updates the widget → the widget invalidates → the next refresh-timer pass repaints it. No panel code participated.

A second, smaller intake exists: RPC replies and webhooks events (Klippy ready/shutdown notifications, `printer.info` seeds) arrive as callbacks on the WebSocket thread and go through the public setters, which marshal themselves. `PrinterState::set_klippy_state()` ([`src/printer/printer_state.cpp#set_klippy_state`](../../../src/printer/printer_state.cpp)) and `set_printer_connection_state()` (`src/printer/printer_state.cpp#set_printer_connection_state`) both defer through `async_lifetime_.defer()`, a `queue_update()` with a generation guard so callbacks queued after teardown are dropped. AMS data does not flow through `PrinterState` at all: `AmsState` is fed by its own backend events (`sync_from_backend()`, [`include/ams_state.h#sync_from_backend`](../../../include/ams_state.h)).

### The UpdateQueue bridge

`UpdateQueue` ([`include/core/update_queue.h#helix::ui`](../../../include/core/update_queue.h)) is a mutex-protected `std::queue` of tagged callbacks plus an LVGL timer created in `init()` that drains on the display refresh period (`include/core/update_queue.h#UpdateQueue/init`). Any thread calls `helix::ui::queue_update(fn)` (`include/core/update_queue.h#"queue_update(UpdateCallback callback, const char* file = __builtin_FILE(),"`); the main thread executes the callbacks in `process_pending()` (`include/core/update_queue.h#UpdateQueue/process_pending`) when the drain timer fires inside `lv_timer_handler()`.

Why not `lv_async_call()`? It is not safe to call from another thread: it creates a one-shot LVGL timer (`lib/lvgl/src/misc/lv_async.c#lv_async_call`), and `lv_timer_create()` links that timer into LVGL's list without taking the LVGL lock (`lib/lvgl/src/misc/lv_timer.c#lv_timer_create`), so a background thread calling it races the main thread's timer walk. `queue_update()` only takes the queue's own mutex and leaves every LVGL call to the drain. The drain's safety property is serialization: callbacks run on the main thread inside the timer walk, strictly serialized with rendering and with every other timer, so a queued `lv_subject_set_*()` can never interleave with an in-progress render, which is what prevents LVGL's "invalidate during rendering" assertion. Ordering is not a guarantee. LVGL 9 timers have no priority field, `lv_timer_create()` inserts each new timer at the head of the list, the walk starts at the head, and it restarts whenever a timer is created or deleted, so whether the drain or the display refresh runs first in a pass depends on timer creation history: the refresh timer is created at display creation, before `update_queue_init()` ([`src/application/display_manager.cpp#init`](../../../src/application/display_manager.cpp)), and a recreated display gets a newer one. The real guarantee is same-thread serialization plus the refresh period landing work within a frame.

The queue earns its keep in diagnostics and teardown:

- Every callback carries a **tag**; the currently-running and last-four completed tags are registered with the crash handler (`include/core/update_queue.h#UpdateQueue/init/"register_callback_tag_ptr"`), so a crash inside or shortly after `process_pending()` names the guilty subsystem in crash.txt.
- **Exceptions are swallowed and logged** (`include/core/update_queue.h#UpdateQueue/process_pending/"Exception in queued callback [{}]: {} code {}"`) - one bad callback cannot take down the batch - with a counter so tests can tell "ran" from "threw" (#1212).
- `queue_update(widget, ...)` overloads wrap the callback in a `WeakWidget` guard so async work that outlives its widget is dropped, not crashed (`include/core/update_queue.h#"queue_update(lv_obj_t* widget, std::unique_ptr<T> data, F&& callback,"`).
- `ScopedFreeze` (`include/core/update_queue.h#UpdateQueue/"class ScopedFreeze"`) buffers enqueues during a drain-and-destroy window and splices them back on thaw, closing the race where a background thread queues work against a widget being deleted.
- Explicit `shutdown()` drains; the destructor deliberately does **not** - at static-destruction time the objects those callbacks reference are already gone (`include/core/update_queue.h#UpdateQueue/~UpdateQueue`).
- `helix::ui::run_on_main(tag, fn)` (`include/core/update_queue.h#run_on_main`) runs inline when already on the main thread and queues otherwise - put it at a subsystem's public boundary rather than wrapping each internal call site (#960).

Which deferral form a call site uses is a table in `docs/devel/THREADING.md` § "One deferral form per job". PrinterState's setters are the canonical pattern [`.claude/rules/threading.md`](../../../.claude/rules/threading.md) points at: background code never writes a subject, it queues the write.

### Subject lifecycle: init, register, reset, deinit

Subjects exist so bindings can resolve at creation time (chapter 01), so the order at boot is fixed: register XML components ([`src/application/application.cpp#run`](../../../src/application/application.cpp)), initialize subjects (`src/application/application.cpp#run/"init_core_subjects()"`), and only then `lv_xml_create(screen, "app_layout", nullptr)` (`src/application/session_wiring.cpp#create_app_layout`). `SubjectInitializer` ([`src/application/subject_initializer.cpp`](../../../src/application/subject_initializer.cpp)) sequences the sweep in dependency phases - core globals → `PrinterState` → settings → AMS/filament → navigation (registered after PrinterState precisely so reverse-order deinit clears its observers first) → panels → observers last (`init_core_and_state()` through `init_post()`). A printer switch tears the printer scope down and re-runs the same sequence; `PrinterSession::rebuild()` re-arms the UpdateQueue before subject init so background callbacks already have a working queue ([`src/application/printer_session.cpp#rebuild`](../../../src/application/printer_session.cpp)).

Most subjects are initialized through the macros in [`include/state/subject_macros.h`](../../../include/state/subject_macros.h): `INIT_SUBJECT_INT(name, default, subjects, register_xml)` (`include/state/subject_macros.h#INIT_SUBJECT_INT`) initializes the `name_` member, registers it with the owning `SubjectManager` for cleanup, and registers it with the XML engine via `helix::xml::register_subject_in_current_scope()`. `INIT_SUBJECT_STRING` (`include/state/subject_macros.h#INIT_SUBJECT_STRING`) is the same for string subjects, which is where the naming convention bites: the macro expects a `char name_buf_[]` member, because LVGL string subjects **copy into a caller-owned fixed buffer** - the subject does not own its storage. A subject whose XML name is not its member name cannot use the macros at all, and registers at the call site instead: [`src/printer/printer_temperature_state.cpp#init_subjects`](../../../src/printer/printer_temperature_state.cpp) publishes `extruder_temp`/`extruder_target` from `active_extruder_temp_`/`active_extruder_target_` that way. The XML name goes to the owning `SubjectManager` as well, so teardown can withdraw it; `SubjectManager::publish(name, &subject)` does both steps in one call and is the form to use outside the macros.

Cleanup is self-registered, never external: near the end of `PrinterState::init_subjects()`,

```cpp
subjects_initialized_ = true;

// Self-register cleanup — ensures deinit runs before lv_deinit()
StaticSubjectRegistry::instance().register_deinit("PrinterState",
                                                  [this]() { deinit_subjects(); });
```

(verbatim from [`src/printer/printer_state.cpp#init_subjects`](../../../src/printer/printer_state.cpp)). At shutdown, `StaticPanelRegistry::destroy_all()` runs first, then `StaticSubjectRegistry::deinit_all()`, then `lv_deinit()` - panels are gone before the subjects their observers point at die ([`include/core/static_subject_registry.h`](../../../include/core/static_subject_registry.h)). `deinit_subjects()` itself ([`src/printer/printer_state.cpp#deinit_subjects`](../../../src/printer/printer_state.cpp)) expires the class's `SubjectLifetime` token *before* tearing anything down, so surviving `ObserverGuard`s skip `lv_observer_delete()` on observer lists that the subjects' `reset()` is about to free.

One wrinkle deserves its own macro: Moonraker sends **delta** status (changed fields only), so a subject fed by a delta-only field keeps its last value across a Klipper restart, and when that stale value gates behavior it is a live bug (#1129). `INIT_SUBJECT_INT_VOLATILE` ([`include/state/subject_macros.h#INIT_SUBJECT_INT_VOLATILE`](../../../include/state/subject_macros.h)) additionally records the subject and its default in a `VolatileSubjects` table; `PrinterState::set_klippy_state_internal()` - the single chokepoint for every Klippy state change (`src/printer/printer_state.cpp#set_klippy_state_internal`) - resets them on any genuine transition, both directions (`src/printer/printer_state.cpp#set_klippy_state_internal/"reset_klippy_volatile"`), and `update_from_status()` applies the same reset when the webhooks parse reports a change. Current membership is three subjects in [`src/printer/printer_calibration_state.cpp#init_subjects`](../../../src/printer/printer_calibration_state.cpp) (`manual_probe_active`, `manual_probe_z_position`, `idle_timeout_printing`); the membership rules and why the reset is edge-triggered live in [`THREADING.md`](../THREADING.md) §5.

### Observing subjects from C++

XML bindings are one kind of observer; C++ code attaches the other kind through the factories in [`include/core/observer_factory.h`](../../../include/core/observer_factory.h). The default choice is `observe<int>()` (`include/core/observer_factory.h#observe`). The real shape it appears in - `FanStackWidget` binding a dynamic per-fan subject - is the whole pattern in one place:

```cpp
SubjectLifetime lifetime;
lv_subject_t* subject = printer_state_.fan_state().get_fan_speed_subject(fan_name, lifetime);
if (!subject)
    return {};

auto token = lifetime_.token();
auto guard = helix::ui::observe<int>(
    subject, this,
    [token, on_update](FanStackWidget* /*self*/, int speed) {
        if (token.expired())
            return;
        on_update(speed);
    },
    lifetime);
```

(verbatim from [`src/ui/panel_widgets/fan_stack_widget.cpp#lifetime`](../../../src/ui/panel_widgets/fan_stack_widget.cpp), `bind_fan_observer()`). Note the two lifetimes in play: the `SubjectLifetime` handed to the factory tracks the *subject's* death (fans are rediscovered on reconnect), while the widget's own `lifetime_.token()` guards the deferred lambda against the *widget* dying before it runs.

Two things the factory does for you that a hand-rolled `lv_subject_add_observer` does not. First, it **defers the handler through `queue_update()`** (`src/core/observer_factory.cpp#"observe<int>::apply"`), so the body runs after the current subject-notification batch completes - a handler that reassigns a guard or destroys a widget mid-batch is the re-entrancy crash family (#82, #174). Second, the deferred lambda holds its own reference to the handler (which binds the panel pointer) plus a weak alive token, so the panel dying between queue and execute is a no-op, not a use-after-free. `observe<const char*>` takes strings the same way, `Dispatch::Immediate` (only when the callback provably never mutates observer lifecycle) runs the handler inside the notification, and domain wrappers like `observe_print_state` round out the set. Every factory returns an `ObserverGuard` - RAII removal on destruction; `reset()` for cleanup, never `release()` (#579).

The trap the required parameter still leaves: `observe<V>` takes `const SubjectLifetime& lifetime` with no default, so a call cannot omit it, but a `{}` or `subject_never_freed()` compiles. `SubjectLifetime` is a `shared_ptr<bool>` ([`include/core/observer_guard.h`](../../../include/core/observer_guard.h)) that dynamic-subject owners - per-fan, per-sensor, per-extruder - flip to `false` before destroying the subject. **If you fetch a lifetime from an accessor, you must hand it to the `observe_*` call.** Passing a different token compiles silently; the guard then has no token, never learns the subject died, and its `reset()` calls `lv_observer_delete()` on freed memory (#705). That is why accessors come in pairs - `get_bed_temp_subject()` and `get_bed_temp_subject(SubjectLifetime&)` (`include/printer_temperature_state.h#"lv_subject_t* get_bed_temp_subject() {"`) - the second assigns the owner's token into your copy. Fetching the token and dropping it is the exact shape the lint gates and [`THREADING.md`](../THREADING.md) §5 exist to catch.

## Patterns & gotchas

- **Never write a subject from a background thread.** `lv_subject_set_*()` fires observers that call widget APIs; from the libhv/HTTP/DBus threads that is LVGL off-thread. Queue the write: `queue_update(tag, fn)`, `run_on_main()` at subsystem boundaries, or the `set_*()` wrapper pattern in [`printer_state.cpp`](../../../src/printer/printer_state.cpp). [`THREADING.md`](../THREADING.md) is the source of truth; the gates [`check_l081_anti_pattern.py`](../../../scripts/check_l081_anti_pattern.py) and friends police the TOCTOU shapes around it.
- **Equal-value sets do not notify.** `lv_subject_set_int()` (`lib/lvgl/src/core/lv_observer.c#lv_subject_set_int`) and `lv_subject_set_string()` (`lib/lvgl/src/core/lv_observer.c#lv_subject_set_string`) notify only on change (`lv_subject_set_string()` with unchanged text does not notify; re-fire with `lv_subject_notify()`). If observers must re-run on an unchanged value, call `lv_subject_notify()` explicitly (the bed-temp pattern, [`src/printer/printer_temperature_state.cpp#update_from_status`](../../../src/printer/printer_temperature_state.cpp)).
- **A fetched `SubjectLifetime` must reach the `observe_*` call.** The required 4th parameter forces a token, but not the right one. Corollary: use the `(name, lifetime)` accessor overloads, and dynamic subjects (fans, sensors, extruders) always need one.
- **String subjects copy into a fixed buffer you own.** Size the `name_buf_` for the worst case; long values truncate, silently.
- **Delta-status staleness is behavioral, not cosmetic.** If a subject's source field stops being sent on Klipper restart and its stale value gates anything, it belongs in `INIT_SUBJECT_INT_VOLATILE` - membership rules in [`THREADING.md`](../THREADING.md) §5.
- **Every `init_subjects()` self-registers its `deinit_subjects()`** with `StaticSubjectRegistry`. External registration is the fragile pattern the registry header explicitly forbids.
- **Reverse flow goes through controllers, not raw API calls.** A click that changes a temperature must call `TemperatureController::set_target()` - the single authority for target sends - never `MoonrakerAPI::set_temperature()` directly (lint-enforced).
- **`bind_int` does not exist.** Integer values reach widgets via `bind_value` on sliders/bars, `bind_text` on formatted strings, and `bind_current`/`bind_target` on `temp_display`.
- **Ordering claims: trust serialization, not per-tick ordering.** Notifications are dispatched before `lv_timer_handler()`, and the UpdateQueue drains inside it on the refresh period - but do not write code that depends on drain-before-render within a single tick.

## Going deeper

- [`../THREADING.md`](../THREADING.md) - the single source of truth this chapter summarizes: §5 subject lifecycle, the L081 TOCTOU mechanisms, `AsyncLifetimeGuard` generations, the dynamic-subject source table.
- [`../MOONRAKER_ARCHITECTURE.md`](../MOONRAKER_ARCHITECTURE.md) - the network layer in detail: client lifecycle, subscriptions, RPC error ownership.
- [`../LVGL9_XML_GUIDE.md`](../LVGL9_XML_GUIDE.md) - the binding vocabulary from the XML side, including observer cleanup in DELETE handlers.
- [`../CONTRIBUTOR_GOTCHAS.md`](../CONTRIBUTOR_GOTCHAS.md) - symptom-indexed traps ("if you see X, you forgot Y") for subjects and XML bindings.
- [`01-declarative-ui.md`](01-declarative-ui.md) - the previous chapter: how bindings resolve subjects by scope at creation time, and the lint gate keeping new code declarative.
- [`03-threading-lifetime.md`](03-threading-lifetime.md) - the next chapter: the guard family behind dynamic-subject safety, and the widget-memory RAII wrappers (`lvgl_make_unique`) in its supporting rules.

## Guided code tour

Read in this order; about 25 minutes total.

1. [`src/application/moonraker_manager.cpp#register_callbacks`](../../../src/application/moonraker_manager.cpp) - `register_notify_frame`: the entire background-thread obligation, one mutex-protected push. Then walk down to `src/application/moonraker_manager.cpp#process_notifications` `process_notifications()` and notice the two payload shapes (`_connection_state` marker vs `notify_status_update`) and the `dispatch_status_frame()` call that hands each frame to `PrinterState::update_from_status()` and the other status consumers (`src/printer/status_dispatch.cpp#dispatch_status_frame`).
2. [`src/application/application.cpp#main_loop`](../../../src/application/application.cpp) - the main-loop strip from `check_timeouts()` through `process_notifications()` (`src/application/application.cpp#main_loop/"process_notifications()"`) to `lv_timer_handler()` (`src/application/application.cpp#main_loop/"time_till_next = lv_timer_handler()"`). This is the ordering the mermaid diagram encodes.
3. [`src/printer/printer_state.cpp#update_from_status`](../../../src/printer/printer_state.cpp) - `update_from_status()`: the fan-out to state components. Then `src/printer/printer_state.cpp#set_printer_connection_state` and `src/printer/printer_state.cpp#set_klippy_state` for the marshalling pattern (`async_lifetime_.defer`), and `src/printer/printer_state.cpp#set_klippy_state_internal` `set_klippy_state_internal()` - the chokepoint that also resets Klippy-volatile subjects.
4. [`src/printer/printer_network_state.cpp#set_klippy_state_internal`](../../../src/printer/printer_network_state.cpp) - a complete setter: change detection, `lv_subject_set_int()`, side effects only on transition.
5. [`src/printer/printer_temperature_state.cpp#update_from_status`](../../../src/printer/printer_temperature_state.cpp) - the decidegrees convention, the explicit `lv_subject_notify()` on equal values, and (at `src/printer/printer_temperature_state.cpp#init_subjects`) the call-site registration the two active-extruder subjects need because their XML names differ from their members.
6. `lib/lvgl/src/core/lv_observer.c#lv_subject_set_int` - `lv_subject_set_int()`: prev/current storage and `lv_subject_notify_if_changed`. Ten lines that explain half of this chapter's gotchas.
7. [`include/core/update_queue.h#helix::ui`](../../../include/core/update_queue.h) - the `UpdateQueue` class: timer creation at `include/core/update_queue.h#UpdateQueue/init`, tagged `process_pending()` at `include/core/update_queue.h#UpdateQueue/process_pending`, `ScopedFreeze` at `include/core/update_queue.h#UpdateQueue/"class ScopedFreeze"`, and the widget-safe overloads at the bottom of the file.
8. [`include/state/subject_macros.h#INIT_SUBJECT_INT`](../../../include/state/subject_macros.h) - `INIT_SUBJECT_INT` and friends, including the `name_`/`name_buf_` convention; `include/state/subject_macros.h#INIT_SUBJECT_INT_VOLATILE` for the volatile variant.
9. [`src/printer/printer_state.cpp#init_subjects`](../../../src/printer/printer_state.cpp) - the tail of `init_subjects()`: macro use, then the `StaticSubjectRegistry::register_deinit` self-registration at `src/printer/printer_state.cpp#init_subjects/"register_deinit("`.
10. [`src/application/subject_initializer.cpp#init_core_subjects`](../../../src/application/subject_initializer.cpp) - `init_core_subjects()` and the phase comments; skim the ordering rationale (navigation after PrinterState, observers last).
11. [`include/core/observer_factory.h#helix::ui`](../../../include/core/observer_factory.h) - `observe<int>`: the deferral, the alive token, and the load-bearing comment about why the synchronous body has no defense against a freed context.
12. [`include/core/observer_guard.h`](../../../include/core/observer_guard.h) - the `SubjectLifetime` contract and `ObserverGuard::reset()`; the file header names the dynamic-subject owners.
13. [`src/printer/printer_calibration_state.cpp#init_subjects`](../../../src/printer/printer_calibration_state.cpp) - the three `INIT_SUBJECT_INT_VOLATILE` subjects and the table they land in.
