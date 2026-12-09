// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_toast_manager.h"

#include "ui_breakpoint.h"
#include "ui_button.h"
#include "ui_icon_codepoints.h"
#include "ui_notification.h"
#include "ui_notification_history.h"
#include "ui_notification_manager.h"
#include "ui_panel_common.h"
#include "ui_row_text.h"
#include "ui_utils.h"

#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "notice.h"
#include "pending_startup_warnings.h"
#include "sound_manager.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <cstdlib>
#include <cstring>
#include <string>

using namespace helix;

namespace helix {
namespace ui {

void show_feature_unavailable_toast() {
    // Single shared, translatable copy reused across every excluded-subsystem
    // affordance on the ESP32 v1 build. See ui_toast_manager.h.
    ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Not yet available on this display"),
                                  3000);
}

} // namespace ui
} // namespace helix

// Animation durations — kept in sync with globals.xml anim_fast / anim_normal.
static constexpr int32_t kToastEntranceDurationMs = 200;
static constexpr int32_t kToastExitDurationMs = 150;
static constexpr int32_t kToastEntranceOffsetY = -30; // slide-down distance

ToastManager& ToastManager::instance() {
    static ToastManager instance;
    return instance;
}

ToastManager::~ToastManager() {
    if (!lv_is_initialized())
        return;
    for (auto& inst : active_) {
        if (inst.dismiss_timer)
            lv_timer_delete(inst.dismiss_timer);
    }
}

// ============================================================================
// Helpers
// ============================================================================

static const char* severity_to_string(ToastSeverity s) {
    switch (s) {
    case ToastSeverity::ERROR:
        return "error";
    case ToastSeverity::WARNING:
        return "warning";
    case ToastSeverity::SUCCESS:
        return "success";
    case ToastSeverity::INFO:
    default:
        return "info";
    }
}

static void severity_to_icon(ToastSeverity s, const char*& glyph, const char*& color_token) {
    switch (s) {
    case ToastSeverity::SUCCESS:
        glyph = helix::ui::icon::lookup_codepoint("check");
        color_token = "#success";
        break;
    case ToastSeverity::WARNING:
        glyph = helix::ui::icon::lookup_codepoint("triangle_exclamation");
        color_token = "#warning";
        break;
    case ToastSeverity::ERROR:
        glyph = helix::ui::icon::lookup_codepoint("triangle_exclamation");
        color_token = "#danger";
        break;
    case ToastSeverity::INFO:
    default:
        glyph = helix::ui::icon::lookup_codepoint("info_circle");
        color_token = "#info";
        break;
    }
    if (!glyph)
        glyph = "";
}

// Read an integer spacing constant from globals.xml (e.g. space_sm). Falls
// back to a sane default if the scope isn't registered yet.
static int32_t xml_int_const(const char* name, int32_t fallback) {
    const char* val = lv_xml_get_const_silent(nullptr, name);
    if (!val || !*val)
        return fallback;
    return static_cast<int32_t>(std::atoi(val));
}

// Toast stack width by breakpoint. Calibrated to hold ~50 chars of body text
// per line given the body font for each tier, so a typical message wraps to
// at most two lines. Smaller screens get near-full-width; larger screens get
// a fixed-ish card that floats in the top-right corner.
static int32_t toast_stack_width_for(UiBreakpoint bp) {
    switch (bp) {
    case UiBreakpoint::Micro:
    case UiBreakpoint::Tiny:
        return 400;
    case UiBreakpoint::Small:
        return 420;
    case UiBreakpoint::Medium:
        return 460;
    case UiBreakpoint::Large:
        return 500;
    case UiBreakpoint::XLarge:
        return 560;
    case UiBreakpoint::XXLarge:
    default:
        return 640;
    }
}

static int32_t compute_toast_stack_width() {
    UiBreakpoint bp = UiBreakpoint::Medium;
    if (auto* s = theme_manager_get_breakpoint_subject()) {
        bp = as_breakpoint(lv_subject_get_int(s));
    }
    return toast_stack_width_for(bp);
}

// ============================================================================
// Animations
// ============================================================================

