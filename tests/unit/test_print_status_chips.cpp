// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_status_chips.h"
#include "src/ui/panel_widgets/callout_chip.h"
#include "tune_controller.h"

#include "../catch_amalgamated.hpp"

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

TEST_CASE("the speed and flow chip warns off 100 and may be dropped at it",
          "[print_status_chips]") {
    CHECK(speed_flow_chip(104, 100, "187 mm/s").text == "187 mm/s");
    const std::pair<int, int> rows[] = {{104, 100}, {100, 97}, {90, 100}, {100, 100}};
    for (const auto& [speed, flow] : rows) {
        CAPTURE(speed, flow);
        const auto c = speed_flow_chip(speed, flow, "187 mm/s");
        const bool stock = speed == 100 && flow == 100;
        CHECK(c.tone == (stock ? ChipTone::Normal : ChipTone::Warn));
        CHECK(c.expendable == stock);
    }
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
