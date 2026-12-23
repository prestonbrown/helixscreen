// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_lane_spool.h"
#include "ui_ams_slot.h"
#include "ui_spool_canvas.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/snapmaker_test_access.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_backend_multiace.h"
#include "ams_lane_state.h"
#include "ams_state.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "lvgl/src/core/lv_obj_draw_private.h"
#include "multiace_status.h"
#include "printer_state.h"
#include "test_helpers/backend_harness.h"
#include "ui/ams_drawing_utils.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsBackend;
using helix::AmsBackendMock;
using helix::AmsState;
using helix::SlotInfo;
using helix::SlotStatus;
using namespace helix;
using json = nlohmann::json;
using MultiAceOnMock = helix::test::StartedBackend<AmsBackendMultiAce>;

namespace {

lv_obj_t* create_ams_slot(lv_obj_t* parent, int slot_index) {
    const std::string index_str = std::to_string(slot_index);
    const char* attrs[] = {"slot_index", index_str.c_str(), nullptr};
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "ams_slot", attrs));
}

helix::ui::SpoolSpin g_lane3_spin{};

void record_lane3_spin(void* /*user*/, const helix::ui::SpoolSpin& spin) {
    g_lane3_spin = spin;
}

lv_obj_t* make_present_slot(lv_obj_t* parent) {
    ui_ams_slot_register();
    AmsState::instance().init_subjects(true);
    lv_subject_set_int(AmsState::instance().get_slot_lane_state_subject(0),
                       static_cast<int>(helix::ui::LaneState::Present));
    lv_obj_t* slot = create_ams_slot(parent, 0);
    REQUIRE(slot != nullptr);
    return slot;
}

lv_obj_t* glow_of(lv_obj_t* slot) {
    lv_obj_t* glow = UITest::find_by_name(slot, "spool_glow");
    REQUIRE(glow != nullptr);
    return glow;
}

bool shown(lv_obj_t* o) {
    return !lv_obj_is_hidden(o);
}

void check_no_box(lv_obj_t* o) {
    CHECK(lv_obj_get_style_border_width(o, LV_PART_MAIN) == 0);
    CHECK(lv_obj_get_style_shadow_width(o, LV_PART_MAIN) == 0);
    CHECK(lv_obj_get_style_outline_width(o, LV_PART_MAIN) == 0);
}

json ace_fixture() {
    // Tests run from the repo root (make t and the documented direct run
    // alike), and a ccache-served object can carry a __FILE__ spelled
    // relative or from another tree, so the fixture opens cwd-relative first
    // and falls back to the __FILE__ derivation.
    std::ifstream f("tests/fixtures/multiace/head_mode_4ace.json");
    if (!f.is_open()) {
        const std::string src = __FILE__;
        f.open(src.substr(0, src.rfind("/tests/unit/")) +
               "/tests/fixtures/multiace/head_mode_4ace.json");
    }
    REQUIRE(f.is_open());
    json j;
    f >> j;
    return json{{"ace", j}};
}

std::string badge_text(lv_obj_t* slot) {
    lv_obj_t* label = lv_obj_find_by_name(slot, "slot_badge_label");
    REQUIRE(label != nullptr);
    return std::string(lv_label_get_text(label));
}

} // namespace

// Tests for the ams_slot XML widget
//
// Tests cover:
// - Widget structure (children, named parts)
// - Public API (get/set index, fill level, layout info)
// - Subject binding (material label, color updates)
// - Status badge visibility based on slot status
// - Cleanup and lifecycle (observer cleanup on delete)

/**
 * @brief Create an ams_slot widget via XML
 * @param parent Parent object (typically test_screen())
 * @param slot_index Slot index to assign (0-15)
 * @return Created widget or nullptr on failure
 */
