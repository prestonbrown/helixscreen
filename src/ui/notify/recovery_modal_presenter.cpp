// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "recovery_modal_presenter.h"

#include "ui_error_reporting.h"
#include "ui_guided_device_flow.h"
#include "ui_modal.h"
#include "ui_notification.h"
#include "ui_temperature_utils.h"
#include "ui_toast_manager.h"

#include "action_prompt_manager.h"
#include "active_material_provider.h"
#include "ams_firmware_prompt_dedup.h"
#include "ams_lane_move.h"
#include "ams_state.h"
#include "ams_unit_link.h"
#include "app_constants.h"
#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/temperature_units.h"
#include "core/timer_guard.h"
#include "core/update_queue.h"
#include "display_wake_request.h"
#include "error_event.h"
#include "error_modal_view.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "moonraker_error.h"
#include "moonraker_types.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "rpc_error_correlation.h"
#include "runout_surface_ownership.h"
#include "safety_settings_manager.h"
#include "temperature_controller.h"
#include "toolhead_homing.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>

namespace {

/// Whether every button on the showing firmware prompt is one of @p dedup's
/// own dialog actions. A prompt carrying any other button keeps that action
/// only while it stays up.
bool prompt_buttons_all_own(const helix::IFirmwarePromptDedup& dedup) {
    const auto* prompts = helix::ActionPromptManager::instance();
    const helix::PromptData* prompt = prompts ? prompts->get_current_prompt() : nullptr;
    if (prompt == nullptr) {
        return true;
    }
    return std::all_of(prompt->buttons.begin(), prompt->buttons.end(),
                       [&dedup](const helix::PromptButton& button) {
                           return dedup.firmware_prompt_button_is_own(
                               button.gcode.empty() ? button.label : button.gcode);
                       });
}

/// Whether @p e is the fault the firmware prompt titled @p title repeats.
bool repeats_fault(const helix::ErrorEvent& e, const std::string& title) {
    return !e.firmware_prompt.empty() && title.rfind(e.firmware_prompt, 0) == 0;
}

/// Poll cadence while waiting for the nozzle. Fast enough that the recovery
/// fires within a frame of reaching temperature, slow enough to cost nothing.
constexpr uint32_t kPreheatPollMs = 250;

/// How long to wait for the nozzle before giving up. Same 300s budget the AFC
/// and AD5X backends give their own heating phases (kHeatingTimeoutSeconds),
/// so a recovery preheat abandons a dead heater on the same schedule the
/// backends do. IMoonrakerAPI::kAmsOperationTimeoutMs is numerically identical
/// but means "how long may an RPC take"; this is a physical heating budget.
constexpr uint32_t kPreheatTimeoutMs = 300000;

/// Treat "within 5°C of target" as arrived — the same slack FilamentPanel and
/// AmsOperationSidebar use, so all three preheats release at the same point.
constexpr int kTempThresholdC = 5;

int nozzle_current_c() {
    auto* subj = get_printer_state().temperature_state().get_active_extruder_temp_subject();
    return subj ? helix::temperature_rules::deci_to_degrees(lv_subject_get_int(subj)) : 0;
}

} // namespace

