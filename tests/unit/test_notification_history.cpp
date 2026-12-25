// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_nav_manager.h"
#include "ui_notification.h"
#include "ui_notification_history.h"
#include "ui_presentation_gate.h"
#include "ui_toast_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "action_prompt_modal.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "printer_state.h"
#include "recovery_fault_overlay.h"
#include "recovery_modal_presenter.h"

#include <atomic>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// Helper to create a test entry
static NotificationHistoryEntry make_entry(ToastSeverity severity, const char* message,
                                           bool was_modal = false) {
    NotificationHistoryEntry entry = {};
    entry.timestamp_ms = 1000; // Fixed timestamp for testing
    entry.severity = severity;
    entry.was_modal = was_modal;
    entry.was_read = false;
    strncpy(entry.message, message, sizeof(entry.message) - 1);
    return entry;
}

TEST_CASE("NotificationHistory: newest first, oldest dropped past the cap, clear", "[ui][basic]") {
    NotificationHistory& history = NotificationHistory::instance();
    history.clear();
    REQUIRE(history.count() == 0);

    for (size_t i = 0; i < NotificationHistory::MAX_ENTRIES + 1; i++) {
        history.add(make_entry(ToastSeverity::INFO, ("Message " + std::to_string(i)).c_str()));
    }

    auto entries = history.get_all();
    REQUIRE(history.count() == NotificationHistory::MAX_ENTRIES);
    REQUIRE(entries.size() == NotificationHistory::MAX_ENTRIES);
    REQUIRE(std::string(entries.front().message) ==
            "Message " + std::to_string(NotificationHistory::MAX_ENTRIES));
    REQUIRE(std::string(entries.back().message) == "Message 1"); // "Message 0" is gone

    history.clear();
    REQUIRE(history.count() == 0);
}

TEST_CASE("NotificationHistory: unread count, severity and version", "[ui][unread][version]") {
    NotificationHistory& history = NotificationHistory::instance();
    history.clear();
    REQUIRE(history.get_unread_count() == 0);
    REQUIRE(history.get_highest_unread_severity() == ToastSeverity::INFO);

    uint64_t version = history.version();
    const ToastSeverity added[] = {ToastSeverity::INFO, ToastSeverity::WARNING,
                                   ToastSeverity::ERROR};
    for (size_t i = 0; i < 3; ++i) {
        history.add(make_entry(added[i], "unread"));
        CHECK(history.version() == ++version);
        CHECK(history.get_unread_count() == i + 1);
        CHECK(history.get_highest_unread_severity() == added[i]);
    }

    // The panel refreshes on a version change and its refresh marks all read.
    history.mark_all_read();
    CHECK(history.version() == version);
    CHECK(history.get_unread_count() == 0);
    CHECK(history.get_highest_unread_severity() == ToastSeverity::INFO);

    history.add(make_entry(ToastSeverity::WARNING, "new"));
    CHECK(history.get_unread_count() == 1);
    CHECK(history.get_highest_unread_severity() == ToastSeverity::WARNING);

    version = history.version();
    history.clear();
    CHECK(history.version() == version + 1);
}

TEST_CASE("NotificationHistory: Filter by severity", "[ui][filter]") {
    NotificationHistory& history = NotificationHistory::instance();
    history.clear();

    history.add(make_entry(ToastSeverity::INFO, "Info 1"));
    history.add(make_entry(ToastSeverity::WARNING, "Warning 1"));
    history.add(make_entry(ToastSeverity::ERROR, "Error 1"));
    history.add(make_entry(ToastSeverity::INFO, "Info 2"));
    history.add(make_entry(ToastSeverity::SUCCESS, "Success 1"));

    // Filter by ERROR
    auto errors = history.get_filtered(static_cast<int>(ToastSeverity::ERROR));
    REQUIRE(errors.size() == 1);
    REQUIRE(errors[0].severity == ToastSeverity::ERROR);

    // Filter by INFO
    auto infos = history.get_filtered(static_cast<int>(ToastSeverity::INFO));
    REQUIRE(infos.size() == 2);

    // Filter by WARNING
    auto warnings = history.get_filtered(static_cast<int>(ToastSeverity::WARNING));
    REQUIRE(warnings.size() == 1);

    // Get all (-1)
    auto all = history.get_filtered(-1);
    REQUIRE(all.size() == 5);
}

