// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_print_status.h"
#include "ui_temperature_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/print_status_panel_test_access.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "print_status_chips.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "src/ui/panel_widgets/callout_chip.h"

#include <memory>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using ui::temperature::classify_heater_status;

namespace {
ChipContent heater(int cur, int tgt, bool printing = false, bool power = false, int pwr = 0,
                   const char* badge = "", int start = 300) {
    return heater_chip(true, cur, tgt, classify_heater_status(cur, tgt, pwr), printing, power,
                       badge, start);
}
} // namespace

TEST_CASE("a heater chip's text, tone, glow and state follow the reading", "[print_status_chips]") {
    using ui::temperature::HeatState;
    constexpr auto kHeating = HeatState::Heating;
    constexpr auto kAtTemp = HeatState::AtTemp;
    struct Row {
        int cur, tgt;
        bool printing, power;
        int pwr;
        const char* badge;
        const char* text; ///< nullptr: hidden
        ChipTone tone;
        bool glow;
    };
    const Row rows[] = {
        {1840, 2200, false, false, 0, "", "184 / 220°", ChipTone::Active, true},
        {2050, 2200, true, false, 0, "", "205 / 220°", ChipTone::Warn, true}, // past pre-print
        {2200, 2200, false, false, 0, "", "220°", ChipTone::Normal, false},
        {2200, 2200, false, false, 0, "T1", "T1 220°", ChipTone::Normal, false},
        {2225, 2200, false, false, 0, "", "222°", ChipTone::Normal, false}, // half to even
        {1840, 2200, false, true, 5, "", "184 / 220° · 5%", ChipTone::Active, true},
        {1840, 2200, false, false, 5, "", "184 / 220°", ChipTone::Active, true},
        {1840, 2200, false, true, 0, "", "184 / 220°", ChipTone::Active, true},
        // An off heater shows while it is still hot by the residual-heat rule.
        {300, 0, false, false, 0, "", nullptr, ChipTone::Normal, false},
        {450, 0, false, false, 0, "", nullptr, ChipTone::Normal, false},
        {600, 0, false, false, 0, "", "60°", ChipTone::Normal, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.cur, row.tgt, row.printing, row.power, row.pwr, row.badge);
        const auto c = heater(row.cur, row.tgt, row.printing, row.power, row.pwr, row.badge);
        REQUIRE(c.shown == (row.text != nullptr));
        if (row.text) {
            CHECK(c.text == row.text);
            CHECK(c.tone == row.tone);
            CHECK(c.glow == row.glow);
        }
    }
    // The reading is the one every heater display prints.
    CHECK(heater(2225, 2200).text ==
          ui::compact_callout_text(ui::temperature::heater_display(2225, 0).temp));
    CHECK_FALSE(heater(2600, 2200).glow); // cooling toward its target

    CHECK(heater(1840, 2200).progress_pct == 81);
    CHECK(heater(2200, 2200).progress_pct == -1);
    CHECK(heater(1840, 2200).heat == kHeating);
    CHECK(heater(2200, 2200).heat == kAtTemp);
    using ui::temperature::HeaterStatusState;
    CHECK(heater(2200, 2200).status_state == static_cast<int>(HeaterStatusState::Ready));
    CHECK(heater(1000, 2200).status_state == static_cast<int>(HeaterStatusState::Heating));
    CHECK(heater(2600, 2200).status_state == static_cast<int>(HeaterStatusState::Cooling));
}

TEST_CASE("a chamber reading with its heater off still shows", "[print_status_chips]") {
    const auto idle = classify_heater_status(350, 0, 0);
    auto c = heater_chip(true, 350, 0, idle, true, false, "", 300, true);
    REQUIRE(c.shown);
    CHECK(c.text == "35°");
    CHECK_FALSE(c.glow);
    CHECK(c.tone == ChipTone::Normal);
    CHECK(c.progress_pct == -1);
    CHECK_FALSE(heater_chip(true, 350, 0, idle, false, false, "", 300, false).shown);
    CHECK_FALSE(heater_chip(false, 350, 0, idle, true, false, "", 300, true).shown);
}

