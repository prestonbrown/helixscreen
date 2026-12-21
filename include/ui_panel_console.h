// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "console_filter_engine.h"
#include "core/observer_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "in_flight_guard.h"
#include "json_fwd.h"
#include "lvgl.h"
#include "moonraker_types.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>

/**
 * @file ui_panel_console.h
 * @brief G-code console panel with command history and real-time streaming
 *
 * Full-featured G-code console overlay for interacting with Klipper via
 * Moonraker. Displays color-coded command history with real-time streaming
 * of G-code responses.
 *
 * ## Features
 * - Command history display from Moonraker gcode_store
 * - Real-time response streaming via notify_gcode_response WebSocket
 * - G-code input field with Enter key submission
 * - Command history navigation (Up/Down arrow keys)
 * - Color-coded output (commands, responses green, errors red)
 * - HTML span parsing for AFC/Happy Hare colored output
 * - Temperature message filtering (periodic T:/B: reports)
 * - Auto-scroll to newest messages (pauses when user scrolls up)
 * - Empty state when no history available
 * ## Moonraker API
 * - server.gcode_store - Fetch command history
 * - notify_gcode_response - Real-time response subscription
 * - printer.gcode.script - Send G-code commands
 */
class ConsolePanel : public OverlayBase {
  public:
    ~ConsolePanel() override;

    // OverlayBase interface
    void init_subjects() override;
    void deinit_subjects();
    void register_callbacks() override;
    const char* xml_component() const override {
        return "console_panel";
    }
    lv_obj_t* create(lv_obj_t* parent) override;
    /// Freed on close, or kept for a fast reopen (OverlayRetention).
    bool destroy_on_close() const override {
        return true;
    }

    [[nodiscard]] const char* get_name() const override {
        return "Console";
    }

    // Lifecycle hooks
    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;
    void on_ui_destroyed() override;

    /// Send the current G-code command from the input field via Moonraker
    void send_gcode_command();
    /// Up/Down in the input step through the command history.
    void step_history(uint32_t key);

    /// Where Up (older) or Down (newer) moves the history cursor: an index into
    /// a history of @p history_size commands, newest at 0, or -1 for the input
    /// the user was typing. nullopt when the key does not move it.
    static std::optional<int> next_history_index(int index, size_t history_size, uint32_t key);

    /// Clear all entries from the console display and show empty state
    void clear_display();

    struct GcodeEntry {
        std::string message;    ///< The G-code command or response text
        double timestamp = 0.0; ///< Unix timestamp from Moonraker
        enum class Type {
            COMMAND, ///< User-entered G-code command
            RESPONSE ///< Klipper response (ok, error, info)
        } type = Type::COMMAND;
        bool is_error = false; ///< True if response contains error (!! prefix)
        /// Monotonic identity, assigned when the entry enters entries_.
        /// 0 means "never assigned" and is never tappable. Never reused, not even
        /// after clear_entries() — a widget that outlives its entry must resolve to
        /// nothing rather than to whatever command later took its slot.
        uint64_t id = 0;
    };

    /// Resolve a tapped widget's entry id back to its entry.
    ///
    /// Returns nullptr when the id is 0 (unassigned) or when the entry has already
    /// been pruned from the buffer, which is the normal outcome for a tap that races
    /// a burst of incoming responses. Callers must handle nullptr; it is not an error.
    ///
    /// Static and container-taking so it is testable without constructing a panel.
    [[nodiscard]] static const GcodeEntry* find_entry_by_id(const std::deque<GcodeEntry>& entries,
                                                            uint64_t id);

    /// The filtering decision, shared by the history and the live paths.
    ///
    /// Both paths route through here: if populate_entries() rendered the fetched
    /// history verbatim while the live path filtered, opening the console would
    /// show a screenful of exactly the noise the filters exist to remove.
    ///
    /// `is_temp` is passed in rather than recomputed because the live path already
    /// derives it on the WebSocket thread, off the main loop.
    ///
    /// Public and static so tests exercise the real predicate instead of a copy.
    [[nodiscard]] static bool should_display(const std::string& message, bool is_temp,
                                             bool filter_temps, bool filter_firmware_noise,
                                             const helix::ui::ConsoleFilterEngine& firmware_filter);

    /// Whether @p entry is shown, under the user's console filter settings as
    /// they stand now and the active printer's @p firmware_filter. The one
    /// display decision for the overlay's history and live paths and the home
    /// console tile. Main thread: reads SettingsManager.
    [[nodiscard]] static bool accepts(const GcodeEntry& entry,
                                      const helix::ui::ConsoleFilterEngine& firmware_filter);

    /// One server.gcode_store row as an entry. Pure, safe on any thread.
    [[nodiscard]] static GcodeEntry entry_from_store(const GcodeStoreEntry& stored);

