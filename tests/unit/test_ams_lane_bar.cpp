// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_lane_bar.h"
#include "ui_panel_ams_overview.h"

#include "../helix_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/backend_user_edit.h"
#include "../ui_test_utils.h"
#include "ams_backend_afc.h"
#include "ams_backend_mock.h"
#include "ams_backend_multiace.h"
#include "ams_lane_state.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/static_subject_registry.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"
#include "multiace_status.h"
#include "test_helpers/afc_test_fixtures.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/happy_hare_test_fixtures.h"
#include "theme_manager.h"

#include <cstdlib>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {
lv_obj_t* make_bar(lv_obj_t* parent, int slot_index) {
    const std::string idx = std::to_string(slot_index);
    const char* attrs[] = {"slot_index", idx.c_str(), nullptr};
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "ams_lane_bar", attrs));
}
bool visible(lv_obj_t* root, const char* name) {
    lv_obj_t* o = lv_obj_find_by_name(root, name);
    REQUIRE(o != nullptr);
    return !lv_obj_is_hidden(o);
}
} // namespace

TEST_CASE_METHOD(XMLTestFixture, "ams_lane_bar: decorations do not alter the base state",
                 "[ams][lane_bar]") {
    // Active and error are laid OVER a base state, not alternatives to it.
    // A blocked lane still has filament; an active lane is still Present.
    ui_ams_lane_bar_register();
    AmsState::instance().init_subjects(true);
    lv_subject_set_int(AmsState::instance().get_slot_lane_state_subject(0),
                       static_cast<int>(helix::ui::LaneState::Present));
    lv_subject_set_int(AmsState::instance().get_slot_fill_subject(0), 60);

    lv_obj_t* bar = make_bar(test_screen(), 0);
    REQUIRE(bar != nullptr);
    process_lvgl(20);
    REQUIRE(visible(bar, "bar_fill"));

    // Going active must not hide or dim the fill.
    lv_subject_set_int(AmsState::instance().get_slot_active_loaded_subject(0), 1);
    process_lvgl(20);
    CHECK(visible(bar, "bar_fill"));
    CHECK(lv_obj_get_style_opa(bar, LV_PART_MAIN) == LV_OPA_COVER);
    // ...and it does add its own mark.
    CHECK(lv_obj_get_style_border_width(lv_obj_find_by_name(bar, "bar_bg"), LV_PART_MAIN) == 2);

    lv_obj_delete(bar);
}

TEST_CASE_METHOD(XMLTestFixture, "ams_lane_bar: has_error drives the status line",
                 "[ams][lane_bar]") {
    ui_ams_lane_bar_register();
    AmsState::instance().init_subjects(true);
    lv_subject_set_int(AmsState::instance().get_slot_lane_state_subject(0),
                       static_cast<int>(helix::ui::LaneState::Present));
    lv_subject_set_int(AmsState::instance().get_slot_error_severity_subject(0), SlotError::ERROR);

    lv_obj_t* bar = make_bar(test_screen(), 0);
    REQUIRE(bar != nullptr);
    process_lvgl(20);

    // No error yet: hidden, regardless of severity being set.
    CHECK_FALSE(visible(bar, "status_line"));

    // has_error flips it visible with the severity color.
    lv_subject_set_int(AmsState::instance().get_slot_has_error_subject(0), 1);
    process_lvgl(20);
    CHECK(visible(bar, "status_line"));
    lv_obj_t* line = lv_obj_find_by_name(bar, "status_line");
    REQUIRE(line != nullptr);
    CHECK(lv_color_eq(lv_obj_get_style_bg_color(line, LV_PART_MAIN),
                      theme_manager_get_color("danger")));

    // And back off again.
    lv_subject_set_int(AmsState::instance().get_slot_has_error_subject(0), 0);
    process_lvgl(20);
    CHECK_FALSE(visible(bar, "status_line"));
    lv_obj_delete(bar);
}

