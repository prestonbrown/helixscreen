// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// View-level tests for the AMS slot editor overlay redesign: identity dropdown
// contents (tracked vs untracked), managed-state subject, pre-selection, and
// view transitions. Uses the full-UI fixture (real XML tree) plus the
// friend shim below.

#include "ui_ams_edit_overlay.h"
#include "ui_ams_lane_settings.h"
#include "ui_color_picker_page.h"
#include "ui_component_keypad.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_obj_flags.h"
#include "ui_swatch.h"

#include "../../src/ui/filament/ui_spool_canvas_internal.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_edit_overlay_view_access.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/backend_harness.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "../test_helpers/scoped_platform_tier.h"
#include "../test_helpers/toolchanger_test_access.h"
#include "../test_helpers/widget_in_tree.h"
#include "../ui_test_utils.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_mock.h"
#include "ams_backend_toolchanger.h"
#include "ams_error.h"
#include "ams_state.h"
#include "app_globals.h"
#include "color_recents.h"
#include "color_utils.h"
#include "config.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "display_settings_manager.h"
#include "filament_op_dispatch.h"
#include "lane_source_store.h"
#include "lane_spool_history.h"
#include "lane_translation.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "spool_tag_controller.h"
#include "spoolman_manager.h"
#include "spoolman_slot_saver.h"
#include "src/ui/panel_widgets/active_spool_widget.h"
#include "system/usage_actions.h"
#include "tool_state.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <sstream>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

SlotInfo untracked_slot() {
    SlotInfo info;
    info.slot_index = 0;
    info.spoolman_id = 0;
    info.brand = "Generic";
    info.material = "PETG";
    info.color_rgb = 0xFF6600;
    info.color_name = "Orange";
    return info;
}

SlotInfo tracked_slot() {
    SlotInfo info;
    info.slot_index = 0;
    info.spoolman_id = 7;
    info.brand = "Bambu Lab";
    info.material = "ASA";
    info.spool_name = "Bambu Lab ASA";
    info.color_rgb = 0x8A949E;
    info.color_name = "Gray ASA";
    return info;
}

// Copy of untracked_slot() with weights explicitly marked unknown (-1
// sentinel, also SlotInfo's default) — models a slot with no Spoolman/manual
// weight data on record.
SlotInfo untracked_slot_without_weights() {
    SlotInfo info = untracked_slot();
    info.total_weight_g = -1.0f;
    info.remaining_weight_g = -1.0f;
    return info;
}

// Mirrors the show_for_slot() + drain + process_lvgl sequence used by every
// test in this file, seeded with a weightless slot. Takes the fixture so it
// can reach test_screen()/process_lvgl() (both LVGLUITestFixture members).
// TEST_MIRROR_OK: this helper CALLS the production show_for_slot() (see the
//                 REQUIRE below) — it factors out the repeated call+pump
//                 sequence, it does not reimplement what show_for_slot() does.
void pump(LVGLUITestFixture& fixture) {
    UpdateQueue::instance().drain();
    fixture.process_lvgl(10);
}

void settle(LVGLUITestFixture& fixture) {
    for (int i = 0; i < 4; ++i) {
        UpdateQueue::instance().drain();
        fixture.process_lvgl(20);
    }
}

/// EditorFixture plus the editor and its view access, for every case below.
struct ViewFixture : EditorFixture {
    AmsEditOverlay& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access{overlay};
};

struct CommitViewFixture : OverlayConsumerCommitFixture {
    AmsEditOverlay& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access{overlay};
};

} // namespace

namespace {
std::vector<SpoolInfo> two_spools() {
    SpoolInfo a;
    a.id = 11;
    a.vendor = "Polymaker";
    a.material = "PLA";
    a.color_hex = "1A1A2E";
    SpoolInfo b;
    b.id = 22;
    b.vendor = "eSUN";
    b.material = "PETG";
    b.color_hex = "00FF00";
    return {a, b};
}

std::vector<SpoolInfo> three_spools() {
    auto spools = two_spools();
    SpoolInfo c;
    c.id = 33;
    c.vendor = "eSUN";
    c.material = "ABS";
    c.color_hex = "333333";
    spools.push_back(c);
    return spools;
}

} // namespace

namespace {

SpoolInfo elegoo_black_asa() {
    SpoolInfo spool;
    spool.id = 149;
    spool.filament_id = 31;
    spool.vendor = "Elegoo";
    spool.material = "ASA";
    spool.color_hex = "000000";
    return spool;
}

// A lane that holds PLA while its link names the Elegoo ASA spool.
struct BoxWinsFixture : CommitViewFixture {
    bool fired = false;
    AmsEditOverlay::EditResult captured;

    BoxWinsFixture() {
        client.spoolman_mock().get_mock_spools().push_back(elegoo_black_asa());
        set_spoolman_available(true);
    }

    ~BoxWinsFixture() override {
        ModalStack::instance().clear();
        set_spoolman_available(false);
    }

    SlotInfo box_lane() {
        SlotInfo lane = backend->get_slot_info(0);
        lane.spoolman_id = 149;
        lane.brand = "Creality";
        lane.material = "PLA";
        lane.color_rgb = 0xFF0000;
        lane.remaining_weight_g = 500.0f;
        lane.total_weight_g = 1000.0f;
        return lane;
    }

    void open(bool box_owns_identity, const SlotInfo& lane) {
        backend->set_firmware_owns_lane_identity_for_testing(box_owns_identity);
        REQUIRE(overlay.show_for_slot(test_screen(), 0, lane, &api,
                                      [this](const AmsEditOverlay::EditResult& r) {
                                          fired = true;
                                          captured = r;
                                      }));
        pump(*this);
    }

    void settle() {
        pump(*this);
    }

    void tap(const char* name) {
        REQUIRE(access.widget(name) != nullptr);
        lv_obj_send_event(access.widget(name), LV_EVENT_CLICKED, nullptr);
    }
};

} // namespace

TEST_CASE_METHOD(BoxWinsFixture, "a box-held lane shows the box and names only a disagreeing spool",
                 "[ams_edit_overlay][box_wins]") {
    open(true, box_lane());

    CHECK(access.working_info().material == "PLA");
    CHECK(access.working_info().brand == "Creality");
    CHECK(access.working_info().color_rgb == 0xFF0000U);
    CHECK_FALSE(access.dirty());
    CHECK(access.spool_disagrees() == 1);
    CHECK(access.spool_disagreement_text().find("ASA") != std::string::npos);
    CHECK(access.spool_disagreement_text().find("Black") != std::string::npos);
    close_editor_overlay();

    // A lane whose firmware does not own it still follows the spool.
    open(false, box_lane());
    CHECK(access.working_info().material == "ASA");
    CHECK(access.working_info().brand == "Elegoo");
    CHECK(access.spool_disagrees() == 0);
    close_editor_overlay();

    // Brand alone is not a disagreement, and the record still names it.
    SlotInfo agreeing = box_lane();
    agreeing.material = "ASA";
    agreeing.color_rgb = 0x000000;
    open(true, agreeing);
    CHECK(access.spool_disagrees() == 0);
    CHECK(access.working_info().brand == "Elegoo");
    close_editor_overlay();
}

TEST_CASE_METHOD(BoxWinsFixture, "taking over a spool that names no material asks for one",
                 "[ams_edit_overlay][box_wins][live_save]") {
    const bool pick = GENERATE(true, false);
    CAPTURE(pick);
    client.spoolman_mock().get_mock_spools().back().material.clear();
    SlotInfo lane = box_lane();
    lane.material.clear();
    open(true, lane);
    REQUIRE(access.spool_disagrees() == 1);

    tap("btn_reapply_spool");
    settle();
    CHECK_FALSE(fired); // a color with no material reaches no lane
    CHECK(lv_dropdown_is_open(access.widget("dropdown_material")));

    if (pick) {
        REQUIRE(access.pick_dropdown("dropdown_material", "PETG"));
        settle();
        // A material the spool's record does not state: update the record?
        CHECK_FALSE(fired);
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        REQUIRE(dialog != nullptr);
        lv_obj_send_event(lv_obj_find_by_name(dialog, "btn_primary"), LV_EVENT_CLICKED, nullptr);
        for (int i = 0; i < 5 && !fired; ++i) {
            settle();
        }
        REQUIRE(fired);
        CHECK(captured.slot_info.material == "PETG");
        CHECK(captured.slot_info.spoolman_id == 149);
        CHECK(captured.slot_info.color_rgb == 0x000000U);
    } else {
        access.call_handle_back();
        settle();
        CHECK_FALSE(fired);
        CHECK(access.save_state() == AmsEditOverlayViewTestAccess::kSaveFailed);
        CHECK(access.working_info().spoolman_id == 149);
        CHECK(access.working_info().color_rgb == 0xFF0000U);
    }
    close_editor_overlay();
}

TEST_CASE_METHOD(BoxWinsFixture, "unlinking takes the link and nothing the user left unsaved",
                 "[ams_edit_overlay][box_wins][live_save]") {
    const std::string material = GENERATE("", "PLA");
    CAPTURE(material);
    SlotInfo lane = box_lane();
    lane.material = material;
    open(true, lane);
    SlotInfo typed = access.working_info();
    typed.color_rgb = 0x00FF00;
    typed.brand = "Somebody";
    access.set_working_info(typed);

    tap("btn_unlink_disagreeing");
    settle();

    REQUIRE(fired); // nothing to choose first
    CHECK(captured.slot_info.spoolman_id == 0);
    CHECK(captured.slot_info.material == material);
    CHECK(captured.slot_info.color_rgb == 0xFF0000U);
    CHECK(captured.slot_info.brand == "Creality");
    close_editor_overlay();
}

TEST_CASE_METHOD(BoxWinsFixture,
                 "re-applying keeps the lane's product and temperatures only for its own vendor",
                 "[ams_edit_overlay][box_wins]") {
    const bool other_vendor = GENERATE(false, true);
    CAPTURE(other_vendor);
    SlotInfo lane = box_lane();
    lane.material = "ASA";
    lane.brand = other_vendor ? "Polymaker" : "Elegoo";
    lane.catalog_id = "asa-product";
    lane.product_name = "ASA";
    lane.nozzle_temp_min = 222;
    lane.nozzle_temp_max = 233;
    open(true, lane);
    REQUIRE(access.spool_disagrees() == 1);

    tap("btn_reapply_spool");
    settle();

    REQUIRE(fired);
    CHECK(captured.slot_info.color_rgb == 0x000000U);
    CHECK(captured.slot_info.brand == "Elegoo");
    CHECK(captured.slot_info.catalog_id.empty() == other_vendor);
    CHECK((captured.slot_info.nozzle_temp_min == 222) == !other_vendor);
    CHECK((captured.slot_info.nozzle_temp_max == 233) == !other_vendor);
}

TEST_CASE_METHOD(BoxWinsFixture,
                 "a save on a disagreeing lane asks nothing about the spool and counts once",
                 "[ams_edit_overlay][box_wins][feature_actions]") {
    const uint32_t before = helix::usage::pending(helix::usage::Action::SlotEditSaved);
    open(true, box_lane());
    // Spoolman gone after the record landed: the lane's own material is no edit of the spool.
    const bool spoolman_offline = GENERATE(false, true);
    CAPTURE(spoolman_offline);
    if (spoolman_offline) {
        get_printer_state().capabilities_state().set_spoolman_available(false);
        settle();
    }

    SlotInfo edited = access.working_info();
    edited.remaining_weight_g = 400.0f;
    access.set_working_info(edited);
    access.call_handle_save();
    settle();

    CHECK(ModalStack::instance().stack_empty());
    REQUIRE(fired);
    CHECK(captured.slot_info.material == "PLA");
    CHECK(captured.slot_info.color_rgb == 0xFF0000U);
    CHECK(captured.slot_info.spoolman_id == 149);
    CHECK(client.spoolman_mock().filament_updates.empty());
    REQUIRE(captured.saved);
    CHECK(helix::usage::pending(helix::usage::Action::SlotEditSaved) == before + 1);
}

TEST_CASE_METHOD(BoxWinsFixture, "re-applying the spool writes it through the save, unprompted",
                 "[ams_edit_overlay][box_wins]") {
    client.spoolman_mock().get_mock_spools().back().filament_name = "Black ASA";
    SlotInfo lane = box_lane();
    lane.spool_name = "CR-PLA";
    open(true, lane);
    REQUIRE(access.spool_disagrees() == 1);
    lv_textarea_set_text(access.widget("detail_field_comment"), "re-applied");

    tap("btn_reapply_spool");
    settle();

    CHECK(ModalStack::instance().stack_empty());
    REQUIRE(fired);
    CHECK(captured.saved);
    CHECK(captured.slot_info.material == "ASA");
    CHECK(captured.slot_info.color_rgb == 0x000000U);
    CHECK(captured.slot_info.brand == "Elegoo");
    CHECK(captured.slot_info.spool_name == "Black ASA");
    CHECK(captured.slot_info.spoolman_id == 149);
    CHECK(client.spoolman_mock().filament_updates.empty());
    REQUIRE(client.spoolman_mock().spool_updates.size() == 1);
    CHECK(client.spoolman_mock().spool_updates[0].patch.dump().find("re-applied") !=
          std::string::npos);

    // The next editor's failed save keeps its own form, not the re-applied lane's.
    open(false, untracked_slot());
    lv_textarea_set_text(access.widget("detail_field_price"), "-1");
    access.call_handle_save();
    settle();
    CHECK(access.working_info().material == "PETG");
    close_editor_overlay();
}

TEST_CASE_METHOD(BoxWinsFixture,
                 "update in Spoolman on a disagreeing lane moves only what the user changed",
                 "[ams_edit_overlay][box_wins]") {
    // The spool is red ASA, the lane red PLA: only the material disagrees.
    client.spoolman_mock().get_mock_spools().back().color_hex = "FF0000";
    // With a navy ASA on file, Spoolman offers it; taking it repoints the spool only.
    const std::string variant = GENERATE("plain", "similar on file", "translucent");
    CAPTURE(variant);
    const bool similar_on_file = variant == "similar on file";
    if (similar_on_file) {
        client.spoolman_mock().add_vendor(5, "Elegoo");
        client.spoolman_mock().add_filament(88, 5, "ASA", "0000F0", "Navy ASA");
    }
    REQUIRE(helix::test::apply_edit(*backend, 0, box_lane()).success());
    open(true, box_lane());

    SlotInfo edited = access.working_info();
    edited.color_rgb = 0x0000FF;
    edited.translucent = variant == "translucent";
    access.set_working_info(edited);
    access.call_handle_save();
    settle();
    REQUIRE_FALSE(ModalStack::instance().stack_empty());
    access.save_to_record();
    settle();
    if (similar_on_file) {
        lv_obj_t* offer = ModalStack::instance().top_dialog();
        REQUIRE(helix::test::subtree_text(offer).find("Navy ASA") != std::string::npos);
        lv_obj_send_event(lv_obj_find_by_name(offer, "btn_primary"), LV_EVENT_CLICKED, nullptr);
        settle();
        settle();
        CHECK(client.spoolman_mock().get_mock_spools().back().filament_id == 88);
    }

    const SpoolInfo& spool = client.spoolman_mock().get_mock_spools().back();
    CHECK(spool.material == "ASA");
    // The mock names no vendor on a filament seeded with add_filament().
    CHECK((similar_on_file || spool.vendor == "Elegoo"));
    REQUIRE(fired);
    CHECK(captured.slot_info.material == "PLA");
    CHECK(captured.slot_info.brand == "Creality");
    CHECK(captured.slot_info.color_rgb == 0x0000FFU);
    // The lane's Spoolman record is the repointed spool, not the lane.
    const auto filed = helix::ams::lane_sources(backend->lane_id(0)).spoolman;
    REQUIRE(filed.has_value());
    CHECK(filed->material == std::optional<std::string>("ASA"));
    if (variant == "translucent") {
        CHECK(filed->translucent == std::optional<bool>(true));
    }
    ModalStack::instance().clear();
}

namespace {
struct RefusingBoxBackend : AmsBackendMock {
    using AmsBackendMock::AmsBackendMock;
    bool refuse = false;
    AmsError apply_user_edit(int slot_index, const SlotInfo& info) override {
        if (!refuse) {
            return AmsBackendMock::apply_user_edit(slot_index, info);
        }
        return AmsError(AmsResult::WRONG_STATE, "refused", "refused", "", slot_index);
    }
    bool refuse_tool = false;
    AmsError set_tool_mapping_impl(int tool_number, int slot_index) override {
        if (!refuse_tool) {
            return AmsBackendMock::set_tool_mapping_impl(tool_number, slot_index);
        }
        return AmsError(AmsResult::WRONG_STATE, "refused", "refused", "", slot_index);
    }
};
} // namespace

TEST_CASE_METHOD(BoxWinsFixture, "a note action stopped before it commits leaves the form alone",
                 "[ams_edit_overlay][box_wins]") {
    open(true, box_lane());
    REQUIRE(access.spool_disagrees() == 1);
    lv_obj_t* price = access.widget("detail_field_price");
    REQUIRE(price != nullptr);
    lv_textarea_set_text(price, "-1");

    tap("btn_reapply_spool");
    settle();

    CHECK_FALSE(fired);
    CHECK(access.working_info().material == "PLA");
    CHECK(access.spool_disagrees() == 1);
    close_editor_overlay();
}

