// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_error_router.h"

#include "ui_modal.h"
#include "ui_notification.h"
#include "ui_toast_manager.h"

#include "abort_manager.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "error_classify.h"
#include "error_event.h"
#include "error_modal_view.h"
#include "fault_surface_correlation.h"
#include "filament_sensor_manager.h"
#include "firmware_fault_codes.h"
#include "gcode_response_lines.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "klipper_error_table.h"
#include "lvgl.h"
#include "moonraker_error.h"
#include "moonraker_types.h"
#include "print_control_buttons.h"
#include "printer_discovery.h"
#include "printer_event_journal.h"
#include "printer_print_state.h"
#include "printer_recovery_service.h"
#include "printer_state.h"
#include "recovery_modal_presenter.h"
#include "rpc_error_correlation.h"
#include "runout_surface_ownership.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <string>
#include <vector>

namespace helix {

namespace {

constexpr const char* kNotifyHandlerName = "gcode_error_notifier";
constexpr const char* kReplayObserverName = "gcode_store_replay";
constexpr const char* kFaultNotifyHandlerName = "fault_raise_notifier";

/// Moonraker notify frames carry their payload as the first element of a
/// params array; a frame without a non-empty one has nothing to read.
const nlohmann::json* first_notify_param(const nlohmann::json& msg) {
    const nlohmann::json* params = helix::json_util::find_array(msg, "params");
    if (!params || params->empty()) {
        return nullptr;
    }
    return &(*params)[0];
}

/// How long a coded raise displaces a pending prose copy of the same fault.
/// The firmware pushes the pair within milliseconds, so this only has to
/// outlive the 150ms hold of the prose presentation.
constexpr double kDisplacedProseWindowSeconds = 2.0;

/// The one recovery action that does NOT run through execute_gcode: key298's
/// rpi-MCU-bridge bounce goes via PrinterRecoveryService and so carries an
/// empty gcode. Matched on the tag the error table stamps, because an empty
/// gcode alone is not a reliable signal — see present_recover_toast().
constexpr const char* kKey298RecoverTag = printer::kKlipperErrorRecoveryServiceTag;

/// How long a claimed RPC report waits for the router's own explanation of
/// the same refusal before the caller's report runs after all. Matches the
/// RPC correlation window: both channels leave Klipper together.
constexpr uint32_t kRpcReportClaimMs = 1500;

/// How long a recover toast stays tappable. Longer than a plain toast: the
/// user has to read the fault and decide, not just notice it.
constexpr uint32_t kRecoverToastMs = 15000;

/// A toast for a runout the runout dialog on screen already explains would
/// cover that dialog, which is the account of it.
bool runout_dialog_explains(const ErrorEvent& e, PresentAs how) {
    if ((how != PresentAs::TOAST && how != PresentAs::TOAST_WITH_RECOVER) || e.runout_lane < 0 ||
        !FilamentSensorManager::instance().runout_explained(e.runout_lane)) {
        return false;
    }
    spdlog::info("[GcodeError] Runout dialog explains lane {} - no toast: {}", e.runout_lane,
                 e.detail);
    return true;
}

/// Owns one recover toast's action for as long as the toast can be tapped.
/// See present_recover_toast() for why this is heap-allocated with a timer
/// reaper rather than parked on the router.
struct RecoverToastCtx {
    IMoonrakerAPI* api = nullptr;
    std::string gcode;
    std::string log_tag;
};

/// Replay age gate: a latched `!!` older than this in the gcode_store is
/// considered stale and is NOT re-surfaced on reconnect.
///
/// Sized to cover the legitimate case -- an error fired during a brief
/// WebSocket bounce or boot-autostart hiccup that the user genuinely
/// missed -- while not re-surfacing errors from before a restart (#991): a
/// minutes-old `[print_task_config]` error replayed after a UI restart on a
/// paused print is a blocking modal over the print panel that blocks
/// Resume. 30s comfortably spans a reconnect blip but is far below the
/// multi-minute gap a manual restart leaves.
constexpr double kReplayMaxAgeSeconds = 30.0;

/// gcode_store fetch depth on reconnect. The K2's box driver is chatty
/// (status polls every ~3s) so we need headroom to find a `!!` line.
constexpr int kReplayFetchCount = 50;

} // namespace

/// One held presentation's payload: the event to show, how to show it, and
/// the router to reach when the 150ms timer fires.
struct GcodeErrorRouter::DeferredCtx {
    GcodeErrorRouter* owner;
    ErrorEvent ev;
    PresentAs how;
    std::string short_form;
};

/// One claimed RPC report: the caller's report to run if the router's
/// explanation of `message` has not surfaced when the timer fires.
struct GcodeErrorRouter::ClaimCtx {
    GcodeErrorRouter* owner;
    std::string message;
    std::function<void()> report;
};

GcodeErrorRouter::GcodeErrorRouter(IMoonrakerAPI* api, IMoonrakerClient* client,
                                   helix::ui::RecoveryModalPresenter& presenter)
    : api_(api), client_(client), presenter_(presenter) {
    // Callers ask this on the main thread, where the router is built and
    // destroyed, so `this` outlives every call.
    rpc_error_correlation::set_broadcast_claimant(
        this, [this](const std::string& message, std::function<void()>& report) {
            return claim_rpc_report(message, report);
        });

    if (!client_) {
        spdlog::warn("[GcodeErrorRouter] Null client -- handlers not registered");
        return;
    }

    // [L072] Both registrations run on the WS thread. MoonrakerClient
    // copies the callback list under lock and invokes outside it, so
    // unregister_method_callback / remove_connected_observer in our dtor
    // do NOT block in-flight invocations. lifetime_.bg_cb wraps the
    // delivery: when the WS thread fires the wrapper, it queues `fn` to
    // the main thread with a generation snapshot; on main-thread dispatch
    // the gen is re-checked, so a callback that fires after the dtor
    // invalidates `lifetime_` is silently dropped.
    client_->register_method_callback(
        "notify_gcode_response", kNotifyHandlerName,
        lifetime_.bg_cb("GcodeErrorRouter::on_notify",
                        [this](const nlohmann::json& msg) { on_notify_gcode_response(msg); }));

    // Reconnect replay. Fires on WS open + Klippy ready transitions.
    // bg_cb takes a 0-arg callback fine -- the lambda below doesn't need
    // arguments; the wrapper just defers and gen-checks.
    client_->add_connected_observer(
        kReplayObserverName,
        lifetime_.bg_cb("GcodeErrorRouter::on_connected", [this]() { on_connected(); }));

    // Standing faults. notify_status_update delivers the status delta on the
    // WS thread, several times a second on every printer. Only frames carrying
    // a fault object are deferred to main, trimmed to that object, where
    // reading printer state and presenting are safe.
    auto deliver =
        lifetime_.bg_cb("GcodeErrorRouter::on_status_update",
                        [this](const nlohmann::json& msg) { on_notify_status_update(msg); });
    standing_notify_id_ =
        client_->register_notify_update([deliver](const nlohmann::json& msg) mutable {
            const nlohmann::json* first = first_notify_param(msg);
            if (first == nullptr) {
                return;
            }
            nlohmann::json subset = faultcodes::fault_status_subset(*first);
            if (!subset.empty()) {
                deliver(nlohmann::json{{"params", nlohmann::json::array({std::move(subset)})}});
            }
        });

    // Raise notifications: the fault-code firmware pushes every raise as it
    // happens, on a method the provider table names. Registered
    // unconditionally from the table -- a method that never fires on this
    // printer is one idle map entry, and the handler gates on the capability
    // before surfacing anything, so discovery (which arrives after
    // construction) is not needed to spell them.
    for (const auto& method : faultcodes::notification_methods()) {
        client_->register_method_callback(
            method, kFaultNotifyHandlerName,
            lifetime_.bg_cb(
                "GcodeErrorRouter::on_notify_fault",
                [this, method](const nlohmann::json& msg) { on_notify_fault(method, msg); }));
    }
}

GcodeErrorRouter::~GcodeErrorRouter() {
    rpc_error_correlation::clear_broadcast_claimant(this);
    // A claimed report still waiting belongs to a printer scope that is going
    // away; it is dropped with the router.
    for (lv_timer_t* timer : pending_claims_) {
        delete static_cast<ClaimCtx*>(lv_timer_get_user_data(timer));
        lv_timer_delete(timer);
    }
    pending_claims_.clear();

    // Held presentations carry a pointer back to this router; cancel every
    // still-pending one so a fire after teardown cannot reach freed members.
    for (lv_timer_t* timer : pending_deferred_) {
        delete static_cast<DeferredCtx*>(lv_timer_get_user_data(timer));
        lv_timer_delete(timer);
    }
    pending_deferred_.clear();

    // Erase the map entries so no NEW invocations start after this point.
    // In-flight invocations (already past the map lookup, queued for dispatch)
    // are handled by lifetime_'s generation guard -- see the bg_cb usage in
    // the ctor. lifetime_ destructs after this body returns and invalidates
    // all outstanding tokens, so any deferred body that lands on main after
    // the unregister is silently dropped.
    if (client_) {
        client_->unregister_method_callback("notify_gcode_response", kNotifyHandlerName);
        client_->remove_connected_observer(kReplayObserverName);
        for (const auto& method : faultcodes::notification_methods()) {
            client_->unregister_method_callback(method, kFaultNotifyHandlerName);
        }
        if (standing_notify_id_ != kInvalidSubscriptionId) {
            client_->unsubscribe_notify_update(standing_notify_id_);
        }
    }
}

bool GcodeErrorRouter::should_surface_replay(double entry_time, double now) {
    // Unavailable/zero timestamp: age cannot be positively determined.
    // Never suppress a possibly-fresh error on missing data: surface it (the
    // live `!!` path is unaffected by this gate regardless).
    if (entry_time <= 0.0)
        return true;

    const double age = now - entry_time;
    // Clock skew or an entry stamped in the (apparent) future reads as a
    // negative age; treat as fresh rather than silently suppressing.
    if (age <= kReplayMaxAgeSeconds)
        return true;

    spdlog::debug("[GcodeError replay] Skipping stale `!!` (age {:.0f}s)", age);
    return false;
}

// clean_error_text() lives in gcode_error_text.cpp — split out so the ESP32
// firmware slice links it without this TU's error-routing dependency web.

std::string GcodeErrorRouter::truncate_for_toast(std::string text) {
    // The toast wraps, so a macro's refusal arrives whole, instruction and
    // all ("... run G28 deliberately before changing tools."). The cap only
    // bounds a runaway line to a few wrapped lines and keeps the text inside
    // the notification history's fixed-size row. The cut backs off to a
    // UTF-8 lead byte so it never splits a codepoint.
    constexpr const char* kEllipsis = "...";
    if (text.size() <= kToastTextMaxBytes) {
        return text;
    }
    size_t cut = kToastTextMaxBytes - std::char_traits<char>::length(kEllipsis);
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    text.resize(cut);
    text += kEllipsis;
    return text;
}

// Cross-source dedup lookup, kept in ONE normalization on both sides.
//
// MoonrakerRequestTracker::route_response() records the RAW Klipper-supplied
// `error.message`, so the identity we look up is `raw_detail` — Klipper's
// own wording. Matching on `detail` alone misses every message the wording
// table rewords ("Must home axis first" reads as a cause and a fix), which
// double-toasts a single rejection.
//
// `detail` stays as a fallback for classifiers that leave `raw_detail` empty
// (the AMS backends, whose detail already IS the raw text). The match remains
// exact-string on both arms — see include/rpc_error_correlation.h for why
// substring matching is deliberately avoided.
//
// A command refusal is never "already reported": its caller hands its own
// report to this router instead (report_unless_explained).
static bool already_reported_via_rpc(const ErrorEvent& ev) {
    if (ev.command_refusal)
        return false;
    if (!ev.raw_detail.empty() && rpc_error_correlation::was_recently_handled(ev.raw_detail))
        return true;
    return rpc_error_correlation::was_recently_handled(ev.detail);
}

ClassifyContext GcodeErrorRouter::current_classify_context() {
    // Main thread only: these synchronous getters read printer state.
    ClassifyContext ctx;
    ctx.is_paused = get_printer_state().is_paused();
    // RAW_PRINT_STATE_OK: classifiers offer resume/retry actions off this flag.
    // A failure inside a host-side pre-start block is PrintPreparationManager's
    // to report, and claiming a print is running would offer a Resume that has
    // nothing to resume.
    const PrintJobState job = get_printer_state().print_state().get_print_job_state();
    ctx.is_printing = job == PrintJobState::PRINTING;
    ctx.is_job_paused = job == PrintJobState::PAUSED;
    ctx.hw = &get_printer_state().get_discovery();
    ctx.interrupt_requested = AbortManager::instance().interrupted_a_command();
    return ctx;
}

bool GcodeErrorRouter::explains_rpc_error(const std::string& message) const {
    auto* backend = AmsState::instance().get_backend();
    if (!backend)
        return false;
    // Klipper mirrors a gcode.script rejection onto the console as `!! <message>`;
    // this is the line process_line will classify when that copy arrives.
    const auto ev = backend->classify_error("!! " + message, current_classify_context());
    return ev && ev->command_refusal && decide_presentation(*ev) != PresentAs::NONE;
}

bool GcodeErrorRouter::claim_rpc_report(const std::string& message, std::function<void()>& report) {
    if (!explains_rpc_error(message))
        return false;
    // process_line records the refusal's raw wording when it presents it, and
    // that wording is this RPC error's message.
    auto* cctx = new ClaimCtx{this, message, std::move(report)};
    auto* t = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* c = static_cast<ClaimCtx*>(lv_timer_get_user_data(timer));
            // c->owner is alive: the dtor cancels every pending claim.
            GcodeErrorRouter* r = c->owner;
            if (!fault_surface_correlation::was_recently_surfaced(c->message)) {
                spdlog::warn("[GcodeError] Explanation never surfaced; caller reports: {}",
                             c->message);
                if (c->report)
                    c->report();
            }
            r->pending_claims_.erase(
                std::remove(r->pending_claims_.begin(), r->pending_claims_.end(), timer),
                r->pending_claims_.end());
            delete c;
            lv_timer_delete(timer);
        },
        kRpcReportClaimMs, cctx);
    lv_timer_set_repeat_count(t, 1);
    pending_claims_.push_back(t);
    return true;
}

