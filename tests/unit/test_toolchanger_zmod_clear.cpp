// SPDX-License-Identifier: GPL-3.0-or-later
//
// A Clear on a Creator 5 head running Z-Mod: the firmware keeps no "nothing set"
// value, so nothing is written to it and the lane record says the lane is unset
// over what the head states, across a restart.

#include "../test_helpers/mock_printer.h"
#include "../test_helpers/toolchanger_test_access.h"
#include "ams_backend_toolchanger.h"
#include "core/update_queue.h"
#include "lane_source_store.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/zmod_c5_wiring.h"
#include "toolchanger_addon.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

namespace {

/// Head 2 (slot 1) states @p material in @p hex; the others are fixed.
json head2_states(const char* material, const char* hex) {
    return json{
        {"zmod_color",
         {{"active_tool_id", -1},
          {"valid_types", json::array({"PLA", "PETG", "?"})},
          {"palette", json::array({"48358C", "8C8C89", "D584DE", "FFF245"})},
          {"slots", json::array({{{"ID", "1"}, {"Material", "PLA"}, {"HEX", "48358C"}},
                                 {{"ID", "2"}, {"Material", material}, {"HEX", hex}},
                                 {{"ID", "3"}, {"Material", "PLA"}, {"HEX", "8C8C89"}},
                                 {{"ID", "4"}, {"Material", "PLA"}, {"HEX", "FFF245"}}})}}}};
}

/// A Creator 5 on Z-Mod whose lane records live in the mock printer's database
/// and whose gcode is captured.
class CapturingC5 : public AmsBackendToolChanger {
  public:
    explicit CapturingC5(IMoonrakerAPI* api) : AmsBackendToolChanger(api, nullptr) {
        set_discovered_tools({"T0", "T1", "T2", "T3"});
        running_ = true;
        const auto hw = test::zmod_c5_discovery();
        set_tool_commands(toolchanger_addon::resolve_tool_commands(hw));
        set_tool_sensor(toolchanger_addon::resolve_tool_sensor(hw));
        set_material_source(toolchanger_addon::resolve_material_source(hw));
    }
    ~CapturingC5() override {
        ui::UpdateQueue::instance().drain();
    }
    AmsError execute_gcode(const std::string& gcode) override {
        sent.push_back(gcode);
        return AmsErrorHelper::success();
    }
    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()>) override {
        sent.push_back(gcode);
        return AmsErrorHelper::success();
    }
    std::vector<std::string> sent;
};

/// One printer database, and the screen's backend on it, which restart() replaces.
struct C5 {
    MockPrinter printer;
    std::optional<test::RegisteredBackend<CapturingC5>> reg;

    C5() {
        start();
    }
    /// A new backend; @p before_records is a frame it takes before its first
    /// read of the lane records lands.
    void start(const json* before_records = nullptr) {
        ams::reset_lane_sources();
        reg.emplace(&printer.api);
        if (before_records != nullptr) {
            feed(*before_records);
        }
        ToolChangerTestAccess::call_on_started(**reg);
        settle();
    }
    void restart(const json* before_records = nullptr) {
        reg.reset();
        start(before_records);
    }
    static void settle() {
        for (int i = 0; i < 4; ++i) {
            ui::UpdateQueue::instance().drain();
        }
    }
    CapturingC5& tc() {
        return **reg;
    }
    void feed(const json& status) {
        ToolChangerTestAccess::handle_status(
            tc(), json{{"method", "notify_status_update"}, {"params", json::array({status, 0.0})}});
        settle();
    }
    /// The edit lands; the outcome is what await_pending() reports without any
    /// time passing, or nothing while the record still waits for an echo.
    std::optional<ams::PendingOutcome> commit(int slot, const SlotInfo& edited) {
        const ams::LaneId lane = tc().lane_id(slot);
        const std::uint64_t filed = ams::pending_filings(lane);
        REQUIRE(tc().commit_user_edit(slot, tc().get_slot_info(slot), edited).success());
        settle();
        // A record still waiting keeps this waiter after commit() returns, so what it
        // writes into outlives this frame.
        auto heard = std::make_shared<std::optional<ams::PendingOutcome>>();
        ams::await_pending(lane, filed, [heard](ams::PendingOutcome outcome, const std::string&) {
            *heard = outcome;
        });
        settle();
        return *heard;
    }
    /// What the Clear button commits, then the record drop that follows it.
    std::optional<ams::PendingOutcome> clear(int slot) {
        SlotInfo cleared = tc().get_slot_info(slot);
        cleared.material.clear();
        cleared.color_rgb = kAmsDefaultSlotColor;
        cleared.brand.clear();
        const auto outcome = commit(slot, cleared);
        tc().clear_slot_override(slot);
        settle();
        return outcome;
    }
    json record(const char* key) {
        return printer.client.mock_db_get("lane_data", key);
    }
    [[nodiscard]] bool reads_unset(int slot) {
        const SlotInfo shown = tc().get_slot_info(slot);
        const auto firmware = ams::lane_sources(tc().lane_id(slot)).firmware;
        return shown.material.empty() && shown.color_rgb == kAmsDefaultSlotColor &&
               (!firmware || (!firmware->material && !firmware->color_rgb));
    }
};

