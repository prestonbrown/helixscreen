// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_console.h"

#include "ui_callback_helpers.h"
#include "ui_error_reporting.h"
#include "ui_event_safety.h"
#include "ui_modal.h"
#include "ui_overlay_console_settings.h"
#include "ui_panel_common.h"
#include "ui_subject_registry.h"
#include "ui_update_queue.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "console_filter_engine.h"
#include "console_line.h"
#include "i_moonraker_api.h"
#include "lvgl/src/others/translation/lv_translation.h"
#include "printer_detector.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "static_panel_registry.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <ctime>
#include <utility>
#include <vector>

using helix::ui::find_required;

namespace {

/**
 * @brief Format a Unix timestamp as HH:MM:SS local time
 *
 * @param timestamp Unix timestamp (> 0), or 0 to use current time
 * @return Formatted string "HH:MM:SS " (with trailing space)
 */
std::string format_timestamp(double timestamp) {
    time_t t;
    if (timestamp > 0.0) {
        t = static_cast<time_t>(timestamp);
    } else {
        t = std::time(nullptr);
    }
    struct tm tm_buf {};
    localtime_r(&t, &tm_buf);
    char buf[12];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d ", tm_buf.tm_hour, tm_buf.tm_min,
                  tm_buf.tm_sec);
    return std::string(buf);
}

} // namespace

// ============================================================================
// Constructor
// ============================================================================

ConsolePanel::~ConsolePanel() {
    deinit_subjects();
}

// ============================================================================
// Subject Initialization
// ============================================================================

void ConsolePanel::init_subjects() {
    // Initialize status subject for reactive binding
    UI_MANAGED_SUBJECT_STRING(status_subject_, status_buf_, lv_tr("Loading history..."),
                              "console_status", subjects_);
    // Status label visibility (1 = visible, 0 = hidden)
    UI_MANAGED_SUBJECT_INT(status_visible_subject_, 1, "console_status_visible", subjects_);
    // Entry presence (1 = has entries, 0 = empty/show empty state)
    UI_MANAGED_SUBJECT_INT(has_entries_subject_, 0, "console_has_entries", subjects_);
}

void ConsolePanel::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }
    subjects_.deinit_all();
    subjects_initialized_ = false;
    spdlog::debug("[{}] Subjects deinitialized", get_name());
}

void ConsolePanel::rebuild_firmware_filter() {
    // Always rebuild on activate so user-edited pattern lists take effect when
    // the user returns from the settings overlay. Cost is trivial — a few
    // dozen prefix-string copies plus optional regex compilation.
    load_firmware_filter(firmware_filter_);
}

void ConsolePanel::load_firmware_filter(helix::ui::ConsoleFilterEngine& filter) {
    const std::string& printer = get_printer_state().profile_state().printer_type();
    filter.clear();

    auto preset = PrinterDetector::get_console_filter_patterns(printer);
    auto& sm = helix::SettingsManager::instance();
    const auto user_remove = sm.get_console_filter_user_remove();
    for (const auto& spec : preset) {
        if (std::find(user_remove.begin(), user_remove.end(), spec) != user_remove.end()) {
            continue; // User chose to drop this preset entry.
        }
        filter.add(spec);
    }
    filter.add_all(sm.get_console_filter_user_add());
    spdlog::debug("[Console] Firmware filter rebuilt for '{}': {} patterns", printer,
                  filter.size());
}

ConsolePanel::GcodeEntry ConsolePanel::entry_from_store(const GcodeStoreEntry& stored) {
    GcodeEntry e;
    e.message = stored.message;
    e.timestamp = stored.time;
    e.type = (stored.type == "command") ? GcodeEntry::Type::COMMAND : GcodeEntry::Type::RESPONSE;
    e.is_error = helix::ui::is_console_error_message(stored.message);
    return e;
}

