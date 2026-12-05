// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Creator 5's heads are rewritten in lane_data by other tools (a tag
// reader, Z-Mod's afclite): a changed head colour or material, or an afclite
// lane's new spool, reads the lane records again (prestonbrown/helixscreen#1632).

#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/toolchanger_test_access.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "klippy_state.h"
#include "lane_source_store.h"
#include "printer_discovery.h"
#include "settings_manager.h"
#include "test_helpers/registered_backend.h"
#include "toolchanger_addon.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

namespace {

/// The C5 with Z-Mod's afclite shim and a lane per head.
PrinterDiscovery zmod_c5_afclite_discovery() {
    json objects = json::array({"zmod", "zmod_color", "save_variables", "zmod_afclite", "AFC",
                                "AFC_unit C5", "extruder", "extruder1", "extruder2", "extruder3",
                                "heater_bed", "toolhead", "gcode_move", "configfile"});
    for (int i = 0; i < 4; ++i) {
        objects.push_back("AFC_lane E" + std::to_string(i));
    }
    for (int i = 1; i <= 4; ++i) {
        objects.push_back("gcode_button extruder_pos" + std::to_string(i));
        objects.push_back("gcode_button extruder_grab" + std::to_string(i));
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

json zmod_color_frame(const char* head1_hex) {
    return json{
        {"zmod_color",
         {{"active_tool_id", -1},
          {"valid_types", json::array({"PLA", "PETG", "?"})},
          {"palette", json::array({"48358C", "8C8C89", "D584DE", "FFF245"})},
          {"slots", json::array({{{"ID", "1"}, {"Material", "PLA"}, {"HEX", "48358C"}},
                                 {{"ID", "2"}, {"Material", "PLA"}, {"HEX", head1_hex}},
                                 {{"ID", "3"}, {"Material", "PLA"}, {"HEX", "8C8C89"}},
                                 {{"ID", "4"}, {"Material", "PLA"}, {"HEX", "FFF245"}}})}}}};
}

/// A store-backed changer, so a scheduled refresh reaches the database.
class StoreBackedChanger : public AmsBackendToolChanger {
  public:
    StoreBackedChanger(IMoonrakerAPI* api, bool creator5) : AmsBackendToolChanger(api, nullptr) {
        set_discovered_tools({"T0", "T1", "T2", "T3"});
        running_ = true;
        if (creator5) {
            const auto hw = zmod_c5_afclite_discovery();
            set_tool_commands(toolchanger_addon::resolve_tool_commands(hw));
            set_tool_sensor(toolchanger_addon::resolve_tool_sensor(hw));
            set_material_source(toolchanger_addon::resolve_material_source(hw));
        }
    }
    ~StoreBackedChanger() override {
        ui::UpdateQueue::instance().drain();
    }
    AmsError execute_gcode(const std::string&) override {
        return AmsErrorHelper::success();
    }
    AmsError execute_gcode(const std::string&, helix::SharedCallback<void()>) override {
        return AmsErrorHelper::success();
    }
};

struct Rig {
    MockPrinter printer;
    test::RegisteredBackend<StoreBackedChanger> reg;
    explicit Rig(bool creator5) : reg(&printer.api, creator5) {
        ams::reset_lane_sources();
        ToolChangerTestAccess::call_on_started(*reg);
        settle();
    }
    static void settle() {
        for (int i = 0; i < 4; ++i) {
            ui::UpdateQueue::instance().drain();
        }
    }
    void feed(const json& status) {
        ToolChangerTestAccess::handle_status(
            *reg, json{{"method", "notify_status_update"}, {"params", json::array({status, 0.0})}});
        settle();
    }
    [[nodiscard]] int reads() const {
        return printer.client.call_count("server.database.get_item");
    }
};

} // namespace

TEST_CASE("only a changed Creator 5 head colour reads the lane records again",
          "[toolchanger][zmod][refresh][1632]") {
    Rig rig(/*creator5=*/true);
    rig.feed(zmod_color_frame("8C8C89"));
    const int booted = rig.reads();
    rig.feed(zmod_color_frame("8C8C89"));
    CHECK(rig.reads() == booted);
    // The change reads the records; the record's copy of the new colour is a
    // write of ours, which reads them once more.
    rig.feed(zmod_color_frame("D584DE"));
    CHECK(rig.reads() > booted);
}

TEST_CASE("an afclite lane's new spool reads the lane records again, on the Creator 5 only",
          "[toolchanger][zmod][afclite][refresh][1632]") {
    const bool creator5 = GENERATE(true, false);
    Rig rig(creator5);
    rig.feed(json{{"AFC_lane E1", {{"spool_id", 24}}}});
    const int seen = rig.reads();
    rig.feed(json{{"AFC_lane E1", {{"spool_id", 24}}}});
    CHECK(rig.reads() == seen);
    rig.feed(json{{"AFC_lane E1", {{"spool_id", 21}}}});
    CHECK(rig.reads() == seen + (creator5 ? 1 : 0));
}

TEST_CASE("a lane record a tag reader rewrites shows on the Creator 5 head",
          "[toolchanger][zmod][refresh][1632]") {
    Rig rig(/*creator5=*/true);
    rig.feed(zmod_color_frame("8C8C89"));
    rig.printer.client.mock_db_set("lane_data", "T1",
                                   json{{"lane", "1"},
                                        {"color", "#E364CD"},
                                        {"material", "PLA"},
                                        {"name", "Sunlu PLA Magenta"},
                                        {"vendor_name", "Sunlu"},
                                        {"spool_id", 21}});
    rig.feed(zmod_color_frame("D584DE"));
    const SlotInfo after = rig.reg->get_slot_info(1);
    CHECK(after.spoolman_id == 21);
    CHECK(after.brand == "Sunlu");
    CHECK(rig.reg->get_slot_info(0).spoolman_id == 0);
}

TEST_CASE("the Creator 5 subscribes and reads each afclite lane's spool",
          "[toolchanger][zmod][afclite]") {
    const auto objects = toolchanger_addon::required_status_objects(zmod_c5_afclite_discovery());
    for (const char* lane : {"AFC_lane E0", "AFC_lane E1", "AFC_lane E2", "AFC_lane E3"}) {
        CHECK(std::find(objects.begin(), objects.end(), lane) != objects.end());
    }
    const auto spools =
        toolchanger_addon::read_afc_lane_spools(json{{"AFC_lane E0", {{"spool_id", 19}}},
                                                     {"AFC_lane E3", {{"spool_id", nullptr}}},
                                                     {"AFC_lane E1", {{"map", "T1"}}},
                                                     {"zmod_color", {{"active_tool_id", 0}}}});
    REQUIRE(spools.has_value());
    REQUIRE(spools->size() == 2);
    for (const auto& spool : *spools) {
        CHECK(spool.spool_id == (spool.lane == "E0" ? 19 : 0));
    }
    CHECK_FALSE(toolchanger_addon::read_afc_lane_spools(json{{"AFC_lane E1", {{"map", "T1"}}}})
                    .has_value());
}

TEST_CASE("Z-Mod lane truth: the record copies colour and material from the firmware",
          "[toolchanger][zmod][lane_truth]") {
    Rig rig(/*creator5=*/true);
    rig.feed(zmod_color_frame("8C8C89"));
    rig.reg->refresh_lane_records();
    Rig::settle();
    json rec = rig.printer.client.mock_db_get("lane_data", "T1");
    REQUIRE(rec.is_object());
    CHECK(rec["color"] == "#8C8C89");
    CHECK(rec["material"] == "PLA");

    // The edit's colour goes to the firmware, snapped to its palette; the
    // record takes the brand and keeps the firmware's colour until the echo.
    SlotInfo edit = rig.reg->get_slot_info(1);
    edit.brand = "Polymaker";
    edit.color_rgb = 0xD080E0;
    REQUIRE(rig.reg->commit_user_edit(1, rig.reg->get_slot_info(1), edit).success());
    Rig::settle();
    rec = rig.printer.client.mock_db_get("lane_data", "T1");
    CHECK(rec["vendor_name"] == "Polymaker");
    CHECK(rec["color"] == "#8C8C89");
    const auto pending = ams::lane_sources(rig.reg.lane(1)).pending;
    REQUIRE(pending.has_value());
    CHECK(pending->color_rgb == std::optional<uint32_t>(0xD584DEu));

    rig.feed(zmod_color_frame("D584DE"));
    rec = rig.printer.client.mock_db_get("lane_data", "T1");
    CHECK(rec["color"] == "#D584DE");
    CHECK(rec["vendor_name"] == "Polymaker");
    CHECK_FALSE(ams::lane_sources(rig.reg.lane(1)).pending.has_value());
    CHECK(rig.reg->get_slot_info(1).color_rgb == 0xD584DEu);
}

TEST_CASE("Z-Mod lane truth: an edit's translucency outlasts its colour's echo",
          "[toolchanger][zmod][lane_truth][translucent]") {
    Rig rig(/*creator5=*/true);
    rig.feed(zmod_color_frame("8C8C89"));
    rig.reg->refresh_lane_records();
    Rig::settle();

    // A new colour and translucent together: the firmware takes the colour,
    // snapped, and echoes it with no alpha.
    SlotInfo edit = rig.reg->get_slot_info(1);
    edit.color_rgb = 0xD080E0;
    edit.translucent = true;
    REQUIRE(rig.reg->commit_user_edit(1, rig.reg->get_slot_info(1), edit).success());
    Rig::settle();
    rig.feed(zmod_color_frame("D584DE"));
    json rec = rig.printer.client.mock_db_get("lane_data", "T1");
    CHECK(rec["color"] == "#D584DE");
    CHECK(rec["helix_translucent"] == true);
    CHECK(rig.reg->get_slot_info(1).translucent);

    // A colour no edit asked for is another filament: its translucency goes.
    rig.feed(zmod_color_frame("8C8C89"));
    rec = rig.printer.client.mock_db_get("lane_data", "T1");
    CHECK(rec["color"] == "#8C8C89");
    CHECK_FALSE(rec.contains("helix_translucent"));
}

namespace {

/// A C5 frame whose head 0 reports @p has_filament.
json head0_filament_frame(bool has_filament) {
    json frame = zmod_color_frame("8C8C89");
    frame["zmod_color"]["slots"][0]["hasFilament"] = has_filament;
    return frame;
}

} // namespace

TEST_CASE("an emptied tool keeps or clears its record as Keep Spool Info on Eject says",
          "[toolchanger][zmod][keep_spool][lane_truth]") {
    const bool keep = GENERATE(true, false);
    auto& settings = SettingsManager::instance();
    // An uninitialized setting reads its default whatever was set.
    settings.init_subjects();
    const bool previous = settings.get_ams_keep_spool_info_on_eject();
    settings.set_ams_keep_spool_info_on_eject(keep);
    REQUIRE(settings.get_ams_keep_spool_info_on_eject() == keep);
    // The grace ends with Klipper ready, so it acts on what the lanes read.
    AmsStateTestAccess::set_last_klippy_state(AmsState::instance(),
                                              static_cast<int>(KlippyState::READY));

    MockPrinter printer;
    printer.client.mock_db_set("lane_data", "T0",
                               json{{"lane", "0"},
                                    {"material", "PLA"},
                                    {"color", "#48358C"},
                                    {"vendor_name", "Polymaker"},
                                    {"spool_id", 42},
                                    {"helix_translucent", true},
                                    {"loaded", true}});
    test::RegisteredBackend<StoreBackedChanger> reg(&printer.api, /*creator5=*/true);
    ams::reset_lane_sources();
    ToolChangerTestAccess::call_on_started(*reg);
    Rig::settle();
    auto feed = [&](const json& status) {
        ToolChangerTestAccess::handle_status(
            *reg, json{{"method", "notify_status_update"}, {"params", json::array({status, 0.0})}});
        Rig::settle();
    };
    feed(head0_filament_frame(true));
    AmsState::instance().sync_from_backend();
    Rig::settle();
    REQUIRE(reg->get_slot_info(0).spoolman_id == 42);

    feed(head0_filament_frame(false));
    AmsState::instance().sync_from_backend();
    Rig::settle();
    // The record hears of it once the lane has read empty for the whole grace.
    CHECK(reg->get_slot_info(0).spoolman_id == 42);
    AmsStateTestAccess::end_lanes_emptied_grace(AmsState::instance());
    Rig::settle();

    const json rec = printer.client.mock_db_get("lane_data", "T0");
    REQUIRE(rec.is_object());
    CHECK(rec["loaded"] == false);
    if (keep) {
        CHECK(rec["spool_id"] == 42);
        CHECK(rec["vendor_name"] == "Polymaker");
        CHECK(rec["helix_translucent"] == true);
        CHECK(reg->get_slot_info(0).spoolman_id == 42);
    } else {
        // The spool that left took its translucency with it.
        CHECK_FALSE(rec.contains("helix_translucent"));
        CHECK(rec["spool_id"].is_null());
        CHECK(rec["vendor_name"].is_null());
        CHECK(reg->get_slot_info(0).spoolman_id == 0);
    }
    AmsStateTestAccess::set_last_klippy_state(AmsState::instance(), -1);
    settings.set_ams_keep_spool_info_on_eject(previous);
}

namespace {

/// A tool changer with head 0's record holding spool 42, Keep Spool Info on
/// Eject off, and head 0 last read with filament.
struct EmptiedRig {
    MockPrinter printer;
    test::RegisteredBackend<StoreBackedChanger> reg{&printer.api, /*creator5=*/true};
    bool previous_keep = false;

    EmptiedRig() {
        auto& settings = SettingsManager::instance();
        settings.init_subjects();
        previous_keep = settings.get_ams_keep_spool_info_on_eject();
        settings.set_ams_keep_spool_info_on_eject(false);
        AmsStateTestAccess::set_last_klippy_state(AmsState::instance(),
                                                  static_cast<int>(KlippyState::READY));
        printer.client.mock_db_set("lane_data", "T0",
                                   json{{"lane", "0"},
                                        {"material", "PLA"},
                                        {"color", "#48358C"},
                                        {"spool_id", 42},
                                        {"loaded", true}});
        ams::reset_lane_sources();
        ToolChangerTestAccess::call_on_started(*reg);
        Rig::settle();
        feed(head0_filament_frame(true));
        REQUIRE(reg->get_slot_info(0).spoolman_id == 42);
    }

    ~EmptiedRig() {
        AmsStateTestAccess::set_last_klippy_state(AmsState::instance(), -1);
        SettingsManager::instance().set_ams_keep_spool_info_on_eject(previous_keep);
    }

    void feed(const json& status) {
        ToolChangerTestAccess::handle_status(
            *reg, json{{"method", "notify_status_update"}, {"params", json::array({status, 0.0})}});
        Rig::settle();
        AmsState::instance().sync_from_backend();
        Rig::settle();
    }
};

} // namespace

TEST_CASE("a lane that reads empty for a moment keeps its record's spool",
          "[toolchanger][zmod][keep_spool][lane_truth][emptied_grace]") {
    // The Creator 5's IFS reads its slots empty for a few seconds after
    // Klipper starts: filament again inside the grace is no eject.
    EmptiedRig rig;
    rig.feed(head0_filament_frame(false));
    CHECK(AmsStateTestAccess::lanes_emptying(AmsState::instance()) == std::vector<int>{0});
    rig.feed(head0_filament_frame(true));
    CHECK(AmsStateTestAccess::lanes_emptying(AmsState::instance()).empty());

    AmsStateTestAccess::end_lanes_emptied_grace(AmsState::instance());
    Rig::settle();
    CHECK(rig.printer.client.mock_db_get("lane_data", "T0")["spool_id"] == 42);
    CHECK(rig.reg->get_slot_info(0).spoolman_id == 42);
}

TEST_CASE("a lane that reads empty as Klipper goes down keeps its record's spool",
          "[toolchanger][zmod][keep_spool][lane_truth][emptied_grace]") {
    EmptiedRig rig;
    rig.feed(head0_filament_frame(false));
    REQUIRE(AmsStateTestAccess::lanes_emptying(AmsState::instance()) == std::vector<int>{0});
    // Klipper shut down before the grace ended: no lane truth to act on.
    AmsStateTestAccess::set_last_klippy_state(AmsState::instance(),
                                              static_cast<int>(KlippyState::SHUTDOWN));
    AmsStateTestAccess::end_lanes_emptied_grace(AmsState::instance());
    Rig::settle();
    CHECK(rig.printer.client.mock_db_get("lane_data", "T0")["spool_id"] == 42);
    CHECK(AmsStateTestAccess::lanes_emptying(AmsState::instance()).empty());
}

TEST_CASE("a spool that leaves before its edit's echo takes the edit's translucency with it",
          "[toolchanger][zmod][keep_spool][lane_truth][translucent]") {
    auto& settings = SettingsManager::instance();
    settings.init_subjects();
    const bool previous = settings.get_ams_keep_spool_info_on_eject();
    settings.set_ams_keep_spool_info_on_eject(true);

    Rig rig(/*creator5=*/true);
    auto head0 = [](const char* hex, bool has_filament) {
        json frame = zmod_color_frame("8C8C89");
        frame["zmod_color"]["slots"][0]["HEX"] = hex;
        frame["zmod_color"]["slots"][0]["hasFilament"] = has_filament;
        return frame;
    };
    rig.feed(head0("48358C", true));
    rig.reg->refresh_lane_records();
    Rig::settle();

    // A translucent edit to a new colour, which the firmware never echoes:
    // the spool leaves first.
    SlotInfo edit = rig.reg->get_slot_info(0);
    edit.color_rgb = 0xD080E0;
    edit.translucent = true;
    REQUIRE(rig.reg->commit_user_edit(0, rig.reg->get_slot_info(0), edit).success());
    Rig::settle();
    rig.feed(head0("48358C", false));

    // Another spool goes in, and the printer's screen gives it a colour.
    rig.feed(head0("D584DE", true));
    const json rec = rig.printer.client.mock_db_get("lane_data", "T0");
    CHECK(rec["color"] == "#D584DE");
    CHECK_FALSE((rec.contains("helix_translucent") && rec["helix_translucent"] == true));
    CHECK_FALSE(rig.reg->get_slot_info(0).translucent);
    settings.set_ams_keep_spool_info_on_eject(previous);
}

TEST_CASE("Z-Mod lane truth: a record another writer owns is never copied into",
          "[toolchanger][zmod][lane_truth][writer_rule]") {
    MockPrinter printer;
    const json owned = {{"lane", "1"},        {"writer", "afclite"}, {"material", "PLA"},
                        {"color", "#E364CD"}, {"spool_id", 21},      {"vendor_name", "Sunlu"}};
    printer.client.mock_db_set("lane_data", "T1", owned);
    test::RegisteredBackend<StoreBackedChanger> reg(&printer.api, /*creator5=*/true);
    ams::reset_lane_sources();
    ToolChangerTestAccess::call_on_started(*reg);
    Rig::settle();
    auto feed = [&](const json& status) {
        ToolChangerTestAccess::handle_status(
            *reg, json{{"method", "notify_status_update"}, {"params", json::array({status, 0.0})}});
        Rig::settle();
    };
    feed(zmod_color_frame("8C8C89"));
    // The firmware's colour differs from the record's, read after read: no
    // copy is attempted, so nothing is refused and retried at every poll.
    feed(zmod_color_frame("D584DE"));
    reg->refresh_lane_records();
    Rig::settle();
    int refused = 0;
    reg->set_event_callback([&refused](const std::string& event, const std::string& data) {
        // A refused save repaints its slot and announces it.
        if (event == AmsBackend::kEventSlotChanged && data == "1") {
            ++refused;
        }
    });
    reg->refresh_lane_records();
    Rig::settle();
    reg->refresh_lane_records();
    Rig::settle();
    CHECK(refused == 0);
    CHECK(printer.client.mock_db_get("lane_data", "T1") == owned);
    // The lane shows the firmware's colour and the other writer's spool.
    CHECK(reg->get_slot_info(1).color_rgb == 0xD584DEu);
    CHECK(reg->get_slot_info(1).spoolman_id == 21);
}