void ToastManager::animate_entrance(lv_obj_t* toast) {
    if (!DisplaySettingsManager::instance().get_animations_enabled()) {
        lv_obj_set_style_translate_y(toast, 0, LV_PART_MAIN);
        lv_obj_set_style_opa(toast, LV_OPA_COVER, LV_PART_MAIN);
        return;
    }

    lv_obj_set_style_translate_y(toast, kToastEntranceOffsetY, LV_PART_MAIN);
    lv_obj_set_style_opa(toast, LV_OPA_TRANSP, LV_PART_MAIN);

    lv_anim_t slide_anim;
    lv_anim_init(&slide_anim);
    lv_anim_set_var(&slide_anim, toast);
    lv_anim_set_values(&slide_anim, kToastEntranceOffsetY, 0);
    lv_anim_set_duration(&slide_anim, kToastEntranceDurationMs);
    lv_anim_set_path_cb(&slide_anim, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&slide_anim, [](void* obj, int32_t value) {
        auto* o = static_cast<lv_obj_t*>(obj);
        lv_obj_set_style_translate_y(o, value, LV_PART_MAIN);
    });
    lv_anim_start(&slide_anim);

    lv_anim_t fade_anim;
    lv_anim_init(&fade_anim);
    lv_anim_set_var(&fade_anim, toast);
    lv_anim_set_values(&fade_anim, LV_OPA_TRANSP, LV_OPA_COVER);
    lv_anim_set_duration(&fade_anim, kToastEntranceDurationMs);
    lv_anim_set_path_cb(&fade_anim, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&fade_anim, [](void* obj, int32_t value) {
        auto* o = static_cast<lv_obj_t*>(obj);
        lv_obj_set_style_opa(o, static_cast<lv_opa_t>(value), LV_PART_MAIN);
    });
    lv_anim_start(&fade_anim);
}

void ToastManager::animate_exit(lv_obj_t* toast) {
    if (!DisplaySettingsManager::instance().get_animations_enabled()) {
        finalize_remove(toast);
        return;
    }

    lv_anim_t fade_anim;
    lv_anim_init(&fade_anim);
    lv_anim_set_var(&fade_anim, toast);
    lv_anim_set_values(&fade_anim, LV_OPA_COVER, LV_OPA_TRANSP);
    lv_anim_set_duration(&fade_anim, kToastExitDurationMs);
    lv_anim_set_path_cb(&fade_anim, lv_anim_path_ease_in);
    lv_anim_set_exec_cb(&fade_anim, [](void* obj, int32_t value) {
        auto* o = static_cast<lv_obj_t*>(obj);
        lv_obj_set_style_opa(o, static_cast<lv_opa_t>(value), LV_PART_MAIN);
    });
    lv_anim_set_completed_cb(&fade_anim, exit_animation_complete_cb);
    lv_anim_start(&fade_anim);
}

void ToastManager::exit_animation_complete_cb(lv_anim_t* anim) {
    auto* toast = static_cast<lv_obj_t*>(anim->var);
    ToastManager::instance().finalize_remove(toast);
}

// ============================================================================
// Init / deinit
// ============================================================================

namespace {

ToastSeverity toast_severity(helix::NoticeSeverity severity) {
    switch (severity) {
    case helix::NoticeSeverity::SUCCESS:
        return ToastSeverity::SUCCESS;
    case helix::NoticeSeverity::WARNING:
        return ToastSeverity::WARNING;
    case helix::NoticeSeverity::ERROR:
        return ToastSeverity::ERROR;
    case helix::NoticeSeverity::INFO:
        break;
    }
    return ToastSeverity::INFO;
}

// Safe from any thread: every show*() marshals the widget work itself.
void present_notice(const helix::Notice& notice) {
    if (notice.delivery != helix::NoticeDelivery::Toast) {
        helix::ui::present_notification_notice(notice);
        return;
    }
    auto& toasts = ToastManager::instance();
    const ToastSeverity severity = toast_severity(notice.severity);
    if (notice.action) {
        toasts.show_with_action(severity, notice.message.c_str(), notice.action_text.c_str(),
                                notice.action, notice.action_user_data, notice.duration_ms);
    } else {
        toasts.show(severity, notice.message.c_str(), notice.duration_ms);
    }
    if (notice.keep_in_history) {
        helix::ui::notification_history_only(severity, notice.message.c_str());
    }
}

// At static initialization, so no notice can precede its subscriber and no boot
// path (desktop, firmware, tests) has a step to forget. This file is linked by
// every binary that shows a toast.
[[maybe_unused]] const bool s_notice_presenter_installed =
    (helix::set_notice_subscriber(present_notice), true);

} // namespace