TEST_CASE_METHOD(ViewFixture, "picker row names a spool by its filament name",
                 "[ams_edit_overlay][picker][spool_label]") {
    // Two spools of one vendor and material differ only by Spoolman's filament
    // name, so the row's primary label (the only text a compact row shows)
    // has to carry it.

    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr,
                                  /*open_on_picker=*/true));
    pump(*this);

    SpoolInfo clear;
    clear.id = 12;
    clear.vendor = "Kingroon";
    clear.material = "PETG";
    clear.filament_name = "Kingroon Basic PETG Clear";
    clear.remaining_weight_g = 750;
    SpoolInfo white = clear;
    white.id = 13;
    white.filament_name = "Kingroon Basic PETG White";
    SpoolInfo unnamed;
    unnamed.id = 14;
    unnamed.vendor = "Polymaker";
    unnamed.material = "PLA";
    access.set_cached_spools({clear, white, unnamed});

    // Medium renders compact single-line rows, Large the two-line rich rows.
    const UiBreakpoint bp = GENERATE(UiBreakpoint::Medium, UiBreakpoint::Large);
    CAPTURE(to_int(bp));
    helix::test::ScopedBreakpoint scoped_bp(bp);
    access.call_render_spool_list("");
    pump(*this);

    lv_obj_t* list = access.widget("picker_spool_list");
    REQUIRE(list != nullptr);
    REQUIRE(lv_obj_get_child_count(list) == 3);

    // Rows follow the list order: 12, 13, 14.
    REQUIRE(access.listed_ids() == std::vector<int>{12, 13, 14});
    const auto row_for = [list](int spool_id) -> lv_obj_t* {
        return lv_obj_get_child(list, static_cast<int32_t>(spool_id - 12));
    };
    const auto text_of = [&row_for](int spool_id, const char* name) -> std::string {
        lv_obj_t* row = row_for(spool_id);
        REQUIRE(row != nullptr);
        lv_obj_t* label = lv_obj_find_by_name(row, name);
        REQUIRE(label != nullptr);
        return lv_label_get_text(label);
    };

    // The vendor and material the filament name already contains are not repeated.
    CHECK(text_of(12, "row_name") == "Kingroon Basic PETG Clear");
    CHECK(text_of(13, "row_name") == "Kingroon Basic PETG White");
    CHECK(text_of(14, "row_name") == "Polymaker PLA");
    // The id and what is left go on the line under it.
    CHECK(text_of(12, "row_detail") == "#12 · 750 g");
    CHECK(text_of(14, "row_detail") == "#14");

    close_editor_overlay();
}

TEST_CASE_METHOD(ViewFixture, "picker search burst renders once, after the pause",
                 "[ams_edit_overlay][picker][search]") {
    // A synchronous list rebuild per value_changed freezes the keyboard for the
    // length of the rebuild, per keystroke, at a few hundred spools.

    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr,
                                  /*open_on_picker=*/true));
    pump(*this);

    access.set_cached_spools(two_spools());
    access.call_render_spool_list("");
    pump(*this);

    lv_obj_t* list = access.widget("picker_spool_list");
    REQUIRE(list != nullptr);
    REQUIRE(lv_obj_get_child_count(list) == 2);

    // Type a burst. Nothing may render synchronously or mid-burst: the list
    // keeps the previous content and the debounce stays armed.
    access.type_picker_search("e");
    access.type_picker_search("es");
    access.type_picker_search("esu");
    access.type_picker_search("esun");
    UpdateQueue::instance().drain();
    process_lvgl(10); // well under the 300ms delay
    CHECK(access.picker_search_pending());
    CHECK(lv_obj_get_child_count(list) == 2);

    // After the pause: ONE render with the final query ("esun" -> eSUN only).
    process_lvgl(320);
    UpdateQueue::instance().drain();
    CHECK_FALSE(access.picker_search_pending());
    CHECK(lv_obj_get_child_count(list) == 1);
    CHECK(access.picker_state() == 2);

    // Clearing applies immediately - no debounce wait, no timer.
    access.type_picker_search("");
    UpdateQueue::instance().drain();
    CHECK_FALSE(access.picker_search_pending());
    CHECK(lv_obj_get_child_count(list) == 2);

    // A term matching nothing is state 3, "no match", not the failed fetch's tap to retry.
    access.call_render_spool_list("zzzz nothing matches this");
    pump(*this);
    CHECK(access.picker_state() == 3);
    lv_obj_t* no_match = access.widget("picker_no_match");
    REQUIRE(no_match != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(no_match));
    lv_obj_t* retry = access.widget("picker_empty");
    REQUIRE(retry != nullptr);
    CHECK(lv_obj_is_hidden(retry));
    CHECK(lv_obj_get_child_count(list) == 0);

    close_editor_overlay();
}

TEST_CASE_METHOD(CommitViewFixture,
                 "active_spool widget completion routes the edit through commit_slot_edit",
                 "[ams_edit_overlay][active_spool][commit]") {
    // ActiveSpoolWidget is the sixth completion consumer of the shared edit
    // overlay. Its backend-slot arm must not write the backend directly
    // (apply_user_edit), which skips the server active-spool sync and the
    // identity invalidation. The consumer commit owns both; this drives the
    // widget's own click → editor → Save path and asserts the server sync fired.

    // The mock backend starts with slot 0 loaded and current by construction;
    // give that lane a Spoolman link the way a live one carries it.
    SlotInfo seeded = backend->get_slot_info(0);
    seeded.spoolman_id = 169;
    seeded.material = "PLA";
    helix::test::apply_edit(*backend, 0, seeded);

    // Spoolman "unavailable" so the editor's Save takes the synchronous
    // local-close branch (no async PATCH seam).
    set_spoolman_available(false);

    // Build the home-panel component + controller, then tap it the way a user
    // does — the widget's own completion wiring is the code under test.
    lv_xml_register_event_cb(nullptr, "active_spool_clicked_cb", ActiveSpoolWidget::clicked_cb);
    lv_obj_t* comp =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "panel_widget_active_spool", nullptr));
    REQUIRE(comp != nullptr);
    ActiveSpoolWidget widget("active_spool", &api);
    helix::ui::obj_set_flags(comp, helix::kPanelWidgetTileFlag, true);
    widget.attach_tile(comp, test_screen());

    lv_obj_t* btn = lv_obj_find_by_name(comp, "spoolman_btn");
    REQUIRE(btn != nullptr);
    lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
    pump(*this);

    // The editor opened on the loaded slot; stage an edit and header-Save the
    // overlay the widget opened.
    // A linked spool owns the material, so the edit moves the color, which is
    // the user's to change.
    SlotInfo edited = seeded;
    edited.color_rgb = 0x1E5AA8;
    access.set_working_info(edited);
    access.call_handle_save();
    pump(*this);

    // REQUIRED: the edit reached the backend slot through commit_slot_edit...
    const SlotInfo after = backend->get_slot_info(0);
    REQUIRE(after.color_rgb == 0x1E5AA8u);
    REQUIRE(after.spoolman_id == 169);
    // ...AND the server active-spool sync fired, which a direct backend write
    // never does.
    REQUIRE(client.spoolman_mock().get_mock_active_spool_id() == 169);
}

TEST_CASE_METHOD(ViewFixture, "a linked slot still saves a color while Spoolman is offline",
                 "[ams_edit_overlay][spool_edit][1653]") {
    // Color is the lane's own, not the spool's, so the read-only identity does
    // not reach it: a swatch picked with Spoolman down still saves.
    set_spoolman_available(false);

    bool fired = false;
    AmsEditOverlay::EditResult captured;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), nullptr,
                                  [&](const AmsEditOverlay::EditResult& r) {
                                      fired = true;
                                      captured = r;
                                  }));
    pump(*this);

    access.call_enter_editor();
    pump(*this);
    REQUIRE(access.view() == AmsEditOverlay::kViewEditor);

    access.set_details_color(0x112233);
    access.call_handle_save(); // header Save on spool-edit finishes the edit
    pump(*this);

    REQUIRE(fired);
    CHECK(captured.slot_info.color_rgb == 0x112233U);
    // A picked color has no name: the old one described a different color,
    // and nothing computed from the hex is stored in its place.
    REQUIRE_FALSE(tracked_slot().color_name.empty());
    CHECK(captured.slot_info.color_name.empty());
    CHECK(captured.slot_info.material == tracked_slot().material);
    CHECK(captured.slot_info.brand == tracked_slot().brand);
}

TEST_CASE_METHOD(ViewFixture, "Assign Spool lists the lane's linked spool first, as Current",
                 "[ams_edit_overlay][picker][preselect][2095]") {
    // An empty lane pins nothing; a lane linked to spool 33 (last in recency) leads with it.
    const int linked_id = GENERATE(0, 33);
    CAPTURE(linked_id);
    SlotInfo lane;
    if (linked_id) {
        lane = tracked_slot();
        lane.spoolman_id = linked_id;
    }
    REQUIRE(overlay.show_for_slot(test_screen(), 0, lane, nullptr, nullptr));
    pump(*this);
    if (linked_id) {
        REQUIRE(access.mode() == AmsEditOverlay::kModeEdit);
        access.call_different_spool();
        pump(*this);
    }
    REQUIRE(access.mode() == AmsEditOverlay::kModeAssign);
    access.set_cached_spools(three_spools());
    lv_obj_t* list = access.widget("picker_spool_list");
    REQUIRE(list != nullptr);
    const auto current_rows = [&] {
        std::vector<int> rows;
        for (uint32_t i = 0; i < lv_obj_get_child_count(list); ++i) {
            lv_obj_t* row = lv_obj_get_child(list, static_cast<int32_t>(i));
            lv_obj_t* current = lv_obj_find_by_name(row, "row_current");
            lv_obj_t* use = lv_obj_find_by_name(row, "row_use");
            REQUIRE(current != nullptr);
            REQUIRE(use != nullptr);
            // Current stands in for Use: never both, never neither.
            CHECK(lv_obj_is_hidden(current) != lv_obj_is_hidden(use));
            if (!lv_obj_is_hidden(current)) {
                rows.push_back(static_cast<int>(i));
            }
        }
        return rows;
    };

    access.call_render_spool_list("");
    process_lvgl(10);
    CHECK(access.listed_ids() ==
          (linked_id ? std::vector<int>{33, 11, 22} : std::vector<int>{11, 22, 33}));
    CHECK(current_rows() == std::vector<int>(linked_id ? 1 : 0, 0));

    // The search still applies to it; filtered out, no row is Current.
    access.call_render_spool_list("polymaker");
    process_lvgl(10);
    CHECK(access.listed_ids() == std::vector<int>{11});
    CHECK(current_rows().empty());

    // Older than the row budget's most recent spools, it still leads.
    std::vector<SpoolInfo> many;
    for (int id = 100; id < 100 + static_cast<int>(spool_assign::kMaxListedSpools) + 5; ++id) {
        SpoolInfo spool;
        spool.id = id;
        spool.vendor = "Generic";
        spool.material = "PLA";
        many.push_back(spool);
    }
    if (linked_id) {
        SpoolInfo linked;
        linked.id = linked_id;
        linked.material = "ABS";
        many.push_back(linked);
    }
    access.set_cached_spools(many);
    access.call_render_spool_list("");
    process_lvgl(10);
    const auto ids = access.listed_ids();
    REQUIRE(ids.size() == spool_assign::kMaxListedSpools);
    CHECK(ids.front() == (linked_id ? linked_id : 100));
    close_editor_overlay();
}

TEST_CASE_METHOD(ViewFixture,
                 "an empty lane opens on its empty page and a filled one on its summary",
                 "[ams_edit_overlay][views]") {
    // The Save gate reads the lane-records subject, which must exist when the
    // editor is built, as it does in the app.
    AmsState::instance().init_subjects(true);

    SECTION("empty lane") {
        REQUIRE(overlay.show_for_slot(test_screen(), 0, SlotInfo{}, nullptr, nullptr));
        pump(*this);
        CHECK(access.mode() == AmsEditOverlay::kModeAssign);
        CHECK(access.page() == AmsEditOverlay::kPageEmpty);
        CHECK(access.shown("empty_card"));
        CHECK(access.shown("btn_choose_spool"));
        // Nothing recorded: no last-held filament to repeat.
        CHECK_FALSE(access.shown("btn_same_filament"));
        CHECK_FALSE(access.shown("summary_page"));
    }
    SECTION("a lane its sensor reads empty, still recording its filament") {
        SlotInfo ran_out = untracked_slot();
        ran_out.status = SlotStatus::EMPTY;
        REQUIRE(overlay.show_for_slot(test_screen(), 0, ran_out, nullptr, nullptr));
        pump(*this);
        CHECK(access.page() == AmsEditOverlay::kPageEmpty);
        CHECK(access.shown("btn_same_filament"));
        CHECK(access.subject_text("ams_edit_last_material") ==
              "PETG · " + helix::ams::slot_color_name(0xFF6600));
    }
    SECTION("lane with a spool") {
        REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr));
        pump(*this);
        CHECK(access.mode() == AmsEditOverlay::kModeEdit);
        CHECK(access.page() == AmsEditOverlay::kPageSummary);
        CHECK(access.shown("filament_tile"));
        CHECK(access.shown("btn_my_spools"));
        CHECK_FALSE(access.shown("empty_page"));
        CHECK(access.widget("btn_edit_save") == nullptr);
    }
    close_editor_overlay();
}

namespace {

// A tracked slot linked to Spoolman spool 7, with the Spoolman mock holding it.
struct SpoolmanSaveRig {
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api{client, state};

    SpoolmanSaveRig() {
        SpoolInfo linked;
        linked.id = 7;
        linked.filament_id = 3;
        linked.vendor = "Bambu Lab";
        linked.material = "ASA";
        linked.color_hex = "8A949E";
        client.spoolman_mock().get_mock_spools().push_back(linked);
        set_spoolman_available(true);
    }
};

} // namespace

// With the write unanswered Save shows its spinner; a failure leaves the editor on the
// staged edit rather than closing on a commit that reads as saved.
TEST_CASE_METHOD(ViewFixture, "a slow Spoolman write shows the save spinner until it answers",
                 "[ams_edit_overlay][spoolman][failure][save_spinner]") {
    const bool notes = GENERATE(false, true); // else a weight write
    CAPTURE(notes);
    SpoolmanSaveRig rig;
    bool fired = false;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &rig.api,
                                  [&](const AmsEditOverlay::EditResult&) { fired = true; }));
    pump(*this);
    if (notes) {
        access.open_page(AmsEditOverlay::kPageFilament);
        access.click("more_row");
        process_lvgl(10);
        pump(*this);
        access.set_detail_field("detail_field_comment", "keep dry");
        UpdateQueue::instance().drain();
        REQUIRE(access.is_dirty());
    } else {
        SlotInfo weighed = access.working_info();
        weighed.remaining_weight_g = 500;
        access.set_working_info(weighed);
    }

    rig.client.defer_next("server.spoolman.proxy");
    access.call_handle_save();
    pump(*this);
    CHECK(access.save_state() == AmsEditOverlayViewTestAccess::kSaveWaiting);

    rig.client.fire_deferred_error("server.spoolman.proxy",
                                   MoonrakerError::unknown("spoolman unreachable"));
    pump(*this);
    UpdateQueue::instance().drain();
    if (notes) {
        CHECK(access.save_state() != AmsEditOverlayViewTestAccess::kSaveWaiting);
    } else {
        CHECK(access.save_state() == AmsEditOverlayViewTestAccess::kSaveFailed);
        CHECK_FALSE(fired);
        CHECK(access.working_info().remaining_weight_g == 500);
    }
    close_editor_overlay();
}

// Identity dropdown form: pure selection rules + option publishing

TEST_CASE("selection_from_slot splits family/variant/brand", "[ams_edit_overlay][dropdown]") {
    SlotInfo info;
    info.material = "PLA-CF";
    info.brand = "eSUN";
    info.catalog_id = "esun-pla-cf-1kg";
    const auto sel = AmsEditOverlay::selection_from_slot(info);
    CHECK(sel.family == "PLA");
    CHECK(sel.variant == "CF");
    CHECK(sel.brand == "eSUN");
    CHECK(sel.product_id == "esun-pla-cf-1kg");

    // Unknown values pass through verbatim so an untouched open+save
    // round-trips them (the extra selected option).
    info.material = "MysteryBlend";
    info.brand = "NoName Co";
    const auto unknown = AmsEditOverlay::selection_from_slot(info);
    CHECK(unknown.family == "MysteryBlend");
    CHECK(unknown.variant == "Basic");
    CHECK(unknown.brand == "NoName Co");

    // An empty material is none, not an assumed one; an empty brand is Generic.
    info.material.clear();
    info.brand.clear();
    const auto blank = AmsEditOverlay::selection_from_slot(info);
    CHECK(blank.family.empty());
    CHECK(blank.brand == "Generic");
}

TEST_CASE_METHOD(ViewFixture, "apply_family_change pins the brand/variant reset rules",
                 "[ams_edit_overlay][dropdown]") {
    auto catalog = helix::printer::FilamentCatalog::load_full();

    AmsEditOverlay::SpoolEditSelection sel;
    sel.family = "PLA";
    sel.variant = "Silk";
    sel.brand = "Generic";
    sel.product_id = "generic-silk-pla";

    // A brand that makes the new family keeps the brand: pick one that makes
    // both PLA and PETG from the catalog itself, so the case cannot rot when
    // the catalog changes.
    const auto petg_makers = catalog.brands_in_family("PETG");
    const auto pla_makers = catalog.brands_in_family("PLA");
    std::string dual;
    for (const auto& b : petg_makers) {
        if (std::find(pla_makers.begin(), pla_makers.end(), b) != pla_makers.end() &&
            b != "Generic") {
            dual = b;
            break;
        }
    }
    REQUIRE_FALSE(dual.empty());
    AmsEditOverlay::SpoolEditSelection branded = sel;
    branded.brand = dual;
    const auto kept = AmsEditOverlay::apply_family_change(branded, "PETG", catalog);
    CHECK(kept.family == "PETG");
    CHECK(kept.variant == "Basic");
    CHECK(kept.brand == dual);
    CHECK(kept.product_id.empty());

    // A brand that does not make the new family falls back to Generic.
    AmsEditOverlay::SpoolEditSelection odd;
    odd.family = "PPA";
    odd.variant = "CF";
    odd.brand = "OnlyPPA Inc";
    const auto dropped = AmsEditOverlay::apply_family_change(odd, "PLA", catalog);
    CHECK(dropped.brand == "Generic");
    CHECK(dropped.variant == "Basic");
}