namespace helix::ui {

RecoveryModalPresenter::RecoveryModalPresenter(IMoonrakerAPI* api)
    : api_(api), preheat_budget_ms_(kPreheatTimeoutMs) {}

RecoveryModalPresenter::~RecoveryModalPresenter() {
    // The poll timer outlives the panel that started it, so nothing else can
    // stop it on the way down.
    cancel_preheat_timer();
    unpark_fault();
    // The panel is a process-wide instance that may already be gone at shutdown.
    if (auto* panel = lazy_global_if_exists<helix::ui::RecoveryFaultOverlay>()) {
        panel->release(this);
    }
}

namespace {
helix::ui::RecoveryFaultOverlay& panel() {
    return helix::ui::get_recovery_fault_overlay();
}

/// A job is printing and has not been paused: nothing a fault sends is safe to run.
bool job_running_unpaused() {
    // RAW_PRINT_STATE_OK: the question is the job itself, not a derived print-state flag.
    return get_printer_state().print_state().get_print_job_state() ==
           helix::PrintJobState::PRINTING;
}

/// Whatever the panel was left showing, a running job is not sent filament G-code.
bool refused_in_running_job(const std::string& tag) {
    if (!job_running_unpaused()) {
        return false;
    }
    spdlog::warn("[RecoveryModal] Refusing {}: a job is running", tag);
    ToastManager::instance().show(ToastSeverity::WARNING, lv_tr("The print is no longer paused"),
                                  6000);
    return true;
}
} // namespace

bool RecoveryModalPresenter::is_visible() const {
    return panel_claimed_ && panel().is_open();
}

const helix::ErrorEvent* RecoveryModalPresenter::shown_fault() const {
    return (is_visible() || parked_) && !shown_detail_.empty() ? &shown_fault_ : nullptr;
}

bool RecoveryModalPresenter::stands_in_for_prompt(const std::string& title) const {
    // Only a fault on screen stands in for the firmware's prompt: one parked behind its
    // toast shows the user nothing, so the prompt must still appear.
    const helix::ErrorEvent* fault = is_visible() ? shown_fault() : nullptr;
    const bool stands_in = fault && repeats_fault(*fault, title);
    if (stands_in) {
        // The prompt is closed on the strength of this panel: it must be where the user
        // can see it.
        panel().ensure_on_top();
    }
    return stands_in;
}

namespace {
/// The link refusal when @p gcode is a button of the filament system's fault that
/// the fault no longer offers because its unit stopped answering: the button was
/// built before the link dropped. nullopt for every other tap.
std::optional<std::string> refused_by_unit_link(const helix::ErrorEvent& shown,
                                                const std::string& gcode) {
    const helix::AmsBackend* backend = helix::AmsState::instance().get_backend();
    if (backend == nullptr) {
        return std::nullopt;
    }
    const helix::AmsError link = helix::unit_link_refusal(*backend);
    if (link.success()) {
        return std::nullopt;
    }
    const auto standing = helix::AmsState::instance().standing_fault_for(shown);
    if (!standing) {
        return std::nullopt;
    }
    const bool still_offered =
        std::any_of(standing->recovery_actions.begin(), standing->recovery_actions.end(),
                    [&gcode](const helix::RecoveryAction& a) { return a.gcode == gcode; });
    if (still_offered) {
        return std::nullopt;
    }
    return link.user_msg;
}

/// Whether two recovery sets offer the user the same choices. Compares what the
/// modal actually renders and dispatches — label and gcode — so a set that
/// merely restyles a button is still "the same", while one that adds or changes
/// an affordance is not. log_tag is deliberately excluded: it is diagnostics.
bool same_actions(const std::vector<helix::RecoveryAction>& a,
                  const std::vector<helix::RecoveryAction>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].label != b[i].label || a[i].gcode != b[i].gcode) {
            return false;
        }
    }
    return true;
}

} // namespace

void RecoveryModalPresenter::mark_handled() {
    if (shown_detail_.empty()) {
        return;
    }
    handled_detail_ = shown_detail_;
    handled_actions_ = active_actions_;
}

void RecoveryModalPresenter::begin_fault_episode() {
    forget_handled_fault();
    // The filament system faulted again after the watched load went out: that is
    // the load's answer, and whatever it shows replaces the offer of Resume.
    if (load_watch_lane_ >= 0 && load_sent_) {
        stop_load_watch();
    }
}

void RecoveryModalPresenter::forget_handled_fault() {
    handled_detail_.clear();
    handled_actions_.clear();
}

void RecoveryModalPresenter::dismiss() {
    unpark_fault();
    if (is_visible()) {
        panel().hide();
    }
    shown_detail_.clear();
    // The episode is over (the AMS action left ERROR, or a caller explicitly
    // took the dialog down). Whatever the user answered applied to that episode
    // only; the same fault raised again later is news.
    forget_handled_fault();
}

