// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/subject_notifications.h"
#include "../ui_test_utils.h"
#include "printer_temperature_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

struct LvglUp {
    LvglUp() {
        lv_init_safe();
    }
};

/// A PrinterTemperatureState built after LVGL is up, its subjects initialized,
/// deinitialized after the case.
struct BareTemps : LvglUp {
    PrinterTemperatureState state;
    BareTemps() {
        state.init_subjects(false);
    }
    ~BareTemps() {
        state.deinit_subjects();
    }
};

struct OneExtruderTemps : BareTemps {
    OneExtruderTemps() {
        state.init_extruders({"extruder"});
    }
};

struct TwoExtruderTemps : BareTemps {
    TwoExtruderTemps() {
        state.init_extruders({"extruder", "extruder1"});
    }
};

TEST_CASE_METHOD(TwoExtruderTemps,
                 "PrinterTemperatureState: set_active_extruder syncs current values",
                 "[core][temperature][active-extruder]") {
    // Set extruder1's temperature via per-extruder subjects
    nlohmann::json status = {{"extruder1", {{"temperature", 220.5}, {"target", 230.0}}}};
    state.update_from_status(status);

    // Active subjects should still show "extruder" values (0) since that's the default active
    REQUIRE(lv_subject_get_int(state.get_active_extruder_temp_subject()) == 0);

    // Now switch active to extruder1
    state.set_active_extruder("extruder1");

    // Active subjects should now mirror extruder1's values
    REQUIRE(lv_subject_get_int(state.get_active_extruder_temp_subject()) == 2205);
    REQUIRE(lv_subject_get_int(state.get_active_extruder_target_subject()) == 2300);
}

TEST_CASE_METHOD(TwoExtruderTemps,
                 "PrinterTemperatureState: a steady or omitted head still notifies its graph",
                 "[core][temperature]") {
    state.update_from_status(
        {{"extruder", {{"temperature", 200.0}}}, {"extruder1", {{"temperature", 150.0}}}});
    SubjectNotifications same(state.get_extruder_temp_subject("extruder"));
    SubjectNotifications omitted(state.get_extruder_temp_subject("extruder1"));
    state.update_from_status({{"extruder", {{"temperature", 200.0}}}});
    CHECK(same.count == 1);
    CHECK(omitted.count == 1);
}

TEST_CASE_METHOD(
    TwoExtruderTemps,
    "PrinterTemperatureState: the load latch holds each extruder's last non-zero target",
    "[core][temperature][swap_preheat]") {
    auto latch = [this] { return state.get_active_extruder_last_nonzero_target(); };
    auto target = [this](const char* extruder, double value) {
        state.update_from_status({{extruder, {{"target", value}}}});
    };

    target("extruder", 250.0);
    CHECK(latch() == Catch::Approx(250.0));
    // Cooled back to 0: the latch still holds it for the purge.
    target("extruder", 0.0);
    CHECK(lv_subject_get_int(state.get_active_extruder_target_subject()) == 0);
    CHECK(latch() == Catch::Approx(250.0));
    target("extruder", 210.0);
    CHECK(latch() == Catch::Approx(210.0));
    state.clear_load_latch(); // unload: the active extruder
    CHECK(latch() == Catch::Approx(0.0));

    target("extruder", 250.0);
    target("extruder1", 220.0);
    state.set_active_extruder("extruder1");
    CHECK(latch() == Catch::Approx(220.0));
    state.clear_load_latch("extruder"); // leaves the other latch
    CHECK(latch() == Catch::Approx(220.0));
    state.set_active_extruder("extruder");
    CHECK(latch() == Catch::Approx(0.0));
}

TEST_CASE_METHOD(TwoExtruderTemps,
                 "PrinterTemperatureState: heater power publishes as whole percent per heater",
                 "[core][temperature][power]") {
    auto extruder_power = [this] { return lv_subject_get_int(state.get_extruder_power_subject()); };
    auto bed_power = [this] { return lv_subject_get_int(state.get_bed_power_subject()); };
    auto chamber_power = [this] { return lv_subject_get_int(state.get_chamber_power_subject()); };
    auto power_of = [this](const char* name) {
        SubjectLifetime lifetime;
        lv_subject_t* subject = state.get_extruder_power_subject(name, lifetime);
        REQUIRE(subject != nullptr);
        return lv_subject_get_int(subject);
    };

    // A temperature_fan never reports a duty: -1 keeps a bound readout hidden.
    state.set_chamber_heater_name("temperature_fan chamber_fan");
    state.update_from_status(
        {{"extruder", {{"temperature", 25.0}}}, {"temperature_fan chamber_fan", {{"speed", 0.5}}}});
    CHECK(chamber_power() == -1);
    CHECK(extruder_power() == -1);

    // The other head's duty lands on its own subject, not the active mirror.
    state.update_from_status({{"extruder1", {{"power", 0.73}}}});
    CHECK(power_of("extruder1") == 73);
    CHECK(power_of("extruder") == -1);
    CHECK(extruder_power() == -1);

    state.set_chamber_heater_name("heater_generic chamber");
    state.update_from_status({{"extruder", {{"power", 0.42}}},
                              {"heater_bed", {{"power", 1.4}}},
                              {"heater_generic chamber", {{"power", 0.0}}}});
    CHECK(extruder_power() == 42);
    CHECK(bed_power() == 100); // clamped
    CHECK(chamber_power() == 0);

    // Deltas omit unchanged fields: a frame without power says nothing about duty.
    state.update_from_status({{"heater_bed", {{"temperature", 60.5}}}});
    CHECK(bed_power() == 100);
    state.update_from_status({{"heater_bed", {{"power", -0.2}}}});
    CHECK(bed_power() == 0);

    // A new tool may never send another power frame: the mirror takes its last duty.
    state.set_active_extruder("extruder1");
    CHECK(extruder_power() == 73);
}