TEST_CASE_METHOD(XMLTestFixture, "ams_lane_bar: create_range binds each bar to its own slot",
                 "[ams][lane_bar]") {
    // The measured-layout consumers (overview mini bars, mini-status bar mode)
    // create their bars through this helper. The assertion that matters is the
    // INDEX MATH: three bars for slots 4..6 must each render the state of
    // their own subject, not a neighbour's.
    ui_ams_lane_bar_register();
    AmsState::instance().init_subjects(true);
    auto set_state = [](int slot, helix::ui::LaneState st) {
        lv_subject_set_int(AmsState::instance().get_slot_lane_state_subject(slot),
                           static_cast<int>(st));
    };
    set_state(4, helix::ui::LaneState::Empty);
    set_state(5, helix::ui::LaneState::Present);
    lv_subject_set_int(AmsState::instance().get_slot_fill_subject(5), 60);
    set_state(6, helix::ui::LaneState::Ghosted);

    lv_obj_t* row = lv_obj_create(test_screen());
    helix::ui::ams_lane_bar_create_range(row, 4, 3, 12, 40);
    process_lvgl(20);

    lv_obj_t* bar0 = lv_obj_get_child(row, 0);
    lv_obj_t* bar1 = lv_obj_get_child(row, 1);
    lv_obj_t* bar2 = lv_obj_get_child(row, 2);
    REQUIRE(bar0 != nullptr);
    REQUIRE(bar1 != nullptr);
    REQUIRE(bar2 != nullptr);
    CHECK(lv_obj_get_child_count(row) == 3);

    CHECK_FALSE(visible(bar0, "bar_fill")); // slot 4: Empty
    CHECK(visible(bar1, "bar_fill"));       // slot 5: Present
    CHECK(lv_obj_get_style_opa(bar1, LV_PART_MAIN) == LV_OPA_COVER);
    CHECK(visible(bar2, "bar_fill")); // slot 6: Ghosted keeps its fill
    CHECK(lv_obj_get_style_opa(bar2, LV_PART_MAIN) < LV_OPA_COVER);

    // Repaint reaches the bars through the subjects, no rebuild needed.
    set_state(5, helix::ui::LaneState::Empty);
    process_lvgl(20);
    CHECK_FALSE(visible(bar1, "bar_fill"));
    lv_obj_delete(row);
}

// A unit card's bars bind global slot indices. AFC going from 4+4 lanes to
// 6+4 keeps the second unit's count at 4 but moves its start from 4 to 6,
// and bars left bound to 4..7 would paint the first unit's lanes.
TEST_CASE("lane_bars_stale: a shifted unit start rebuilds even at the same count",
          "[ams][lane_bar]") {
    using helix::ui::lane_bars_stale;
    const helix::ui::LaneBarsGeometry built{4, 4, 20, 0};
    CHECK_FALSE(lane_bars_stale(built, {4, 4, 20, 0}));
    CHECK(lane_bars_stale(built, {6, 4, 20, 0}));
    CHECK(lane_bars_stale(built, {4, 6, 20, 0}));
    CHECK(lane_bars_stale(built, {4, 4, 24, 0}));
    // A lane whose spool moved upstream (a fed head) stops drawing a box, so
    // the mask is a geometry input like any other.
    CHECK(lane_bars_stale(built, {4, 4, 20, 0b0010}));
    CHECK_FALSE(lane_bars_stale({4, 4, 20, 0b0010}, {4, 4, 20, 0b0010}));
}

TEST_CASE_METHOD(XMLTestFixture, "ams_lane_bar: create_range skips masked lanes",
                 "[ams][lane_bar]") {
    ui_ams_lane_bar_register();
    AmsState::instance().init_subjects(true);

    // Lanes 1 and 2 draw no box: their spools live upstream.
    lv_obj_t* row = lv_obj_create(test_screen());
    helix::ui::ams_lane_bar_create_range(row, 0, 4, 12, 40, 0b0110);
    process_lvgl(20);

    REQUIRE(lv_obj_get_child_count(row) == 2);
    CHECK(helix::ui::ams_lane_bar_slot_index(lv_obj_get_child(row, 0)) == 0);
    CHECK(helix::ui::ams_lane_bar_slot_index(lv_obj_get_child(row, 1)) == 3);
    lv_obj_delete(row);
}

