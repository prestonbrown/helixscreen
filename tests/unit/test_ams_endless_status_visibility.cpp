// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_endless_status_visibility.cpp
 * @brief Visibility gating of the ams_endless_status component.
 *
 * The spool editor shows the line whenever there is something truthful to say:
 * its job is explaining the greyed backup dropdown. Hidden(0) hides it: a
 * printer without the mechanism has no truthful sentence.
 */

#include "../test_fixtures.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/update_queue.h"

#include <lvgl.h>

#include "../catch_amalgamated.hpp"

using helix::printer::EndlessSpoolStatusKind;

namespace {

constexpr int to_int(EndlessSpoolStatusKind kind) {
    return static_cast<int>(kind);
}

// The endless subjects live on the AmsState singleton, which registers them
// into the global XML scope separately from the fixture's PrinterState.
lv_subject_t* endless_state_subject() {
    helix::AmsState::instance().init_subjects(true); // before XML creation so bindings resolve
    lv_subject_t* subj = helix::AmsState::instance().get_endless_state_subject();
    REQUIRE(subj != nullptr);
    return subj;
}

void set_endless_state(EndlessSpoolStatusKind kind) {
    lv_subject_set_int(endless_state_subject(), to_int(kind));
    helix::ui::UpdateQueue::instance().drain();
}

lv_obj_t* create_endless_status(XMLTestFixture& fixture, const char** attrs) {
    // register_component() only resolves top-level ui_xml/, and this component
    // lives in ui_xml/components/ — register the file directly.
    lv_result_t reg =
        lv_xml_register_component_from_file("A:ui_xml/components/ams_endless_status.xml");
    REQUIRE(reg == LV_RESULT_OK);
    lv_obj_t* root = fixture.create_component("ams_endless_status", attrs);
    REQUIRE(root != nullptr);
    return root;
}

} // namespace

TEST_CASE("ams_endless_status speaks in every state but Hidden", "[ams][xml]") {
    XMLTestFixture fixture;

    // Subject init must precede XML creation so the component's bindings resolve.
    endless_state_subject();
    lv_obj_t* root = create_endless_status(fixture, nullptr);

    set_endless_state(EndlessSpoolStatusKind::Hidden);
    REQUIRE(lv_obj_is_hidden(root));

    for (const auto kind :
         {EndlessSpoolStatusKind::On, EndlessSpoolStatusKind::Off, EndlessSpoolStatusKind::Unknown,
          EndlessSpoolStatusKind::NeedsPlugin, EndlessSpoolStatusKind::OnWithoutBackup}) {
        CAPTURE(to_int(kind));
        set_endless_state(kind);
        CHECK_FALSE(lv_obj_is_hidden(root));
    }

    // Reactive both directions, not just at creation.
    set_endless_state(EndlessSpoolStatusKind::Hidden);
    CHECK(lv_obj_is_hidden(root));
}
