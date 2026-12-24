// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_notification_history_panel_refresh.cpp
 * @brief The open notification panel must show notifications that arrive while
 *        it is visible (prestonbrown/helixscreen#1525).
 *
 * The seam this pins: NotificationHistory keeps a revision counter bumped on
 * add()/clear(), NotificationManager publishes it into the
 * notification_history_version subject whenever the badge refreshes, and the
 * panel observes that subject and rebuilds its list. Killing either half of
 * that chain fails the arrival test below.
 */

#include "ui_nav.h"
#include "ui_nav_manager.h"
#include "ui_notification_history.h"
#include "ui_notification_manager.h"
#include "ui_panel_notification_history.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/notification_history_panel_test_access.h"
#include "../test_helpers/widget_in_tree.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_state.h"

#include <cstring>
#include <memory>

#include "../catch_amalgamated.hpp"

using helix::ui::UpdateQueue;

namespace {

NotificationHistoryEntry make_entry(const char* title, const char* message) {
    NotificationHistoryEntry entry = {};
    entry.timestamp_ms = lv_tick_get();
    entry.severity = ToastSeverity::INFO;
    entry.was_modal = false;
    entry.was_read = false;
    strncpy(entry.title, title, sizeof(entry.title) - 1);
    strncpy(entry.message, message, sizeof(entry.message) - 1);
    return entry;
}

/// Owns the NotificationHistoryPanel built from the production XML component.
struct NotificationHistoryPanelFixture : public LVGLUITestFixture {
    NotificationHistoryPanelFixture() {
        helix::ui::notification_init_subjects();

        auto& history = NotificationHistory::instance();
        history.clear();

        panel_ = std::make_unique<NotificationHistoryPanel>(state(), nullptr);
        panel_->init_subjects();

        // The panel resolves its severity_card / header_bar dependency chain
        // through the production tree this fixture registers.
        root_ = static_cast<lv_obj_t*>(
            lv_xml_create(lv_screen_active(), "notification_history_panel", nullptr));
        if (root_) {
            panel_->setup(root_, lv_screen_active());
        }
    }

    ~NotificationHistoryPanelFixture() override {
        if (root_ && helix::test::widget_in_tree(root_)) {
            lv_obj_delete(root_);
        }
        root_ = nullptr;
        UpdateQueue::instance().drain();
        panel_.reset();
        UpdateQueue::instance().drain();
    }

    /// The live item container, or nullptr if the tree did not build.
    lv_obj_t* content() const {
        return root_ ? lv_obj_find_by_name(root_, "overlay_content") : nullptr;
    }

    std::unique_ptr<NotificationHistoryPanel> panel_;
    lv_obj_t* root_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(NotificationHistoryPanelFixture,
                 "NotificationHistoryPanel: an arrival rebuilds the open list once",
                 "[ui][notifications][1525]") {
    REQUIRE(root_ != nullptr);
    lv_obj_t* overlay = content();
    REQUIRE(overlay != nullptr);

    NotificationHistory::instance().add(make_entry("Entry One", "before the panel opened"));
    panel_->refresh();
    REQUIRE(lv_obj_get_child_count(overlay) == 1);

    // What production entry points do after writing the store.
    NotificationHistory::instance().add(make_entry("Entry Two", "arrived while open"));
    helix::ui::notification_refresh_from_history();
    UpdateQueue::instance().drain();
    REQUIRE(lv_obj_get_child_count(overlay) == 2);
    lv_obj_t* title = lv_obj_find_by_name(overlay, "item_title"); // newest first
    REQUIRE(title != nullptr);
    REQUIRE(std::string(lv_label_get_text(title)) == "Entry Two");

    // The same version delivered again must not rebuild: the item survives.
    NotificationHistoryPanelTestAccess::handle_history_version_change(*panel_, 7);
    lv_obj_t* item = lv_obj_find_by_name(overlay, "item_title");
    REQUIRE(item != nullptr);
    NotificationHistoryPanelTestAccess::handle_history_version_change(*panel_, 7);
    CHECK(lv_obj_find_by_name(overlay, "item_title") == item);
}

TEST_CASE_METHOD(NotificationHistoryPanelFixture,
                 "NotificationHistoryPanel: a hidden panel does not eat the unread badge",
                 "[ui][notifications][1525]") {
    REQUIRE(root_ != nullptr);

    // NavigationManager::go_back() only hides an overlay's widget tree; it is
    // never destroyed and the version observer stays attached.
    lv_obj_set_hidden(root_, true);

    NotificationHistory::instance().add(make_entry("Entry One", "arrived while hidden"));
    helix::ui::notification_refresh_from_history();
    UpdateQueue::instance().drain();

    CHECK(NotificationHistory::instance().get_unread_count() == 1);
    CHECK(NotificationHistory::instance().get_highest_unread_severity() == ToastSeverity::INFO);

    auto entries = NotificationHistory::instance().get_all();
    REQUIRE_FALSE(entries.empty());
    CHECK_FALSE(entries.front().was_read);
}

TEST_CASE_METHOD(NotificationHistoryPanelFixture,
                 "NotificationHistoryPanel: teardown withdraws its observer and row subjects",
                 "[ui][notifications][1525]") {
    REQUIRE(root_ != nullptr);
    lv_subject_t* subject = helix::ui::notification_history_version_subject();
    REQUIRE(subject != nullptr);
    REQUIRE(lv_ll_get_len(&subject->subs_ll) == 1);
    NotificationHistory::instance().add(make_entry("Entry One", "a row"));
    panel_->refresh();
    REQUIRE(lv_xml_get_subject(nullptr, "notification_row_title_0") != nullptr);
    REQUIRE(lv_xml_get_subject(nullptr, "notification_row_has_action_0") != nullptr);

    // Production order: widgets first, then the panel.
    lv_obj_delete(root_);
    root_ = nullptr;
    UpdateQueue::instance().drain();
    panel_->deinit_subjects();
    // A later init and rebuild must not bind to the dead rows' names.
    CHECK(lv_xml_get_subject(nullptr, "notification_row_title_0") == nullptr);
    CHECK(lv_xml_get_subject(nullptr, "notification_row_has_action_0") == nullptr);
    panel_.reset();
    UpdateQueue::instance().drain();
    CHECK(lv_ll_get_len(&subject->subs_ll) == 0);
}

TEST_CASE_METHOD(NotificationHistoryPanelFixture,
                 "NotificationHistoryPanel: a notification arriving before the queued push shows",
                 "[ui][notifications][overlay]") {
    REQUIRE(root_ != nullptr);
    lv_obj_t* overlay = content();
    REQUIRE(overlay != nullptr);
    lv_obj_t* base = lv_obj_create(lv_screen_active());
    lv_obj_t* panels[kUiPanelCount] = {nullptr};
    panels[static_cast<int>(helix::PanelId::Home)] = base;
    NavigationManager::instance().set_panels(panels);

    // How the manager opens it: built hidden, push queued.
    lv_obj_set_hidden(root_, true);
    panel_->refresh();
    REQUIRE(lv_obj_get_child_count(overlay) == 0);
    helix::nav::register_overlay(root_, nullptr);
    helix::nav::push_overlay(root_);
    REQUIRE(helix::nav::is_push_pending(root_));

    // The version observer's apply can drain ahead of the push.
    NotificationHistory::instance().add(make_entry("Entry One", "arrived before the push"));
    NotificationHistoryPanelTestAccess::handle_history_version_change(
        *panel_, static_cast<int32_t>(NotificationHistory::instance().version()));
    CHECK(lv_obj_get_child_count(overlay) == 1);

    UpdateQueue::instance().drain();
    REQUIRE(helix::nav::is_on_top(root_));
    helix::nav::go_back();
    UpdateQueue::instance().drain();
    helix::nav::unregister_overlay(root_);
    lv_obj_delete(base);
}

TEST_CASE_METHOD(LVGLUITestFixture, "NotificationHistoryPanel: only a row with an action runs one",
                 "[ui][notifications]") {
    // The XML row's click callback reaches the app's panel, so this drives that one.
    helix::ui::notification_init_subjects();
    NotificationHistory::instance().clear();
    auto& panel = get_global_notification_history_panel();
    panel.init_subjects();
    lv_obj_t* root = static_cast<lv_obj_t*>(
        lv_xml_create(lv_screen_active(), "notification_history_panel", nullptr));
    REQUIRE(root != nullptr);
    panel.setup(root, lv_screen_active());

    std::string ran;
    helix::ui::set_notification_action_handler("history_tap_test",
                                               [&ran](const std::string& arg) { ran = arg; });
    NotificationHistoryEntry acting = make_entry("Acting", "has an action");
    acting.severity = ToastSeverity::ERROR;
    strncpy(acting.action, "history_tap_test:tapped", sizeof(acting.action) - 1);
    NotificationHistory::instance().add(make_entry("Plain", "no action"));
    NotificationHistory::instance().add(acting);
    panel.refresh();

    lv_obj_t* overlay = lv_obj_find_by_name(root, "overlay_content");
    REQUIRE(overlay != nullptr);
    REQUIRE(lv_obj_get_child_count(overlay) == 2);
    lv_obj_t* first = lv_obj_get_child(overlay, 0); // newest first: "Acting"
    lv_obj_t* second = lv_obj_get_child(overlay, 1);
    CHECK(lv_obj_is_clickable(first));
    CHECK_FALSE(lv_obj_is_clickable(second));
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(first, "icon_error")));
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(first, "icon_info")));

    panel.handle_item_clicked(1);
    panel.handle_item_clicked(7);
    CHECK(ran.empty());
    lv_obj_send_event(first, LV_EVENT_CLICKED, nullptr);
    UpdateQueue::instance().drain();
    CHECK(ran == "tapped");

    helix::ui::set_notification_action_handler("history_tap_test", {});
    lv_obj_delete(root);
    UpdateQueue::instance().drain();
    panel.deinit_subjects();
    NotificationHistory::instance().clear();
}