std::optional<ConsolePanel::GcodeEntry>
ConsolePanel::entry_from_gcode_response(const nlohmann::json& msg) {
    // Parse notify_gcode_response format: {"method": "...", "params": ["line"]}
    if (!msg.contains("params") || !msg["params"].is_array() || msg["params"].empty()) {
        return std::nullopt;
    }

    // I4: Type-check params[0] before extracting string reference
    if (!msg["params"][0].is_string()) {
        return std::nullopt;
    }
    const std::string& line = msg["params"][0].get_ref<const std::string&>();

    // Skip empty lines and common noise
    if (line.empty() || line == "ok") {
        return std::nullopt;
    }

    GcodeEntry entry;
    entry.message = line;
    entry.timestamp = 0.0; // Real-time entries don't have timestamps
    entry.type = GcodeEntry::Type::RESPONSE;
    entry.is_error = helix::ui::is_console_error_message(line);
    return entry;
}

// ============================================================================
// Callback Registration
// ============================================================================

void ConsolePanel::register_callbacks() {
    register_xml_callbacks({
        {"on_console_send_clicked",
         [](lv_event_t* /*e*/) {
             spdlog::debug("[Console] Send button clicked");
             get_global_console_panel().send_gcode_command();
         }},
        {"on_console_clear_clicked",
         [](lv_event_t* /*e*/) {
             spdlog::debug("[Console] Clear button clicked");
             helix::ui::modal_confirm(lv_tr("Clear Console?"),
                                      lv_tr("This will remove all entries from the display."),
                                      ModalSeverity::Info, lv_tr("Clear"),
                                      [] { get_global_console_panel().clear_display(); });
         }},
        {"on_console_settings_clicked",
         [](lv_event_t* /*e*/) {
             spdlog::debug("[Console] Settings gear clicked - opening overlay");
             get_global_console_settings().show(lv_screen_active());
         }},
    });
}

// ============================================================================
// Create
// ============================================================================

lv_obj_t* ConsolePanel::create(lv_obj_t* parent) {
    if (!OverlayBase::create(parent)) {
        return nullptr;
    }

    // Find widget references
    lv_obj_t* overlay_content = find_required(overlay_root_, "overlay_content", get_name());
    console_container_ = find_required(overlay_content, "console_container", get_name());
    if (!console_container_) {
        return nullptr;
    }
    empty_state_ = find_required(console_container_, "empty_state", get_name());
    status_label_ = find_required(overlay_content, "status_message", get_name());
    gcode_input_ = find_required(find_required(overlay_content, "input_row", get_name()),
                                 "gcode_input", get_name());

    // Track user scroll position for smart auto-scroll behavior.
    // When user scrolls up to read history, auto-scroll is paused.
    lv_obj_add_event_cb(
        console_container_,
        [](lv_event_t* e) {
            auto* panel = static_cast<ConsolePanel*>(lv_event_get_user_data(e));
            auto* obj = static_cast<lv_obj_t*>(lv_event_get_target(e));
            int32_t scroll_bottom = lv_obj_get_scroll_bottom(obj);
            // At bottom when remaining scroll distance is negligible (within 5px)
            panel->user_scrolled_up_ = (scroll_bottom > 5);
        },
        LV_EVENT_SCROLL, this);

    if (gcode_input_) {
        // Enter key submits the command (LV_EVENT_READY fires on Enter
        // in a one-line textarea)
        lv_obj_add_event_cb(
            gcode_input_,
            [](lv_event_t* e) {
                auto* panel = static_cast<ConsolePanel*>(lv_event_get_user_data(e));
                panel->send_gcode_command();
            },
            LV_EVENT_READY, this);

        // Up/Down arrow keys navigate command history
        lv_obj_add_event_cb(
            gcode_input_,
            [](lv_event_t* e) {
                auto* panel = static_cast<ConsolePanel*>(lv_event_get_user_data(e));
                uint32_t key = lv_event_get_key(e);

                if (key == LV_KEY_UP) {
                    if (panel->command_history_.empty()) {
                        return;
                    }
                    // Save current input on first press into history
                    if (panel->history_index_ == -1) {
                        const char* cur = lv_textarea_get_text(panel->gcode_input_);
                        panel->saved_input_ = cur ? cur : "";
                    }
                    // Move to older command (increment index)
                    int next = panel->history_index_ + 1;
                    if (next < static_cast<int>(panel->command_history_.size())) {
                        panel->history_index_ = next;
                        lv_textarea_set_text(
                            panel->gcode_input_,
                            panel->command_history_[static_cast<size_t>(next)].c_str());
                    }
                } else if (key == LV_KEY_DOWN) {
                    if (panel->history_index_ < 0) {
                        return;
                    }
                    // Move to newer command (decrement index)
                    int next = panel->history_index_ - 1;
                    if (next >= 0) {
                        panel->history_index_ = next;
                        lv_textarea_set_text(
                            panel->gcode_input_,
                            panel->command_history_[static_cast<size_t>(next)].c_str());
                    } else {
                        // Restore saved input
                        panel->history_index_ = -1;
                        lv_textarea_set_text(panel->gcode_input_, panel->saved_input_.c_str());
                    }
                }
            },
            LV_EVENT_KEY, this);
    }

    // Show timestamps on medium+ screens. Gate on the constrained axis (min of
    // width/height): the timestamp column is horizontal, so a narrow portrait
    // screen should hide it even though its height is large.
    int32_t resp_res = responsive_dimension(lv_display_get_default());
    show_timestamps_ = (resp_res > UI_BREAKPOINT_SMALL_MAX);
    spdlog::debug("[{}] Timestamps {} (min_dim={})", get_name(),
                  show_timestamps_ ? "enabled" : "disabled", resp_res);

    return overlay_root_;
}