TEST_CASE("NotificationHistory: Thread-safe concurrent read/write", "[ui][thread][slow]") {
    NotificationHistory& history = NotificationHistory::instance();
    history.clear();

    std::atomic<bool> running{true};
    std::atomic<int> read_count{0};

    // Writer thread
    std::thread writer([&running]() {
        NotificationHistory& history = NotificationHistory::instance();
        int i = 0;
        while (running) {
            char msg[64];
            snprintf(msg, sizeof(msg), "Write %d", i++);
            history.add(make_entry(ToastSeverity::INFO, msg));
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    });

    // Reader threads
    std::vector<std::thread> readers;
    for (int r = 0; r < 3; r++) {
        readers.emplace_back([&running, &read_count]() {
            NotificationHistory& history = NotificationHistory::instance();
            while (running) {
                auto entries = history.get_all();
                read_count++;
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        });
    }

    // Let it run for a bit
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    running = false;

    // Wait for threads
    writer.join();
    for (auto& r : readers) {
        r.join();
    }

    // Should have completed multiple reads without crashes
    REQUIRE(read_count > 0);
}

// Error paths suppress a second modal when the top one already shows the same
// title, read under kModalTitleWidgetName, so every dialog's XML must name its
// title that way (#1389).

namespace {

class DuplicateTitleFixture : public LVGLUITestFixture {
  public:
    DuplicateTitleFixture() {
        modal_.set_gcode_callback([](const std::string&) { /* no-op */ });
    }

    helix::ui::ActionPromptModal modal_;
};

} // namespace

TEST_CASE_METHOD(DuplicateTitleFixture,
                 "Every dialog's title is reachable by the duplicate-title check",
                 "[1389][notification][modal]") {
    auto top_title = [] {
        lv_obj_t* top = helix::ui::modal_get_top();
        REQUIRE(top != nullptr);
        lv_obj_t* label = lv_obj_find_by_name(top, helix::ui::kModalTitleWidgetName);
        REQUIRE(label != nullptr);
        return std::string(lv_label_get_text(label));
    };
    auto drain = [] { helix::ui::UpdateQueue::instance().drain(); };

    // What ui_notification_error pushes.
    lv_obj_t* dialog =
        helix::ui::modal_alert("Printer Error", "Move out of range", ModalSeverity::Error, "OK");
    drain();
    REQUIRE(dialog != nullptr);
    CHECK(top_title() == "Printer Error");
    Modal::hide(dialog);
    drain();

    helix::PromptData prompt;
    prompt.title = "Toolhead jam";
    prompt.text_lines.push_back("Clear the jam and resume.");
    helix::PromptButton resume;
    resume.label = "Resume";
    resume.gcode = "RESUME";
    prompt.buttons.push_back(resume);
    prompt.severity = "error";
    REQUIRE(modal_.show_prompt(test_screen(), prompt));
    drain();
    CHECK(top_title() == "Toolhead jam");
    modal_.hide();
    drain();

    // A fault is a dialog, or with a lane in the hub a panel, which needs a screen below it.
    ToastManager::instance().init();
    lv_obj_t* below = lv_obj_create(test_screen());
    NavigationManager::instance().register_overlay_instance(below, nullptr);
    helix::nav::push_overlay(below);
    drain();
    helix::ui::RecoveryModalPresenter presenter(nullptr);
    helix::ErrorEvent e;
    e.severity = helix::ErrorSeverity::CRITICAL;
    e.title = "Filament tangle";
    e.detail = "Clear it and resume.";
    e.recovery_actions = {{"Resume", "RESUME", "t::resume", "primary"}};
    const bool panel = GENERATE(false, true);
    if (panel) {
        get_printer_state().update_from_status({{"pause_resume", {{"is_paused", true}}}});
        e.hub_blocked = helix::HubBlockedLoad{2, 1, "lane2", "The hub is clear."};
    }
    presenter.present(e);
    drain();
    REQUIRE(presenter.is_visible());
    ui_notification_error("Filament tangle", "Clear it and resume.", true);
    drain();
    lv_obj_t* fault = panel ? nullptr : helix::ui::get_recovery_fault_overlay().surface();
    CHECK(helix::ui::modal_get_top() == fault);
    CHECK(helix::ui::current_app_covers().app_modal);
    ui_notification_error("Printer Error", "Move out of range", true);
    drain();
    CHECK(top_title() == "Printer Error");
    Modal::hide(helix::ui::modal_get_top());
    drain();
    presenter.dismiss();
    drain();
}