PresentAs decide_presentation(const ErrorEvent& e) {
    const bool has_recover = !e.recovery_actions.empty();
    if (e.severity == ErrorSeverity::CRITICAL)
        return has_recover ? PresentAs::MODAL_WITH_RECOVER : PresentAs::MODAL;
    if (e.severity == ErrorSeverity::WARNING)
        return has_recover ? PresentAs::TOAST_WITH_RECOVER : PresentAs::TOAST;
    return PresentAs::NONE; // INFO not surfaced in L0
}

void GcodeErrorRouter::present_recovery_modal(const ErrorEvent& e) {
    if (e.command_refusal) {
        // It answers the command just sent: an identical refusal the user
        // dismissed earlier must not hide this one.
        presenter_.forget_handled_fault();
    }
    presenter_.present(e);
}

bool dialog_restates_shown_cause(const ErrorEvent& e, PresentAs how) {
    // Only a dialog stands a dialog down, never a toast. A dialog with recovery
    // actions always opens: the cause's dialog may not have offered them.
    if (how != PresentAs::MODAL || e.command_refusal)
        return false;
    return fault_surface_correlation::modal_recently_surfaced_within(e.detail) ||
           fault_surface_correlation::modal_recently_surfaced_within(e.raw_detail);
}

RecoverDispatch decide_recover_dispatch(const ErrorEvent& e) {
    if (e.recovery_actions.empty())
        return RecoverDispatch::PLAIN_TOAST;

    const RecoveryAction& action = e.recovery_actions.front();

    // A toast carries exactly ONE action button and has no preheat gate. Two
    // shapes therefore cannot be rendered faithfully here and go to the
    // recovery modal instead, which builds a button per action and owns the
    // preheat-then-send path (#1193):
    //   - several actions: a toast would silently drop all but the first
    //   - an action needing a hot nozzle: firing it cold fails exactly the way
    //     the operation that raised the error did
    if (e.recovery_actions.size() > 1 || action.needs_hot_nozzle)
        return RecoverDispatch::ESCALATE_TO_MODAL;

    // key298 -- rpi MCU bridge daemon shutdown. firmware_restart alone can't
    // recover; PrinterRecoveryService bounces klipper_mcu via the platform
    // recovery script. Recognised by its log_tag rather than by its empty
    // gcode, because an empty gcode legitimately means "dismiss".
    if (action.log_tag == kKey298RecoverTag)
        return RecoverDispatch::RECOVERY_SERVICE;

    // No gcode and no service behind it: nothing to run, so no button.
    if (action.gcode.empty())
        return RecoverDispatch::PLAIN_TOAST;

    return RecoverDispatch::GCODE;
}