    /// The response line a notify_gcode_response carries, or nullopt for a
    /// malformed frame, an empty line or a bare "ok". Pure, safe on any thread.
    [[nodiscard]] static std::optional<GcodeEntry>
    entry_from_gcode_response(const nlohmann::json& msg);

    /// Fill @p filter with the active printer's firmware-noise presets plus the
    /// user's own additions and removals. Main thread: reads PrinterState and
    /// SettingsManager.
    static void load_firmware_filter(helix::ui::ConsoleFilterEngine& filter);

  private:
    /// Fetch initial history from Moonraker's server.gcode_store
    void fetch_history();

    /// Replace all displayed entries with the given history (oldest first)
    void populate_entries(const std::vector<GcodeEntry>& entries);

    /// Create a single color-coded console line widget for an entry
    void create_entry_widget(const GcodeEntry& entry);

    /// Remove all entries and child widgets from the container
    void clear_entries();

    /// Scroll to the bottom (newest entries visible)
    void scroll_to_bottom();

    /// Toggle console_container_ vs empty_state_ visibility
    void update_visibility();

    /// Append a single entry, create its widget, and auto-scroll if appropriate
    void add_entry(const GcodeEntry& entry);

    /// Append a line the app itself writes (not Klipper output), styled as a response.
    void add_status_line(const std::string& text);

    /// Subscribe to real-time G-code responses (called from on_activate)
    void subscribe_to_gcode_responses();

    /// Unsubscribe from real-time G-code responses (called from on_deactivating)
    void unsubscribe_from_gcode_responses();

    /// Rebuild the firmware-noise filter engine for the current printer.
    /// Cheap when the printer hasn't changed (compares against firmware_filter_printer_).
    void rebuild_firmware_filter();

    /// Tap handler for a command line: paste it back into the input field.
    /// Refills only — never sends. A mis-tap must not re-run a printer command.
    static void on_entry_clicked(lv_event_t* e);

    /// Copy the command identified by `id` into gcode_input_ and neutralise the
    /// readline browse cursor. No-op if the entry has been pruned.
    void paste_entry(uint64_t id);

    // Widget references
    lv_obj_t* console_container_ = nullptr; ///< Scrollable container for entries
    lv_obj_t* empty_state_ = nullptr;       ///< Shown when no entries
    lv_obj_t* status_label_ = nullptr;      ///< Status message label
    lv_obj_t* gcode_input_ = nullptr;       ///< G-code text input field

    // Data
    std::deque<GcodeEntry> entries_;           ///< History buffer
    static constexpr size_t MAX_ENTRIES = 200; ///< Maximum entries to display
    static constexpr int kFetchCount = 100;    ///< Number of entries to fetch
    /// Source of GcodeEntry::id. Starts at 1 so 0 stays reserved for "unassigned".
    /// Deliberately never reset, including across clear_entries().
    uint64_t next_entry_id_ = 1;

    // Command history (up/down arrow navigation)
    std::deque<std::string> command_history_; ///< Previously sent commands (newest first)
    int history_index_ = -1;                  ///< -1 = not browsing, 0 = most recent
    std::string saved_input_;                 ///< In-progress text saved when browsing history
    static constexpr size_t kMaxHistory = 20; ///< Maximum commands to remember

    // Real-time subscription state
    std::string gcode_handler_name_; ///< Unique handler name for callback registration
    bool is_subscribed_ = false;     ///< True if subscribed to notify_gcode_response
    /// Single-flight guard for the gcode_store fetch, with a 30s self-heal so a
    /// silently-lost response can't wedge fetches permanently. See in_flight_guard.h.
    helix::InFlightGuard fetch_guard_{std::chrono::milliseconds(30000)};
    bool user_scrolled_up_ = false; ///< True if user manually scrolled up

    // Firmware-noise patterns, rebuilt on every on_activate() so user pattern
    // edits take effect when returning from the settings overlay.
    helix::ui::ConsoleFilterEngine firmware_filter_;

    // Timestamp display (responsive: medium+ breakpoints only)
    bool show_timestamps_ = false; ///< True if screen is large enough for timestamps

    // Subjects
    SubjectManager subjects_;
    char status_buf_[128] = {};
    helix::Subject status_subject_{};
    helix::Subject status_visible_subject_{}; ///< 1 = status text visible, 0 = hidden
    helix::Subject has_entries_subject_{};    ///< 1 = has console entries, 0 = empty
};

/**
 * @brief Get global ConsolePanel instance
 * @return Reference to the singleton panel
 *
 * Creates the instance on first call. Used by static callbacks.
 */
inline ConsolePanel& get_global_console_panel() {
    return helix::lazy_global<ConsolePanel>("ConsolePanel");
}