TEST_CASE_METHOD(XMLTestFixture,
                 "ams_lane_bar: a printer switch's cleanup leaves no observer on a live subject",
                 "[ams][lane_bar]") {
    ui_ams_lane_bar_register();
    AmsState::instance().init_subjects(true);
    lv_subject_t* lane_state = AmsState::instance().get_slot_lane_state_subject(0);
    lv_subject_t* fill = AmsState::instance().get_slot_fill_subject(0);
    const uint32_t lane_before = lv_ll_get_len(&lane_state->subs_ll);
    const uint32_t fill_before = lv_ll_get_len(&fill->subs_ll);

    lv_obj_t* bar = make_bar(test_screen(), 0);
    REQUIRE(bar != nullptr);
    process_lvgl(20);
    REQUIRE(lv_ll_get_len(&lane_state->subs_ll) > lane_before);
    REQUIRE(lv_ll_get_len(&fill->subs_ll) > fill_before);

    // AmsState's subjects outlive this cleanup here, as they do when the switch
    // runs it ahead of AmsState's own teardown.
    REQUIRE(StaticSubjectRegistry::instance().deinit_one(
        "AmsLaneBarWidgets", StaticSubjectRegistry::Scope::PrinterSwitch));
    CHECK(lv_ll_get_len(&lane_state->subs_ll) == lane_before);
    CHECK(lv_ll_get_len(&fill->subs_ll) == fill_before);
    lv_obj_delete(bar);
}

// The AMS lane classifier, and the lane_state subject on the single-slot update path.
//
// Three base states. Loaded-ness and error-ness are NOT here — they ride their
// own subjects and are applied by the chrome, because a blocked lane still has
// filament and an active lane is still Present.

using helix::AmsBackendMock;
using helix::AmsState;
using helix::SlotInfo;
using helix::SlotStatus;
using helix::ui::kAssumedFillLevel;
using helix::ui::lane_fill_level;
using helix::ui::lane_has_identity;
using helix::ui::LaneState;

TEST_CASE("Any one identity field retains the lane", "[ams][lane_state]") {
    struct Row {
        const char* name;
        SlotInfo slot;
        bool identity;
    };
    auto with = [](auto set) {
        SlotInfo s;
        set(s);
        return s;
    };
    const Row rows[] = {
        {"nothing set", SlotInfo{}, false},
        {"spoolman id", with([](SlotInfo& s) { s.spoolman_id = 7; }), true},
        {"registry spool", with([](SlotInfo& s) { s.local_spool_id = 7; }), true},
        {"material", with([](SlotInfo& s) { s.material = "PLA"; }), true},
        {"brand", with([](SlotInfo& s) { s.brand = "Polymaker"; }), true},
        {"spool name", with([](SlotInfo& s) { s.spool_name = "Galaxy Black #3"; }), true},
        {"spoolman id zero", with([](SlotInfo& s) { s.spoolman_id = 0; }), false},
        {"spoolman id negative", with([](SlotInfo& s) { s.spoolman_id = -1; }), false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(lane_has_identity(row.slot) == row.identity);
    }
}

TEST_CASE("Fill level: tracked ratio, else the assumed constant", "[ams][lane_state][fill]") {
    struct Row {
        const char* name;
        SlotStatus status;
        const char* material;
        float total;
        float remaining;
        float fill;
    };
    const Row rows[] = {
        {"tracked", SlotStatus::AVAILABLE, "", 1000.0f, 250.0f, 0.25f},
        {"present, no weights", SlotStatus::AVAILABLE, "PETG", 0.0f, 0.0f, kAssumedFillLevel},
        // The whole cell is ghosted, so the last known fill stays (#1071).
        {"ghosted", SlotStatus::EMPTY, "PETG", 1000.0f, 600.0f, 0.6f},
        {"ghosted, no weights", SlotStatus::EMPTY, "PETG", 0.0f, 0.0f, kAssumedFillLevel},
        {"unassigned empty", SlotStatus::EMPTY, "", 0.0f, 0.0f, 0.0f},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        SlotInfo s;
        s.status = row.status;
        s.material = row.material;
        if (row.total > 0) {
            s.total_weight_g = row.total;
            s.remaining_weight_g = row.remaining;
        }
        CHECK(lane_fill_level(s) == Catch::Approx(row.fill));
    }
}

TEST_CASE_METHOD(XMLTestFixture, "lane_state follows the single-slot update path",
                 "[ams][lane_state][subject]") {
    // update_slot() is the fast path a SLOT_CHANGED event takes, with no full sync behind it.
    auto owned = std::make_unique<AmsBackendMock>(4);
    owned->set_operation_delay(0);
    auto* mock = owned.get();
    AmsState::instance().set_backend(std::move(owned));

    {
        SlotInfo i0 = mock->get_slot_info(0);
        i0.material = "PLA";
        REQUIRE(helix::test::apply_edit(*mock, 0, i0).success());
        mock->force_slot_status(0, SlotStatus::AVAILABLE);
    }

    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();
    // Drain the sync apply_edit() queued, so only update_slot() writes below.
    process_lvgl(20);

    lv_subject_t* lane = AmsState::instance().get_slot_lane_state_subject(0);
    REQUIRE(lane != nullptr);
    REQUIRE(static_cast<helix::ui::LaneState>(lv_subject_get_int(lane)) ==
            helix::ui::LaneState::Present);

    // Eject, keeping the identity. force_slot_status() emits no event.
    mock->force_slot_status(0, SlotStatus::EMPTY);
    AmsState::instance().update_slot(0);

    CHECK(static_cast<helix::ui::LaneState>(lv_subject_get_int(lane)) ==
          helix::ui::LaneState::Ghosted);
    CHECK(lv_subject_get_int(AmsState::instance().get_slot_status_subject(0)) ==
          static_cast<int>(SlotStatus::EMPTY));

    AmsState::instance().clear_backends();
}

TEST_CASE("AFC single-unit: the hub sensor sets the unit's flag and the OUTPUT segment",
          "[ams][hub_sensor][afc]") {
    helix::AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_discovered_lanes({"lane1", "lane2", "lane3", "lane4"}, {"Turtle_1"});
    helper.setup_multi_unit({{"Turtle_1", {"lane1", "lane2", "lane3", "lane4"}}});

    helper.feed_afc_hub("Turtle_1", {{"state", true}});
    const auto& info = helper.get_system_info_mutable();
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].has_hub_sensor);
    CHECK(info.units[0].hub_sensor_triggered);
    CHECK(helper.test_compute_filament_segment() == helix::PathSegment::OUTPUT);

    helper.feed_afc_hub("Turtle_1", {{"state", false}});
    CHECK_FALSE(helper.get_system_info_mutable().units[0].hub_sensor_triggered);
}