bool GcodeErrorRouter::present_recover_toast(const ErrorEvent& e) {
    const RecoverDispatch how = decide_recover_dispatch(e);

    if (how == RecoverDispatch::ESCALATE_TO_MODAL) {
        spdlog::debug("[GcodeError] Escalating WARNING+recover to modal ({} actions)",
                      e.recovery_actions.size());
        present_recovery_modal(e);
        return true;
    }

    // Nothing runnable, or no actions at all: surface the fault as a plain
    // toast rather than a button that silently does nothing. Deliberately NOT
    // returning false, which would leave the WARNING unshown entirely.
    if (how == RecoverDispatch::PLAIN_TOAST) {
        spdlog::warn("[GcodeError] Recovery action has nothing to run; plain toast for: {}",
                     e.detail);
        present_deferred(e, PresentAs::TOAST);
        return true;
    }

    if (!api_)
        return false; // No API client -> recovery would be a no-op; nothing actionable to show.

    const RecoveryAction& action = e.recovery_actions.front();

    if (how == RecoverDispatch::RECOVERY_SERVICE) {
        IMoonrakerAPI* api = api_;
        ToastManager::instance().show_with_action(
            ToastSeverity::ERROR, truncate_for_toast(e.detail).c_str(), action.label.c_str(),
            [](void* ud) {
                auto* a = static_cast<IMoonrakerAPI*>(ud);
                if (!a)
                    return;
                spdlog::info("[GcodeError] User tapped Recover for key298");
                PrinterRecoveryService recovery(a);
                recovery.recover(
                    [](RecoveryOutcome) { spdlog::info("[Recovery] Auto-recovery initiated"); },
                    [](const MoonrakerError& err) {
                        spdlog::error("[Recovery] Auto-recovery failed: {}", err.message);
                        // The callback can run on the WebSocket thread; lv_tr is
                        // main-thread only.
                        helix::ui::run_on_main("error_toast", [err]() {
                            ToastManager::instance().show(
                                ToastSeverity::ERROR,
                                fmt::format(fmt::runtime(lv_tr("Recovery failed: {}")),
                                            err.localized_message())
                                    .c_str(),
                                6000);
                        });
                    });
            },
            api, /*duration_ms=*/kRecoverToastMs);
        return true;
    }

    // ToastManager's action callback takes a bare void* and never frees it,
    // and it only runs if the user taps -- so a per-toast heap context needs
    // its own reaper or every toast that simply expires leaks one. A one-shot
    // timer outliving the toast frees it exactly once. Both run on the main
    // thread, so the tap and the reaper cannot race.
    auto* ctx = new RecoverToastCtx{api_, action.gcode, action.log_tag};
    ToastManager::instance().show_with_action(
        ToastSeverity::ERROR, truncate_for_toast(e.detail).c_str(), action.label.c_str(),
        [](void* ud) {
            auto* c = static_cast<RecoverToastCtx*>(ud);
            if (!c || !c->api)
                return;
            spdlog::info("[GcodeError] User tapped recovery '{}' -> {}", c->log_tag, c->gcode);
            const std::string tag = c->log_tag;
            c->api->execute_gcode(
                c->gcode, [tag]() { spdlog::info("[Recovery] {} completed", tag); },
                [tag](const MoonrakerError& err) {
                    spdlog::error("[Recovery] {} failed: {}", tag, err.message);
                    // The callback can run on the WebSocket thread; the toast is main-thread only.
                    helix::ui::run_on_main("error_toast", [err]() {
                        ToastManager::instance().show(
                            ToastSeverity::ERROR,
                            fmt::format(fmt::runtime(lv_tr("Recovery failed: {}")),
                                        err.localized_message())
                                .c_str(),
                            6000);
                    });
                },
                IMoonrakerAPI::kAmsOperationTimeoutMs);
        },
        ctx, /*duration_ms=*/kRecoverToastMs);

    auto* reaper = lv_timer_create(
        [](lv_timer_t* t) {
            delete static_cast<RecoverToastCtx*>(lv_timer_get_user_data(t));
            lv_timer_delete(t);
        },
        kRecoverToastMs + 5000, ctx);
    lv_timer_set_repeat_count(reaper, 1);
    return true;
}