void ToastManager::init() {
    if (initialized_.load(std::memory_order_acquire)) {
        spdlog::warn("[ToastManager] Already initialized - skipping");
        return;
    }

    lv_xml_register_event_cb(nullptr, "toast_close_btn_clicked", close_btn_clicked);
    lv_xml_register_event_cb(nullptr, "toast_action_btn_clicked", action_btn_clicked);
    lv_xml_register_event_cb(nullptr, "toast_action2_btn_clicked", action2_btn_clicked);

    StaticSubjectRegistry::instance().register_deinit(
        "ToastManager", []() { ToastManager::instance().deinit_subjects(); });

    initialized_.store(true, std::memory_order_release);
    spdlog::debug("[ToastManager] Toast notification system initialized");
}

void ToastManager::deinit_subjects() {
    if (!initialized_.load(std::memory_order_acquire))
        return;

    if (!lv_is_initialized()) {
        initialized_.store(false, std::memory_order_release);
        return;
    }

    // Cancel timers first so dismiss_timer_cb can't fire mid-teardown.
    for (auto& inst : active_) {
        if (inst.dismiss_timer) {
            lv_timer_delete(inst.dismiss_timer);
            inst.dismiss_timer = nullptr;
        }
    }
    // Runs on every printer switch, with LVGL still alive: a toast left on
    // lv_layer_top() would outlive its entry and stay on screen for good.
    // Deleting the stack deletes the toasts in it. Until the async delete
    // runs, their button callbacks find nothing in the cleared list and
    // no-op. At real shutdown safe_delete_deferred_raw no-ops and lv_deinit
    // reclaims everything.
    if (toast_stack_) {
        helix::ui::safe_delete_deferred_raw(toast_stack_);
        toast_stack_ = nullptr;
    }
    active_.clear();

    initialized_.store(false, std::memory_order_release);
    spdlog::debug("[ToastManager] Deinitialized");
}

// ============================================================================
// Stack container (lazy)
// ============================================================================

void ToastManager::ensure_stack_container() {
    const int32_t margin = xml_int_const("space_2xl", 24);
    int32_t stack_width = compute_toast_stack_width();

    // The breakpoint width table is calibrated for landscape; in portrait the
    // cramped axis is the width, so clamp to the screen or the stack overflows
    // the left edge (it is anchored TOP_RIGHT with a margin on each side).
    if (auto* disp = lv_display_get_default()) {
        const int32_t max_width = lv_display_get_horizontal_resolution(disp) - 2 * margin;
        if (max_width > 0 && stack_width > max_width) {
            stack_width = max_width;
        }
    }

    if (!toast_stack_) {
        toast_stack_ =
            static_cast<lv_obj_t*>(lv_xml_create(lv_layer_top(), "toast_stack", nullptr));
        if (!toast_stack_) {
            return;
        }
    }

    // (Re)apply size + anchor every time — picks up breakpoint changes between
    // toasts. Toasts are width:100% children, so they resize with us.
    lv_obj_set_size(toast_stack_, stack_width, LV_SIZE_CONTENT);
    lv_obj_align(toast_stack_, LV_ALIGN_TOP_RIGHT, -margin, margin);
}

// ============================================================================
// List lookup
// ============================================================================

ToastManager::ToastList::iterator ToastManager::find_by_widget(lv_obj_t* widget) {
    for (auto it = active_.begin(); it != active_.end(); ++it) {
        if (it->widget == widget)
            return it;
    }
    return active_.end();
}

size_t ToastManager::visible_count() const {
    size_t n = 0;
    for (const auto& i : active_) {
        if (!i.is_exiting)
            ++n;
    }
    return n;
}

// ============================================================================
// Public API
// ============================================================================

void ToastManager::show(ToastSeverity severity, const char* message, uint32_t duration_ms) {
    if (observer_) {
        observer_(Event{Event::Kind::Show, severity, message ? message : "", "", duration_ms});
    }
    struct ToastParams {
        ToastSeverity severity;
        std::string message;
        uint32_t duration_ms;
    };

    auto params =
        std::make_unique<ToastParams>(ToastParams{severity, message ? message : "", duration_ms});

    helix::ui::queue_update<ToastParams>(std::move(params), [](ToastParams* p) {
        ToastManager::instance().create_toast_internal(p->severity, p->message.c_str(), nullptr,
                                                       p->duration_ms, false, nullptr, nullptr,
                                                       nullptr, nullptr);
    });
}