TEST_CASE("AFC multi-unit: each hub reaches its own unit and any hub gives OUTPUT",
          "[ams][hub_sensor][afc]") {
    helix::AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(8);
    helper.set_discovered_lanes(
        {"lane1", "lane2", "lane3", "lane4", "lane5", "lane6", "lane7", "lane8"},
        {"Turtle_1", "Turtle_2"});
    // A state known before the reorganize reaches the unit it names.
    helper.set_hub_sensor("Turtle_1", true);
    helper.set_hub_sensor("Turtle_2", false);
    helper.setup_multi_unit({{"Turtle_1", {"lane1", "lane2", "lane3", "lane4"}},
                             {"Turtle_2", {"lane5", "lane6", "lane7", "lane8"}}});

    auto check_units = [&](bool first, bool second) {
        const auto& info = helper.get_system_info_mutable();
        REQUIRE(info.units.size() == 2);
        CHECK(info.units[0].name == "Turtle_1");
        CHECK(info.units[1].name == "Turtle_2");
        CHECK(info.units[0].has_hub_sensor);
        CHECK(info.units[1].has_hub_sensor);
        CHECK(info.units[0].hub_sensor_triggered == first);
        CHECK(info.units[1].hub_sensor_triggered == second);
    };
    check_units(true, false);

    helper.feed_afc_hub("Turtle_1", {{"state", false}});
    helper.feed_afc_hub("Turtle_2", {{"state", true}});
    check_units(false, true);
    CHECK(helper.test_compute_filament_segment() == helix::PathSegment::OUTPUT);

    helper.feed_afc_hub("Turtle_2", {{"state", false}});
    check_units(false, false);
    CHECK(helper.test_compute_filament_segment() == helix::PathSegment::NONE);
}

