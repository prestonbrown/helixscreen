// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_state_action_detail.cpp
 * @brief AmsState::ams_action_detail names the target lane of a toolchange.
 */

#include "../lvgl_test_fixture.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;

namespace {
/// A lane no tool maps to, as on an ACE or OpenAMS unit the slicer has not mapped.
class UnmappedLaneMock : public AmsBackendMock {
  public:
    UnmappedLaneMock() : AmsBackendMock(4) {}
    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        for (auto& unit : info.units) {
            for (auto& slot : unit.slots) {
                if (slot.global_index == 3) {
                    slot.mapped_tool = -1;
                }
            }
        }
        return info;
    }
};
} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "the toolchange line names the target lane by tool and color",
                 "[ams][ams_state][toolchange]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto mock = std::make_unique<UnmappedLaneMock>();
    auto* mock_ptr = mock.get();
    // Long enough that the change is still under way when it is read.
    mock_ptr->set_operation_delay(60000);
    ams.set_backend(std::move(mock));
    mock_ptr->start();
    ams.sync_from_backend();
    const auto text = [&] {
        return std::string(lv_subject_get_string(ams.get_toolchange_next_text_subject()));
    };
    const auto shown = [&] { return lv_subject_get_int(ams.get_toolchange_next_shown_subject()); };
    const auto target = [&](int slot) {
        ams.set_pending_target_slot(slot);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(lv_subject_get_int(ams.get_pending_target_slot_subject()) == slot);
    };
    const auto check_names_t2 = [&] {
        CHECK(text() == "T2");
        CHECK(lv_subject_get_int(ams.get_toolchange_next_color_subject()) ==
              static_cast<int>(mock_ptr->get_slot_info(2).color_rgb));
        CHECK(shown() == 1);
    };
    CHECK(text().empty());
    CHECK(shown() == 0);

    // A load the sidebar starts names its lane before the backend says anything.
    target(2);
    check_names_t2();
    // No tool to name: the arrow and the dot go with the label.
    target(3);
    CHECK(text().empty());
    CHECK(shown() == 0);
    target(2);
    target(-1);
    CHECK(text().empty());
    CHECK(shown() == 0);

    REQUIRE(mock_ptr->change_tool(2).success());
    ams.sync_from_backend();
    CHECK(lv_subject_get_int(ams.get_pending_target_slot_subject()) == 2);
    check_names_t2();

    mock_ptr->stop();
    ams.clear_backends();
    CHECK(text().empty());
    ams.deinit_subjects();
}