void GcodeErrorRouter::present_deferred(const ErrorEvent& e, PresentAs how) {
    // Held presentation -- gives correlated copies of the same fault a chance
    // to land first and make this one redundant at fire time: a caller-handled
    // RPC error response, or (on a fault-code firmware) the coded raise whose
    // wording replaces the console prose. Plain toasts always take this path
    // for the RPC window; on a fault-code firmware uncoded console lines take
    // it whatever their severity.
    auto* dctx = new DeferredCtx{this, e, how, truncate_for_toast(e.detail)};
    auto* dt = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* c = static_cast<DeferredCtx*>(lv_timer_get_user_data(timer));
            // c->owner is alive: the dtor cancels every pending timer before
            // the member state goes away.
            GcodeErrorRouter* r = c->owner;
            if (already_reported_via_rpc(c->ev)) {
                spdlog::info("[GcodeError] Suppressing held `!!` presentation "
                             "(caller-handled RPC error arrived after): {}",
                             c->ev.detail);
            } else if (r->prose_twin_displaced(c->ev.raw_detail)) {
                spdlog::info("[GcodeError] Suppressing held prose presentation "
                             "(coded raise carries our wording): {}",
                             c->ev.detail);
            } else if (runout_dialog_explains(c->ev, c->how)) {
                // The dialog came up inside the hold.
            } else {
                r->show_deferred(c->ev, c->how, c->short_form);
            }
            r->pending_deferred_.erase(
                std::remove(r->pending_deferred_.begin(), r->pending_deferred_.end(), timer),
                r->pending_deferred_.end());
            delete c;
            lv_timer_delete(timer);
        },
        150, dctx);
    lv_timer_set_repeat_count(dt, 1);
    pending_deferred_.push_back(dt);
}

