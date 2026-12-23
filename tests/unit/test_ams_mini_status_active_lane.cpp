// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_mini_status_active_lane.cpp
 * @brief The mini-status strip's lanes: the active one comes from per-slot authority, an ejected
 * one reads as assigned, and an absent unit's bays draw nothing
 */

#include "ui_ams_mini_status.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/cfs_test_access.h"
#include "../ui_test_utils.h"
#include "ams_backend_cfs.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "test_helpers/backend_harness.h"
#include "theme_manager.h"
#include "ui/ams_drawing_utils.h"

#include <array>
#include <memory>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::AmsBackendMock;
using helix::AmsState;
using helix::AmsSystemInfo;
using helix::SlotInfo;
using helix::SlotStatus;

namespace {

/**
 * @brief Mock whose aggregate load state, per-slot authority, and per-slot
 *        status are all settable.
 *
 * Three things need patching that AmsBackendMock does not expose:
 *
 *  - The aggregate pair (current_slot / filament_loaded), so an idle unload can
 *    be staged without driving the mock's timed unload simulation.
 *  - has_per_slot_loaded_authority(), to exercise the AFC/CFS rule.
 *  - Per-slot SlotStatus. AmsBackendMock::apply_user_edit() deliberately copies
 *    only the filament fields (color, material, brand, weights, Spoolman ids) —
 *    status is firmware-derived there, so writing it through apply_user_edit() is
 *    silently dropped.
 *
 * Both read paths are patched, because they are genuinely different call sites:
 * AmsState::sync_from_backend() reads slots out of get_system_info(), while the
 * mini-status widget and slot_is_actively_loaded()'s per-slot rule both call
 * get_slot_info(). Patching one and not the other would let the test's own
 * fixture disagree with itself.
 */
class ActiveLaneMock : public AmsBackendMock {
  public:
    static constexpr int kMaxSlots = 16;

    explicit ActiveLaneMock(int slot_count) : AmsBackendMock(slot_count) {}

    bool per_slot_authority = false;
    bool aggregate_loaded = true;
    int current = 0;

    /// Force a lane's status (the field apply_user_edit() drops).
    void set_status(int slot_index, SlotStatus status) {
        if (slot_index >= 0 && slot_index < kMaxSlots) {
            status_override_[slot_index] = status;
        }
    }

    [[nodiscard]] BackendTraits traits() const override {
        BackendTraits t = AmsBackendMock::traits();
        t.has_per_slot_loaded_authority = per_slot_authority;
        return t;
    }
    [[nodiscard]] bool is_filament_loaded() const override {
        return aggregate_loaded;
    }
    [[nodiscard]] int get_current_slot() const override {
        return current;
    }
    [[nodiscard]] SlotInfo get_slot_info(int slot_index) const override {
        SlotInfo slot = AmsBackendMock::get_slot_info(slot_index);
        apply_status_override(slot_index, slot);
        return slot;
    }
    [[nodiscard]] AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        info.current_slot = current;
        info.filament_loaded = aggregate_loaded;
        for (auto& unit : info.units) {
            for (int s = 0; s < static_cast<int>(unit.slots.size()); ++s) {
                apply_status_override(unit.first_slot_global_index + s, unit.slots[s]);
            }
        }
        return info;
    }

  private:
    void apply_status_override(int slot_index, SlotInfo& slot) const {
        if (slot_index >= 0 && slot_index < kMaxSlots && status_override_[slot_index]) {
            slot.status = *status_override_[slot_index];
        }
    }

    std::array<std::optional<SlotStatus>, kMaxSlots> status_override_{};
};

ActiveLaneMock* install_mock(int slot_count) {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto mock = std::make_unique<ActiveLaneMock>(slot_count);
    auto* raw = mock.get();
    ams.set_backend(std::move(mock));
    return raw;
}

void teardown_ams() {
    auto& ams = AmsState::instance();
    ams.clear_backends();
    ams.deinit_subjects();
}

/**
 * @brief Give a lane a known identity and status.
 *
 * Filament fields go through the backend's own apply_user_edit(); status goes
 * through the mock's override, since apply_user_edit() drops it.
 */
void set_slot(ActiveLaneMock* mock, int index, SlotStatus status, const char* material,
              float total_g = 1000.0f, float remaining_g = 500.0f) {
    SlotInfo s = mock->get_slot_info(index);
    s.material = material;
    s.brand.clear();
    s.spool_name.clear();
    s.spoolman_id = 0;
    s.total_weight_g = total_g;
    s.remaining_weight_g = remaining_g;
    helix::test::apply_edit(*mock, index, s);
    mock->set_status(index, status);
}

bool badge_is_active(lv_obj_t* widget, int lane) {
    lv_obj_t* badge = UITest::find_by_name(widget, ("spool_badge_" + std::to_string(lane)).c_str());
    REQUIRE(badge != nullptr);
    return lv_color_eq(lv_obj_get_style_bg_color(badge, LV_PART_MAIN),
                       theme_manager_get_color("success"));
}

} // namespace