void RecoveryModalPresenter::present(const helix::ErrorEvent& event) {
    // While a tapped load is followed, a different fault is that load's answer:
    // it failed, and the print is still paused on it. The fault the load answered
    // coming round again (a detail tick while the nozzle heats) is not; an ERROR
    // edge after the load went out is (begin_fault_episode()).
    if (load_watch_lane_ >= 0 && !(event.detail == handled_detail_ &&
                                   same_actions(handled_actions_, event.recovery_actions))) {
        stop_load_watch();
        forget_handled_fault();
    }
    // The hub card jogs a lane, which the firmware allows only while the print is
    // paused; anywhere else the fault shows without it.
    helix::ErrorEvent e = event;
    if (e.hub_blocked && !get_printer_state().is_paused()) {
        e.hub_blocked.reset();
    }

    // Dedup: if the same detail AND the same action set are still on screen, do
    // not re-show. A dismissed-but-ongoing fault clears shown_detail_ so it can
    // re-show.
    //
    // The action set is part of the identity, not decoration. One fault legally
    // reaches here twice from two sources carrying the SAME text but different
    // affordances: AFC emits `!! <msg>` and queues that identical string
    // (AFC_logger.error sends "!! {msg}" then appends msg to message_queue), so
    // the line-arrival event and the later status-driven current_error() event
    // are byte-identical in detail while only the second carries AFC's
    // Unload/Eject/Recover set. Comparing detail alone would pin whichever
    // arrived first — always the poorer one, since the `!!` lands before AFC
    // pauses (prestonbrown/helixscreen#1171).
    if (is_visible() && e.detail == shown_detail_ &&
        same_actions(active_actions_, e.recovery_actions)) {
        spdlog::debug("[RecoveryModalPresenter] Skipping duplicate (still visible): {}", e.detail);
        // A screen opened over the panel since (Print Status on a print start) must not
        // keep a standing fault out of sight. It comes first: the panel's root is a new
        // tree afterwards.
        panel().ensure_on_top();
        helix::runout_ownership::note_fault_dialog(e, panel().get_root());
        return;
    }

    // The user already answered this exact fault — closed the dialog, or tapped
    // one of these very buttons — and the backend is merely re-notifying it.
    // AmsState::recompute_action_detail() fires on any strcmp difference in
    // operation_detail, so a fault that is still latched re-reaches us on every
    // cosmetic wording change; without this the dismissed dialog pops straight
    // back up, and after a recovery tap it would put live buttons over the
    // preheat that tap started (a second tap re-arms and re-dispatches it).
    //
    // The action set is part of the identity here for the same reason it is
    // above: a genuinely richer set of affordances for the same text is a new
    // offer, not a re-notification.
    if (!handled_detail_.empty() && e.detail == handled_detail_ &&
        same_actions(handled_actions_, e.recovery_actions)) {
        spdlog::debug("[RecoveryModalPresenter] Skipping fault the user already answered: {}",
                      e.detail);
        return;
    }

    // The panel is shared, so each fault claims it for this presenter. A claim that
    // is already ours changes nothing.
    panel_claimed_ = true;
    panel().claim(
        this,
        [this](const helix::RecoveryAction& action) {
            if (!action.guided_flow.empty()) {
                on_guided_flow_tapped(action);
            } else {
                on_recovery_tapped(action.gcode);
            }
        },
        // Every close but this class's own hide(): a button (including the
        // empty-gcode dismiss), Back, or a sweep of the stack.
        [this](bool answered) { on_panel_left(answered); });

    // Anything we are about to put on screen is new to the user, so the previous
    // answer stops applying, and a fault parked behind a toast is replaced.
    unpark_fault();
    forget_handled_fault();

    if (e.detail != shown_detail_ || e.source != shown_fault_.source ||
        e.code != shown_fault_.code) {
        stood_ = false; // a different fault: whether it ever stood is not known yet
    }
    active_actions_ = e.recovery_actions;
    shown_detail_ = e.detail;
    shown_fault_ = e;

    // The fault waits on the user; a sleeping screen or a screensaver would hide it.
    helix::request_display_wake();

    // modal_title_for falls back to "Printer Error" for an untitled event. Replacing
    // open content rebuilds the panel in place, which the dismiss callback does not
    // report.
    lv_obj_t* screen = lv_screen_active();
    const bool shown = screen && panel().show_fault(screen, modal_title_for(e), e.detail,
                                                    e.recovery_actions, e.hub_blocked);
    if (!shown) {
        spdlog::warn("[RecoveryModal] show_fault failed; falling back to alert");
        shown_detail_.clear();
        ui_notification_printer_fault(modal_title_for(e), e.detail.c_str());
        helix::runout_ownership::note_fault_alert(e, modal_title_for(e));
        return;
    }
    panel().ensure_on_top();
    helix::runout_ownership::note_fault_dialog(e, panel().get_root());

    // The firmware's own dialog for this fault would sit behind ours: one the
    // fault names itself, or a filament system's with a subset of its buttons.
    if (helix::ActionPromptManager::is_showing()) {
        const std::string title = helix::ActionPromptManager::current_prompt_name();
        if (repeats_fault(e, title)) {
            spdlog::debug("[RecoveryModal] closing the firmware prompt this fault repeats: {}",
                          title);
            helix::ActionPromptManager::dismiss_active();
            return;
        }
        const AmsBackend* backend = AmsState::instance().get_backend();
        const auto* dedup = backend ? backend->as<helix::IFirmwarePromptDedup>() : nullptr;
        if (dedup && dedup->duplicates_firmware_prompt(title) && prompt_buttons_all_own(*dedup)) {
            spdlog::debug("[RecoveryModal] closing duplicate firmware prompt: {}", title);
            helix::ActionPromptManager::dismiss_active();
        }
    }
}

