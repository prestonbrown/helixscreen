// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "remote_control_server.h"

#include "ui_key_nav.h"
#include "ui_keyboard_manager.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_panel_home.h"
#include "ui_spinner.h"
#include "ui_toast_manager.h"

#include "action_prompt_modal.h"
#include "app_globals.h"
#include "core/http_executor.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "demo_overlays.h"
#include "display_manager.h"
#include "display_settings_manager.h"
#include "display_wake_request.h"
#include "grid_edit_drop.h"
#include "input_settings_manager.h"
#include "json_utils.h"
#include "klipper_config_includes.h"
#include "logging_init.h"
#include "mock_scenarios.h"
#include "motion_probe.h"
#include "printer_network_state.h"
#ifdef HELIX_ENABLE_MOCKS
#include "moonraker_client_mock.h"
#endif
#include "ui_ams_context_menu.h"
#include "ui_external_spool_menu.h"
#include "ui_perf_report.h"
#include "ui_utils.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "panel_factory.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "panel_widget_size.h"
#include "printer_state.h"
#include "remote_client.h"
#include "remote_pointer.h"
#include "runtime_config.h"
#include "screen_hide_hold.h"
#include "screensaver.h"
#include "screensaver_registry.h"
#include "screenshot.h"
#include "subject_debug_registry.h"
#include "system/diag_upload_gate.h"
#include "thumbnail_processor.h"
#include "widget_resolution.h"

// LVGL XML subject lookup
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "helix-xml/src/xml/lv_xml_component_private.h"
#include "http_transport.h"
#include "unix_socket_transport.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <future>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <vector>

