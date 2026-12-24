// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Tool Map editor's draft and the batch each backend sends for it.

#include "ui_ams_tool_map_overlay.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_swatch.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ad5x_ifs_test_access.h"
#include "../test_helpers/ams_backend_probes.h"
#include "../test_helpers/happy_hare_test_fixtures.h"
#include "ams_backend_ace.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_mock.h"
#include "ams_backend_qidi.h"
#include "ams_backend_snapmaker.h"
#include "ams_backend_toolchanger.h"
#include "ams_remap.h"
#include "ams_state.h"
#include "ams_tool_topology.h"
#include "ams_types.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "happy_hare_status_parse.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/happy_hare_test_access.h"
#include "tool_map_draft.h"
#include "ui/ams_drawing_utils.h"

#include <lvgl/lvgl.h>

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::printer::canonical_endless_spool_groups;
using helix::printer::endless_spool_draft_vector;
using helix::printer::EndlessSpoolConfig;
using helix::printer::EndlessSpoolEditability;
using helix::printer::EndlessSpoolGroup;
using helix::printer::ToolMapDraft;
using helix::printer::ToolMapState;
using helix::printer::ToolRemapShape;
using helix::test::HhHelper;
using Ints = std::vector<int>;

namespace {

ToolMapDraft::Rules assign_rules(EndlessSpoolEditability es = EndlessSpoolEditability::Group) {
    return {ToolRemapShape::Assign, true, es};
}

} // namespace

// ---------------------------------------------------------------------------
// The draft
// ---------------------------------------------------------------------------

TEST_CASE("Tool map draft: assign and groups, with undo and reset", "[ams][tool_map]") {
    const ToolMapState live{{0, 1, 2, 3}, {0, 1, 2, 3}};
    ToolMapDraft draft(live, 4, assign_rules());

    // Refused edits, and one that changes nothing, take no undo step.
    CHECK_FALSE(draft.assign_tool(1, 1));
    CHECK_FALSE(draft.assign_tool(4, 0));
    CHECK_FALSE(draft.assign_tool(0, 4));
    CHECK_FALSE(draft.assign_tool(-1, 0));
    CHECK_FALSE(draft.set_runout_partner(0, 0));
    CHECK_FALSE(draft.set_runout_partner(0, 4));
    CHECK_FALSE(draft.can_undo());
    CHECK_FALSE(draft.dirty());

    // Two tools may share a gate; only the aimed tool moves.
    REQUIRE(draft.assign_tool(2, 0));
    CHECK(draft.current().tool_to_slot == Ints{0, 1, 0, 3});
    CHECK(draft.dirty());
    CHECK(draft.base() == live);

    REQUIRE(draft.set_runout_partner(3, 1));
    CHECK(draft.current().endless_spool == Ints{0, 1, 2, 1});
    // Gate 3 stays where it was, now alone, named by its own index.
    REQUIRE(draft.set_runout_partner(1, 0));
    CHECK(draft.current().endless_spool == Ints{0, 0, 2, 3});

    // Splitting out a group's lowest gate renames the rest by their lowest.
    ToolMapDraft split({{0, 1, 2, 3}, {0, 0, 0, 3}}, 4, assign_rules());
    REQUIRE(split.set_runout_partner(0, -1));
    CHECK(split.current().endless_spool == Ints{0, 1, 1, 3});

    ToolMapDraft read_only(live, 4,
                           {ToolRemapShape::Assign, false, EndlessSpoolEditability::ReadOnly});
    CHECK_FALSE(read_only.assign_tool(0, 1));
    CHECK_FALSE(read_only.set_runout_partner(0, 1));
    CHECK(read_only.current() == live);

    // Reset stages the defaults, canonical, as one step.
    ToolMapDraft undone({{1, 0, 2, 3}, {0, 0, 2, 3}}, 4, assign_rules());
    const ToolMapState start = undone.current();
    REQUIRE(undone.assign_tool(3, 2));
    const ToolMapState edited = undone.current();
    REQUIRE(undone.stage({{0, 1, 2, 3}, {5, 5, 7, 7}}));
    CHECK(undone.current() == ToolMapState{{0, 1, 2, 3}, {0, 0, 2, 2}});
    REQUIRE(undone.undo());
    CHECK(undone.current() == edited);
    REQUIRE(undone.undo());
    CHECK(undone.current() == start);
    CHECK_FALSE(undone.undo());
    CHECK_FALSE(undone.dirty());

    // Editing back to the base is clean, though undo remains.
    REQUIRE(undone.assign_tool(3, 2));
    REQUIRE(undone.assign_tool(3, 3));
    CHECK_FALSE(undone.dirty());
    CHECK(undone.can_undo());

    // Defaults of the wrong size leave that half alone.
    REQUIRE(undone.stage({{0, 1, 2}, {0, 1, 2, 3}}));
    CHECK(undone.current().tool_to_slot == start.tool_to_slot);
    CHECK(undone.current().endless_spool == Ints{0, 1, 2, 3});
}