namespace {
/// The option list's entries, in order.
std::vector<std::string> split_options(const std::string& options) {
    std::vector<std::string> out;
    size_t at = 0;
    while (at <= options.size()) {
        const size_t nl = options.find('\n', at);
        out.push_back(options.substr(at, nl == std::string::npos ? nl : nl - at));
        if (nl == std::string::npos) {
            break;
        }
        at = nl + 1;
    }
    return out;
}
} // namespace

TEST_CASE_METHOD(ViewFixture, "every identity dropdown stages its pick through value_changed",
                 "[ams_edit_overlay][dropdown][callback]") {
    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr));
    pump(*this);

    // Material, through the stacked layout's dropdown; the temperature line follows the pick.
    auto* temps = lv_xml_get_subject(nullptr, "ams_edit_temp_text");
    REQUIRE(temps != nullptr);
    const std::string petg_range = lv_subject_get_string(temps);
    REQUIRE_FALSE(petg_range.empty());
    REQUIRE(access.pick_dropdown("dropdown_material", "PLA"));
    process_lvgl(5);
    CHECK(access.sel().family == "PLA");
    CHECK(lv_subject_get_string(temps) != petg_range);

    // A precise type in the same list sets the family and the variant at once.
    REQUIRE(access.pick_dropdown("dropdown_material", "PLA-CF"));
    process_lvgl(5);
    CHECK(access.sel().family == "PLA");
    CHECK(access.sel().variant == "CF");

    // Brand: the first maker after Generic, which reveals the product row.
    const auto brands = split_options(access.dropdown_options("dropdown_brand"));
    REQUIRE(brands.size() > 2);
    REQUIRE(brands[0] == "Generic");
    REQUIRE(access.pick_dropdown("dropdown_brand", brands[1]));
    process_lvgl(5);
    CHECK(access.sel().brand == brands[1]);

    // Product: any line that brand makes for the family.
    const auto products = split_options(access.dropdown_options("dropdown_product"));
    if (!products.empty() && !products[0].empty()) {
        REQUIRE(access.pick_dropdown("dropdown_product", products[0]));
        process_lvgl(5);
        CHECK_FALSE(access.sel().product_id.empty());
    }

    close_editor_overlay();
}

// A value the catalog cannot place still opens selected, so an untouched
// open+save keeps it: an unknown family, or a product named without a catalog
// id (the CFS fork's NAME), which opens on that product rather than the
// brand's first line.
TEST_CASE_METHOD(ViewFixture, "values the catalog cannot place open selected",
                 "[ams_edit_overlay][dropdown][product]") {
    SlotInfo info = untracked_slot();
    auto open = [&] {
        REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
        pump(*this);
    };

    SECTION("an unknown material is its own family option") {
        info.material = "MysteryBlend";
        info.brand = "NoName Co";
        open();
        CHECK(access.dropdown_selected("dropdown_material") == "MysteryBlend");
        CHECK(access.sel().family == "MysteryBlend");
        CHECK(access.sel().brand == "NoName Co");
        CHECK_FALSE(access.is_dirty());
        access.call_handle_save();
        pump(*this);
        // Round-tripped: the commit carried the unknown values verbatim.
        CHECK(access.working_info().material == "MysteryBlend");
        CHECK(access.working_info().brand == "NoName Co");
    }
    SECTION("a product named without a catalog id selects that catalog line") {
        info.material = "PLA";
        info.brand = "Creality";
        info.product_name = "Hyper PLA";
        REQUIRE(info.catalog_id.empty());
        open();
        CHECK(access.dropdown_selected("dropdown_product") == "Hyper PLA");
        CHECK(access.sel().product_id == "creality-hyper-pla");
        CHECK_FALSE(access.is_dirty());
        close_editor_overlay();
    }
    SECTION("a product name the catalog does not carry shows as itself") {
        info.material = "PLA";
        info.brand = "Creality";
        info.product_name = "Shop Special";
        open();
        CHECK(access.dropdown_selected("dropdown_product") == "Shop Special");
        CHECK(access.sel().product_id.empty());
        close_editor_overlay();
    }
    SECTION("a variant the catalog lacks shows as the selected entry") {
        info.material = "PLA-Zebra";
        open();
        REQUIRE(access.sel().family == "PLA");
        REQUIRE(access.sel().variant == "Zebra");
        CHECK(access.dropdown_selected("dropdown_material") ==
              filament::compose_family_type("PLA", "Zebra"));
        CHECK_FALSE(access.is_dirty());
        close_editor_overlay();
    }
}

// A lane with no material opens on Assign Spool: the spool going in weighs what the lane
// reads or what is typed, else 1 kg. Back's Save commits the same form.
TEST_CASE_METHOD(ViewFixture, "a new spool on an unweighed lane saves as 1 kg",
                 "[ams_edit_overlay][weight][afc-edit-echo][spool-assign]") {
    struct Row {
        const char* name;
        float lane_remaining; ///< -1: the lane reads none
        float lane_total;
        const char* pick; ///< material, or nullptr for a color alone
        int typed;        ///< keypad grams, -1 for none
        bool by_back;     ///< committed by Back's Save, else Assign Spool
        const char* material;
        float remaining;
    };
    const auto row = GENERATE(values<Row>({
        {"a material picked", -1, -1, "PLA", -1, true, "PLA", 1000},
        {"a weight typed beside it stands", -1, -1, "PLA", 0, true, "PLA", 0},
        {"a color alone takes the material shown", -1, -1, nullptr, -1, true, "PLA", 1000},
        {"the lane's reading is kept", 640, 1000, "PLA", -1, false, "PLA", 640},
        {"Assign Spool, untouched", -1, -1, "PETG", -1, false, "PETG", 1000},
        {"Assign Spool after the keypad", -1, -1, "PETG", 400, false, "PETG", 400},
    }));
    CAPTURE(row.name);
    set_spoolman_available(false); // the local commit, no Spoolman save

    SlotInfo lane = untracked_slot_without_weights();
    lane.material.clear();
    lane.remaining_weight_g = row.lane_remaining;
    lane.total_weight_g = row.lane_total;
    std::optional<AmsEditOverlay::EditResult> result;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, lane, nullptr,
                                  [&](const AmsEditOverlay::EditResult& r) { result = r; }));
    pump(*this);
    REQUIRE(access.mode() == AmsEditOverlay::kModeAssign);

    if (row.pick) {
        REQUIRE(access.pick_dropdown("dropdown_material", row.pick));
    } else {
        access.call_apply_color(0x00FF00);
    }
    if (row.typed >= 0) {
        access.call_apply_weight(row.typed);
    }
    // The summary shows the weight the spool is committed at.
    CHECK(access.subject_text("ams_edit_remaining_text") ==
          std::to_string(static_cast<int>(row.remaining)) + " g");
    if (row.by_back) {
        access.call_handle_save();
    } else {
        access.call_assign_local();
    }
    pump(*this);

    REQUIRE(result.has_value());
    CHECK(result->saved);
    CHECK(result->slot_info.material == row.material);
    CHECK(result->slot_info.remaining_weight_g == Catch::Approx(row.remaining));
    CHECK(result->slot_info.total_weight_g == Catch::Approx(1000.0f));
}

TEST_CASE_METHOD(ViewFixture, "Reset to tag restores identity, not just the color",
                 "[ams_edit_overlay][dropdown][tag]") {
    // The slot opens DRIFTED from the tag (the values firmware last showed);
    // only a working reset can bring the tag's values back.
    helix::ams::TagReading tag;
    tag.material = "PETG";
    tag.brand = "Polymaker";
    tag.color_rgb = 0x112233;
    tag.total_weight_g = 1000;

    SlotInfo info = untracked_slot();
    info.material = "PLA";
    info.brand = "eSUN";
    info.color_rgb = 0xFF6600;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
    pump(*this);
    access.set_tag(tag);

    // The user moves the selection away, then resets.
    AmsEditOverlay::SpoolEditSelection moved = access.sel();
    moved.family = "ABS";
    access.set_sel(moved);
    access.click("btn_reset_tag");
    UpdateQueue::instance().drain();

    CHECK(access.working_info().material == "PETG");
    CHECK(access.working_info().brand == "Polymaker");
    CHECK(access.working_info().color_rgb == 0x112233);
    CHECK(access.working_info().total_weight_g == 1000);
    CHECK(access.sel().family == "PETG");
    CHECK(access.sel().brand == "Polymaker");

    // The reset moved the slot off its opened-on values, so Save is live.
    CHECK(access.is_dirty());

    close_editor_overlay();

    // The mirror case: a slot that OPENED on the tag's values resets clean.
    SlotInfo aligned = untracked_slot();
    aligned.material = *tag.material;
    aligned.brand = *tag.brand;
    aligned.color_rgb = *tag.color_rgb;
    aligned.total_weight_g = *tag.total_weight_g;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, aligned, nullptr, nullptr));
    pump(*this);
    access.set_tag(tag);
    AmsEditOverlay::SpoolEditSelection drift = access.sel();
    drift.family = "ABS";
    access.set_sel(drift);
    access.call_handle_reset_to_tag();
    UpdateQueue::instance().drain();
    CHECK(access.working_info().material == "PETG");
    CHECK_FALSE(access.is_dirty());

    close_editor_overlay();
}

TEST_CASE_METHOD(CommitViewFixture,
                 "a lane whose backend reads no tag badges the scan assigned to it",
                 "[ams_edit_overlay][tag][spool_tags]") {
    const SlotInfo lane = backend->get_slot_info(1);
    REQUIRE(lane.status != SlotStatus::EMPTY);
    REQUIRE_FALSE(backend->tag_reading(1));

    auto& tags = helix::spool_tags::controller();
    tags.attach([](const std::string&, const nlohmann::json&,
                   std::function<void(const nlohmann::json&)> ok,
                   std::function<void(const std::string&)>) { ok(nlohmann::json::object()); },
                [](int, const helix::spool_tags::Scan&, auto done) { done(std::nullopt); });
    nlohmann::json last = {{"uid", "04A1B2C3D4E5F6"}, {"material", lane.material}};
    if (lane.spoolman_id > 0) {
        last["spool_id"] = lane.spoolman_id;
    }
    tags.update_from_status(
        {{"lanetag_klipper", {{"contract", "1.0"}, {"pending", true}, {"last", last}}}});
    REQUIRE(tags.pick(1, "lane1"));

    REQUIRE(overlay.show_for_slot(test_screen(), 1, lane, nullptr, nullptr));
    pump(*this);
    const bool tagged = access.has_tag();
    const int material_badge =
        lv_subject_get_int(lv_xml_get_subject(nullptr, "ams_edit_tag_material"));
    close_editor_overlay();
    tags.detach();
    CHECK(tagged);
    CHECK(material_badge == 1);
}

TEST_CASE_METHOD(ViewFixture, "a combined material+notes save loses neither",
                 "[ams_edit_overlay][more][combined]") {
    // The identity prompt owns the save, and the Notes edit rides the
    // Update arm instead of being dropped.
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);

    SpoolInfo linked;
    linked.id = 7;
    linked.filament_id = 3;
    linked.vendor = "Bambu Lab";
    linked.material = "ASA";
    linked.color_hex = "8A949E";
    client.spoolman_mock().get_mock_spools().push_back(linked);

    set_spoolman_available(true);

    bool fired = false;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api,
                                  [&](const AmsEditOverlay::EditResult& r) { fired = r.saved; }));
    pump(*this);

    // Move the material AND edit the notes in one save.
    SlotInfo edited = access.working_info();
    edited.material = "PETG";
    access.set_working_info(edited);
    access.set_detail_field("detail_field_comment", "combined edit");
    UpdateQueue::instance().drain();

    access.call_handle_save();
    pump(*this);
    REQUIRE_FALSE(ModalStack::instance().stack_empty()); // Update / Unlink prompt

    // "Update in Spoolman" is the primary button.
    lv_obj_t* dlg = ModalStack::instance().top_dialog();
    REQUIRE(dlg != nullptr);
    lv_obj_t* confirm = lv_obj_find_by_name(dlg, "btn_primary");
    REQUIRE(confirm != nullptr);
    lv_obj_send_event(confirm, LV_EVENT_CLICKED, nullptr);
    UpdateQueue::instance().drain();
    process_lvgl(30);
    UpdateQueue::instance().drain();
    process_lvgl(30);

    CHECK(fired);
    // The notes reached the spool record alongside the identity move.
    bool notes_reached_spool = false;
    for (const auto& upd : client.spoolman_mock().spool_updates) {
        if (upd.patch.dump().find("combined edit") != std::string::npos) {
            notes_reached_spool = true;
        }
    }
    CHECK(notes_reached_spool);

    if (!fired) {
        close_editor_overlay();
    }
    set_spoolman_available(false);
}

namespace {
/// The mock's record for @p id, added when the inventory lacks one (a GET
/// serves the first match, so an existing record is edited, not shadowed).
SpoolInfo& mock_spool(MoonrakerClientMock& client, int id) {
    auto& spools = client.spoolman_mock().get_mock_spools();
    auto it =
        std::find_if(spools.begin(), spools.end(), [id](const SpoolInfo& s) { return s.id == id; });
    if (it == spools.end()) {
        SpoolInfo added;
        added.id = id;
        spools.push_back(added);
        return spools.back();
    }
    return *it;
}

} // namespace

/// The UI fixture plus a mock printer and API of the case's own.
struct MockApiUiFixture : ViewFixture {
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api{client, state};
};

TEST_CASE_METHOD(MockApiUiFixture,
                 "a relink reseeds the More section and never carries the old spool's fields",
                 "[ams_edit_overlay][more][relink]") {
    SpoolInfo& a = mock_spool(client, 7);
    a.filament_id = 3;
    a.vendor = "Bambu Lab";
    a.material = "ASA";
    a.color_hex = "8A949E";
    a.location = "Dry box 1";
    a.comment = "opened 5/3";
    SpoolInfo& b = mock_spool(client, 22);
    b.filament_id = 9;
    b.vendor = "eSUN";
    b.material = "PETG";
    b.color_hex = "FF6600";
    b.location = "Shelf B";
    b.comment = "";
    const SpoolInfo spool_b = b;
    set_spoolman_available(true);

    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api, nullptr));
    pump(*this);
    REQUIRE(access.field_text("detail_field_location") == "Dry box 1");

    access.scan_spool(spool_b);
    // Before B's record lands the fields are blank, not A's.
    CHECK(access.field_text("detail_field_location").empty());
    CHECK(access.field_text("detail_field_comment").empty());
    pump(*this);
    CHECK(access.field_text("detail_field_location") == "Shelf B");
    CHECK(access.detail_id() == 22);
    CHECK(access.working_info().spoolman_id == 22);

    // A Notes edit saves against B's record.
    access.set_detail_field("detail_field_comment", "on B");
    UpdateQueue::instance().drain();
    access.call_handle_save();
    for (int i = 0; i < 2; ++i) {
        UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    bool patched_b = false;
    for (const auto& upd : client.spoolman_mock().spool_updates) {
        patched_b = patched_b || upd.spool_id == 22;
        const std::string body = upd.patch.dump();
        CHECK(body.find("Dry box 1") == std::string::npos);
        CHECK(body.find("opened 5/3") == std::string::npos);
    }
    CHECK(patched_b);

    if (overlay.get_root() && NavigationManager::instance().is_panel_in_stack(overlay.get_root())) {
        close_editor_overlay();
    }
    set_spoolman_available(false);
}

TEST_CASE_METHOD(MockApiUiFixture,
                 "a late spool record never overwrites a relink, a pick or a reset",
                 "[ams_edit_overlay][more][relink][tag]") {
    SpoolInfo& a = mock_spool(client, 7);
    a.vendor = "Bambu Lab";
    a.material = "ASA";
    a.color_hex = "8A949E";
    a.location = "Dry box 1";
    set_spoolman_available(true);

    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api, nullptr));
    // The open-time fetch is queued; the user picks before it lands.
    REQUIRE(access.pick_dropdown("dropdown_material", "PLA"));
    pump(*this);
    CHECK(access.sel().family == "PLA"); // the record did not reset the pick
    CHECK(access.field_text("detail_field_location") == "Dry box 1");
    close_editor_overlay();

    // A relink made before A's record lands keeps B's identity.
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api, nullptr));
    SpoolInfo other;
    other.id = 31;
    other.vendor = "Sunlu";
    other.material = "PETG";
    access.scan_spool(other);
    pump(*this);
    CHECK(access.working_info().spoolman_id == 31);
    CHECK(access.working_info().brand == "Sunlu");
    CHECK(access.field_text("detail_field_location") != "Dry box 1");
    close_editor_overlay();

    // And so does a Reset to tag.
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api, nullptr));
    helix::ams::TagReading tag;
    tag.material = "PETG";
    tag.brand = "Polymaker";
    tag.color_rgb = 0x112233;
    access.set_tag(tag);
    access.call_handle_reset_to_tag();
    pump(*this);
    CHECK(access.working_info().material == "PETG");
    CHECK(access.working_info().brand == "Polymaker");
    CHECK(access.working_info().color_rgb == 0x112233);
    CHECK(access.sel().family == "PETG");
    close_editor_overlay();
    set_spoolman_available(false);
}