void RecoveryModalPresenter::on_panel_left(bool answered) {
    mark_handled();
    if (!answered && !shown_detail_.empty()) {
        park_fault();
    }
}

void RecoveryModalPresenter::park_fault() {
    unpark_fault();
    parked_ = true;
    spdlog::info("[RecoveryModal] Fault left unanswered; parked behind a toast: {}", shown_detail_);
    // Sticky: it stays until it is used, closed, or the fault ends.
    ToastManager::instance().show_with_action(ToastSeverity::WARNING, modal_title_for(shown_fault_),
                                              lv_tr("Details"),
                                              &RecoveryModalPresenter::reopen_parked_cb, this, 0,
                                              &RecoveryModalPresenter::parked_toast_closed_cb);
}

void RecoveryModalPresenter::unpark_fault() {
    if (!parked_) {
        return;
    }
    parked_ = false;
    ToastManager::instance().hide(&RecoveryModalPresenter::reopen_parked_cb, this);
}

void RecoveryModalPresenter::reopen_parked_cb(void* self) {
    static_cast<RecoveryModalPresenter*>(self)->reopen_parked_fault();
}

void RecoveryModalPresenter::parked_toast_closed_cb(void* self) {
    // The user closed the toast on purpose: the fault stays down, and nothing of it is
    // tracked from here.
    static_cast<RecoveryModalPresenter*>(self)->parked_ = false;
}

void RecoveryModalPresenter::note_stood() {
    stood_ = true;
}

void RecoveryModalPresenter::refresh_parked(const helix::ErrorEvent& e) {
    if (!parked_) {
        return;
    }
    shown_fault_ = e;
    active_actions_ = e.recovery_actions;
}

void RecoveryModalPresenter::reopen_parked_fault() {
    if (!parked_) {
        return;
    }
    // The fault may have ended, or changed its actions, since it was parked: the owner
    // brings it up to date first, and it ends the parking if the fault is gone.
    if (reopen_check_) {
        reopen_check_();
    }
    if (!parked_) {
        return;
    }
    // The toast dismisses itself on the tap.
    parked_ = false;
    forget_handled_fault();
    helix::ErrorEvent reopened = shown_fault_;
    if (!stood_ && job_running_unpaused()) {
        // A fault nothing confirmed as standing, while a job runs: whatever it sent
        // from there is aimed at a printer that is printing. It reopens with the
        // buttons that send nothing.
        auto& actions = reopened.recovery_actions;
        actions.erase(
            std::remove_if(actions.begin(), actions.end(),
                           [](const helix::RecoveryAction& a) { return !a.gcode.empty(); }),
            actions.end());
    }
    present(reopened);
}