// The widget renders fill from its per-slot subject, with no panel pushing it:
// AmsOverviewPanel's unit-detail spools never do.
TEST_CASE_METHOD(LVGLUITestFixture, "ams_slot: fill renders from subject without panel push",
                 "[ui][ams_slot][fill]") {
    ui_ams_slot_register();
    // Always register_xml=true on this shared singleton: the initialized_ guard makes
    // the first init in the process decide, so false here leaves the XML names
    // unpublished for every later case in the same shard.
    AmsState::instance().init_subjects(true);

    lv_subject_t* fill = AmsState::instance().get_slot_fill_subject(0);
    REQUIRE(fill != nullptr);
    lv_subject_set_int(fill, 50);

    lv_obj_t* slot = create_ams_slot(test_screen(), 0);
    REQUIRE(slot != nullptr);
    CHECK(ui_ams_slot_get_fill_level(slot) == Catch::Approx(0.50f));

    const struct {
        int pct;
        float level;
    } rows[] = {
        {25, 0.25f}, // a later change arrives through the observer (queue_update, #82)
        {-1, 0.25f}, // "no data" leaves the fill alone
        {150, 1.0f}, // a bad remaining/total ratio renders full, not overfilled
    };
    for (const auto& row : rows) {
        CAPTURE(row.pct);
        lv_subject_set_int(fill, row.pct);
        process_lvgl(50);
        CHECK(ui_ams_slot_get_fill_level(slot) == Catch::Approx(row.level));
    }

    lv_obj_delete(slot);
    lv_subject_set_int(fill, -1); // leave neutral for other tests
}

// #1065: the widget must render MATERIAL from its per-slot subject WITHOUT any
// panel re-reading it imperatively, as it does for fill. This makes every
// ams_slot consumer (AmsPanel, AmsOverviewPanel, AmsDetail) reactive on a
// material-only change. Without it, material repaints only as a side effect of
// a color change or a container rebuild on slots_version, so a surface without
// that path (AmsDetail), or a lane whose type changed with its color unchanged,
// keeps showing the stale material.
TEST_CASE_METHOD(LVGLUITestFixture, "ams_slot: material renders from subject without panel push",
                 "[ui][ams_slot][material][1065]") {
    ui_ams_slot_register();
    // register_xml=true for the shared-singleton reason in the fill test above.
    AmsState::instance().init_subjects(true);

    // Seed the per-slot material + lane_state subjects exactly as
    // sync_from_backend would (one sync writes both, so they agree).
    lv_subject_t* mat = AmsState::instance().get_slot_material_subject(0);
    REQUIRE(mat != nullptr);
    lv_subject_set_string(mat, "PLA");
    lv_subject_t* lane_state = AmsState::instance().get_slot_lane_state_subject(0);
    REQUIRE(lane_state != nullptr);
    lv_subject_set_int(lane_state, static_cast<int>(helix::ui::LaneState::Present));

    // Creating the widget runs setup_slot_observers, which applies the CURRENT
    // subject value synchronously; no panel pushes material.
    lv_obj_t* slot = create_ams_slot(test_screen(), 0);
    REQUIRE(slot != nullptr);
    lv_obj_t* material_label = UITest::find_by_name(slot, "material_label");
    REQUIRE(material_label != nullptr);
    CHECK(std::string(UITest::get_text(material_label)) == "PLA");

    // A material-ONLY change (color unchanged, no refresh_slots, no
    // slots_version rebuild) must repaint the label through the observer.
    lv_subject_set_string(mat, "PETG");
    process_lvgl(50);
    CHECK(std::string(UITest::get_text(material_label)) == "PETG");

    // An empty material shows the placeholder: the label asks for a material, dimmed, and
    // reads neither the old material nor nothing.
    lv_subject_set_string(mat, "");
    process_lvgl(50);
    const std::string placeholder = UITest::get_text(material_label);
    CHECK_FALSE(placeholder.empty());
    CHECK(placeholder != "PETG");
    CHECK(lv_obj_has_state(material_label, LV_STATE_USER_2));

    lv_obj_delete(slot);
}