// ============================================================================
// Lifecycle Hooks
// ============================================================================

void ConsolePanel::on_activate() {
    // Call base class first
    OverlayBase::on_activate();

    spdlog::debug("[{}] on_activate()", get_name());

    // Reset state for fresh activation
    user_scrolled_up_ = false;
    history_index_ = -1;
    saved_input_.clear();

    // Refresh the firmware-noise filter for the active printer (cheap if unchanged).
    rebuild_firmware_filter();

    // Refresh history when panel becomes visible
    fetch_history();
    // Subscribe to real-time updates
    subscribe_to_gcode_responses();
}

void ConsolePanel::on_deactivating(DeactivateReason) {
    spdlog::debug("[{}] on_deactivating()", get_name());

    // Unsubscribe from real-time updates
    unsubscribe_from_gcode_responses();
}

void ConsolePanel::on_ui_destroyed() {
    console_container_ = nullptr;
    empty_state_ = nullptr;
    status_label_ = nullptr;
    gcode_input_ = nullptr;
}

// ============================================================================
// Data Loading
// ============================================================================

void ConsolePanel::fetch_history() {
    // I5: Prevent concurrent fetches (rapid activate/deactivate cycles). A
    // healthy in-flight fetch short-circuits here; a stuck one (response lost
    // >30s ago) falls through and is recovered by try_acquire() below.
    if (fetch_guard_.active() && !fetch_guard_.is_stuck()) {
        spdlog::debug("[{}] Fetch already in flight, skipping", get_name());
        return;
    }

    helix::IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        spdlog::warn("[{}] No IMoonrakerAPI available", get_name());
        std::snprintf(status_buf_, sizeof(status_buf_), "%s", lv_tr("Not connected to printer"));
        lv_subject_copy_string(&status_subject_, status_buf_);
        update_visibility();
        return;
    }

    if (fetch_guard_.try_acquire() == helix::InFlightGuard::AcquireResult::RecoveredStuck) {
        spdlog::warn("[{}] fetch in-flight flag stuck for {}ms — treating prior response as lost "
                     "and retrying",
                     get_name(), fetch_guard_.stuck_threshold().count());
    }

    // Update status while loading
    std::snprintf(status_buf_, sizeof(status_buf_), "%s", lv_tr("Loading..."));
    lv_subject_copy_string(&status_subject_, status_buf_);

    // Request gcode history from Moonraker
    // CRITICAL: Callbacks run on libhv background thread - defer LVGL work to main thread
    // and guard with lifetime_ token to prevent use-after-free if panel is destroyed
    api->get_gcode_store(
        kFetchCount,
        [this, token = lifetime_.token()](const std::vector<GcodeStoreEntry>& entries) {
            spdlog::debug("[Console] Received {} gcode entries", entries.size());

            // Convert to our entry format on background thread (no LVGL calls)
            std::vector<GcodeEntry> converted;
            converted.reserve(entries.size());

            for (const auto& entry : entries) {
                converted.push_back(entry_from_store(entry));
            }

            // Defer LVGL operations to main thread; defer has its own atomic
            // expiration check on the main thread (avoids L081 Mechanism C noise).
            auto entries_ptr = std::make_shared<std::vector<GcodeEntry>>(std::move(converted));
            token.defer("ConsolePanel::fetch_done", [this, entries_ptr]() {
                fetch_guard_.release();
                populate_entries(*entries_ptr);
            });
        },
        [this, token = lifetime_.token()](const MoonrakerError& err) {
            spdlog::error("[Console] Failed to fetch gcode store: {}", err.message);

            token.defer("ConsolePanel::fetch_error", [this]() {
                fetch_guard_.release();
                std::snprintf(status_buf_, sizeof(status_buf_), "%s",
                              lv_tr("Failed to load history"));
                lv_subject_copy_string(&status_subject_, status_buf_);
                update_visibility();
            });
        });
}

