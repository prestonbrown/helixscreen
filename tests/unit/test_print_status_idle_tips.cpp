// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The idle Print Status tile's tip: it runs only while the tile is idle and on
// screen, a tap on it opens that tip, and the tile config turns it off.

#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/scoped_moonraker_api.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "featured_tip.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "src/ui/panel_widgets/print_status_widget.h"
#include "src/ui/panel_widgets/tips_model.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// A Print Status tile beside a mock Moonraker, so the featured-line poll has a
/// database to read.
class IdleTipsFixture : public LVGLUITestFixture {
  public:
    IdleTipsFixture()
        : client_(MoonrakerClientMock::PrinterType::VORON_24), api_(client_, get_printer_state()),
          scoped_api_(&api_) {
        PanelWidgetManager::instance().init_widget_subjects();
        helix::test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    // A featured line holds every tip line for one rotation; let it pass.
    ~IdleTipsFixture() override {
        UITest::advance_ms(61000);
        helix::test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    void set_state(PrintJobState state) {
        helix::test::set_wire_state(get_printer_state(), state);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    MoonrakerClientMock client_;
    MoonrakerAPIMock api_;
    ScopedMoonrakerApi scoped_api_;
};

std::string tip_text() {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, "print_status_status_text");
    REQUIRE(subject != nullptr);
    return lv_subject_get_string(subject);
}

int tile_int(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

} // namespace

TEST_CASE_METHOD(IdleTipsFixture,
                 "idle print status: the tip runs only while the idle tile is on screen",
                 "[print_status_widget][idle_tips]") {
    PanelWidgetHarness<PrintStatusWidget> h(test_screen(), PrintStatusWidget::kWidgetId);
    h.resize(8, 6, 446, 330);
    CHECK_FALSE(tips_model::polling());

    h.widget().on_activate();
    CHECK(tips_model::polling());
    CHECK_FALSE(tip_text().empty());
    CHECK(tile_int("print_status_tile_show_tip") == 1);

    // A job holds the machine: the tip stops and the tile shows the print.
    set_state(PrintJobState::PRINTING);
    CHECK_FALSE(tips_model::polling());
    set_state(PrintJobState::STANDBY);
    CHECK(tips_model::polling());

    // Off screen, nothing runs.
    h.widget().on_deactivate();
    CHECK_FALSE(tips_model::polling());
}

TEST_CASE_METHOD(IdleTipsFixture, "idle print status: a tap on the tip opens that tip",
                 "[print_status_widget][idle_tips]") {
    PanelWidgetHarness<PrintStatusWidget> h(test_screen(), PrintStatusWidget::kWidgetId);
    h.resize(8, 6, 446, 330);
    client_.mock_db_set(featured_tip::kNamespace, featured_tip::kKey,
                        nlohmann::json{{"id", "idle-tap"},
                                       {"title", "Measure twice, slice once."},
                                       {"source", "Print Handy"}});
    h.widget().on_activate();
    REQUIRE(UITest::advance_until([] { return tip_text() == "Measure twice, slice once."; }, 2000));

    lv_obj_t* tip = h.child("ps_idle_tip");
    REQUIRE(tip != nullptr);
    lv_obj_send_event(lv_obj_find_by_name(tip, "tip_container"), LV_EVENT_CLICKED, nullptr);
    UITest::advance_ms(50);
    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    lv_obj_t* title = lv_obj_find_by_name(dialog, "dialog_title");
    REQUIRE(title != nullptr);
    CHECK(std::string(lv_label_get_text(title)) == "Print Handy");
    Modal::hide(dialog);
    h.widget().on_deactivate();
}

TEST_CASE_METHOD(IdleTipsFixture, "idle print status: the tile config turns the tip off",
                 "[print_status_widget][idle_tips]") {
    PanelWidgetHarness<PrintStatusWidget> h(
        test_screen(), HarnessConfig{{{PrintStatusWidget::kConfigIdleTips, false}}},
        PrintStatusWidget::kWidgetId);
    h.resize(8, 6, 446, 330);
    h.widget().on_activate();
    CHECK_FALSE(tips_model::polling());
    CHECK(tile_int("print_status_tile_show_tip") == 0);
    h.widget().on_deactivate();
}
