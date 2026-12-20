// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Creator 5's heads are rewritten in lane_data by other tools (a tag
// reader, Z-Mod's afclite): a changed head colour or material, or an afclite
// lane's new spool, reads the lane records again (prestonbrown/helixscreen#1632).

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/process_async_timers.h"
#include "../test_helpers/toolchanger_test_access.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "klippy_state.h"
#include "lane_source_store.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "spoolman_types.h"
#include "test_helpers/registered_backend.h"
#include "toolchanger_addon.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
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

/// Z-Mod's fixed palette holds one green, and head 3 already states it.
json zmod_green_head3_frame() {
    json frame = zmod_color_frame("8C8C89");
    frame["zmod_color"]["palette"] = json::array({"48358C", "8C8C89", "167A4B", "FFF245"});
    frame["zmod_color"]["slots"][3]["HEX"] = "167A4B";
    return frame;
}

/// A three-color spool as Spoolman states it: bare hex, no '#'.
SpoolInfo silk_coaxial_spool() {
    SpoolInfo spool;
    spool.id = 30;
    spool.filament_id = 29;
    spool.vendor = "Sovol";
    spool.vendor_id = 15;
    spool.filament_name = "Green / Purple / Copper Silk PLA";
    spool.material = "Silk PLA";
    spool.multi_color_hexes = "129153,6c2da2,C83D30";
    spool.multi_color_direction = "coaxial";
    spool.remaining_weight_g = 900.0;
    spool.initial_weight_g = 1000.0;
    return spool;
}

/// Link silk_coaxial_spool() to head 3 and hand back how the save ended, unset while it waits.
std::shared_ptr<std::optional<ams::PendingOutcome>> link_silk_spool(Rig& rig) {
    const SlotInfo before = rig.reg->get_slot_info(3);
    SlotInfo edit = before;
    apply_spool_to_slot(edit, silk_coaxial_spool());
    const auto filed = ams::pending_filings(rig.reg.lane(3));
    auto ended = std::make_shared<std::optional<ams::PendingOutcome>>();
    REQUIRE(rig.reg->commit_user_edit(3, before, edit).success());
    ams::await_pending(
        rig.reg.lane(3), filed,
        [ended](ams::PendingOutcome outcome, const std::string&) { *ended = outcome; });
    return ended;
}

} // namespace

TEST_CASE("Z-Mod lane truth: a multi-color spool saves though its snapped color moves nothing",
          "[toolchanger][zmod][lane_truth][pending]") {
    Rig rig(/*creator5=*/true);
    rig.feed(zmod_green_head3_frame());
    rig.reg->refresh_lane_records();
    Rig::settle();
    REQUIRE(rig.printer.client.mock_db_get("lane_data", "T3")["color"] == "#167A4B");

    const auto ended = link_silk_spool(rig);
    // The firmware already holds the snapped color and material, so it publishes no frame.
    Rig::settle();

    const json rec = rig.printer.client.mock_db_get("lane_data", "T3");
    CHECK(rec["spool_id"] == 30);
    CHECK(rec["color"] == "#167A4B");
    CHECK(rec["colors"] == json::array({"#129153", "#6C2DA2", "#C83D30"}));
    CHECK(rec["color_mode"] == "coaxial");
    CHECK(*ended == ams::PendingOutcome::Echoed);
    CHECK(rig.reg->get_slot_info(3).multi_color_hexes == "#129153,#6C2DA2,#C83D30");
}

TEST_CASE("Z-Mod lane truth: a multi-color save another list replaced is not taken for saved",
          "[toolchanger][zmod][lane_truth][pending]") {
    Rig rig(/*creator5=*/true);
    rig.feed(zmod_green_head3_frame());
    rig.reg->refresh_lane_records();
    Rig::settle();

    const auto ended = link_silk_spool(rig);
    json other = rig.printer.client.mock_db_get("lane_data", "T3");
    other["colors"] = json::array({"#129153", "#6C2DA2"});
    rig.printer.client.mock_db_set("lane_data", "T3", other);
    rig.reg->refresh_lane_records();
    Rig::settle();
    CHECK_FALSE(ended->has_value());

    const auto late =
        std::chrono::steady_clock::now() + ams::kPendingWriteTimeout + std::chrono::seconds(1);
    CHECK(ams::expire_pending(late, {rig.reg.lane(3)}).size() == 1);
    CHECK(*ended == ams::PendingOutcome::TimedOut);
}

