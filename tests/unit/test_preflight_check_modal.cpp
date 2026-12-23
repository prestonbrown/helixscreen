// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_preflight_check_modal.h"
#include "ui_swatch.h"

#include "../test_helpers/afc_wire.h"
#include "../test_helpers/backend_user_edit.h"
#include "ams_backend_mock.h"
#include "ams_remap.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "preflight_validator.h"

#include <memory>
#include <string>

// LVGLUITestFixture registers ALL XML components (via
// helix::register_xml_components()), including preflight_check_modal.xml and
// preflight_check_tool_row.xml, so the modal builds its real widget tree here.
#include "../lvgl_ui_test_fixture.h"

#include "../catch_amalgamated.hpp"

// Guards two things that each make the enriched pre-flight check modal's per-tool
// rows invisible:
//
//   - build_rows() must create the component by its registered name,
//     "preflight_check_tool_row". lv_xml resolves components by FILENAME, not by
//     the <view name> ("preflight_tool_row"), and a wrong name fails every row
//     create silently, leaving the list with zero children.
//   - preflight_tool_list must not use flex_grow="1" inside the height="content"
//     dialog. A flex-grow child has no free space to claim in a content-sized
//     parent, so the list collapses to zero height.
//
// The modal is a one-shot owned by its ModalStack entry (Modal::show_owned,
// #1382): tests keep a raw view across show_owned() and stop touching the
// instance once process_lvgl() has drained the entry's deferred free.

namespace {

helix::ToolCheck make_check(int tool, uint32_t color, const char* material, int slot, bool present,
                            helix::ToolCheck::Severity sev) {
    helix::ToolCheck c;
    c.tool_index = tool;
    c.intended_color = color;
    c.intended_material = material;
    c.mapped_slot = slot;
    c.slot_present = present;
    c.color_ok = sev != helix::ToolCheck::Severity::ColorMismatch;
    c.material_ok = sev != helix::ToolCheck::Severity::MaterialMismatch;
    c.severity = sev;
    return c;
}

class PreflightModalFixture : public LVGLUITestFixture {
  public:
    void pump() {
        process_lvgl(50);
        lv_obj_update_layout(test_screen());
    }
    helix::ui::PreflightCheckModal* show(const helix::PreflightResult& pf) {
        auto owned = std::make_unique<helix::ui::PreflightCheckModal>();
        auto* modal = owned.get();
        modal->set_checks(pf);
        REQUIRE(Modal::show_owned(std::move(owned), test_screen()));
        pump();
        return modal;
    }
    /// The entry frees the instance a tick later.
    void dismiss(helix::ui::PreflightCheckModal* modal) {
        modal->hide();
        pump();
    }
};

} // namespace

TEST_CASE_METHOD(PreflightModalFixture, "PreflightCheckModal renders one visible row per tool",
                 "[preflight][modal][ui]") {
    helix::PreflightResult pf;
    pf.checks = {
        make_check(0, 0x2E8B57, "PLA", 0, true, helix::ToolCheck::Severity::Ok),
        make_check(1, 0xE23B3B, "PLA", 1, true, helix::ToolCheck::Severity::ColorMismatch),
        make_check(2, 0xF5A623, "PETG", -1, false, helix::ToolCheck::Severity::EmptySlot),
    };

    auto* modal = show(pf);
    REQUIRE(modal->is_visible());

    lv_obj_t* list = lv_obj_find_by_name(test_screen(), "preflight_tool_list");
    REQUIRE(list != nullptr);

    // Every tool check must produce a row. Zero rows means the row
    // component failed to resolve — the create-name/filename mismatch regressed.
    REQUIRE(lv_obj_get_child_count(list) == pf.checks.size());
    // Each row names its tool; a tool with nothing seated shows EMPTY, no swatch.
    for (uint32_t i = 0; i < pf.checks.size(); i++) {
        lv_obj_t* row = lv_obj_get_child(list, i);
        CHECK(std::string(lv_label_get_text(lv_obj_find_by_name(row, "tool_label"))) ==
              "T" + std::to_string(i));
    }
    lv_obj_t* empty_row = lv_obj_get_child(list, 2);
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(empty_row, "empty_label")));
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(empty_row, "seated_swatch")));

    // The list must actually occupy vertical space. A flex_grow child in a
    // content-sized parent collapses to zero height, hiding the rows even once
    // they create. Assert the list is at least as tall as its rows stack up to.
    int32_t list_h = lv_obj_get_height(list);
    int32_t rows_h = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(list); i++) {
        rows_h += lv_obj_get_height(lv_obj_get_child(list, i));
    }
    INFO("list_h=" << list_h << " rows_h=" << rows_h);
    REQUIRE(list_h >= rows_h);
    REQUIRE(list_h > 0);

    dismiss(modal);
}