TEST_CASE_METHOD(ViewFixture, "pick-a-spool entry then Back builds Edit Spool from this slot alone",
                 "[ams_edit_overlay][picker][session]") {
    // A previous session on a tag-read ASA slot.
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), nullptr, nullptr));
    pump(*this);
    helix::ams::TagReading tag;
    tag.material = "ASA";
    tag.brand = "Bambu Lab";
    access.set_tag(tag);
    close_editor_overlay();

    // Picker-entry on an untracked PETG slot, then Back to the editor.
    REQUIRE(overlay.show_for_slot(test_screen(), 1, untracked_slot(), nullptr, nullptr, true));
    pump(*this);
    REQUIRE(access.mode() == AmsEditOverlay::kModeAssign);
    CHECK_FALSE(access.has_tag());
    access.call_handle_back();
    pump(*this);

    // Back on a pick-a-spool entry returns to the lane's own spool.
    CHECK(access.view() == AmsEditOverlay::kViewEditor);
    CHECK(access.mode() == AmsEditOverlay::kModeEdit);
    CHECK(access.sel().family == "PETG");
    CHECK(access.sel().brand == "Generic");
    CHECK(access.dropdown_selected("dropdown_material") == "PETG");
    CHECK(access.dropdown_selected("dropdown_brand") == "Generic");
    auto* reset_visible = lv_xml_get_subject(nullptr, "ams_edit_reset_tag_visible");
    REQUIRE(reset_visible != nullptr);
    CHECK(lv_subject_get_int(reset_visible) == 0);
    CHECK_FALSE(access.is_dirty());

    close_editor_overlay();
}

TEST_CASE_METHOD(ViewFixture, "the editor reopens while its last close is still sliding out",
                 "[ams_edit_overlay][session]") {
    // Overlays slide out only on the full-effects tier with animations on.
    ScopedTier tier(helix::PlatformTier::STANDARD);
    auto& display = DisplaySettingsManager::instance();
    const bool animations_were_enabled = display.get_animations_enabled();
    display.set_animations_enabled(true);

    auto& nav = NavigationManager::instance();
    std::vector<std::pair<int, bool>> completions;
    auto record = [&completions](const AmsEditOverlay::EditResult& r) {
        completions.emplace_back(r.slot_index, r.saved);
    };

    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, record));
    process_lvgl(400);
    lv_obj_t* root = overlay.get_root();
    REQUIRE(nav.is_panel_on_top(root));

    nav.go_back();
    UpdateQueue::instance().drain();
    process_lvgl(50);
    // Mid slide-out: the close has not reached the tree yet.
    REQUIRE(overlay.get_root() == root);
    REQUIRE_FALSE(nav.is_panel_in_stack(root));

    for (int slot : {1, 2}) {
        REQUIRE(overlay.show_for_slot(test_screen(), slot, tracked_slot(), nullptr, record));
        process_lvgl(400);
        REQUIRE(helix::test::widget_in_tree(overlay.get_root()));
        CHECK(nav.is_panel_on_top(overlay.get_root()));
        CHECK_FALSE(lv_obj_is_hidden(overlay.get_root()));

        nav.go_back();
        UpdateQueue::instance().drain();
        process_lvgl(50);
    }
    process_lvgl(400);
    CHECK(overlay.get_root() == nullptr);

    // Every session settles exactly once, the reopened-over ones included.
    const std::vector<std::pair<int, bool>> expected{{0, false}, {1, false}, {2, false}};
    CHECK(completions == expected);

    display.set_animations_enabled(animations_were_enabled);
}

TEST_CASE_METHOD(MockApiUiFixture,
                 "a Spoolman save completes though the editor is covered or closed",
                 "[ams_edit_overlay][save][session]") {
    enum class Gone { Covered, Closed, ClosedDuringMoreSave };
    const Gone gone = GENERATE(Gone::Covered, Gone::Closed, Gone::ClosedDuringMoreSave);
    CAPTURE(static_cast<int>(gone));
    SpoolInfo& a = mock_spool(client, 7);
    a.filament_id = 3;
    a.vendor = "Bambu Lab";
    a.material = "ASA";
    a.color_hex = "8A949E";
    a.comment = "";
    set_spoolman_available(true);

    std::vector<AmsEditOverlay::EditResult> results;
    REQUIRE(
        overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api,
                              [&](const AmsEditOverlay::EditResult& r) { results.push_back(r); }));
    pump(*this);

    if (gone == Gone::Covered) {
        access.set_detail_field("detail_field_comment", "covered");
        access.call_handle_save();
        access.drop_screen_lifetime(); // covered before the PATCH answers
    } else if (gone == Gone::Closed) {
        SlotInfo edited = access.working_info();
        edited.material = "PETG";
        access.set_working_info(edited);
        access.save_to_record();
        access.call_fire_completion(false); // a navbar tap closes it mid-save
    } else {
        access.call_apply_weight(321);                          // slot-side
        access.set_detail_field("detail_field_comment", "dry"); // spool record
        access.call_handle_save();
        access.call_fire_completion(false);
    }
    settle(*this);

    CHECK(std::any_of(results.begin(), results.end(), [&](const AmsEditOverlay::EditResult& r) {
        return r.saved && (gone != Gone::Closed || r.slot_info.material == "PETG") &&
               (gone != Gone::ClosedDuringMoreSave || r.slot_info.remaining_weight_g == 321);
    }));
    if (gone == Gone::ClosedDuringMoreSave) {
        const auto& updates = client.spoolman_mock().spool_updates;
        CHECK(std::any_of(updates.begin(), updates.end(), [](const auto& upd) {
            return upd.patch.dump().find("dry") != std::string::npos;
        }));
    }
    set_spoolman_available(false);
}

TEST_CASE_METHOD(ViewFixture, "the editor shows Spoolman's parts only for a linked spool",
                 "[ams_edit_overlay][more][add_link]") {
    set_spoolman_available(true);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr));
    pump(*this);
    CHECK_FALSE(access.shown("more_row")); // the logistics fields are Spoolman's
    CHECK(access.subject_text("ams_edit_spoolman_id").empty());
    close_editor_overlay();

    // Linked: the details row shows, and the header names the spool it saves to.
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), nullptr, nullptr));
    pump(*this);
    CHECK(access.shown("more_row"));
    CHECK(access.subject_text("ams_edit_spoolman_id") == "#7");
    close_editor_overlay();

    // No Spoolman: no details row, and Clear Lane stays.
    set_spoolman_available(false);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr));
    pump(*this);
    access.open_page(AmsEditOverlay::kPageFilament);
    CHECK_FALSE(access.shown("more_row"));
    access.open_page(AmsEditOverlay::kPageSummary);
    CHECK(access.shown("btn_clear_spool"));
    close_editor_overlay();
}

TEST_CASE_METHOD(ViewFixture, "a price the field rounds does not make the editor dirty",
                 "[ams_edit_overlay][more][price]") {
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), nullptr, nullptr));
    pump(*this);

    SpoolInfo fetched;
    fetched.id = 7;
    fetched.price = 19.995; // shown as 20.00 (or 19.99)
    fetched.location = "Shelf A";
    access.seed_detail_fetch(fetched);
    UpdateQueue::instance().drain();
    CHECK_FALSE(access.is_dirty());

    // A real edit of the price still counts.
    access.set_detail_field("detail_field_price", "21.50");
    CHECK(access.is_dirty());
    close_editor_overlay();
}

// [slow]: builds the whole editor overlay and its catalog.
TEST_CASE_METHOD(ViewFixture, "a material with few makers lists Generic once",
                 "[ams_edit_overlay][dropdown][callback][slow]") {
    const std::string browse = lv_tr("Browse catalog...");

    // PLA has many makers, HIPS one besides Generic, EVA only Generic. The slot's brand
    // spelling differs in case from the catalog's.
    for (const char* material : {"PLA", "HIPS", "EVA"}) {
        for (const char* row : {"dropdown_brand", "dropdown_material"}) {
            CAPTURE(material, row);
            SlotInfo info = untracked_slot();
            info.material = material;
            info.brand = "generic";
            REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
            pump(*this);

            const auto brands = split_options(access.dropdown_options("dropdown_brand"));
            const auto generics = std::count_if(brands.begin(), brands.end(), [](const auto& b) {
                return helix::text_io::equals_ignore_case(b, "Generic");
            });
            CHECK(generics == 1);
            REQUIRE_FALSE(brands.empty());
            CHECK(brands.front() == "Generic");
            CHECK(brands.back() == browse);
            CHECK(access.dropdown_selected("dropdown_brand") == "Generic");

            // Picking Browse opens the catalog sheet; the row keeps the real selection.
            const std::string before = access.dropdown_selected(row);
            REQUIRE_FALSE(access.catalog_sheet_visible());
            REQUIRE(access.pick_dropdown(row, browse));
            process_lvgl(5);
            CHECK(access.catalog_sheet_visible());
            CHECK(access.dropdown_selected(row) == before);
            CHECK(access.sel().family == material);

            access.hide_catalog_sheet();
            process_lvgl(5);
            close_editor_overlay();
        }
    }
}

TEST_CASE_METHOD(ViewFixture, "Browse catalog leaves the row intact and a pick sets the temps",
                 "[ams_edit_overlay][dropdown][browse][2029]") {
    SlotInfo info = untracked_slot(); // PETG, Generic
    info.nozzle_temp_min = 199;
    info.nozzle_temp_max = 201;
    info.bed_temp = 33;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
    pump(*this);
    auto* temps = lv_xml_get_subject(nullptr, "ams_edit_temp_text");
    REQUIRE(temps != nullptr);
    const std::string stored = lv_subject_get_string(temps);
    REQUIRE(stored.find("199") != std::string::npos);

    REQUIRE(access.pick_dropdown("dropdown_material", "Browse catalog..."));
    process_lvgl(10);
    // The sheet is up and the row still names the selection, not the entry.
    lv_obj_t* dlg = access.catalog_sheet_root();
    REQUIRE(dlg != nullptr);
    CHECK(access.dropdown_selected("dropdown_material") == "PETG");

    // A tap on the first product row the sheet lists is the pick.
    lv_obj_t* list = lv_obj_find_by_name(dlg, "product_list");
    REQUIRE(list != nullptr);
    const auto catalog = helix::printer::FilamentCatalog::load_full();
    lv_obj_t* row = nullptr;
    for (uint32_t i = 0; i < lv_obj_get_child_count(list); ++i) {
        lv_obj_t* child = lv_obj_get_child(list, static_cast<int32_t>(i));
        const char* name = lv_obj_get_name(child);
        if (name && catalog.resolve_id(name)) {
            row = child;
            break;
        }
    }
    REQUIRE(row != nullptr);
    lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    pump(*this);

    CHECK_FALSE(access.sel().product_id.empty());
    CHECK(std::string(lv_subject_get_string(temps)).find("199") == std::string::npos);

    // A product's own recommended nozzle temperature is staged for the Spoolman
    // filament a save may create, and a family with no product stages none.
    const auto* ef = catalog.resolve_id("coex-3d-coex-pla-plus-silk");
    REQUIRE(ef != nullptr);
    REQUIRE(ef->nozzle_recommended != (ef->nozzle_min + ef->nozzle_max) / 2);
    AmsEditOverlay::SpoolEditSelection sel;
    sel.family = "PLA";
    sel.brand = ef->brand;
    sel.product_id = ef->id;
    access.set_sel(sel);
    access.stage_selection();
    const SlotInfo staged = access.working_info();
    CHECK(staged.nozzle_temp_recommended == ef->nozzle_recommended);
    CHECK(helix::SpoolmanSlotSaver::new_filament_for(info, staged).extruder_temp ==
          ef->nozzle_recommended);
    sel.product_id.clear();
    access.set_sel(sel);
    access.stage_selection();
    CHECK(access.working_info().nozzle_temp_recommended == 0);
    close_editor_overlay();
}

namespace {
int subject_int(const char* name) {
    auto* subj = lv_xml_get_subject(nullptr, name);
    REQUIRE(subj != nullptr);
    return lv_subject_get_int(subj);
}
} // namespace

TEST_CASE_METHOD(ViewFixture, "each field the tag states carries its own badge",
                 "[ams_edit_overlay][tag]") {
    SlotInfo info = untracked_slot();
    info.material = "PETG";
    info.brand = "Polymaker";
    info.nozzle_temp_min = 230;
    info.nozzle_temp_max = 250;
    info.bed_temp = 80;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
    pump(*this);

    helix::ams::TagReading tag;
    tag.material = "PETG";
    tag.brand = "Polymaker";
    tag.color_rgb = info.color_rgb;
    tag.nozzle_temp_min = 230;
    tag.nozzle_temp_max = 250;
    tag.bed_temp = 80;
    access.set_tag(tag);
    access.call_update_tag_badges();
    CHECK(subject_int("ams_edit_tag_badge_visible") == 1);
    CHECK(subject_int("ams_edit_tag_material") == 1);
    CHECK(subject_int("ams_edit_tag_brand") == 1);
    CHECK(subject_int("ams_edit_tag_temps") == 1);
    CHECK(subject_int("ams_edit_tag_color") == 1);
    CHECK(subject_int("ams_edit_tag_product") == 0);

    // Moving the material off the tag's drops that badge (and the temps it
    // brought) and keeps the brand's.
    REQUIRE(access.pick_dropdown("dropdown_material", "PLA"));
    process_lvgl(5);
    CHECK(subject_int("ams_edit_tag_material") == 0);
    CHECK(subject_int("ams_edit_tag_temps") == 0);
    CHECK(subject_int("ams_edit_tag_brand") == 1);

    // Another color, from the first recent chip, drops the color's badge.
    const std::vector<lv_obj_t*> swatches = access.row_swatches();
    REQUIRE_FALSE(swatches.empty());
    lv_obj_t* preset = swatches.front();
    REQUIRE((lv_color_to_u32(helix::ui::swatch_color_of(preset)) & 0xFFFFFF) != info.color_rgb);
    lv_obj_send_event(preset, LV_EVENT_CLICKED, nullptr);
    process_lvgl(5);
    CHECK(access.details_color_set());
    CHECK(subject_int("ams_edit_tag_color") == 0);
    close_editor_overlay();
}

TEST_CASE_METHOD(MockApiUiFixture, "a cover that drops the open-time fetches re-runs them once",
                 "[ams_edit_overlay][more][session]") {
    SpoolInfo& a = mock_spool(client, 7);
    a.vendor = "Bambu Lab";
    a.material = "ASA";
    a.location = "Dry box 1";

    // Spoolman comes up after the editor opened, so the fetches start from an
    // activation instead of from the open.
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api, nullptr));
    pump(*this);
    set_spoolman_available(true);

    // What NavigationManager runs when something (keypad, scanner) covers the
    // editor and is dismissed.
    auto cover_and_return = [&]() {
        overlay.on_deactivate(DeactivateReason::NavigateAway);
        pump(*this);
        const std::string under_cover = access.field_text("detail_field_location");
        overlay.on_activate();
        return under_cover;
    };

    cover_and_return(); // the return sends both fetches
    // Covered again before either answer is applied: both die with the cover.
    CHECK(cover_and_return().empty());
    pump(*this);
    CHECK(access.field_text("detail_field_location") == "Dry box 1");

    // Both landed: the next cover costs no request.
    const int sent = client.call_count("server.spoolman.proxy");
    cover_and_return();
    pump(*this);
    CHECK(client.call_count("server.spoolman.proxy") == sent);

    close_editor_overlay();
    set_spoolman_available(false);
}

TEST_CASE_METHOD(ViewFixture, "the editor's non-swatch targets reach 44px",
                 "[ams_edit_overlay][touch]") {
    auto check_44 = [&](const char* name) {
        INFO(name);
        REQUIRE(access.shown(name));
        const lv_area_t a = access.click_area(name);
        CHECK(lv_area_get_width(&a) >= 44);
        CHECK(lv_area_get_height(&a) >= 44);
    };

    set_spoolman_available(true);
    // The summary.
    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr));
    pump(*this);
    check_44("filament_tile");
    check_44("color_tile");
    check_44("remaining_tile");
    check_44("btn_my_spools");
    check_44("btn_clear_spool");
    // The Filament screen's tag bar.
    access.open_page(AmsEditOverlay::kPageFilament);
    auto* reset_visible = lv_xml_get_subject(nullptr, "ams_edit_reset_tag_visible");
    REQUIRE(reset_visible != nullptr);
    lv_subject_set_int(reset_visible, 1);
    process_lvgl(5);
    check_44("btn_reset_tag");
    lv_subject_set_int(reset_visible, 0);
    // The New Spool list's bottom action.
    access.open_page(AmsEditOverlay::kPageList);
    access.set_cached_spools(two_spools());
    access.call_render_spool_list("");
    process_lvgl(5);
    check_44("btn_add_new");
    close_editor_overlay();

    // The empty lane.
    SlotInfo ran_out = untracked_slot();
    ran_out.status = SlotStatus::EMPTY;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, ran_out, nullptr, nullptr));
    pump(*this);
    check_44("btn_same_filament");
    check_44("btn_choose_spool");
    close_editor_overlay();

    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), nullptr, nullptr));
    pump(*this);
    check_44("more_row");
    close_editor_overlay();
    set_spoolman_available(false);
}

namespace {
/// A linked slot 0 on spool 7, Spoolman reachable, the record landed.
void open_linked_editor(LVGLUITestFixture& fixture, MoonrakerClientMock& client,
                        MoonrakerAPIMock& api, AmsEditOverlay::CompletionCallback cb) {
    SpoolInfo& a = mock_spool(client, 7);
    a.filament_id = 3;
    a.vendor = "Bambu Lab";
    a.material = "ASA";
    a.color_hex = "8A949E";
    a.comment = "";
    set_spoolman_available(true);
    REQUIRE(get_ams_edit_overlay().show_for_slot(fixture.test_screen(), 0, tracked_slot(), &api,
                                                 std::move(cb)));
    pump(fixture);
}
} // namespace