TEST_CASE("a fan chip's tone, glow and expendability by kind and speed", "[print_status_chips]") {
    struct Row {
        CalloutKind kind;
        const char* label;
        int speed;
        bool automatic;
        const char* text;
        ChipTone tone;
        bool glow, expendable;
    };
    const Row rows[] = {
        {CalloutKind::Fan, "Part", 30, false, "Part 30%", ChipTone::Active, true, false},
        {CalloutKind::HotendFan, "HE", 30, false, "HE 30%", ChipTone::Normal, false, false},
        {CalloutKind::AuxFan, "Aux", 30, false, "Aux 30%", ChipTone::Normal, false, false},
        {CalloutKind::Fan, "Part", 0, false, "Part 0%", ChipTone::Dim, false, true},
        {CalloutKind::HotendFan, "HE", 100, true, "HE 100%", ChipTone::Normal, false, true},
        {CalloutKind::Fan, "Part", 100, true, "Part 100%", ChipTone::Active, true, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.label, row.speed, row.automatic);
        const auto c = fan_chip(row.kind, row.label, true, row.speed, row.automatic, true);
        CHECK(c.text == row.text);
        CHECK(c.tone == row.tone);
        CHECK(c.glow == row.glow);
        CHECK(c.expendable == row.expendable);
        CHECK(c.status_state == 0);
    }
    CHECK(fan_chip(CalloutKind::Fan, "Part", true, 30, false, false).text == "30%");
    CHECK_FALSE(fan_chip(CalloutKind::Fan, "Part", false, 30, false, true).shown);
}

TEST_CASE("light off is expendable, on glows", "[print_status_chips]") {
    CHECK_FALSE(light_chip(false, true).shown);
    auto on = light_chip(true, true);
    CHECK(on.tone == ChipTone::Active);
    CHECK(on.glow);
    auto off = light_chip(true, false);
    CHECK(off.tone == ChipTone::Dim);
    CHECK(off.expendable);
}

TEST_CASE("heater duty shows only beside the picture, on a roomy tier, while it fits",
          "[print_status_chips][micro_declutter]") {
    constexpr auto kMedium = UiBreakpoint::Medium;
    struct Row {
        CalloutMode mode;
        UiBreakpoint tier;
        int width;
        bool fits;
    };
    const Row rows[] = {
        {CalloutMode::BothSides, kMedium, 90, true},
        {CalloutMode::OneSide, kMedium, 80, true},
        {CalloutMode::BothSides, kMedium, 91, false},
        {CalloutMode::BothSides, kMedium, 0, false},
        {CalloutMode::Pinned, kMedium, 40, false},
        {CalloutMode::Docked, kMedium, 40, false},
        {CalloutMode::ImageOnly, kMedium, 40, false},
        {CalloutMode::BothSides, UiBreakpoint::Micro, 40, false},
        {CalloutMode::OneSide, UiBreakpoint::Tiny, 40, false},
        {CalloutMode::OneSide, UiBreakpoint::Small, 40, true},
    };
    for (const auto& row : rows) {
        CAPTURE(static_cast<int>(row.mode), static_cast<int>(row.tier), row.width);
        CHECK(heater_power_fits(row.mode, row.tier, row.width, 90) == row.fits);
    }
}

// The print status chamber chip against the real panel subjects: the
//        effective setpoint (heater-OR-fan) and the control mode drive it, so
//        an M141 set parked on the cooling fan - invisible in the raw heater
//        target - still shows its target, and a set that lands without the
//        temperature moving still recomputes.