namespace helix {

// Panel name ↔ ID mappings, derived dynamically from the panel registry
// (PanelFactory::kPanelNames) so new panels are picked up with no edits here.
// The registry stores widget names ("home_panel"); the CLI protocol uses short
// names ("home", "print-select") — strip a trailing "_panel" and map '_' -> '-'.
static std::string panel_short_name(int idx) {
    std::string n = PanelFactory::kPanelNames[idx];
    static const std::string kSuffix = "_panel";
    if (n.size() > kSuffix.size() &&
        n.compare(n.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0) {
        n.erase(n.size() - kSuffix.size());
    }
    std::replace(n.begin(), n.end(), '_', '-');
    return n;
}

static std::string panel_id_to_name(helix::PanelId id) {
    int idx = static_cast<int>(id);
    if (idx < 0 || idx >= kUiPanelCount) {
        return "unknown";
    }
    return panel_short_name(idx);
}

static std::optional<helix::PanelId> name_to_panel_id(const std::string& name) {
    std::string norm = name;
    std::replace(norm.begin(), norm.end(), '_', '-');
    for (int i = 0; i < kUiPanelCount; ++i) {
        if (name == PanelFactory::kPanelNames[i] || norm == panel_short_name(i)) {
            return static_cast<helix::PanelId>(i);
        }
    }
    return std::nullopt;
}

// Reset the LVGL inactivity timer as if the user touched the screen, and wake a
// dimmed, sleeping or screensaver display. helixctl injects synthetic events
// (not through the input device), so the idle timer never resets on its own and
// DisplayManager would start the screensaver mid-drive. UI thread.
static void wake_display() {
    helix::request_display_wake();
    lv_display_trigger_activity(lv_display_get_default());
}

RemoteControlServer::~RemoteControlServer() {
    stop();
}

std::string resolve_socket_path(const std::string& override_path) {
    if (!override_path.empty()) {
        return override_path; // Explicit --remote-socket always wins.
    }

    const std::string dir = control_socket_dir();
    const std::string well_known = well_known_socket_path();

    // Clear sockets left by instances that died without teardown before deciding
    // anything, so a run of crashed sessions cannot litter the directory forever.
    UnixSocketTransport::sweep_stale_instances(dir);

    // The well-known path is what a bare `helix-screen ctl` looks for, so the first
    // instance should own it — on a device there is only ever one. A second instance
    // (two dev sessions, or an accidental double start) takes a pid-suffixed path
    // instead of stealing it, so both stay reachable and neither is silently
    // hijacked. The client discovers these; see remote_client.cpp.
    if (!UnixSocketTransport::path_is_live(well_known)) {
        return well_known;
    }

    std::string fallback = dir + "/helixscreen-control-" + std::to_string(getpid()) + ".sock";
    spdlog::warn("[RemoteControl] {} is in use by another instance; using {}", well_known,
                 fallback);
    return fallback;
}

bool RemoteControlServer::start(const RemoteConfig& config) {
    if (running_.load()) {
        spdlog::warn("[RemoteControl] Server already running");
        return false;
    }

    switch (config.transport) {
    case RemoteConfig::Transport::Http:
        transport_ =
            std::make_unique<HttpTransport>(config.http_bind, config.http_port, config.http_token);
        break;
    case RemoteConfig::Transport::UnixSocket:
    default:
        transport_ = std::make_unique<UnixSocketTransport>(config.socket_path);
        break;
    }

    register_builtin_handlers();

    if (!transport_->start([this](const std::string& line) { return process_request(line); })) {
        transport_.reset();
        handlers_.clear();
        return false;
    }

    running_.store(true);
    spdlog::info("[RemoteControl] Server started on {}", transport_->endpoint());
    return true;
}

void RemoteControlServer::stop() {
    if (!running_.load()) {
        return;
    }

    spdlog::info("[RemoteControl] Stopping server...");
    running_.store(false);

    if (transport_) {
        transport_->stop();
        transport_.reset();
    }

    handlers_.clear();
    spdlog::info("[RemoteControl] Server stopped");
}

void RemoteControlServer::register_handler(const std::string& method, CommandHandler handler) {
    handlers_[method] = std::move(handler);
}

namespace {

/// The string parameter @p key; throws invalid_argument naming it when absent or not a string.
std::string required_string(const nlohmann::json& params, const char* key) {
    auto value = json_util::read_field<std::string>(params, key);
    if (!value) {
        throw std::invalid_argument(std::string("Missing required parameter: ") + key);
    }
    return std::move(*value);
}

/// The x and y parameters as a point; throws invalid_argument when either is absent.
std::pair<int32_t, int32_t> required_point(const nlohmann::json& params) {
    const nlohmann::json* x = json_util::find_member(params, "x");
    const nlohmann::json* y = json_util::find_member(params, "y");
    if (!x || !y) {
        throw std::invalid_argument("Missing required parameters: x and y");
    }
    return {x->get<int32_t>(), y->get<int32_t>()};
}

} // namespace

std::string RemoteControlServer::process_request(const std::string& request_line) {
    nlohmann::json response;

    try {
        auto request = nlohmann::json::parse(request_line);

        // Validate JSON-RPC 2.0
        if (json_util::read_field<std::string>(request, "jsonrpc") != "2.0") {
            response = {
                {"jsonrpc", "2.0"},
                {"error", {{"code", -32600}, {"message", "Invalid Request: missing jsonrpc 2.0"}}},
                {"id", nullptr}};
            return response.dump();
        }

        const auto method_field = json_util::read_field<std::string>(request, "method");
        if (!method_field) {
            response = {
                {"jsonrpc", "2.0"},
                {"error", {{"code", -32600}, {"message", "Invalid Request: missing method"}}},
                {"id", request.value("id", nlohmann::json(nullptr))}};
            return response.dump();
        }

        std::string method = *method_field;
        nlohmann::json params = request.value("params", nlohmann::json::object());
        nlohmann::json id = request.value("id", nlohmann::json(nullptr));

        spdlog::debug("[RemoteControl] Request: method={}, id={}", method, id.dump());

        response = dispatch(method, params, id);

    } catch (const nlohmann::json::parse_error& e) {
        response = {
            {"jsonrpc", "2.0"},
            {"error", {{"code", -32700}, {"message", std::string("Parse error: ") + e.what()}}},
            {"id", nullptr}};
    } catch (const std::exception& e) {
        response = {
            {"jsonrpc", "2.0"},
            {"error", {{"code", -32603}, {"message", std::string("Internal error: ") + e.what()}}},
            {"id", nullptr}};
    }

    return response.dump();
}

nlohmann::json RemoteControlServer::dispatch(const std::string& method,
                                             const nlohmann::json& params,
                                             const nlohmann::json& id) {
    auto it = handlers_.find(method);
    if (it == handlers_.end()) {
        return {{"jsonrpc", "2.0"},
                {"error", {{"code", -32601}, {"message", "Method not found: " + method}}},
                {"id", id}};
    }

    try {
        nlohmann::json result = it->second(params);
        return {{"jsonrpc", "2.0"}, {"result", result}, {"id", id}};
    } catch (const std::exception& e) {
        return {
            {"jsonrpc", "2.0"},
            {"error", {{"code", -32603}, {"message", std::string("Handler error: ") + e.what()}}},
            {"id", id}};
    }
}

namespace {
// A UI-thread failure reaches the waiting transport thread as text. The exception
// object stays on the thread that threw it, and the waiter throws its own.
struct UiThreadOutcome {
    nlohmann::json value;
    std::string error;
    bool failed = false;
};
} // namespace

nlohmann::json RemoteControlServer::execute_on_ui_thread(std::function<nlohmann::json()> fn) {
    auto promise = std::make_shared<std::promise<UiThreadOutcome>>();
    auto future = promise->get_future();

    helix::ui::queue_update("RemoteControlServer::execute_on_ui_thread",
                            [promise, fn = std::move(fn)]() {
                                UiThreadOutcome outcome;
                                try {
                                    outcome.value = fn();
                                } catch (const std::exception& e) {
                                    outcome.failed = true;
                                    outcome.error = e.what();
                                }
                                promise->set_value(std::move(outcome));
                            });

    // Wait with timeout, polling running_ so a concurrent stop() unblocks this
    // promptly. This runs on the transport accept thread; at app teardown the
    // main loop has already stopped servicing the update queue, so the queued fn
    // would otherwise never resolve and stop()'s join() would stall for the full
    // timeout. stop() clears running_ before joining, so bail as soon as we see
    // it — the queued fn is dropped when the queue shuts down.
    for (int i = 0; i < 100; ++i) { // 100 * 100ms = 10s
        if (future.wait_for(std::chrono::milliseconds(100)) == std::future_status::ready) {
            UiThreadOutcome outcome = future.get();
            if (outcome.failed) {
                throw std::runtime_error(outcome.error);
            }
            return std::move(outcome.value);
        }
        if (!running_.load()) {
            throw std::runtime_error("remote server shutting down");
        }
    }
    throw std::runtime_error("UI thread timeout (10s)");
}

void RemoteControlServer::wake_and_await_screen() {
    // Each check is its own UI-thread hop, so the main loop runs between them and
    // can finish the wake it owes. A hold that outlasts the wait is left to the
    // caller's own reachability check, which then names the hidden screen.
    constexpr int kMaxChecks = 25; // 25 * 40 ms: well past one loop iteration
    auto screen_held = [this](bool wake) {
        return execute_on_ui_thread([wake]() -> nlohmann::json {
                   if (wake) {
                       wake_display();
                   }
                   return helix::active_screen_hide_hold().is_held();
               })
            .get<bool>();
    };
    if (!screen_held(true)) {
        return;
    }
    for (int i = 0; i < kMaxChecks; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        if (!screen_held(false)) {
            return;
        }
    }
    spdlog::debug("[RemoteControl] active screen still hidden after waking the display");
}

// Forward declaration: the widget-resolution helpers live further down in this
// file, alongside the other widget-interaction handlers, but handle_screenshot
// (below) needs to resolve its --target before that point.
static lv_obj_t* resolve_widget(const nlohmann::json& params,
                                std::vector<lv_obj_t*>* name_matches = nullptr);
static std::string active_screen_label();

// Built-in handlers

void RemoteControlServer::register_builtin_handlers() {
    handlers_["ping"] = [this](const nlohmann::json& p) { return handle_ping(p); };
    handlers_["navigate"] = [this](const nlohmann::json& p) { return handle_navigate(p); };
    handlers_["go_back"] = [this](const nlohmann::json& p) { return handle_go_back(p); };
    handlers_["list_panels"] = [this](const nlohmann::json& p) { return handle_list_panels(p); };
    handlers_["list_components"] = [this](const nlohmann::json& p) {
        return handle_list_components(p);
    };
    handlers_["list_callbacks"] = [this](const nlohmann::json& p) {
        return handle_list_callbacks(p);
    };
    handlers_["get_current"] = [this](const nlohmann::json& p) { return handle_get_current(p); };
    handlers_["resolve"] = [this](const nlohmann::json& p) { return handle_resolve(p); };
    handlers_["screenshot"] = [this](const nlohmann::json& p) { return handle_screenshot(p); };
    handlers_["status"] = [this](const nlohmann::json& p) { return handle_status(p); };
    handlers_["perf"] = [this](const nlohmann::json& p) { return handle_perf(p); };
    handlers_["motion"] = [this](const nlohmann::json& p) { return handle_motion(p); };
    handlers_["demo"] = [this](const nlohmann::json& p) { return handle_demo(p); };
    handlers_["open"] = [this](const nlohmann::json& p) { return handle_open(p); };

    // Subject get/set/list/wait_for
    handlers_["get"] = [this](const nlohmann::json& p) { return handle_get_subject(p); };
    handlers_["set"] = [this](const nlohmann::json& p) { return handle_set_subject(p); };
    handlers_["list_subjects"] = [this](const nlohmann::json& p) {
        return handle_list_subjects(p);
    };
    handlers_["wait_for"] = [this](const nlohmann::json& p) { return handle_wait_for(p); };
    handlers_["wait_idle"] = [this](const nlohmann::json& p) { return handle_wait_idle(p); };
    handlers_["freeze"] = [this](const nlohmann::json& p) { return handle_freeze(p); };
    handlers_["resize"] = [this](const nlohmann::json& p) { return handle_resize(p); };
    handlers_["unfreeze"] = [this](const nlohmann::json& p) { return handle_unfreeze(p); };

    // Widget interaction + scenarios
    handlers_["click"] = [this](const nlohmann::json& p) { return handle_click(p); };
    handlers_["set_widget_value"] = [this](const nlohmann::json& p) {
        return handle_set_widget_value(p);
    };
    handlers_["scenario"] = [this](const nlohmann::json& p) { return handle_scenario(p); };
    handlers_["list_scenarios"] = [this](const nlohmann::json& p) {
        return handle_list_scenarios(p);
    };

    // Introspection
    handlers_["describe_screen"] = [this](const nlohmann::json& p) {
        return handle_describe_screen(p);
    };
    handlers_["scroll"] = [this](const nlohmann::json& p) { return handle_scroll(p); };
    handlers_["focus"] = [this](const nlohmann::json& p) { return handle_focus(p); };
    handlers_["pointer_press"] = [this](const nlohmann::json& p) {
        return handle_pointer_press(p);
    };
    handlers_["pointer_move"] = [this](const nlohmann::json& p) { return handle_pointer_move(p); };
    handlers_["pointer_long_press"] = [this](const nlohmann::json& p) {
        return handle_pointer_long_press(p);
    };
    handlers_["pointer_release"] = [this](const nlohmann::json& p) {
        return handle_pointer_release(p);
    };
    handlers_["pointer_tap"] = [this](const nlohmann::json& p) { return handle_pointer_tap(p); };
    handlers_["key"] = [this](const nlohmann::json& p) { return handle_key(p); };
    handlers_["overflow"] = [this](const nlohmann::json& p) { return handle_overflow(p); };
    handlers_["home"] = [this](const nlohmann::json& p) { return handle_home(p); };
    handlers_["geom"] = [this](const nlohmann::json& p) { return handle_geom(p); };
    handlers_["text"] = [this](const nlohmann::json& p) { return handle_text(p); };
    handlers_["state"] = [this](const nlohmann::json& p) { return handle_state(p); };
    handlers_["set_text"] = [this](const nlohmann::json& p) { return handle_set_text(p); };
    handlers_["get_const"] = [this](const nlohmann::json& p) { return handle_get_const(p); };
    handlers_["wake"] = [this](const nlohmann::json& p) { return handle_wake(p); };
    handlers_["preview_screensaver"] = [this](const nlohmann::json& p) {
        return handle_preview_screensaver(p);
    };

    // Lifecycle + diagnostics
    handlers_["shutdown"] = [this](const nlohmann::json& p) { return handle_shutdown(p); };
    handlers_["reset"] = [this](const nlohmann::json& p) { return handle_reset(p); };
    handlers_["log"] = [this](const nlohmann::json& p) { return handle_log(p); };
}

nlohmann::json RemoteControlServer::handle_ping(const nlohmann::json& /*params*/) {
    return "pong";
}

nlohmann::json RemoteControlServer::handle_navigate(const nlohmann::json& params) {
    std::string target = required_string(params, "panel");

    // 1. Base panel -> take the same path a navbar tap takes.
    //
    // NOT set_active(), which deliberately preserves the overlay stack so the
    // base panel can be swapped underneath an open overlay. Driving it that way
    // left the overlay (and its opaque snapshot backdrop) covering the screen
    // while reporting a successful navigation — every screenshot after it came
    // back identical, which reads as broken rendering rather than "you are
    // still inside an overlay". A finger on the navbar clears the stack; so
    // does this now.
    auto panel_id = name_to_panel_id(target);
    if (panel_id) {
        return execute_on_ui_thread([panel_id]() -> nlohmann::json {
            wake_display();
            using PanelRequest = NavigationManager::PanelRequest;
            // Inline: this lambda already runs inside an UpdateQueue callback,
            // which is the context switch_to_panel_impl() is written for. That
            // keeps navigate synchronous — `current` right after it reports the
            // new panel instead of racing a queued switch.
            auto result = NavigationManager::instance().request_panel(
                *panel_id, NavigationManager::SwitchDispatch::Inline);

            // A declined request must not answer like a successful one. The
            // gating is silent for a finger (the button simply does nothing),
            // but a script that gets {"navigated_to": ...} back and then
            // screenshots the panel it never reached has no way to tell.
            if (result == PanelRequest::BlockedDisconnected) {
                throw std::runtime_error("Navigation to '" + panel_id_to_name(*panel_id) +
                                         "' blocked: printer not connected");
            }
            if (result == PanelRequest::BlockedKlippyNotReady) {
                throw std::runtime_error("Navigation to '" + panel_id_to_name(*panel_id) +
                                         "' blocked: Klipper not ready");
            }

            return {{"navigated_to", panel_id_to_name(*panel_id)},
                    {"kind", "panel"},
                    {"switched", result == PanelRequest::Switched},
                    {"home_retapped", result == PanelRequest::HomeRetapped}};
        });
    }

    // 2. Otherwise treat it as a named, clickable widget on the current screen
    //    and click it. This descends into whatever overlay/modal that widget's
    //    real handler opens, running the full production lifecycle
    //    (init_subjects/create/on_activate) -- never a raw lv_xml_create shell.
    //    It is the fs-metaphor "cd into something ls showed you".
    wake_and_await_screen();
    return execute_on_ui_thread([target]() -> nlohmann::json {
        wake_display();
        // The same name lookup as click: the topmost visible match on the screen
        // or the top layer, never a hidden twin that happens to come first.
        lv_obj_t* widget = resolve_widget({{"name", target}});
        if (!widget) {
            throw std::invalid_argument("Not a panel, and no widget named '" + target +
                                        "' on screen");
        }
        if (!lv_obj_is_clickable(widget)) {
            throw std::invalid_argument("Widget '" + target + "' is not clickable");
        }
        helix::ui::send_tap(widget);
        return {{"navigated_to", target}, {"kind", "widget"}};
    });
}

nlohmann::json RemoteControlServer::handle_shutdown(const nlohmann::json& /*params*/) {
    // Answer before the main loop tears down: app_request_quit() only sets a
    // flag, so the reply is written and flushed on the way out. Doing this on
    // the UI thread would race the loop we are asking to end.
    spdlog::info("[RemoteControl] shutdown requested");
    app_request_quit();
    return {{"shutting_down", true}};
}

nlohmann::json RemoteControlServer::handle_reset(const nlohmann::json& /*params*/) {
    return execute_on_ui_thread([]() -> nlohmann::json {
        wake_display();

        // Modals first: Modal::hide() is the live-safe dismiss path (marks the
        // stack entry "exiting" synchronously, then always finishes with
        // safe_delete_deferred_raw() -- never a synchronous lv_obj_delete()).
        // ModalStack::clear() looked tempting but is a teardown-only helper
        // (its only caller is Application::shutdown()): it calls lv_obj_delete()
        // directly in a loop, which is exactly the "multiple sync deletions in
        // one UpdateQueue batch" pattern that corrupts LVGL's event list from
        // inside a queued callback (this handler runs via execute_on_ui_thread,
        // itself dispatched through UpdateQueue). empty() only counts
        // non-exiting entries, so it flips to true as soon as every modal has
        // been marked -- no need to wait out the exit animation here.
        int modals_cleared = 0;
        constexpr int kMaxModalDepth = 16; // matching MAX_DEPTH's reasoning below
        while (!ModalStack::instance().empty() && modals_cleared < kMaxModalDepth) {
            lv_obj_t* top = Modal::get_top();
            if (!top) {
                break;
            }
            // External, not Programmatic: the reset is not the dialog's caller,
            // so a caller holding state the buttons resolve (the print-gate
            // guard) still learns about the close through on_dismiss.
            Modal::hide(top, ModalCloseReason::External);
            modals_cleared++;
        }
        if (modals_cleared == kMaxModalDepth && !ModalStack::instance().empty()) {
            spdlog::warn("[RemoteControlServer] reset: modal stack still non-empty after "
                         "{} dismissals -- hit the safety cap, something isn't draining",
                         kMaxModalDepth);
        }

        // A prompt in its panel form closes as its dialog does here: sending nothing.
        helix::ui::get_action_prompt_overlay().end_externally();

        // Toasts: ToastManager::hide() dismisses every visible toast (also via
        // safe_delete_deferred_raw internally). There is no public exact count --
        // visible_count() is private and the brief for this task says not to add
        // a ToastManager API here -- so toasts_cleared is presence-only (0 or 1),
        // not an exact count. See HELIXCTL.md for the caveat.
        auto& toasts = ToastManager::instance();
        int toasts_cleared = toasts.is_visible() ? 1 : 0;
        toasts.hide();

        // Overlays: NavigationManager::go_back() defers its actual work via
        // queue_update() -- even called from the UI thread, it does not pop
        // panel_stack_ synchronously, it enqueues a callback for the *next*
        // UpdateQueue::process_pending() tick. So overlay_stack_names() must be
        // read exactly once, before any go_back() call, to get the true depth --
        // rereading it in a loop condition would never observe a decrease within
        // this same callback and would just spin to MAX_DEPTH every time.
        // Bounded rather than unbounded: a nav stack that will not drain is a
        // bug, and spinning forever here would hang the UI thread.
        auto& nav = NavigationManager::instance();
        constexpr int MAX_DEPTH = 32;
        int actual_depth = static_cast<int>(nav.overlay_stack_names().size());
        int overlays_popped = std::min(actual_depth, MAX_DEPTH);
        if (actual_depth > MAX_DEPTH) {
            spdlog::warn("[RemoteControlServer] reset: overlay stack depth {} exceeds the "
                         "safety cap of {} -- popping {} and leaving the rest, something "
                         "isn't draining",
                         actual_depth, MAX_DEPTH, MAX_DEPTH);
        }
        for (int i = 0; i < overlays_popped; ++i) {
            helix::nav::go_back();
        }

        helix::nav::set_active(helix::PanelId::Home);

        return {{"panel", panel_id_to_name(nav.get_active())},
                {"overlays_popped", overlays_popped},
                {"modals_cleared", modals_cleared},
                {"toasts_cleared", toasts_cleared}};
    });
}

nlohmann::json RemoteControlServer::handle_log(const nlohmann::json& params) {
    // Same upload gate as the bundle and crash-report pipes: the log ring is
    // the densest diagnostics surface the app holds, so a build that may not
    // ship diagnostics does not serve it over RPC either
    // (prestonbrown/helixscreen#1410). Scripts read the log file instead.
    // Throw, like every other refusal here: dispatch() wraps a handler's
    // RETURN as a success result, so a returned error object would read as a
    // served log request.
    if (!helix::diag::uploads_enabled()) {
        spdlog::info("[RemoteControl] log RPC refused: diagnostic uploads are "
                     "disabled in this build");
        throw std::runtime_error("Diagnostic log RPC is disabled in this build");
    }

    // Serve the in-memory ring buffer the debug bundle already fills, so a
    // scripted run can read the app's own log without tee-ing it to a file.
    int lines = 50;
    lines = json_util::read_integer_field(params, "lines").value_or(lines);
    if (lines <= 0) {
        lines = 50;
    }

    std::string tail = helix::logging::tail_ring_buffer(lines);
    nlohmann::json arr = nlohmann::json::array();
    size_t pos = 0;
    while (pos <= tail.size()) {
        size_t nl = tail.find('\n', pos);
        std::string line = tail.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        if (!line.empty()) {
            arr.push_back(line);
        }
        if (nl == std::string::npos) {
            break;
        }
        pos = nl + 1;
    }
    return {{"lines", arr},
            {"count", arr.size()},
            {"capacity", helix::logging::ring_buffer_capacity()}};
}

namespace {

/// Closes the topmost open modal through its own ESC path, so a backdrop tap and this
/// dismiss run the same on_escape()/on_dismiss callbacks. Returns the component the
/// modal was built from, or nullopt when none is open. UI thread only.
std::optional<std::string> dismiss_top_modal() {
    ModalStack& modals = ModalStack::instance();
    lv_obj_t* dialog = modals.top_dialog();
    lv_obj_t* backdrop = dialog ? modals.backdrop_for(dialog) : nullptr;
    if (backdrop == nullptr) {
        return std::nullopt;
    }
    std::string component = modals.component_name_for(dialog);
    uint32_t esc = LV_KEY_ESC;
    lv_obj_send_event(backdrop, LV_EVENT_KEY, &esc);
    return component;
}

} // namespace

nlohmann::json RemoteControlServer::handle_go_back(const nlohmann::json& /*params*/) {
    return execute_on_ui_thread([]() -> nlohmann::json {
        // An open modal sits above every overlay: Back closes it first.
        if (std::optional<std::string> modal = dismiss_top_modal()) {
            return {{"success", true}, {"closed", "modal"}, {"modal", *modal}};
        }
        bool result = helix::nav::go_back();
        return {{"success", result}, {"closed", result ? "overlay" : "nothing"}};
    });
}

nlohmann::json RemoteControlServer::handle_list_panels(const nlohmann::json& /*params*/) {
    nlohmann::json panels = nlohmann::json::array();
    for (int i = 0; i < kUiPanelCount; ++i) {
        panels.push_back(panel_short_name(i));
    }
    return {{"panels", panels}};
}

nlohmann::json RemoteControlServer::handle_list_components(const nlohmann::json& /*params*/) {
    // Enumerate the live XML component registry, rather than any hardcoded list.
    // Unlike list_panels (the fixed set of PanelId-bound base panels), this
    // surfaces every registered component -- panels, overlays, modals, cards,
    // rows -- so the full navigable/introspectable surface is discoverable at
    // runtime. Runs on the UI thread because the hot-reload poller can register
    // components concurrently.
    return execute_on_ui_thread([]() -> nlohmann::json {
        std::vector<std::string> names;
        lv_xml_component_foreach(
            [](const char* name, void* ud) {
                auto* out = static_cast<std::vector<std::string>*>(ud);
                if (name && std::strcmp(name, "globals") != 0) {
                    out->emplace_back(name);
                }
            },
            &names);
        std::sort(names.begin(), names.end());
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& n : names) {
            arr.push_back(n);
        }
        return {{"components", arr}};
    });
}

nlohmann::json RemoteControlServer::handle_perf(const nlohmann::json& /*params*/) {
    return execute_on_ui_thread([]() -> nlohmann::json {
        return helix::ui_perf_to_json(helix::capture_ui_perf(lv_display_get_default()));
    });
}

nlohmann::json RemoteControlServer::handle_motion(const nlohmann::json& params) {
    auto& probe = helix::remote::MotionProbe::instance();
    const std::string action = params.value("action", std::string());
    if (action == "start") {
        return execute_on_ui_thread([&probe]() -> nlohmann::json {
            wake_display();
            probe.start();
            return {{"recording", true}};
        });
    }
    if (action == "stop") {
        return execute_on_ui_thread([&probe]() { return probe.stop(); });
    }
    if (action != "flick") {
        throw std::invalid_argument("motion takes start, stop or flick");
    }
    helix::remote::FlickScript script;
    std::tie(script.x, script.y) = required_point(params);
    script.dx = params.value("dx", 0);
    script.dy = params.value("dy", 0);
    script.ms = std::clamp(params.value("ms", script.ms), 10, 5000);
    script.hz = std::clamp(params.value("hz", script.hz), 10, 1000);
    script.hold_ms = std::clamp(params.value("hold_ms", script.hold_ms), 0, 5000);
    script.press_ms = std::clamp(params.value("press_ms", script.press_ms), 0, 5000);
    execute_on_ui_thread([&probe]() -> nlohmann::json {
        wake_display();
        if (!probe.ensure_pointer()) {
            throw std::runtime_error("No display for the scripted finger");
        }
        return nullptr;
    });
    probe.flick(script, [this] { return running_.load(); });
    return {{"played", true}};
}

nlohmann::json RemoteControlServer::handle_list_callbacks(const nlohmann::json& /*params*/) {
    // Enumerate the event callbacks registered in the global scope -- where
    // overlay/modal open-handlers, button callbacks, etc. register via
    // lv_xml_register_event_cb(nullptr, ...). Read-only discovery surface: it
    // lists names, it does NOT fire anything (firing an open-handler with a
    // synthetic event needs the arg-ignore allowlist, a separate follow-on).
    // Runs on the UI thread; hot-reload can register callbacks concurrently.
    return execute_on_ui_thread([]() -> nlohmann::json {
        std::vector<std::string> names;
        lv_xml_event_cb_foreach(
            nullptr, // NULL -> the "globals" scope
            [](const char* name, lv_event_cb_t /*cb*/, void* ud) {
                auto* out = static_cast<std::vector<std::string>*>(ud);
                if (name) {
                    out->emplace_back(name);
                }
            },
            &names);
        std::sort(names.begin(), names.end());
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& n : names) {
            arr.push_back(n);
        }
        return {{"callbacks", arr}};
    });
}