TEST_CASE_METHOD(PreflightModalFixture,
                 "PreflightCheckModal explanation names the tool and slot as labels, not numbers",
                 "[preflight][modal][ui]") {
    struct Row {
        const char* name;
        int tool;
        int slot;
        std::vector<const char*> says;
        std::vector<const char*> never;
    };
    const Row rows[] = {
        // No lane feeds the tool: the missing piece is the assignment, not a spool.
        {"no lane mapped", 2, -1, {"T2", "has no lane assigned"}, {"Tool 2", "no filament loaded"}},
        {"mapped to an empty lane", 3, 4, {"T3", "Slot 5"}, {"Tool 3", "tool 3"}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        helix::PreflightResult pf;
        pf.checks = {make_check(row.tool, 0xF5A623, "PETG", row.slot, false,
                                helix::ToolCheck::Severity::EmptySlot)};
        auto* modal = show(pf);
        lv_obj_t* explain = lv_obj_find_by_name(test_screen(), "preflight_explanation");
        REQUIRE(explain != nullptr);
        const std::string text = lv_label_get_text(explain);
        for (const char* part : row.says) {
            CHECK(text.find(part) != std::string::npos);
        }
        for (const char* part : row.never) {
            CHECK(text.find(part) == std::string::npos);
        }
        dismiss(modal);
    }
}

TEST_CASE_METHOD(PreflightModalFixture,
                 "PreflightCheckModal explanation names a multi-unit lane within its own unit",
                 "[preflight][modal][ui]") {
    // Turtle 1 (global 0-3) + Night Owl 1 (global 4-5): global slot 5 is
    // Night Owl 1's second lane, local index 1 - "Night Owl 1 · Lane 1" (AFC counts
    // lanes from 0) on every other surface (unit card, mapping chip, remap modal).
    // The explanation must agree, not spell it "Lane 5" from the global index, nor
    // show AFC's raw instance name "Night_Owl_1".
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(false);
    const helix::test::RegisteredAfc<> afc(helix::test::afc_rig("multi"));
    ams.sync_from_backend();

    helix::PreflightResult pf;
    pf.checks = {
        make_check(0, 0xF5A623, "PETG", /*slot=*/5, false, helix::ToolCheck::Severity::EmptySlot),
        make_check(1, 0x2E8B57, "PLA", /*slot=*/0, true, helix::ToolCheck::Severity::Ok)};

    auto* modal = show(pf);
    lv_obj_t* explain = lv_obj_find_by_name(test_screen(), "preflight_explanation");
    REQUIRE(explain != nullptr);
    std::string text = lv_label_get_text(explain);
    CHECK(text.find("Night Owl 1") != std::string::npos);
    CHECK(text.find("Night_Owl") == std::string::npos);
    CHECK(text.find("Lane 1") != std::string::npos);
    CHECK(text.find("Lane 5") == std::string::npos);
    // A loaded lane's row shows its swatch instead of EMPTY.
    lv_obj_t* loaded =
        lv_obj_get_child(lv_obj_find_by_name(test_screen(), "preflight_tool_list"), 1);
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(loaded, "seated_swatch")));
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(loaded, "empty_label")));

    dismiss(modal);
    helix::ui::UpdateQueue::instance().drain();
    ams.clear_backends();
    ams.deinit_subjects();
}

// The Remap affordance is offered only when the backend can actually carry out
// the pick — the declared route AND its readiness. Asking the route alone
// offered the button on an AD5X before `_IFS_VARS` discovery, where
// set_tool_mapping() writes local state the firmware replays nothing from, so
// the user's pick was accepted and silently dropped at print start.
//
// Driven through the mock's readiness knob, which is the only way to reach that
// shape without a real AD5X: HELIX_MOCK_REMAP_READY=0 does the same thing in a
// --test run.
namespace {

/// Installs a mock backend into AmsState for the life of the case.
struct ScopedAmsBackend {
    helix::AmsBackendMock* backend = nullptr;