TEST_CASE("Tool map draft: swap shape with per-slot backups", "[ams][tool_map]") {
    ToolMapDraft draft({{0, 1, 2}, {-1, -1, -1}}, 3,
                       {ToolRemapShape::Swap, true, EndlessSpoolEditability::PerSlot});
    REQUIRE(draft.set_runout_partner(0, 2));
    CHECK(draft.current().endless_spool == Ints{2, -1, -1});
    REQUIRE(draft.set_runout_partner(0, -1));
    CHECK(draft.current().endless_spool == Ints{-1, -1, -1});
    CHECK_FALSE(draft.dirty());

    // A swap hands the lane's tool to the lane the first tool left.
    REQUIRE(draft.assign_tool(0, 2));
    CHECK(draft.current().tool_to_slot == Ints{2, 1, 0});
}

TEST_CASE("Tool map: canonical groups and the per-slot vector", "[ams][tool_map]") {
    CHECK(canonical_endless_spool_groups({3, 3, -1, 0, 0}) == Ints{0, 0, 2, 3, 3});
    CHECK(canonical_endless_spool_groups({}).empty());

    EndlessSpoolConfig config;
    config.groups.push_back(EndlessSpoolGroup{7, {1, 3}, false});
    CHECK(endless_spool_draft_vector(config, EndlessSpoolEditability::Group, 4) ==
          Ints{0, 1, 2, 1});
    CHECK(endless_spool_draft_vector(config, EndlessSpoolEditability::PerSlot, 4) ==
          Ints{-1, 3, -1, 1});
    CHECK(endless_spool_draft_vector(config, EndlessSpoolEditability::ReadOnly, 4).empty());
}

TEST_CASE("Happy Hare config int lists", "[ams][tool_map][happy_hare]") {
    using helix::happy_hare::read_config_int_list;
    const nlohmann::json array = nlohmann::json::array({2, 0, 1});
    const nlohmann::json text = "2, 0,1";
    const nlohmann::json bad = "2,x,1";
    CHECK(read_config_int_list(&array) == Ints{2, 0, 1});
    CHECK(read_config_int_list(&text) == Ints{2, 0, 1});
    CHECK(read_config_int_list(&bad).empty());
    CHECK(read_config_int_list(nullptr).empty());
}

// ---------------------------------------------------------------------------
// Happy Hare: at most one MMU_TTG_MAP and one MMU_ENDLESS_SPOOL
// ---------------------------------------------------------------------------