// Notes go in their own PATCH beside the spool's; either write can be the one that fails.
TEST_CASE_METHOD(MockApiUiFixture, "a chained More PATCH that fails says so and still commits",
                 "[ams_edit_overlay][save][more]") {
    const bool notes_fail = GENERATE(true, false); // else the weight write, after the notes
    CAPTURE(notes_fail);
    bool saved = false;
    open_linked_editor(*this, client, api,
                       [&](const AmsEditOverlay::EditResult& r) { saved = saved || r.saved; });
    if (notes_fail) {
        SlotInfo edited = access.working_info();
        edited.material = "PETG";
        access.set_working_info(edited);
    } else {
        access.call_apply_weight(321);
    }
    access.set_detail_field("detail_field_comment", "dry");
    client.spoolman_mock().refuse_spool_patch_key = notes_fail ? "comment" : "remaining_weight";
    std::vector<std::string> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& msg, uint32_t) { toasts.push_back(msg); });
    access.call_handle_save();
    if (notes_fail) {
        pump(*this);
        lv_obj_t* dlg = ModalStack::instance().top_dialog();
        REQUIRE(dlg != nullptr);
        lv_obj_send_event(lv_obj_find_by_name(dlg, "btn_primary"), LV_EVENT_CLICKED, nullptr);
    }
    settle(*this);
    helix::ui::set_test_toast_hook(nullptr);

    if (notes_fail) {
        CHECK(saved);
        CHECK(std::any_of(toasts.begin(), toasts.end(), [](const std::string& t) {
            return t.find("notes didn't save") != std::string::npos;
        }));
    } else {
        const auto& updates = client.spoolman_mock().spool_updates;
        REQUIRE(std::any_of(updates.begin(), updates.end(), [](const auto& upd) {
            return upd.patch.dump().find("dry") != std::string::npos;
        }));
        // Told in the editor that stays open, not in a toast.
        CHECK(toasts.empty());
        const std::string said = access.save_error();
        CHECK(said.find("saved the price, location, lot and notes") != std::string::npos);
        CHECK(said.find("Nothing changed on this printer") == std::string::npos);
    }
    set_spoolman_available(false);
}

// The lane's own settings: Assigned Tool and the Endless Spool backup

namespace {
/// Open the editor on @p slot as the AMS panels do, with the slot as the
/// backend holds it. @p completions counts the completion callbacks and
/// @p last_saved records the last one's verdict.
void show_editor_on_lane(LVGLUITestFixture& fx, AmsBackendMock& backend, int slot,
                         int* completions = nullptr, bool* last_saved = nullptr) {
    auto& overlay = get_ams_edit_overlay();
    REQUIRE(overlay.show_for_slot(fx.test_screen(), slot, backend.get_slot_info(slot), nullptr,
                                  [completions, last_saved](const AmsEditOverlay::EditResult& r) {
                                      if (completions) {
                                          ++*completions;
                                      }
                                      if (last_saved) {
                                          *last_saved = r.saved;
                                      }
                                  }));
    pump(fx);
}

void set_material(AmsBackendMock& backend, int slot, const char* material) {
    SlotInfo info = backend.get_slot_info(slot);
    info.material = material;
    info.status = SlotStatus::AVAILABLE;
    REQUIRE(helix::test::apply_edit(backend, slot, info).success());
}

} // namespace

TEST_CASE_METHOD(CommitViewFixture, "an Assigned Tool pick is written through the backend at Save",
                 "[ams_edit_overlay][lane_settings]") {
    REQUIRE(helix::ui::lane_settings::show_tool_row(backend));
    std::vector<std::pair<ToastSeverity, std::string>> toasts;
    helix::ui::set_test_toast_hook([&](ToastSeverity sev, const std::string& msg, uint32_t) {
        toasts.emplace_back(sev, msg);
    });

    int completions = 0;
    bool saved = true;
    show_editor_on_lane(*this, *backend, 2, &completions, &saved);
    // The summary's lane line opens the Lane Settings page.
    REQUIRE(access.shown("lane_line"));
    CHECK(access.subject_text("ams_edit_lane_title")
              .find(helix::ui::noun_text(helix::ui::LaneNoun::Gate)) != std::string::npos);
    CHECK(access.subject_text("ams_edit_lane_line") == "Assigned T2 · Pauses on runout");
    access.click("lane_line");
    REQUIRE(access.page() == AmsEditOverlay::kPageLane);

    REQUIRE(access.shown("tool_dropdown_row"));
    REQUIRE(helix::ui::lane_settings::assigned_tool(*backend, 2) == 2);
    const int t0_before = backend->get_tool_mapping()[0];
    REQUIRE(t0_before != 2);
    CHECK(access.dropdown_selected("tool_dropdown") == "T2");

    // The pick waits for Save, which makes the same backend call the slot menu makes, and
    // the shared-lane warning names both tools by their labels.
    REQUIRE(access.pick_dropdown("tool_dropdown", "T0"));
    pump(*this);
    CHECK(backend->get_tool_mapping()[0] == t0_before);
    CHECK(access.subject_text("ams_edit_lane_line").rfind("Assigned T0", 0) == 0);
    access.call_handle_back();
    REQUIRE(access.page() == AmsEditOverlay::kPageSummary);
    REQUIRE(AmsEditOverlayViewTestAccess::subject_int("ams_edit_dirty") == 1);
    access.call_handle_save();
    pump(*this);
    CHECK(backend->get_tool_mapping()[0] == 2);
    CHECK_FALSE(access.is_dirty());
    helix::ui::set_test_toast_hook(nullptr);
    REQUIRE(toasts.size() == 1);
    CHECK(toasts[0].first == ToastSeverity::WARNING);
    CHECK(toasts[0].second.find("T0") != std::string::npos);
    CHECK(toasts[0].second.find("T2") != std::string::npos);
    CHECK(completions == 0); // no slot edit is sent
    close_editor_overlay();
}

TEST_CASE_METHOD(BoxWinsFixture,
                 "a refused Assigned Tool write at Save rolls the lane back and says what saved",
                 "[ams_edit_overlay][lane_settings]") {
    auto owned = std::make_unique<RefusingBoxBackend>(4);
    RefusingBoxBackend* refusing = owned.get();
    backend = refusing;
    AmsState::instance().set_backend(std::move(owned));
    refusing->refuse_tool = true;
    open(false, backend->get_slot_info(0));
    access.open_page(AmsEditOverlay::kPageLane);
    const std::string before = access.dropdown_selected("tool_dropdown");
    REQUIRE(access.pick_dropdown("tool_dropdown", "T1"));
    access.call_handle_save();
    settle();
    // The pick is written at Save and refused: the lane goes back.
    SECTION("only the lane changed") {
        CHECK(access.dropdown_selected("tool_dropdown") == before);
        CHECK_FALSE(access.dirty());
        CHECK(access.save_state() == AmsEditOverlayViewTestAccess::kSaveFailed);
        CHECK(access.save_error() == "The lane settings weren't changed.");
        CHECK_FALSE(fired);
    }
    close_editor_overlay();
}

namespace {
void link_spool(AmsBackendMock& backend, int slot, int spool_id) {
    SlotInfo info = backend.get_slot_info(slot);
    info.spoolman_id = spool_id;
    helix::test::apply_edit(backend, slot, info);
}

/// The lane the row listing @p spool_id says holds it, "" for none. Use stays on every
/// row: it moves the spool.
std::string held_in(AmsEditOverlayViewTestAccess& access, lv_obj_t* list, int spool_id) {
    const std::vector<int> ids = access.listed_ids();
    for (size_t i = 0; i < ids.size(); ++i) {
        if (ids[i] == spool_id) {
            lv_obj_t* row = lv_obj_get_child(list, static_cast<int32_t>(i));
            CHECK_FALSE(lv_obj_has_state(lv_obj_find_by_name(row, "row_use"), LV_STATE_DISABLED));
            const std::string detail = lv_label_get_text(lv_obj_find_by_name(row, "row_detail"));
            const std::string marker = " · in ";
            const size_t at = detail.find(marker);
            return at == std::string::npos ? std::string() : detail.substr(at + marker.size());
        }
    }
    FAIL("no row for spool " << spool_id);
    return std::string();
}
} // namespace

TEST_CASE_METHOD(CommitViewFixture,
                 "the list names the lane holding each spool, never the lane's own",
                 "[ams_edit_overlay][picker][lane_truth]") {
    // A spool is in use when a lane links it; a tool holds no spool of its own.
    link_spool(*backend, 2, 9001);
    link_spool(*backend, 0, 9002);

    std::vector<SpoolInfo> spools(2);
    spools[0].id = 9001;
    spools[0].material = "PLA";
    spools[1].id = 9002;
    spools[1].material = "PETG";

    // The external spool feeds through no lane, so every lane's spool is taken.
    bool external = false;
    SECTION("the lane's own editor") {
        SlotInfo lane = backend->get_slot_info(2);
        lane.spoolman_id = 9001;
        REQUIRE(overlay.show_for_slot(test_screen(), 2, lane, nullptr, nullptr,
                                      /*open_on_picker=*/true));
    }
    SECTION("the external spool's editor") {
        external = true;
        SlotInfo info;
        info.slot_index = kExternalSpoolSlot;
        REQUIRE(overlay.show_for_slot(test_screen(), kExternalSpoolSlot, info, nullptr, nullptr,
                                      /*open_on_picker=*/true));
    }
    pump(*this);

    access.set_cached_spools(spools);
    access.call_render_spool_list("");
    pump(*this);

    lv_obj_t* list = access.widget("picker_spool_list");
    REQUIRE(list != nullptr);
    CHECK(held_in(access, list, 9001) == (external ? "Gate 3" : ""));
    CHECK(held_in(access, list, 9002) == "Gate 1");

    close_editor_overlay();
}

TEST_CASE_METHOD(CommitViewFixture,
                 "a Runout Backup pick is written at Save and the page says what a runout does",
                 "[ams_edit_overlay][lane_settings][endless_spool]") {
    set_material(*backend, 1, "PLA");
    set_material(*backend, 2, "PLA");
    set_material(*backend, 3, "ABS");
    REQUIRE(helix::ui::lane_settings::backup_of(*backend, 1) == -1);

    show_editor_on_lane(*this, *backend, 1);
    access.open_page(AmsEditOverlay::kPageLane);

    REQUIRE(access.shown("backup_dropdown_row"));
    CHECK(access.dropdown_selected("backup_dropdown") == "None");
    CHECK(access.subject_text("ams_edit_runout_text") ==
          "When this spool runs out, the print pauses.");

    SECTION("a compatible lane is written at Save") {
        AmsState::instance().init_subjects(true);
        lv_subject_t* endless = lv_xml_get_subject(nullptr, "ams_endless_state");
        REQUIRE(endless != nullptr);
        lv_subject_set_int(endless, static_cast<int>(printer::EndlessSpoolStatusKind::On));
        REQUIRE(access.pick_dropdown("backup_dropdown", "Gate 3"));
        UpdateQueue::instance().drain();
        CHECK(helix::ui::lane_settings::backup_of(*backend, 1) == -1);
        CHECK(access.subject_text("ams_edit_runout_text") ==
              "When this spool runs out, printing continues from Gate 3.");
        // Switching off at the printer leaves a backup that does nothing.
        lv_subject_set_int(endless, static_cast<int>(printer::EndlessSpoolStatusKind::Off));
        REQUIRE(access.pick_dropdown("backup_dropdown", "Gate 3"));
        CHECK(access.subject_text("ams_edit_runout_text") ==
              "When this spool runs out, the print pauses.");
        access.call_handle_back();
        access.call_handle_save();
        UpdateQueue::instance().drain();
        CHECK(helix::ui::lane_settings::backup_of(*backend, 1) == 2);
    }

    SECTION("an incompatible lane is refused at the pick and nothing is staged") {
        std::vector<std::pair<ToastSeverity, std::string>> toasts;
        helix::ui::set_test_toast_hook([&](ToastSeverity sev, const std::string& msg, uint32_t) {
            toasts.emplace_back(sev, msg);
        });
        REQUIRE(access.pick_dropdown("backup_dropdown", "Gate 4 (incompatible)"));
        helix::ui::set_test_toast_hook(nullptr);
        REQUIRE(toasts.size() == 1);
        CHECK(toasts[0].first == ToastSeverity::ERROR);
        CHECK(access.dropdown_selected("backup_dropdown") == "None");
        CHECK_FALSE(access.is_dirty());
        close_editor_overlay();
        CHECK(helix::ui::lane_settings::backup_of(*backend, 1) == -1);
    }
}

TEST_CASE_METHOD(CommitViewFixture,
                 "the lane rows stay hidden where the backend has no such capability",
                 "[ams_edit_overlay][lane_settings]") {
    SECTION("which settings rows the page shows") {
        struct Row {
            const char* name;
            bool sends_at_print; ///< a mapping table the backend cannot write
            bool remap_ready;
            bool endless_spool;
            bool tool_row;
            bool backup_row;
        };
        const auto row = GENERATE(values<Row>({
            {"both supported", false, true, true, true, true},
            {"unwritable mapping table", true, true, true, false, true},
            {"remap route not ready", false, false, true, false, true},
            {"no Endless Spool", false, true, false, true, false},
        }));
        CAPTURE(row.name);
        if (row.sends_at_print) {
            backend->set_remap_strategy(AmsBackend::RemapStrategy::PrePrintSend);
        }
        backend->set_remap_ready(row.remap_ready);
        backend->set_endless_spool_supported(row.endless_spool);
        show_editor_on_lane(*this, *backend, 1);
        access.open_page(AmsEditOverlay::kPageLane);
        CHECK(access.shown("tool_dropdown_row") == row.tool_row);
        CHECK(access.shown("backup_dropdown_row") == row.backup_row);
        if (row.tool_row) {
            CHECK_FALSE(lv_obj_has_state(access.widget("tool_dropdown"), LV_STATE_DISABLED));
            CHECK_FALSE(access.shown("tool_refusal"));
        }
    }
    SECTION("a remap the backend refuses: Assigned Tool disabled, with the reason") {
        struct RefusingBackend : AmsBackendMock {
            using AmsBackendMock::AmsBackendMock;
            AmsError can_set_tool_mapping(int, int) const override {
                return AmsError(AmsResult::NOT_SUPPORTED, "refused", "Tools are assigned elsewhere",
                                "", -1);
            }
        };
        auto owned = std::make_unique<RefusingBackend>(4);
        backend = owned.get();
        AmsState::instance().clear_backends();
        AmsState::instance().set_backend(std::move(owned));
        show_editor_on_lane(*this, *backend, 1);
        access.open_page(AmsEditOverlay::kPageLane);
        REQUIRE(access.shown("tool_dropdown_row"));
        CHECK(lv_obj_has_state(access.widget("tool_dropdown"), LV_STATE_DISABLED));
        REQUIRE(access.shown("tool_refusal"));
        CHECK(std::string(lv_label_get_text(access.widget("tool_refusal"))) ==
              "Tools are assigned elsewhere");
    }
    SECTION("neither: the summary has no lane line") {
        backend->set_remap_strategy(AmsBackend::RemapStrategy::PrePrintSend);
        backend->set_endless_spool_supported(false);
        show_editor_on_lane(*this, *backend, 1);
        CHECK_FALSE(access.shown("lane_line"));
    }
    SECTION("only read-only settings: the summary states the runout, read-only") {
        backend->set_remap_strategy(AmsBackend::RemapStrategy::PrePrintSend);
        backend->set_endless_spool_editable(false);
        show_editor_on_lane(*this, *backend, 1);
        // The firmware picks the spool: its own status sentence, and nothing
        // to open (the mock's refill cannot be switched).
        REQUIRE(access.shown("lane_line"));
        CHECK(access.subject_text("ams_edit_lane_line").rfind("Switches to another spool on", 0) ==
              0);
        CHECK_FALSE(access.shown("lane_line_chevron"));
        access.click("lane_line");
        CHECK(access.page() == AmsEditOverlay::kPageSummary);
    }
    SECTION("a read-only backup is shown disabled") {
        set_material(*backend, 1, "PLA");
        set_material(*backend, 2, "PLA");
        // Set while it is still editable: a read-only backup is the firmware's.
        REQUIRE(backend->set_endless_spool_backup(1, 2).success());
        backend->set_endless_spool_editable(false);
        show_editor_on_lane(*this, *backend, 1);
        access.open_page(AmsEditOverlay::kPageLane);
        REQUIRE(access.shown("backup_dropdown_row"));
        CHECK(lv_obj_has_state(access.widget("backup_dropdown"), LV_STATE_DISABLED));
        CHECK(access.dropdown_selected("backup_dropdown") == "Gate 3");
    }
    SECTION("the external spool is not a lane") {
        REQUIRE(overlay.show_for_slot(test_screen(), -2, SlotInfo{}, nullptr, nullptr));
        pump(*this);
        CHECK_FALSE(access.shown("lane_line"));
    }
    close_editor_overlay();
}

// A spool that ran out has to come off the slot even while Spoolman is down,
// and a printer with no filament system has no lane menu to do it from.
TEST_CASE_METHOD(CommitViewFixture, "Clear takes a linked external spool off with Spoolman offline",
                 "[ams_edit_overlay][spool_edit][clear_spool]") {
    set_spoolman_available(false);
    AmsState::instance().init_subjects(true);
    AmsState::instance().set_backend(nullptr);
    UpdateQueue::instance().drain();

    SlotInfo linked = tracked_slot();
    linked.slot_index = -2;
    linked.global_index = -2;
    helix::AmsStateTestAccess::seed_external_spool(linked);
    REQUIRE(AmsState::instance().get_external_spool_info().has_value());

    bool fired = false;
    AmsEditOverlay::EditResult captured;
    REQUIRE(overlay.show_for_slot(test_screen(), -2, linked, nullptr,
                                  [&](const AmsEditOverlay::EditResult& r) {
                                      fired = true;
                                      captured = r;
                                  }));
    pump(*this);
    access.call_enter_editor();
    pump(*this);
    REQUIRE(access.view() == AmsEditOverlay::kViewEditor);
    CHECK(access.clear_visible() == 1);

    access.click("btn_clear_spool");
    pump(*this);
    // It asks first; Spoolman is offline, so there is nothing to archive.
    REQUIRE_FALSE(ModalStack::instance().stack_empty());
    CHECK(helix::test::top_modal_text().find("Clear External Spool?") != std::string::npos);
    helix::test::answer_top_modal("btn_primary");
    process_lvgl(10);

    const auto ext = AmsState::instance().get_external_spool_info();
    CHECK((!ext || (ext->spoolman_id == 0 && ext->material.empty())));
    // The editor stays, on the empty page, remembering what came out.
    for (int i = 0; i < 4; ++i) {
        UpdateQueue::instance().drain();
    }
    CHECK(access.page() == AmsEditOverlay::kPageEmpty);
    // "Bambu Lab ASA" names its material, so the line under it is the color.
    CHECK(access.subject_text("ams_edit_last_product").find("ASA") != std::string::npos);
    CHECK_FALSE(fired);

    // The clear is the commit; the caller must not commit the editor's copy over it.
    access.call_handle_back();
    UpdateQueue::instance().drain();
    REQUIRE(fired);
    CHECK_FALSE(captured.saved);
}

