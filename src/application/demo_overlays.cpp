// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file demo_overlays.cpp
 * @brief Demo overlays and modals with representative sample data, for the
 *        remote-control `demo` command.
 */

#include "demo_overlays.h"

#include "ui_ams_loading_error_modal.h"
#include "ui_dialog.h"
#include "ui_error_reporting.h"
#include "ui_guided_device_flow.h"
#include "ui_guided_load_modal.h"
#include "ui_lock_screen.h"
#include "ui_modal.h"
#include "ui_notification.h"
#include "ui_panel_ams_overview.h"
#include "ui_panel_belt_tension.h"
#include "ui_panel_print_status.h"
#include "ui_preflight_check_modal.h"
#include "ui_print_tune_overlay.h"
#include "ui_runout_guidance_modal.h"
#include "ui_runout_other_head_modal.h"
#include "ui_spaghetti_detection_modal.h"
#include "ui_volume_hud.h"
#include "ui_wifi_setup_hint.h"

#include "action_prompt_manager.h"
#include "action_prompt_modal.h"
#include "ams_backend.h"
#include "ams_error.h"
#include "ams_lane_move.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "camera_frame.h"
#include "camera_stream.h"
#include "color_utils.h"
#include "core/data_root_resolver.h"
#include "core/update_queue.h"
#include "demo_prompt_lines.h"
#include "display_numbering.h"
#include "external_print_nozzle_warning.h"
#include "filament_macro_profiles.h"
#include "gcode_response_lines.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "i_moonraker_client.h"
#include "led/ui_led_control_overlay.h"
#include "preflight_validator.h"
#include "print_start_inputs.h"
#include "recovery_fault_modal.h"
#include "runtime_config.h"

#ifdef HELIX_ENABLE_MOCKS
#include "moonraker_client_mock.h"
#endif

#include <spdlog/spdlog.h>

#include <algorithm>
#include <memory>
#include <optional>

#if HELIX_HAS_CAMERA
// Defined in src/ui/panel_widgets/camera_widget.cpp; that directory is not on
// application.cpp's include path, so forward-declare rather than including the
// header (same pattern as ui_settings_hardware.cpp).
namespace helix {
bool open_standalone_camera_fullscreen(lv_obj_t* parent_screen);
}
#endif

using namespace helix;

namespace {
helix::TypeMismatchDemo& type_mismatch_demo() {
    static helix::TypeMismatchDemo demo;
    return demo;
}
} // namespace

void helix::set_type_mismatch_demo(TypeMismatchDemo demo) {
    type_mismatch_demo() = std::move(demo);
}

