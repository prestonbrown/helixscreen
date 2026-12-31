// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_response_routing.h"

#include "ui_component_keypad.h"
#include "ui_toast_manager.h"

#include "action_prompt_manager.h"
#include "action_prompt_modal.h"
#include "ams_error_bridge.h"
#include "ams_state.h"
#include "app_globals.h"
#include "bundle_console_command.h"
#include "core/update_queue.h"
#include "display_wake_request.h"
#include "event_journal_recorder.h"
#include "filament_insert_watcher.h"
#include "gcode_error_router.h"
#include "gcode_narration_router.h"
#include "gcode_response_lines.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "lan_client_auth_router.h"
#include "macro_manager.h"
#include "moonraker_error.h"
#include "printer_discovery.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "recovery_modal_presenter.h"
#include "sliced_signal_names.h"

#include <spdlog/spdlog.h>

namespace helix {

GcodeResponseRouting::GcodeResponseRouting() = default;
GcodeResponseRouting::~GcodeResponseRouting() = default;

namespace {

void send_prompt_gcode(IMoonrakerAPI* api, const std::string& gcode) {
    spdlog::info("[ActionPrompt] Sending gcode: {}", gcode);
    // Action-prompt buttons run firmware macros (IFS load/unload, color
    // changes, tool changes) that routinely exceed the 60s default
    // request timeout: heat + cut + multi-stage feed/retract/purge can
    // take minutes. The macro timeout keeps a slow-but-progressing
    // operation from being reported as failed or stalled.
    api->execute_gcode(
        gcode, []() { spdlog::debug("[ActionPrompt] Gcode executed successfully"); },
        [gcode](const MoonrakerError& err) {
            spdlog::error("[ActionPrompt] Gcode execution failed: {}", err.message);
            // The modal already closed on the button press, and this
            // error_cb marks the call caller-handled so the `!!`
            // GcodeError toast is suppressed for the same failure.
            // Without this the user sees nothing at all.
            // The reply arrives on the WebSocket thread; the toast is main-thread only.
            ui::run_on_main("ActionPrompt::gcode_failure", [err]() {
                ui::report_action_prompt_gcode_failure(err.localized_message());
            });
        },
        IMoonrakerAPI::kMacroTimeoutMs);
}

} // namespace

void GcodeResponseRouting::answer_prompt(IMoonrakerAPI* api, const std::string& gcode) {
    if (!prompt_number_slot(gcode)) {
        send_prompt_gcode(api, gcode);
        return;
    }
    m_asking_number = true;
    // After the tapped prompt has closed: its panel form would take the keypad down with it.
    m_prompt_lifetime.defer("ActionPrompt::ask_number",
                            [this, api, gcode] { ask_prompt_number(api, gcode); });
}

void GcodeResponseRouting::ask_prompt_number(IMoonrakerAPI* api, const std::string& gcode) {
    std::string title = m_shown_prompt.title;
    for (const PromptButton& button : m_shown_prompt.buttons) {
        if (button.gcode == gcode) {
            title = button.label;
        }
    }
    ui_keypad_config_t config{};
    config.min_value = 0.0f;
    config.max_value = 99999.0f;
    config.allow_decimal = true;
    config.title_label = title.c_str();
    config.unit_label = "";
    config.on_confirm = [this, api, gcode, token = m_prompt_lifetime.token()](float value) {
        if (!token.expired()) {
            m_asking_number = false;
            m_action_prompt_manager->closed_on_screen(PromptCloseKind::ButtonWithGcode);
            send_prompt_gcode(api, fill_prompt_number(gcode, value));
        }
    };
    config.on_cancel = [this, token = m_prompt_lifetime.token()] {
        if (!token.expired()) {
            m_prompt_lifetime.defer("ActionPrompt::back_from_number", [this] {
                m_asking_number = false;
                const PromptData again = m_shown_prompt;
                m_action_prompt_modal->show_prompt(lv_screen_active(), again);
            });
        }
    };
    ui_keypad_show(&config);
}

void GcodeResponseRouting::drop_prompt_number() {
    if (!m_asking_number) {
        return;
    }
    m_asking_number = false;
    m_prompt_lifetime.invalidate();
    ui_keypad_hide();
}

void GcodeResponseRouting::attach(IMoonrakerClient* client, IMoonrakerAPI* api) {
    // Create ActionPromptManager and register global instance for cross-TU access
    m_action_prompt_manager = std::make_unique<ActionPromptManager>();
    ActionPromptManager::set_instance(m_action_prompt_manager.get());

    m_action_prompt_modal = std::make_unique<ui::ActionPromptModal>();

    if (api) {
        m_action_prompt_modal->set_gcode_callback(
            [this, api](const std::string& gcode) { answer_prompt(api, gcode); });
    }

    // The prompt closed on this screen. The manager decides what that means for
    // the prompt and whether Klipper is told, the way Mainsail tells it.
    m_action_prompt_modal->set_dismiss_callback([this, api](PromptCloseKind kind) {
        if (m_asking_number) {
            return; // the prompt gave way to its keypad
        }
        if (!m_action_prompt_manager || !m_action_prompt_manager->closed_on_screen(kind) || !api) {
            return;
        }
        spdlog::info("[ActionPrompt] Closed on screen, sending prompt_end");
        api->execute_gcode(
            ActionPromptManager::kPromptEndGcode, nullptr,
            [](const MoonrakerError& err) {
                spdlog::warn("[ActionPrompt] prompt_end failed: {}", err.message);
            },
            0, false, nullptr, /*caller_surfaces_errors=*/false);
    });

    // The manager runs on the main thread, so the prompt follows it in lock-step.
    m_action_prompt_manager->set_on_show([this](const PromptData& data) {
        drop_prompt_number();
        // The fault dialog on screen already reports what this prompt repeats.
        // Closed here and not on the printer, like a sweep: the firmware still
        // holds it for its other clients. Nothing reads data after the close.
        if (m_recovery_presenter && m_recovery_presenter->stands_in_for_prompt(data.title)) {
            spdlog::info("[ActionPrompt] Not showing '{}': the fault dialog reports it",
                         data.title);
            m_action_prompt_manager->closed_on_screen(PromptCloseKind::External);
            return;
        }
        spdlog::info("[ActionPrompt] Showing prompt: {}", data.title);
        lv_obj_t* screen = lv_screen_active();
        if (m_action_prompt_modal && screen) {
            m_shown_prompt = data;
            m_action_prompt_modal->show_prompt(screen, data);
        }
        // A macro waiting on an answer must not wait behind a dark panel.
        helix::request_display_wake();
    });

    m_action_prompt_manager->set_on_close([this]() {
        spdlog::info("[ActionPrompt] Closing prompt");
        drop_prompt_number();
        if (m_action_prompt_modal) {
            m_action_prompt_modal->close_prompt();
        }
    });

    m_action_prompt_manager->set_on_notify([](const std::string& message) {
        spdlog::info("[ActionPrompt] Notification: {}", message);
        ToastManager::instance().show(ToastSeverity::INFO, message.c_str(), 5000);
    });

    // Lines arrive on the WebSocket thread (and from mock AMS backends, e.g. the
    // calibration wizard); the sink hops them to the main thread.
    auto feed_line = m_action_prompt_manager->make_line_sink();
    AmsState::instance().set_gcode_response_callback(feed_line);

    // Every line of G-code console output arrives through notify_gcode_response
    client->register_method_callback(
        "notify_gcode_response", "action_prompt_manager",
        [feed_line](const nlohmann::json& msg) { for_each_gcode_response_line(msg, feed_line); });

    // Recovery modal presenter: source-agnostic owner of the CRITICAL recovery
    // modal (AFC jam, CFS key840, etc.). Created before GcodeErrorRouter so the
    // presenter outlives the router if both are reset in the wrong order.
    // Rebuilt with each printer scope; the modal does not outlive it.
    m_recovery_presenter = std::make_unique<ui::RecoveryModalPresenter>(api);

    // Klipper `!!` / `Error:` lines flow through GcodeErrorRouter, which
    // also replays the most recent gcode_store error when the WS (re)connects
    // (catches errors that fired while HelixScreen was offline). Its dtor
    // unregisters callbacks, so it must die before the MoonrakerClient.
    m_gcode_error_router = std::make_unique<GcodeErrorRouter>(api, client, *m_recovery_presenter);

    // Narration router: maps `//` toolchange narration to the active AMS
    // backend's step model and drives the toolchange_step subject. Separate
    // handler key from the error router; ignores `!!` / `Error:` lines.
    m_gcode_narration_router = std::make_unique<GcodeNarrationRouter>(api, client);

    // Firmware-brokered LAN pairing: on machines whose firmware asks the
    // printer's own screen to approve a slicer or phone app before letting it
    // in, HelixScreen is that screen. Inert on firmwares that never send one;
    // the notification is its own capability probe.
    m_lan_client_auth_router = std::make_unique<LanClientAuthRouter>(client);

    // AMS error bridge: observes AmsState's action subject and surfaces
    // AmsAction::ERROR from STATUS-driven backends (IFS, QIDI, etc.) via the
    // recovery modal. Complements GcodeErrorRouter which handles `!!` lines.
    m_ams_error_bridge = std::make_unique<AmsErrorBridge>(*m_recovery_presenter);
    m_ams_error_bridge->start();

    m_filament_insert_watcher = std::make_unique<FilamentInsertWatcher>(api);
    m_filament_insert_watcher->start();

    m_event_journal_recorder = std::make_unique<EventJournalRecorder>(client);

    m_bundle_console_command = std::make_unique<BundleConsoleCommand>(client);

    // A sliced file calling a visible signal name the printer no longer defines:
    // the names a print called are recorded when it ends, and the user hears
    // why once. The update is pointed at only when the macros row offers it.
    m_sliced_signal_watcher =
        std::make_unique<SlicedSignalWatcher>(client, [](const std::vector<std::string>& visible) {
            auto& state = get_printer_state();
            const MacroInstallStatus status = MacroManager::evaluate_status(state.get_discovery());
            state.plugin_status_state().set_helix_macros_base_status(status);
            const std::string text = signal_macros::sliced_signal_notice(
                visible, status == MacroInstallStatus::OUTDATED);
            ToastManager::instance().show(ToastSeverity::WARNING, text.c_str(), 8000);
        });
    m_sliced_signal_watcher->set_print_probes(
        {[] {
             const auto& scan = get_printer_state().get_discovery().signal_macro_scan();
             return scan ? scan->announcing : std::vector<std::string>{};
         },
         [] {
             constexpr int kFreshPrintSeconds = 60;
             auto& print = get_printer_state().print_state();
             return lv_subject_get_int(print.get_print_elapsed_subject()) <= kFreshPrintSeconds;
         },
         [] {
             auto& print = get_printer_state().print_state();
             return static_cast<PrintOutcome>(lv_subject_get_int(
                        print.get_print_outcome_subject())) == PrintOutcome::COMPLETE;
         },
         [] {
             auto& state = get_printer_state();
             state.plugin_status_state().set_helix_macros_base_status(
                 MacroManager::evaluate_status(state.get_discovery()));
         }});
    m_sliced_signal_watcher->watch_print_active(
        get_printer_state().print_state().get_print_active_subject(),
        get_printer_state().print_state().get_static_subjects_lifetime());

    // Layer tracking fallback: some slicers don't emit SET_PRINT_STATS_INFO, so
    // print_stats.info never updates current_layer. The response lines carry it.
    client->register_method_callback(
        "notify_gcode_response", "layer_tracker", [](const nlohmann::json& msg) {
            // RAW_PRINT_STATE_OK: layer tracking. There are no layers during a
            // preparing window, and admitting one would derive a layer number
            // from the pre-print block's own Z moves.
            auto job_state = get_printer_state().print_state().get_print_job_state();
            if (job_state != PrintJobState::PRINTING && job_state != PrintJobState::PAUSED) {
                return;
            }

            for_each_gcode_response_line(msg, [](const std::string& line) {
                const auto parsed = parse_layer_line(line);
                if (parsed.current >= 0) {
                    spdlog::debug("[LayerTracker] Layer {} from gcode response: {}", parsed.current,
                                  line);
                    get_printer_state().print_state().set_print_layer_current(parsed.current);
                }
                if (parsed.total >= 0) {
                    spdlog::debug("[LayerTracker] Total layers {} from gcode response",
                                  parsed.total);
                    get_printer_state().print_state().set_print_layer_total(parsed.total);
                }
            });
        });

    spdlog::debug("[GcodeResponseRouting] Action prompt system initialized");
}

void GcodeResponseRouting::detach_handlers(IMoonrakerClient* client) {
    if (client) {
        client->unregister_method_callback("notify_gcode_response", "layer_tracker");
        if (m_action_prompt_manager) {
            client->unregister_method_callback("notify_gcode_response", "action_prompt_manager");
        }
    }
    // AmsState outlives the bundle: its mock gcode injection callback would dangle.
    AmsState::instance().set_gcode_response_callback(nullptr);
    m_prompt_lifetime.invalidate();
    m_action_prompt_modal.reset();
    m_action_prompt_manager.reset();
}

void GcodeResponseRouting::release_routers() {
    m_bundle_console_command.reset();
    m_sliced_signal_watcher.reset();
    m_event_journal_recorder.reset();
    m_gcode_narration_router.reset();
    m_lan_client_auth_router.reset();
    m_gcode_error_router.reset();
    m_ams_error_bridge.reset();
    m_filament_insert_watcher.reset();
    m_recovery_presenter.reset();
}

} // namespace helix