// An idle unload leaves current_slot on the lane last used, and an AFC or CFS per-slot parse can
// disagree with it (#1194). The strip follows the per-slot answer, as the AMS panel does.
TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini: the lane highlight follows the per-slot answer",
                 "[ams][mini_status]") {
    auto* mock = install_mock(2);
    set_slot(mock, 0, SlotStatus::LOADED, "PETG");
    set_slot(mock, 1, SlotStatus::AVAILABLE, "ABS");

    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    ui_ams_mini_status_set_width(w, 260); // spool mode
    helix::ui::UpdateQueue::instance().drain();
    auto sync = [] {
        AmsState::instance().sync_from_backend();
        helix::ui::UpdateQueue::instance().drain();
    };
    sync();
    REQUIRE(badge_is_active(w, 0));
    REQUIRE_FALSE(badge_is_active(w, 1));

    // Idle unload: filament leaves the toolhead, current_slot is not reset.
    mock->aggregate_loaded = false;
    set_slot(mock, 0, SlotStatus::AVAILABLE, "PETG");
    sync();
    REQUIRE(lv_subject_get_int(AmsState::instance().get_current_slot_subject()) == 0);
    CHECK_FALSE(badge_is_active(w, 0));
    CHECK_FALSE(badge_is_active(w, 1));

    // Lane 1 is seated by the per-slot parse while current_slot still says 0.
    mock->per_slot_authority = true;
    mock->aggregate_loaded = true;
    set_slot(mock, 1, SlotStatus::LOADED, "ABS");
    sync();
    REQUIRE(lv_subject_get_int(AmsState::instance().get_current_slot_subject()) == 0);
    REQUIRE(lv_subject_get_int(AmsState::instance().get_slot_active_loaded_subject(1)) == 1);
    CHECK_FALSE(badge_is_active(w, 0));
    CHECK(badge_is_active(w, 1));

    lv_obj_delete(w);
    teardown_ams();
}

// #1071/#1065: an eject keeps the lane's identity, so the lane must read
// "assigned, not present" — retained material, ghosted — not "empty and unknown".
TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams_mini: assigned-but-ejected lane ghosts, unassigned reads Empty",
                 "[ams][mini_status]") {
    auto* mock = install_mock(2);
    mock->current = -1;
    mock->aggregate_loaded = false;
    set_slot(mock, 0, SlotStatus::EMPTY, "PETG", 1000.0f, 0.0f); // ejected, identity retained
    set_slot(mock, 1, SlotStatus::EMPTY, "", 0.0f, 0.0f);        // never assigned

    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    ui_ams_mini_status_set_width(w, 260);
    helix::ui::UpdateQueue::instance().drain();

    AmsState::instance().sync_from_backend();
    helix::ui::UpdateQueue::instance().drain();

    lv_obj_t* mat0 = UITest::find_by_name(w, "spool_material_0");
    lv_obj_t* mat1 = UITest::find_by_name(w, "spool_material_1");
    REQUIRE(mat0 != nullptr);
    REQUIRE(mat1 != nullptr);

    // Assigned lane: material kept, and dimmed in lockstep with the spool visual.
    CHECK(std::string(lv_label_get_text(mat0)) == "PETG");
    CHECK(lv_obj_get_style_text_opa(mat0, LV_PART_MAIN) == ams_draw::kGhostOpa);
    // The percent line dims with it, so the lane's text reads as one group.
    lv_obj_t* pct0 = UITest::find_by_name(w, "spool_pct_0");
    REQUIRE(pct0 != nullptr);
    CHECK(lv_obj_get_style_text_opa(pct0, LV_PART_MAIN) == ams_draw::kGhostOpa);

    // Unassigned lane: names its purpose, at full strength (nothing to ghost).
    CHECK(std::string(lv_label_get_text(mat1)) == std::string(lv_tr("Empty")));
    CHECK(lv_obj_get_style_text_opa(mat1, LV_PART_MAIN) == LV_OPA_COVER);
    lv_obj_t* pct1 = UITest::find_by_name(w, "spool_pct_1");
    REQUIRE(pct1 != nullptr);
    CHECK(lv_obj_get_style_text_opa(pct1, LV_PART_MAIN) == LV_OPA_COVER);

    lv_obj_delete(w);
    teardown_ams();
}

// A box held at its address while off the bus draws no spool cells: the strip
// shows the bays that exist, as the unit card says Not connected (#1464).
TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini: an absent unit's bays draw no cells",
                 "[ams][mini_status][1464]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto owned = std::make_unique<helix::test::WiredBackend<helix::printer::AmsBackendCfs>>();
    auto* cfs = owned.get();
    ams.set_backend(std::move(owned));
    REQUIRE(cfs->start().success());

    nlohmann::json box = {{"state", "connect"}, {"filament", 0}, {"map", nlohmann::json::object()}};
    for (const char* unit : {"T1", "T3"}) {
        box[unit] = {{"state", "connect"},
                     {"filament", "None"},
                     {"vender", {"none", "none", "none", "none"}},
                     {"remain_len", {"-1", "-1", "-1", "-1"}},
                     {"color_value", {"-1", "-1", "-1", "-1"}},
                     {"material_type", {"-1", "-1", "-1", "-1"}}};
    }
    box["T2"] = {{"state", "None"}};
    cfs->fire_status(
        nlohmann::json{{"params", nlohmann::json::array({nlohmann::json{{"box", box}}, 0})}});
    REQUIRE(cfs->get_system_info().slot_absent(5));

    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    ui_ams_mini_status_set_width(w, 600); // spool mode
    helix::ui::UpdateQueue::instance().drain();
    ams.sync_from_backend();
    helix::ui::UpdateQueue::instance().drain();

    CHECK(UITest::find_by_name(w, "spool_cell_0") != nullptr);
    CHECK(UITest::find_by_name(w, "spool_cell_8") != nullptr);
    for (int bay = 4; bay < 8; ++bay) {
        INFO("bay " << bay);
        CHECK(UITest::find_by_name(w, ("spool_cell_" + std::to_string(bay)).c_str()) == nullptr);
    }

    lv_obj_delete(w);
    teardown_ams();
}