void RecoveryModalPresenter::on_recovery_tapped(const std::string& gcode) {
    // Runs on the main thread (button tap). Find the action for its metadata.
    const helix::RecoveryAction* action = nullptr;
    for (const auto& a : active_actions_) {
        if (a.gcode == gcode) {
            action = &a;
            break;
        }
    }
    const std::string tag = action ? action->log_tag : "RecoveryModalPresenter::recovery";
    const std::string label = action ? action->label : gcode;

    // The user answered this fault, so it must not come back on its own. A
    // re-present here is worse than a stale dialog: the tap may have started a
    // preheat (the panel closes on the tap, so the toast is the only sign of
    // it), and tapping the re-presented buttons would clear_preheat() and
    // re-arm the whole recovery on top of the one already in flight.
    mark_handled();
    shown_detail_.clear(); // allow re-show on a genuinely different fault
    spdlog::info("[RecoveryModal] User tapped recovery: {} ({})", tag, gcode);

    if (action && action->requires_homed && !helix::toolhead_is_homed(get_printer_state())) {
        spdlog::warn("[RecoveryModal] Refusing {}: the toolhead is no longer homed", tag);
        ToastManager::instance().show(
            ToastSeverity::WARNING,
            lv_tr("The toolhead is not homed, so this would home into the print"), 6000);
        return;
    }

    if (refused_in_running_job(tag)) {
        return;
    }

    if (action && action->requires_paused && !get_printer_state().is_paused()) {
        spdlog::warn("[RecoveryModal] Refusing {}: the print is no longer paused", tag);
        ToastManager::instance().show(ToastSeverity::WARNING,
                                      lv_tr("The print is no longer paused"), 6000);
        return;
    }

    if (const auto refusal = refused_by_unit_link(shown_fault_, gcode)) {
        spdlog::warn("[RecoveryModal] Refusing {}: {}", tag, *refusal);
        ToastManager::instance().show(ToastSeverity::WARNING, refusal->c_str(), 6000);
        return;
    }

    if (!api_) {
        spdlog::warn("[RecoveryModal] No API client; cannot execute gcode: {}", gcode);
        return;
    }

    const bool needs_hot_nozzle = action && action->needs_hot_nozzle;
    if (action && !action->confirm_message.empty()) {
        // Copies, not the action: active_actions_ can be replaced by a new
        // fault before the confirm is answered.
        helix::ui::ConfirmOptions options;
        options.owner_token = lifetime_.token();
        // The confirm's button takes the fault panel button's danger style.
        options.destructive = action->style == "danger";
        helix::ui::modal_confirm(
            label.c_str(), action->confirm_message.c_str(), ModalSeverity::Warning, label.c_str(),
            [this, gcode, tag, label, needs_hot_nozzle]() {
                continue_recovery(gcode, tag, label, needs_hot_nozzle);
            },
            options);
        return;
    }

    if (action && action->resume_after_load_lane >= 0) {
        watch_load(action->resume_after_load_lane, gcode);
    }
    continue_recovery(gcode, tag, label, needs_hot_nozzle);
}

void RecoveryModalPresenter::watch_load(int lane, const std::string& gcode) {
    load_watch_lane_ = lane;
    load_watch_gcode_ = gcode;
    load_sent_ = false;
    auto& ams = AmsState::instance();
    load_watch_ = helix::ui::observe<int>(
        ams.get_ams_data_revision_subject(), this,
        [](RecoveryModalPresenter* self, int) { self->check_load(); }, ams.get_subjects_lifetime());
}

void RecoveryModalPresenter::stop_load_watch() {
    load_watch_.reset();
    load_watch_lane_ = -1;
    load_watch_gcode_.clear();
    load_sent_ = false;
}

bool RecoveryModalPresenter::resume_still_due(int lane) const {
    if (!get_printer_state().is_paused() || is_visible()) {
        return false;
    }
    const AmsBackend* backend = AmsState::instance().get_backend();
    const ILaneMove* lanes = backend ? backend->as<ILaneMove>() : nullptr;
    return lanes != nullptr && lanes->load_completed(lane);
}

void RecoveryModalPresenter::check_load() {
    if (load_watch_lane_ < 0) {
        return;
    }
    // Resumed or cancelled elsewhere: nothing left to offer.
    if (!get_printer_state().is_paused()) {
        stop_load_watch();
        return;
    }
    const AmsBackend* backend = AmsState::instance().get_backend();
    const ILaneMove* lanes = backend ? backend->as<ILaneMove>() : nullptr;
    if (lanes == nullptr) {
        stop_load_watch();
        return;
    }
    if (!lanes->load_completed(load_watch_lane_)) {
        return;
    }
    const int lane = load_watch_lane_;
    spdlog::info("[RecoveryModal] Lane {} loaded; offering Resume", lane);
    stop_load_watch();
    offer_resume(lane);
}

void RecoveryModalPresenter::offer_resume(int lane) {
    helix::ui::ConfirmOptions options;
    options.owner_token = lifetime_.token();
    helix::ui::modal_confirm(
        lv_tr("Filament loaded"), lv_tr("The lane is loaded. Resume the print?"),
        ModalSeverity::Info, lv_tr("Resume"),
        [this, lane]() {
            // The answer can come long after the offer: the print resumed or was
            // cancelled elsewhere, the lane left the toolhead, or a fault is up.
            if (!resume_still_due(lane)) {
                spdlog::warn("[RecoveryModal] Resume refused: lane {} no longer ready", lane);
                ToastManager::instance().show(ToastSeverity::WARNING,
                                              lv_tr("The print can no longer resume from here"),
                                              6000);
                return;
            }
            // Resuming extrudes on the next move, so it needs the hotend up.
            continue_recovery("RESUME", "recovery::resume_after_load", lv_tr("Resume"),
                              /*needs_hot_nozzle=*/true);
        },
        options);
}