// Units of the given sizes, slots numbered across them.
static helix::AmsSystemInfo make_multi_unit_info(const std::vector<int>& slots_per_unit) {
    helix::AmsSystemInfo info;
    int global_offset = 0;
    for (int size : slots_per_unit) {
        helix::AmsUnit unit;
        unit.unit_index = static_cast<int>(info.units.size());
        unit.name = "Box Turtle " + std::to_string(unit.unit_index + 1);
        unit.slot_count = size;
        unit.first_slot_global_index = global_offset;
        for (int s = 0; s < size; ++s) {
            helix::SlotInfo slot;
            slot.slot_index = s;
            slot.global_index = global_offset + s;
            unit.slots.push_back(slot);
        }
        info.units.push_back(unit);
        global_offset += size;
    }
    info.total_slots = global_offset;
    return info;
}

TEST_CASE("AmsSystemInfo finds units and slots at every unit boundary", "[ams][multi-unit]") {
    const helix::AmsSystemInfo empty;
    CHECK_FALSE(empty.is_multi_unit());
    CHECK(empty.unit_count() == 0);
    CHECK_FALSE(make_multi_unit_info({4}).is_multi_unit());

    auto info = make_multi_unit_info({4, 6});
    CHECK(info.is_multi_unit());
    CHECK(info.unit_count() == 2);

    for (auto [slot, unit] : {std::pair{0, 0}, {3, 0}, {4, 1}, {9, 1}}) {
        CAPTURE(slot);
        const auto* found = info.get_unit_for_slot(slot);
        REQUIRE(found != nullptr);
        CHECK(found->unit_index == unit);
        info.current_slot = slot;
        CHECK(info.get_active_unit_index() == unit);
    }
    for (int slot : {-1, 10}) {
        CAPTURE(slot);
        CHECK(info.get_unit_for_slot(slot) == nullptr);
        CHECK(info.get_slot_global(slot) == nullptr);
        info.current_slot = slot;
        CHECK(info.get_active_unit_index() == -1);
    }

    REQUIRE(info.get_unit(1) != nullptr);
    CHECK(info.get_unit(1)->name == "Box Turtle 2");
    CHECK(info.get_unit(-1) == nullptr);
    CHECK(info.get_unit(2) == nullptr);

    REQUIRE(info.get_slot_global(9) != nullptr);
    CHECK(info.get_slot_global(9)->slot_index == 5);
    CHECK(info.get_slot_global(9)->global_index == 9);
}

TEST_CASE("AFC builds one AmsUnit per reported unit", "[ams][multi-unit][afc]") {
    struct Row {
        const char* name;
        bool units_array; // false: lanes only, no AFC.units
        std::vector<int> sizes;
        std::vector<int> firsts;
        int total;
    };
    const Row rows[] = {
        {"no units array", false, {4}, {0}, 4},          {"one unit", true, {4}, {0}, 4},
        {"two equal units", true, {4, 4}, {0, 4}, 8},    {"4 + 6", true, {4, 6}, {0, 4}, 10},
        {"three units", true, {4, 4, 4}, {0, 4, 8}, 12},
    };

    for (const auto& row : rows) {
        INFO(row.name);
        helix::AmsBackendAfcTestHelper helper;
        if (row.units_array) {
            std::vector<std::string> lanes;
            std::vector<std::string> hubs;
            nlohmann::json units = nlohmann::json::array();
            for (int size : row.sizes) {
                hubs.push_back("Turtle_" + std::to_string(hubs.size() + 1));
                std::vector<std::string> own;
                for (int i = 0; i < size; ++i) {
                    own.push_back("lane" + std::to_string(lanes.size() + 1));
                    lanes.push_back(own.back());
                }
                units.push_back({{"name", hubs.back()}, {"lanes", own}});
            }
            helper.set_discovered_lanes(lanes, hubs);
            helper.feed_afc_state({{"units", units}});
        } else {
            helper.initialize_test_lanes(row.total);
        }

        const auto info = helper.get_system_info();
        REQUIRE(info.units.size() == row.sizes.size());
        CHECK(info.total_slots == row.total);
        CHECK(info.is_multi_unit() == (row.sizes.size() > 1));
        for (size_t u = 0; u < row.sizes.size(); ++u) {
            const auto& unit = info.units[u];
            CHECK(unit.unit_index == static_cast<int>(u));
            CHECK(unit.slot_count == row.sizes[u]);
            CHECK(unit.first_slot_global_index == row.firsts[u]);
            if (row.units_array) {
                CHECK(unit.name.find("Turtle_" + std::to_string(u + 1)) != std::string::npos);
            }
            for (int local = 0; local < row.sizes[u]; ++local) {
                const auto* slot = info.get_slot_global(row.firsts[u] + local);
                REQUIRE(slot != nullptr);
                CHECK(slot->global_index == row.firsts[u] + local);
                CHECK(slot->slot_index == local);
            }
        }
    }
}