void GcodeErrorRouter::show_deferred(const ErrorEvent& e, PresentAs how,
                                     const std::string& short_form) {
    switch (how) {
    case PresentAs::MODAL:
        // CRITICAL without a recovery action -- see helix::ui::modal_title_for().
        ui_notification_printer_fault(helix::ui::modal_title_for(e), e.detail.c_str());
        helix::runout_ownership::note_fault_alert(e, helix::ui::modal_title_for(e));
        break;
    case PresentAs::MODAL_WITH_RECOVER:
        present_recovery_modal(e);
        break;
    case PresentAs::TOAST_WITH_RECOVER:
        if (!present_recover_toast(e))
            return; // nothing was shown; do not count it
        break;
    case PresentAs::TOAST:
        if (e.notice) {
            if (e.title.empty())
                ui_notification_warning(short_form.c_str());
            else
                ui_notification_warning(e.title.c_str(), short_form.c_str());
            break;
        }
        // A classifier that named the fault leads with that name.
        ui_notification_error(e.title.empty() ? lv_tr("Klipper Error") : e.title.c_str(),
                              short_form.c_str(), /*modal=*/false);
        break;
    case PresentAs::NONE:
        return;
    }
    last_deferred_shown_ = e.code.empty() ? e.detail : e.code;
    ++deferred_shown_count_;
}