static std::string topmost_layer(); // defined with the other locator helpers

nlohmann::json RemoteControlServer::handle_get_current(const nlohmann::json& /*params*/) {
    return execute_on_ui_thread([]() -> nlohmann::json {
        auto& nav = NavigationManager::instance();
        std::string current_panel = panel_id_to_name(nav.get_active());
        // root_path is where a client's working directory sits when it has not
        // cd'd anywhere: the frontmost thing on screen. The client also watches
        // it for change — when a navigate/click swaps the active root out, a cwd
        // pointing into the old subtree is stale and gets dropped.
        return {{"panel", current_panel},
                {"overlays", nav.overlay_stack_names()},
                {"root_path", topmost_layer()}};
    });
}

// Build resolve_widget()-compatible params from a plain locator string, the
// same rule the ctl client's target_param() applies before it ever reaches
// the wire for click/set_value/scroll: "@s/3/1" (or a bare "s/3/1") addresses
// a describe_screen path, anything else is a widget name.
static nlohmann::json widget_target_params(const std::string& target) {
    if (!target.empty() && target[0] == '@') {
        return {{"path", target.substr(1)}};
    }
    if (helix::is_bare_path(target)) {
        return {{"path", target}};
    }
    return {{"name", target}};
}

nlohmann::json RemoteControlServer::handle_screenshot(const nlohmann::json& params) {
    // Optional destination. A ".png" suffix selects PNG encoding; the default
    // (no path) stays a timestamped BMP in the runtime dir.
    std::string out_path = params.value("path", "");
    std::string target = params.value("target", "");
    bool stable = params.value("stable", false);

    // Resolved fresh on the UI thread every time it's needed (once per
    // stability sample, then once more for the final capture) rather than
    // resolved once up front — a widget pointer must never cross the
    // transport/UI thread boundary or outlive the UI-thread call that found it.
    // The caller's working directory scopes --target the same way it scopes
    // every other widget command; without this, `cd`-ing to a card and then
    // cropping to a name inside it would search the whole screen instead.
    const std::string scope = params.value("scope", "");
    auto resolve_crop = [target, scope]() -> lv_obj_t* {
        if (target.empty()) {
            return nullptr;
        }
        nlohmann::json tp = widget_target_params(target);
        if (!scope.empty()) {
            tp["scope"] = scope;
        }
        lv_obj_t* w = resolve_widget(tp);
        if (!w) {
            throw std::invalid_argument("Widget not found: " + target);
        }
        return w;
    };

    // Stability is sampled across frames, so this loop must live on the
    // transport thread and hop to the UI thread per sample — a loop *on* the
    // UI thread would block the very redraws it is waiting to observe.
    int stable_frames = 0;
    if (stable) {
        constexpr int REQUIRED = 3;
        constexpr int kMaxSamples = 180; // 16 ms sleep plus up to 33 ms drain wait each: ~3-9 s
        uint64_t last = 0;
        int run = 0;
        for (int i = 0; i < kMaxSamples; i++) {
            uint64_t h = execute_on_ui_thread([resolve_crop]() -> nlohmann::json {
                             lv_obj_t* crop = resolve_crop();
                             helix::CapturedFrame f;
                             if (!helix::capture_frame(f, crop)) {
                                 throw std::runtime_error("Frame capture failed");
                             }
                             return helix::frame_hash(f);
                         }).get<uint64_t>();

            run = (i > 0 && h == last) ? run + 1 : 1;
            last = h;
            if (run >= REQUIRED) {
                stable_frames = run;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
        if (stable_frames < REQUIRED) {
            throw std::runtime_error(
                "Screen never stabilized: no " + std::to_string(REQUIRED) +
                " identical consecutive frames within 3s. Try `freeze` first.");
        }
    }

    return execute_on_ui_thread([out_path, resolve_crop, stable_frames]() -> nlohmann::json {
        lv_obj_t* crop = resolve_crop();
        helix::CapturedFrame f;
        if (!helix::capture_frame(f, crop)) {
            throw std::runtime_error("Frame capture failed");
        }
        std::string written = helix::write_frame(f, out_path);
        if (written.empty()) {
            throw std::runtime_error("Screenshot failed" +
                                     (out_path.empty() ? std::string() : ": " + out_path));
        }
        // Report where it actually landed — callers scripting a capture should
        // never have to guess the filename.
        return {{"saved", true},
                {"path", written},
                {"w", f.width},
                {"h", f.height},
                {"stable_frames", stable_frames}};
    });
}

nlohmann::json RemoteControlServer::handle_demo(const nlohmann::json& params) {
    std::string name = required_string(params, "name");

    return execute_on_ui_thread([name]() -> nlohmann::json {
        wake_display();
        std::string error;
        if (!helix::show_demo_overlay(name, &error)) {
            throw std::invalid_argument(error.empty() ? "Unknown demo overlay: " + name : error);
        }
        return {{"shown", true}, {"name", name}};
    });
}

// Opens an overlay through the call the screen that normally raises it makes, so the
// result is the overlay a tap would open, not a lookalike.
//   spool-editor external   the external spool's editor
//   spool-editor <lane>     the lane editor for AMS lane <lane>
nlohmann::json RemoteControlServer::handle_open(const nlohmann::json& params) {
    const std::string name = required_string(params, "name");
    const std::string arg = params.value("arg", std::string());
    static constexpr const char* kOverlays = "spool-editor [external|<lane>]";

    if (name != "spool-editor") {
        throw std::invalid_argument("Unknown overlay: " + name + " (valid: " + kOverlays + ")");
    }
    if (arg.empty()) {
        throw std::invalid_argument("spool-editor needs 'external' or a lane number");
    }
    const bool external = arg == "external";
    long lane = -1;
    if (!external) {
        if (arg.find_first_not_of("0123456789") != std::string::npos) {
            throw std::invalid_argument("spool-editor takes 'external' or a lane number, not '" +
                                        arg + "'");
        }
        lane = std::strtol(arg.c_str(), nullptr, 10);
    }

    return execute_on_ui_thread([external, lane, name, arg]() -> nlohmann::json {
        wake_display();
        if (external) {
            helix::ui::open_external_spool_editor(lv_screen_active());
        } else {
            AmsBackend* backend = AmsState::instance().get_backend();
            if (!backend) {
                throw std::invalid_argument("No AMS backend: only 'spool-editor external' opens");
            }
            const int lanes = backend->get_system_info().total_slots;
            if (lane >= lanes) {
                throw std::invalid_argument("Lane " + arg + " does not exist: this system has " +
                                            std::to_string(lanes) + " lane(s)");
            }
            helix::ui::open_slot_editor(lv_screen_active(), get_moonraker_api(),
                                        static_cast<int>(lane));
        }
        return {{"opened", name}, {"arg", arg}, {"active_screen", active_screen_label()}};
    });
}

nlohmann::json RemoteControlServer::handle_status(const nlohmann::json& /*params*/) {
    return execute_on_ui_thread([]() -> nlohmann::json {
        auto& nav = NavigationManager::instance();
        std::string current_panel = panel_id_to_name(nav.get_active());

        auto& ps = get_printer_state();
        int conn_state =
            lv_subject_get_int(ps.network_state().get_printer_connection_state_subject());
        int klippy_state = lv_subject_get_int(ps.network_state().get_klippy_state_subject());

        return {{"panel", current_panel},
                {"overlays", nav.overlay_stack_names()},
                {"connection_state", conn_state},
                {"klippy_state", klippy_state}};
    });
}

// Subject handlers

static const char* subject_type_name(lv_subject_type_t type) {
    switch (type) {
    case LV_SUBJECT_TYPE_INT:
        return "INT";
    case LV_SUBJECT_TYPE_STRING:
        return "STRING";
    case LV_SUBJECT_TYPE_FLOAT:
        return "FLOAT";
    case LV_SUBJECT_TYPE_POINTER:
        return "POINTER";
    case LV_SUBJECT_TYPE_COLOR:
        return "COLOR";
    case LV_SUBJECT_TYPE_GROUP:
        return "GROUP";
    default:
        return "UNKNOWN";
    }
}

// Look up a subject by name using the LVGL XML subject registry (which has all subjects).
// Must be called on the UI thread.
static lv_subject_t* find_subject_by_name(const std::string& name) {
    return lv_xml_get_subject(nullptr, name.c_str());
}

nlohmann::json RemoteControlServer::handle_get_subject(const nlohmann::json& params) {
    std::string name = required_string(params, "name");

    return execute_on_ui_thread([name]() -> nlohmann::json {
        lv_subject_t* subject = find_subject_by_name(name);
        if (!subject) {
            throw std::invalid_argument("Unknown subject: " + name);
        }

        auto type = static_cast<lv_subject_type_t>(subject->type);
        if (type == LV_SUBJECT_TYPE_INT) {
            return {{"name", name},
                    {"type", subject_type_name(type)},
                    {"value", lv_subject_get_int(subject)}};
        } else if (type == LV_SUBJECT_TYPE_STRING) {
            const char* s = lv_subject_get_string(subject);
            return {{"name", name}, {"type", subject_type_name(type)}, {"value", s ? s : ""}};
        } else {
            return {
                {"name", name}, {"type", subject_type_name(type)}, {"value", "<unsupported type>"}};
        }
    });
}

nlohmann::json RemoteControlServer::handle_set_subject(const nlohmann::json& params) {
    std::string name = required_string(params, "name");
    const nlohmann::json* value = json_util::find_member(params, "value");
    if (!value) {
        throw std::invalid_argument("Missing required parameter: value");
    }

    auto value_json = *value;

    return execute_on_ui_thread([name, value_json]() -> nlohmann::json {
        lv_subject_t* subject = find_subject_by_name(name);
        if (!subject) {
            throw std::invalid_argument("Unknown subject: " + name);
        }

        auto type = static_cast<lv_subject_type_t>(subject->type);

        if (type == LV_SUBJECT_TYPE_INT) {
            int value;
            if (value_json.is_number()) {
                value = value_json.get<int>();
            } else if (value_json.is_string()) {
                try {
                    value = std::stoi(value_json.get<std::string>());
                } catch (...) {
                    throw std::invalid_argument("Cannot convert value to int: " +
                                                value_json.dump());
                }
            } else {
                throw std::invalid_argument("Invalid value type for INT subject");
            }
            lv_subject_set_int(subject, value);
            return {{"name", name}, {"set", value}};

        } else if (type == LV_SUBJECT_TYPE_STRING) {
            std::string value = value_json.get<std::string>();
            lv_subject_set_string(subject, value.c_str());
            return {{"name", name}, {"set", value}};

        } else {
            throw std::invalid_argument(std::string("Cannot set subject of type ") +
                                        subject_type_name(type));
        }
    });
}

nlohmann::json RemoteControlServer::handle_list_subjects(const nlohmann::json& /*params*/) {
    return execute_on_ui_thread([]() -> nlohmann::json {
        nlohmann::json subjects = nlohmann::json::array();

        // Get the global XML scope which holds all globally registered subjects
        auto* scope = lv_xml_component_get_scope("globals");
        if (scope) {
            lv_xml_subject_t* xml_sub =
                static_cast<lv_xml_subject_t*>(lv_ll_get_head(&scope->subjects_ll));
            while (xml_sub) {
                if (xml_sub->name && xml_sub->subject) {
                    auto type = static_cast<lv_subject_type_t>(xml_sub->subject->type);
                    subjects.push_back(
                        {{"name", xml_sub->name}, {"type", subject_type_name(type)}});
                }
                xml_sub =
                    static_cast<lv_xml_subject_t*>(lv_ll_get_next(&scope->subjects_ll, xml_sub));
            }
        }

        // Sort by name
        std::sort(subjects.begin(), subjects.end(),
                  [](const nlohmann::json& a, const nlohmann::json& b) {
                      return a["name"].get<std::string>() < b["name"].get<std::string>();
                  });

        return {{"subjects", subjects}, {"count", subjects.size()}};
    });
}

nlohmann::json RemoteControlServer::handle_wait_for(const nlohmann::json& params) {
    std::string name = required_string(params, "name");
    const nlohmann::json* value = json_util::find_member(params, "value");
    if (!value) {
        throw std::invalid_argument("Missing required parameter: value");
    }

    int timeout_secs = params.value("timeout", 30);
    std::string target_str;
    if (value->is_string()) {
        target_str = value->get<std::string>();
    } else {
        target_str = value->dump();
    }

    // Shared state between observer callback (UI thread) and waiting thread
    struct WaitState {
        std::mutex mtx;
        std::condition_variable cv;
        bool matched = false;
        bool cancelled = false;
        lv_subject_t* subject = nullptr;
        lv_observer_t* observer = nullptr;
        // Target values (set once during setup, read-only after)
        int target_int = 0;
        std::string target_str;
        bool is_int = false;
        bool parse_as_int = false;
    };
    auto state = std::make_shared<WaitState>();

    // Parse target int value
    state->target_str = target_str;
    try {
        state->target_int = std::stoi(target_str);
        state->parse_as_int = true;
    } catch (...) {
        state->parse_as_int = false;
    }

    // Post observer creation to UI thread — resolves subject and checks value there
    auto setup_promise = std::make_shared<std::promise<bool>>();
    auto setup_future = setup_promise->get_future();

    // Prevent WaitState from being destroyed while observer is alive by capturing
    // shared_ptr in the observer's setup closure (ensures ref count stays > 0)
    helix::ui::queue_update("RemoteControlServer::handle_wait_for", [name, state, setup_promise]() {
        {
            std::lock_guard<std::mutex> lock(state->mtx);
            if (state->cancelled) {
                setup_promise->set_value(false);
                return;
            }
        }
        lv_subject_t* subject = find_subject_by_name(name);
        if (!subject) {
            setup_promise->set_value(false);
            return;
        }

        auto type = static_cast<lv_subject_type_t>(subject->type);
        state->is_int = (type == LV_SUBJECT_TYPE_INT);

        if (!state->is_int && type != LV_SUBJECT_TYPE_STRING) {
            setup_promise->set_value(false);
            return;
        }

        // Check current value immediately (on UI thread — safe)
        bool already_matched = false;
        if (state->is_int && state->parse_as_int) {
            already_matched = (lv_subject_get_int(subject) == state->target_int);
        } else if (!state->is_int) {
            already_matched = (std::string(lv_subject_get_string(subject)) == state->target_str);
        }

        if (already_matched) {
            std::lock_guard<std::mutex> lock(state->mtx);
            state->matched = true;
            state->cv.notify_one();
            setup_promise->set_value(true);
            return;
        }

        // Create observer — callback runs on UI thread so reads are safe.
        // Capture shared_ptr to keep WaitState alive as long as observer exists.
        state->subject = subject;
        // The observer holds its own reference: a reset or a re-registered name can
        // leave it attached after this request ends, and then it must find a
        // cancelled state rather than freed memory. The cleanup below releases it when
        // it deletes the observer itself.
        state->observer = lv_subject_add_observer(
            subject,
            [](lv_observer_t* obs, lv_subject_t* sub) {
                auto* holder =
                    static_cast<std::shared_ptr<WaitState>*>(lv_observer_get_user_data(obs));
                WaitState* ws = holder ? holder->get() : nullptr;
                if (!ws || ws->cancelled)
                    return;

                // Read value on UI thread (safe) and check match
                bool match = false;
                if (ws->is_int && ws->parse_as_int) {
                    match = (lv_subject_get_int(sub) == ws->target_int);
                } else if (!ws->is_int) {
                    match = (std::string(lv_subject_get_string(sub)) == ws->target_str);
                }

                std::lock_guard<std::mutex> lock(ws->mtx);
                if (match) {
                    ws->matched = true;
                }
                ws->cv.notify_one();
            },
            new std::shared_ptr<WaitState>(state));

        setup_promise->set_value(true);
    });

    // Wait for setup
    auto setup_status = setup_future.wait_for(std::chrono::seconds(5));
    if (setup_status == std::future_status::timeout) {
        // The setup may still run later and attach an observer; it must do nothing.
        std::lock_guard<std::mutex> lock(state->mtx);
        state->cancelled = true;
        throw std::runtime_error("Timeout setting up observer");
    }

    if (!setup_future.get()) {
        throw std::invalid_argument("Unknown or unsupported subject: " + name);
    }

    if (!state->matched) {
        // Wait on the condition variable with timeout
        // The observer callback sets matched=true on the UI thread when value matches
        std::unique_lock<std::mutex> lock(state->mtx);
        state->cv.wait_for(lock, std::chrono::seconds(timeout_secs),
                           [&state]() { return state->matched; });
    }

    // Signal cancellation so observer callback becomes a no-op
    {
        std::lock_guard<std::mutex> lock(state->mtx);
        state->cancelled = true;
    }

    // Remove observer on UI thread
    if (state->observer) {
        auto cleanup_promise = std::make_shared<std::promise<void>>();
        auto cleanup_future = cleanup_promise->get_future();

        helix::ui::queue_update("RemoteControlServer::handle_wait_for",
                                [name, state, cleanup_promise]() {
                                    // A printer switch resets the subject while we wait, which
                                    // frees the observer; only one still on the subject the name
                                    // resolves to is ours.
                                    lv_subject_t* subject = find_subject_by_name(name);
                                    if (subject == state->subject &&
                                        helix::subject_has_observer(subject, state->observer)) {
                                        auto* holder = static_cast<std::shared_ptr<WaitState>*>(
                                            lv_observer_get_user_data(state->observer));
                                        lv_observer_delete(state->observer);
                                        delete holder;
                                    }
                                    state->observer = nullptr;
                                    cleanup_promise->set_value();
                                });

        // Block until cleanup completes — don't let state die with observer still attached
        cleanup_future.wait_for(std::chrono::seconds(10));
    }

    if (state->matched) {
        return {{"matched", true}, {"name", name}, {"value", target_str}};
    } else {
        throw std::runtime_error("Timeout waiting for " + name + " == " + target_str + " (waited " +
                                 std::to_string(timeout_secs) + "s)");
    }
}

// Widget interaction + scenario handlers

// Name globbing

static bool is_glob(const std::string& s) {
    return s.find('*') != std::string::npos || s.find('?') != std::string::npos;
}

// Match a name pattern within @p scope, or across the active screen and the top
// layer (modals) when no scope is given. Hidden subtrees are skipped, same rule
// as describe_walk.
static std::vector<lv_obj_t*> glob_widgets(const std::string& pattern, lv_obj_t* scope = nullptr) {
    return search_widgets(scope, [&pattern](const char* name) {
        return name[0] != '\0' && helix::system::config_glob_match(pattern, name);
    });
}

// Drop matches that sit inside another match. `ls row_*` on a settings page hits
// both each row and the `row_icon` nested in it; listing every match as its own
// scope would then emit the icon twice — once as a scope root, once inside its
// parent row's subtree walk — and report a match count that double-counts. Only
// the outermost matches are real scopes; the rest are already covered.
static std::vector<lv_obj_t*> drop_nested_matches(const std::vector<lv_obj_t*>& matches) {
    std::vector<lv_obj_t*> out;
    for (lv_obj_t* o : matches) {
        bool nested = false;
        for (lv_obj_t* p = lv_obj_get_parent(o); p != nullptr; p = lv_obj_get_parent(p)) {
            if (std::find(matches.begin(), matches.end(), p) != matches.end()) {
                nested = true;
                break;
            }
        }
        if (!nested) {
            out.push_back(o);
        }
    }
    return out;
}

// path_of() and resolve_path() live in widget_resolution.{h,cpp} — this object
// is excluded from the test link (it drags in the transports and the toast
// manager), and the locator format is where the interesting mistakes live.

// Resolve a target widget from command params: an explicit "path" wins, else
// fall back to "name" (searched on the active screen then the top layer).
//
// A name containing '*' or '?' is a glob. Acting on a glob requires it to match
// exactly one widget — clicking whichever of several matches happened to come
// first is the kind of thing that silently drives the UI somewhere unintended,
// so ambiguity is an error that names the candidates instead.
// Path of a widget's top-level ancestor — the stacking layer it belongs to.
// "s/19" for the 19th child of the active screen, "t/0" for a modal on the top
// layer. UI thread only.
static std::string layer_of(lv_obj_t* o) {
    if (!o) {
        return {};
    }
    lv_obj_t* cur = o;
    while (lv_obj_t* parent = lv_obj_get_parent(cur)) {
        if (!lv_obj_get_parent(parent)) {
            break; // parent is a root; cur is the top-level container
        }
        cur = parent;
    }
    return path_of(cur);
}

// The layer a click would land on; topmost_layer_root() holds the rule.
static std::string topmost_layer() {
    lv_obj_t* root = topmost_layer_root();
    return root ? path_of(root) : std::string{};
}

// "settings > appearance_overlay > theme_preview_overlay" — the breadcrumb
// of what is on screen right now. Echoed in mutating responses so a caller can
// tell at a glance that it is driving the screen it thinks it is (a first-run
// wizard swallows every navigate/click otherwise, and every response still
// reads as success). UI thread only.
static std::string active_screen_label() {
    auto& nav = NavigationManager::instance();
    std::string label = panel_id_to_name(nav.get_active());
    for (const std::string& overlay : nav.overlay_stack_names()) {
        label += " > " + overlay;
    }
    return label;
}

// The subtree a search is confined to — the caller's working directory, sent as
// an absolute locator in "scope". Absent or unresolvable means the whole active
// screen plus the top layer, which is what every caller got before `cd` existed.
//
// An unresolvable scope is deliberately not an error: the client's cwd can go
// stale under it (the panel rebuilt, the overlay closed), and falling back to a
// screen-wide search is far better than refusing every subsequent command.
static lv_obj_t* scope_root(const nlohmann::json& params) {
    const auto scope = json_util::read_field<std::string>(params, "scope");
    if (!scope) {
        return nullptr;
    }
    return scope->empty() ? nullptr : resolve_path(*scope);
}

// Every widget with this exact resolved name, confined to @p scope when given.
// Hidden widgets are skipped unless @p include_hidden: `state` asks for them
// because "is it hidden?" requires finding the hidden widget first.
//
// lv_obj_find_by_name() returns the first depth-first hit, which on a screen
// with stacked overlays is the one in the *bottom* overlay — a widget the user
// cannot see. Clicking it looks like a successful no-op, so every match is
// collected and the caller prefers the visible one.
static std::vector<lv_obj_t*> matches_for_name(const std::string& name, lv_obj_t* scope,
                                               bool include_hidden = false) {
    return search_widgets(
        scope, [&name](const char* candidate) { return name == candidate; }, include_hidden);
}

// The one lookup behind every command that takes a widget name or path. A plain
// name resolves to the topmost visible match; @p name_matches, when given,
// receives every visible match of that name so a caller can report the
// ambiguity it settled.
static lv_obj_t* resolve_widget(const nlohmann::json& params,
                                std::vector<lv_obj_t*>* name_matches) {
    lv_obj_t* scope = scope_root(params);

    if (auto path = json_util::read_field<std::string>(params, "path")) {
        // A locator starting "s/" or "t/" is absolute and ignores the scope, so
        // a path pasted out of `ls` means the same thing wherever you are cd'd.
        std::vector<lv_obj_t*> ambiguous;
        lv_obj_t* found = resolve_path(*path, scope, &ambiguous);
        if (!found && !ambiguous.empty()) {
            std::string msg = "Ambiguous path '" + *path + "' — " +
                              std::to_string(ambiguous.size()) + " widgets fit: ";
            for (size_t i = 0; i < ambiguous.size() && i < 8; i++) {
                msg += (i ? ", " : "") + path_of(ambiguous[i]);
            }
            msg += " — add more leading segments, use name[k], or give the full path";
            throw std::invalid_argument(msg);
        }
        if (!found && !helix::is_bare_path(*path)) {
            // Nothing carries the whole tail; widgets that share its last segment are
            // the likeliest intent, so name them rather than a bare "not found".
            const std::vector<lv_obj_t*> near = find_by_last_segment(*path, scope);
            if (!near.empty()) {
                std::string msg = "No widget path ends in '" + *path + "'; " +
                                  std::to_string(near.size()) + " share its last segment: ";
                for (size_t i = 0; i < near.size() && i < 8; i++) {
                    msg += (i ? ", " : "") + path_of(near[i]);
                }
                throw std::invalid_argument(msg);
            }
        }
        return found;
    }

    if (auto name_field = json_util::read_field<std::string>(params, "name")) {
        std::string name = std::move(*name_field);
        if (is_glob(name)) {
            std::vector<lv_obj_t*> matches = glob_widgets(name, scope);
            if (matches.empty()) {
                return nullptr; // caller reports "not found" with the pattern
            }
            if (matches.size() > 1) {
                std::string msg = "Pattern '" + name + "' matches " +
                                  std::to_string(matches.size()) + " widgets: ";
                for (size_t i = 0; i < matches.size() && i < 8; i++) {
                    char nm[128];
                    lv_obj_get_name_resolved(matches[i], nm, sizeof(nm));
                    msg += (i ? ", " : "") + std::string(nm) + " (@" + path_of(matches[i]) + ")";
                }
                if (matches.size() > 8) {
                    msg += ", ...";
                }
                msg += " — narrow the pattern or use one @path";
                throw std::invalid_argument(msg);
            }
            return matches[0];
        }

        // "toggle[3]" — the 4th match in document order within the search
        // scope. The ordinal only means something relative to a scope, which is
        // exactly what `cd` gives it; unscoped it counts across the whole
        // screen, where an opening overlay can shift it. Both are honest, and
        // the scoped form is the one people use.
        std::string base_name;
        int wanted = -1;
        const bool indexed = parse_indexed_name(name, base_name, wanted);

        std::vector<lv_obj_t*> matches = matches_for_name(indexed ? base_name : name, scope);
        if (matches.empty()) {
            return nullptr;
        }
        if (indexed) {
            if (wanted < 0 || static_cast<size_t>(wanted) >= matches.size()) {
                throw std::invalid_argument("'" + name + "' is out of range — " +
                                            std::to_string(matches.size()) + " match" +
                                            (matches.size() == 1 ? "" : "es") + " here");
            }
            return matches[static_cast<size_t>(wanted)];
        }
        if (name_matches) {
            *name_matches = matches;
        }
        return topmost_visible(matches);
    }
    return nullptr;
}

// Lists every visible widget a plain name matched, when it matched more than
// one, so a reply says which twin it acted on and which it passed over.
static void add_name_matches(nlohmann::json& result, const std::vector<lv_obj_t*>& matches) {
    if (matches.size() < 2) {
        return;
    }
    nlohmann::json paths = nlohmann::json::array();
    for (lv_obj_t* m : matches) {
        paths.push_back(path_of(m));
    }
    result["name_matches"] = paths;
}

// " (hidden by <path>)" naming what hides @p obj, or "" when nothing does. The
// active screen itself is hidden while the display sleeps or a screensaver runs.
static std::string hidden_by_suffix(lv_obj_t* obj) {
    lv_obj_t* hider = helix::ui::hidden_ancestor(obj);
    if (!hider || hider == obj) {
        return {};
    }
    if (hider == lv_screen_active()) {
        return " (the active screen is hidden: the display is asleep or a screensaver is up)";
    }
    return " (hidden by " + path_of(hider) + ")";
}

// Human-readable label for a target (path or name), for result messages.
static std::string target_label(const nlohmann::json& params) {
    if (auto path = json_util::read_field<std::string>(params, "path")) {
        return *path;
    }
    if (auto name = json_util::read_field<std::string>(params, "name")) {
        return *name;
    }
    return "?";
}

nlohmann::json RemoteControlServer::handle_wait_idle(const nlohmann::json& params) {
    // Default generous enough for a gcode preview to land, short enough that a
    // wedged test fails inside a coffee break.
    double timeout_s = params.value("timeout", 10.0);

    // Sampled on the UI thread; compared on this (transport) thread. Polling
    // rather than blocking is deliberate — a handler that spun on the UI thread
    // would prevent the very work it is waiting for from running.
    //
    // Animations are deliberately NOT counted here. A real UI has legitimately
    // perpetual animations (a heater icon pulsing while genuinely heating, a
    // fan icon spinning while genuinely spinning), so "zero animations
    // running" is not a reachable idle state in general — it is a property of
    // one screen in one settings configuration, not of the app having
    // finished its work. See the design spec's "Determinism model" for the
    // concrete case that proved this (print_file_detail's loading spinner).
    // Animation-driven pixel churn is the frame-hash screenshot gate's job,
    // which measures whether pixels actually stopped changing instead of
    // inferring it from a counter.
    struct Counters {
        size_t queue = 0;
        size_t http = 0;
        size_t thumbnail = 0;
        bool idle() const {
            return queue == 0 && http == 0 && thumbnail == 0;
        }
    };

    auto sample = [this]() -> Counters {
        auto j = execute_on_ui_thread([]() -> nlohmann::json {
            // Read thumbnail and http before queue (list-init evaluates
            // left-to-right): a worker decrements its own counter only after
            // the job body returns, and any UI work that job posted via
            // queue_update() is already sitting in pending_ by then. Reading
            // the producers first means "producer already dropped to 0"
            // implies "its queued follow-up work, if any, is already visible
            // in queue"; reading queue first could catch it empty a moment
            // before the worker's own queue_update() call lands, then see the
            // producer already decremented too, missing both signals in one
            // sample. ThumbnailProcessor::deliver_result() follows the same
            // queue_update()-before-return shape as HttpExecutor's workers.
            return {{"thumbnail", helix::ThumbnailProcessor::instance().pending_tasks()},
                    {"http", helix::http::HttpExecutor::fast().inflight() +
                                 helix::http::HttpExecutor::slow().inflight()},
                    {"queue", helix::ui::UpdateQueue::instance().pending_count()}};
        });
        return Counters{j["queue"].get<size_t>(), j["http"].get<size_t>(),
                        j["thumbnail"].get<size_t>()};
    };

    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::duration<double>(timeout_s);
    Counters last{1, 1, 1}; // force at least two samples before declaring idle

    while (true) {
        Counters now = sample();
        // Require idle on two consecutive samples: a single zero reading can
        // land in the gap between one callback finishing and the next being
        // enqueued by the work it just completed.
        if (now.idle() && last.idle()) {
            auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start);
            return {{"idle", true}, {"waited_ms", waited.count()}};
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            // fmt::format, not std::to_string(double) — the latter renders
            // "0.000000s", unreadable in the log someone reads at 2am.
            throw std::runtime_error(fmt::format(
                "wait_idle timed out after {:.1f}s, update_queue={} http={} thumbnail={}",
                timeout_s, now.queue, now.http, now.thumbnail));
        }
        last = now;
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
}

nlohmann::json RemoteControlServer::handle_resize(const nlohmann::json& params) {
    const int w = params.value("width", 0);
    const int h = params.value("height", 0);
    if (w <= 0 || h <= 0) {
        return {{"error", "resize requires a positive width and height"}};
    }
    return execute_on_ui_thread([w, h]() -> nlohmann::json {
        lv_display_t* disp = lv_display_get_default();
        if (!disp) {
            return {{"error", "no display"}};
        }
        // The call the SDL driver makes when its window is resized, so the
        // debounced resize fan-out runs as it would for a window drag.
        lv_display_set_resolution(disp, w, h);
        return {{"width", lv_display_get_horizontal_resolution(disp)},
                {"height", lv_display_get_vertical_resolution(disp)}};
    });
}

nlohmann::json RemoteControlServer::handle_freeze(const nlohmann::json& /*params*/) {
    return execute_on_ui_thread([this]() -> nlohmann::json {
        // Stop animations already in flight.
        lv_anim_delete_all();

        // Idempotent: a second freeze() while already frozen must not
        // re-scan and clobber paused_timers_ — every timer would already be
        // paused, so the scan would track none of them and unfreeze() would
        // forget the original set, leaving it paused forever.
        if (frozen_) {
            return {{"frozen", true}, {"timers_paused", static_cast<int>(paused_timers_.size())}};
        }

        // Prevent new animations from starting by flipping the subject
        // directly rather than through DisplaySettingsManager::set_animations_enabled(),
        // which calls Config::save() on every call. freeze is a transient
        // test-mode toggle — persisting it would mean a --remote dev
        // instance killed or crashed between freeze and unfreeze leaves the
        // user's real settings.json with animations permanently disabled.
        // Remember the real value so unfreeze restores it exactly, not "on".
        pre_freeze_animations_enabled_ =
            DisplaySettingsManager::instance().get_animations_enabled();
        lv_subject_set_int(DisplaySettingsManager::instance().subject_animations_enabled(), 0);

        // Pause periodic timers one at a time rather than lv_timer_enable(false):
        // UpdateQueue's processor is itself an lv_timer, and this very handler
        // was dispatched through it via execute_on_ui_thread(). A global disable
        // would stop the queue that delivers unfreeze, wedging the channel.
        lv_timer_t* const queue_timer = helix::ui::UpdateQueue::instance().timer();
        lv_timer_t* const refr_timer = lv_display_get_refr_timer(lv_display_get_default());

        paused_timers_.clear();
        lv_timer_t* t = lv_timer_get_next(nullptr);
        while (t) {
            lv_timer_t* next = lv_timer_get_next(t);
            const bool skip = (t == queue_timer) || (t == refr_timer);
            // A no-op lv_timer_pause() on an already-paused timer is harmless,
            // but resuming it later would not be — only track timers we
            // actually changed, so unfreeze never touches one paused by its
            // own owner for an unrelated reason.
            if (!skip && !lv_timer_get_paused(t)) {
                lv_timer_pause(t);
                paused_timers_.push_back(t);
            }
            t = next;
        }
        // The mock printer simulates on its own std::thread, not an lv_timer, so
        // pausing timers leaves it pushing a full status snapshot every second.
        // PrinterState applies any field that differs from the subject, which
        // overwrites values a frozen caller has set by hand.
        bool sim_parked = false;
#ifdef HELIX_ENABLE_MOCKS
        if (auto* mock = get_moonraker_client_mock()) {
            mock->set_simulation_paused(true);
            sim_parked = true;
        }
#endif

        helix::ui::spinner_set_frozen(true);
        frozen_ = true;

        spdlog::debug("[RemoteControl] freeze: paused {} timers (skipped queue+refresh), "
                      "mock simulation parked={}",
                      paused_timers_.size(), sim_parked);
        return {{"frozen", true}, {"timers_paused", static_cast<int>(paused_timers_.size())}};
    });
}

nlohmann::json RemoteControlServer::handle_unfreeze(const nlohmann::json& /*params*/) {
    return execute_on_ui_thread([this]() -> nlohmann::json {
        // Not frozen: a no-op rather than an error, so a defensive `finally:
        // unfreeze()` never needs its own guard around whether freeze ran.
        if (!frozen_) {
            return {{"frozen", false}, {"timers_resumed", 0}};
        }

        int resumed = 0;
        for (lv_timer_t* t : paused_timers_) {
            // A tracked timer may have been deleted while frozen (e.g. panel
            // teardown), so confirm it is still in LVGL's live list before
            // touching what would otherwise be a dangling pointer.
            bool still_live = false;
            for (lv_timer_t* live = lv_timer_get_next(nullptr); live;
                 live = lv_timer_get_next(live)) {
                if (live == t) {
                    still_live = true;
                    break;
                }
            }
            if (still_live) {
                lv_timer_resume(t);
                resumed++;
            }
        }
        paused_timers_.clear();
        helix::ui::spinner_set_frozen(false);
        frozen_ = false;
#ifdef HELIX_ENABLE_MOCKS
        if (auto* mock = get_moonraker_client_mock()) {
            mock->set_simulation_paused(false);
        }
#endif
        // Restore the exact pre-freeze value (not a hardcoded "on") via the
        // subject directly — see handle_freeze() for why set_animations_enabled()
        // (which persists to settings.json) must not be used here.
        lv_subject_set_int(DisplaySettingsManager::instance().subject_animations_enabled(),
                           pre_freeze_animations_enabled_ ? 1 : 0);

        spdlog::debug("[RemoteControl] unfreeze: resumed {} timers", resumed);
        return {{"frozen", false}, {"timers_resumed", resumed}};
    });
}

nlohmann::json RemoteControlServer::handle_click(const nlohmann::json& params) {
    if (!params.contains("name") && !params.contains("path")) {
        throw std::invalid_argument("Missing required parameter: name or path");
    }

    wake_and_await_screen();
    return execute_on_ui_thread([params]() -> nlohmann::json {
        wake_display();
        std::vector<lv_obj_t*> name_matches;
        lv_obj_t* target = resolve_widget(params, &name_matches);
        if (!target) {
            throw std::invalid_argument("Widget not found: " + target_label(params));
        }
        // Composite rows wrap the real control — descend to it when unambiguous.
        lv_obj_t* descended = nullptr;
        std::vector<lv_obj_t*> ambiguous;
        lv_obj_t* widget = resolve_actionable(target, &descended, &ambiguous);

        const bool force = params.value("force", false);
        if (const char* blocked = helix::click_blocker(widget)) {
            if (!force) {
                throw std::invalid_argument("Widget '" + target_label(params) + "' is " + blocked +
                                            hidden_by_suffix(widget) +
                                            " - a real tap would not reach it. Pass --force to "
                                            "send the event anyway.");
            }
        }

        nlohmann::json result;
        result["clicked"] = target_label(params);
        add_name_matches(result, name_matches);
        if (const char* blocked = helix::click_blocker(widget)) {
            // Forced. Say so in the response: a transcript that reads like an
            // ordinary click is exactly how a synthetic success gets mistaken
            // for a reachable control.
            result["forced"] = blocked;
        }
        // Always report the widget actually hit, and whether anything is
        // listening. A click on a widget with no handlers is a no-op, and
        // without this the response is indistinguishable from a real one.
        result["path"] = path_of(widget);
        result["handlers"] = lv_obj_get_event_count(widget);
        const bool tap_handled = helix::tap_reaches_handler(widget);
        result["tap_handled"] = tap_handled;
        result["active_screen"] = active_screen_label();
        if (descended) {
            result["descended_to"] = path_of(descended);
        }
        if (!ambiguous.empty()) {
            nlohmann::json cands = nlohmann::json::array();
            for (lv_obj_t* c : ambiguous) {
                cands.push_back(path_of(c));
            }
            result["candidates"] = cands; // clicked the container; @path one of these
        }

        // A synthetic tap does not flip a switch/checkbox/checkable object
        // (LVGL toggles those on the indev press/release). Toggle the state
        // explicitly and notify, so `click <switch>` behaves like a real
        // tap. An object that is
        // only CHECKABLE (a tile, a checkable button) still gets the tap after
        // the toggle: a real tap delivers both, and checkable buttons act on
        // it (extruder selector, gcode test Travels).
        bool toggle_class = lv_obj_check_type(widget, &lv_switch_class) ||
                            lv_obj_check_type(widget, &lv_checkbox_class);
        if (toggle_class || lv_obj_is_checkable(widget)) {
            bool now = !lv_obj_has_state(widget, LV_STATE_CHECKED);
            if (now) {
                lv_obj_add_state(widget, LV_STATE_CHECKED);
            } else {
                lv_obj_remove_state(widget, LV_STATE_CHECKED);
            }
            result["toggled_to"] = now ? 1 : 0;
            // A handler may close the screen it sits on; stop once the widget is gone.
            if (lv_obj_send_event(widget, LV_EVENT_VALUE_CHANGED, nullptr) == LV_RESULT_INVALID) {
                return result;
            }
            if (!toggle_class) {
                helix::ui::send_tap(widget);
            }
            return result;
        }
        if (!tap_handled && !helix::is_value_control(widget)) {
            // Without this a click on a hold-only widget reads like success.
            result["warning"] = "no clicked or short_clicked handler on this widget or the "
                                "ancestors its events bubble to, so a tap does nothing here. "
                                "A hold action takes `ctl long_press <x> <y>`.";
        }
        helix::ui::send_tap(widget);
        return result;
    });
}

nlohmann::json RemoteControlServer::handle_set_widget_value(const nlohmann::json& params) {
    if (!params.contains("name") && !params.contains("path")) {
        throw std::invalid_argument("Missing required parameter: name or path");
    }
    if (!params.contains("value")) {
        throw std::invalid_argument("Missing required parameter: value");
    }

    auto value_json = params["value"];

    wake_and_await_screen();
    return execute_on_ui_thread([params, value_json]() -> nlohmann::json {
        wake_display();
        lv_obj_t* target = resolve_widget(params);
        if (!target) {
            throw std::invalid_argument("Widget not found: " + target_label(params));
        }
        // Same container-to-control descent as click: `set_value <row> <v>`
        // should reach the row's slider/dropdown/switch.
        lv_obj_t* descended = nullptr;
        lv_obj_t* widget = resolve_actionable(target, &descended, nullptr);
        std::string widget_name = target_label(params);

        // Narrower than click_blocker(): this path also pokes labels, which are
        // never clickable, so only the disabled state is checked. It still ends
        // in LV_EVENT_VALUE_CHANGED "as if the user changed it", and on a
        // disabled control the user could not have.
        if (!params.value("force", false) && lv_obj_has_state(widget, LV_STATE_DISABLED)) {
            throw std::invalid_argument("Widget '" + widget_name +
                                        "' is disabled - the user could not change it. Pass "
                                        "--force to set it anyway.");
        }

        // Try to set value based on widget type
        if (value_json.is_number()) {
            int32_t val = value_json.get<int32_t>();
            // Works for sliders, bars, arcs, switches, spinboxes
            if (lv_obj_check_type(widget, &lv_slider_class)) {
                lv_slider_set_value(widget, val, LV_ANIM_OFF);
            } else if (lv_obj_check_type(widget, &lv_bar_class)) {
                lv_bar_set_value(widget, val, LV_ANIM_OFF);
            } else if (lv_obj_check_type(widget, &lv_arc_class)) {
                lv_arc_set_value(widget, val);
            } else if (lv_obj_check_type(widget, &lv_switch_class) ||
                       lv_obj_check_type(widget, &lv_checkbox_class)) {
                if (val) {
                    lv_obj_add_state(widget, LV_STATE_CHECKED);
                } else {
                    lv_obj_remove_state(widget, LV_STATE_CHECKED);
                }
            } else if (lv_obj_check_type(widget, &lv_dropdown_class)) {
                lv_dropdown_set_selected(widget, static_cast<uint32_t>(val));
            } else if (lv_obj_check_type(widget, &lv_textarea_class)) {
                // Accept a number for a textarea by stringifying it, so
                // `set_value <textarea> 220` fills it like the keypad would.
                lv_textarea_set_text(widget, std::to_string(val).c_str());
            } else {
                throw std::invalid_argument("Widget type does not support numeric value");
            }
            // Notify the app as if the user changed it, so bound handlers /
            // observers run instead of the widget silently moving.
            lv_obj_send_event(widget, LV_EVENT_VALUE_CHANGED, nullptr);
            return {{"widget", widget_name}, {"set", val}};

        } else if (value_json.is_string()) {
            std::string val = value_json.get<std::string>();
            if (lv_obj_check_type(widget, &lv_textarea_class)) {
                lv_textarea_set_text(widget, val.c_str());
                lv_obj_send_event(widget, LV_EVENT_VALUE_CHANGED, nullptr);
            } else if (lv_obj_check_type(widget, &lv_label_class)) {
                lv_label_set_text(widget, val.c_str());
            } else {
                throw std::invalid_argument("Widget type does not support string value");
            }
            return {{"widget", widget_name}, {"set", val}};

        } else {
            throw std::invalid_argument("Value must be a number or string");
        }
    });
}

// Classify a widget into a short type string for introspection output.
static const char* describe_widget_type(lv_obj_t* o) {
    if (lv_obj_check_type(o, &lv_switch_class))
        return "switch";
    if (lv_obj_check_type(o, &lv_checkbox_class))
        return "checkbox";
    if (lv_obj_check_type(o, &lv_slider_class))
        return "slider";
    if (lv_obj_check_type(o, &lv_arc_class))
        return "arc";
    if (lv_obj_check_type(o, &lv_bar_class))
        return "bar";
    if (lv_obj_check_type(o, &lv_dropdown_class))
        return "dropdown";
    if (lv_obj_check_type(o, &lv_textarea_class))
        return "textarea";
    if (lv_obj_check_type(o, &lv_button_class))
        return "button";
    if (lv_obj_check_type(o, &lv_label_class))
        return "label";
    if (lv_obj_check_type(o, &lv_image_class))
        return "image";
    return "obj";
}

// Build the descriptor for one named widget: type, what you can do to it, and
// its current value where that's meaningful.
static nlohmann::json describe_one(lv_obj_t* o, const char* name, const std::string& path) {
    nlohmann::json entry;
    entry["name"] = name;
    entry["path"] = path; // unique locator for click/set/scroll (see resolve_path)
    entry["type"] = describe_widget_type(o);

    // Which stacking layer this widget lives in — the path of its top-level
    // ancestor ("s/19"). Overlays stacked behind the visible one are not
    // LV_OBJ_FLAG_HIDDEN, so a flat listing gives no way to tell two same-named
    // widgets apart. Compare against the response's "topmost_layer".
    entry["layer"] = layer_of(o);

    nlohmann::json actions = nlohmann::json::array();
    if (lv_obj_is_clickable(o)) {
        actions.push_back("click");
    }
    // Report containers that can actually scroll (flag set AND content overflows),
    // so callers know what to target with `scroll`.
    if (lv_obj_is_scrollable(o)) {
        int32_t below = lv_obj_get_scroll_bottom(o);
        int32_t above = lv_obj_get_scroll_top(o);
        int32_t right = lv_obj_get_scroll_right(o);
        int32_t left = lv_obj_get_scroll_left(o);
        if (below > 0 || above > 0 || right > 0 || left > 0) {
            actions.push_back("scroll");
            entry["scroll"] = {{"top", above}, {"bottom", below}, {"left", left}, {"right", right}};
        }
    }
    if (lv_obj_check_type(o, &lv_textarea_class)) {
        actions.push_back("fill");
        const char* txt = lv_textarea_get_text(o);
        entry["value"] = txt ? txt : "";
    } else if (lv_obj_check_type(o, &lv_switch_class) || lv_obj_check_type(o, &lv_checkbox_class)) {
        actions.push_back("toggle");
        entry["value"] = lv_obj_has_state(o, LV_STATE_CHECKED) ? 1 : 0;
    } else if (lv_obj_check_type(o, &lv_slider_class)) {
        actions.push_back("set");
        entry["value"] = lv_slider_get_value(o);
    } else if (lv_obj_check_type(o, &lv_arc_class)) {
        actions.push_back("set");
        entry["value"] = lv_arc_get_value(o);
    } else if (lv_obj_check_type(o, &lv_bar_class)) {
        entry["value"] = lv_bar_get_value(o);
    } else if (lv_obj_check_type(o, &lv_dropdown_class)) {
        actions.push_back("set");
        entry["value"] = static_cast<int>(lv_dropdown_get_selected(o));
    }
    entry["actions"] = actions;
    return entry;
}

// The name to report for a widget a locator resolved to. lv_obj_get_name_
// resolved() builds a "<class>_#" name for an unnamed CHILD, indexing it
// against its siblings; for a parentless object (a screen or layer) it
// instead copies obj->spec_attr->name, which is NULL when the object is
// unnamed. Only that one combination is answered here with "" (the path is
// its address); everything else goes to LVGL, named or not.
static std::string resolved_name(const lv_obj_t* obj) {
    const char* raw = lv_obj_get_name(obj);
    if (!lv_obj_get_parent(obj) && (!raw || raw[0] == '\0')) {
        return {};
    }
    char resolved[128];
    lv_obj_get_name_resolved(obj, resolved, sizeof(resolved));
    return resolved[0] != '\0' ? resolved : (raw ? raw : "");
}

// Recursively collect named, non-hidden widgets under `parent` into `out`.
// Only named widgets are emitted (unnamed ones can't be addressed), but the
// walk still descends through them to reach named descendants.
static void describe_walk(lv_obj_t* parent, const std::string& path_prefix, nlohmann::json& out) {
    if (!parent) {
        return;
    }
    uint32_t count = lv_obj_get_child_count(parent);
    for (uint32_t i = 0; i < count; ++i) {
        lv_obj_t* child = lv_obj_get_child(parent, i);
        if (!child) {
            continue;
        }
        if (lv_obj_is_hidden(child)) {
            continue; // hidden subtree — not on screen
        }
        // Segments are names where a name uniquely identifies the child among
        // its siblings, "name[k]" where it does not, and a real child index
        // (not the filtered emit order) where the child has no name — so a path
        // stays resolvable regardless of hidden or unnamed siblings, and stays
        // readable enough that a person can retype it.
        std::string child_path = path_prefix + "/" + path_segment_for(child);
        const char* raw = lv_obj_get_name(child);
        if (raw && raw[0] != '\0') {
            // Resolve "foo_#" index placeholders to the concrete "foo_2" name
            // so the reported name is actually addressable via find_by_name.
            char resolved[128];
            lv_obj_get_name_resolved(child, resolved, sizeof(resolved));
            out.push_back(describe_one(child, resolved[0] != '\0' ? resolved : raw, child_path));
        }
        describe_walk(child, child_path, out);
    }
}

nlohmann::json RemoteControlServer::handle_describe_screen(const nlohmann::json& params) {
    // Optional scoping: `ls <name|@path>` lists only that widget's subtree.
    // A full-screen dump on a busy panel runs to hundreds of entries, which is
    // unreadable when you already know which row you care about.
    bool scoped = params.contains("name") || params.contains("path");

    return execute_on_ui_thread([params, scoped]() -> nlohmann::json {
        nlohmann::json widgets = nlohmann::json::array();
        if (scoped) {
            // Unlike click/set_value, a glob here is not ambiguous — listing
            // several subtrees is exactly what `ls row_*` should do.
            std::vector<lv_obj_t*> roots;
            const auto name = json_util::read_field<std::string>(params, "name");
            if (name && is_glob(*name)) {
                roots = drop_nested_matches(glob_widgets(*name, scope_root(params)));
            } else if (lv_obj_t* one = resolve_widget(params)) {
                roots.push_back(one);
            }
            if (roots.empty()) {
                throw std::invalid_argument("Widget not found: " + target_label(params));
            }
            nlohmann::json scopes = nlohmann::json::array();
            for (lv_obj_t* root : roots) {
                std::string root_path = path_of(root);
                scopes.push_back(root_path);
                // Include the root itself, then its subtree, so the listing is
                // self-contained (you can see what you scoped to).
                widgets.push_back(describe_one(root, resolved_name(root).c_str(), root_path));
                describe_walk(root, root_path, widgets);
            }
            if (scopes.size() == 1) {
                return {{"widgets", widgets},
                        {"scope", scopes[0]},
                        {"topmost_layer", topmost_layer()},
                        {"active_screen", active_screen_label()}};
            }
            return {{"widgets", widgets},
                    {"scope", scopes},
                    {"matched", scopes.size()},
                    {"topmost_layer", topmost_layer()},
                    {"active_screen", active_screen_label()}};
        }
        // No explicit target: list the caller's working directory. `cd` into a
        // container and a bare `ls` shows what is in front of you rather than
        // the whole screen — the reason a cwd exists at all.
        if (lv_obj_t* cwd = scope_root(params)) {
            const std::string cwd_path = path_of(cwd);
            describe_walk(cwd, cwd_path, widgets);
            return {{"widgets", widgets},
                    {"scope", cwd_path},
                    {"topmost_layer", topmost_layer()},
                    {"active_screen", active_screen_label()}};
        }
        // Active screen ("s") holds panels + pushed overlays; the top layer ("t")
        // holds modals and their backdrops. Walk both so nothing on screen is missed.
        describe_walk(lv_screen_active(), "s", widgets);
        describe_walk(lv_layer_top(), "t", widgets);
        return {{"widgets", widgets},
                {"topmost_layer", topmost_layer()},
                {"active_screen", active_screen_label()}};
    });
}

nlohmann::json RemoteControlServer::handle_overflow(const nlohmann::json& params) {
    const bool scoped = params.contains("name") || params.contains("path");
    return execute_on_ui_thread([params, scoped]() -> nlohmann::json {
        std::vector<lv_obj_t*> roots;
        if (scoped) {
            lv_obj_t* one = resolve_widget(params);
            if (!one) {
                throw std::invalid_argument("Widget not found: " + target_label(params));
            }
            roots.push_back(one);
        } else {
            roots = {lv_screen_active(), lv_layer_top()};
        }
        nlohmann::json out = nlohmann::json::array();
        for (lv_obj_t* root : roots) {
            for (const auto& ov : helix::find_overflow(root)) {
                out.push_back({{"name", resolved_name(ov.obj)},
                               {"path", path_of(ov.obj)},
                               {"layer", layer_of(ov.obj)},
                               {"scrollable", lv_obj_is_scrollable(ov.obj)},
                               {"top", ov.top},
                               {"bottom", ov.bottom},
                               {"left", ov.left},
                               {"right", ov.right}});
            }
        }
        return {{"overflowing", out}, {"count", out.size()}, {"topmost_layer", topmost_layer()}};
    });
}

// Home-grid layout editing without Edit Mode's gestures. Spans and positions
// cross the wire in cells, 1.5 included, and are stored in tracks.
nlohmann::json RemoteControlServer::handle_home(const nlohmann::json& params) {
    return execute_on_ui_thread([params]() -> nlohmann::json {
        constexpr int kTracks = helix::GridLayout::TRACKS_PER_CELL;
        auto& config = helix::PanelWidgetManager::instance().get_widget_config("home");
        auto& home = get_global_home_panel();
        const std::string action = params.value("action", "list");

        const auto cells = [](int tracks) {
            return tracks % kTracks == 0 ? nlohmann::json(tracks / kTracks)
                                         : nlohmann::json(static_cast<double>(tracks) / kTracks);
        };
        if (action == "list") {
            nlohmann::json pages = nlohmann::json::array();
            for (size_t p = 0; p < config.page_count(); ++p) {
                const auto grid = home.page_grid(static_cast<int>(p));
                nlohmann::json widgets = nlohmann::json::array();
                for (const auto& e : config.page_entries(p)) {
                    if (!e.is_placed()) {
                        continue;
                    }
                    widgets.push_back({{"id", e.id},
                                       {"col", cells(e.col)},
                                       {"row", cells(e.row)},
                                       {"w", cells(e.colspan)},
                                       {"h", cells(e.rowspan)}});
                }
                pages.push_back({{"page", p},
                                 {"cols", cells(grid.cols)},
                                 {"rows", cells(grid.rows)},
                                 {"widgets", widgets}});
            }
            return {{"pages", pages}};
        }

        if (get_runtime_config()->crash_loop_safe_mode) {
            throw std::invalid_argument("Layout changes are off in crash-loop safe mode");
        }
        const std::string id = params.value("id", "");
        if (id.empty()) {
            throw std::invalid_argument("Missing required parameter: id");
        }
        // The entry's page and index, or the page given and -1 for an entry
        // that is not placed anywhere yet.
        int page = -1, index = -1;
        for (size_t p = 0; p < config.page_count() && index < 0; ++p) {
            const auto& entries = config.page_entries(p);
            for (size_t i = 0; i < entries.size(); ++i) {
                if (entries[i].id == id && entries[i].is_placed()) {
                    page = static_cast<int>(p);
                    index = static_cast<int>(i);
                    break;
                }
            }
        }

        if (action == "remove") {
            if (index < 0) {
                throw std::invalid_argument("Not on the home grid: " + id);
            }
            config.remove_from_page(static_cast<size_t>(page), static_cast<size_t>(index));
        } else if (action == "place") {
            const auto* def = helix::find_widget_def(id);
            if (!def) {
                throw std::invalid_argument("No such widget: " + id);
            }
            const auto tracks = [&](const char* key, int fallback) {
                if (!params.contains(key)) {
                    return fallback;
                }
                const double t = params[key].get<double>() * kTracks;
                if (t != static_cast<int>(t)) {
                    throw std::invalid_argument(std::string(key) + " must be a whole or half cell");
                }
                return static_cast<int>(t);
            };
            const auto* cur =
                index >= 0
                    ? &config.page_entries(static_cast<size_t>(page))[static_cast<size_t>(index)]
                    : nullptr;
            const nlohmann::json* page_field = json_util::find_member(params, "page");
            page = page_field ? page_field->get<int>() : std::max(page, 0);
            if (page < 0 || page >= static_cast<int>(config.page_count())) {
                throw std::invalid_argument("No page " + std::to_string(page));
            }
            const int col = tracks("col", cur ? cur->col : -1);
            const int row = tracks("row", cur ? cur->row : -1);
            const int colspan = tracks("w", cur ? cur->colspan : def->colspan);
            const int rowspan = tracks("h", cur ? cur->rowspan : def->rowspan);
            if (col < 0 || row < 0) {
                throw std::invalid_argument(id + " is not placed: give col and row");
            }
            helix::GridLayout occupancy(helix::widget_size::current_breakpoint(),
                                        home.page_grid(page));
            for (const auto& e : config.page_entries(static_cast<size_t>(page))) {
                if (e.is_placed() && e.id != id) {
                    occupancy.place({e.id, e.col, e.row, e.colspan, e.rowspan});
                }
            }
            const std::string why =
                helix::placement_refusal(*def, occupancy, col, row, colspan, rowspan);
            if (!why.empty()) {
                throw std::invalid_argument(why);
            }
            config.place_entry(id, static_cast<size_t>(page), col, row, colspan, rowspan);
        } else {
            throw std::invalid_argument("Unknown home action: " + action);
        }
        config.save();
        helix::PanelWidgetManager::instance().notify_config_changed("home");
        return {{"action", action}, {"id", id}, {"page", page}};
    });
}

// `cd <target>` needs the absolute locator of wherever it landed, so the client
// can hold it as a working directory. Read-only — unlike the old `cd`, which
// reached its destination by clicking.
nlohmann::json RemoteControlServer::handle_resolve(const nlohmann::json& params) {
    if (!params.contains("name") && !params.contains("path")) {
        throw std::invalid_argument("Missing required parameter: name or path");
    }

    return execute_on_ui_thread([params]() -> nlohmann::json {
        lv_obj_t* obj = resolve_widget(params);
        if (!obj) {
            throw std::invalid_argument("Widget not found: " + target_label(params));
        }
        return {{"path", path_of(obj)},
                {"name", resolved_name(obj)},
                {"children", lv_obj_get_child_count(obj)},
                {"active_screen", active_screen_label()}};
    });
}

nlohmann::json RemoteControlServer::handle_focus(const nlohmann::json& params) {
    if (!params.contains("name") && !params.contains("path")) {
        throw std::invalid_argument("Missing required parameter: name or path");
    }

    wake_and_await_screen();
    return execute_on_ui_thread([params]() -> nlohmann::json {
        wake_display();
        lv_obj_t* obj = resolve_widget(params);
        if (!obj) {
            throw std::invalid_argument("Widget not found: " + target_label(params));
        }

        // Focus through the group rather than by sending LV_EVENT_FOCUSED directly,
        // so the production path runs: the group defocuses whatever held focus, and
        // KeyboardManager's LV_EVENT_FOCUSED handler raises the on-screen keyboard
        // for a registered textarea. A synthesized CLICKED never triggers any of it,
        // which is why `ctl click <textarea>` leaves the keyboard hidden.
        lv_group_t* group = lv_obj_get_group(obj);
        if (!group) {
            throw std::invalid_argument("Widget is not in an input group (not focusable): " +
                                        target_label(params));
        }
        lv_group_focus_obj(obj);

        return {{"focused", target_label(params)},
                {"keyboard_visible", KeyboardManager::instance().is_visible()},
                {"active_screen", active_screen_label()}};
    });
}

namespace {

// Read text out of whichever widget type carries it. Returns false when the
// widget has no text concept at all — distinct from having empty text, which
// is why this can't just return an empty string for both cases.
bool read_widget_text(lv_obj_t* o, std::string& out, std::string& source) {
    if (lv_obj_check_type(o, &lv_label_class)) {
        const char* t = lv_label_get_text(o);
        out = t ? t : "";
        source = "label";
        return true;
    }
    if (lv_obj_check_type(o, &lv_textarea_class)) {
        const char* t = lv_textarea_get_text(o);
        out = t ? t : "";
        source = "textarea";
        return true;
    }
    if (lv_obj_check_type(o, &lv_dropdown_class)) {
        char buf[128];
        lv_dropdown_get_selected_str(o, buf, sizeof(buf));
        out = buf;
        source = "dropdown";
        return true;
    }
    return false;
}

// Depth-first search for the first descendant carrying text. Mirrors how
// resolve_actionable() descends a composite row to its value-control — a
// button (ui_button) carries no text of its own; the text lives on the
// lv_label it creates internally.
lv_obj_t* find_text_descendant(lv_obj_t* root) {
    uint32_t n = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t* child = lv_obj_get_child(root, i);
        std::string ignored_text, ignored_source;
        if (read_widget_text(child, ignored_text, ignored_source)) {
            return child;
        }
        if (lv_obj_t* deeper = find_text_descendant(child)) {
            return deeper;
        }
    }
    return nullptr;
}

} // namespace

namespace {

/// Every label readable on the current screen, in reading order, one entry and one
/// printable line each.
nlohmann::json dump_visible_labels() {
    nlohmann::json labels = nlohmann::json::array();
    nlohmann::json lines = nlohmann::json::array();
    // An open dialog's backdrop covers everything behind it: only the dialog reads.
    ModalStack& modals = ModalStack::instance();
    lv_obj_t* dialog = modals.top_dialog();
    if (dialog) {
        lines.push_back("(dialog " + modals.component_name_for(dialog) +
                        "; the screen behind it is covered)");
    }
    for (lv_obj_t* label : helix::visible_labels_in_reading_order(dialog)) {
        lv_area_t box;
        lv_obj_get_coords(label, &box);
        char name[128];
        lv_obj_get_name_resolved(label, name, sizeof(name));
        const std::string text = lv_label_get_text(label);
        const std::string path = path_of(label);
        labels.push_back(
            {{"text", text}, {"name", name}, {"path", path}, {"x", box.x1}, {"y", box.y1}});
        lines.push_back("y=" + std::to_string(box.y1) + " x=" + std::to_string(box.x1) + "  \"" +
                        text + "\"  " + name + "  " + path);
    }
    nlohmann::json result = {{"labels", labels}, {"count", labels.size()}, {"lines", lines}};
    if (dialog) {
        result["dialog"] = modals.component_name_for(dialog);
    }
    return result;
}

} // namespace

nlohmann::json RemoteControlServer::handle_text(const nlohmann::json& params) {
    if (!params.contains("name") && !params.contains("path")) {
        return execute_on_ui_thread([]() -> nlohmann::json { return dump_visible_labels(); });
    }

    return execute_on_ui_thread([params]() -> nlohmann::json {
        lv_obj_t* widget = resolve_widget(params);
        if (!widget) {
            throw std::invalid_argument("Widget not found: " + target_label(params));
        }
        std::string value, source;
        lv_obj_t* holder = widget;
        if (!read_widget_text(holder, value, source)) {
            holder = find_text_descendant(widget);
            if (!holder || !read_widget_text(holder, value, source)) {
                throw std::invalid_argument("Widget has no text: " + target_label(params));
            }
        }
        return {{"text", value}, {"path", path_of(holder)}, {"source", source}};
    });
}

nlohmann::json RemoteControlServer::handle_set_text(const nlohmann::json& params) {
    if (!params.contains("name") && !params.contains("path")) {
        throw std::invalid_argument("Missing required parameter: name or path");
    }
    const std::string text = required_string(params, "text");

    return execute_on_ui_thread([params, text]() -> nlohmann::json {
        lv_obj_t* widget = resolve_widget(params);
        if (!widget) {
            throw std::invalid_argument("Widget not found: " + target_label(params));
        }
        // Resolve the same way `text` reads it: the named widget is often a
        // wrapper whose label is a descendant.
        lv_obj_t* holder = widget;
        std::string existing, source;
        if (!read_widget_text(holder, existing, source)) {
            holder = find_text_descendant(widget);
            if (!holder || !read_widget_text(holder, existing, source)) {
                throw std::invalid_argument("Widget has no text: " + target_label(params));
            }
        }
        if (!lv_obj_check_type(holder, &lv_label_class)) {
            throw std::invalid_argument("Not a label, cannot set text: " + target_label(params));
        }
        // Writes straight to the label. A label driven by bind_text is restored
        // the next time its subject changes — set the subject instead when one
        // exists. This exists for text the app sets imperatively, which is
        // otherwise unreachable from a test (e.g. the AMS loading-error message,
        // which comes from a backend field rather than a subject).
        lv_label_set_text(holder, text.c_str());
        return {{"set", text}, {"path", path_of(holder)}};
    });
}

nlohmann::json RemoteControlServer::handle_state(const nlohmann::json& params) {
    if (!params.contains("name") && !params.contains("path")) {
        throw std::invalid_argument("Missing required parameter: name or path");
    }

    return execute_on_ui_thread([params]() -> nlohmann::json {
        lv_obj_t* target = resolve_widget(params);
        const auto name_field = json_util::read_field<std::string>(params, "name");
        if (!target && name_field) {
            // Name lookup skips hidden subtrees so `click <name>` never hits an
            // invisible widget — but "is it hidden?" is a question `state`
            // exists to answer. Retry with hidden matches included (plain
            // names only: a @path already resolves hidden widgets, and a glob
            // is a discovery aid like `ls`, which also filters).
            const std::string& name = *name_field;
            if (!is_glob(name)) {
                std::vector<lv_obj_t*> matches =
                    matches_for_name(name, scope_root(params), /*include_hidden=*/true);
                if (!matches.empty()) {
                    target = topmost_visible(matches);
                }
            }
        }
        if (!target) {
            throw std::invalid_argument("Widget not found: " + target_label(params));
        }
        // Same container-to-control descent as click/set_value: `state <row>`
        // reports on the switch/slider the row wraps, because that is what
        // those commands would act on.
        lv_obj_t* descended = nullptr;
        lv_obj_t* widget = resolve_actionable(target, &descended, nullptr);

        nlohmann::json result;
        nlohmann::json states = nlohmann::json::array();
        const struct {
            lv_state_t bit;
            const char* name;
        } state_table[] = {
            {LV_STATE_CHECKED, "checked"}, {LV_STATE_DISABLED, "disabled"},
            {LV_STATE_FOCUSED, "focused"}, {LV_STATE_FOCUS_KEY, "focus_key"},
            {LV_STATE_PRESSED, "pressed"}, {LV_STATE_HOVERED, "hovered"},
            {LV_STATE_EDITED, "edited"},
        };
        for (const auto& entry : state_table) {
            const bool on = lv_obj_has_state(widget, entry.bit);
            result[entry.name] = on; // flat booleans for jq-friendly assertions
            if (on) {
                states.push_back(entry.name);
            }
        }
        result["states"] = states; // and the set form for human eyes in the REPL

        result["path"] = path_of(widget);
        if (descended) {
            result["descended_to"] = path_of(descended);
        }
        // Flags answer "why won't it show up / respond": a HIDDEN widget is
        // still resolvable by name (only `ls` filters hidden subtrees), so
        // bind_flag_if contracts are assertable here.
        auto flags_of = [](lv_obj_t* w) {
            return nlohmann::json{
                {"hidden", lv_obj_is_hidden(w)},
                {"clickable", lv_obj_is_clickable(w)},
                {"scrollable", lv_obj_is_scrollable(w)},
            };
        };
        result["flags"] = flags_of(widget);
        if (descended) {
            // What you named vs what was driven can differ in visibility: a
            // row hides itself while its inner switch carries no flag of its
            // own, so `flags` alone would call a hidden row's control visible.
            result["target"] = {{"path", path_of(target)}, {"flags", flags_of(target)}};
        }
        return result;
    });
}

nlohmann::json RemoteControlServer::apply_pointer_state(int32_t x, int32_t y, bool pressed,
                                                        const char* what) {
    uint64_t baseline = 0;

    nlohmann::json result = execute_on_ui_thread([&baseline, x, y, pressed]() -> nlohmann::json {
        wake_display();
        auto& pointer = helix::remote::RemotePointer::instance();
        if (!pointer.ensure_created()) {
            throw std::runtime_error("No display available for the synthetic pointer");
        }
        baseline = pointer.read_count();
        pointer.set_logical_state(x, y, pressed);
        return {{"x", x}, {"y", y}, {"pressed", pressed}};
    });

    // Indevs are sampled on a timer, so the state above is not visible to LVGL yet.
    auto& pointer = helix::remote::RemotePointer::instance();
    switch (pointer.wait_for_samples(baseline, std::chrono::seconds(2),
                                     [this] { return running_.load(); })) {
    case helix::remote::RemotePointer::WaitResult::Sampled:
        result["what"] = what;
        result["reads"] = pointer.read_count();
        return result;
    case helix::remote::RemotePointer::WaitResult::Stopped:
        throw std::runtime_error("remote server shutting down");
    case helix::remote::RemotePointer::WaitResult::TimedOut:
        break;
    }
    throw std::runtime_error("Timed out waiting for the synthetic pointer to be sampled");
}

nlohmann::json RemoteControlServer::handle_pointer_press(const nlohmann::json& params) {
    const auto [x, y] = required_point(params);
    return apply_pointer_state(x, y, true, "press");
}

nlohmann::json RemoteControlServer::handle_pointer_move(const nlohmann::json& params) {
    const auto [x, y] = required_point(params);
    // Keeps the current button state, so this is a drag while pressed and a hover
    // while released.
    return apply_pointer_state(x, y, helix::remote::RemotePointer::instance().pressed(), "move");
}

nlohmann::json RemoteControlServer::handle_pointer_release(const nlohmann::json& params) {
    auto& pointer = helix::remote::RemotePointer::instance();
    // Release where the pointer already is unless told otherwise — the common case
    // is lifting after a drag, and repeating the coordinates is noise.
    const nlohmann::json* x_field = json_util::find_member(params, "x");
    const nlohmann::json* y_field = json_util::find_member(params, "y");
    const int32_t x = x_field ? x_field->get<int32_t>() : pointer.x();
    const int32_t y = y_field ? y_field->get<int32_t>() : pointer.y();
    return apply_pointer_state(x, y, false, "release");
}

nlohmann::json RemoteControlServer::handle_pointer_tap(const nlohmann::json& params) {
    const auto [x, y] = required_point(params);
    apply_pointer_state(x, y, true, "tap");
    return apply_pointer_state(x, y, false, "tap");
}

namespace {

/// The LVGL key a `ctl key` name stands for: a TV remote's buttons and a keyboard's.
std::optional<uint32_t> key_code_for(const std::string& name) {
    static const std::pair<const char*, uint32_t> kKeys[] = {
        {"up", LV_KEY_UP},       {"down", LV_KEY_DOWN},      {"left", LV_KEY_LEFT},
        {"right", LV_KEY_RIGHT}, {"ok", LV_KEY_ENTER},       {"enter", LV_KEY_ENTER},
        {"back", LV_KEY_ESC},    {"esc", LV_KEY_ESC},        {"backspace", LV_KEY_BACKSPACE},
        {"tab", LV_KEY_NEXT},    {"shift-tab", LV_KEY_PREV},
    };
    for (const auto& [n, code] : kKeys) {
        if (name == n) {
            return code;
        }
    }
    return std::nullopt;
}

/// A keypad for `ctl key`, read on demand like SDL's keyboard: one press and one
/// release per key, through KeyNavigator as a real remote's keys go.
class RemoteKeypad {
  public:
    static RemoteKeypad& instance() {
        static RemoteKeypad keypad;
        return keypad;
    }

    /// UI thread only.
    bool press(uint32_t key) {
        if (indev_ == nullptr) {
            if (lv_display_get_default() == nullptr) {
                return false;
            }
            indev_ = lv_indev_create();
            lv_indev_set_type(indev_, LV_INDEV_TYPE_KEYPAD);
            lv_indev_set_mode(indev_, LV_INDEV_MODE_EVENT);
            lv_indev_set_read_cb(indev_, &RemoteKeypad::read_cb);
            helix::ui::KeyNavigator::instance().attach(indev_);
            lv_indev_add_event_cb(
                indev_, [](lv_event_t*) { instance().indev_ = nullptr; }, LV_EVENT_DELETE, nullptr);
        }
        lv_indev_set_group(indev_, lv_group_get_default());
        for (bool pressed : {true, false}) {
            key_ = key;
            pressed_ = pressed;
            lv_indev_read(indev_);
        }
        return true;
    }

  private:
    static void read_cb(lv_indev_t* /*indev*/, lv_indev_data_t* data) {
        data->key = instance().key_;
        data->state = instance().pressed_ ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    }

    lv_indev_t* indev_ = nullptr;
    uint32_t key_ = 0;
    bool pressed_ = false;
};

} // namespace

nlohmann::json RemoteControlServer::handle_key(const nlohmann::json& params) {
    const nlohmann::json* keys = json_util::find_member(params, "keys");
    if (keys == nullptr || !keys->is_array() || keys->empty()) {
        throw std::invalid_argument("Missing required parameter: keys");
    }
    constexpr size_t kMaxKeys = 64;
    if (keys->size() > kMaxKeys) {
        throw std::invalid_argument("At most " + std::to_string(kMaxKeys) + " keys per request");
    }
    std::vector<uint32_t> codes;
    for (const auto& k : *keys) {
        const std::string name = k.is_string() ? k.get<std::string>() : std::string();
        const std::optional<uint32_t> code = key_code_for(name);
        if (!code) {
            throw std::invalid_argument("Unknown key '" + name +
                                        "' (up, down, left, right, ok, back, backspace, tab, "
                                        "shift-tab)");
        }
        codes.push_back(*code);
    }
    return execute_on_ui_thread([codes, names = *keys]() -> nlohmann::json {
        nlohmann::json closed = nlohmann::json::array();
        for (uint32_t code : codes) {
            // Back goes to an open modal before any focused control, as it does for a
            // user: a dialog is on top whichever widget behind it holds the focus.
            if (code == LV_KEY_ESC) {
                if (std::optional<std::string> modal = dismiss_top_modal()) {
                    closed.push_back("modal:" + *modal);
                    continue;
                }
            }
            // Key navigation acts on the default group; without one no key reaches anything.
            if (lv_group_get_default() == nullptr) {
                throw std::runtime_error("No keypad group: key navigation is not set up");
            }
            if (!RemoteKeypad::instance().press(code)) {
                throw std::runtime_error("No display available for the synthetic keypad");
            }
        }
        lv_group_t* group = lv_group_get_default();
        lv_obj_t* focused = group ? lv_group_get_focused(group) : nullptr;
        nlohmann::json result = {
            {"keys", names},
            {"focused", focused ? nlohmann::json(path_of(focused)) : nlohmann::json()},
            {"editing", group != nullptr && lv_group_get_editing(group)}};
        if (!closed.empty()) {
            result["closed"] = closed;
        }
        return result;
    });
}

nlohmann::json RemoteControlServer::handle_pointer_long_press(const nlohmann::json& params) {
    const auto [x, y] = required_point(params);

    // Default the hold to comfortably past LVGL's own threshold rather than
    // hardcoding a duration here: the threshold is a user setting (Touch & Input)
    // and a hold tuned to the default would silently stop being a long press if
    // someone raised it.
    const nlohmann::json* hold_field = json_util::find_member(params, "hold_ms");
    int32_t hold_ms = hold_field ? hold_field->get<int32_t>() : 0;
    if (hold_ms <= 0) {
        hold_ms = helix::remote::pointer_long_press_hold_ms(
            helix::InputSettingsManager::instance().get_long_press_time());
    }

    nlohmann::json result = apply_pointer_state(x, y, true, "long_press");

    // Hold without touching the pointer. The press is already latched in
    // RemotePointer and LVGL keeps sampling it on its own timer, so the gesture
    // accumulates here exactly as it does under a resting finger, the same as
    // it does between a shell's press and release. This request holds for a
    // time derived from the configured long-press time and always ends in its
    // own release.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(hold_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!running_.load()) {
            throw std::runtime_error("remote server shutting down");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    nlohmann::json release = apply_pointer_state(x, y, false, "long_press");
    result["held_ms"] = hold_ms;
    result["reads"] = release["reads"];
    return result;
}

nlohmann::json RemoteControlServer::handle_scroll(const nlohmann::json& params) {
    if (!params.contains("name") && !params.contains("path")) {
        throw std::invalid_argument("Missing required parameter: name or path");
    }
    bool has_delta = params.contains("dx") || params.contains("dy");
    int dx = params.value("dx", 0);
    int dy = params.value("dy", 0);

    wake_and_await_screen();
    return execute_on_ui_thread([params, has_delta, dx, dy]() -> nlohmann::json {
        wake_display();
        lv_obj_t* obj = resolve_widget(params);
        if (!obj) {
            throw std::invalid_argument("Widget not found: " + target_label(params));
        }
        if (has_delta) {
            // Scroll the container's content by the requested delta.
            lv_obj_scroll_by(obj, dx, dy, LV_ANIM_OFF);
            return {{"scrolled", target_label(params)}, {"dx", dx}, {"dy", dy}};
        }
        if (lv_obj_t* clipper = helix::scroll_into_view(obj)) {
            const bool inactive_screen = lv_obj_get_parent(clipper) == nullptr &&
                                         clipper != lv_screen_active() &&
                                         clipper != lv_layer_top() && clipper != lv_layer_sys();
            const char* why = helix::ui::hidden_ancestor(obj) == clipper ? "hidden by "
                              : inactive_screen                          ? "on inactive screen "
                                                                         : "clipped by ";
            throw std::runtime_error("Widget '" + target_label(params) +
                                     "' is still out of view: " + why + helix::path_of(clipper));
        }
        return {{"scrolled_into_view", target_label(params)}};
    });
}

/**
 * Render a raw style size coord as the value the XML author wrote.
 *
 * LVGL packs LV_SIZE_CONTENT and percentages into the coord, so a bare integer
 * print turns "content" into a sentinel like 2001 and "50%" into 2049. Reporting
 * the authored form is what makes a collapsed widget diagnosable: a declared
 * "content" or "50%" sitting next to a computed 0 localises the layout fault.
 */
static std::string describe_style_size(int32_t v) {
    if (v == LV_SIZE_CONTENT) {
        return "content";
    }
    if (LV_COORD_IS_PCT(v)) {
        return std::to_string(LV_COORD_GET_PCT(v)) + "%";
    }
    return std::to_string(v);
}

/** Collect one widget's geometry, then recurse `depth` more levels. */
static void geom_walk(lv_obj_t* obj, const std::string& path, int depth, nlohmann::json& out) {
    lv_obj_update_layout(obj);

    nlohmann::json e;
    e["path"] = path;
    e["name"] = resolved_name(obj);
    // Coordinates are relative to the parent; absolute screen coords come from the
    // object's own area, which is what a screenshot measurement compares against.
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    e["x"] = area.x1;
    e["y"] = area.y1;
    e["w"] = lv_obj_get_width(obj);
    e["h"] = lv_obj_get_height(obj);
    e["content_w"] = lv_obj_get_content_width(obj);
    e["content_h"] = lv_obj_get_content_height(obj);
    // Declared vs computed is the whole point of this command.
    e["req_w"] = describe_style_size(lv_obj_get_style_width(obj, LV_PART_MAIN));
    e["req_h"] = describe_style_size(lv_obj_get_style_height(obj, LV_PART_MAIN));
    e["flex_grow"] = lv_obj_get_style_flex_grow(obj, LV_PART_MAIN);
    e["hidden"] = lv_obj_is_hidden(obj);
    e["scrollable"] = lv_obj_is_scrollable(obj);
    e["scroll"] = {{"top", lv_obj_get_scroll_top(obj)},
                   {"bottom", lv_obj_get_scroll_bottom(obj)},
                   {"left", lv_obj_get_scroll_left(obj)},
                   {"right", lv_obj_get_scroll_right(obj)}};
    out.push_back(e);

    if (depth <= 0) {
        return;
    }
    uint32_t count = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < count; i++) {
        lv_obj_t* child = lv_obj_get_child(obj, i);
        geom_walk(child, path + "/" + path_segment_for(child), depth - 1, out);
    }
}