// The multiACE mock hardware (HELIX_MOCK_AMS=multiace) has to emit a frame the real backend
// reads, or a --test run of the multiACE UI means nothing.

using json = nlohmann::json;

namespace {

/// HELIX_MOCK_AMS=multiace (plus the MULTIACE_* knobs), restored on teardown.
class MultiaceMockEnv : public HelixTestFixture {
  public:
    MultiaceMockEnv(const char* mode = nullptr, const char* units = nullptr,
                    const char* kinds = nullptr, const char* feeder_heads = nullptr) {
        set("HELIX_MOCK_AMS", "multiace", ams_);
        set("HELIX_MOCK_MULTIACE_MODE", mode, mode_);
        set("HELIX_MOCK_MULTIACE_UNITS", units, units_);
        set("HELIX_MOCK_MULTIACE_KINDS", kinds, kinds_);
        set("HELIX_MOCK_MULTIACE_FEEDER_HEADS", feeder_heads, feeder_heads_);
    }
    ~MultiaceMockEnv() override {
        restore("HELIX_MOCK_AMS", ams_);
        restore("HELIX_MOCK_MULTIACE_MODE", mode_);
        restore("HELIX_MOCK_MULTIACE_UNITS", units_);
        restore("HELIX_MOCK_MULTIACE_KINDS", kinds_);
        restore("HELIX_MOCK_MULTIACE_FEEDER_HEADS", feeder_heads_);
    }

  private:
    struct EnvValue {
        bool present = false;
        std::string value;
    };
    void set(const char* name, const char* value, EnvValue& prev) {
        if (const char* old = std::getenv(name)) {
            prev = {true, old};
        }
        if (value) {
            setenv(name, value, 1);
        } else {
            unsetenv(name);
        }
    }
    void restore(const char* name, const EnvValue& prev) {
        if (prev.present) {
            setenv(name, prev.value.c_str(), 1);
        } else {
            unsetenv(name);
        }
    }
    EnvValue ams_, mode_, units_, kinds_, feeder_heads_;
};

struct MultiaceMixedKindsEnv : MultiaceMockEnv {
    MultiaceMixedKindsEnv() : MultiaceMockEnv("multi", "4", "ace2k,v1,v2,cfs", "1,4") {}
};
} // namespace

TEST_CASE_METHOD(MultiaceMixedKindsEnv, "mock multiace serves each unit kind and feeder head",
                 "[multiace][mock]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::SNAPMAKER_U1);
    helix::test::StartedBackend<AmsBackendMultiAce> backend;
    backend.fire_status(json{{"ace", client.impl().multiace_status_json()}});
    const AmsSystemInfo info = backend.get_system_info();

    REQUIRE(info.units.size() == 5);
    CHECK(info.units[1].model == "ACE 2 Pro (ace2k)");
    CHECK(info.units[2].model == "ACE Pro");
    CHECK(info.units[3].model == "ACE 2 Pro");
    CHECK(info.units[4].model == "Creality CFS Nano");
    CHECK(info.units[4].name == "MMU 4");

    // Multi mode switches a head to its side feeder with head_manual; the
    // resting route goes to the first head still fed by the units.
    using helix::ui::LaneNoun;
    CHECK(backend.lane_noun_for(0) == LaneNoun::Feeder);
    CHECK(backend.lane_noun_for(1) == LaneNoun::Toolhead);
    CHECK(backend.lane_noun_for(3) == LaneNoun::Feeder);
    CHECK(backend.upstream_slot(1) == std::optional<int>{multiace::bay_global(0, 1)});
}