#ifdef HELIX_ENABLE_REMOTE_CONTROL
namespace helix {

namespace {

/// Feed a prompt's `// action:` lines through the app's ActionPromptManager,
/// the path a printer's response takes.
bool feed_prompt_lines(const std::string& name, const std::vector<std::string>& lines,
                       std::string* error) {
    auto* manager = helix::ActionPromptManager::instance();
    if (manager == nullptr) {
        const std::string reason =
            name + ": no ActionPromptManager is registered (no printer session)";
        spdlog::warn("[Demo] {}", reason);
        if (error != nullptr) {
            *error = reason;
        }
        return false;
    }
    for (const std::string& line : lines) {
        manager->process_line(line);
    }
    return true;
}

#ifdef HELIX_ENABLE_MOCKS
/// The mock's speed from before `demo print-live` raised it; the next demo
/// command puts it back.
std::optional<double>& speed_before_live_print() {
    static std::optional<double> speed;
    return speed;
}

void restore_speed_after_live_print() {
    auto& speed = speed_before_live_print();
    auto* mock = get_moonraker_client_mock();
    if (speed && mock != nullptr) {
        mock->set_simulation_speedup(*speed);
    }
    speed.reset();
}
#endif

} // namespace

// Bring up a demo overlay/modal with representative sample data. These screens
// only appear in response to a real printer event (pre-print check, runout,
// active print) or configured state (lock PIN), so mock-mode navigation can't
// reach them — the remote-control `demo` command uses this to capture them for
// screenshots with the real widget lifecycle. Must run on the UI thread.
bool show_demo_overlay(const std::string& name, std::string* error) {
    lv_obj_t* screen = lv_screen_active();
#ifdef HELIX_ENABLE_MOCKS
    restore_speed_after_live_print();
#endif

    if (name == "preflight-material") {
        // A seated slot with no material set while a calibration that needs
        // it is on: the block, and the one-tap fix from the file's material.
        helix::PreflightResult pf;
        helix::ToolCheck unset;
        unset.tool_index = 0;
        unset.intended_material = "PLA";
        unset.intended_color = 0xF5A623;
        unset.mapped_slot = 1;
        unset.slot_present = true;
        unset.severity = helix::ToolCheck::Severity::UnknownMaterial;
        pf.checks = {unset};
        auto modal = std::make_unique<helix::ui::PreflightCheckModal>();
        modal->set_checks(pf);
        Modal::show_owned(std::move(modal), screen);
        return true;
    }

    if (name == "preflight-check") {
        // Representative pre-print filament check: one matching tool, one color
        // mismatch (advisory), one empty required slot (the blocking case).
        helix::PreflightResult pf;
        helix::ToolCheck ok;
        ok.tool_index = 0;
        ok.intended_material = "PLA";
        ok.intended_color = 0x2E8B57;
        ok.mapped_slot = 0;
        ok.slot_present = true;
        ok.severity = helix::ToolCheck::Severity::Ok;
        helix::ToolCheck color;
        color.tool_index = 1;
        color.intended_material = "PLA";
        color.intended_color = 0xE23B3B;
        color.mapped_slot = 1;
        color.slot_present = true;
        color.color_ok = false;
        color.severity = helix::ToolCheck::Severity::ColorMismatch;
        helix::ToolCheck empty;
        empty.tool_index = 2;
        empty.intended_material = "PETG";
        empty.intended_color = 0xF5A623;
        empty.mapped_slot = -1;
        empty.slot_present = false;
        empty.severity = helix::ToolCheck::Severity::EmptySlot;
        pf.checks = {ok, color, empty};
        auto modal = std::make_unique<helix::ui::PreflightCheckModal>();
        modal->set_checks(pf);
        Modal::show_owned(std::move(modal), screen);
        return true;
    }

    if (name == "color-mismatch") {
        // The SECOND gate on a Print tap, after the pre-flight empty-slot block:
        // the print-start pipeline warns when a tool resolves to no slot at all.
        // Only reachable from a real multi-tool file whose tools do not map, so
        // mock navigation cannot get here. Text mirrors the unresolved_tools
        // gate's dialog exactly — two unresolved tools, color name plus
        // material per row.
        std::string message = lv_tr("These tools have no matching filament loaded:");
        message += "\n\n";
        message += std::string("  ") + LV_SYMBOL_BULLET +
                   " T2: " + helix::describe_color(0xF5A623) + " (PETG)\n";
        message += std::string("  ") + LV_SYMBOL_BULLET +
                   " T3: " + helix::describe_color(0x2E8B57) + " (PLA)\n";
        message += "\n";
        message += lv_tr("Load the required filaments or start anyway?");
        static char demo_message[1024];
        snprintf(demo_message, sizeof(demo_message), "%s", message.c_str());
        helix::ui::modal_confirm(lv_tr("Color Mismatch"), demo_message, ModalSeverity::Warning,
                                 lv_tr("Start Anyway"), nullptr);
        return true;
    }

    if (name == "wifi-setup" || name == "wifi-setup-joined") {
        // The K-Touch's first-run hint while its setup access point is up; the
        // address is the one the firmware's portal uses.
        return helix::ui::show_wifi_setup_hint("HelixScreen-8CFD", "4.3.2.1",
                                               name == "wifi-setup-joined", [] {}) != nullptr;
    }

    if (name == "leds") {
        return helix::open_led_control_overlay(screen) != nullptr;
    }

    if (name == "runout-other-head") {
        // The chooser for continuing a runout on another head, for a runout on
        // the head the carriage holds. Only a filament system with a plan row
        // (the U1 mock: HELIX_MOCK_PRINTER=snapmaker_u1) offers it.
        AmsBackend* backend = AmsState::instance().get_backend();
        const int head = backend != nullptr ? std::max(0, backend->get_current_tool()) : 0;
        return helix::ui::RunoutOtherHeadModal::show_owned(head);
    }

    if (name == "runout-modal") {
        auto modal = std::make_unique<RunoutGuidanceModal>();
        modal->set_autofeed_capable(false);
        modal->set_resume_blocked(false);
        // A runout is a warning, and this token screenshots the runout dialog —
        // state it rather than inheriting whatever ran last, same rule every
        // other show site follows (RunoutGuidanceModal::set_advisory()).
        modal->set_advisory(false);
        // Offered as the runout handler offers it: where the filament system can
        // continue on another head (the U1 mock), for the head on the carriage.
        AmsBackend* backend = AmsState::instance().get_backend();
        const int head = backend != nullptr ? std::max(0, backend->get_current_tool()) : 0;
        modal->set_other_head_offered(helix::ui::RunoutOtherHeadModal::available(head));
        modal->set_on_use_other_head(
            [head]() { helix::ui::RunoutOtherHeadModal::show_owned(head); });
        Modal::show_owned(std::move(modal), screen);
        return true;
    }

    if (name == "runout-switching") {
        // The runout dialog once the user confirmed another toolhead: the
        // printer heats and purges the new head inside the pause, and nothing
        // can be pressed until the outcome. Pause the mock print first for the
        // paused button row.
        auto modal = std::make_unique<RunoutGuidanceModal>();
        modal->set_autofeed_capable(true);
        modal->set_resume_blocked(false);
        modal->set_advisory(false);
        modal->set_other_head_offered(false);
        modal->set_switch_progress(RunoutGuidanceModal::switching_text(
            helix::ui::active_tool_name_label(helix::ui::tool_label(3), 3)));
        Modal::show_owned(std::move(modal), screen);
        return true;
    }

    if (name == "ams-loading-error") {
        // Worst case for the modal chrome budget (prestonbrown/helixscreen#1277):
        // a fault string long enough to drive content_container to its
        // #dialog_content_max cap, with the AFC diagram pinned BELOW it and
        // outside the scroll area. That combination overruns the 85% card cap on
        // a 480x272 panel and the button row falls off the bottom. Unreachable in
        // mock mode — AmsBackendMock never produces a recognised AFC fault — so
        // this is the only way to check the real layout instead of arithmetic on
        // a token table.
        // ams_loading_error_modal.xml is registered lazily by AmsPanel, which has
        // not necessarily run — register it here so the demo works from a cold start.
        // Idempotent: re-registering a component replaces the identical entry.
        lv_xml_register_component_from_file(
            helix::asset_component_uri("ui_xml/ams_loading_error_modal.xml").c_str());

        lv_subject_t* seg = lv_xml_get_subject(nullptr, "fault_path_segment");
        if (seg != nullptr) {
            lv_subject_set_int(seg, static_cast<int>(PathSegment::HUB));
        }
        auto modal = std::make_unique<helix::ui::AmsLoadingErrorModal>();
        const bool shown =
            modal->show(screen,
                        "Filament did not reach the toolhead sensor after the "
                        "configured load length. The lane may be jammed at the hub, "
                        "the spool may have run out mid-load, or the bowden length "
                        "configured for this lane may not match the physical tube "
                        "run between the hub and the toolhead.",
                        "Check the filament path and try again. If the lane is clear, "
                        "verify the configured bowden length for this lane and confirm "
                        "the hub sensor triggers when filament passes it.",
                        []() {});
        // The stack frees the demo instance when the dialog closes.
        if (shown) {
            lv_obj_t* backdrop = modal->backdrop();
            ModalStack::instance().assume_ownership(backdrop, std::move(modal));
        }
        return true;
    }

    if (name == "recovery-fault-afc" || name == "recovery-fault-hh") {
        // The dialog RecoveryModalPresenter raises for a filament system fault.
        // Unreachable in mock mode: AmsBackendMock classifies no `!!` line as its
        // own fault. The AFC one carries a lane fault, so the position diagram
        // shows; the Happy Hare one fills all four button slots.
        const bool afc = name == "recovery-fault-afc";
        const std::string title = afc ? "Filament System Error" : "Filament runout";
        const std::string detail =
            afc ? "lane1 filament failed to trigger pre extruder gear toolhead sensor, "
                  "CHECK FILAMENT PATH"
                : "Runout detected on gate 2. Load filament into the gate and resume.";
        std::vector<helix::RecoveryAction> actions;
        if (afc) {
            actions = {{"Resume", "RESUME", "afc::resume", "primary", true},
                       {"Unload", "TOOL_UNLOAD", "afc::tool_unload", "", true},
                       {"Recover", "AFC_RESET", "afc::reset", "danger"}};
        } else {
            actions = {{"Resume", "RESUME", "hh::resume", "primary", true},
                       {"Recover", "MMU_RECOVER", "hh::recover", ""},
                       {"Unload", "MMU_UNLOAD", "hh::unload", "", true},
                       {"Unlock", "MMU_UNLOCK", "hh::unlock", "danger"}};
        }
        auto modal = std::make_unique<helix::ui::RecoveryFaultModal>();
        // The stack frees the demo instance when the dialog closes.
        if (modal->show_fault(screen, title, detail, actions)) {
            lv_obj_t* backdrop = modal->backdrop();
            ModalStack::instance().assume_ownership(backdrop, std::move(modal));
        }
        return true;
    }

    if (name == "recovery-fault-u1-load") {
        // The dialog a U1 raises when a head's load fails during a print, worded
        // by the active filament backend from the console line a U1 printed when
        // Toolhead 1's extruder never gripped. Needs the U1 mock
        // (HELIX_MOCK_PRINTER=snapmaker_u1); its feeder never fails on its own.
        AmsBackend* backend = AmsState::instance().get_backend();
        ClassifyContext paused;
        paused.is_paused = true;
        const auto e = backend ? backend->classify_error(
                                     "!! 0002-0525-0000-0051 extruder[0]: state: load_extruding, "
                                     "error: move_extrude!raw msg:logic error!",
                                     paused)
                               : std::nullopt;
        if (!e) {
            spdlog::warn("[Demo] recovery-fault-u1-load needs the U1 mock's filament backend");
            return true;
        }
        auto modal = std::make_unique<helix::ui::RecoveryFaultModal>();
        // The stack frees the demo instance when the dialog closes.
        if (modal->show_fault(screen, e->title, e->detail, e->recovery_actions)) {
            lv_obj_t* backdrop = modal->backdrop();
            ModalStack::instance().assume_ownership(backdrop, std::move(modal));
        }
        return true;
    }

    if (name == "recovery-fault-hh-flowguard") {
        // A FlowGuard clog pausing the print, worded by the Happy Hare backend
        // from the console line Happy Hare prints for it. Needs the Happy Hare
        // mock (HELIX_MOCK_AMS=hh); its FlowGuard never trips on its own.
        AmsBackend* backend = AmsState::instance().get_backend();
        ClassifyContext paused;
        paused.is_paused = true;
        const auto e = backend ? backend->classify_error(
                                     "!! MMU issue detected. Print paused\nReason: A clog has been "
                                     "detected on extruder by FlowGuard and requires manual "
                                     "intervention\nFlowGuard trip reason: Compression stuck "
                                     "after 12.00 mm motion and 3.00 mm relief (triggering "
                                     "parameter: flowguard_max_relief)",
                                     paused)
                               : std::nullopt;
        if (!e) {
            spdlog::warn("[Demo] recovery-fault-hh-flowguard needs the Happy Hare mock");
            return true;
        }
        auto modal = std::make_unique<helix::ui::RecoveryFaultModal>();
        // Clog Settings opens its flow after the dialog closes, as the presenter
        // does; the gcode buttons send nothing.
        modal->set_action_callback([](const helix::RecoveryAction& action) {
            if (action.guided_flow.empty()) {
                return;
            }
            helix::ui::queue_update("demo_guided_flow",
                                    [id = action.guided_flow, label = action.label]() {
                                        const auto* flow = helix::ui::find_guided_device_flow(id);
                                        if (flow && flow->start) {
                                            flow->start(label);
                                        }
                                    });
        });
        // The stack frees the demo instance when the dialog closes.
        if (modal->show_fault(screen, e->title, e->detail, e->recovery_actions)) {
            lv_obj_t* backdrop = modal->backdrop();
            ModalStack::instance().assume_ownership(backdrop, std::move(modal));
        }
        return true;
    }

    if (name == "recovery-fault-hub-blocked") {
        // A tool change whose unload leaves the old lane's tip in the hub: the new
        // lane's load is refused, and the fault dialog offers a jog for the lane in the
        // hub. Needs the AFC mock with HELIX_MOCK_AMS_STATE=hubjam and a lane loaded.
        // The demo asks for the next lane's tool and raises the dialog from the
        // firmware's own refusal line, as a paused print would.
        AmsBackend* backend = AmsState::instance().get_backend();
        IMoonrakerClient* client = get_moonraker_client();
        const AmsSystemInfo info = backend ? backend->get_system_info() : AmsSystemInfo{};
        if (!backend || !client || !backend->as<ILaneMove>() || info.current_slot < 0 ||
            info.total_slots < 2) {
            spdlog::warn("[Demo] recovery-fault-hub-blocked needs the AFC mock "
                         "(HELIX_MOCK_AMS=afc, HELIX_MOCK_AMS_STATE=hubjam) with a lane loaded");
            return true;
        }
        const int target = (info.current_slot + 1) % info.total_slots;
        static const std::string kHandler = "helix_demo_hub_blocked";
        client->register_method_callback(
            "notify_gcode_response", kHandler, [client](const nlohmann::json& msg) {
                for_each_gcode_response_line(msg, [client](const std::string& line) {
                    if (line.find("Hub not clear") == std::string::npos) {
                        return;
                    }
                    helix::ui::queue_update("demo_hub_blocked", [client, line]() {
                        client->unregister_method_callback("notify_gcode_response", kHandler);
                        AmsBackend* b = AmsState::instance().get_backend();
                        ClassifyContext paused;
                        paused.is_paused = true;
                        const auto e = b ? b->classify_error(line, paused) : std::nullopt;
                        if (!e) {
                            return;
                        }
                        auto modal = std::make_unique<helix::ui::RecoveryFaultModal>();
                        // The stack frees the demo instance when the dialog closes.
                        if (modal->show_fault(lv_screen_active(), e->title, e->detail,
                                              e->recovery_actions, e->hub_blocked)) {
                            lv_obj_t* backdrop = modal->backdrop();
                            ModalStack::instance().assume_ownership(backdrop, std::move(modal));
                        }
                    });
                });
            });
        backend->change_tool(backend->get_slot_info(target).mapped_tool);
        return true;
    }

    if (name == "action-prompt-worst") {
        // Worst case for action_prompt_modal's chrome budget (#1277). This modal
        // carries MORE pinned chrome than ams_loading_error_modal: the AFC
        // diagram, a row_wrap button container that can spill to a second row,
        // and a footer divider + footer row that are hidden by default. All of
        // it sits below the scroll area, so it is the shape most likely to
        // overrun the 85% card cap. Unreachable in mock mode — it needs a live
        // Klipper `action:prompt_begin` — so this is the only way to measure it.
        // The modal places the diagram from its own text, so the first line is
        // AFC's hub fault sentence.
        helix::PromptData data;
        data.title = "Filament Runout Detected";
        data.severity = "error";
        data.text_lines = {
            "lane1 filament did not trigger hub sensor, CHECK FILAMENT PATH",
            "The toolhead has been parked and the print is paused.",
            "Load a new spool into lane 1, then choose how to continue.",
        };
        data.buttons = {
            {"Resume", "RESUME", "primary", "", false, -1},
            {"Retry Load", "AFC_LOAD LANE=1", "secondary", "", false, -1},
            {"Change Lane", "AFC_CHANGE_LANE", "secondary", "", false, -1},
            {"Cancel Print", "CANCEL_PRINT", "error", "", true, -1},
        };
        helix::ui::ActionPromptModal::show_owned_prompt(screen, data);
        return true;
    }

    if (name == "action-prompt-many") {
        // A prompt whose buttons cannot share one row: a preheat macro offering
        // seven material presets. Each label is far wider than a seventh of the
        // card, so this is the case that must fall back to row_wrap instead of
        // being squeezed into equal-width cells. Unreachable in mock mode - it
        // needs a live Klipper `action:prompt_begin` - so this is the only way
        // to check the wrapped layout against a real 480x272 panel.
        helix::PromptData data;
        data.title = "Preheat for Load";
        data.text_lines = {"Preheat filament and choose a material."};
        data.buttons = {
            {"PLA 220/60", "SET_MATERIAL M=PLA", "primary", "", false, -1},
            {"PETG 240/80", "SET_MATERIAL M=PETG", "primary", "", false, -1},
            {"ABS 250/100", "SET_MATERIAL M=ABS", "primary", "", false, -1},
            {"ASA 260/100", "SET_MATERIAL M=ASA", "primary", "", false, -1},
            {"TPU 230/50", "SET_MATERIAL M=TPU", "primary", "", false, -1},
            {"PC 280/110", "SET_MATERIAL M=PC", "primary", "", false, -1},
            {"Nylon 260/80", "SET_MATERIAL M=NYLON", "primary", "", false, -1},
            {"Cancel", "", "error", "", true, -1},
        };
        helix::ui::ActionPromptModal::show_owned_prompt(screen, data);
        return true;
    }

    if (name == "action-prompt-hex") {
        // Hex-colored buttons and a swatch grid, through the real parser.
        return feed_prompt_lines(name, helix::demo::hex_color_prompt_lines(), error);
    }

    if (name == "action-prompt-afc-cal") {
        // AFC_CALIBRATION's unit picker on a six-unit AFC: more buttons than one
        // row holds, a two-button footer, and a long text line.
        return feed_prompt_lines(name, helix::demo::afc_calibration_lines(), error);
    }

    if (name == "action-prompt-zmod") {
        // Exactly what Z-Mod's color-picker macro shows.
        return feed_prompt_lines(name, helix::demo::zmod_color_picker_lines(), error);
    }

    if (name == "lock-screen") {
        helix::ui::LockScreenOverlay::instance().show();
        return true;
    }

    if (name == "print-status") {
        PrintStatusPanel::push_overlay(screen);
        return true;
    }

#ifdef HELIX_ENABLE_MOCKS
    if (name == "print-live") {
        // Starts the mock's sample print at high speed, so a capture can wait
        // for a chosen print_progress and then `freeze` the simulation there.
        // The next demo command restores the speed the mock had before.
        auto* mock = get_moonraker_client_mock();
        if (mock == nullptr) {
            const std::string reason = name + ": needs the --test mock printer";
            spdlog::warn("[Demo] {}", reason);
            if (error != nullptr) {
                *error = reason;
            }
            return false;
        }
        constexpr double kLivePrintSpeedup = 10.0;
        speed_before_live_print() = mock->get_simulation_speedup();
        mock->set_simulation_speedup(kLivePrintSpeedup);
        mock->gcode_script(std::string("SDCARD_PRINT_FILE FILENAME=") +
                           RuntimeConfig::kDefaultTestFile);
        return true;
    }
#endif

    if (name == "spaghetti-detection") {
        // The response modal with the camera still attached the way a real
        // detection does. The mock publishes no reachable webcam, so
        // HELIX_DEMO_SNAPSHOT_URL names a snapshot to fetch instead.
        auto sources = helix::live_camera_sources();
#if HELIX_HAS_CAMERA
        if (const char* url = std::getenv("HELIX_DEMO_SNAPSHOT_URL"); url && *url) {
            sources.stream_frame = nullptr;
            sources.snapshot = [u = std::string(url)] {
                return helix::SnapshotTarget{u, [](const std::string& j, int w, int h) {
                                                 return helix::CameraStream::decode_snapshot(j, w,
                                                                                             h, {});
                                             }};
            };
        }
#endif
        auto modal = std::make_unique<SpaghettiDetectionModal>();
        modal->set_detection("Spaghetti detected (78%)");
        modal->request_camera_frame(sources);
        return Modal::show_owned(std::move(modal), screen);
    }

    if (name == "bed-check") {
        // The modal a printer's bed check raises. Left unbound: the presenter
        // binds it to the paused job, and a mock with no paused job would
        // close it at once.
        return Modal::show_owned(std::make_unique<helix::detection::BedCheckModal>(), screen);
    }

    if (name == "external-print-nozzle") {
        // The question a print another client started raises when its file was
        // sliced for a 0.6 mm nozzle: the finding comes from the same rule, against
        // the printer's own nozzle.
        FileMetadata metadata;
        metadata.nozzle_diameter = 0.6;
        const auto mismatches =
            helix::external_job_nozzle_findings(current_fit_machine(), std::nullopt, metadata);
        if (mismatches.empty()) {
            if (error != nullptr) {
                *error = name + ": the printer's nozzle size is not known, or is already 0.6 mm";
            }
            return false;
        }
        static helix::ExternalPrintNozzleWarning demo(nullptr, nullptr, [] {
            helix::RunningJob job;
            job.in_progress = true;
            return job;
        });
        demo.ask("demo", "demo.gcode", mismatches);
        return true;
    }

    if (name == "guided-load" || name == "guided-load-confirm") {
        // Only a load on firmware whose stock macro is a wizard reaches this, and
        // no mock persona ships one. "guided-load" opens on the hand-push step,
        // "guided-load-confirm" on the question the older firmware opens with.
        auto steps = helix::filament_macros::guided_load_example();
        if (!steps) {
            return false;
        }
        return helix::ui::GuidedLoadModal::show_owned(*steps, name == "guided-load");
    }

    if (name == "manual-load") {
        // Every mock persona has a load macro and its filament system feeds the head,
        // so no Load reaches the manual load there. This opens it on the active nozzle,
        // against the mock's heater: Heating, then the hand push.
        return helix::ui::GuidedLoadModal::show_manual(-1);
    }

    if (name == "volume-up" || name == "volume-down") {
        // One press of a hardware volume key: the HUD on a desktop build, where
        // no evdev volume rocker exists and the dummy SDL driver sends no keys.
        helix::ui::VolumeHud::instance().step(name == "volume-up" ? 1 : -1);
        return true;
    }

    if (name == "ams-error-toast") {
        // The widest thing the AMS error renderer ever has to lay out: the
        // longest suggestion any backend produces (96 chars) under a 44-char
        // message. Unreachable in mock mode — AmsBackendMock carries no print
        // gate — so this is the only way to check the two-line toast against a
        // real 480x272 panel instead of arithmetic on a font table.
        helix::ui::notify_ams_error(AmsErrorHelper::print_active(/*is_paused=*/true));
        return true;
    }

    if (name == "type-mismatch-toast" || name == "type-mismatch-toast-model" ||
        name == "type-mismatch-review" || name == "type-mismatch-review-custom") {
        // The mock never raises this warning: a mock persona's identity says
        // nothing about real hardware, so detection is skipped. The variant case
        // uses the longest base name a variant entry has; -model shows the
        // two-printers wording.
        const auto& demo = type_mismatch_demo();
        if (!demo) {
            if (error) {
                *error = "no printer session to raise the warning";
            }
            return false;
        }
        if (name == "type-mismatch-review-custom") {
            // A printer saved as Custom/Other, offered its detected model.
            demo("Snapmaker U1", 92, "Custom/Other", true);
            return true;
        }
        const bool model = name == "type-mismatch-toast-model";
        demo(model ? "Creality K1 Max" : "FlashForge Adventurer 5M Pro (ForgeX)", 92,
             "FlashForge Adventurer 5M Pro", name == "type-mismatch-review");
        return true;
    }

    if (name == "print-tune") {
        // show() is the real entry point (create() alone builds a hidden panel
        // that never gets pushed) — it wires api + printer state and pushes.
        get_print_tune_overlay().show(screen, get_moonraker_api(), get_printer_state());
        return true;
    }

    if (name == "belt-tension") {
        // Opens the panel directly, skipping the Advanced row's beta and
        // accelerometer gates, for screenshots and ctl runs. Same
        // lazy-create-plus-show the row click performs.
        auto& panel = get_global_belt_tension_panel();
        if (!panel.get_root()) {
            panel.set_api(get_moonraker_client(), get_moonraker_api());
            if (!panel.create(screen)) {
                spdlog::warn("[demo] failed to create panel_belt_tension");
                return false;
            }
        }
        panel.show();
        return true;
    }

    if (name == "ams") {
        // The filament panel's AMS row no-ops without a configured backend, so
        // reach the dedicated AMS management panel directly (mock provides the
        // backend in --test mode).
        navigate_to_ams_panel();
        return true;
    }

    if (name == "camera") {
#if HELIX_HAS_CAMERA
        // No-ops if no webcam is discovered yet; point at a live Moonraker with a
        // webcam (--moonraker ws://host:7125) for a real feed.
        open_standalone_camera_fullscreen(screen);
        return true;
#else
        spdlog::warn("[demo] camera viewer requested but HELIX_HAS_CAMERA is off");
        return false;
#endif
    }

    // Fallback: show any registered XML component that is a self-contained
    // modal. The cases above exist because they need state wired up first;
    // a plain dialog needs none, so screenshotting one should not require
    // adding an entry here. Unknown names return nullptr and fall through.
    if (helix::ui::ComponentModal::show_owned(name.c_str()) != nullptr) {
        spdlog::debug("[demo] shown as a plain modal component: {}", name);
        return true;
    }

    return false;
}

} // namespace helix
#endif // HELIX_ENABLE_REMOTE_CONTROL