void ToastManager::show_with_detail(ToastSeverity severity, const char* message, const char* detail,
                                    uint32_t duration_ms) {
    if (observer_) {
        observer_(Event{Event::Kind::Show, severity, message ? message : "", detail ? detail : "",
                        duration_ms});
    }
    struct ToastDetailParams {
        ToastSeverity severity;
        std::string message;
        std::string detail;
        uint32_t duration_ms;
    };

    auto params = std::make_unique<ToastDetailParams>(
        ToastDetailParams{severity, message ? message : "", detail ? detail : "", duration_ms});

    helix::ui::queue_update<ToastDetailParams>(std::move(params), [](ToastDetailParams* p) {
        ToastManager::instance().create_toast_internal(p->severity, p->message.c_str(),
                                                       p->detail.c_str(), p->duration_ms, false,
                                                       nullptr, nullptr, nullptr, nullptr);
    });
}

void ToastManager::show_with_action(ToastSeverity severity, const char* message,
                                    const char* action_text, toast_action_callback_t callback,
                                    void* user_data, uint32_t duration_ms,
                                    toast_action_callback_t user_closed_callback,
                                    helix::ToastAction second, const char* detail,
                                    std::optional<helix::alerts::Alert> alert) {
    if (!action_text || !callback) {
        spdlog::warn("[ToastManager] Toast action requires action_text and callback");
        show(severity, message, duration_ms);
        return;
    }
    const bool has_second = second.text && *second.text && second.callback;
    if (observer_) {
        observer_(Event{Event::Kind::Show, severity, message ? message : "", detail ? detail : "",
                        duration_ms, callback, user_data, user_closed_callback,
                        has_second ? second.callback : nullptr,
                        has_second ? second.user_data : nullptr});
    }

    struct ToastActionParams {
        ToastSeverity severity;
        std::string message;
        std::string detail;
        std::string action_text;
        toast_action_callback_t action_cb;
        void* user_data;
        uint32_t duration_ms;
        toast_action_callback_t user_closed_cb;
        std::string action2_text;
        toast_action_callback_t action2_cb;
        void* action2_user_data;
        std::optional<helix::alerts::Alert> alert;
    };

    auto params = std::make_unique<ToastActionParams>(ToastActionParams{
        severity, message ? message : "", detail ? detail : "", action_text, callback, user_data,
        duration_ms, user_closed_callback, has_second ? second.text : "",
        has_second ? second.callback : nullptr, has_second ? second.user_data : nullptr, alert});

    helix::ui::queue_update<ToastActionParams>(std::move(params), [](ToastActionParams* p) {
        ToastManager::instance().create_toast_internal(
            p->severity, p->message.c_str(), p->detail.c_str(), p->duration_ms, true, p->action_cb,
            p->user_data, p->action_text.c_str(), p->user_closed_cb,
            helix::ToastAction{p->action2_text.c_str(), p->action2_cb, p->action2_user_data},
            p->alert);
    });
}

template <typename Pred> void ToastManager::hide_where(Pred pred) {
    // With animations off begin_exit erases the entry synchronously, so
    // advance before calling it.
    for (auto it = active_.begin(); it != active_.end();) {
        auto cur = it++;
        if (!cur->is_exiting && pred(*cur))
            begin_exit(cur);
    }
}

void ToastManager::hide() {
    hide_where([](const ToastInstance&) { return true; });
}

void ToastManager::hide(toast_action_callback_t action_callback, void* user_data) {
    if (observer_) {
        observer_(Event{Event::Kind::HideAction, ToastSeverity::INFO, "", "", 0, action_callback,
                        user_data});
    }
    hide_where([action_callback, user_data](const ToastInstance& t) {
        return t.action_cb == action_callback && t.action_user_data == user_data;
    });
}

bool ToastManager::is_visible() const {
    return visible_count() > 0;
}

bool ToastManager::defer_until_initialized(ToastSeverity severity, const char* text,
                                           uint32_t duration_ms) {
    if (is_initialized()) {
        return false;
    }
    PendingStartupWarnings::Severity sev = PendingStartupWarnings::Severity::INFO;
    switch (severity) {
    case ToastSeverity::INFO:
        sev = PendingStartupWarnings::Severity::INFO;
        break;
    case ToastSeverity::SUCCESS:
        sev = PendingStartupWarnings::Severity::SUCCESS;
        break;
    case ToastSeverity::WARNING:
        sev = PendingStartupWarnings::Severity::WARNING;
        break;
    case ToastSeverity::ERROR:
        sev = PendingStartupWarnings::Severity::ERROR;
        break;
    }
    PendingStartupWarnings::instance().enqueue(sev, text ? text : "", duration_ms);
    return true;
}