nlohmann::json RemoteControlServer::handle_geom(const nlohmann::json& params) {
    if (!params.contains("name") && !params.contains("path")) {
        throw std::invalid_argument("Missing required parameter: name or path");
    }
    int depth = params.value("depth", 0);

    return execute_on_ui_thread([params, depth]() -> nlohmann::json {
        std::vector<lv_obj_t*> name_matches;
        lv_obj_t* obj = resolve_widget(params, &name_matches);
        if (!obj) {
            throw std::invalid_argument("Widget not found: " + target_label(params));
        }
        nlohmann::json widgets = nlohmann::json::array();
        geom_walk(obj, path_of(obj), depth, widgets);
        // Each entry's "hidden" is that widget's own flag; "hidden_by" names the
        // ancestor that keeps the measured widget off screen when there is one.
        nlohmann::json result = {{"widgets", widgets}, {"resolved_path", path_of(obj)}};
        if (lv_obj_t* hider = helix::ui::hidden_ancestor(lv_obj_get_parent(obj))) {
            result["hidden_by"] = path_of(hider);
        }
        add_name_matches(result, name_matches);
        return result;
    });
}

nlohmann::json RemoteControlServer::handle_get_const(const nlohmann::json& params) {
    // Resolution order mirrors the XML engine: a named scope first, then the
    // implicit "globals" fallback that unqualified #consts resolve against.
    std::string scope_name = params.value("scope", "globals");
    bool want_all = !params.contains("name");
    std::string const_name = params.value("name", "");

    return execute_on_ui_thread([scope_name, const_name, want_all]() -> nlohmann::json {
        lv_xml_component_scope_t* scope = lv_xml_component_get_scope(scope_name.c_str());
        if (!scope) {
            throw std::invalid_argument("No such component scope: " + scope_name);
        }
        if (!want_all) {
            const char* value = lv_xml_get_const_silent(scope, const_name.c_str());
            if (!value) {
                // Unqualified consts fall back to globals, so mirror that here
                // rather than reporting a miss the renderer would have resolved.
                lv_xml_component_scope_t* g = lv_xml_component_get_scope("globals");
                if (g && g != scope) {
                    value = lv_xml_get_const_silent(g, const_name.c_str());
                }
                if (value) {
                    return {{"scope", "globals"}, {"name", const_name}, {"value", value}};
                }
                throw std::invalid_argument("No const '" + const_name + "' in scope " + scope_name);
            }
            return {{"scope", scope_name}, {"name", const_name}, {"value", value}};
        }
        nlohmann::json consts = nlohmann::json::object();
        // LV_LL_READ is a C macro that relies on implicit void* conversion — expand it
        // manually for C++ so the element pointer can be cast explicitly.
        for (void* node = lv_ll_get_head(&scope->const_ll); node != nullptr;
             node = lv_ll_get_next(&scope->const_ll, node)) {
            auto* c = static_cast<lv_xml_const_t*>(node);
            consts[c->name] = c->value;
        }
        return {{"scope", scope_name}, {"consts", consts}};
    });
}