namespace {

/// A C5 frame whose head 0 reports @p has_filament.
json head0_filament_frame(bool has_filament, const char* hex = "48358C",
                          const char* material = "PLA") {
    json frame = zmod_color_frame("8C8C89");
    frame["zmod_color"]["slots"][0]["HEX"] = hex;
    frame["zmod_color"]["slots"][0]["Material"] = material;
    frame["zmod_color"]["slots"][0]["hasFilament"] = has_filament;
    return frame;
}

} // namespace

namespace {

/// Keep Spool Info on Eject as @p keep for a scope, then as it was.
class ScopedKeepSpoolInfo {
  public:
    explicit ScopedKeepSpoolInfo(bool keep) {
        auto& settings = SettingsManager::instance();
        // An uninitialized setting reads its default whatever was set.
        settings.init_subjects();
        previous_ = settings.get_ams_keep_spool_info_on_eject();
        settings.set_ams_keep_spool_info_on_eject(keep);
    }
    ~ScopedKeepSpoolInfo() {
        SettingsManager::instance().set_ams_keep_spool_info_on_eject(previous_);
    }
    ScopedKeepSpoolInfo(const ScopedKeepSpoolInfo&) = delete;
    ScopedKeepSpoolInfo& operator=(const ScopedKeepSpoolInfo&) = delete;

  private:
    bool previous_ = false;
};

/// Klipper's state on the printer's klippy subject, which AmsState observes,
/// READY for the scope and again on the way out.
class ScopedKlippy {
  public:
    ScopedKlippy() {
        get_printer_state().init_subjects(false);
        AmsState::instance().init_subjects(true);
        set(KlippyState::READY);
    }
    ~ScopedKlippy() {
        set(KlippyState::READY);
    }
    ScopedKlippy(const ScopedKlippy&) = delete;
    ScopedKlippy& operator=(const ScopedKlippy&) = delete;

    static void set(KlippyState state) {
        get_printer_state().set_klippy_state_sync(state);
        Rig::settle();
    }
};

/// A changer that asks for no settle: a lane empties on its first empty frame.
class NoSettleChanger : public StoreBackedChanger {
  public:
    NoSettleChanger(IMoonrakerAPI* api, bool creator5) : StoreBackedChanger(api, creator5) {}
    [[nodiscard]] uint32_t lane_empty_settle_ms() const override {
        return 0;
    }
};

bool timer_still_armed(lv_timer_t* timer) {
    return timer_is_live(timer) && timer->timer_cb && timer->repeat_count != 0;
}

/// A C5 changer under a ready Klipper, head 0's record holding spool 42 with
/// head 0 last read with filament, and Keep Spool Info on Eject off.
template <typename BackendT> class EmptiedFixture : public LVGLTestFixture {
  public:
    ScopedKlippy klippy;
    ScopedKeepSpoolInfo keep_scope{false};
    MockPrinter printer;
    test::RegisteredBackend<BackendT> reg{&printer.api, /*creator5=*/true};

    EmptiedFixture() {
        printer.client.mock_db_set("lane_data", "T0",
                                   json{{"lane", "0"},
                                        {"material", "PLA"},
                                        {"color", "#48358C"},
                                        {"vendor_name", "Polymaker"},
                                        {"spool_id", 42},
                                        {"helix_translucent", true},
                                        {"loaded", true}});
        ams::reset_lane_sources();
        ToolChangerTestAccess::call_on_started(*reg);
        Rig::settle();
        feed(head0_filament_frame(true));
        REQUIRE(backend().get_slot_info(0).spoolman_id == 42);
    }

    BackendT& backend() {
        return *reg;
    }
    static AmsState& ams() {
        return AmsState::instance();
    }
    static std::vector<int> emptying() {
        return AmsStateTestAccess::lanes_emptying(ams());
    }
    static lv_timer_t* settle_timer() {
        return AmsStateTestAccess::lanes_emptied_timer(ams());
    }
    json record() {
        return printer.client.mock_db_get("lane_data", "T0");
    }

    void feed(const json& status) {
        ToolChangerTestAccess::handle_status(
            backend(),
            json{{"method", "notify_status_update"}, {"params", json::array({status, 0.0})}});
        Rig::settle();
        ams().sync_from_backend();
        Rig::settle();
    }

    /// The settle runs out: its armed timer fires as lv_timer_handler would.
    void end_settle() {
        lv_timer_t* timer = settle_timer();
        REQUIRE(timer != nullptr);
        REQUIRE(timer_still_armed(timer));
        CHECK(timer->period == AmsBackendToolChanger::kZmodLaneEmptySettleMs);
        REQUIRE(helix::test::fire_timer_once(timer));
        Rig::settle();
    }
};

/// A C5 changer whose lane record can stop being a tool's only identity.
class IdentityToggleChanger : public StoreBackedChanger {
  public:
    IdentityToggleChanger(IMoonrakerAPI* api, bool creator5) : StoreBackedChanger(api, creator5) {}
    [[nodiscard]] bool lane_record_is_only_identity() const override {
        return record_is_identity;
    }
    bool record_is_identity = true;
};

using C5Emptied = EmptiedFixture<StoreBackedChanger>;
using ToggleEmptied = EmptiedFixture<IdentityToggleChanger>;
using NoSettleEmptied = EmptiedFixture<NoSettleChanger>;

} // namespace