void GcodeErrorRouter::displace_prose_twin(const std::string& message) {
    const double now = wall_now_s();
    displaced_prose_.erase(std::remove_if(displaced_prose_.begin(), displaced_prose_.end(),
                                          [now](const auto& entry) {
                                              return now - entry.first >
                                                     kDisplacedProseWindowSeconds;
                                          }),
                           displaced_prose_.end());
    displaced_prose_.emplace_back(now, message);
}

bool GcodeErrorRouter::prose_twin_displaced(const std::string& raw) const {
    const double now = wall_now_s();
    for (const auto& [raised_at, message] : displaced_prose_) {
        if (now - raised_at <= kDisplacedProseWindowSeconds && message == raw) {
            return true;
        }
    }
    return false;
}

void GcodeErrorRouter::process_line(const std::string& line, bool firmware_reported) {
    if (line.empty())
        return;

    // process_line runs on the MAIN thread (the ctor's lifetime_.bg_cb wrapper
    // defers the notify body to main), so reading printer state is safe.
    const ClassifyContext ctx = current_classify_context();

    // Ask the active AMS backend first (domain-aware), then any firmware that
    // reports faults as structured codes, else the generic classifier.
    // get_backend() may return nullptr -- guarded.
    std::optional<ErrorEvent> ev;
    bool prose_line = false;
    if (auto* backend = AmsState::instance().get_backend())
        ev = backend->classify_error(line, ctx);
    // Firmware that reports structured fault codes gets asked before the
    // phrase-based classifier: a code is a stable identity, the sentence is not.
    if (!ev)
        ev = faultcodes::classify(get_printer_state().get_discovery(), line, ctx);
    if (!ev) {
        ev = error_classify::classify(line, ctx);
        // Nobody claimed the line but the phrase classifier: this is the
        // firmware's own prose, possibly the code-stripped console copy of a
        // fault the same firmware also pushes coded (see the hold below).
        prose_line = ev.has_value();
    }
    if (!ev)
        return;
    if (ev->leftover) {
        spdlog::info("[GcodeError] Not surfacing a fault left over from an ended job: {}", line);
        return;
    }

    // Every classifier's detail reaches the user, and a backend or an unknown
    // fault code passes the firmware's text through verbatim, so an envelope in
    // it is decoded once here. raw_detail keeps the firmware's wording for the
    // cross-channel dedup.
    if (std::string decoded = decode_firmware_error_text(ev->detail); decoded != ev->detail) {
        if (ev->raw_detail.empty()) {
            ev->raw_detail = ev->detail;
        }
        ev->detail = std::move(decoded);
    }

    // A fault the firmware itself reported -- standing in its list, or pushed
    // as a raise -- is current by definition: the INFO suppression exists for
    // chatty console lines, so such a fault surfaces at least as a toast.
    if (firmware_reported && ev->severity == ErrorSeverity::INFO) {
        ev->severity = ErrorSeverity::WARNING;
    }

    spdlog::log(ev->notice ? spdlog::level::info : spdlog::level::err,
                "[GcodeError] sev={} src={} code={}{}: {}", static_cast<int>(ev->severity),
                static_cast<int>(ev->source), ev->code.empty() ? "-" : ev->code,
                ev->notice ? " notice" : "", ev->detail);
    // Support threads need the firmware's exact line, which worded text replaces.
    if (!ev->raw_detail.empty() && ev->raw_detail != ev->detail) {
        spdlog::log(ev->notice ? spdlog::level::info : spdlog::level::err,
                    "[GcodeError] firmware said: {}", ev->raw_detail);
    }

    // Release an optimistic Pause/Resume spinner. A RESUME macro can refuse by
    // printing `!!` and returning normally, so the gcode.script RPC still
    // answers `ok` and the dispatch error path never runs; the button would
    // otherwise sit disabled on "Resuming..." until the backstop. The buttons
    // decide whether this error ended the action. Deliberately BEFORE the
    // RPC-dedup return below: that suppression is about avoiding a duplicate
    // *toast*, not about whether the command failed. A notice reports no
    // failure, so it leaves a pending action alone.
    if (!ev->notice) {
        ui::PrintControlButtons::instance().notify_printer_error(ev->detail);
    }

    // Cross-source dedup: when an RPC caller triggered the gcode that
    // emitted this error, the caller's error_cb already surfaced a
    // contextual toast. Skipping our generic surfacing avoids double-
    // notification for the same root cause. (The deferred-toast path
    // re-checks at fire time for late-arriving RPC responses.)
    if (already_reported_via_rpc(*ev)) {
        spdlog::info("[GcodeError] Suppressing duplicate (RPC-handled): {}", ev->detail);
        return;
    }

    const PresentAs how = decide_presentation(*ev);
    if (how == PresentAs::NONE) {
        // INFO is not surfaced in L0. Returning here rather than falling into
        // the switch keeps record_surfaced() below meaning "the user saw this"
        // -- recording an event we never showed would make the bridge stand
        // down on a fault that is genuinely on nobody's screen.
        return;
    }

    // AmsErrorBridge's last-resort fallback may already have toasted this exact
    // fault off the AmsAction::ERROR edge -- the reverse of the ordering the
    // bridge itself guards against. Only the toast arms defer to it: a modal
    // carries the recovery actions, so standing it down because a transient
    // toast got there first would drop the only actionable thing on screen.
    // The same check stands down a toast that only wraps one already shown,
    // such as "Filament change error: <the cause just toasted>".
    // Checked BEFORE record_surfaced() below, so our own record can never
    // suppress the presentation that wrote it.
    if ((how == PresentAs::TOAST || how == PresentAs::TOAST_WITH_RECOVER) &&
        (fault_surface_correlation::was_recently_surfaced_within(ev->detail) ||
         fault_surface_correlation::was_recently_surfaced_within(ev->raw_detail))) {
        spdlog::info("[GcodeError] Suppressing duplicate toast (already surfaced): {}", ev->detail);
        return;
    }
    const bool modal_arm = how == PresentAs::MODAL || how == PresentAs::MODAL_WITH_RECOVER;
    if (dialog_restates_shown_cause(*ev, how)) {
        spdlog::info("[GcodeError] Suppressing duplicate dialog (already surfaced): {}",
                     ev->detail);
        return;
    }

    // Not recorded as surfaced: every head's runout shares one detail text,
    // and another head's runout must still reach the screen.
    if (runout_dialog_explains(*ev, how)) {
        return;
    }

    bool surfaced = true;
    // Plain toasts are always held for the RPC-correlation window. On a
    // fault-code firmware an uncoded console line is held whatever its
    // severity: the coded raise of the same fault follows within
    // milliseconds, and its wording -- ours, translated -- is the one to
    // show. The generic classifier makes such a line CRITICAL while a print
    // runs (the immediate-modal case), so the hold has to cover the modal
    // arms too, not just toasts.
    const bool coded_twin_may_follow =
        prose_line && ev->code.empty() &&
        faultcodes::firmware_sends_prose_twins(get_printer_state().get_discovery());
    if (how == PresentAs::TOAST || coded_twin_may_follow) {
        // Claimed here, not when the 150ms timer fires: AmsErrorBridge's
        // deferred re-check runs one UpdateQueue tick after the ERROR edge and
        // would otherwise find nothing recorded and toast on top of a toast
        // that is already scheduled.
        present_deferred(*ev, how);
    } else {
        switch (how) {
        case PresentAs::MODAL:
            // CRITICAL without a recovery action -- see helix::ui::modal_title_for().
            ui_notification_printer_fault(helix::ui::modal_title_for(*ev), ev->detail.c_str());
            helix::runout_ownership::note_fault_alert(*ev, helix::ui::modal_title_for(*ev));
            break;
        case PresentAs::MODAL_WITH_RECOVER:
            present_recovery_modal(*ev);
            break;
        case PresentAs::TOAST_WITH_RECOVER:
            surfaced = present_recover_toast(*ev);
            break;
        case PresentAs::TOAST:
        case PresentAs::NONE:
            break; // unreachable -- both are handled above
        }
    }

    if (!surfaced)
        return;

    // Claim this fault. AmsErrorBridge's fallback cannot see a toast, nor the
    // plain modal above -- neither goes through RecoveryModalPresenter -- so
    // this record is the only signal that stops it adding a second
    // notification for the fault just shown. Both spellings are recorded: the
    // bridge holds the backend's operation_detail, which matches Klipper's raw
    // wording, while the wording table may have reworded `detail`.
    // A held presentation has not reached the screen yet, so it does not count
    // as a dialog that can stand down a later one.
    const bool shown_as_modal = modal_arm && !coded_twin_may_follow;
    fault_surface_correlation::record_surfaced(ev->detail, shown_as_modal);
    if (ev->raw_detail != ev->detail) {
        fault_surface_correlation::record_surfaced(ev->raw_detail, shown_as_modal);
    }
    // The third spelling: the line as the script's RPC error reads it, which is
    // where a backend that failed on that error takes its operation_detail.
    if (const std::string rpc = MoonrakerError::friendly_error_line(line);
        rpc != ev->detail && rpc != ev->raw_detail) {
        fault_surface_correlation::record_surfaced(rpc, shown_as_modal);
    }
}

