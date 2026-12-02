// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_eject_pull_modal.cpp
 * @brief After a lane's Eject, the prompt waits for the strand to be pulled out:
 *        Done enables once the lane reads empty, and Load It Back loads the lane.
 */

#include "ui_ams_eject_pull_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/registered_backend.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::AmsEjectPullModal;

namespace {

/// A lane whose presence the test sets.
class PresenceMock : public AmsBackendMock {
  public:
    using AmsBackendMock::AmsBackendMock;
    SlotStatus status = SlotStatus::AVAILABLE;
    [[nodiscard]] SlotInfo get_slot_info(int slot_index) const override {
        SlotInfo info = AmsBackendMock::get_slot_info(slot_index);
        info.status = status;
        return info;
    }
};

int subject_int(const char* name) {
    lv_subject_t* s = lv_xml_get_subject(nullptr, name);
    REQUIRE(s != nullptr);
    return lv_subject_get_int(s);
}

void land_backend_update() {
    AmsState::instance().sync_from_backend();
    AmsState::instance().bump_data_revision();
    ui::UpdateQueue::instance().drain();
}

bool disabled(lv_obj_t* root, const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(root, name);
    REQUIRE(obj != nullptr);
    return lv_obj_has_state(obj, LV_STATE_DISABLED);
}

} // namespace

TEST_CASE("Eject pull prompt: only a lane that reads empty is done", "[ams][eject_pull]") {
    SlotInfo slot;
    slot.status = SlotStatus::EMPTY;
    CHECK(AmsEjectPullModal::lane_reads_empty(slot));
    for (const auto status : {SlotStatus::AVAILABLE, SlotStatus::LOADED, SlotStatus::UNKNOWN}) {
        CAPTURE(static_cast<int>(status));
        slot.status = status;
        // A lane the backend cannot read is not called empty.
        CHECK_FALSE(AmsEjectPullModal::lane_reads_empty(slot));
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "Eject pull prompt follows the lane while open",
                 "[ams][eject_pull][modals]") {
    AmsState::instance().init_subjects(true);
    test::RegisteredBackend<PresenceMock> mock(4);
    land_backend_update();

    std::vector<int> loaded_back;
    AmsEjectPullModal modal(1, [&loaded_back](int slot) { loaded_back.push_back(slot); });
    REQUIRE(modal.show(test_screen()));
    ui::UpdateQueue::instance().drain();
    lv_obj_t* dialog = modal.dialog();
    REQUIRE(dialog != nullptr);

    // The strand is still in the lane: Done waits, Load It Back is offered.
    CHECK(subject_int("ams_eject_pull_empty") == 0);
    CHECK(disabled(dialog, "btn_primary"));
    CHECK_FALSE(disabled(dialog, "btn_secondary"));
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(dialog, "pill_filament")));
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(dialog, "pill_empty")));

    SECTION("pulled out: the pill turns, Done enables, Load It Back withdraws") {
        mock->status = SlotStatus::EMPTY;
        land_backend_update();
        CHECK(subject_int("ams_eject_pull_empty") == 1);
        CHECK_FALSE(disabled(dialog, "btn_primary"));
        CHECK(disabled(dialog, "btn_secondary"));
        CHECK(lv_obj_is_hidden(lv_obj_find_by_name(dialog, "pill_filament")));
        CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(dialog, "pill_empty")));
        lv_obj_send_event(lv_obj_find_by_name(dialog, "btn_primary"), LV_EVENT_CLICKED, nullptr);
        ui::UpdateQueue::instance().drain();
        CHECK(loaded_back.empty());
    }

    SECTION("Load It Back loads the lane it was opened for") {
        lv_obj_send_event(lv_obj_find_by_name(dialog, "btn_secondary"), LV_EVENT_CLICKED, nullptr);
        ui::UpdateQueue::instance().drain();
        CHECK(loaded_back == std::vector<int>{1});
    }

    modal.hide();
    ui::UpdateQueue::instance().drain();
}