// Find the spool visual whose color the lane widget updates. In the default 3D
// style the filament color lives on the lv_canvas the embedded ams_lane_spool
// creates (read via ui_spool_canvas_get_color), NOT on spool_container itself.
// The search is recursive because the canvas sits inside the lane_spool widget.
// Returns the canvas, or nullptr if not in 3D style.
static lv_obj_t* find_spool_canvas(lv_obj_t* spool_container) {
    if (!spool_container) {
        return nullptr;
    }
    lv_obj_t* graphic = lv_obj_find_by_name(spool_container, "spool_graphic");
    if (graphic && lv_obj_check_type(graphic, &lv_canvas_class)) {
        return graphic;
    }
    return nullptr;
}

// Status

TEST_CASE_METHOD(LVGLUITestFixture, "ams_slot: a hollow badge takes its status colors back",
                 "[ui][ams_slot][status]") {
    ui_ams_slot_register();
    AmsState::instance().init_subjects(true);
    auto mock = AmsBackend::create_mock(4);
    static_cast<AmsBackendMock*>(mock.get())->force_slot_status(0, SlotStatus::AVAILABLE);
    AmsState::instance().set_backend(std::move(mock));
    AmsState::instance().sync_from_backend();
    process_lvgl(50);

    lv_obj_t* slot = create_ams_slot(test_screen(), 0);
    REQUIRE(slot != nullptr);
    process_lvgl(50);
    lv_obj_t* badge = ui_ams_slot_get_status_badge(slot);
    lv_obj_t* number = lv_obj_find_by_name(slot, "slot_badge_label");
    REQUIRE(badge != nullptr);
    REQUIRE(number != nullptr);
    const auto fill = [&] {
        return lv_color_to_u32(lv_obj_get_style_bg_color(badge, LV_PART_MAIN));
    };
    const auto ink = [&] {
        return lv_color_to_u32(lv_obj_get_style_text_color(number, LV_PART_MAIN));
    };
    const uint32_t status_fill = fill(), status_ink = ink();

    ui_ams_slot_set_badge_marks(slot, true, false, helix::SlotError::Severity::INFO, true);
    REQUIRE(fill() != status_fill); // an available lane's fill is not the hollow one

    ui_ams_slot_set_badge_marks(slot, false, false, helix::SlotError::Severity::INFO, false);
    CHECK(fill() == status_fill);
    CHECK(ink() == status_ink);
    lv_obj_delete(slot);
}

// Cleanup

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams_slot: a printer switch's cleanup leaves no observer on a live subject",
                 "[ui][ams_slot][cleanup]") {
    ui_ams_slot_register();
    AmsState::instance().init_subjects(true);
    AmsState::instance().set_backend(AmsBackend::create_mock(4));
    AmsState::instance().sync_from_backend();
    process_lvgl(50);
    lv_subject_t* current_slot = AmsState::instance().get_current_slot_subject();
    lv_subject_t* remaining = AmsState::instance().get_slot_remaining_subject(0);
    REQUIRE(current_slot != nullptr);
    REQUIRE(remaining != nullptr);
    const uint32_t current_before = lv_ll_get_len(&current_slot->subs_ll);
    const uint32_t remaining_before = lv_ll_get_len(&remaining->subs_ll);

    lv_obj_t* slot = create_ams_slot(test_screen(), 0);
    REQUIRE(slot != nullptr);
    process_lvgl(50);
    REQUIRE(lv_ll_get_len(&current_slot->subs_ll) > current_before);
    REQUIRE(lv_ll_get_len(&remaining->subs_ll) > remaining_before);

    // AmsState's subjects outlive this cleanup here, as they do when the switch
    // runs it ahead of AmsState's own teardown.
    REQUIRE(StaticSubjectRegistry::instance().deinit_one(
        "AmsSlotWidgets", StaticSubjectRegistry::Scope::PrinterSwitch));
    CHECK(lv_ll_get_len(&current_slot->subs_ll) == current_before);
    CHECK(lv_ll_get_len(&remaining->subs_ll) == remaining_before);
    lv_obj_delete(slot);
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture, "ams_slot: multiple slots cleanup independently",
                 "[ui][ams_slot][cleanup]") {
    ui_ams_slot_register();

    auto mock = AmsBackend::create_mock(8);
    AmsState::instance().set_backend(std::move(mock));
    AmsState::instance().sync_from_backend();
    process_lvgl(50);

    lv_obj_t* slot0 = create_ams_slot(test_screen(), 0);
    lv_obj_t* slot1 = create_ams_slot(test_screen(), 1);
    REQUIRE(slot0 != nullptr);
    REQUIRE(slot1 != nullptr);
    process_lvgl(50);

    lv_obj_delete(slot0);
    slot0 = nullptr;
    process_lvgl(50);

    // Update slot 0's subject - should not crash (observer removed)
    lv_subject_t* color_subj0 = AmsState::instance().get_slot_color_subject(0);
    if (color_subj0 != nullptr) {
        lv_subject_set_int(color_subj0, 0xFF00FF);
    }
    process_lvgl(50);

    // Slot 1 should still work
    lv_obj_t* material_label1 = UITest::find_by_name(slot1, "material_label");
    REQUIRE(material_label1 != nullptr);

    // Update slot 1's subject - slot1's observer should still be active
    lv_subject_t* color_subj1 = AmsState::instance().get_slot_color_subject(1);
    if (color_subj1 != nullptr) {
        lv_subject_set_int(color_subj1, 0xFFFF00);
    }
    process_lvgl(50);

    lv_obj_delete(slot1);
}