TEST_CASE("the C5 changer asks a lane to read empty for 30 s; other changers do not",
          "[toolchanger][zmod][keep_spool][emptied_grace]") {
    MockPrinter printer;
    CHECK(StoreBackedChanger(&printer.api, /*creator5=*/true).lane_empty_settle_ms() == 30'000);
    CHECK(StoreBackedChanger(&printer.api, /*creator5=*/false).lane_empty_settle_ms() == 0);
}

TEST_CASE_METHOD(C5Emptied,
                 "an emptied tool keeps or clears its record as Keep Spool Info on Eject says",
                 "[toolchanger][zmod][keep_spool][lane_truth][emptied_grace]") {
    const bool keep = GENERATE(true, false);
    SettingsManager::instance().set_ams_keep_spool_info_on_eject(keep);
    REQUIRE(SettingsManager::instance().get_ams_keep_spool_info_on_eject() == keep);

    feed(head0_filament_frame(false));
    // The record hears of it once the lane has read empty for the whole settle.
    CHECK(backend().get_slot_info(0).spoolman_id == 42);
    CHECK(emptying() == std::vector<int>{0});
    end_settle();

    const json rec = record();
    REQUIRE(rec.is_object());
    CHECK(rec["loaded"] == false);
    if (keep) {
        CHECK(rec["spool_id"] == 42);
        CHECK(rec["vendor_name"] == "Polymaker");
        CHECK(rec["helix_translucent"] == true);
        CHECK(backend().get_slot_info(0).spoolman_id == 42);
    } else {
        // The spool that left took its translucency with it.
        CHECK_FALSE(rec.contains("helix_translucent"));
        CHECK(rec["spool_id"].is_null());
        CHECK(rec["vendor_name"].is_null());
        CHECK(backend().get_slot_info(0).spoolman_id == 0);
    }
    CHECK(emptying().empty());
}

TEST_CASE_METHOD(C5Emptied, "a lane that reads empty for a moment keeps its record's spool",
                 "[toolchanger][zmod][keep_spool][lane_truth][emptied_grace]") {
    // The Creator 5's IFS reads its slots empty for a few seconds after
    // Klipper starts: filament again inside the settle is no eject.
    feed(head0_filament_frame(false));
    CHECK(emptying() == std::vector<int>{0});
    lv_timer_t* timer = settle_timer();
    REQUIRE(timer != nullptr);
    feed(head0_filament_frame(true));
    CHECK(emptying().empty());
    CHECK_FALSE(timer_still_armed(timer));
    CHECK(record()["spool_id"] == 42);
    CHECK(backend().get_slot_info(0).spoolman_id == 42);
}

namespace {

/// The Klipper state AmsState holds, set past its observer, so one gate is
/// exercised without the observer's; READY again on the way out.
class ScopedLastKlippyState {
  public:
    explicit ScopedLastKlippyState(KlippyState state) {
        set(state);
    }
    ~ScopedLastKlippyState() {
        set(KlippyState::READY);
    }
    ScopedLastKlippyState(const ScopedLastKlippyState&) = delete;
    ScopedLastKlippyState& operator=(const ScopedLastKlippyState&) = delete;

    static void set(KlippyState state) {
        AmsStateTestAccess::set_last_klippy_state(AmsState::instance(), static_cast<int>(state));
    }
};

} // namespace

TEST_CASE_METHOD(C5Emptied, "a lane read empty while Klipper is not ready is no empty edge",
                 "[toolchanger][zmod][keep_spool][lane_truth][emptied_grace]") {
    ScopedLastKlippyState klippy_down(KlippyState::SHUTDOWN);
    feed(head0_filament_frame(false));
    CHECK(emptying().empty());
    CHECK(settle_timer() == nullptr);
    CHECK(record()["spool_id"] == 42);

    // Ready again and still empty: a fresh edge and a full settle.
    ScopedLastKlippyState::set(KlippyState::READY);
    feed(head0_filament_frame(false));
    CHECK(emptying() == std::vector<int>{0});
    end_settle();
    CHECK(record()["spool_id"].is_null());
    CHECK(backend().get_slot_info(0).spoolman_id == 0);
}

TEST_CASE_METHOD(C5Emptied, "a settle that ends while Klipper is not ready re-arms its lane",
                 "[toolchanger][zmod][keep_spool][lane_truth][emptied_grace]") {
    feed(head0_filament_frame(false));
    lv_timer_t* timer = settle_timer();
    REQUIRE(timer != nullptr);
    ScopedLastKlippyState klippy_down(KlippyState::SHUTDOWN);
    REQUIRE(helix::test::fire_timer_once(timer));
    Rig::settle();
    CHECK(record()["spool_id"] == 42);
    CHECK(emptying().empty());

    ScopedLastKlippyState::set(KlippyState::READY);
    feed(head0_filament_frame(false));
    CHECK(emptying() == std::vector<int>{0});
    end_settle();
    CHECK(record()["spool_id"].is_null());
}

TEST_CASE_METHOD(C5Emptied, "another spool that goes in inside the settle clears the record",
                 "[toolchanger][zmod][keep_spool][lane_truth][emptied_grace]") {
    feed(head0_filament_frame(false));
    REQUIRE(emptying() == std::vector<int>{0});
    feed(head0_filament_frame(true, "D584DE"));
    CHECK(emptying().empty());
    CHECK(record()["spool_id"].is_null());
    CHECK(backend().get_slot_info(0).spoolman_id == 0);
}

TEST_CASE_METHOD(C5Emptied,
                 "another material in the same colour inside the settle clears the record",
                 "[toolchanger][zmod][keep_spool][lane_truth][emptied_grace]") {
    feed(head0_filament_frame(false));
    REQUIRE(emptying() == std::vector<int>{0});
    feed(head0_filament_frame(true, "48358C", "PETG"));
    CHECK(emptying().empty());
    CHECK(record()["spool_id"].is_null());
}

TEST_CASE_METHOD(C5Emptied, "a spool assigned inside the settle survives going in",
                 "[toolchanger][zmod][keep_spool][lane_truth][emptied_grace]") {
    feed(head0_filament_frame(false));
    REQUIRE(emptying() == std::vector<int>{0});
    // The user assigns the empty lane its next spool before the settle ends.
    SlotInfo edit = backend().get_slot_info(0);
    edit.color_rgb = 0xD584DE;
    edit.material = "PLA";
    edit.spoolman_id = 77;
    REQUIRE(backend().commit_user_edit(0, backend().get_slot_info(0), edit).success());
    Rig::settle();
    REQUIRE(record()["spool_id"] == 77);

    feed(head0_filament_frame(true, "D584DE"));
    CHECK(emptying().empty());
    CHECK(record()["spool_id"] == 77);
    CHECK(backend().get_slot_info(0).spoolman_id == 77);
}

TEST_CASE_METHOD(C5Emptied, "the same spool after Klipper was down keeps the record",
                 "[toolchanger][zmod][keep_spool][lane_truth][emptied_grace]") {
    ScopedKlippy::set(KlippyState::SHUTDOWN);
    ScopedKlippy::set(KlippyState::READY);
    feed(head0_filament_frame(true));
    CHECK(record()["spool_id"] == 42);
    CHECK(backend().get_slot_info(0).spoolman_id == 42);
}

TEST_CASE_METHOD(C5Emptied,
                 "a lane that reads empty as Klipper goes down waits a full settle after ready",
                 "[toolchanger][zmod][keep_spool][lane_truth][emptied_grace]") {
    // The shutdown frame reads the lane empty, and the restart's startup
    // blink comes near that frame's deadline.
    feed(head0_filament_frame(false));
    lv_timer_t* shutdown_deadline = settle_timer();
    REQUIRE(shutdown_deadline != nullptr);
    ScopedKlippy::set(KlippyState::SHUTDOWN);
    CHECK(emptying().empty());
    ScopedKlippy::set(KlippyState::READY);
    feed(head0_filament_frame(false));

    CHECK_FALSE(timer_still_armed(shutdown_deadline));
    CHECK(emptying() == std::vector<int>{0});
    lv_timer_t* ready_deadline = settle_timer();
    REQUIRE(ready_deadline != nullptr);
    CHECK(ready_deadline != shutdown_deadline);

    feed(head0_filament_frame(true));
    CHECK(emptying().empty());
    CHECK(record()["spool_id"] == 42);
    CHECK(backend().get_slot_info(0).spoolman_id == 42);
}

TEST_CASE_METHOD(NoSettleEmptied,
                 "a backend with no settle clears on the first empty frame, Klipper ready or not",
                 "[toolchanger][zmod][keep_spool][lane_truth][emptied_grace]") {
    const bool klippy_ready = GENERATE(true, false);
    if (!klippy_ready) {
        ScopedKlippy::set(KlippyState::SHUTDOWN);
    }
    feed(head0_filament_frame(false));
    CHECK(record()["spool_id"].is_null());
    CHECK(backend().get_slot_info(0).spoolman_id == 0);
    CHECK(emptying().empty());
    CHECK(settle_timer() == nullptr);
}

TEST_CASE_METHOD(C5Emptied, "a backend that stops asking for a settle empties its waiting lane",
                 "[toolchanger][zmod][keep_spool][lane_truth][emptied_grace]") {
    feed(head0_filament_frame(false));
    REQUIRE(emptying() == std::vector<int>{0});
    REQUIRE(settle_timer() != nullptr);

    // The Z-Mod row goes away, which leaves no settle to wait out.
    backend().set_tool_sensor(toolchanger_addon::ToolSensor{});
    REQUIRE(backend().lane_empty_settle_ms() == 0);
    feed(head0_filament_frame(false));

    CHECK(emptying().empty());
    CHECK(settle_timer() == nullptr);
    CHECK(record()["spool_id"].is_null());
    CHECK(backend().get_slot_info(0).spoolman_id == 0);
}

TEST_CASE_METHOD(ToggleEmptied, "a record that stops being only identity drops the waiting lanes",
                 "[toolchanger][zmod][keep_spool][lane_truth][emptied_grace]") {
    feed(head0_filament_frame(false));
    REQUIRE(emptying() == std::vector<int>{0});
    lv_timer_t* timer = settle_timer();
    REQUIRE(timer != nullptr);

    backend().record_is_identity = false;
    feed(head0_filament_frame(false));

    CHECK(emptying().empty());
    CHECK(settle_timer() == nullptr);
    CHECK_FALSE(timer_still_armed(timer));
    CHECK(record()["spool_id"] == 42);
}

TEST_CASE_METHOD(C5Emptied,
                 "a settle that ends on a lane that reads filament again keeps its record",
                 "[toolchanger][zmod][keep_spool][lane_truth][emptied_grace]") {
    feed(head0_filament_frame(false));
    lv_timer_t* timer = settle_timer();
    REQUIRE(timer != nullptr);
    REQUIRE(emptying() == std::vector<int>{0});

    // The backend hears of the filament before AmsState does, so the deadline
    // reaches a lane that no longer reads empty.
    ToolChangerTestAccess::handle_status(
        backend(), json{{"method", "notify_status_update"},
                        {"params", json::array({head0_filament_frame(true), 0.0})}});
    REQUIRE(backend().get_slot_info(0).status != SlotStatus::EMPTY);
    REQUIRE(emptying() == std::vector<int>{0});
    // No drain: AmsState must not hear of the filament before the deadline does.
    REQUIRE(helix::test::fire_timer_once(timer));
    CHECK(record()["spool_id"] == 42);
    CHECK(emptying().empty());

    // The lane counts as holding filament, so its next empty reading is an
    // edge that starts a full settle.
    feed(head0_filament_frame(false));
    CHECK(emptying() == std::vector<int>{0});
    end_settle();
    CHECK(record()["spool_id"].is_null());
}

TEST_CASE_METHOD(C5Emptied, "clearing the backends drops the lanes waiting out the settle",
                 "[toolchanger][zmod][keep_spool][emptied_grace]") {
    feed(head0_filament_frame(false));
    lv_timer_t* timer = settle_timer();
    REQUIRE(timer != nullptr);
    REQUIRE(emptying() == std::vector<int>{0});
    ams().clear_backends();
    CHECK(emptying().empty());
    CHECK(settle_timer() == nullptr);
    CHECK_FALSE(timer_still_armed(timer));
}

TEST_CASE("a spool that leaves before its edit's echo takes the edit's translucency with it",
          "[toolchanger][zmod][keep_spool][lane_truth][translucent]") {
    LVGLTestFixture lvgl;
    ScopedKlippy klippy;
    ScopedKeepSpoolInfo keep(true);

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