TEST_CASE_METHOD(HhHelper, "Happy Hare tool map batch", "[ams][tool_map][happy_hare]") {
    helper.initialize_test_gates(4);
    const ToolMapState live = helper.tool_map_state();
    REQUIRE(live == ToolMapState{{0, 1, 2, 3}, {0, 1, 2, 3}});
    REQUIRE(helper.tool_map_tools_editable());

    SECTION("tools only: one bulk MAP=") {
        REQUIRE(helper.apply_tool_map({{0, 0, 2, 3}, {0, 1, 2, 3}}).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_TTG_MAP MAP=0,0,2,3 QUIET=1"});
    }

    SECTION("groups only: one GROUPS=") {
        REQUIRE(helper.apply_tool_map({{0, 1, 2, 3}, {0, 0, 2, 2}}).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_ENDLESS_SPOOL QUIET=1 GROUPS=0,0,2,2"});
    }

    SECTION("both halves: the map, then the groups") {
        REQUIRE(helper.apply_tool_map({{3, 1, 2, 0}, {0, 1, 0, 3}}).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_TTG_MAP MAP=3,1,2,0 QUIET=1",
                                       "MMU_ENDLESS_SPOOL QUIET=1 GROUPS=0,1,0,3"});
    }

    SECTION("an unchanged map sends nothing") {
        REQUIRE(helper.apply_tool_map(live).success());
        CHECK(helper.captured_gcodes.empty());
    }

    SECTION("a gate out of range refuses the whole batch") {
        CHECK_FALSE(helper.apply_tool_map({{0, 1, 2, 9}, {0, 0, 2, 3}}).success());
        CHECK(helper.captured_gcodes.empty());
    }

    SECTION("v3 with endless spool off refuses before the map half is sent") {
        HappyHareTestAccess::machine_layout(helper).v4 = false;
        helper.feed_mmu_status({{"endless_spool_enabled", 0}});
        REQUIRE_FALSE(helper.get_system_info().endless_spool_enabled);
        CHECK_FALSE(helper.apply_tool_map({{1, 1, 2, 3}, {0, 0, 2, 3}}).success());
        CHECK(helper.captured_gcodes.empty());
    }

    SECTION("defaults come from the config, else Happy Hare's own") {
        auto identity = helper.tool_map_defaults();
        REQUIRE(identity);
        CHECK(*identity == ToolMapState{{0, 1, 2, 3}, {0, 1, 2, 3}});

        HappyHareTestAccess::config_default_ttg_map(helper) = {3, 2, 1, 0};
        HappyHareTestAccess::config_default_es_groups(helper) = {4, 4, 9, 9};
        CHECK(*helper.tool_map_defaults() == ToolMapState{{3, 2, 1, 0}, {0, 0, 2, 2}});

        HappyHareTestAccess::config_default_ttg_map(helper) = {1, 0};
        CHECK(helper.tool_map_defaults()->tool_to_slot == Ints{0, 1, 2, 3});
    }
}

TEST_CASE_METHOD(HhHelper, "Happy Hare tool map batch spans every unit",
                 "[ams][tool_map][happy_hare]") {
    helper.initialize_test_gates_multi({4, 4});
    const ToolMapState live = helper.tool_map_state();
    REQUIRE(live.endless_spool == Ints{0, 1, 2, 3, 4, 5, 6, 7});

    ToolMapState target = live;
    target.endless_spool = {0, 1, 2, 3, 4, 1, 6, 7};
    REQUIRE(helper.apply_tool_map(target).success());
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"MMU_ENDLESS_SPOOL QUIET=1 GROUPS=0,1,2,3,4,1,6,7"});
}

// ---------------------------------------------------------------------------
// AFC: SET_MAP swaps, so the batch is a swap sequence
// ---------------------------------------------------------------------------

namespace helix {

class AmsBackendAfcToolMapHelper : public AmsBackendAfc {
  public:
    AmsBackendAfcToolMapHelper() : AmsBackendAfc(nullptr, nullptr) {}

    void initialize_lanes(int count) {
        system_info_.units.clear();
        system_info_.total_slots = count;
        std::vector<std::string> names;
        AmsUnit unit;
        unit.unit_index = 0;
        unit.name = "AFC Test Unit";
        unit.slot_count = count;
        for (int i = 0; i < count; ++i) {
            names.push_back("lane" + std::to_string(i + 1));
            SlotInfo slot;
            slot.slot_index = i;
            slot.global_index = i;
            slot.status = SlotStatus::AVAILABLE;
            slot.mapped_tool = i;
            unit.slots.push_back(slot);
        }
        system_info_.units.push_back(unit);
        AfcTestAccess::slots(*this).initialize("AFC Test Unit", names);
        Ints identity;
        for (int i = 0; i < count; ++i) {
            identity.push_back(i);
        }
        AfcTestAccess::slots(*this).set_tool_map(identity);
    }

