// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_active.cpp
 * @brief Unit tests for PrinterState::print_active subject
 *
 * Tests the derived print_active subject that combines PRINTING/PAUSED states
 * into a single boolean for simpler XML bindings.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;

class PrintActiveTestFixture : public LVGLTestFixture {
  public:
    PrintActiveTestFixture() {
        // Reset PrinterState for test isolation
        PrinterStateTestAccess::reset(state_);

        // Initialize subjects (without XML registration in tests)
        state_.init_subjects(false);
    }

    ~PrintActiveTestFixture() {
        // Reset after each test
        PrinterStateTestAccess::reset(state_);
    }

  protected:
    PrinterState& state() {
        return state_;
    }

    // Helper to update print state via status JSON
    void set_print_state(const char* state_str) {
        json status = {{"print_stats", {{"state", state_str}}}};
        state_.update_from_status(status);
    }

    int get_print_active() {
        return lv_subject_get_int(state_.print_state().get_print_active_subject());
    }

    PrintJobState get_print_state_enum() {
        return static_cast<PrintJobState>(
            lv_subject_get_int(state_.print_state().get_print_state_enum_subject()));
    }

  private:
    PrinterState state_;
};

TEST_CASE_METHOD(PrintActiveTestFixture, "PrintActive follows the job through every print state",
                 "[core][printer_state][print_active]") {
    REQUIRE(get_print_active() == 0);
    REQUIRE(get_print_state_enum() == PrintJobState::STANDBY);
    struct Row {
        const char* state;
        PrintJobState job;
        int active;
    };
    const Row walk[] = {
        {"printing", PrintJobState::PRINTING, 1},   {"paused", PrintJobState::PAUSED, 1},
        {"printing", PrintJobState::PRINTING, 1},   {"complete", PrintJobState::COMPLETE, 0},
        {"standby", PrintJobState::STANDBY, 0},     {"printing", PrintJobState::PRINTING, 1},
        {"cancelled", PrintJobState::CANCELLED, 0}, {"error", PrintJobState::ERROR, 0},
    };
    for (const Row& row : walk) {
        INFO(row.state);
        set_print_state(row.state);
        CHECK(get_print_active() == row.active);
        CHECK(get_print_state_enum() == row.job);
    }
}

// The discovery-time idle gate in Application::on_discovery_complete asks this of
// the just-arrived status (the subject is stale there), so a reconfig wizard never
// launches over a live print.
TEST_CASE("status_indicates_active_print is true only while printing or paused",
          "[core][printer_state][print_active][print_state]") {
    struct Row {
        const char* status;
        bool active;
    };
    const Row rows[] = {
        {R"({"print_stats": {"state": "printing"}})", true},
        {R"({"print_stats": {"state": "paused"}})", true},
        {R"({"print_stats": {"state": "standby"}})", false},
        {R"({"print_stats": {"state": "complete"}})", false},
        {R"({"print_stats": {"state": "cancelled"}})", false},
        {R"({})", false},
        {R"({"print_stats": {}})", false},
    };
    for (const Row& row : rows) {
        INFO(row.status);
        CHECK(PrinterPrintState::status_indicates_active_print(json::parse(row.status)) ==
              row.active);
    }
}