void ConsolePanel::populate_entries(const std::vector<GcodeEntry>& entries) {
    clear_entries();

    // Filter BEFORE trimming: trimming first would spend the MAX_ENTRIES budget on
    // noise and then drop the real lines behind it, so a chatty printer's console
    // would come up emptier the noisier it was.
    std::vector<const GcodeEntry*> kept;
    kept.reserve(entries.size());
    for (const auto& entry : entries) {
        if (accepts(entry, firmware_filter_)) {
            kept.push_back(&entry);
        }
    }

    // Keep only the most recent MAX_ENTRIES entries (input is oldest-first)
    size_t start = (kept.size() > MAX_ENTRIES) ? kept.size() - MAX_ENTRIES : 0;
    for (size_t i = start; i < kept.size(); i++) {
        entries_.push_back(*kept[i]);
        // Stamp identity here rather than at the call site: this is the only other
        // door into entries_ besides add_entry(), and an unstamped entry is silently
        // untappable rather than loudly broken.
        entries_.back().id = next_entry_id_++;
    }

    for (const auto& entry : entries_) {
        create_entry_widget(entry);
    }

    // Clear "Loading..." status — fetch succeeded regardless of entry count
    status_buf_[0] = '\0';

    update_visibility();
    scroll_to_bottom();
}