    std::vector<std::string> captured_gcodes;
    AmsError execute_gcode(const std::string& gcode) override {
        captured_gcodes.push_back(gcode);
        return AmsErrorHelper::success();
    }
};

} // namespace helix

TEST_CASE("AFC tool map batch", "[ams][tool_map][afc]") {
    helix::AmsBackendAfcToolMapHelper afc;
    afc.initialize_lanes(3);
    REQUIRE(afc.tool_remap_shape() == ToolRemapShape::Swap);
    const ToolMapState live = afc.tool_map_state();
    REQUIRE(live == ToolMapState{{0, 1, 2}, {-1, -1, -1}});

    SECTION("a two-tool swap is one SET_MAP") {
        REQUIRE(afc.apply_tool_map({{1, 0, 2}, {-1, -1, -1}}).success());
        CHECK(afc.captured_gcodes == std::vector<std::string>{"SET_MAP LANE=lane1 MAP=T1"});
        CHECK(afc.get_tool_mapping() == Ints{1, 0, 2});
    }

    SECTION("a three-tool cycle is two SET_MAPs and lands on the target") {
        REQUIRE(afc.apply_tool_map({{1, 2, 0}, {-1, -1, -1}}).success());
        CHECK(afc.captured_gcodes ==
              std::vector<std::string>{"SET_MAP LANE=lane1 MAP=T2", "SET_MAP LANE=lane2 MAP=T0"});
        CHECK(afc.get_tool_mapping() == Ints{1, 2, 0});
    }

    SECTION("runout backups: one SET_RUNOUT per changed lane") {
        REQUIRE(afc.apply_tool_map({{0, 1, 2}, {2, -1, -1}}).success());
        CHECK(afc.captured_gcodes ==
              std::vector<std::string>{"SET_RUNOUT LANE=lane1 RUNOUT=lane3"});
    }

    SECTION("a lane backing itself up is refused") {
        CHECK_FALSE(afc.apply_tool_map({{1, 0, 2}, {0, -1, -1}}).success());
        CHECK(afc.captured_gcodes.empty());
    }

    SECTION("AFC states no defaults, so Reset is not offered") {
        CHECK_FALSE(afc.tool_map_defaults().has_value());
    }
}

using namespace helix;
using helix::ui::get_ams_tool_map_overlay;

namespace {

class ToolMapOverlayFixture : public LVGLUITestFixture {
  public:
    ToolMapOverlayFixture() {
        helix::ui::destroy_static_panels();
        helix::ui::UpdateQueue::instance().drain();
        AmsState::instance().deinit_subjects();
        auto owned = std::make_unique<AmsBackendMock>(4);
        owned->set_operation_delay(0);
        REQUIRE(owned->start().success());
        backend = owned.get();
        auto& ams = AmsState::instance();
        ams.set_backend(std::move(owned));
        ams.init_subjects(true);
        ams.sync_from_backend();

        auto& overlay = get_ams_tool_map_overlay();
        overlay.init_subjects();
        overlay.show(test_screen());
        settle();
    }

    ~ToolMapOverlayFixture() override {
        while (lv_obj_t* dialog = ModalStack::instance().top_dialog()) {
            Modal::hide(dialog);
            settle();
        }
        NavigationManager::instance().go_back();
        settle();
        helix::ui::destroy_static_panels();
        settle();
        AmsState::instance().set_backend(nullptr);
        settle();
    }

    void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        process_lvgl(10);
    }

    static lv_obj_t* find(const std::string& name) {
        return lv_obj_find_by_name(lv_screen_active(), name.c_str());
    }

    void tap(lv_obj_t* obj) {
        REQUIRE(obj != nullptr);
        lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
        settle();
    }

    lv_obj_t* cell(int index) {
        lv_obj_t* grid = find("tool_map_grid");
        REQUIRE(grid != nullptr);
        REQUIRE(index < static_cast<int>(lv_obj_get_child_count(grid)));
        return lv_obj_get_child(grid, index);
    }

    /// Tap cell @p index, then the picker's row for gate @p gate.
    void pick(int index, int gate) {
        tap(cell(index));
        tap(find("filament_picker_row_" + std::to_string(gate)));
    }

