// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_probe_overlay_zoffset_gate.cpp
 * @brief The Probe overlay's Z-Offset button follows the same gate as the
 *        Advanced row and the Controls tile.
 *
 * Builds the real probe_overlay.xml and drives the subjects its visibility
 * binding reads: the button steps aside where the firmware keeps a Z offset
 * per head, and where the tool offset routine also sets the reference tool's Z.
 */

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "lvgl/lvgl.h"
#include "setting_group.h"

#include "../catch_amalgamated.hpp"

namespace {

class ProbeOverlayZOffsetFixture : public XMLTestFixture {
  public:
    ProbeOverlayZOffsetFixture() : XMLTestFixture() {
        setting_group_register();
        REQUIRE(register_component("header_bar"));
        REQUIRE(register_component("setting_section_header"));
        REQUIRE(register_component("setting_action_row"));
        // ProbeOverlay registers this one, and the button's condition needs it to
        // bind. The XML registry keeps it past the test.
        if (lv_xml_get_subject(nullptr, "probe_zoffset_console_only") == nullptr) {
            static lv_subject_t console_only;
            lv_subject_init_int(&console_only, 0);
            lv_xml_register_subject(nullptr, "probe_zoffset_console_only", &console_only);
        }
        REQUIRE(register_component("probe_overlay"));

        overlay_ = create_component("probe_overlay");
        REQUIRE(overlay_ != nullptr);
        button_ = lv_obj_find_by_name(overlay_, "btn_zoffset");
        REQUIRE(button_ != nullptr);
        process_lvgl(10);
    }

    ~ProbeOverlayZOffsetFixture() override {
        set("z_offset_cal_refused", 0);
        set("printer_has_tool_offset_cal", 0);
        set("hide_manual_z_calibration", 0);
    }

    void set(const char* name, int value) {
        lv_subject_t* subj = lv_xml_get_subject(nullptr, name);
        REQUIRE(subj != nullptr);
        lv_subject_set_int(subj, value);
        process_lvgl(10);
    }

    bool button_hidden() const {
        return lv_obj_has_flag(button_, LV_OBJ_FLAG_HIDDEN);
    }

    lv_obj_t* overlay_ = nullptr;
    lv_obj_t* button_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(ProbeOverlayZOffsetFixture,
                 "Probe Z-Offset button steps aside where the firmware keeps a Z offset per head",
                 "[probe][xml][per_head]") {
    set("printer_has_tool_offset_cal", 0);
    set("hide_manual_z_calibration", 0);
    set("z_offset_cal_refused", 0);
    CHECK_FALSE(button_hidden());

    set("z_offset_cal_refused", 1);
    CHECK(button_hidden());
}

TEST_CASE_METHOD(ProbeOverlayZOffsetFixture,
                 "Probe Z-Offset button steps aside for a full tool offset routine",
                 "[probe][xml][tool_offsets]") {
    set("z_offset_cal_refused", 0);
    set("printer_has_tool_offset_cal", 1);
    set("hide_manual_z_calibration", 0);
    CHECK_FALSE(button_hidden());

    set("hide_manual_z_calibration", 1);
    CHECK(button_hidden());

    set("printer_has_tool_offset_cal", 0);
    CHECK_FALSE(button_hidden());
}

// Supervising firmware owns the probe's config section (#2154): the values
// still show, the rows take no edit, and a note says where to set them.
TEST_CASE_METHOD(ProbeOverlayZOffsetFixture,
                 "Probe configuration rows are read-only under supervising firmware",
                 "[probe][xml][firmware_supervised]") {
    lv_obj_t* row = lv_obj_find_by_name(overlay_, "btn_cfg_x_offset");
    lv_obj_t* note = lv_obj_find_by_name(overlay_, "probe_cfg_firmware_note");
    REQUIRE(row != nullptr);
    REQUIRE(note != nullptr);
    set("firmware_supervised", 0);
    CHECK_FALSE(lv_obj_has_state(row, LV_STATE_DISABLED));
    CHECK(lv_obj_has_flag(note, LV_OBJ_FLAG_HIDDEN));
    set("firmware_supervised", 1);
    CHECK(lv_obj_has_state(row, LV_STATE_DISABLED));
    CHECK(lv_obj_has_state(lv_obj_find_by_name(overlay_, "btn_cfg_tolerance"), LV_STATE_DISABLED));
    CHECK_FALSE(lv_obj_has_flag(note, LV_OBJ_FLAG_HIDDEN));
    set("firmware_supervised", 0);
}

// A probe whose Z offset no status or config section gives shows no value
// rather than a made-up 0.000 mm (#2089).
TEST_CASE_METHOD(XMLTestFixture, "Probe overlay hides the Z offset row while the offset is unknown",
                 "[probe][xml][2089]") {
    // The XML subject registry is process-global and never forgets an entry, so
    // the subject outlives every test; ProbeOverlay registers the real one.
    lv_subject_t* known = lv_xml_get_subject(nullptr, "probe_z_offset_known");
    if (known == nullptr) {
        static lv_subject_t subject;
        lv_subject_init_int(&subject, 0);
        lv_xml_register_subject(nullptr, "probe_z_offset_known", &subject);
        known = &subject;
    }
    lv_subject_set_int(known, 0);
    setting_group_register();
    REQUIRE(register_component("header_bar"));
    REQUIRE(register_component("setting_section_header"));
    REQUIRE(register_component("setting_action_row"));
    REQUIRE(register_component("probe_overlay"));

    lv_obj_t* overlay = create_component("probe_overlay");
    REQUIRE(overlay != nullptr);
    lv_obj_t* row = lv_obj_find_by_name(overlay, "probe_z_offset_row");
    REQUIRE(row != nullptr);
    process_lvgl(10);
    CHECK(lv_obj_has_flag(row, LV_OBJ_FLAG_HIDDEN));

    lv_subject_set_int(known, 1);
    process_lvgl(10);
    CHECK_FALSE(lv_obj_has_flag(row, LV_OBJ_FLAG_HIDDEN));

    lv_subject_set_int(known, 0);
}