// Refresh

// The spool of the lane the unit moves on its own turns with the chevrons, whatever AFC's
// action says: staging while idle pays out, an eject winds back, and only that lane turns.
TEST_CASE_METHOD(LVGLUITestFixture, "ams_slot: the lane the unit moves spins, idle or not",
                 "[ui][ams_slot][ace_motion]") {
    ui_ams_slot_register();
    auto& settings = DisplaySettingsManager::instance();
    const bool restore = settings.get_animations_enabled();
    settings.set_animations_enabled(true);
    AmsState& ams = AmsState::instance();
    ams.init_subjects(true);
    lv_obj_t* slot = create_ams_slot(test_screen(), 3);
    REQUIRE(slot != nullptr);
    lv_obj_t* spool = UITest::find_by_name(slot, "lane_spool");
    REQUIRE(spool != nullptr);
    g_lane3_spin = {};
    helix::ui::ams_lane_spool_set_spin_sink(spool, record_lane3_spin, nullptr);
    REQUIRE(g_lane3_spin.direction == 0);
    // The slot's observers run through the update queue.
    const auto set_motion = [&](int value) {
        lv_subject_set_int(ams.get_path_lane_motion_subject(), value);
        helix::ui::UpdateQueue::instance().drain();
    };

    set_motion(3 * 3 + static_cast<int>(helix::LaneMotion::TowardHub));
    CHECK(g_lane3_spin.direction == 1);
    set_motion(3 * 3 + static_cast<int>(helix::LaneMotion::TowardUnit));
    CHECK(g_lane3_spin.direction == -1);
    set_motion(1 * 3 + static_cast<int>(helix::LaneMotion::TowardHub));
    CHECK(g_lane3_spin.direction == 0);
    set_motion(-1);
    CHECK(g_lane3_spin.direction == 0);

    helix::ui::ams_lane_spool_set_spin_sink(spool, nullptr, nullptr);
    lv_obj_delete(slot);
    settings.set_animations_enabled(restore);
}

// Filament slot override: ghost render for empty slots with override metadata
//
// When a slot is physically empty but the user has configured a filament
// override (brand, spool_name, material, or linked Spoolman spool), the slot
// renders the spool visual at 20% opacity ("ghosted") instead of showing the
// empty placeholder. This lets users see at a glance which empty slots are
// "assigned" and waiting for a reload vs truly unused.
//
// The ghost/hidden decision itself is AmsState's classify_lane() (unit-tested
// in test_ams_lane_bar.cpp, covering brand/spool_name for IFS-style
// backends where an override exists without a Spoolman link). These tests
// verify the RENDERING contract: lane_state Ghosted -> ghosted spool,
// lane_state Empty -> placeholder.