    static bool disabled(const char* name) {
        lv_obj_t* obj = find(name);
        REQUIRE(obj != nullptr);
        return lv_obj_has_state(obj, LV_STATE_DISABLED);
    }

    AmsBackendMock* backend = nullptr;
};

} // namespace

TEST_CASE_METHOD(ToolMapOverlayFixture, "Tool Map: a picked gate waits in the draft until Apply",
                 "[ams][tool_map][tool_map_ui]") {
    REQUIRE(backend->get_tool_mapping().at(1) == 1);
    CHECK(disabled("btn_tool_map_apply"));
    CHECK(disabled("btn_tool_map_undo"));

    pick(1, 3);
    CHECK(backend->get_tool_mapping().at(1) == 1);
    CHECK_FALSE(disabled("btn_tool_map_apply"));
    CHECK_FALSE(disabled("btn_tool_map_undo"));
    lv_obj_t* ring = lv_obj_find_by_name(cell(1), "cell_changed_ring");
    REQUIRE(ring != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(ring));

    tap(find("btn_tool_map_apply"));
    CHECK(backend->get_tool_mapping().at(1) == 3);
}

TEST_CASE_METHOD(ToolMapOverlayFixture,
                 "Tool Map: Apply asks first when the printer's map moved under the draft",
                 "[ams][tool_map][tool_map_ui]") {
    pick(1, 3);
    REQUIRE(backend->set_tool_mapping(2, 0).success());

    tap(find("btn_tool_map_apply"));
    CHECK(backend->get_tool_mapping().at(1) == 1);
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);

    tap(lv_obj_find_by_name(dialog, "btn_primary"));
    CHECK(backend->get_tool_mapping().at(1) == 3);
}

TEST_CASE_METHOD(ToolMapOverlayFixture,
                 "Tool Map: a spool change closes the gate picker before the grid repaints",
                 "[ams][tool_map][tool_map_ui]") {
    tap(cell(0));
    REQUIRE(find("filament_picker_card") != nullptr);

    SlotInfo info = backend->get_slot_info(2);
    info.color_rgb ^= 0x00FFFFu;
    REQUIRE(backend->apply_user_edit(2, info).success());
    AmsState::instance().sync_from_backend();
    AmsState::instance().bump_data_revision();
    settle();

    CHECK(find("filament_picker_card") == nullptr);
}

// Which backends hand ToolState an AMS tool->slot topology. This is table ownership,
// not remap capability: the Snapmaker U1 remaps, but its tools are its extruders.

TEST_CASE("Only a table-owning backend hands ToolState a topology",
          "[ams][topology][head-identity][snapmaker][ad5x]") {
    AfcProbe afc;
    HappyHareProbe hh;
    CfsProbe cfs;
    QidiProbe qidi;
    ToolChangerProbe changer;
    SnapmakerProbe snapmaker;
    AceProbe ace;
    helix::test::StartedBackend<Ad5xIfsProbe> ad5x;
    struct Row {
        const char* name;
        helix::AmsBackend* backend;
        bool has_topology;
        std::optional<bool> tools_are_lanes;
    };
    const Row rows[] = {
        {"AFC", &afc, true, true},
        {"Happy Hare", &hh, true, {}},
        {"CFS", &cfs, true, {}},
        {"QIDI Box", &qidi, true, {}},
        {"tool changer: numbers name heads", &changer, true, false},
        {"Snapmaker", &snapmaker, false, {}},
        {"ACE: one tool, many slots", &ace, false, {}},
        {"AD5X before its tool_map arrives", &ad5x, false, {}},
        {"no backend", nullptr, false, {}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto topo = helix::build_ams_topology(row.backend);
        REQUIRE(topo.has_value() == row.has_topology);
        if (row.tools_are_lanes) {
            CHECK(topo->tools_are_lanes == *row.tools_are_lanes);
        }
    }
    CHECK(helix::printer::can_remap(snapmaker));

    ad5x.fire_status(helix::test::ad5x_identity_tool_map_frame());
    CHECK(helix::build_ams_topology(&ad5x).has_value());
}
