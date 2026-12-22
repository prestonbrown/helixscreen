// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"
#include "ui_wizard_summary.h"
#include "ui_wizard_telemetry.h"

#include "../lvgl_ui_test_fixture.h"
#include "config.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Updates & Data and Review show statistics, and its (i) explains them",
                 "[xml][settings][setting_toggle_row][wizard][telemetry]") {
    auto* cfg = Config::get_instance();
    const nlohmann::json printers_before = cfg->get<nlohmann::json>("/printers", nlohmann::json());
    cfg->set<nlohmann::json>("/printers", nlohmann::json{{"default", nlohmann::json::object()}});

    helix::wizard::Step* steps[] = {get_wizard_telemetry_step(), get_wizard_summary_step()};
    for (helix::wizard::Step* step : steps) {
        CAPTURE(step->component_name());
        step->register_callbacks();
        lv_obj_t* root = step->create(test_screen());
        REQUIRE(root != nullptr);
        lv_obj_t* telemetry = lv_obj_find_by_name(root, "row_telemetry");
        REQUIRE(telemetry != nullptr);
        for (lv_obj_t* o = telemetry; o && o != root; o = lv_obj_get_parent(o)) {
            CHECK_FALSE(lv_obj_is_hidden(o));
        }

        lv_obj_send_event(lv_obj_find_by_name(telemetry, "info_modal_btn"), LV_EVENT_CLICKED,
                          nullptr);
        CHECK(ModalStack::instance().dialog_for_component("telemetry_info_modal") != nullptr);
        Modal::hide(ModalStack::instance().top_dialog());
        process_lvgl(5);
        step->cleanup();
        lv_obj_delete(root);
    }
    cfg->set<nlohmann::json>("/printers", printers_before);
    helix::ui::UpdateQueue::instance().drain();
}
