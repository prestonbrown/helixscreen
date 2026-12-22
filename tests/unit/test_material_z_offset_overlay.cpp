// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Settings > Z Offset by Material, built from the production XML
// (ui_xml/material_z_offset_overlay.xml): each one-time setup step shows until
// its own condition says it is done, and the setup group goes only when every
// step has.

#include "ui_settings_material_z_offset.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/widget_in_tree.h"
#include "../test_helpers/xml_stand_in_subject.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "material_z_offset_state.h"

#include <lvgl.h>

#include "../catch_amalgamated.hpp"

using helix::ui::UpdateQueue;

namespace {

struct MaterialSetupFixture : public LVGLUITestFixture {
    MaterialSetupFixture() {
        helix::test::xml_stand_in("firmware_supervised", 0);
        helix::material_zoffset::MaterialZOffsetState::instance().init_subjects();
        // The overlay is a process-wide singleton: its subjects outlive a case.
        if (!lv_xml_get_subject(nullptr, "material_zoffset_step_slicer")) {
            helix::settings::get_material_z_offset_overlay().init_subjects();
        }
        root_ = static_cast<lv_obj_t*>(
            lv_xml_create(test_screen(), "material_z_offset_overlay", nullptr));
    }

    ~MaterialSetupFixture() override {
        if (root_ && helix::test::widget_in_tree(root_)) {
            lv_obj_delete(root_);
        }
        root_ = nullptr;
        UpdateQueue::instance().drain();
    }

    /// Status 0 no storage, 2 ready; each step 1 while it is still to do.
    void set(int status, int print_start, int slicer) {
        lv_subject_set_int(subject("material_zoffset_status"), status);
        lv_subject_set_int(subject("material_zoffset_step_print_start"), print_start);
        lv_subject_set_int(subject("material_zoffset_step_slicer"), slicer);
        UpdateQueue::instance().drain();
    }

    bool shown(const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(root_, name);
        REQUIRE(obj != nullptr);
        return !lv_obj_is_hidden(obj);
    }

    static lv_subject_t* subject(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return s;
    }

    lv_obj_t* root_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(MaterialSetupFixture, "material Z offset setup: each step shows until it is done",
                 "[material_zoffset][material_setup][pa_mutation]") {
    REQUIRE(root_ != nullptr);
    struct Row {
        const char* name;
        int status, print_start, slicer;              // what set() takes
        bool group, install, start_step, slicer_step; // what shows
    };
    const Row rows[] = {
        {"nothing installed", 0, 1, 1, true, true, true, true},
        {"macros in, PRINT_START does not call them", 2, 1, 1, true, false, true, true},
        {"PRINT_START calls the helper", 2, 0, 1, true, false, false, true},
        {"the owner said the slicer passes the material", 2, 1, 0, true, false, true, false},
        {"every step done", 2, 0, 0, false, false, false, false},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        set(r.status, r.print_start, r.slicer);
        CHECK(shown("group_setup") == r.group);
        // With the group gone, its steps are not on screen whatever their own flags say.
        if (r.group) {
            CHECK(shown("step_install") == r.install);
            CHECK(shown("step_print_start") == r.start_step);
            CHECK(shown("step_slicer") == r.slicer_step);
        }
    }
}
