// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_standalone_dryer_init_order.cpp
 * @brief The registry's version subject is live when the AMS subjects come up, in the
 *        order the app initializes them, so the filament panel's dryer entry follows it.
 */

#include "ui_ams_dryer_entry.h"

#include "../../lvgl_ui_test_fixture.h"
#include "../../test_helpers/subject_initializer_test_access.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "standalone_dryer.h"

#include <lvgl.h>

#include "../../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLUITestFixture,
                 "The dryer entry follows the registry after the app's own subject init",
                 "[standalone_dryer][ams_dryer_entry][init_order]") {
    auto& registry = standalone_dryer::StandaloneDryerRegistry::instance();
    registry.deinit_subjects();
    AmsState::instance().deinit_subjects();

    SubjectInitializer si;
    SubjectInitializerTestAccess::init_core_and_state(si);
    REQUIRE(registry.version_subject() != nullptr);

    standalone_dryer::DryerSpec spec;
    spec.id = "dryer";
    spec.name = "Test dryer";
    spec.limits = {45.0f, 85.0f, 60, 2880};
    spec.zones = {{"a", "Chamber A"}};
    standalone_dryer::DryerControl control;
    control.start = [](const std::string&, auto, int) { return AmsErrorHelper::success(); };
    control.stop = [](const std::string&) { return AmsErrorHelper::success(); };
    REQUIRE(registry.add_dryer("plugin:order-test", std::move(spec), std::move(control)).empty());
    helix::ui::UpdateQueue::instance().drain();

    lv_subject_t* visible = lv_xml_get_subject(nullptr, "ams_dryer_entry_visible");
    REQUIRE(visible != nullptr);
    const bool box_free = AmsState::instance().get_backend() == nullptr ||
                          AmsState::instance().get_backend()->get_environment_zones(-1).empty();
    CHECK(lv_subject_get_int(visible) == (box_free ? 1 : 0));

    registry.remove_owner("plugin:order-test");
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(visible) == 0);
}