nlohmann::json RemoteControlServer::handle_wake(const nlohmann::json& /*params*/) {
    wake_and_await_screen();
    return execute_on_ui_thread([]() -> nlohmann::json {
        wake_display();
        return {{"awake", true}};
    });
}

// Starts a saver by its stable name the way the settings Test Screensaver button does, so a
// saver too heavy for the board runs its fallback, named in "runs". No wake: a wake dismisses
// the saver. A saver already up is left running and reported, as the button would leave it.
nlohmann::json RemoteControlServer::handle_preview_screensaver(const nlohmann::json& params) {
    const std::string name = required_string(params, "name");
    const std::optional<ScreensaverType> type = helix::ui::screensaver_from_name(name);
    if (!type || *type == ScreensaverType::OFF) {
        throw std::invalid_argument("Unknown screensaver: " + name);
    }
#if HELIX_ENABLE_SCREENSAVER
    return execute_on_ui_thread([type, name]() -> nlohmann::json {
        DisplayManager* dm = DisplayManager::instance();
        if (!dm) {
            throw std::runtime_error("DisplayManager not available");
        }
        ScreensaverManager& savers = ScreensaverManager::instance();
        if (savers.is_active()) {
            return {{"requested", name},
                    {"started", false},
                    {"reason", "a screensaver is already running"}};
        }
        dm->preview_screensaver(static_cast<int>(*type));
        return {{"requested", name},
                {"runs", helix::ui::screensaver_name(savers.running_type())},
                {"started", savers.is_active()}};
    });
#else
    throw std::runtime_error("This build has no screensavers");
#endif
}

nlohmann::json RemoteControlServer::handle_scenario(const nlohmann::json& params) {
    std::string scenario_name = required_string(params, "name");
    const auto* scenario = find_scenario(scenario_name);
    if (!scenario) {
        throw std::invalid_argument("Unknown scenario: " + scenario_name);
    }

    auto apply_fn = scenario->apply;
    return execute_on_ui_thread([apply_fn, scenario_name]() -> nlohmann::json {
        apply_fn();
        return {{"applied", scenario_name}};
    });
}

nlohmann::json RemoteControlServer::handle_list_scenarios(const nlohmann::json& /*params*/) {
    const auto& scenarios = get_mock_scenarios();

    nlohmann::json result = nlohmann::json::array();
    for (const auto& s : scenarios) {
        result.push_back({{"name", s.name}, {"description", s.description}});
    }

    return {{"scenarios", result}, {"count", scenarios.size()}};
}

} // namespace helix
