// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <spdlog/spdlog.h>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;

namespace {

class PlrStateTestFixture : public LVGLTestFixture {
  public:
    PlrStateTestFixture() {
        PrinterStateTestAccess::reset(state_);
        state_.init_subjects(false);
    }

    ~PlrStateTestFixture() {
        PrinterStateTestAccess::reset(state_);
    }

  protected:
    PrinterState& state() {
        return state_;
    }

    bool pl_env_valid() {
        return state_.print_state().is_plr_snapshot_valid();
    }

    const std::string& pl_recovery_file() {
        return state_.print_state().pl_recovery_file();
    }

  private:
    PrinterState state_;
};

} // namespace

TEST_CASE_METHOD(PlrStateTestFixture, "PLR state: pl_env_valid=true + file_path parses",
                 "[plr][state]") {
    json status = {{"virtual_sdcard",
                    {{"progress", 0.0},
                     {"layer", nullptr},
                     {"layer_count", nullptr},
                     {"is_active", false},
                     {"pl_env_valid", true},
                     {"file_path", "benchy.gcode"}}}};
    state().update_from_status(status);
    REQUIRE(pl_env_valid() == true);
    REQUIRE(pl_recovery_file() == "benchy.gcode");
}

TEST_CASE_METHOD(PlrStateTestFixture,
                 "PLR state: a stated false clears, a delta without the key does not",
                 "[plr][state]") {
    // Moonraker sends deltas, so a frame that omits a key says nothing about it. power_loss is
    // Creality's capability marker: its presence counts, whatever the number.
    struct Row {
        const char* name;
        const char* first;
        const char* second;
        bool (PrinterPrintState::*read)() const;
        bool after;
    };
    const auto snapshot = &PrinterPrintState::is_plr_snapshot_valid;
    const auto capable = &PrinterPrintState::is_plr_power_loss_signal;
    const auto interrupted = &PrinterPrintState::is_plr_interrupted_flag;
    const char* qidi = R"({"save_variables":{"variables":{"was_interrupted":true}}})";
    const char* other = R"({"print_stats":{"print_duration":12.0}})";
    const Row rows[] = {
        {"snapshot consumed", R"({"virtual_sdcard":{"pl_env_valid":true}})",
         R"({"virtual_sdcard":{"pl_env_valid":false}})", snapshot, false},
        {"capability latches", R"({"print_stats":{"power_loss":0}})", other, capable, true},
        {"recovery discarded", qidi,
         R"({"save_variables":{"variables":{"was_interrupted":false}}})", interrupted, false},
        {"no save_variables", qidi, other, interrupted, true},
        {"another variable saved", qidi, R"({"save_variables":{"variables":{"bed_temp":60}}})",
         interrupted, true},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PrinterStateTestAccess::reset(state());
        state().init_subjects(false);
        state().update_from_status(json::parse(row.first));
        REQUIRE((state().print_state().*row.read)());
        state().update_from_status(json::parse(row.second));
        CHECK((state().print_state().*row.read)() == row.after);
    }
}