// ============================================================================
// Create
// ============================================================================

void ToastManager::create_toast_internal(ToastSeverity severity, const char* message,
                                         const char* detail, uint32_t duration_ms, bool with_action,
                                         toast_action_callback_t action_cb, void* action_user_data,
                                         const char* action_text,
                                         toast_action_callback_t user_closed_cb,
                                         const helix::ToastAction& second,
                                         std::optional<helix::alerts::Alert> alert) {
    if (!message) {
        spdlog::warn("[ToastManager] Attempted to show toast with null message");
        return;
    }
    // init() registers the close button's callback and the deinit that tears
    // toasts down; a toast built before it would outlive both. Queue it for the
    // drain that follows init() instead. An action toast cannot be queued: the
    // startup queue carries text, not a callback.
    if (!is_initialized()) {
        if (with_action) {
            spdlog::warn("[ToastManager] Not initialized; dropping action toast: {}", message);
            return;
        }
        const bool has_detail_line = detail && *detail;
        const std::string text =
            has_detail_line ? std::string(message) + " - " + detail : std::string(message);
        defer_until_initialized(severity, text.c_str(), duration_ms);
        return;
    }

    // Dedupe: rapid identical toasts refresh the existing one instead of
    // stacking. An action toast matches only the same callback and user_data.
    if (refresh_duplicate(severity, message, with_action ? action_cb : nullptr,
                          with_action ? action_user_data : nullptr)) {
        return;
    }

    ensure_stack_container();
    if (!toast_stack_) {
        spdlog::error("[ToastManager] Failed to create stack container");
        return;
    }

    // Enforce visible cap — force-remove oldest if at capacity. Only drops
    // not-already-exiting toasts (exiting ones will be cleared by their anim).
    while (visible_count() >= max_visible_) {
        auto it = active_.begin();
        while (it != active_.end() && it->is_exiting)
            ++it;
        if (it == active_.end())
            break;
        it->alert.resolve(helix::alerts::Outcome::Dismissed);
        force_remove(it);
    }

    const char* icon_glyph = nullptr;
    const char* icon_color = nullptr;
    severity_to_icon(severity, icon_glyph, icon_color);

    // Build attrs. Keep the buffers alive for the lv_xml_create call.
    const char* hide_action_str = with_action ? "false" : "true";
    // The action label is set after creation like the message; a one-space
    // placeholder makes ui_button create the label it goes into.
    const char* action_text_safe = (with_action && action_text) ? " " : "";
    const bool has_detail = detail && *detail;
    const char* detail_safe = has_detail ? detail : "";
    const char* hide_detail_str = has_detail ? "false" : "true";
    // Two actions sit on a row under the text, which keeps the toast's width
    // for a one-line headline; the side button hides.
    const bool with_second = with_action && second.text && *second.text && second.callback;
    if (with_second) {
        hide_action_str = "true";
    }
    const char* hide_actions_below_str = with_second ? "false" : "true";
    const char* message_long_mode = with_second ? "dots" : "wrap";
    // lv_xml_create's attrs are key/value pairs terminated by a null entry.
    const char* attrs[] = {"icon_glyph",        icon_glyph,           "icon_color",
                           icon_color,          "action_text",        action_text_safe,
                           "hide_action",       hide_action_str,      "hide_detail",
                           hide_detail_str,     "hide_actions_below", hide_actions_below_str,
                           "message_long_mode", message_long_mode,    nullptr};

    // Message, detail and action label can be printer or plugin text: set, never props.
    lv_obj_t* widget = helix::ui::create_xml_laid_out(
        toast_stack_, "toast_notification", attrs, [&](lv_obj_t* toast) {
            helix::ui::set_row_label_text(toast, "toast_message", message);
            helix::ui::set_row_label_text(toast, "toast_detail", detail_safe);
            if (with_action && action_text) {
                ui_button_set_text(lv_obj_find_by_name(toast, "toast_action_btn"), action_text);
            }
            if (with_second) {
                ui_button_set_text(lv_obj_find_by_name(toast, "toast_action_below_btn"),
                                   action_text);
                ui_button_set_text(lv_obj_find_by_name(toast, "toast_action2_btn"), second.text);
            }
        });
    if (!widget) {
        spdlog::error("[ToastManager] Failed to create toast notification widget");
        return;
    }

    // Allocate ToastInstance in the list (stable pointer) and wire it up.
    active_.push_back(ToastInstance{});
    auto it = std::prev(active_.end());
    it->widget = widget;
    it->action_cb = with_action ? action_cb : nullptr;
    it->user_closed_cb = (with_action && user_closed_cb) ? user_closed_cb : nullptr;
    it->action_user_data = with_action ? action_user_data : nullptr;
    it->action2_cb = with_second ? second.callback : nullptr;
    it->action2_user_data = with_second ? second.user_data : nullptr;
    it->severity = severity;
    it->message = message;
    if (with_action && alert) {
        it->alert.show(*alert);
    }

    animate_entrance(widget);

    // duration_ms of 0 is the sticky form: no dismiss timer, so the toast
    // stays until its close button is tapped.
    if (duration_ms > 0) {
        it->dismiss_timer = lv_timer_create(dismiss_timer_cb, duration_ms, widget);
        if (it->dismiss_timer)
            lv_timer_set_repeat_count(it->dismiss_timer, 1);
    }

    update_notification_bell();

    if (severity == ToastSeverity::ERROR) {
        SoundManager::instance().play("error_tone", SoundPriority::EVENT);
    }

    spdlog::debug("[ToastManager] Toast shown: [{}] {}{}{} ({}ms, action={}, stack={})",
                  severity_to_string(severity), message, has_detail ? " | " : "", detail_safe,
                  duration_ms, with_action, active_.size());
}

