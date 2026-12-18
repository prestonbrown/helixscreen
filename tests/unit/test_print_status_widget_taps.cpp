// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_status_widget_taps.cpp
 * @brief Which taps on the home Print Status tile open Print Files
 *
 * On the home grid every descendant of a tile bubbles its events up to the
 * tile (set_event_bubble_recursive, for edit mode). A tap on a child with its
 * own action must not also run the tile's, and a tile disabled for want of a
 * connection must not act on a tap that bubbled up from a child: LVGL checks
 * DISABLED only on the object the finger landed on.
 */

#include "ui_nav_manager.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/widget_in_tree.h"
#include "app_constants.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/print_status_widget.h"
#include "src/ui/panel_widgets/tip_line.h"

#include <chrono>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr int kConnected = 2;
constexpr int kDisconnected = 0;

struct PrintStatusTapFixture : public LVGLUITestFixture {
    PrintStatusTapFixture() {
        // The tile ignores taps for a second after process start; a test run
        // that reaches here sooner would pass for that reason alone.
        const auto since_start =
            std::chrono::steady_clock::now() - app_constants::startup::kProcessStartTime;
        if (since_start < app_constants::startup::kPrintStartGracePeriod) {
            std::this_thread::sleep_for(app_constants::startup::kPrintStartGracePeriod -
                                        since_start);
        }
        // Production registers these with the widget at startup.
        TipLine::register_xml_callbacks();
        lv_xml_register_event_cb(nullptr, "print_card_clicked_cb",
                                 PrintStatusWidget::print_card_clicked_cb);
        page_ = lv_obj_create(test_screen());
        lv_obj_set_size(page_, 800, 600);
        tile_ = static_cast<lv_obj_t*>(lv_xml_create(page_, "panel_widget_print_status", nullptr));
        REQUIRE(tile_ != nullptr);
        // What the home grid does to every page it fills.
        ui::set_event_bubble_recursive(page_);
        widget_.attach_tile(tile_, test_screen());
        process_lvgl(10);
    }

    ~PrintStatusTapFixture() override {
        widget_.detach_tile();
        if (page_ && test::widget_in_tree(page_)) {
            lv_obj_delete(page_);
        }
        ui::UpdateQueue::instance().drain();
    }

    void set_connection(int value) {
        lv_subject_set_int(
            get_printer_state().network_state().get_printer_connection_state_subject(), value);
        ui::UpdateQueue::instance().drain();
        process_lvgl(10);
    }

    /// Sends a click to `target` the way the indev does, so it bubbles, and
    /// reports the base panel afterwards.
    PanelId tap(const char* target_name) {
        lv_obj_t* target = lv_obj_find_by_name(tile_, target_name);
        REQUIRE(target != nullptr);
        NavigationManager::instance().set_active(PanelId::Home);
        lv_obj_send_event(target, LV_EVENT_CLICKED, nullptr);
        ui::UpdateQueue::instance().drain();
        return NavigationManager::instance().get_active();
    }

    PrintStatusWidget widget_{PrintStatusWidget::kWidgetId};
    lv_obj_t* page_ = nullptr;
    lv_obj_t* tile_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(PrintStatusTapFixture, "A tap on the idle tip opens the tip, not Print Files",
                 "[print_status][print_status_taps]") {
    set_connection(kConnected);

    // The tile's own tap opens Print Files from a child without an action.
    REQUIRE(tap("ps_idle_greeting") == PanelId::PrintSelect);

    CHECK(tap("tip_container") == PanelId::Home);
}

TEST_CASE_METHOD(PrintStatusTapFixture,
                 "A disconnected tile ignores a tap that bubbles up from a child",
                 "[print_status][print_status_taps]") {
    set_connection(kConnected);
    REQUIRE(tap("ps_idle_greeting") == PanelId::PrintSelect);

    set_connection(kDisconnected);
    REQUIRE(lv_obj_has_state(tile_, LV_STATE_DISABLED));

    CHECK(tap("ps_idle_greeting") == PanelId::Home);
}