void RecoveryModalPresenter::on_guided_flow_tapped(const helix::RecoveryAction& action) {
    mark_handled();
    shown_detail_.clear();
    spdlog::info("[RecoveryModal] User tapped {}: opening guided flow '{}'", action.log_tag,
                 action.guided_flow);
    // Deferred past the dialog's own close, which runs after this callback and
    // must not land on top of the flow's surface.
    helix::ui::queue_update("recovery_guided_flow", [id = action.guided_flow, label = action.label,
                                                     lane = action.lane]() {
        const GuidedDeviceFlow* flow = find_guided_device_flow(id);
        if (flow && flow->start_on_lane && lane >= 0) {
            flow->start_on_lane(lane);
            return;
        }
        if (!flow || !flow->start) {
            spdlog::warn("[RecoveryModal] Guided flow '{}' is not registered; nothing opened", id);
            return;
        }
        flow->start(label);
    });
}

void RecoveryModalPresenter::continue_recovery(const std::string& gcode, const std::string& tag,
                                               const std::string& label, bool needs_hot_nozzle) {
    if (!api_) {
        return;
    }
    // Filament-moving recovery on a cold hotend: heat first, send on arrival.
    // The heater is routinely off by now — the post-op cooldown armed by the
    // operation that failed, TURN_OFF_HEATERS on a print ERROR, or idle_timeout.
    if (needs_hot_nozzle && !nozzle_ready_for_extrusion()) {
        begin_preheat(gcode, tag, label);
        return;
    }

    dispatch_recovery(gcode, tag);
}

void RecoveryModalPresenter::dispatch_recovery(const std::string& gcode, const std::string& tag) {
    // A confirm or a preheat can sit between the tap and here for minutes, long enough for
    // the print to resume.
    if (refused_in_running_job(tag)) {
        return;
    }
    if (load_watch_lane_ >= 0 && gcode == load_watch_gcode_) {
        load_sent_ = true;
    }
    if (!api_)
        return;
    api_->execute_gcode(
        gcode, [tag]() { spdlog::info("[Recovery] {} completed", tag); },
        [tag](const MoonrakerError& err) {
            spdlog::error("[Recovery] {} failed: {}", tag, err.message);
            // The callback can run on the WebSocket thread; the toast is main-thread only.
            helix::ui::run_on_main("error_toast", [err]() {
                // A refusal its classifier explains reaches the user as that
                // explanation, from Klipper's `!!` copy.
                rpc_error_correlation::report_unless_explained(err.message, [err]() {
                    ToastManager::instance().show(
                        ToastSeverity::ERROR,
                        fmt::format(fmt::runtime(lv_tr("Recovery failed: {}")),
                                    err.localized_message())
                            .c_str(),
                        6000);
                });
            });
        },
        IMoonrakerAPI::kAmsOperationTimeoutMs);
}

bool RecoveryModalPresenter::nozzle_ready_for_extrusion() const {
    return helix::ui::temperature::active_nozzle_ready_for_extrusion(api_->get_safety_limits());
}

int RecoveryModalPresenter::resolve_preheat_target() const {
    const int floor_c = helix::ui::temperature::extrusion_floor_c(api_->get_safety_limits());

    // 1. What this printer was last told to hold. A filament fault interrupts an
    //    operation that had already chosen a material temperature, and the latch
    //    survives the heater being zeroed afterwards — which is the whole window
    //    this gate covers. Same value TemperatureController floors against for
    //    keep_previous_hot, so a deferred recovery reheats to where the failed
    //    operation was running rather than to a guess.
    int target = static_cast<int>(std::lround(
        get_printer_state().temperature_state().get_active_extruder_last_nonzero_target()));

    // 2. Nothing latched (the operation failed before it ever heated, or this is
    //    a fresh session): ask the loaded filament. get_active_material() is the
    //    shared active-slot -> external-spool chain the sidebar's preheat uses;
    //    the presenter has no slot context of its own to key off.
    if (target <= 0) {
        if (auto material = helix::get_active_material();
            material && material->material_info.nozzle_min > 0) {
            target = material->material_info.nozzle_min;
        }
    }

    // 3. Still nothing known: the shared load-preheat default rather than a new
    //    number invented here.
    if (target <= 0) {
        target = app_constants::ams::kDefaultLoadPreheatTemp;
    }

    // A latch or material temp below min_extrude_temp would heat to a nozzle
    // Klipper still refuses to extrude from, and the poll would then dispatch
    // into a rejection.
    return std::max(target, floor_c);
}

