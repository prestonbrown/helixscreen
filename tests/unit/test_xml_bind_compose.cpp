// tests/unit/test_xml_bind_compose.cpp
// SPDX-License-Identifier: GPL-3.0-or-later
//
// XML bindings against subjects that die or are already dead. How several bindings on one
// property compose is covered in lib/helix-xml/tests/cases/test_bind_compose.c.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/strict_anomalies.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml_expr.h"

#include <memory>

#include "../catch_amalgamated.hpp"

TEST_CASE_METHOD(LVGLTestFixture, "a cond binding outlives a subject it reads without reading it",
                 "[xml][1983]") {
    // The shape of motion_panel.xml: one subject dies with its panel, the other is a
    // setting that outlives it, and the widget is still there when the setting fires.
    auto panel_tab = std::make_unique<helix::Subject>();
    panel_tab->init_int(0);
    helix::Subject setting;
    setting.init_int(0);
    REQUIRE(lv_xml_register_subject(nullptr, "cond_lifetime_tab", panel_tab->get()) ==
            LV_RESULT_OK);
    REQUIRE(lv_xml_register_subject(nullptr, "cond_lifetime_setting", &setting) == LV_RESULT_OK);
    REQUIRE(lv_xml_register_component_from_data(
                "cond_lifetime_view",
                "<component><view extends=\"lv_obj\">"
                "<bind_flag_if cond=\"cond_lifetime_tab eq 0 and cond_lifetime_setting ne 0\" "
                "flag=\"hidden\"/></view></component>") == LV_RESULT_OK);
    auto* view =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "cond_lifetime_view", nullptr));
    REQUIRE(view != nullptr);

    lv_subject_set_int(&setting, 1);
    REQUIRE(lv_obj_is_hidden(view));

    panel_tab.reset();
    helix::ui::UpdateQueue::instance().drain(); // runs the queued free of its node
    lv_subject_set_int(&setting, 0); // reads freed storage if the binding still evaluates

    CHECK(lv_obj_is_hidden(view));
    lv_obj_delete(view);
    setting.reset();
    lv_xml_unregister_subject(nullptr, "cond_lifetime_tab");
    lv_xml_unregister_subject(nullptr, "cond_lifetime_setting");
}

TEST_CASE_METHOD(LVGLTestFixture, "a binding made on a deinitialised subject never reads it",
                 "[xml][1983]") {
    // This case binds to a deinitialized subject on purpose.
    helix::test::AllowAnomaly refusal("observer_refused_deinit_subject");
    helix::Subject gone;
    gone.init_int(0);
    gone.reset();
    helix::Subject live;
    live.init_int(0);
    REQUIRE(lv_xml_register_subject(nullptr, "bind_gone_subject", &gone) == LV_RESULT_OK);
    REQUIRE(lv_xml_register_subject(nullptr, "bind_live_subject", &live) == LV_RESULT_OK);
    lv_xml_expr_t* expr = lv_xml_expr_compile(
        "bind_gone_subject + bind_live_subject",
        [](void*, const char* name) { return lv_xml_get_subject(nullptr, name); }, nullptr);
    REQUIRE(expr != nullptr);

    int fires = 0;
    lv_obj_t* owner = lv_obj_create(test_screen());
    lv_xml_expr_bind(
        expr, owner, [](void* fired, int32_t) { ++*static_cast<int*>(fired); }, &fires);
    lv_subject_set_int(&live, 1);

    CHECK(fires == 0);
    lv_obj_delete(owner);
    live.reset();
    lv_xml_unregister_subject(nullptr, "bind_gone_subject");
    lv_xml_unregister_subject(nullptr, "bind_live_subject");
}