// The tool badge repeats the lane number while every tool feeds its own lane,
// so it shows only once the map is remapped.
TEST_CASE_METHOD(LVGLUITestFixture, "ams_slot: tool badges show only for a remapped tool map",
                 "[ui][ams_slot][tool_badge]") {
    ui_ams_slot_register();
    auto& ams = AmsState::instance();
    ams.init_subjects(true);

    auto backend = AmsBackend::create_mock(4);
    auto* mock = static_cast<AmsBackendMock*>(backend.get());
    ams.set_backend(std::move(backend));
    ams.sync_from_backend();

    const std::vector<int> identity = {0, 1, 2, 3};
    REQUIRE(mock->get_system_info().tool_to_slot_map == identity);

    lv_obj_t* slot = create_ams_slot(test_screen(), 0);
    REQUIRE(slot != nullptr);
    process_lvgl(50);
    lv_obj_t* badge_bg = UITest::find_by_name(slot, "tool_badge");
    REQUIRE(badge_bg != nullptr);
    // Identity is decided on indices: T0 feeds slot 0, whatever number the
    // lane badge beside it reads.
    lv_obj_t* lane_badge = UITest::find_by_name(slot, "slot_badge_label");
    REQUIRE(lane_badge != nullptr);
    REQUIRE(std::string(UITest::get_text(lane_badge)) == helix::ui::lane_number_text(0));
    CHECK(lv_obj_is_hidden(badge_bg));

    SlotInfo remapped = mock->get_slot_info(0);
    remapped.mapped_tool = 3;
    helix::test::apply_edit(*mock, 0, remapped);
    ams.sync_from_backend();
    REQUIRE(mock->get_system_info().tool_to_slot_map != identity);
    ui_ams_slot_refresh(slot);
    process_lvgl(50);

    CHECK_FALSE(lv_obj_is_hidden(badge_bg));
    lv_obj_t* badge_label = UITest::find_by_name(slot, "tool_badge_label");
    REQUIRE(badge_label != nullptr);
    CHECK(std::string(UITest::get_text(badge_label)) == "T3");

    lv_obj_delete(slot);
    ams.clear_backends();
}

// Current-slot highlight: the spool glows; the slot draws no box

TEST_CASE_METHOD(LVGLUITestFixture, "ams_slot: current slot glows the spool, draws no box",
                 "[ui][ams_slot][highlight]") {
    lv_obj_t* slot = make_present_slot(test_screen());
    process_lvgl(20);
    lv_obj_t* spool_container = UITest::find_by_name(slot, "spool_container");
    lv_obj_t* canvas = find_spool_canvas(spool_container);
    REQUIRE(canvas != nullptr);
    lv_obj_t* glow = glow_of(slot);
    REQUIRE_FALSE(shown(glow));

    lv_subject_set_int(AmsState::instance().get_slot_active_loaded_subject(0), 1);
    process_lvgl(20);
    CHECK(shown(glow));
    check_no_box(slot);
    check_no_box(spool_container);
    // The glow is its own layer behind the spool.
    CHECK(lv_obj_get_index(glow) < lv_obj_get_index(canvas));

    lv_subject_set_int(AmsState::instance().get_slot_active_loaded_subject(0), 0);
    process_lvgl(20);
    CHECK_FALSE(shown(glow));
    CHECK(lv_image_get_src(glow) == nullptr);
    check_no_box(slot);
    check_no_box(spool_container);

    lv_obj_delete(slot);
}

