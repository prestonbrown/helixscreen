// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_types.h"
#include "ams_unit_shell.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::tray::unit_shell_for;
using helix::ui::tray::UnitShell;

namespace {

AmsSystemInfo one_unit(AmsType type, const std::string& unit_name) {
    AmsSystemInfo info;
    info.type = type;
    AmsUnit unit;
    unit.name = unit_name;
    unit.slot_count = 4;
    info.units.push_back(unit);
    return info;
}

} // namespace

TEST_CASE("unit shell: each unit resolves to its drawing from what its backend reports",
          "[ams][unit-art][openams][afc][multiace]") {
    using T = AmsType;
    struct Row {
        AmsType type;
        const char* name;
        const char* model;
        const char* shell; // "" keeps the generic tray or logo
        int lanes = 4;
        bool dryer = false;
    };
    const Row rows[] = {
        // AFC names read "<type> <instance>", and the instance is the user's.
        {T::AFC, "Box_Turtle Turtle_1", "", "box_turtle"},
        {T::AFC, "Box_Turtle Owl_1", "", "box_turtle"},
        {T::AFC, "Box_Turtle Turtle_1", "", "box_turtle_enclosed", 4, true},
        {T::AFC, "Box_Turtle claymore_1", "", "box_turtle"},
        {T::AFC, "Box_Turtle my_htlf", "", "box_turtle"},
        {T::AFC, "ViViD_1", "", "btt_vivid"},
        {T::AFC, "ViViD turtle_2", "", "btt_vivid"},
        {T::AFC, "Night_Owl Turtle_1", "", "night_owl"},
        {T::AFC, "Quattro_Box Turtle_1", "", "quattro_box"},
        {T::AFC, "EMU Turtle_1", "", "emu", 1},
        {T::AFC, "EMU Turtle_1", "", "emu", 8},
        {T::AFC, "BMCU BMCU_1", "", "bmcu"},
        {T::AFC, "HTLF HTLF_1", "", "htlf"},
        {T::AFC, "HTLF claymore_1", "", "htlf"},
        {T::AFC, "HTLF vivid_1", "", "htlf"},
        // The Claymore is the HTLF 2, an enclosed feeder with a drawing of its own.
        {T::AFC, "Claymore HTLF_claymore_1", "", "claymore"},
        {T::AFC, "Claymore ace 2", "", "claymore"},
        {T::AFC, "ACE ACE_1", "", "ace_pro"},
        {T::AFC, "ACE2 Turtle_1", "", "ace_pro"},
        {T::AFC, "CFS CFS_1", "", "cfs"},
        // The ACE has one body whatever it reports.
        {T::ACE, "ACE 1", "", "ace_pro", 4, true},
        {T::CFS, "CFS 1", "", "cfs"},
        {T::QIDI_BOX, "Box 1", "", "qidi_box"},
        {T::AD5X_IFS, "IFS", "", "ad5x_ifs"},
        // No model reported: a single lane is the AMS HT, the rest the original AMS.
        {T::AFC, "OpenAMS oams1", "", "ams"},
        {T::AFC, "OpenAMS oams1", "", "ams_ht", 1},
        {T::OPENAMS, "oams1", "", "ams"},
        {T::OPENAMS, "oams1", "", "ams_ht", 1},
        {T::OPENAMS, "2", "ams1", "ams"},
        {T::OPENAMS, "2", "ams2", "ams_2_pro"},
        {T::OPENAMS, "2", "boxturtle", "box_turtle"},
        {T::OPENAMS, "2", "pico_mmu", ""},
        {T::OPENAMS, "2", "pico_mmu", "", 1},
        {T::HAPPY_HARE, "QuattroBox", "", "quattro_box"},
        {T::HAPPY_HARE, "Quattro Box 2", "", "quattro_box"},
        {T::HAPPY_HARE, "EMU", "", "emu"},
        {T::HAPPY_HARE, "MMX", "", "mmx"},
        {T::HAPPY_HARE, "3MS", "", "3ms"},
        // A YAMMU reports vendor "Other": only its opt-in display_name identifies it.
        {T::HAPPY_HARE, "YAMMU", "", "yammu_upper"},
        // Vendor strings from Happy Hare's mmu_constants.py, on renamed units.
        {T::HAPPY_HARE, "Dry box", "KMS", "kms"},
        {T::HAPPY_HARE, "Dry box", "VVD", "btt_vivid"},
        {T::HAPPY_HARE, "Dry box", "QIDI", "qidi_box"},
        {T::HAPPY_HARE, "Dry box", "HTLF", "htlf"},
        {T::HAPPY_HARE, "Dry box", "NightOwl", "night_owl"},
        {T::HAPPY_HARE, "Dry box", "BoxTurtle", "box_turtle"},
        {T::HAPPY_HARE, "Box Turtle", "BoxTurtle", "box_turtle_enclosed", 4, true},
        {T::HAPPY_HARE, "ERCF", "", ""},
        {T::HAPPY_HARE, "MMU", "", ""},
        {T::HAPPY_HARE, "Unit 1", "", ""},
        // multiACE is drawn by its model, never the name the user gave.
        {T::SNAPMAKER, "MMU 1", "ACE 2 Pro (ace2k)", "ace_pro"},
        {T::SNAPMAKER, "MMU 2", "ACE 2 Pro", "ace_pro"},
        {T::SNAPMAKER, "MMU 3", "Anycubic Color Engine Pro", "ace_pro"},
        {T::SNAPMAKER, "ACE spare", "Creality CFS Nano", "cfs"},
        {T::SNAPMAKER, "ACE 1", "", ""},
        {T::SNAPMAKER, "SnapSwap", "", ""},
    };
    for (const Row& r : rows) {
        CAPTURE(r.name, r.model, r.lanes, r.dryer);
        AmsSystemInfo info = one_unit(r.type, r.name);
        info.units[0].model = r.model;
        info.units[0].slot_count = r.lanes;
        const UnitShell* shell = unit_shell_for(info, 0, r.dryer);
        CHECK(std::string(shell ? shell->id : "") == r.shell);
    }

    // Climate data means the enclosed Box Turtle.
    AmsSystemInfo turtle = one_unit(T::AFC, "Box_Turtle Turtle_1");
    turtle.units[0].environment = EnvironmentData{};
    CHECK(std::string(unit_shell_for(turtle, 0)->id) == "box_turtle_enclosed");
    // A selector rail needs a linear selector; the same vendors on a hub path keep the logo.
    for (const char* vendor : {"ERCF", "Tradrack"}) {
        CAPTURE(vendor);
        AmsSystemInfo hub = one_unit(T::HAPPY_HARE, "MMU");
        hub.units[0].model = vendor;
        hub.units[0].topology = PathTopology::HUB;
        CHECK(unit_shell_for(hub, 0) == nullptr);
        hub.units[0].topology = PathTopology::LINEAR;
        CHECK(unit_shell_for(hub, 0) != nullptr);
    }
    CHECK(unit_shell_for(one_unit(T::ACE, "ACE 1"), 5) == nullptr); // no such unit
    // A Quattro Box's lanes merge in a hub mounted outside it.
    CHECK(unit_shell_for(one_unit(T::AFC, "Quattro_Box QuattroBox_1"), 0)->combiner ==
          helix::ui::tray::Combiner::External);
    REQUIRE(helix::ui::tray::unit_shell_by_id("bmcu") != nullptr);
    CHECK(helix::ui::tray::unit_shell_by_id("bmcu")->art_lanes == 4);
    REQUIRE(helix::ui::tray::unit_shell_by_id("night_owl") != nullptr);
    CHECK(helix::ui::tray::unit_shell_by_id("night_owl")->art_lanes == 2);
    // The Canvas is drawn, but no backend reports one.
    CHECK(helix::ui::tray::unit_shell_by_id("elegoo_canvas") != nullptr);
}

