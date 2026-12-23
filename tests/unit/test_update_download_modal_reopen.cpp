// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_update_download_modal_reopen.cpp
 * @brief A failed update is shown even after its download dialog was dismissed
 *
 * update_download_modal is the only thing bound to download_status, and a
 * backdrop tap, ESC or a modal-stack sweep closes it without stopping the
 * download worker. An error reported after that has nowhere to appear unless
 * the overlay brings the dialog back (prestonbrown/helixscreen#1727).
 */

#include "ui_modal.h"
#include "ui_settings_updates.h"
#include "ui_update_notify_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "core/update_queue.h"
#include "notice.h"
#include "system/update_checker.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::settings::get_updates_settings_overlay;
using DownloadStatus = UpdateChecker::DownloadStatus;

namespace {

constexpr const char* kDownloadModal = "update_download_modal";

void settle() {
    helix::ui::UpdateQueue::instance().drain();
    lv_timer_handler();
    helix::ui::UpdateQueue::instance().drain();
}

bool download_modal_on_top() {
    return ModalStack::instance().top_component_name() == kDownloadModal;
}

/// Closes the dialog the way a backdrop tap does: through the modal system,
/// never through UpdatesSettingsOverlay::hide_update_download_modal().
void dismiss_by_backdrop() {
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    Modal::hide(dialog, ModalCloseReason::BackdropTap);
    settle();
}

std::string download_text() {
    return lv_subject_get_string(UpdateChecker::instance().download_text_subject());
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "Update download dialog returns to show a later failure",
                 "[update_checker][download][modal][1727]") {
    auto& checker = UpdateChecker::instance();
    checker.init();
    auto& overlay = get_updates_settings_overlay();

    overlay.show_update_download_modal();
    settle();
    REQUIRE(download_modal_on_top());

    SECTION("a backdrop-dismissed dialog reopens on the error, showing its text") {
        checker.report_download_status(DownloadStatus::Downloading, 40, "Downloading...");
        settle();
        dismiss_by_backdrop();
        REQUIRE_FALSE(download_modal_on_top());

        checker.report_download_status(DownloadStatus::Error, 0, "Error: Download failed",
                                       "Failed to download update file");
        settle();

        CHECK(download_modal_on_top());
        CHECK(lv_subject_get_int(checker.download_status_subject()) ==
              static_cast<int>(DownloadStatus::Error));
        CHECK(download_text() == "Error: Download failed");
    }

    SECTION("a dialog the user closed stays closed") {
        overlay.hide_update_download_modal();
        settle();
        REQUIRE_FALSE(download_modal_on_top());

        checker.report_download_status(DownloadStatus::Error, 0, "Error: Download failed");
        settle();

        CHECK_FALSE(download_modal_on_top());
    }

    SECTION("an error while the dialog is up opens no second one") {
        checker.report_download_status(DownloadStatus::Error, 0, "Error: Download failed");
        settle();

        CHECK(download_modal_on_top());
        lv_obj_t* top = ModalStack::instance().top_dialog();
        Modal::hide(top, ModalCloseReason::ButtonPress);
        settle();
        CHECK_FALSE(download_modal_on_top());
    }

    SECTION("progress after a dismissal does not bring the dialog back") {
        checker.report_download_status(DownloadStatus::Downloading, 10, "Downloading...");
        settle();
        dismiss_by_backdrop();

        checker.report_download_status(DownloadStatus::Downloading, 60, "Downloading...");
        checker.report_download_status(DownloadStatus::Verifying, 100, "Verifying...");
        settle();

        CHECK_FALSE(download_modal_on_top());
    }

    overlay.hide_update_download_modal();
    settle();
}

TEST_CASE_METHOD(LVGLUITestFixture, "A closing modal leaves a markdown widget its own data",
                 "[update_checker][modal][ui_markdown]") {
    auto& checker = UpdateChecker::instance();
    checker.init();
    helix::ui::show_update_notification();
    settle();
    lv_obj_t* markdown = lv_obj_find_by_name(ModalStack::instance().top_dialog(), "changelog_text");
    REQUIRE(markdown != nullptr);
    REQUIRE(lv_obj_get_user_data(markdown) != nullptr);

    // A parent hears LV_EVENT_DELETE before its children, so the slot the widget's
    // own delete handler is about to free through can still be read here.
    struct Seen {
        lv_obj_t* markdown;
        bool ran = false;
        bool had_data = false;
    } seen{markdown};
    lv_obj_add_event_cb(
        lv_obj_get_parent(markdown),
        [](lv_event_t* e) {
            auto* s = static_cast<Seen*>(lv_event_get_user_data(e));
            s->ran = true;
            s->had_data = lv_obj_get_user_data(s->markdown) != nullptr;
        },
        LV_EVENT_DELETE, &seen);

    helix::ui::hide_update_notification();
    process_lvgl(400); // the exit animation ends and the tree is deleted
    settle();
    REQUIRE(seen.ran);
    CHECK(seen.had_data);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Update notification shows again after a backdrop dismissal",
                 "[update_checker][modal][widget_ref]") {
    // show_update_notification() opens the dialog only while its handle is
    // empty. A backdrop tap closes the dialog without reaching
    // hide_update_notification(), so the handle has to notice the delete
    // itself or the next check's notification never appears.
    auto& checker = UpdateChecker::instance();
    checker.init();

    helix::ui::show_update_notification();
    settle();
    REQUIRE(ModalStack::instance().top_component_name() == "update_notify_modal");

    dismiss_by_backdrop();
    process_lvgl(400); // the exit animation ends and the tree is deleted
    settle();
    REQUIRE(ModalStack::instance().top_component_name().empty());

    helix::publish_ui_request({helix::UiRequestKind::ShowUpdateNotification});
    settle();
    CHECK(ModalStack::instance().top_component_name() == "update_notify_modal");

    helix::ui::hide_update_notification();
    settle();
}

namespace {

int g_status_sentinel_fires = 0;

void status_sentinel_cb(lv_observer_t* /*observer*/, lv_subject_t* /*subject*/) {
    ++g_status_sentinel_fires;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Updates overlay outlives an UpdateChecker shutdown without touching freed "
                 "observers",
                 "[update_checker][download][lifetime][2145]") {
    // Application::shutdown() stops UpdateChecker, which deinits its subjects
    // and frees every observer node on them, before StaticPanelRegistry
    // destroys the settings overlays. The overlay's download_status guard has
    // to know its node is already gone, or its reset() unlinks freed memory.
    auto& checker = UpdateChecker::instance();
    checker.init();
    lv_subject_t* status = checker.download_status_subject();

    {
        helix::settings::UpdatesSettingsOverlay overlay;
        overlay.show_update_download_modal();
        settle();
        overlay.hide_update_download_modal();
        process_lvgl(400);
        settle();

        checker.shutdown();
        checker.init();

        g_status_sentinel_fires = 0;
        lv_subject_add_observer(status, status_sentinel_cb, nullptr);
        g_status_sentinel_fires = 0;
    } // ~UpdatesSettingsOverlay resets the guard

    checker.report_download_status(DownloadStatus::Downloading, 10, "Downloading...");
    settle();
    CHECK(g_status_sentinel_fires == 1);
    checker.shutdown();
}