TEST_CASE_METHOD(TwoExtruderTemps,
                 "PrinterTemperatureState: rediscovery frees removed and adds new extruders",
                 "[core][temperature][rediscovery]") {
    SubjectLifetime kept, removed;
    lv_subject_t* kept_subj = state.get_extruder_temp_subject("extruder", kept);
    REQUIRE(state.get_extruder_temp_subject("extruder1", removed) != nullptr);
    REQUIRE(state.extruders().at("extruder").display_name == "Nozzle 1");
    const int version = lv_subject_get_int(state.get_extruder_version_subject());

    state.init_extruders({"extruder2", "extruder"});

    CHECK_FALSE(*removed);
    CHECK(*kept);
    SubjectLifetime again;
    CHECK(state.get_extruder_temp_subject("extruder", again) == kept_subj);
    CHECK(state.get_extruder_temp_subject("extruder1") == nullptr);
    CHECK(state.get_extruder_temp_subject("extruder2") != nullptr);
    CHECK(state.extruders().at("extruder").display_name == "Nozzle 1");
    CHECK(state.extruders().at("extruder2").display_name == "Nozzle 2");
    CHECK(lv_subject_get_int(state.get_extruder_version_subject()) == version + 1);

    // Dropping to one tool relabels the survivor without the number.
    state.init_extruders({"extruder"});
    CHECK(state.extruders().at("extruder").display_name == "Nozzle");
    CHECK(state.get_extruder_temp_subject("extruder", again) == kept_subj);
}

TEST_CASE_METHOD(TwoExtruderTemps,
                 "PrinterTemperatureState: pressure advance is tracked per extruder and mirrored "
                 "for the active one",
                 "[core][temperature][pa_tune]") {
    lv_subject_t* active = state.get_active_extruder_pressure_advance_subject();
    CHECK(lv_subject_get_int(active) == -1);
    CHECK_FALSE(state.extruder_pressure_advance("extruder"));

    state.update_from_status({{"extruder", {{"pressure_advance", 0.042}, {"smooth_time", 0.04}}},
                              {"extruder1", {{"pressure_advance", 0.5}}}});
    CHECK(lv_subject_get_int(active) == 420);
    REQUIRE(state.extruder_pressure_advance("extruder1"));
    CHECK(*state.extruder_pressure_advance("extruder1") == Catch::Approx(0.5f));
    CHECK_FALSE(state.extruder_pressure_advance("extruder7"));

    // A frame without the field leaves the value alone.
    state.update_from_status({{"extruder", {{"temperature", 200.0}}}});
    CHECK(lv_subject_get_int(active) == 420);

    // Switching tools shows the new tool's K.
    state.set_active_extruder("extruder1");
    CHECK(lv_subject_get_int(active) == 5000);
}

TEST_CASE_METHOD(TwoExtruderTemps,
                 "PrinterTemperatureState: a nonlinear pressure-advance model shows linear_advance "
                 "and raises the nonlinear flag",
                 "[core][temperature][pa_tune][pa_model]") {
    lv_subject_t* active = state.get_active_extruder_pressure_advance_subject();
    lv_subject_t* nonlinear = state.get_active_extruder_pa_nonlinear_subject();
    state.update_from_status(
        {{"extruder", {{"pressure_advance_model", "linear"}, {"pressure_advance", 0.04}}},
         {"extruder1", {{"pressure_advance", 0.5}}}});
    REQUIRE(lv_subject_get_int(active) == 400);
    REQUIRE(lv_subject_get_int(nonlinear) == 0);

    state.update_from_status({{"extruder",
                               {{"pressure_advance_model", "tanh"},
                                {"linear_advance", 0.017},
                                {"nonlinear_offset", 0.12},
                                {"linearization_velocity", 1.0}}}});
    CHECK(lv_subject_get_int(active) == 170);
    CHECK(lv_subject_get_int(nonlinear) == 1);
    REQUIRE(state.extruder_pressure_advance("extruder"));
    CHECK(*state.extruder_pressure_advance("extruder") == Catch::Approx(0.017f));
    CHECK(state.extruder_pa_model("extruder").nonlinear());

    // A classic tool does not inherit the other tool's flag.
    state.set_active_extruder("extruder1");
    CHECK(lv_subject_get_int(nonlinear) == 0);
    CHECK(lv_subject_get_int(active) == 5000);
}

TEST_CASE_METHOD(TwoExtruderTemps,
                 "PrinterTemperatureState: the model revision moves when a pressure-advance field "
                 "changes, and only then",
                 "[core][temperature][pa_model][pa_tuner][pa_nl_live]") {
    lv_subject_t* rev = state.get_pa_model_revision_subject();
    // The nonlinear tuner's live readout observes it.
    REQUIRE(helix::subject_is_live(rev));
    state.update_from_status({{"extruder",
                               {{"pressure_advance_model", "tanh"},
                                {"linear_advance", 0.0},
                                {"nonlinear_offset", 0.0},
                                {"linearization_velocity", 1.0}}}});
    const int start = lv_subject_get_int(rev);

    // A field no model reads, or one repeated unchanged, is no change.
    state.update_from_status({{"extruder", {{"temperature", 200.0}, {"nonlinear_offset", 0.0}}}});
    CHECK(lv_subject_get_int(rev) == start);

    // A field the active model does not show (the offset) still counts.
    state.update_from_status({{"extruder", {{"nonlinear_offset", 0.002}}}});
    CHECK(lv_subject_get_int(rev) == start + 1);
    // So does another extruder's.
    state.update_from_status({{"extruder1", {{"pressure_advance", 0.3}}}});
    CHECK(lv_subject_get_int(rev) == start + 2);
}
