// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_error_path_integration.cpp
 * @brief What the user sees after the link, the file or the hardware goes wrong (#1312).
 *
 * Each case drives the public path (status frames, connection edges, Config load)
 * and asserts the user-visible state: subjects, never a backend's internals.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "ams_backend_afc.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/registered_backend.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

void drain() {
    helix::ui::UpdateQueue::instance().drain();
}

// Link loss during a print

class LinkLossFixture : public LVGLTestFixture {
  public:
    LinkLossFixture() {
        PrinterStateTestAccess::reset(state());
        state().init_subjects(false);
    }
    ~LinkLossFixture() override {
        drain();
        PrinterStateTestAccess::reset(state());
    }

    PrinterState& state() {
        return get_printer_state();
    }
};

} // namespace

// AMS: the hardware disagrees with what the UI holds

namespace {

struct AmsDesyncFixture : LVGLTestFixture {
    AmsDesyncFixture() {
        auto& ams = AmsState::instance();
        ams.clear_backends();
        ams.deinit_subjects();
        get_printer_state().init_subjects(false);
        ams.init_subjects(false);
    }
    ~AmsDesyncFixture() override {
        drain();
        AmsState::instance().clear_backends();
        drain();
        AmsState::instance().deinit_subjects();
    }

    static void afc_frame(AmsBackendAfc& backend, const nlohmann::json& params) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        AfcTestAccess::handle_status_update(backend, notification);
        drain();
    }

    static int value(lv_subject_t* subject) {
        return lv_subject_get_int(subject);
    }
};

} // namespace

TEST_CASE_METHOD(AmsDesyncFixture,
                 "AMS: a frame for a lane the UI never discovered changes nothing",
                 "[integration][error_path][ams][afc]") {
    helix::test::RegisteredBackend<AmsBackendAfc> afc(nullptr, nullptr);
    AfcTestAccess::initialize_slots(*afc, std::vector<std::string>{"lane1", "lane2"});
    auto& ams = AmsState::instance();
    afc_frame(*afc, {{"AFC_stepper lane1", {{"prep", true}, {"status", "Loaded"}}}});
    const int slots_before = value(ams.get_slot_count_subject());
    REQUIRE(slots_before == 2);

    afc_frame(*afc, {{"AFC_stepper lane9", {{"prep", true}, {"status", "Loaded"}}},
                     {"AFC", {{"current_load", "lane9"}}}});

    CHECK(value(ams.get_slot_count_subject()) == slots_before);
    CHECK(value(ams.get_current_slot_subject()) < slots_before);
}