void GcodeErrorRouter::on_notify_gcode_response(const nlohmann::json& msg) {
    for_each_gcode_response_line(msg, [this](const std::string& line) { process_line(line); });
}

void GcodeErrorRouter::on_notify_status_update(const nlohmann::json& msg) {
    const nlohmann::json* first = first_notify_param(msg);
    if (first == nullptr || !first->is_object()) {
        return;
    }
    const nlohmann::json& status = *first;

    const auto standing =
        faultcodes::read_standing_faults(get_printer_state().get_discovery(), status);
    if (!standing) {
        // The frame said nothing about faults: a delta that omits the fault
        // object is silence, not "all cleared".
        return;
    }

    std::set<std::string> next(standing->begin(), standing->end());
    for (const auto& line : next) {
        if (standing_fault_lines_.count(line) == 0) {
            ++standing_fed_count_;
            process_line(line, /*firmware_reported=*/true);
        }
    }
    // Lines that vanished leave the set, so a re-raised fault surfaces again.
    standing_fault_lines_ = std::move(next);
}

void GcodeErrorRouter::on_notify_fault(const std::string& method, const nlohmann::json& msg) {
    const nlohmann::json* first = first_notify_param(msg);
    if (first == nullptr) {
        return;
    }
    const auto note = faultcodes::read_fault_notification(method, *first);
    if (!note) {
        return;
    }
    // The method name is provider-unique, so arrival implies the firmware
    // pushes codes; the discovery gate still matters because discovery can
    // disagree (late arrival, capability lost across a restart), and without
    // it the coded line would fall to the generic classifier and surface raw.
    if (!faultcodes::firmware_reports_fault_codes(get_printer_state().get_discovery())) {
        spdlog::debug("[GcodeError] Fault notification without the code capability: {}",
                      note->message);
        return;
    }
    // Our own RPC may have reported this raise already: its error response
    // carries the bare message (process_line's existing check covers the
    // coded spelling once it classifies).
    if (rpc_error_correlation::was_recently_handled(note->message)) {
        spdlog::info("[GcodeError] Suppressing fault notification (RPC-handled): {}",
                     note->message);
        return;
    }
    // Stand the console prose copy down: the firmware sends it code-stripped
    // -- exactly this message -- milliseconds before or after this raise, and
    // its held presentation re-checks at fire time. The fault_surface record
    // then covers BOTH channels of the same fault (status-list raise and
    // notification) with one presentation: whichever arrives first claims it,
    // the other reads it back and stands down.
    displace_prose_twin(note->message);
    fault_surface_correlation::record_surfaced(note->message);
    process_line(note->line, /*firmware_reported=*/true);
}