// ============================================================================
// Remove / dismiss
// ============================================================================

void ToastManager::detach_from_input(lv_obj_t* widget) {
    if (!widget)
        return;

    // A press in flight on the action button must not complete (#850; bundle
    // A5V73UV4). force_remove() and finalize_remove() erase the entry from
    // active_ before the widget's async delete runs, and LVGL takes the press
    // away only at that delete; through the exit animation, a completed click
    // would run the action of a toast already dismissed. Only a pointer
    // pressing or scrolling inside the toast is reset: a drag, a slider or a
    // scroll anywhere else keeps its gesture.
    helix::ui::reset_input_within(widget);

    // A dying toast's action buttons must not latch a fresh press once teardown
    // has begun (CLICKABLE gates indev hit-testing).
    if (lv_obj_t* action_btn =
            helix::ui::find_required(widget, "toast_action_btn", "ToastManager")) {
        lv_obj_set_clickable(action_btn, false);
    }
    // The two-action row's buttons, on a toast built with them.
    for (const char* name : {"toast_action_below_btn", "toast_action2_btn"}) {
        if (lv_obj_t* btn = lv_obj_find_by_name(widget, name)) {
            lv_obj_set_clickable(btn, false);
        }
    }
}

void ToastManager::begin_exit(ToastList::iterator it) {
    if (it == active_.end() || it->is_exiting)
        return;

    it->is_exiting = true;

    // Detach from input before any (possibly synchronous) deletion path.
    detach_from_input(it->widget);
    if (it->dismiss_timer) {
        lv_timer_delete(it->dismiss_timer);
        it->dismiss_timer = nullptr;
    }

    // Detach from focus group so LVGL can't auto-focus a dying toast.
    if (lv_group_get_default()) {
        lv_group_remove_obj(it->widget);
    }
    animate_exit(it->widget);
}

void ToastManager::force_remove(ToastList::iterator it) {
    if (it == active_.end())
        return;
    detach_from_input(it->widget);
    if (it->dismiss_timer) {
        lv_timer_delete(it->dismiss_timer);
        it->dismiss_timer = nullptr;
    }
    if (it->widget) {
        lv_anim_delete(it->widget, nullptr);
        uint32_t child_count = lv_obj_get_child_count(it->widget);
        for (uint32_t i = 0; i < child_count; i++) {
            lv_obj_t* child = lv_obj_get_child(it->widget, static_cast<int32_t>(i));
            if (child)
                lv_anim_delete(child, nullptr);
        }
        // safe_delete_deferred_raw reparents to lv_layer_top before async
        // delete, so the toast survives if toast_stack_ is torn down first.
        helix::ui::safe_delete_deferred_raw(it->widget);
    }
    active_.erase(it);
    update_notification_bell();
}

