// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The spool editor's Measured row: a lane's TD-1 scan, offered as the spool's
// color, for whichever backend reports one.

#include "ui_ams_edit_overlay.h"

#include "../test_helpers/ams_edit_overlay_view_access.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/update_queue.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

struct MeasuredRowFixture : OverlayConsumerCommitFixture {
    AmsEditOverlay& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access{overlay};

    void open(int slot, const SlotInfo& info) {
        REQUIRE(overlay.show_for_slot(test_screen(), slot, info, &api, nullptr));
        UpdateQueue::instance().drain();
        process_lvgl(10);
    }

    static int subject_int(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }

    static std::string subject_text(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_string(s);
    }
};

SlotInfo spool_lane(AmsBackendMock& backend, int slot) {
    SlotInfo info = backend.get_slot_info(slot);
    info.material = "PLA";
    info.brand = "eSUN";
    info.color_rgb = 0x2050C0;
    info.status = SlotStatus::AVAILABLE;
    return info;
}

} // namespace

TEST_CASE_METHOD(MeasuredRowFixture, "The spool editor offers a lane's TD-1 scan as its color",
                 "[ams_edit_overlay][td1]") {
    backend->force_slot_scan(1, 0x3FC9B8, 1.8f);
    open(1, spool_lane(*backend, 1));

    CHECK(subject_int("ams_edit_measured_shown") == 1);
    CHECK(static_cast<uint32_t>(subject_int("ams_edit_measured_color")) == 0x3FC9B8u);
    CHECK(subject_text("ams_edit_measured_text") == "TD 1.8");

    access.click("btn_use_measured");
    REQUIRE(access.draft_colors().size() == 1);
    CHECK(access.draft_colors()[0] == 0x3FC9B8u);

    close_editor_overlay();
    SlotInfo plain = spool_lane(*backend, 2);
    plain.scanned_td = -1.0f;
    open(2, plain);
    CHECK(subject_int("ams_edit_measured_shown") == 0);
    CHECK(subject_text("ams_edit_measured_text").empty());
}

TEST_CASE_METHOD(MeasuredRowFixture, "A scan that lands while the spool editor is open shows",
                 "[ams_edit_overlay][td1]") {
    open(1, spool_lane(*backend, 1));
    REQUIRE(subject_int("ams_edit_measured_shown") == 0);

    backend->force_slot_scan(1, 0x3FC9B8, 1.8f);
    AmsState::instance().sync_from_backend();
    UpdateQueue::instance().drain();
    process_lvgl(10);

    CHECK(subject_int("ams_edit_measured_shown") == 1);
    CHECK(static_cast<uint32_t>(subject_int("ams_edit_measured_color")) == 0x3FC9B8u);
    CHECK(subject_text("ams_edit_measured_text") == "TD 1.8");
}