// Save waits for the lane to hold it

namespace {

/// A tool changer whose lane records are its only identity, on the mock
/// Moonraker, as AmsState's backend.
class RecordBackedChanger : public helix::AmsBackendToolChanger {
  public:
    explicit RecordBackedChanger(helix::IMoonrakerAPI* api)
        : helix::AmsBackendToolChanger(api, nullptr) {
        set_discovered_tools({"T0", "T1"});
        running_ = true;
    }
    helix::AmsError execute_gcode(const std::string&) override {
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError execute_gcode(const std::string&, helix::SharedCallback<void()>) override {
        return helix::AmsErrorHelper::success();
    }
    /// The filament operation the system reports, on the head it works.
    void set_operation(AmsAction action, int working_slot) {
        operation_ = action;
        working_slot_ = working_slot;
    }
    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = helix::AmsBackendToolChanger::get_system_info();
        if (operation_ != AmsAction::IDLE) {
            info.action = operation_;
            info.operation_working_slot = working_slot_;
        }
        return info;
    }
    BackendTraits traits() const override {
        BackendTraits t = helix::AmsBackendToolChanger::traits();
        t.tool_noun = helix::ui::LaneNoun::Toolhead;
        return t;
    }

  private:
    AmsAction operation_ = AmsAction::IDLE;
    int working_slot_ = -1;
};

void settle() {
    for (int i = 0; i < 4; ++i) {
        UpdateQueue::instance().drain();
    }
}

struct SaveAckFixture : ViewFixture {
    MoonrakerClientMock client;
    MoonrakerAPIMock api;
    RecordBackedChanger* backend = nullptr;

    SaveAckFixture() : api(client, get_printer_state()) {
        auto& ams = AmsState::instance();
        ams.clear_backends();
        ams.deinit_subjects();
        get_printer_state().init_subjects(false);
        ams.init_subjects(false);
        get_printer_state().capabilities_state().set_spoolman_available(false);

        client.mock_db_set("lane_data", "T1",
                           {{"lane", "1"}, {"material", "PLA"}, {"color", "#FFFFFF"}});
        auto owned = std::make_unique<RecordBackedChanger>(&api);
        backend = owned.get();
        ams.set_backend(std::move(owned));
        ams.set_moonraker_api(&api);
        helix::ToolChangerTestAccess::call_on_started(*backend);
        settle();
        REQUIRE(backend->get_slot_info(1).material == "PLA");
    }

    ~SaveAckFixture() override {
        auto& ams = AmsState::instance();
        ams.set_moonraker_api(nullptr);
        UpdateQueue::instance().drain();
        ams.clear_backends();
        UpdateQueue::instance().drain();
        ams.deinit_subjects();
    }

    void describe_lane0() {
        SlotInfo lane = backend->get_slot_info(0);
        lane.material = "PLA";
        REQUIRE(helix::test::apply_edit(*backend, 0, lane).success());
        settle();
        REQUIRE(backend->get_slot_info(0).material == "PLA");
    }

    /// Open the editor on @p lane with the shared lane consumer, as Home's Active Spool does.
    void open_on(int lane, std::optional<SlotInfo> info = std::nullopt) {
        REQUIRE(overlay.show_for_slot(
            test_screen(), lane, info ? *info : backend->get_slot_info(lane), &api,
            [](const AmsEditOverlay::EditResult& r) { AmsEditOverlay::commit_result_to_lane(r); }));
        pump(*this);
        settle();
    }

    /// Confirm color @p cell on the color page, then Save.
    void confirm_color(int cell) {
        access.call_open_color_page();
        settle();
        auto& page = helix::ui::get_color_picker_page();
        REQUIRE(page.view().attached());
        page.view().pick_cell(cell);
        page.confirm();
        settle();
        process_lvgl(400);
        access.call_handle_save();
        settle();
    }

    /// Open the editor on lane 1 with the production consumer's commit, stage
    /// PETG and press Save.
    void save_petg(AmsEditOverlayViewTestAccess& access,
                   std::optional<uint32_t> color = std::nullopt) {
        auto& overlay = get_ams_edit_overlay();
        REQUIRE(overlay.show_for_slot(
            test_screen(), 1, backend->get_slot_info(1), &api,
            [](const AmsEditOverlay::EditResult& r) {
                if (!r.saved || r.slot_index < 0) {
                    return;
                }
                const SlotInfo original =
                    AmsState::instance().get_backend()->get_slot_info(r.slot_index);
                (void)AmsState::instance().commit_slot_edit(r.slot_index, original, r.slot_info);
            }));
        pump(*this);
        SlotInfo edited = backend->get_slot_info(1);
        edited.material = "PETG";
        access.set_working_info(edited);
        if (color) {
            access.call_apply_color(*color);
        }
        access.call_handle_save();
        UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(SaveAckFixture, "a color confirmed after a strip switch lands on the lane shown",
                 "[ams_edit_overlay][save_ack][lane_strip]") {
    open_on(1);
    describe_lane0();
    const uint32_t lane1_before = backend->get_slot_info(1).color_rgb;
    const uint32_t lane0_before = backend->get_slot_info(0).color_rgb;
    const uint32_t picked = helix::color_palette(helix::ColorPalette::Filament)[31];
    REQUIRE(picked != lane1_before);
    REQUIRE(picked != lane0_before);

    // Tap lane 1's chip in the strip.
    lv_obj_t* strip = access.widget("lane_strip");
    REQUIRE(strip != nullptr);
    lv_obj_send_event(lv_obj_get_child(strip, 0), LV_EVENT_CLICKED, nullptr);
    settle();
    REQUIRE(access.subject_int("ams_edit_lane_selected") == 0);

    confirm_color(31);
    CHECK(backend->get_slot_info(0).color_rgb == picked);
    CHECK(backend->get_slot_info(1).color_rgb == lane1_before);
    close_editor_overlay();
}

TEST_CASE_METHOD(
    SaveAckFixture,
    "a change queued behind a save is delivered to its own lane after the editor closes",
    "[ams_edit_overlay][save_ack][lane_strip]") {
    const uint32_t picked = helix::color_palette(helix::ColorPalette::Filament)[31];
    describe_lane0();
    const float lane0_weight = backend->get_slot_info(0).remaining_weight_g;

    open_on(1);
    client.defer_next("server.database.post_item");
    confirm_color(31);
    REQUIRE(access.save_state() == 1);
    access.confirm_weight(250); // queued behind the running save
    // Leave the way a navbar tap does: the stack is cleared with no Back.
    NavigationManager::instance().go_back();
    settle();
    process_lvgl(400);

    // Lane 1's save lands; the change that waited follows it, on lane 1.
    client.fire_deferred("server.database.post_item");
    settle();
    CHECK(backend->get_slot_info(1).color_rgb == picked);
    CHECK(backend->get_slot_info(1).remaining_weight_g == Catch::Approx(250.0f));

    // Lane 1's second edit never reaches lane 0.
    open_on(0);
    confirm_color(12);
    CHECK(backend->get_slot_info(0).remaining_weight_g == Catch::Approx(lane0_weight));
    CHECK(backend->get_slot_info(0).color_rgb ==
          helix::color_palette(helix::ColorPalette::Filament)[12]);
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "a refused save of a lane the editor left toasts that lane's name",
                 "[ams_edit_overlay][save_ack][lane_strip]") {
    std::vector<std::string> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& msg, uint32_t) { toasts.push_back(msg); });
    open_on(1);
    client.defer_next("server.database.post_item");
    confirm_color(31);
    REQUIRE(access.save_state() == 1);

    access.call_switch_lane(0);
    settle();
    client.fire_deferred_error("server.database.post_item",
                               MoonrakerError::unknown("database is read-only"));
    settle();
    helix::ui::set_test_toast_hook(nullptr);
    REQUIRE_FALSE(toasts.empty());
    CHECK(toasts.back().find("database is read-only") != std::string::npos);
    INFO(toasts.back());
    CHECK(toasts.back().rfind("Tool 2: ", 0) == 0);
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "a scanned label is saved to the lane, not only staged",
                 "[ams_edit_overlay][save_ack][live_save]") {
    save_petg(access);
    settle();
    REQUIRE(backend->get_slot_info(1).material == "PETG");
    SpoolInfo scanned;
    scanned.vendor = "Polymaker";
    scanned.material = "ABS";
    scanned.color_hex = "#FF0000";
    scanned.remaining_weight_g = 800.0f;
    scanned.initial_weight_g = 1000.0f;
    access.scan_spool(scanned);
    settle();
    CHECK(backend->get_slot_info(1).material == "ABS");
    CHECK(backend->get_slot_info(1).brand == "Polymaker");
    CHECK_FALSE(access.dirty());
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "a clean editor shows the lane's filament as a print uses it up",
                 "[ams_edit_overlay][save_ack][live_save]") {
    save_petg(access);
    settle();
    SlotInfo used = backend->get_slot_info(1);
    used.remaining_weight_g = 123.0f;
    REQUIRE(helix::test::apply_edit(*backend, 1, used).success());
    AmsState::instance().bump_slots_version();
    settle();
    CHECK(access.working_info().remaining_weight_g == Catch::Approx(123.0f));
    CHECK_FALSE(access.dirty());
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture,
                 "a confirm writes only what the user changed over a lane that moved on",
                 "[ams_edit_overlay][save_ack][live_save]") {
    SlotInfo start = backend->get_slot_info(1);
    start.remaining_weight_g = 800.0f;
    start.total_weight_g = 1000.0f;
    REQUIRE(helix::test::apply_edit(*backend, 1, start).success());
    save_petg(access);
    settle();
    const uint32_t picked = helix::color_palette(helix::ColorPalette::Filament)[31];
    access.call_open_color_page();
    settle();
    auto& page = helix::ui::get_color_picker_page();
    REQUIRE(page.view().attached());
    page.view().pick_cell(31);
    // While the color page is open the lane's filament is used up.
    SlotInfo used = backend->get_slot_info(1);
    used.remaining_weight_g = 123.0f;
    REQUIRE(helix::test::apply_edit(*backend, 1, used).success());
    AmsState::instance().bump_slots_version();
    settle();
    page.confirm();
    settle();
    process_lvgl(400);
    access.call_handle_save();
    settle();
    CHECK(backend->get_slot_info(1).color_rgb == picked);
    CHECK(backend->get_slot_info(1).remaining_weight_g == Catch::Approx(123.0f));
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture,
                 "Other on a lane with no material asks for one, and Back drops the pick",
                 "[ams_edit_overlay][save_ack][filament_panel]") {
    SlotInfo blank;
    blank.slot_index = 0;
    blank.status = SlotStatus::AVAILABLE;
    REQUIRE(backend->get_slot_info(0).material.empty());
    open_on(0, blank);
    const std::string shown = access.subject_text("ams_edit_product_line");
    const auto before = access.sel();
    access.click("filament_tile");
    settle();
    access.call_brand_chip(1);
    access.call_product_chip(static_cast<int>(access.panel_product_count())); // Other
    access.call_confirm_panel();
    settle();
    process_lvgl(400);
    // It asks for the material rather than saving PLA.
    REQUIRE(access.page() == AmsEditOverlay::kPageFilament);
    CHECK(backend->get_slot_info(0).material.empty());
    CHECK_FALSE(access.closed());

    access.call_handle_back();
    settle();
    CHECK(access.page() == AmsEditOverlay::kPageSummary);
    CHECK(access.sel().brand == before.brand);
    CHECK(access.subject_text("ams_edit_product_line") == shown);
    CHECK_FALSE(access.dirty());
    CHECK(backend->get_slot_info(0).material.empty());
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "a save refused while the color page covers the editor is toasted",
                 "[ams_edit_overlay][save_ack][color_picker]") {
    client.defer_next("server.database.post_item");
    save_petg(access);
    REQUIRE(access.save_state() == 1);
    access.call_open_color_page();
    settle();
    process_lvgl(400);
    std::vector<std::string> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& msg, uint32_t) { toasts.push_back(msg); });
    client.fire_deferred_error("server.database.post_item",
                               MoonrakerError::unknown("database is read-only"));
    settle();
    helix::ui::set_test_toast_hook(nullptr);
    REQUIRE(toasts.size() == 1);
    CHECK(toasts[0].find("database is read-only") != std::string::npos);
    NavigationManager::instance().go_back();
    settle();
    process_lvgl(400);
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "Back on the color page drops a Translucent toggle",
                 "[ams_edit_overlay][save_ack][color_picker]") {
    save_petg(access);
    settle();
    REQUIRE_FALSE(backend->get_slot_info(1).translucent);
    access.call_open_color_page();
    settle();
    auto& page = helix::ui::get_color_picker_page();
    lv_obj_t* box = lv_obj_find_by_name(page.get_root(), "translucent_check");
    REQUIRE(box != nullptr);
    lv_obj_add_state(box, LV_STATE_CHECKED);
    lv_obj_send_event(box, LV_EVENT_VALUE_CHANGED, nullptr);
    settle();
    REQUIRE(access.dirty());
    NavigationManager::instance().go_back();
    settle();
    process_lvgl(400);
    CHECK_FALSE(access.dirty());
    CHECK_FALSE(backend->get_slot_info(1).translucent);

    // A later confirm of just a color must not carry the dropped toggle along.
    confirm_color(31);
    CHECK_FALSE(backend->get_slot_info(1).translucent);
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture,
                 "the Filament panel's Confirm puts its pick on the form, and Save writes it",
                 "[ams_edit_overlay][save_ack][filament_panel]") {
    save_petg(access);
    settle();
    REQUIRE(access.save_state() == 0);

    // It opens on the lane's brand: a lane with a material and no brand is Generic.
    access.click("filament_tile");
    REQUIRE(access.brand_panel_open());
    REQUIRE_FALSE(access.panel_brands().empty());
    CHECK(access.panel_brands().front() == "Generic");
    CHECK(access.brand_selected() == 0);

    // Back drops the pick.
    access.call_brand_chip(1);
    access.call_product_chip(0);
    NavigationManager::instance().go_back();
    settle();
    process_lvgl(400);
    CHECK_FALSE(access.brand_panel_open());
    CHECK(backend->get_slot_info(1).material == "PETG");
    CHECK(backend->get_slot_info(1).brand != access.panel_brands()[1]);
    CHECK_FALSE(access.dirty());

    access.click("filament_tile");
    REQUIRE(access.brand_panel_open());
    // A brand other than the lane's: nothing is picked under it yet.
    const auto& brands = access.panel_brands();
    size_t other = brands.size();
    for (size_t i = 0; i < brands.size(); ++i) {
        if (brands[i] != "Generic" && other == brands.size()) {
            other = i;
        }
    }
    REQUIRE(other < brands.size());
    access.call_brand_chip(static_cast<int>(other));
    REQUIRE(access.panel_product_count() > 0);
    CHECK(AmsEditOverlayViewTestAccess::subject_int("ams_edit_panel_ready") == 0);
    access.call_confirm_panel(); // refused: nothing is picked
    CHECK(access.brand_panel_open());

    access.call_product_chip(0);
    CHECK(AmsEditOverlayViewTestAccess::subject_int("ams_edit_panel_ready") == 1);
    CHECK(backend->get_slot_info(1).material == "PETG"); // picking alone saves nothing
    access.call_confirm_panel();
    settle();
    process_lvgl(400);
    CHECK_FALSE(access.brand_panel_open());
    CHECK(backend->get_slot_info(1).brand != brands[other]);
    access.call_handle_save();
    settle();
    CHECK(backend->get_slot_info(1).brand == brands[other]);
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "the Remaining keypad opens on the weight the summary shows",
                 "[ams_edit_overlay][save_ack][keypad]") {
    save_petg(access);
    settle();
    // Spoolman weights are fractional; the field takes whole grams.
    access.confirm_weight(640.4f);
    settle();
    REQUIRE(access.subject_text("ams_edit_remaining_text") == "640 g");
    ui_keypad_init(lv_screen_active());
    access.call_handle_weight_tap();
    UpdateQueue::instance().drain();
    REQUIRE(ui_keypad_is_visible());
    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "keypad_display"))) ==
          "640");

    SECTION("Set alone keeps it") {
        lv_obj_t* set = lv_obj_find_by_name(lv_screen_active(), "btn_set");
        REQUIRE(set != nullptr);
        lv_obj_send_event(set, LV_EVENT_CLICKED, nullptr);
        UpdateQueue::instance().drain();
        process_lvgl(400);
        access.call_handle_save();
        settle();
        CHECK(backend->get_slot_info(1).remaining_weight_g == Catch::Approx(640.0f));
    }
    SECTION("Back leaves it") {
        ui_keypad_hide();
        UpdateQueue::instance().drain();
        process_lvgl(400);
        settle();
        CHECK(backend->get_slot_info(1).remaining_weight_g == Catch::Approx(640.4f));
    }
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture,
                 "a second confirm while a save is in flight is resent and keeps both edits",
                 "[ams_edit_overlay][save_ack][live_save]") {
    client.defer_next("server.database.post_item");
    save_petg(access);
    REQUIRE(access.save_state() == 1);

    access.confirm_weight(500); // arrives while the PETG write is out
    CHECK(access.save_state() == 1);
    CHECK(backend->get_slot_info(1).remaining_weight_g != Catch::Approx(500.0f));

    client.fire_deferred("server.database.post_item");
    settle();
    settle();
    CHECK_FALSE(access.closed());
    CHECK(access.save_state() == 0);
    CHECK(backend->get_slot_info(1).material == "PETG");
    CHECK(backend->get_slot_info(1).remaining_weight_g == Catch::Approx(500.0f));
    CHECK_FALSE(access.dirty());
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "a save queued behind a load says which load it waits for",
                 "[ams_edit_overlay][save_ack]") {
    backend->set_operation(AmsAction::LOADING, 0);
    AmsState::instance().set_action(AmsAction::LOADING);
    client.defer_next("server.database.post_item");
    save_petg(access);

    REQUIRE(access.save_state() == 1);
    const std::string waiting_text = access.save_wait_text();
    CHECK(waiting_text.find("Toolhead 1") != std::string::npos);

    // The load ends while the write is still out: the save is all that is left.
    backend->set_operation(AmsAction::IDLE, -1);
    AmsState::instance().set_action(AmsAction::IDLE);
    UpdateQueue::instance().drain();
    CHECK(access.save_state() == 1);
    CHECK_FALSE(access.save_wait_text().empty());
    CHECK(access.save_wait_text() != waiting_text);

    client.fire_deferred("server.database.post_item");
    settle();
    CHECK(access.save_state() == 0);
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "a save whose write fails keeps the editor open and says why",
                 "[ams_edit_overlay][save_ack]") {
    enum class Refusal { AfterSend, BeforeSend, OnClearOnly };
    const Refusal when = GENERATE(Refusal::AfterSend, Refusal::BeforeSend, Refusal::OnClearOnly);
    CAPTURE(static_cast<int>(when));
    const auto unsent = MoonrakerError::unknown("database is read-only");
    if (when == Refusal::BeforeSend) {
        client.fail_next("server.database.post_item", unsent);
        save_petg(access);
    } else {
        client.defer_next("server.database.post_item");
        if (when == Refusal::AfterSend) {
            save_petg(access);
        } else {
            open_on(1);
            SlotInfo cleared = backend->get_slot_info(1);
            REQUIRE(cleared.material == "PLA");
            cleared.material.clear();
            access.set_working_info(cleared);
            access.call_handle_save();
            UpdateQueue::instance().drain();
        }
        REQUIRE(access.save_state() == 1);
        client.fire_deferred_error("server.database.post_item", unsent);
    }
    settle();

    CHECK_FALSE(access.closed());
    CHECK(access.save_state() == 2);
    CHECK(access.save_error() == "Not saved: database is read-only.");
    if (when == Refusal::AfterSend) {
        // The form keeps the user's values; the lane shows what Moonraker holds.
        CHECK(access.working_info().material == "PETG");
        CHECK(backend->get_slot_info(1).material == "PLA");
    }
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "a meter flush between Save and its echo still settles the save",
                 "[ams_edit_overlay][save_ack][review]") {
    REQUIRE(overlay.show_for_slot(
        test_screen(), 1, backend->get_slot_info(1), &api, [](const AmsEditOverlay::EditResult& r) {
            if (!r.saved || r.slot_index < 0) {
                return;
            }
            const SlotInfo original =
                AmsState::instance().get_backend()->get_slot_info(r.slot_index);
            (void)AmsState::instance().commit_slot_edit(r.slot_index, original, r.slot_info);
        }));
    pump(*this);
    SlotInfo edited = backend->get_slot_info(1);
    edited.material = "PETG";
    edited.remaining_weight_g = 500.0f;
    edited.total_weight_g = 1000.0f;
    access.set_working_info(edited);
    client.defer_next("server.database.post_item");
    access.call_handle_save();
    UpdateQueue::instance().drain();
    REQUIRE(access.save_state() == 1);

    // The edit lands; the read that would echo it is out when the print's
    // meter writes the weight it counted down from the edit's.
    client.defer_next("server.database.get_item");
    client.fire_deferred("server.database.post_item");
    UpdateQueue::instance().drain();
    backend->update_slot_weight(1, 499.6f, 1000.0f, /*persist=*/true);
    client.fire_deferred("server.database.get_item");
    settle();

    CHECK(access.save_state() == 0);
    CHECK(backend->get_slot_info(1).material == "PETG");
    close_editor_overlay();
}