void ConsolePanel::create_entry_widget(const GcodeEntry& entry) {
    if (!console_container_) {
        return;
    }

    const lv_font_t* font = theme_manager_get_font("font_mono");
    if (!font) {
        font = theme_manager_get_font("font_small");
    }

    const bool is_command = (entry.type == GcodeEntry::Type::COMMAND);
    const bool has_html = helix::ui::contains_console_html_spans(entry.message);

    // Tap-to-paste: a sent command can be tapped to refill the input field.
    // Applied to BOTH render paths below — show_timestamps_ and HTML spans decide
    // which one runs at runtime, so wiring only one silently breaks the feature
    // when a user toggles timestamps or firmware emits coloured output.
    //
    // lv_obj_add_event_cb() rather than a declarative XML <event_cb> because these
    // are streaming log lines: variable count, two render shapes, up to MAX_ENTRIES
    // of them, rebuilt as responses arrive. <repeat> would rebuild the whole list
    // on every incoming line.
    auto make_tappable = [&](lv_obj_t* widget) {
        if (!is_command || entry.id == 0) {
            return; // Responses stay inert; an unstamped entry can't be resolved.
        }
        lv_obj_add_flag(widget, LV_OBJ_FLAG_CLICKABLE);
        // Identity travels as an integer VALUE, not a pointer. Nothing to free and
        // nothing to dangle when this widget is pruned — a recycled widget address
        // carrying a stale pointer is the #924/#1111 footgun.
        lv_obj_set_user_data(widget, reinterpret_cast<void*>(static_cast<uintptr_t>(entry.id)));
        lv_obj_add_event_cb(widget, on_entry_clicked, LV_EVENT_CLICKED, nullptr);
        // Touch has no hover, so the pressed state is the only tap confirmation.
        lv_obj_set_style_bg_color(widget, theme_manager_get_color("card_bg"), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(widget, LV_OPA_COVER, LV_STATE_PRESSED);
    };

    // Use spangroup when timestamps or HTML spans need mixed colors
    if (show_timestamps_ || has_html) {
        lv_obj_t* spangroup = lv_spangroup_create(console_container_);
        lv_obj_set_width(spangroup, LV_PCT(100));
        lv_obj_set_style_text_font(spangroup, font, 0);

        // Helper to add a colored span
        auto add_span = [&](const char* text, lv_color_t color) {
            lv_span_t* span = lv_spangroup_add_span(spangroup);
            lv_span_set_text(span, text);
            lv_style_set_text_color(lv_span_get_style(span), color);
        };

        if (show_timestamps_) {
            std::string ts = format_timestamp(entry.timestamp);
            add_span(ts.c_str(), theme_manager_get_color("text_muted"));
        }

        for (const auto& span :
             helix::ui::console_line_spans(entry.message, is_command, entry.is_error)) {
            add_span(span.text.c_str(), theme_manager_get_color(span.color_token));
        }

        lv_spangroup_refresh(spangroup);
        make_tappable(spangroup);
    } else {
        // No timestamps, no HTML: plain label (fastest path)
        lv_obj_t* label = lv_label_create(console_container_);
        if (is_command) {
            std::string display_text = "> " + entry.message;
            lv_label_set_text(label, display_text.c_str());
        } else {
            lv_label_set_text(label, entry.message.c_str());
        }
        lv_obj_set_width(label, LV_PCT(100));
        lv_obj_set_style_text_color(label,
                                    theme_manager_get_color(helix::ui::console_line_color_token(
                                        is_command, entry.is_error)),
                                    0);
        lv_obj_set_style_text_font(label, font, 0);
        make_tappable(label);
    }
}

const ConsolePanel::GcodeEntry*
ConsolePanel::find_entry_by_id(const std::deque<GcodeEntry>& entries, uint64_t id) {
    if (id == 0) {
        return nullptr; // Reserved for "never stamped" — must never match.
    }
    for (const auto& entry : entries) {
        if (entry.id == id) {
            return &entry;
        }
    }
    return nullptr;
}

void ConsolePanel::paste_entry(uint64_t id) {
    if (!gcode_input_) {
        return;
    }

    const GcodeEntry* entry = find_entry_by_id(entries_, id);
    if (!entry) {
        // Normal outcome when a tap races a burst of responses that pruned the
        // entry out from under the widget. Leave the input alone.
        spdlog::debug("[{}] Tapped entry {} no longer in buffer, ignoring", get_name(), id);
        return;
    }

    // entry->message is the bare command; the "> " prefix is added at render time.
    lv_textarea_set_text(gcode_input_, entry->message.c_str());

    // Neutralise the readline browse cursor. Without this a later Up-arrow resumes
    // a stale walk from wherever history_index_ was left, and a Down-arrow past the
    // newest restores a saved_input_ that no longer relates to anything on screen.
    history_index_ = -1;
    saved_input_.clear();

    spdlog::info("[{}] Pasted command to input: {}", get_name(), entry->message);
}

void ConsolePanel::on_entry_clicked(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[Console] on_entry_clicked");

    auto* widget = static_cast<lv_obj_t*>(lv_event_get_target(e));
    if (widget) {
        auto id = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(widget)));
        get_global_console_panel().paste_entry(id);
    }

    LVGL_SAFE_EVENT_CB_END();
}

