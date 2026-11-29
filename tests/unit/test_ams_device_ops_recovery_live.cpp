// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Device Operations' Home and Recover follow a backend whose reset command
// depends on live state while the overlay stays open: OpenAMS with no reset
// command of its own has one only while a unit holds a clearable fault.

#include "ui_ams_device_operations_overlay.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_backend_openams_fixtures.h"
#include "../test_helpers/registered_backend.h"
#include "ams_state.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

namespace {

int subject_value(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

struct DeviceOpsLiveFixture : LVGLUITestFixture {
    DeviceOpsLiveFixture() {
        StaticPanelRegistry::instance().destroy_all();
        AmsState::instance().init_subjects(true);
    }
    ~DeviceOpsLiveFixture() override {
        StaticPanelRegistry::instance().destroy_all();
        ui::UpdateQueue::instance().drain();
    }
};

/// The backend's event syncs AmsState and bumps the revision; the overlay's
/// observer is deferred once more.
void settle() {
    ui::UpdateQueue::instance().drain();
    ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(DeviceOpsLiveFixture,
                 "Device Operations enables Home and Recover when a clearable fault latches",
                 "[ams][device-ops][openams][reset_availability]") {
    using namespace openams_json;
    json commands = toolhead_commands();
    commands.erase("reset");
    test::RegisteredBackend<test::OpenAmsHarness> oams;
    (*oams).feed(faulted_manager(json::array(), json::array(), commands));
    settle();

    auto& overlay = ui::get_ams_device_operations_overlay();
    overlay.init_subjects();
    overlay.show(test_screen());
    overlay.refresh();
    settle();
    REQUIRE(subject_value("ams_device_ops_can_home") == 0);
    REQUIRE(subject_value("ams_device_ops_can_recover") == 0);

    (*oams).feed(
        faulted_manager(json::array({fault_entry("motor_drive_fault", "m", {"clear_fault"})}),
                        json::array(), commands));
    settle();

    CHECK(subject_value("ams_device_ops_can_home") == 1);
    CHECK(subject_value("ams_device_ops_can_recover") == 1);
}