namespace {

// Same shape as FanPanelFixture (test_print_status_other_tools.cpp): the panel
// over the global PrinterState, with the deinit that unpublishes its subjects.
// The state's subjects are initialized BEFORE the panel is constructed: the
// panel's observers carry PrinterState's subjects-lifetime token, and a
// re-init after construction invalidates that token and silently kills them.
struct ChamberPanelFixture : public LVGLUITestFixture {
    ChamberPanelFixture() {
        get_printer_state().capabilities_state().init_subjects(false);
        auto& temps = get_printer_state().temperature_state();
        temps.init_subjects(false);
        temps.set_chamber_heater_name("heater_generic chamber_heater");
        temps.set_chamber_cooling_fan_name("temperature_fan chamber_fan");
        temps.set_chamber_fan_resting(350); // 35.0C in decidegrees (K2 stock)
        get_printer_state().capabilities_state().set_has_chamber_heater(true);
        panel = std::make_unique<PrintStatusPanel>(get_printer_state(), nullptr);
        panel->init_subjects();
        panel->create(test_screen());
        panel->on_activate();
    }
    ~ChamberPanelFixture() override {
        panel->deinit_subjects();
        panel.reset();
        // Return the global state to names and a capability later tests can
        // re-derive; a leaked HasChamberHeater would ghost the chamber row in
        // any test that builds XML afterwards.
        get_printer_state().capabilities_state().set_has_chamber_heater(false);
        auto& temps = get_printer_state().temperature_state();
        temps.set_chamber_heater_name("");
        temps.set_chamber_cooling_fan_name("");
        temps.set_chamber_fan_resting(0);
        temps.deinit_subjects();
        get_printer_state().capabilities_state().deinit_subjects();
    }

    /// Deliver the observer fires, let the chip update they scheduled run on
    /// its timer, and read the chamber chip's text ("" while hidden).
    std::string chip() {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(50);
        lv_subject_t* shown = lv_xml_get_subject(nullptr, "ps_chip_chamber_shown");
        lv_subject_t* text = lv_xml_get_subject(nullptr, "ps_chip_chamber_text");
        REQUIRE(shown != nullptr);
        REQUIRE(text != nullptr);
        return lv_subject_get_int(shown) ? lv_subject_get_string(text) : "";
    }

    std::unique_ptr<PrintStatusPanel> panel;
};

} // namespace

TEST_CASE_METHOD(ChamberPanelFixture, "print status chamber chip follows the effective setpoint",
                 "[print_status][chamber][m141]") {
    auto& temps = get_printer_state().temperature_state();

    // Resting: heater 0, fan parked at its configured 35 - the reading alone.
    temps.update_from_status(
        {{"heater_generic chamber_heater", {{"temperature", 30.3}, {"target", 0.0}}},
         {"temperature_fan chamber_fan", {{"target", 35.0}}}});
    REQUIRE(lv_subject_get_int(temps.get_chamber_effective_target_subject()) == 350);
    CHECK(chip() == "30°");

    // Deliberate 30 differs from resting: Maintaining, holding.
    temps.update_from_status({{"heater_generic chamber_heater", {{"temperature", 30.3}}},
                              {"temperature_fan chamber_fan", {{"target", 30.0}}}});
    REQUIRE(lv_subject_get_int(temps.get_chamber_mode_subject()) == ChamberMode::Maintaining);
    CHECK(chip() == "30°");

    // Above the ceiling: cooling toward the target, which shows again.
    temps.update_from_status({{"heater_generic chamber_heater", {{"temperature", 36.1}}},
                              {"temperature_fan chamber_fan", {{"target", 30.0}}}});
    CHECK(chip() == "36 / 30°");

    // Nothing holds a target and the chamber is cool: the reading still shows,
    // since the chamber's temperature matters to the print either way.
    temps.update_from_status(
        {{"heater_generic chamber_heater", {{"temperature", 30.3}, {"target", 0.0}}},
         {"temperature_fan chamber_fan", {{"target", 0.0}}}});
    REQUIRE(lv_subject_get_int(temps.get_chamber_effective_target_subject()) == 0);
    CHECK(chip() == "30°");

    // Same temperature and mode, only the setpoint moves (M141 S32 landing mid-print):
    // neither the chamber temp nor the mode subject fires, only the setpoint observer.
    temps.update_from_status({{"heater_generic chamber_heater", {{"temperature", 36.1}}},
                              {"temperature_fan chamber_fan", {{"target", 30.0}}}});
    REQUIRE(chip() == "36 / 30°");
    temps.update_from_status({{"temperature_fan chamber_fan", {{"target", 32.0}}}});
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(lv_subject_get_int(temps.get_chamber_temp_subject()) == 361);
    REQUIRE(lv_subject_get_int(temps.get_chamber_mode_subject()) == ChamberMode::Maintaining);
    CHECK(chip() == "36 / 32°");
}