void RecoveryModalPresenter::begin_preheat(const std::string& gcode, const std::string& tag,
                                           const std::string& label) {
    const int target = resolve_preheat_target();

    // A second tap replaces the first: only one recovery may be in flight, and
    // the newest choice is the one the user meant.
    clear_preheat();

    pending_gcode_ = gcode;
    pending_tag_ = tag;
    pending_label_ = label;
    pending_target_c_ = target;
    polls_remaining_ =
        std::max<int32_t>(1, static_cast<int32_t>(preheat_budget_ms_ / kPreheatPollMs));

    if (auto* c = get_temperature_controller()) {
        c->set_target(helix::HeaterType::Nozzle, static_cast<double>(target),
                      {.toast = false, .keep_previous_hot = true});
    }

    preheat_timer_ = lv_timer_create(preheat_timer_cb, kPreheatPollMs, this);
    // The wait is bounded by counting polls rather than by wall clock, so the
    // budget cannot be stretched by a stalled main loop. One repeat MORE than
    // polls_remaining_ so poll_preheat() always ends the wait itself — were LVGL
    // to exhaust the count first it would delete the timer under preheat_timer_.
    lv_timer_set_repeat_count(preheat_timer_, polls_remaining_ + 1);

    // The modal closed on the tap, so this is the only acknowledgement the user
    // gets that their choice was accepted rather than ignored.
    NOTIFY_INFO(lv_tr("Heating to {} before {}..."), helix::units::format_display_temp(target),
                label);
    spdlog::info("[RecoveryModal] Nozzle at {}C is below min_extrude; preheating to {}C "
                 "before {} ({})",
                 nozzle_current_c(), target, tag, gcode);
}

void RecoveryModalPresenter::poll_preheat() {
    if (nozzle_current_c() >= (pending_target_c_ - kTempThresholdC)) {
        const std::string gcode = pending_gcode_;
        const std::string tag = pending_tag_;
        const int reached = nozzle_current_c();
        clear_preheat();
        spdlog::info("[RecoveryModal] Nozzle reached {}C; running deferred recovery {} ({})",
                     reached, tag, gcode);
        dispatch_recovery(gcode, tag);
        return;
    }

    if (--polls_remaining_ > 0) {
        return;
    }

    // Bounded: a heater that never arrives (thermistor fault, MCU shutdown, the
    // user cancelling the heat elsewhere) must not leave a recovery armed
    // forever, and must not fire it cold either.
    const std::string tag = pending_tag_;
    const std::string label = pending_label_;
    const int target = pending_target_c_;
    const int current = nozzle_current_c();
    clear_preheat();

    spdlog::error("[RecoveryModal] Preheat to {}C timed out at {}C after {}s; abandoning {}",
                  target, current, preheat_budget_ms_ / 1000, tag);
    NOTIFY_ERROR(lv_tr("Nozzle did not reach {} — {} canceled"),
                 helix::units::format_display_temp(target), label);
}

void RecoveryModalPresenter::cancel_preheat_timer() {
    if (preheat_timer_ && lv_is_initialized()) {
        helix::ui::lv_timer_cancel_safe(preheat_timer_);
    }
    preheat_timer_ = nullptr;
}

void RecoveryModalPresenter::clear_preheat() {
    cancel_preheat_timer();
    pending_gcode_.clear();
    pending_tag_.clear();
    pending_label_.clear();
    pending_target_c_ = 0;
    polls_remaining_ = 0;
}

void RecoveryModalPresenter::preheat_timer_cb(lv_timer_t* timer) {
    auto* self = static_cast<RecoveryModalPresenter*>(lv_timer_get_user_data(timer));
    if (self) {
        self->poll_preheat();
    }
}

} // namespace helix::ui