TEST_CASE("unit shell: a device reported as several units draws each slice and the whole",
          "[ams][unit-art]") {
    // Happy Hare reports a YAMMU's two drawers as two units; another unit ahead of them
    // shifts neither which drawer each one draws nor which units make up the cabinet.
    AmsSystemInfo info = one_unit(AmsType::HAPPY_HARE, "Box Turtle");
    info.units[0].model = "BoxTurtle";
    for (int i = 0; i < 2; ++i) {
        AmsUnit drawer;
        drawer.name = "YAMMU";
        drawer.model = "Other";
        drawer.slot_count = 4;
        info.units.push_back(drawer);
    }
    const auto id_of = [&](int u) { return std::string(unit_shell_for(info, u)->id); };
    CHECK(id_of(0) == "box_turtle");
    CHECK(id_of(1) == "yammu_upper");
    CHECK(id_of(2) == "yammu_lower");
    for (int u : {1, 2}) {
        const helix::ui::tray::DeviceShell device = helix::ui::tray::device_shell_for(info, u);
        REQUIRE(device.shell != nullptr);
        CHECK(std::string(device.shell->id) == "yammu");
        CHECK(device.unit_indices == std::vector<int>{1, 2});
    }
    const helix::ui::tray::DeviceShell turtle = helix::ui::tray::device_shell_for(info, 0);
    CHECK(turtle.shell == unit_shell_for(info, 0));
    CHECK(turtle.unit_indices == std::vector<int>{0});
}

TEST_CASE("unit shell: the Box Turtle 1.1 is a pick, never what detection chooses",
          "[ams][unit-art]") {
    // AFC reports no hardware revision, so a Turtle keeps the 1.0 drawing until the user picks.
    AmsSystemInfo info = one_unit(AmsType::AFC, "Box_Turtle Turtle_1");
    REQUIRE(unit_shell_for(info, 0) != nullptr);
    CHECK(std::string(unit_shell_for(info, 0)->id) == "box_turtle");

    bool offered = false;
    for (const auto& choice : helix::ui::tray::unit_shell_choices(info.units[0]))
        offered = offered || std::string(choice.shell_id) == "box_turtle_11";
    CHECK(offered);

    const UnitShell* picked = unit_shell_for(info, 0, /*has_dryer=*/false, {"box_turtle_11"});
    REQUIRE(picked != nullptr);
    CHECK(std::string(picked->id) == "box_turtle_11");
    CHECK(picked->art_lanes == info.units[0].slot_count);
}