void ConsolePanel::clear_entries() {
    entries_.clear();

    if (!console_container_) {
        return;
    }

    // Delete all children except the empty_state_ widget (which lives inside
    // the container to share its dark background).
    // Re-parent the empty state, clean the container, then re-parent it back.
    // This avoids synchronous lv_obj_delete during child list iteration which
    // corrupts LVGL's event linked list (lv_event_mark_deleted crashes).
    if (empty_state_) {
        lv_obj_set_parent(empty_state_, lv_obj_get_parent(console_container_));
        lv_obj_add_flag(empty_state_, LV_OBJ_FLAG_HIDDEN);
    }
    helix::ui::safe_clean_children(console_container_);
    if (empty_state_) {
        lv_obj_set_parent(empty_state_, console_container_);
        lv_obj_remove_flag(empty_state_, LV_OBJ_FLAG_HIDDEN);
    }
}

void ConsolePanel::scroll_to_bottom() {
    if (console_container_) {
        user_scrolled_up_ = false;
        lv_obj_scroll_to_y(console_container_, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

bool ConsolePanel::accepts(const GcodeEntry& entry,
                           const helix::ui::ConsoleFilterEngine& firmware_filter) {
    auto& sm = helix::SettingsManager::instance();
    return should_display(entry.message, helix::ui::is_console_temp_message(entry.message),
                          sm.get_console_filter_temps(), sm.get_console_filter_firmware_noise(),
                          firmware_filter);
}

bool ConsolePanel::should_display(const std::string& message, bool is_temp, bool filter_temps,
                                  bool filter_firmware_noise,
                                  const helix::ui::ConsoleFilterEngine& firmware_filter) {
    if (filter_temps && is_temp) {
        return false;
    }
    if (filter_firmware_noise && firmware_filter.should_filter(message)) {
        return false;
    }
    return true;
}

void ConsolePanel::update_visibility() {
    // Drive visibility via subjects — XML bindings handle show/hide
    lv_subject_set_int(&has_entries_subject_, entries_.empty() ? 0 : 1);
    lv_subject_copy_string(&status_subject_, status_buf_);
    lv_subject_set_int(&status_visible_subject_, status_buf_[0] != '\0' ? 1 : 0);
}

// ============================================================================
// Real-time G-code Response Streaming
// ============================================================================

void ConsolePanel::subscribe_to_gcode_responses() {
    if (is_subscribed_) {
        return;
    }

    helix::IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        spdlog::debug("[{}] Cannot subscribe - no API", get_name());
        return;
    }

    // Generate unique handler name
    static std::atomic<uint64_t> s_handler_id{0};
    gcode_handler_name_ = "console_panel_" + std::to_string(++s_handler_id);

    // Register for notify_gcode_response notifications. The callback runs on the
    // WebSocket thread: it parses from captured values only and touches no member
    // until token.defer() has moved it to the main thread. Filtering happens there
    // too, so the engine's pattern vector is read on the thread that mutates it.
    api->register_method_callback("notify_gcode_response", gcode_handler_name_,
                                  [this, token = lifetime_.token()](const nlohmann::json& msg) {
                                      auto entry = entry_from_gcode_response(msg);
                                      if (!entry) {
                                          return;
                                      }
                                      token.defer("ConsolePanel::gcode_entry",
                                                  [this, e = std::move(*entry)]() {
                                                      if (!accepts(e, firmware_filter_)) {
                                                          return;
                                                      }
                                                      add_entry(e);
                                                  });
                                  });

    is_subscribed_ = true;
    spdlog::debug("[{}] Subscribed to notify_gcode_response (handler: {})", get_name(),
                  gcode_handler_name_);
}

void ConsolePanel::unsubscribe_from_gcode_responses() {
    if (!is_subscribed_) {
        return;
    }

    helix::IMoonrakerAPI* api = get_moonraker_api();
    if (api) {
        api->unregister_method_callback("notify_gcode_response", gcode_handler_name_);
        spdlog::debug("[{}] Unsubscribed from notify_gcode_response", get_name());
    }

    is_subscribed_ = false;
    gcode_handler_name_.clear();
}

void ConsolePanel::add_entry(const GcodeEntry& entry) {
    // Add to deque
    entries_.push_back(entry);
    entries_.back().id = next_entry_id_++;

    // Enforce max size (remove oldest)
    while (entries_.size() > MAX_ENTRIES && console_container_) {
        entries_.pop_front();
        // Remove oldest entry widget (first child that isn't empty_state_)
        lv_obj_t* first_child = lv_obj_get_child(console_container_, 0);
        if (first_child == empty_state_) {
            first_child = lv_obj_get_child(console_container_, 1);
        }
        helix::ui::safe_delete(first_child);
    }

    // Create widget for the STORED entry, not the caller's copy — the caller's still
    // has id 0 and would build an untappable widget. Pruning above only pops the
    // front, so back() is still the entry just added.
    create_entry_widget(entries_.back());

    // Update visibility state
    update_visibility();

    // Smart auto-scroll: only scroll if user hasn't scrolled up manually
    if (!user_scrolled_up_) {
        scroll_to_bottom();
    }
}

void ConsolePanel::add_status_line(const std::string& text) {
    GcodeEntry entry;
    entry.message = text;
    entry.type = GcodeEntry::Type::RESPONSE;
    add_entry(entry);
}

void ConsolePanel::send_gcode_command() {
    if (!gcode_input_) {
        spdlog::warn("[{}] Cannot send - no input field", get_name());
        return;
    }

    // Get text from input
    const char* text = lv_textarea_get_text(gcode_input_);
    if (!text || text[0] == '\0') {
        spdlog::debug("[{}] Empty command, ignoring", get_name());
        return;
    }

    std::string command(text);
    spdlog::info("[{}] Sending G-code: {}", get_name(), command);

    // Add to command history (newest first) and reset browsing state
    command_history_.push_front(command);
    if (command_history_.size() > kMaxHistory) {
        command_history_.pop_back();
    }
    history_index_ = -1;
    saved_input_.clear();

    // Clear the input field immediately
    lv_textarea_set_text(gcode_input_, "");

    // Add command to console display
    GcodeEntry cmd_entry;
    cmd_entry.message = command;
    cmd_entry.timestamp = 0.0;
    cmd_entry.type = GcodeEntry::Type::COMMAND;
    cmd_entry.is_error = false;
    add_entry(cmd_entry);

    // A typed command can be anything a macro can, so it gets the macro timeout.
    // Its output streams in over the WebSocket subscription; the reply itself
    // carries nothing to show.
    helix::IMoonrakerAPI* api = get_moonraker_api();
    if (api) {
        api->execute_gcode(
            command, nullptr,
            [this, token = lifetime_.token()](const MoonrakerError& err) {
                // A timeout means the command was sent and Klipper has not
                // finished it; calibrations run longer than any ceiling we pick.
                // That is a status line, not a failure.
                token.defer("ConsolePanel::send_error", [this, err]() {
                    if (err.type == MoonrakerErrorType::TIMEOUT) {
                        add_status_line(
                            fmt::format(fmt::runtime(lv_tr("Still running; no reply after {} min")),
                                        helix::IMoonrakerAPI::kMacroTimeoutMs / 60000));
                    } else {
                        NOTIFY_ERROR(lv_tr("Failed to send command: {}"), err.localized_message());
                    }
                });
            },
            helix::IMoonrakerAPI::kMacroTimeoutMs);
    } else {
        spdlog::warn("[{}] No IMoonrakerAPI available", get_name());
    }
}

void ConsolePanel::clear_display() {
    spdlog::debug("[{}] Clearing console display", get_name());
    clear_entries();
    update_visibility();
}