    explicit ScopedAmsBackend(int slot_count) {
        auto& ams = helix::AmsState::instance();
        ams.init_subjects(false);
        auto owned = std::make_unique<helix::AmsBackendMock>(slot_count);
        backend = owned.get();
        backend->set_operation_delay(0);
        ams.set_backend(std::move(owned));
        backend->start();
    }
    ~ScopedAmsBackend() {
        helix::ui::UpdateQueue::instance().drain();
        if (backend) {
            backend->stop();
        }
        auto& ams = helix::AmsState::instance();
        ams.clear_backends();
        ams.deinit_subjects();
    }
};

} // namespace

TEST_CASE_METHOD(PreflightModalFixture,
                 "PreflightCheckModal offers Remap only when the route is usable",
                 "[preflight][modal][ui][remap]") {
    enum class Route { Ready, None, NotReady };
    // NotReady: the route is declared, but the firmware object it writes through
    // has not been discovered, so a pick would be dropped at print start.
    const Route route = GENERATE(Route::Ready, Route::None, Route::NotReady);
    CAPTURE(static_cast<int>(route));
    ScopedAmsBackend ams(4);
    if (route == Route::None) {
        ams.backend->set_remap_strategy(helix::AmsBackend::RemapStrategy::None);
    } else if (route == Route::NotReady) {
        ams.backend->set_remap_ready(false);
        REQUIRE(ams.backend->get_remap_strategy() != helix::AmsBackend::RemapStrategy::None);
    }
    REQUIRE(helix::printer::can_remap(*ams.backend) == (route == Route::Ready));

    helix::PreflightResult pf;
    pf.checks = {make_check(0, 0x2E8B57, "PLA", 0, true, helix::ToolCheck::Severity::Ok)};
    auto* modal = show(pf);
    lv_obj_t* btn = lv_obj_find_by_name(test_screen(), "btn_tertiary");
    REQUIRE(btn != nullptr);
    CHECK(lv_obj_is_hidden(btn) == (route != Route::Ready));
    dismiss(modal);
}

TEST_CASE_METHOD(PreflightModalFixture,
                 "PreflightCheckModal sets an unset slot to the material the file names",
                 "[preflight][modal][ui][material_fix]") {
    ScopedAmsBackend ams(4);

    SECTION("the file names one: the button offers it and writes it") {
        REQUIRE(ams.backend->get_slot_info(1).material != "PETG");
        // A head with nothing set holds an unlinked spool; a Spoolman-linked
        // slot takes its material from Spoolman and refuses the edit.
        helix::SlotInfo unlinked = ams.backend->get_slot_info(1);
        unlinked.spoolman_id = 0;
        REQUIRE(helix::test::apply_edit(*ams.backend, 1, unlinked).success());
        helix::PreflightResult pf;
        pf.checks = {
            make_check(0, 0xF5A623, "PETG", 1, true, helix::ToolCheck::Severity::UnknownMaterial)};
        show(pf);

        lv_obj_t* row = lv_obj_find_by_name(test_screen(), "preflight_material_fix_row");
        REQUIRE(row != nullptr);
        REQUIRE_FALSE(lv_obj_is_hidden(row));
        lv_obj_t* btn = lv_obj_find_by_name(row, "btn_set_material");
        REQUIRE(btn != nullptr);
        const std::string label =
            lv_subject_get_string(lv_xml_get_subject(nullptr, "preflight_material_fix_text"));
        CHECK(label.rfind("Set ", 0) == 0);
        CHECK(label.find("2 to PETG") != std::string::npos);
        CHECK(label.find("PETG") != std::string::npos);

        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        pump();
        CHECK(ams.backend->get_slot_info(1).material == "PETG");
        CHECK(lv_obj_find_by_name(test_screen(), "btn_set_material") == nullptr);
    }

    SECTION("the file names none: no button") {
        helix::PreflightResult pf;
        pf.checks = {
            make_check(0, 0xF5A623, "", 1, true, helix::ToolCheck::Severity::UnknownMaterial)};
        auto* modal = show(pf);
        lv_obj_t* row = lv_obj_find_by_name(test_screen(), "preflight_material_fix_row");
        REQUIRE(row != nullptr);
        CHECK(lv_obj_is_hidden(row));
        dismiss(modal);
    }
}