TEST_CASE_METHOD(LVGLUITestFixture, "ams_slot: a load pulses the current and target slots only",
                 "[ui][ams_slot][highlight]") {
    ui_ams_slot_register();
    AmsState& ams = AmsState::instance();
    ams.init_subjects(true);
    auto& display = DisplaySettingsManager::instance();
    const bool animations_were = display.get_animations_enabled();

    for (bool animations : {true, false}) {
        CAPTURE(animations);
        display.set_animations_enabled(animations);
        lv_subject_set_int(ams.get_ams_action_subject(), static_cast<int>(AmsAction::IDLE));
        std::array<lv_obj_t*, 4> slots{};
        for (int i = 0; i < 4; i++) {
            lv_subject_set_int(ams.get_slot_lane_state_subject(i),
                               static_cast<int>(helix::ui::LaneState::Present));
            lv_subject_set_int(ams.get_slot_active_loaded_subject(i), 0);
            slots[i] = create_ams_slot(test_screen(), i);
            REQUIRE(slots[i] != nullptr);
        }
        process_lvgl(20);

        // Swapping from slot 0 into slot 2.
        lv_subject_set_int(ams.get_current_slot_subject(), 0);
        lv_subject_set_int(ams.get_pending_target_slot_subject(), 2);
        lv_subject_set_int(ams.get_ams_action_subject(), static_cast<int>(AmsAction::LOADING));
        process_lvgl(20);

        for (int i = 0; i < 4; i++) {
            CAPTURE(i);
            lv_obj_t* glow = glow_of(slots[i]);
            const bool should_pulse = animations && (i == 0 || i == 2);
            CHECK((lv_anim_get(glow, nullptr) != nullptr) == should_pulse);
            CHECK(shown(glow) == should_pulse);
            check_no_box(slots[i]);
            check_no_box(UITest::find_by_name(slots[i], "spool_container"));
        }

        lv_subject_set_int(ams.get_ams_action_subject(), static_cast<int>(AmsAction::IDLE));
        process_lvgl(20);
        for (lv_obj_t* slot : slots) {
            CHECK(lv_anim_get(glow_of(slot), nullptr) == nullptr);
            lv_obj_delete(slot);
        }
    }
    display.set_animations_enabled(animations_were);
    lv_subject_set_int(ams.get_pending_target_slot_subject(), -1);
    lv_subject_set_int(ams.get_current_slot_subject(), -1);
}

// The ams_slot badge's number is the lane's SPOOL number, and a routing change
// re-numbers lanes far from the one that changed: a lane stops sharing a spool
// and every lane after it shifts, with no status change of its own. The badge
// must follow the spool table (the slots_version subject), not only this
// lane's own status.

TEST_CASE_METHOD(LVGLUITestFixture, "ams_slot badges renumber when routing changes",
                 "[ui][ams_slot][multiace]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    auto owned = std::make_unique<MultiAceOnMock>();
    MultiAceOnMock* backend = owned.get();
    ams.set_backend(std::move(owned));
    ui_ams_slot_register();

    // Head 0 routed to ACE 1 bay 1 and head 2 to ACE 3 bay 4, as the fixture
    // wires them. Badges before: the routed heads wear their bays' numbers;
    // the spool-owning lanes number 1..18 in global order.
    backend->fire_status(ace_fixture());
    ams.sync_from_backend();
    process_lvgl(30);

    lv_obj_t* head0 = create_ams_slot(test_screen(), 0);
    lv_obj_t* head1 = create_ams_slot(test_screen(), 1);
    lv_obj_t* bay0 = create_ams_slot(test_screen(), multiace::bay_global(0, 0));
    REQUIRE(head0 != nullptr);
    REQUIRE(head1 != nullptr);
    REQUIRE(bay0 != nullptr);
    process_lvgl(30);

    CHECK(badge_text(head0) == "3"); // aliases bay (0,0): the third own-spooled lane
    CHECK(badge_text(head1) == "1");
    CHECK(badge_text(bay0) == "3");

    // Unroute head 0: its lane keeps a spool number of its own now, head 1's
    // badge changes, and every lane from bay (0,0) onward shifts up by one -
    // including bay (0,0), whose own status did not move.
    json unrouted = ace_fixture();
    unrouted["ace"]["head_source"]["0"] = nullptr;
    backend->fire_status(unrouted);
    ams.sync_from_backend();
    process_lvgl(30);

    CHECK(badge_text(head0) == "1");
    CHECK(badge_text(head1) == "2");
    CHECK(badge_text(bay0) == "4");

    lv_obj_delete(head0);
    lv_obj_delete(head1);
    lv_obj_delete(bay0);
    process_lvgl(30);
    ams.clear_backends();
}