namespace {

/// A filament system whose firmware validates the material against its own
/// list, as the tool changer's zmod_color does.
struct FirmwareListMock : AmsBackendMock {
    using AmsBackendMock::AmsBackendMock;
    std::optional<std::vector<std::string>> get_supported_materials() const override {
        return std::vector<std::string>{"pla", "PETG"};
    }
};

} // namespace

TEST_CASE_METHOD(CommitViewFixture, "the material dropdown offers only what the firmware accepts",
                 "[ams_edit_overlay][dropdown][firmware_materials]") {
    auto open = [&](std::unique_ptr<AmsBackend> owned, const std::string& material) {
        AmsState::instance().set_backend(std::move(owned));
        SlotInfo info = untracked_slot();
        info.material = material;
        REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
        pump(*this);
    };
    auto options = [&](const char* name) { return split_options(access.dropdown_options(name)); };
    using List = std::vector<std::string>;

    SECTION("AD5X: its whitelist, with the slot's own value still shown") {
        open(std::make_unique<AmsBackendAd5xIfs>(nullptr, nullptr), "ASA");
        CHECK(options("dropdown_material") == List{"ASA", "PLA", "PLA-CF", "Silk PLA", "PETG",
                                                   "PETG-CF", "ABS", "TPU", "Browse catalog..."});
        CHECK(access.dropdown_selected("dropdown_material") == "ASA");
    }
    SECTION("any backend that publishes a list, matched case-insensitively") {
        open(std::make_unique<FirmwareListMock>(4), "PETG");
        CHECK(options("dropdown_material") == List{"PLA", "PETG", "Browse catalog..."});
    }
    SECTION("a backend with no list keeps the whole catalog") {
        open(std::make_unique<AmsBackendMock>(4), "PETG");
        const List materials = options("dropdown_material");
        CHECK(std::find(materials.begin(), materials.end(), "ASA") != materials.end());
        CHECK(std::find(materials.begin(), materials.end(), "ASA-CF") != materials.end());
    }
    close_editor_overlay();
}
TEST_CASE_METHOD(CommitViewFixture,
                 "the Filament panel lists only the products the firmware accepts",
                 "[ams_edit_overlay][filament_panel][firmware_materials]") {
    AmsState::instance().set_backend(std::make_unique<FirmwareListMock>(4));
    SlotInfo info = untracked_slot();
    info.material = "PETG";
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
    pump(*this);
    access.click("filament_tile");
    REQUIRE(access.brand_panel_open());
    const auto& brands = access.panel_brands();
    size_t esun = brands.size();
    for (size_t i = 0; i < brands.size(); ++i) {
        if (brands[i] == "eSUN") {
            esun = i;
        }
    }
    REQUIRE(esun < brands.size());
    access.call_brand_chip(static_cast<int>(esun));
    REQUIRE(access.panel_product_count() > 1);
    for (size_t i = 0; i + 1 < access.panel_product_count(); ++i) {
        const std::string type =
            access.subject_text(("ams_edit_product_detail_" + std::to_string(i)).c_str());
        INFO(type);
        CHECK((type == "PLA" || type == "PETG"));
    }
    NavigationManager::instance().go_back();
    UpdateQueue::instance().drain();
    process_lvgl(400);
    close_editor_overlay();
}

// Assign Spool: sizes, common spools, the local assign and its history, the
// closing toast.

namespace {
struct AssignCapture {
    bool fired = false;
    AmsEditOverlay::EditResult result;
    AmsEditOverlay::CompletionCallback callback() {
        return [this](const AmsEditOverlay::EditResult& r) {
            fired = true;
            result = r;
        };
    }
};
} // namespace

TEST_CASE_METHOD(ViewFixture, "a common spool tile fills the form",
                 "[ams_edit_overlay][spool-assign]") {
    set_spoolman_available(false);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, SlotInfo{}, nullptr, nullptr));
    pump(*this);
    // Offered only while adding a spool.
    access.open_page(AmsEditOverlay::kPageFilament);
    CHECK_FALSE(access.shown("common_spools"));
    access.click("btn_choose_spool");
    access.click("btn_add_new");
    access.open_page(AmsEditOverlay::kPageFilament);
    REQUIRE(access.shown("common_spools"));

    // "ABS White": the tiles read a color at a time, ABS the third of four.
    lv_obj_t* tile = access.widget("spool_tile_6");
    REQUIRE(tile != nullptr);
    lv_obj_send_event(tile, LV_EVENT_CLICKED, nullptr);
    UpdateQueue::instance().drain();
    CHECK(access.dropdown_selected("dropdown_material") == "ABS");
    CHECK(access.dropdown_selected("dropdown_brand") == "Generic");
    CHECK(access.details_color_set());
    CHECK(access.details_color() == 0xFFFFFF);
    close_editor_overlay();
}

TEST_CASE_METHOD(CommitViewFixture,
                 "without Spoolman an assigned filament is listed for the next empty lane",
                 "[ams_edit_overlay][spool-assign]") {
    set_spoolman_available(false);
    const auto commit = [this](const AmsEditOverlay::EditResult& r) { commit_like_consumer(r); };

    // A pick-a-spool session on lane 1: nothing in the history yet.
    REQUIRE(overlay.show_for_slot(test_screen(), 0, backend->get_slot_info(0), &api, commit,
                                  /*open_on_picker=*/true));
    pump(*this);
    REQUIRE(access.mode() == AmsEditOverlay::kModeAssign);
    REQUIRE(access.listed_ids().empty());
    REQUIRE(access.pick_dropdown("dropdown_material", "ASA"));
    access.call_apply_color(0x7F7F7F);
    access.call_assign_local();
    pump(*this);
    UpdateQueue::instance().drain();
    REQUIRE(backend->get_slot_info(0).material == "ASA");

    // The next session lists it, read back from the printer's database.
    AssignCapture done;
    REQUIRE(overlay.show_for_slot(test_screen(), 1, backend->get_slot_info(1), &api,
                                  done.callback(), /*open_on_picker=*/true));
    pump(*this);
    UpdateQueue::instance().drain();
    lv_obj_t* list = access.widget("picker_spool_list");
    REQUIRE(list != nullptr);
    REQUIRE(lv_obj_get_child_count(list) == 1);
    lv_obj_t* row = lv_obj_get_child(list, 0);
    CHECK(std::string(lv_label_get_text(lv_obj_find_by_name(row, "row_name"))) == "ASA");

    // Use describes the lane with it, linked to nothing.
    lv_obj_send_event(lv_obj_find_by_name(row, "row_use"), LV_EVENT_CLICKED, nullptr);
    pump(*this);
    REQUIRE(done.fired);
    CHECK(done.result.slot_info.material == "ASA");
    CHECK(done.result.slot_info.color_rgb == 0x7F7F7F);
    CHECK(done.result.slot_info.spoolman_id == 0);
}

TEST_CASE_METHOD(ViewFixture,
                 "assigning a new spool to a lane linked to a registry spool unlinks it",
                 "[ams_edit_overlay][spool-assign][local_spools]") {
    // The form's default type (PLA) is never written over a linked lane's own material.
    const std::string material = GENERATE("ASA", "");
    CAPTURE(material);
    set_spoolman_available(false);
    AssignCapture done;
    SlotInfo linked;
    linked.material = material;
    linked.color_rgb = 0x336699;
    helix::set_spool_link(linked, helix::LinkedSpool::local(7));
    REQUIRE(overlay.show_for_slot(test_screen(), 0, linked, nullptr, done.callback(),
                                  /*open_on_picker=*/false));
    pump(*this);

    access.call_assign_local();
    pump(*this);

    REQUIRE(done.fired);
    CHECK(done.result.slot_info.material == material);
    CHECK(done.result.slot_info.local_spool_id == 0);
    CHECK(done.result.slot_info.spoolman_id == 0);
}

TEST_CASE_METHOD(CommitViewFixture,
                 "every editor page fits 800x480, 480x320 and 480x272 without a page scroll",
                 "[ams_edit_overlay][spool-assign][layout]") {
    lv_display_t* disp = lv_display_get_default();
    // The loading line binds the lane-records subject, which exists in the app
    // before the editor is built, and the tag bar binds one of the editor's
    // own: the app initializes both at boot, before any editor is shown.
    AmsState::instance().init_subjects(true);
    get_ams_edit_overlay().init_subjects();
    lv_subject_t* records = lv_xml_get_subject(nullptr, "ams_lane_records_ready");
    REQUIRE(records != nullptr);
    lv_subject_t* reset_visible = lv_xml_get_subject(nullptr, "ams_edit_reset_tag_visible");
    REQUIRE(reset_visible != nullptr);
    for (const auto& [w, h] : {std::pair<int32_t, int32_t>{800, 480}, {480, 320}, {480, 272}}) {
        {
            ScopedResolution res(disp, w, h);
            theme_manager_refresh_layout_constants(disp);
            CAPTURE(w, h);
            // Measured with the lane records read: the loading line above the
            // summary shows only until they land.
            const auto page_scroll = [this, records] {
                lv_subject_set_int(records, 1);
                UpdateQueue::instance().drain();
                lv_obj_t* content = access.widget("overlay_content");
                REQUIRE(content != nullptr);
                lv_obj_update_layout(content);
                return lv_obj_get_scroll_bottom(content);
            };

            show_editor_on_lane(*this, *backend, 1);
            REQUIRE(access.page() == AmsEditOverlay::kPageSummary);
            CHECK(page_scroll() <= 0);
            // A save waiting or refused adds its line, and the summary still fits.
            for (const int state : {AmsEditOverlayViewTestAccess::kSaveWaiting,
                                    AmsEditOverlayViewTestAccess::kSaveFailed}) {
                CAPTURE(state);
                access.call_set_save_state(
                    state, "Not saved: AFC has no Spoolman. Set it up in Moonraker, "
                           "then restart Klipper.");
                CHECK(page_scroll() <= 0);
            }
            access.call_set_save_state(AmsEditOverlayViewTestAccess::kSaveIdle, "");

            // Filament, with the tag bar.
            access.open_page(AmsEditOverlay::kPageFilament);
            lv_subject_set_int(reset_visible, 1);
            CHECK(page_scroll() <= 0);
            lv_subject_set_int(reset_visible, 0);

            // Lane Settings.
            access.open_page(AmsEditOverlay::kPageLane);
            CHECK(page_scroll() <= 0);

            // The New Spool list scrolls inside itself, not the page.
            access.click("btn_my_spools");
            std::vector<SpoolInfo> many;
            for (int id = 1; id <= 12; ++id) {
                SpoolInfo spool;
                spool.id = id;
                spool.vendor = "Polymaker";
                spool.material = "PLA";
                spool.remaining_weight_g = 500;
                many.push_back(spool);
            }
            access.set_cached_spools(many);
            access.call_render_spool_list("");
            process_lvgl(10);
            REQUIRE(access.page() == AmsEditOverlay::kPageList);
            REQUIRE(access.listed_ids().size() == 12);
            CHECK(page_scroll() <= 0);

            // Adding: the Filament screen with the checkbox and, where shown,
            // the common spools.
            set_spoolman_available(true);
            access.click("btn_add_new");
            REQUIRE(access.adding() == 1);
            CHECK(page_scroll() <= 0);
            set_spoolman_available(false);
            close_editor_overlay();

            // The empty page, with what the lane last held.
            SlotInfo ran_out = backend->get_slot_info(1);
            ran_out.material = "PLA";
            ran_out.status = SlotStatus::EMPTY;
            REQUIRE(overlay.show_for_slot(test_screen(), 1, ran_out, nullptr, nullptr));
            UpdateQueue::instance().drain();
            REQUIRE(access.page() == AmsEditOverlay::kPageEmpty);
            CHECK(page_scroll() <= 0);
            close_editor_overlay();
        }
        theme_manager_refresh_layout_constants(disp);
    }
}

// Review fixes: per-toast Undo, lane settings on Assign, list re-arm, Undo
// guard, history writes, list cost.

namespace {
/// Use spool @p spool_id on @p slot through a pick-a-spool session, committed
/// the way the AMS panel commits.
void use_on_lane(OverlayConsumerCommitFixture& fx, int slot, int spool_id) {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(
        fx.test_screen(), slot, fx.backend->get_slot_info(slot), nullptr,
        [&fx](const AmsEditOverlay::EditResult& r) { fx.commit_like_consumer(r); },
        /*open_on_picker=*/true));
    pump(fx);
    access.set_cached_spools(two_spools());
    access.use_spool(spool_id);
    pump(fx);
    REQUIRE(fx.backend->get_slot_info(slot).spoolman_id == spool_id);
}
} // namespace

TEST_CASE_METHOD(CommitViewFixture, "Undo on an older toast puts back its own lane",
                 "[ams_edit_overlay][spool-assign][undo]") {
    set_spoolman_available(false);
    helix::ui::set_test_toast_hook([](ToastSeverity, const std::string&, uint32_t) {});
    const SlotInfo lane0 = backend->get_slot_info(0);
    const SlotInfo lane1 = backend->get_slot_info(1);
    REQUIRE(lane0.spoolman_id != 11);
    REQUIRE(lane1.spoolman_id != 22);

    use_on_lane(*this, 0, 11); // toast 0
    use_on_lane(*this, 1, 22); // toast 1, stacked over it

    REQUIRE(helix::ui::fire_toast_action(0));
    pump(*this);
    CHECK(backend->get_slot_info(0).spoolman_id == lane0.spoolman_id);
    CHECK(backend->get_slot_info(1).spoolman_id == 22);
    helix::ui::set_test_toast_hook(nullptr);
}