void GcodeErrorRouter::on_connected() {
    // A fresh connection re-surfaces standing faults: the subscription's
    // first full frame follows this, and every line it carries reads as new.
    // Klippy-ready transitions land here too, which is what re-surfaces a
    // persistent fault across a firmware restart.
    standing_fault_lines_.clear();

    if (!client_)
        return;
    // [L072] get_gcode_store's success callback fires on the WS thread when
    // Moonraker responds. The request tracker holds the callback for the
    // duration of the RPC, so a late response delivered after our dtor would
    // otherwise re-enter `this` on freed memory. bg_cb defers to main with
    // a generation guard.
    client_->get_gcode_store(
        kReplayFetchCount,
        lifetime_.bg_cb(
            "GcodeErrorRouter::replay_response",
            [this](const std::vector<GcodeStoreEntry>& entries) {
                // gcode_store is oldest-first; walk reverse for newest.
                for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
                    if (it->type != "response")
                        continue;
                    const std::string& raw = it->message;
                    if (raw.size() < 3 || raw[0] != '!' || raw[1] != '!')
                        continue;

                    const double now = wall_now_s();
                    if (!should_surface_replay(it->time, now)) {
                        // should_surface_replay logs the stale skip at debug.
                        return;
                    }
                    const double age = now - it->time;

                    {
                        std::lock_guard<std::mutex> lock(replay_mutex_);
                        if (it->time == last_replayed_time_) {
                            spdlog::debug("[GcodeError replay] Already replayed t={}", it->time);
                            return;
                        }
                        last_replayed_time_ = it->time;
                    }

                    // The same classification a live line gets, so a replayed
                    // fault reads with the same title and wording.
                    ClassifyContext replay_ctx;
                    replay_ctx.hw = &get_printer_state().get_discovery();
                    const auto ev = error_classify::classify(raw, replay_ctx);
                    if (!ev) {
                        return;
                    }

                    spdlog::info(
                        "[GcodeError replay] Surfacing prior `!!` (age {:.0f}s, code={}): {}", age,
                        ev->code.empty() ? "-" : ev->code, ev->detail);

                    // Replay is always modal -- the user was disconnected; a
                    // transient toast they can miss isn't enough on first
                    // reconnect. Modal dedup-by-title prevents the live
                    // notify_gcode_response (if Klippy re-emits) from
                    // duplicating.
                    ui_notification_printer_fault(helix::ui::modal_title_for(*ev),
                                                  ev->detail.c_str());
                    helix::runout_ownership::note_fault_alert(*ev, helix::ui::modal_title_for(*ev));
                    return;
                }
            }),
        [](const MoonrakerError& err) {
            spdlog::debug("[GcodeError replay] gcode_store query failed: {}", err.message);
        });
}

} // namespace helix