[[nodiscard]] bool wrote_zcolor(const std::vector<std::string>& sent) {
    for (const auto& line : sent) {
        if (line.rfind("CHANGE_ZCOLOR", 0) == 0) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("a cleared Z-Mod head sends the firmware nothing and reads unset at once",
          "[toolchanger][zmod][clear][lane_data][pending]") {
    C5 c5;
    c5.feed(head2_states("PETG", "D584DE"));
    REQUIRE(c5.tc().get_slot_info(1).material == "PETG");

    const auto outcome = c5.clear(1);
    CHECK(outcome == ams::PendingOutcome::Echoed);
    CHECK_FALSE(ams::lane_sources(c5.tc().lane_id(1)).pending.has_value());
    CHECK_FALSE(wrote_zcolor(c5.tc().sent));
    CHECK(c5.reads_unset(1));

    // The record says so, together with what the head stated, and the record
    // drop that follows the Clear keeps it.
    const json rec = c5.record("T1");
    REQUIRE(rec.is_object());
    CHECK(rec["color"].is_null());
    CHECK(rec["material"].is_null());
    CHECK(rec["helix_cleared_over"] == json{{"filament_type", "PETG"}, {"color", "#D584DE"}});

    // The head restating it is no choice anyone made.
    c5.feed(head2_states("PETG", "D584DE"));
    c5.tc().refresh_lane_records();
    C5::settle();
    CHECK(c5.reads_unset(1));
    CHECK(c5.record("T1")["color"].is_null());
}

TEST_CASE("a cleared Z-Mod head still reads unset after a restart",
          "[toolchanger][zmod][clear][lane_data]") {
    C5 c5;
    c5.feed(head2_states("PLA", "8C8C89"));
    c5.clear(1);
    REQUIRE(c5.reads_unset(1));

    SECTION("records read before the head's first statement") {
        c5.restart();
        c5.feed(head2_states("PLA", "8C8C89"));
        CHECK(c5.reads_unset(1));
    }
    SECTION("the head's statement filed before the records are read") {
        const json frame = head2_states("PLA", "8C8C89");
        c5.restart(&frame);
        REQUIRE(c5.tc().get_slot_info(0).material == "PLA");
        c5.tc().refresh_lane_records();
        C5::settle();
        CHECK(c5.reads_unset(1));
        CHECK(c5.record("T1")["color"].is_null());
    }
    // The other heads are what they state.
    CHECK(c5.tc().get_slot_info(0).material == "PLA");
}

TEST_CASE("a cleared Z-Mod head shows any other pair the firmware states",
          "[toolchanger][zmod][clear][lane_data]") {
    C5 c5;
    c5.feed(head2_states("PLA", "8C8C89"));
    c5.clear(1);
    REQUIRE(c5.reads_unset(1));

    // Set from the console or Z-Mod's own screen.
    c5.feed(head2_states("PETG", "FFF245"));
    CHECK(c5.tc().get_slot_info(1).material == "PETG");
    CHECK(c5.tc().get_slot_info(1).color_rgb == 0xFFF245u);
    c5.tc().refresh_lane_records();
    C5::settle();
    json rec = c5.record("T1");
    CHECK(rec["color"] == "#FFF245");
    CHECK_FALSE(rec.contains("helix_cleared_over"));

    // The pair it was cleared over is now a real filament too, restart or not.
    c5.feed(head2_states("PLA", "8C8C89"));
    CHECK(c5.tc().get_slot_info(1).material == "PLA");
    c5.restart();
    c5.feed(head2_states("PLA", "8C8C89"));
    CHECK(c5.tc().get_slot_info(1).material == "PLA");
}

TEST_CASE("an edit of a cleared Z-Mod head saves and ends its unset state",
          "[toolchanger][zmod][clear][lane_data][pending]") {
    C5 c5;
    c5.feed(head2_states("PLA", "8C8C89"));
    c5.clear(1);
    REQUIRE(c5.reads_unset(1));

    SlotInfo chosen = c5.tc().get_slot_info(1);
    chosen.brand = "Polymaker";
    SECTION("choosing what the head states echoes without a new frame") {
        chosen.material = "PLA";
        chosen.color_rgb = 0x8C8C89;
        CHECK(c5.commit(1, chosen) == ams::PendingOutcome::Echoed);
        CHECK(c5.tc().get_slot_info(1).material == "PLA");
        CHECK(c5.tc().get_slot_info(1).color_rgb == 0x8C8C89u);
    }
    SECTION("another pair goes to the firmware") {
        chosen.material = "PETG";
        chosen.color_rgb = 0xD584DE;
        c5.commit(1, chosen);
        REQUIRE_FALSE(c5.tc().sent.empty());
        CHECK(c5.tc().sent.back().rfind("CHANGE_ZCOLOR SLOT=2 HEX=D584DE TYPE=PETG", 0) == 0);
        c5.feed(head2_states("PETG", "D584DE"));
        CHECK(c5.tc().get_slot_info(1).material == "PETG");
    }
    c5.tc().refresh_lane_records();
    C5::settle();
    const json rec = c5.record("T1");
    CHECK(rec["vendor_name"] == "Polymaker");
    CHECK_FALSE(rec.contains("helix_cleared_over"));
    // Restarted, the head is what it states.
    c5.restart();
    c5.feed(c5.tc().get_slot_info(1).material == "PETG" ? head2_states("PETG", "D584DE")
                                                        : head2_states("PLA", "8C8C89"));
    CHECK_FALSE(c5.reads_unset(1));
}

TEST_CASE("an eject with spool info not kept leaves a cleared Z-Mod head unset",
          "[toolchanger][zmod][clear][lane_data]") {
    C5 c5;
    c5.feed(head2_states("PLA", "8C8C89"));
    c5.clear(1);
    REQUIRE(c5.reads_unset(1));

    static_cast<AmsBackend&>(c5.tc()).lane_emptied(1, /*keep_identity=*/false);
    C5::settle();

    // The head going on stating the pair it was cleared over is still no choice.
    c5.feed(head2_states("PLA", "8C8C89"));
    c5.tc().refresh_lane_records();
    C5::settle();
    CHECK(c5.reads_unset(1));
    CHECK(c5.record("T1")["helix_cleared_over"] ==
          json{{"filament_type", "PLA"}, {"color", "#8C8C89"}});
}

TEST_CASE("a blank edit of a head with a linked spool is no Clear",
          "[toolchanger][zmod][clear][lane_data]") {
    C5 c5;
    c5.feed(head2_states("PLA", "8C8C89"));

    SlotInfo blank = c5.tc().get_slot_info(1);
    blank.material.clear();
    blank.color_rgb = kAmsDefaultSlotColor;
    blank.spoolman_id = 42;
    c5.commit(1, blank);
    c5.tc().refresh_lane_records();
    C5::settle();

    CHECK_FALSE(c5.record("T1").contains("helix_cleared_over"));
}