void ToastManager::finalize_remove(lv_obj_t* widget) {
    auto it = find_by_widget(widget);
    if (it == active_.end())
        return;

    // Defense in depth: the dismiss timer should already be cancelled by
    // begin_exit before we get here, but null any leftover so a mis-routed
    // caller can't fire dismiss_timer_cb with a freed widget.
    if (it->dismiss_timer) {
        lv_timer_delete(it->dismiss_timer);
        it->dismiss_timer = nullptr;
    }
    if (it->widget) {
        // Reparenting + async delete — see L081 and CLAUDE.md § "No sync
        // widget deletion in queued callbacks" (#776/#190/#80).
        helix::ui::safe_delete_deferred_raw(it->widget);
    }
    // Snapshot before erase: the callback may reach back into this manager
    // (its own hide() is the no-op it looks like by now).
    const bool user_closed = it->closed_by_user;
    toast_action_callback_t closed_cb = it->user_closed_cb;
    void* closed_data = it->action_user_data;
    active_.erase(it);
    if (user_closed && closed_cb) {
        // Same rule as the action button: run outside this frame, which with
        // animations off is the X's input dispatch and otherwise the anim
        // completion.
        helix::ui::queue_update("ToastManager::user_closed_cb",
                                [closed_cb, closed_data]() { closed_cb(closed_data); });
    }
    update_notification_bell();
}

void ToastManager::update_notification_bell() {
    // Recompute count + severity color together from the current history.
    // Single source of truth shared with the notification-create paths.
    helix::ui::notification_refresh_from_history();
}

// ============================================================================
// Callbacks
// ============================================================================

void ToastManager::dismiss_timer_cb(lv_timer_t* timer) {
    auto* widget = static_cast<lv_obj_t*>(lv_timer_get_user_data(timer));
    if (!widget)
        return;
    auto& mgr = ToastManager::instance();
    auto it = mgr.find_by_widget(widget);
    if (it != mgr.active_.end()) {
        it->alert.resolve(helix::alerts::Outcome::Dismissed);
    }
    mgr.begin_exit(it);
}

void ToastManager::close_btn_clicked(lv_event_t* e) {
    // event_cb is registered via XML; target is the close button. Walk up to
    // toast_root (the lv_xml_create return) and look up by widget pointer.
    auto& mgr = ToastManager::instance();
    mgr.user_close_toast(mgr.find_owning_toast(lv_event_get_target_obj(e)));
}

void ToastManager::user_close_toast(ToastList::iterator it) {
    if (it == active_.end() || it->is_exiting)
        return;
    it->closed_by_user = true;
    it->alert.resolve(helix::alerts::Outcome::Declined);
    begin_exit(it);
}

void ToastManager::action_btn_clicked(lv_event_t* e) {
    run_action(e, false);
}

void ToastManager::action2_btn_clicked(lv_event_t* e) {
    run_action(e, true);
}

void ToastManager::run_action(lv_event_t* e, bool second) {
    // event_cb is registered via XML, with no user_data: resolve the owning
    // toast from the widget tree, so a click on a toast whose list entry is
    // already gone (deinit_subjects cleared it, e.g. mid printer switch) is a
    // no-op instead of a dereference of freed memory.
    auto& mgr = ToastManager::instance();
    auto it = mgr.find_owning_toast(lv_event_get_target_obj(e));
    if (it == mgr.active_.end())
        return;

    // Snapshot callback before dismissing (begin_exit can erase the entry
    // synchronously when animations are disabled).
    toast_action_callback_t cb = second ? it->action2_cb : it->action_cb;
    void* data = second ? it->action2_user_data : it->action_user_data;
    it->action_cb = nullptr;
    it->action_user_data = nullptr;
    it->action2_cb = nullptr;
    it->action2_user_data = nullptr;
    it->alert.resolve(second ? helix::alerts::Outcome::Declined : helix::alerts::Outcome::Acted);

    mgr.begin_exit(it);

    // Run the user action OUTSIDE this input-dispatch frame. Actions commonly
    // navigate or tear down panels; doing that synchronously while LVGL is
    // still iterating this button's event list invites re-entrant deletion of
    // the widget mid-dispatch. Defer to the next UpdateQueue tick — cb/data are
    // POD snapshots, so this stays valid even after the toast is gone.
    if (cb) {
        helix::ui::queue_update("ToastManager::action_cb", [cb, data]() { cb(data); });
    }
}