TEST_CASE_METHOD(CommitViewFixture, "Undo leaves a lane that changed since the save",
                 "[ams_edit_overlay][spool-assign][undo]") {
    set_spoolman_available(false);
    std::vector<std::string> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& msg, uint32_t) { toasts.push_back(msg); });
    use_on_lane(*this, 0, 22);

    // Something else changes the lane before Undo is tapped.
    SlotInfo changed = backend->get_slot_info(0);
    changed.color_rgb = 0x123456;
    REQUIRE(helix::test::apply_edit(*backend, 0, changed).success());

    REQUIRE(helix::ui::fire_last_toast_action());
    pump(*this);
    CHECK(backend->get_slot_info(0).spoolman_id == 22);
    CHECK(backend->get_slot_info(0).color_rgb == 0x123456);
    REQUIRE_FALSE(toasts.empty());
    CHECK(toasts.back().find("Not undone") != std::string::npos);
    helix::ui::set_test_toast_hook(nullptr);
}

TEST_CASE_METHOD(ViewFixture, "a cover that drops Assign Spool's list load re-runs it",
                 "[ams_edit_overlay][spool-assign][session]") {
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);
    mock_spool(client, 7).material = "PLA";
    set_spoolman_available(true);

    REQUIRE(overlay.show_for_slot(test_screen(), 0, SlotInfo{}, &api, nullptr));
    pump(*this);
    // A load in flight (Different Spool, a retry) covered by the Partial
    // keypad before it answers: the answer dies with the cover.
    access.call_populate_picker();
    overlay.on_deactivate(DeactivateReason::NavigateAway);
    pump(*this);
    REQUIRE(access.picker_state() == 0);

    overlay.on_activate();
    pump(*this);
    UpdateQueue::instance().drain();
    CHECK(access.picker_state() == 2);
    CHECK_FALSE(access.listed_ids().empty());
    close_editor_overlay();
    set_spoolman_available(false);
}

TEST_CASE_METHOD(CommitViewFixture, "two assigns saved back to back both reach the lane history",
                 "[ams_edit_overlay][spool-assign][history]") {
    SlotInfo pla;
    pla.material = "PLA";
    pla.color_rgb = 0xFFFFFF;
    SlotInfo petg;
    petg.material = "PETG";
    petg.color_rgb = 0x1A1A1A;
    // Both recorded before either read answers.
    helix::lane_spool_history::record(api, pla);
    helix::lane_spool_history::record(api, petg);
    for (int i = 0; i < 6; ++i) {
        pump(*this);
    }
    std::vector<helix::lane_spool_history::Entry> stored;
    bool loaded = false;
    helix::lane_spool_history::load(api, [&](std::vector<helix::lane_spool_history::Entry> e) {
        stored = std::move(e);
        loaded = true;
    });
    for (int i = 0; i < 4 && !loaded; ++i) {
        pump(*this);
    }
    REQUIRE(loaded);
    REQUIRE(stored.size() == 2);
    CHECK(stored[0].material == "PETG");
    CHECK(stored[1].material == "PLA");
}

TEST_CASE_METHOD(CommitViewFixture, "Undo after a printer switch leaves the new printer alone",
                 "[ams_edit_overlay][spool-assign][undo]") {
    set_spoolman_available(false);
    std::vector<std::string> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& msg, uint32_t) { toasts.push_back(msg); });
    use_on_lane(*this, 0, 22);

    // Another printer connects: its backend holds the same spool on lane 0,
    // so only the printer says the lane is not the one saved. The old backend
    // goes first, so the new one may well be allocated at its address.
    auto& ams = AmsState::instance();
    const SlotInfo saved = backend->get_slot_info(0);
    const void* old_address = backend;
    ams.clear_backends();
    auto other = std::make_unique<AmsBackendMock>(4);
    AmsBackendMock* other_backend = other.get();
    CAPTURE(old_address == static_cast<const void*>(other_backend));
    REQUIRE(helix::test::apply_edit(*other_backend, 0, saved).success());
    const SlotInfo held = other_backend->get_slot_info(0);
    ams.set_backend(std::move(other));
    backend = other_backend;
    UpdateQueue::instance().drain();

    REQUIRE(helix::ui::fire_last_toast_action());
    pump(*this);
    CHECK(other_backend->get_slot_info(0).spoolman_id == held.spoolman_id);
    REQUIRE_FALSE(toasts.empty());
    CHECK(toasts.back().find("printer changed") != std::string::npos);
    helix::ui::set_test_toast_hook(nullptr);
}

TEST_CASE_METHOD(ViewFixture, "Undo on an External Filament toast puts the external spool back",
                 "[ams_edit_overlay][spool-assign][undo]") {
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);
    set_spoolman_available(false);
    AmsState::instance().init_subjects(true);
    AmsState::instance().set_backend(nullptr);
    AmsState::instance().set_moonraker_api(&api);
    UpdateQueue::instance().drain();
    SlotInfo before = tracked_slot();
    before.slot_index = -2;
    before.global_index = -2;
    AmsState::instance().commit_external_spool_edit(before);
    UpdateQueue::instance().drain();
    // The external spool's record, as the printer's database holds it.
    const auto stored_id = [&client] {
        const auto record = client.mock_db_get("lane_data", "lane1");
        return record.is_object() && record.contains("spool_id") ? record["spool_id"].get<int>()
                                                                 : 0;
    };
    REQUIRE(stored_id() == before.spoolman_id);
    helix::ui::set_test_toast_hook([](ToastSeverity, const std::string&, uint32_t) {});

    REQUIRE(overlay.show_for_slot(
        test_screen(), -2, AmsState::instance().get_external_spool_info().value_or(before), &api,
        [](const AmsEditOverlay::EditResult& r) {
            if (r.saved) {
                AmsState::instance().commit_external_spool_edit(r.slot_info);
            }
        },
        /*open_on_picker=*/true));
    pump(*this);
    access.set_cached_spools(two_spools());
    access.use_spool(22);
    for (int i = 0; i < 3; ++i) {
        pump(*this);
    }
    REQUIRE(stored_id() == 22);

    REQUIRE(helix::ui::fire_last_toast_action());
    pump(*this);
    CHECK(stored_id() == before.spoolman_id);
    helix::ui::set_test_toast_hook(nullptr);
    AmsState::instance().set_moonraker_api(nullptr);
}

TEST_CASE_METHOD(CommitViewFixture, "Undo checks the lane against what it settled on, not the form",
                 "[ams_edit_overlay][spool-assign][undo]") {
    set_spoolman_available(false);
    helix::ui::set_test_toast_hook([](ToastSeverity, const std::string&, uint32_t) {});
    const SlotInfo before = backend->get_slot_info(0);
    // A backend that files the material in its own spelling, as a box that
    // owns lane identity does.
    REQUIRE(overlay.show_for_slot(
        test_screen(), 0, before, nullptr,
        [this](const AmsEditOverlay::EditResult& r) {
            AmsEditOverlay::EditResult stored = r;
            stored.slot_info.material = "PETG-HF";
            commit_like_consumer(stored);
        },
        /*open_on_picker=*/true));
    pump(*this);
    access.set_cached_spools(two_spools());
    access.use_spool(22);
    pump(*this);
    REQUIRE(backend->get_slot_info(0).material == "PETG-HF");

    REQUIRE(helix::ui::fire_last_toast_action());
    pump(*this);
    CHECK(backend->get_slot_info(0).spoolman_id == before.spoolman_id);
    CHECK(backend->get_slot_info(0).material == before.material);
    helix::ui::set_test_toast_hook(nullptr);
}

namespace {
int subject_value(const char* name) {
    lv_subject_t* subj = lv_xml_get_subject(nullptr, name);
    REQUIRE(subj != nullptr);
    return lv_subject_get_int(subj);
}
} // namespace

TEST_CASE_METHOD(SaveAckFixture, "a picked color joins the recents only once the save holds",
                 "[ams_edit_overlay][save_ack][color_picker]") {
    auto& data = helix::ConfigTestAccess::data(*helix::Config::get_instance());
    if (data.is_object()) {
        data.erase("color_recents");
    }
    const auto recents = [] {
        return helix::ColorRecents::list(helix::ColorRecents::Kind::Filament);
    };
    const std::vector<uint32_t> before = recents();
    client.fail_next("server.database.post_item", MoonrakerError::unknown("disk full"));
    save_petg(access, 0x2468AC);
    settle();
    REQUIRE(access.save_state() == 2);
    CHECK(recents() == before);
    close_editor_overlay();

    client.defer_next("server.database.post_item");
    save_petg(access, 0x2468AC);
    CHECK(recents() == before);
    client.fire_deferred("server.database.post_item");
    settle();
    REQUIRE(access.save_state() == 0);
    CHECK(recents().front() == 0x2468AC);
    close_editor_overlay();
}

TEST_CASE_METHOD(CommitViewFixture,
                 "multi-color: add up to four, remove back to one, save colors and mode",
                 "[ams_edit_overlay][color_picker][multi_color]") {
    auto& data = helix::ConfigTestAccess::data(*helix::Config::get_instance());
    if (data.is_object()) {
        data.erase("color_recents");
    }
    SlotInfo start = untracked_slot();
    start.color_rgb = 0xD4AF37;
    REQUIRE(helix::test::apply_edit(*backend, 0, start).success());
    REQUIRE(overlay.show_for_slot(
        test_screen(), 0, start, nullptr,
        [&](const AmsEditOverlay::EditResult& r) { commit_like_consumer(r); }));
    pump(*this);
    REQUIRE(subject_value("ams_edit_multi_capable") == 1);
    REQUIRE(subject_value("ams_edit_color_mode") == AmsEditOverlay::kColorModeSingle);
    access.open_page(AmsEditOverlay::kPageFilament);

    auto back_from_page = [&] {
        pump(*this);
        NavigationManager::instance().go_back();
        UpdateQueue::instance().drain();
        process_lvgl(400);
    };
    for (int n = 2; n <= 4; ++n) {
        access.call_add_color();
        back_from_page();
        CHECK(access.draft_colors().size() == static_cast<size_t>(n));
    }
    CHECK(subject_value("ams_edit_color_mode") == AmsEditOverlay::kColorModeGradient);
    CHECK(subject_value("ams_edit_seg_count") == 4);
    // The Colors bar (and the spool drawing) show every color of the draft.
    auto summary_colors = [&] {
        return AmsEditOverlay::split_color_list(lv_subject_get_string(lv_xml_get_subject(
                                                    nullptr, "ams_edit_color_current_multi")))
            .size();
    };
    CHECK(summary_colors() == 4);
    access.call_add_color(); // a fifth is refused
    CHECK(access.draft_colors().size() == 4);
    CHECK(access.draft_colors().front() == 0xD4AF37);

    // Tapping another dot selects it; a page pick then edits that one.
    access.call_seg_tap(2);
    CHECK(subject_value("ams_edit_seg_selected") == 2);
    access.call_apply_color(0x00FF00);
    CHECK(access.draft_colors()[2] == 0x00FF00);
    access.call_color_mode(AmsEditOverlay::kColorModeCoaxial);

    // Save writes the list and the mode; the slot's color is the first.
    access.call_handle_save();
    pump(*this);
    const SlotInfo saved = backend->get_slot_info(0);
    CHECK(saved.color_rgb == 0xD4AF37);
    CHECK(AmsEditOverlay::split_color_list(saved.multi_color_hexes) == access.draft_colors());
    CHECK(saved.color_mode == "coaxial");
    close_editor_overlay();

    // Removing down to one color makes the spool single-color again.
    REQUIRE(overlay.show_for_slot(
        test_screen(), 0, saved, nullptr,
        [&](const AmsEditOverlay::EditResult& r) { commit_like_consumer(r); }));
    pump(*this);
    REQUIRE(access.draft_colors().size() == 4);
    for (int i = 0; i < 3; ++i) {
        access.call_seg_hold(1);
    }
    CHECK(access.draft_colors() == std::vector<uint32_t>{0xD4AF37});
    CHECK(subject_value("ams_edit_color_mode") == AmsEditOverlay::kColorModeSingle);
    CHECK(summary_colors() == 0); // one color: no bar
    access.call_seg_hold(0);      // the last color stays
    CHECK(access.draft_colors() == std::vector<uint32_t>{0xD4AF37});
    access.call_handle_save();
    pump(*this);
    CHECK(backend->get_slot_info(0).multi_color_hexes.empty());
    CHECK(backend->get_slot_info(0).color_mode.empty());
    close_editor_overlay();
}

TEST_CASE_METHOD(CommitViewFixture,
                 "multi-color: a list that starts with the no-color marker keeps its colors",
                 "[ams_edit_overlay][multi_color]") {
    const bool many = GENERATE(false, true); // else more colors than there are dots
    CAPTURE(many);
    SlotInfo start = untracked_slot();
    start.color_rgb = many ? 0x111111 : 0x808080;
    start.multi_color_hexes =
        many ? "#111111,#222222,#333333,#444444,#555555,#666666" : "#808080,#FF0000";
    start.color_mode = "gradient";
    REQUIRE(helix::test::apply_edit(*backend, 0, start).success());
    REQUIRE(overlay.show_for_slot(
        test_screen(), 0, start, nullptr,
        [&](const AmsEditOverlay::EditResult& r) { commit_like_consumer(r); }));
    pump(*this);
    if (many) {
        CHECK(subject_value("ams_edit_seg_count") == 4);
        access.call_seg_tap(1);
        access.call_apply_color(0x00FF00);
        access.call_seg_hold(3);
    } else {
        access.call_color_mode(AmsEditOverlay::kColorModeCoaxial);
    }
    access.call_handle_save();
    pump(*this);

    const SlotInfo saved = backend->get_slot_info(0);
    const std::vector<uint32_t> kept =
        many ? std::vector<uint32_t>{0x111111, 0x00FF00, 0x333333, 0x555555, 0x666666}
             : std::vector<uint32_t>{0x7F7F7F, 0xFF0000};
    CHECK(AmsEditOverlay::split_color_list(saved.multi_color_hexes) == kept);
    if (!many) {
        CHECK(saved.color_rgb == 0x7F7F7F);
        CHECK(saved.color_mode == "coaxial");
    }
    close_editor_overlay();
}

TEST_CASE_METHOD(ViewFixture,
                 "a lane that cannot store colors shows a multi-color spool read-only; a pick "
                 "replaces it",
                 "[ams_edit_overlay][color_picker][multi_color]") {
    SlotInfo start = untracked_slot();
    start.color_rgb = 0xD4AF37;
    start.multi_color_hexes = "#D4AF37,#C0C0C0";
    start.color_mode = "gradient";
    REQUIRE(overlay.show_for_slot(test_screen(), 0, start, nullptr, nullptr));
    pump(*this);
    REQUIRE(subject_value("ams_edit_multi_capable") == 0);
    CHECK(subject_value("ams_edit_color_mode") == AmsEditOverlay::kColorModeSingle);
    CHECK(subject_value("ams_edit_seg_count") == 1);
    CHECK(lv_obj_is_hidden(access.widget("colors_line")));
    access.call_seg_hold(0);
    // The lane cannot store a mode either: Coaxial stages nothing.
    access.call_color_mode(AmsEditOverlay::kColorModeCoaxial);
    CHECK(access.draft_colors() == std::vector<uint32_t>{0xD4AF37, 0xC0C0C0});
    CHECK_FALSE(access.multi_set());
    CHECK(access.draft_mode() == "gradient");
    CHECK(subject_value("ams_edit_color_mode") == AmsEditOverlay::kColorModeSingle);
    access.call_apply_color(0x00FF00);
    CHECK(access.draft_colors() == std::vector<uint32_t>{0x00FF00});
    close_editor_overlay();
}

// Every filament workflow screen that hosts a header bar opts out of the
// Z-offset Save, so the next one added cannot quietly bring it back. The
// filament screens by name, plus the shared screens a filament flow opens
// through their own classes: the color picker (the lane editor's color), the
// temperature graph (the Filament panel's temperatures) and the filament fault.
TEST_CASE("filament workflow headers leave the Z-offset Save out",
          "[ams_edit_overlay][zoffset][filament][2234]") {
    namespace fs = std::filesystem;
    const char* prefixes[] = {"ams_", "spool", "cold_pull", "cfs_"};
    const std::set<std::string> reached = {"color_picker_page.xml", "temp_graph_overlay.xml",
                                           "recovery_fault_overlay.xml"};
    int checked = 0;
    int reached_checked = 0;
    for (const auto& entry : fs::directory_iterator("ui_xml")) {
        const std::string name = entry.path().filename().string();
        const bool by_name = std::any_of(std::begin(prefixes), std::end(prefixes),
                                         [&](const char* p) { return name.rfind(p, 0) == 0; });
        if (entry.path().extension() != ".xml" || (!by_name && reached.count(name) == 0)) {
            continue;
        }
        reached_checked += reached.count(name) != 0 ? 1 : 0;
        std::ifstream in(entry.path());
        std::stringstream buf;
        buf << in.rdbuf();
        const std::string xml = buf.str();
        const bool hosts_header = xml.find("extends=\"overlay_panel\"") != std::string::npos ||
                                  xml.find("<header_bar ") != std::string::npos;
        if (!hosts_header) {
            continue;
        }
        INFO(name);
        CHECK(xml.find("z_offset_save_subject=\"\"") != std::string::npos);
        ++checked;
    }
    // The lane editor, device operations, humidity, spool wizard, Spoolman...
    CHECK(checked >= 11);
    CHECK(reached_checked == static_cast<int>(reached.size()));
}
