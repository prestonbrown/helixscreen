// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// View-level tests for the AMS slot editor overlay redesign: identity dropdown
// contents (tracked vs untracked), managed-state subject, pre-selection, and
// view transitions. Uses the full-UI fixture (real XML tree) plus the
// friend shim below.

#include "ui_ams_edit_overlay.h"
#include "ui_ams_lane_settings.h"
#include "ui_button.h"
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
#include "z_offset_utils.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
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

// A slot as apply_spool_to_slot() leaves it: spool_name is the Spoolman
// filament name alone, with brand and material in their own fields. Nothing
// about the name repeats the other two, so the summary has to join all three.
SlotInfo tracked_slot_spoolman_named() {
    SlotInfo info;
    info.slot_index = 0;
    info.spoolman_id = 42;
    info.brand = "Polymaker";
    info.material = "PLA";
    info.spool_name = "Ambrosia Pink";
    info.color_rgb = 0xFFB6C1;
    return info;
}

// A Spoolman-linked lane on AFC older than v1.2.0: the firmware publishes
// spool_id but no filament_name, so the slot carries the link and nothing to
// name it with. Seen live on a BoxTurtle at 192.168.1.112 (spool #106).
SlotInfo tracked_slot_named_only_in_cache() {
    SlotInfo info;
    info.slot_index = 0;
    info.spoolman_id = 106;
    info.material = "PLA";
    info.color_rgb = 0x333333;
    // brand and spool_name deliberately empty — only the cache knows them.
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
void show_overlay_for_mock_slot_without_weights(LVGLUITestFixture& fixture) {
    auto& overlay = get_ams_edit_overlay();
    REQUIRE(overlay.show_for_slot(fixture.test_screen(), 0, untracked_slot_without_weights(),
                                  nullptr, nullptr));
    UpdateQueue::instance().drain();
    fixture.process_lvgl(10);
}

void show_overlay_for_mock_tracked_slot(LVGLUITestFixture& fixture) {
    auto& overlay = get_ams_edit_overlay();
    // api=nullptr keeps the async Spoolman re-fetch out of the picture.
    REQUIRE(overlay.show_for_slot(fixture.test_screen(), 0, tracked_slot(), nullptr, nullptr));
    UpdateQueue::instance().drain();
    fixture.process_lvgl(10);
}

void show_overlay_for_mock_untracked_slot(LVGLUITestFixture& fixture) {
    auto& overlay = get_ams_edit_overlay();
    REQUIRE(overlay.show_for_slot(fixture.test_screen(), 0, untracked_slot(), nullptr, nullptr));
    UpdateQueue::instance().drain();
    fixture.process_lvgl(10);
}

/// The linked spool both refetch cases start from, on the server and on the
/// backend's slot 0. The mock inventory already carries id 7 and a GET serves
/// the first match, so this states the fields on that record rather than
/// pushing a second one the reads would never reach.
void seed_linked_spool(MoonrakerAPIMock& api, MoonrakerClientMock& client,
                       AmsBackendMock& backend) {
    auto& spools = client.spoolman_mock().get_mock_spools();
    auto it =
        std::find_if(spools.begin(), spools.end(), [](const SpoolInfo& s) { return s.id == 7; });
    if (it == spools.end()) {
        SpoolInfo added;
        added.id = 7;
        spools.push_back(added);
        it = std::prev(spools.end());
    }
    it->filament_id = 3;
    it->vendor = "Bambu Lab";
    it->material = "ASA";
    it->color_hex = "8A949E";
    it->initial_weight_g = 1000.0;
    it->remaining_weight_g = 850.0;
    helix::test::apply_edit(backend, 0, tracked_slot());

    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 1);
    get_printer_state().capabilities_state().set_spoolman_available(true);
    SpoolmanManager::instance().set_api(&api);
    UpdateQueue::instance().drain();
}

/// Fill the lane's Spoolman record from the server, so a case measures the
/// save's own read rather than the first record the lane ever gets.
void poll_lane_once(helix::ams::LaneId lane) {
    SpoolmanManager::instance().refresh_spoolman_weights();
    UpdateQueue::instance().drain();
    REQUIRE(helix::ams::lane_sources(lane).spoolman.has_value());
    REQUIRE(helix::ams::lane_sources(lane).spoolman->brand == "Bambu Lab");
}

} // namespace

TEST_CASE_METHOD(EditorFixture,
                 "show_for_slot skips the identity-sync fetch when Spoolman is unavailable",
                 "[ams_edit_overlay][card][spoolman]") {
    // A Spoolman-less printer must not fire a doomed identity-sync fetch (one
    // RPC + warn log) every time the slot editor opens. show_for_slot() gates
    // the open-time re-fetch on printer_has_spoolman, matching enter_spool_edit.
    //
    // The mock is fully ENABLED here, so if the fetch fired it would return
    // authoritative data and overwrite working_info_ (brand/material). The gate
    // under test is the UI-side availability subject, not the mock's own flag —
    // so an untouched working_info_ proves the fetch never ran.
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);
    client.set_mock_spoolman_enabled(true);

    // Authoritative record whose vendor/material differ from the slot's initial
    // values, so a fired fetch is observable as a working_info_ change.
    client.spoolman_mock().get_mock_spools().clear();
    SpoolInfo authoritative;
    authoritative.id = 7;
    authoritative.vendor = "SpoolmanVendor";
    authoritative.material = "SpoolmanPETG";
    client.spoolman_mock().get_mock_spools().push_back(authoritative);

    SlotInfo slot = tracked_slot(); // spoolman_id = 7
    slot.brand = "SlotBrand";
    slot.material = "SlotPLA";

    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    SECTION("Spoolman unavailable -> no fetch, working_info_ untouched") {
        lv_subject_set_int(spoolman_subj, 0);

        REQUIRE(overlay.show_for_slot(test_screen(), 0, slot, &api, nullptr));
        UpdateQueue::instance().drain();
        process_lvgl(10);

        CHECK(access.working_info().brand == "SlotBrand");
        CHECK(access.working_info().material == "SlotPLA");

        close_editor_overlay();
    }

    SECTION("Spoolman available -> fetch fires, working_info_ synced") {
        lv_subject_set_int(spoolman_subj, 1);

        REQUIRE(overlay.show_for_slot(test_screen(), 0, slot, &api, nullptr));
        UpdateQueue::instance().drain();
        process_lvgl(10);

        CHECK(access.working_info().brand == "SpoolmanVendor");
        CHECK(access.working_info().material == "SpoolmanPETG");

        close_editor_overlay();
    }
}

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

/// Spool ids, of @p listed in list order, whose row's Use is disabled.
std::vector<int> unusable_spool_ids(lv_obj_t* list, const std::vector<int>& listed) {
    std::vector<int> ids;
    for (uint32_t i = 0; i < lv_obj_get_child_count(list) && i < listed.size(); ++i) {
        lv_obj_t* row = lv_obj_get_child(list, static_cast<int32_t>(i));
        lv_obj_t* use = lv_obj_find_by_name(row, "row_use");
        if (use && lv_obj_has_state(use, LV_STATE_DISABLED)) {
            ids.push_back(listed[i]);
        }
    }
    return ids;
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
struct BoxWinsFixture : OverlayConsumerCommitFixture {
    AmsEditOverlay& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access{overlay};
    bool fired = false;
    AmsEditOverlay::EditResult captured;

    BoxWinsFixture() {
        client.spoolman_mock().get_mock_spools().push_back(elegoo_black_asa());
        lv_subject_set_int(lv_xml_get_subject(nullptr, "printer_has_spoolman"), 1);
        get_printer_state().capabilities_state().set_spoolman_available(true);
        UpdateQueue::instance().drain();
    }

    ~BoxWinsFixture() override {
        ModalStack::instance().clear();
        get_printer_state().capabilities_state().set_spoolman_available(false);
        UpdateQueue::instance().drain();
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
        UpdateQueue::instance().drain();
        process_lvgl(10);
    }

    void settle() {
        UpdateQueue::instance().drain();
        process_lvgl(10);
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

TEST_CASE_METHOD(BoxWinsFixture, "the summary says when the printer holds no material for the lane",
                 "[ams_edit_overlay][box_wins][endless_spool]") {
    AmsState::instance().init_subjects(true);
    lv_subject_t* endless = lv_xml_get_subject(nullptr, "ams_endless_state");
    REQUIRE(endless != nullptr);
    const int endless_before = lv_subject_get_int(endless);
    lv_subject_set_int(endless, static_cast<int>(helix::printer::EndlessSpoolStatusKind::On));
    SlotInfo agreeing = box_lane();
    agreeing.material = "ASA";
    agreeing.color_rgb = 0x000000;

    backend->set_firmware_lacks_slot_material_for_testing(true);
    open(true, agreeing);
    REQUIRE(access.spool_disagrees() == 0);
    CHECK(access.firmware_lacks_material() == 1);
    lv_obj_t* note = access.widget("firmware_material_note");
    REQUIRE(note != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(note));
    // With Endless Spool off, nothing is lost by it.
    lv_subject_set_int(endless, static_cast<int>(helix::printer::EndlessSpoolStatusKind::Off));
    CHECK(lv_obj_is_hidden(note));
    lv_subject_set_int(endless,
                       static_cast<int>(helix::printer::EndlessSpoolStatusKind::OnWithoutBackup));
    CHECK_FALSE(lv_obj_is_hidden(note));
    close_editor_overlay();

    // The page has one note line: a disagreeing spool's note, with its
    // actions, takes it.
    open(true, box_lane());
    REQUIRE(access.spool_disagrees() == 1);
    CHECK(lv_obj_is_hidden(access.widget("firmware_material_note")));
    CHECK_FALSE(lv_obj_is_hidden(access.widget("spool_disagreement_note")));
    close_editor_overlay();

    backend->set_firmware_lacks_slot_material_for_testing(false);
    open(true, agreeing);
    CHECK(access.firmware_lacks_material() == 0);
    CHECK(lv_obj_is_hidden(access.widget("firmware_material_note")));
    close_editor_overlay();
    lv_subject_set_int(endless, endless_before);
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

TEST_CASE_METHOD(BoxWinsFixture, "a save on a disagreeing lane does not ask about the spool",
                 "[ams_edit_overlay][box_wins]") {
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
}

TEST_CASE_METHOD(BoxWinsFixture, "a saved slot edit counts once; closing without saving does not",
                 "[ams_edit_overlay][box_wins][feature_actions]") {
    using helix::usage::Action;
    const uint32_t before = helix::usage::pending(Action::SlotEditSaved);
    open(true, box_lane());
    SlotInfo edited = access.working_info();
    edited.remaining_weight_g = 400.0f;
    access.set_working_info(edited);
    access.call_handle_save();
    settle();
    REQUIRE(fired);
    REQUIRE(captured.saved);
    CHECK(helix::usage::pending(Action::SlotEditSaved) == before + 1);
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

TEST_CASE_METHOD(BoxWinsFixture, "unlinking from the note keeps the lane's own filament",
                 "[ams_edit_overlay][box_wins]") {
    open(true, box_lane());
    REQUIRE(access.spool_disagrees() == 1);

    tap("btn_unlink_disagreeing");
    settle();

    CHECK(ModalStack::instance().stack_empty());
    REQUIRE(fired);
    CHECK(captured.saved);
    CHECK(captured.slot_info.spoolman_id == 0);
    CHECK(captured.slot_info.material == "PLA");
    CHECK(captured.slot_info.color_rgb == 0xFF0000U);
}

TEST_CASE_METHOD(BoxWinsFixture,
                 "update in Spoolman on a disagreeing lane moves only what the user changed",
                 "[ams_edit_overlay][box_wins]") {
    // The spool is red ASA, the lane red PLA: only the material disagrees.
    client.spoolman_mock().get_mock_spools().back().color_hex = "FF0000";
    // With a navy ASA on file, Spoolman offers it; taking it repoints the spool only.
    const bool similar_on_file = GENERATE(false, true);
    CAPTURE(similar_on_file);
    if (similar_on_file) {
        client.spoolman_mock().add_vendor(5, "Elegoo");
        client.spoolman_mock().add_filament(88, 5, "ASA", "0000F0", "Navy ASA");
    }
    REQUIRE(helix::test::apply_edit(*backend, 0, box_lane()).success());
    open(true, box_lane());

    SlotInfo edited = access.working_info();
    edited.color_rgb = 0x0000FF;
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
    ModalStack::instance().clear();
}

TEST_CASE_METHOD(BoxWinsFixture,
                 "a translucent edit that repoints the spool files the repointed spool translucent",
                 "[ams_edit_overlay][box_wins][translucent]") {
    client.spoolman_mock().get_mock_spools().back().color_hex = "FF0000";
    REQUIRE(helix::test::apply_edit(*backend, 0, box_lane()).success());
    open(true, box_lane());

    SlotInfo edited = access.working_info();
    edited.color_rgb = 0x0000FF;
    edited.translucent = true;
    access.set_working_info(edited);
    access.call_handle_save();
    settle();
    REQUIRE_FALSE(ModalStack::instance().stack_empty());
    access.save_to_record();
    settle();

    REQUIRE(fired);
    const auto filed = helix::ams::lane_sources(backend->lane_id(0)).spoolman;
    REQUIRE(filed.has_value());
    CHECK(filed->material == std::optional<std::string>("ASA"));
    CHECK(filed->translucent == std::optional<bool>(true));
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

TEST_CASE_METHOD(BoxWinsFixture, "a refused note action leaves the form on the lane",
                 "[ams_edit_overlay][box_wins]") {
    auto owned = std::make_unique<RefusingBoxBackend>(4);
    RefusingBoxBackend* refusing = owned.get();
    backend = refusing;
    AmsState::instance().set_backend(std::move(owned));
    backend->set_firmware_owns_lane_identity_for_testing(true);
    REQUIRE(helix::test::apply_edit(*backend, 0, box_lane()).success());
    const SlotInfo lane = backend->get_slot_info(0);
    refusing->refuse = true;
    REQUIRE(overlay.show_for_slot(
        test_screen(), 0, lane, &api, [this](const AmsEditOverlay::EditResult& r) {
            (void)AmsState::instance().commit_slot_edit(
                r.slot_index, backend->get_slot_info(r.slot_index), r.slot_info);
        }));
    settle();
    REQUIRE(access.spool_disagrees() == 1);

    SECTION("re-apply") {
        tap("btn_reapply_spool");
    }
    SECTION("unlink") {
        tap("btn_unlink_disagreeing");
    }
    settle();

    CHECK(access.working_info().material == "PLA");
    CHECK(access.working_info().spoolman_id == 149);
    CHECK(access.working_info().color_rgb == 0xFF0000U);
    CHECK(access.selected_family() == "PLA");
    CHECK(access.spool_disagrees() == 1);
    CHECK_FALSE(access.dirty());
    close_editor_overlay();
}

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

TEST_CASE_METHOD(BoxWinsFixture, "moving a box-held lane to a third filament still asks",
                 "[ams_edit_overlay][box_wins]") {
    open(true, box_lane());

    SlotInfo edited = access.working_info();
    edited.material = "PETG";
    access.set_working_info(edited);
    access.call_handle_save();
    settle();

    CHECK_FALSE(ModalStack::instance().stack_empty());
    CHECK_FALSE(fired);
    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "every listed spool is usable on a lane with no spool",
                 "[ams_edit_overlay][picker][preselect]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr,
                                  /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    access.set_cached_spools(three_spools());
    access.call_render_spool_list("");
    UpdateQueue::instance().drain();
    process_lvgl(10);

    lv_obj_t* list = access.widget("picker_spool_list");
    REQUIRE(list != nullptr);
    REQUIRE(lv_obj_get_child_count(list) == 3);
    CHECK(access.listed_ids() == std::vector<int>{11, 22, 33});
    CHECK(unusable_spool_ids(list, access.listed_ids()).empty());

    access.call_render_spool_list("abs");
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(lv_obj_get_child_count(list) == 1);
    CHECK(access.listed_ids() == std::vector<int>{33});
    CHECK(unusable_spool_ids(list, access.listed_ids()).empty());

    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "picker row names a spool by its filament name",
                 "[ams_edit_overlay][picker][spool_label]") {
    // Two spools of one vendor and material differ only by Spoolman's filament
    // name, so the row's primary label (the only text a compact row shows)
    // has to carry it.
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr,
                                  /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);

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
    UpdateQueue::instance().drain();
    process_lvgl(10);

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

    // The row prints the filament name once, whatever the layout.
    const auto visible_text = [](lv_obj_t* root) {
        std::string text;
        std::vector<lv_obj_t*> stack{root};
        while (!stack.empty()) {
            lv_obj_t* obj = stack.back();
            stack.pop_back();
            if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) {
                continue;
            }
            if (lv_obj_check_type(obj, &lv_label_class)) {
                text += lv_label_get_text(obj);
                text += '\n';
            }
            for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
                stack.push_back(lv_obj_get_child(obj, static_cast<int32_t>(i)));
            }
        }
        return text;
    };
    const auto occurrences = [](const std::string& haystack, const std::string& needle) {
        size_t count = 0;
        for (size_t pos = haystack.find(needle); pos != std::string::npos;
             pos = haystack.find(needle, pos + needle.size())) {
            ++count;
        }
        return count;
    };
    CHECK(occurrences(visible_text(row_for(12)), "Basic PETG Clear") == 1);
    CHECK(occurrences(visible_text(row_for(13)), "Basic PETG White") == 1);

    // A label that holds the name but lays out zero-sized shows nothing.
    lv_obj_update_layout(list);
    lv_obj_t* label = lv_obj_find_by_name(row_for(12), "row_name");
    CHECK(lv_obj_get_height(label) > 0);
    CHECK(lv_obj_get_width(label) > 0);
    // Use stays in the row, beside the text.
    lv_obj_t* use = lv_obj_find_by_name(row_for(12), "row_use");
    lv_area_t row_area;
    lv_area_t use_area;
    lv_obj_get_coords(row_for(12), &row_area);
    lv_obj_get_coords(use, &use_area);
    CHECK(use_area.x2 <= row_area.x2);

    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "picker search burst renders once, after the pause",
                 "[ams_edit_overlay][picker][search]") {
    // A synchronous list rebuild per value_changed freezes the keyboard for the
    // length of the rebuild, per keystroke, at a few hundred spools.
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr,
                                  /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    access.set_cached_spools(two_spools());
    access.call_render_spool_list("");
    UpdateQueue::instance().drain();
    process_lvgl(10);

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

    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "picker zero-match shows no-match state, not fetch-error retry",
                 "[ams_edit_overlay][picker][search]") {
    // The empty-filter result and the failed fetch must not share state 1, or a
    // term that matches nothing flashes "No spools found - tap to retry"
    // mid-word. A successful fetch with no matches is state 3: informational,
    // not an error, and not clickable.
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr,
                                  /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    access.set_cached_spools(two_spools());
    access.call_render_spool_list("zzzz nothing matches this");
    UpdateQueue::instance().drain();
    process_lvgl(10);

    CHECK(access.picker_state() == 3);
    lv_obj_t* no_match = access.widget("picker_no_match");
    REQUIRE(no_match != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(no_match));
    lv_obj_t* retry = access.widget("picker_empty");
    REQUIRE(retry != nullptr);
    CHECK(lv_obj_is_hidden(retry));

    lv_obj_t* list = access.widget("picker_spool_list");
    REQUIRE(list != nullptr);
    CHECK(lv_obj_get_child_count(list) == 0);

    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "picker-entry spool selection commits and closes the editor",
                 "[ams_edit_overlay][picker][header_save]") {
    // When the editor is opened directly on the picker (context-menu
    // "Select spool"), choosing a spool is a one-tap commit — apply + close the
    // whole overlay via the header-Save commit path, firing completion with the
    // applied spool. Spoolman is left unavailable so commit_and_close takes the
    // synchronous local-close branch (no async PATCH seam needed here).
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 0);

    bool fired = false;
    AmsEditOverlay::EditResult captured;
    REQUIRE(overlay.show_for_slot(
        test_screen(), 0, untracked_slot(), nullptr,
        [&](const AmsEditOverlay::EditResult& r) {
            fired = true;
            captured = r;
        },
        /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.mode() == AmsEditOverlay::kModeAssign);

    access.set_cached_spools(two_spools());
    access.call_render_spool_list("");
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // Use spool #22 (eSUN PETG) from the list.
    access.use_spool(22);
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // Committed + closed in one step, completion fired with the applied spool.
    CHECK(fired);
    CHECK(captured.saved);
    CHECK(captured.slot_info.spoolman_id == 22);
    CHECK(captured.slot_info.material == "PETG");

    UpdateQueue::instance().drain();
    process_lvgl(10);
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "the editor title names the position in the active backend's own word",
                 "[ams_edit_overlay][i18n]") {
    // The fixture registers an AmsBackendMock, which reports Happy Hare, whose
    // noun is Gate. The title a user reads above the editor has to be the same
    // word the panel behind it used for the thing they tapped.
    REQUIRE(backend->lane_noun() == helix::ui::LaneNoun::Gate);

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    SlotInfo info = untracked_slot();
    info.slot_index = 2;
    REQUIRE(overlay.show_for_slot(test_screen(), 2, info, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // The title names the screen; the lane strip's chips name the lane by number.
    lv_obj_t* title = access.widget("header_title");
    REQUIRE(title != nullptr);
    CHECK(std::string(lv_label_get_text(title)) == "Edit Filament");
    close_editor_overlay();

    // A tool changer's lane is the tool, spelled in the tool number style.
    // On the fixture's mock printer, whose database answers the lane write.
    auto changer = std::make_unique<helix::AmsBackendToolChanger>(&api, &client);
    changer->set_discovered_tools({"T0", "T1", "T2", "T3"});
    AmsBackend* tc = changer.get();
    backend = nullptr;
    AmsState::instance().set_backend(std::move(changer));
    REQUIRE(tc->start().success());
    helix::test::fire_status(
        client, nlohmann::json{{"toolchanger", {{"status", "ready"}, {"tool_number", 0}}}});
    UpdateQueue::instance().drain_until_empty();
    SettingsManager::instance().init_subjects();
    SettingsManager::instance().set_tool_number_style_setting(ToolNumberStyleSetting::Gcode);
    std::vector<std::string> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& msg, uint32_t) { toasts.push_back(msg); });
    REQUIRE(overlay.show_for_slot(
        test_screen(), 2, tc->get_slot_info(2), nullptr,
        [&](const AmsEditOverlay::EditResult& r) { commit_like_consumer(r); }));
    UpdateQueue::instance().drain();
    CHECK(std::string(lv_label_get_text(access.widget("header_title"))) == "Edit Filament");
    // The toast an assign closes with names the lane the same way.
    access.set_cached_spools(two_spools());
    access.use_spool(22);
    UpdateQueue::instance().drain_until_empty();
    process_lvgl(10);
    REQUIRE_FALSE(toasts.empty());
    CHECK(toasts.back().rfind("T2: ", 0) == 0);
    helix::ui::set_test_toast_hook(nullptr);
    tc->stop();
    SettingsManager::instance().set_tool_number_style_setting(ToolNumberStyleSetting::Auto);
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "picker-entry relink to a different spool never prompts or PATCHes the old spool",
                 "[ams_edit_overlay][filament_picker][picker][header_save]") {
    // A slot linked to spool A, opened directly on the picker, then switched to a
    // DIFFERENT spool B is a pure RELINK, not an edit of A's identity. The
    // "Different filament?" confirm + identity PATCH would clobber the wrong Spoolman record.
    // Assert: no confirm modal, completion fires once with spool B, and NO spool/filament PATCH is
    // sent.

    // Seed the currently-linked spool A (id 7) so the open-time re-fetch has an
    // authoritative record and leaves original_info_ as A's identity.
    SpoolInfo linked_a;
    linked_a.id = 7;
    linked_a.filament_id = 3;
    linked_a.vendor = "Bambu Lab";
    linked_a.material = "ASA";
    linked_a.color_hex = "8A949E";
    client.spoolman_mock().get_mock_spools().push_back(linked_a);
    // The backend mirrors the overlay's initial info, the way a live backend
    // holds the tracked slot the editor was opened on.
    helix::test::apply_edit(*backend, 0, tracked_slot());

    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 1); // is_spoolman_available() -> true
    get_printer_state().capabilities_state().set_spoolman_available(true);

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    bool fired = false;
    AmsEditOverlay::EditResult captured;
    REQUIRE(overlay.show_for_slot(
        test_screen(), 0, tracked_slot(), &api,
        [&](const AmsEditOverlay::EditResult& r) {
            fired = true;
            captured = r;
            commit_like_consumer(r); // the consumer commit owns the server sync
        },
        /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.mode() == AmsEditOverlay::kModeAssign);

    access.set_cached_spools(two_spools());
    access.call_render_spool_list("");
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // Switch the link to spool #22 (eSUN PETG) — a different material/color.
    access.use_spool(22);
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // No "Different filament?" confirm modal interposed.
    CHECK(ModalStack::instance().stack_empty());
    // Committed + closed in one step with the newly linked spool.
    CHECK(fired);
    CHECK(captured.saved);
    CHECK(captured.slot_info.spoolman_id == 22);
    CHECK(captured.slot_info.material == "PETG");
    // The old spool A was never touched: no identity/weight PATCH, no filament
    // repoint, no new filament created.
    CHECK(client.spoolman_mock().spool_updates.empty());
    CHECK(client.spoolman_mock().filament_updates.empty());
    // The new spool is registered as active on the server.
    CHECK(client.spoolman_mock().get_mock_active_spool_id() == 22);

    get_printer_state().capabilities_state().set_spoolman_available(false); // restore clean slate
    UpdateQueue::instance().drain();
    process_lvgl(10);
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "Different Spool then Use never prompts or PATCHes the old spool",
                 "[ams_edit_overlay][filament_picker][picker][header_save]") {
    // Through Edit Spool: Different Spool, then Use on another spool.
    // Same relink semantics: no confirm, no PATCH of the old spool.

    SpoolInfo linked_a;
    linked_a.id = 7;
    linked_a.filament_id = 3;
    linked_a.vendor = "Bambu Lab";
    linked_a.material = "ASA";
    linked_a.color_hex = "8A949E";
    client.spoolman_mock().get_mock_spools().push_back(linked_a);
    helix::test::apply_edit(*backend, 0, tracked_slot());

    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 1);
    get_printer_state().capabilities_state().set_spoolman_available(true);

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    bool fired = false;
    AmsEditOverlay::EditResult captured;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api,
                                  [&](const AmsEditOverlay::EditResult& r) {
                                      fired = true;
                                      captured = r;
                                      commit_like_consumer(r);
                                  }));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    access.call_different_spool(); // Edit Spool's header: Different Spool
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.mode() == AmsEditOverlay::kModeAssign);

    access.set_cached_spools(two_spools());
    access.call_render_spool_list("");
    UpdateQueue::instance().drain();
    process_lvgl(10);

    access.use_spool(22);
    UpdateQueue::instance().drain();
    process_lvgl(10);

    CHECK(ModalStack::instance().stack_empty()); // no identity confirm
    CHECK(fired);
    CHECK(captured.saved);
    CHECK(captured.slot_info.spoolman_id == 22);
    CHECK(client.spoolman_mock().spool_updates.empty());
    CHECK(client.spoolman_mock().filament_updates.empty());
    CHECK(client.spoolman_mock().get_mock_active_spool_id() == 22);

    get_printer_state().capabilities_state().set_spoolman_available(false); // restore clean slate
    UpdateQueue::instance().drain();
    process_lvgl(10);
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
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
    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 0);
    get_printer_state().capabilities_state().set_spoolman_available(false);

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
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // The editor opened on the loaded slot; stage an edit and header-Save the
    // overlay the widget opened.
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    // A linked spool owns the material, so the edit moves the colour, which is
    // the user's to change.
    SlotInfo edited = seeded;
    edited.color_rgb = 0x1E5AA8;
    access.set_working_info(edited);
    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // REQUIRED: the edit reached the backend slot through commit_slot_edit...
    const SlotInfo after = backend->get_slot_info(0);
    REQUIRE(after.color_rgb == 0x1E5AA8u);
    REQUIRE(after.spoolman_id == 169);
    // ...AND the server active-spool sync fired, which a direct backend write
    // never does.
    REQUIRE(client.spoolman_mock().get_mock_active_spool_id() == 169);
}

TEST_CASE_METHOD(EditorFixture,
                 "editing the linked spool's identity (same spool) still prompts to confirm",
                 "[ams_edit_overlay][filament_picker]") {
    // Contrast with the relink cases: when spoolman_id is UNCHANGED and the
    // material identity changes, this is a genuine edit of the linked spool —
    // the "Different filament?" confirmation MUST still interpose (task #16 must
    // not swallow it). Completion does not fire until the user answers.
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);

    // Seed spool 7 so the open-time re-fetch leaves original_info_ as ASA.
    SpoolInfo linked_a;
    linked_a.id = 7;
    linked_a.filament_id = 3;
    linked_a.vendor = "Bambu Lab";
    linked_a.material = "ASA";
    linked_a.color_hex = "8A949E";
    client.spoolman_mock().get_mock_spools().push_back(linked_a);

    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 1);
    get_printer_state().capabilities_state().set_spoolman_available(true);
    UpdateQueue::instance().drain(); // flush the queued availability update
    REQUIRE(get_printer_state().is_spoolman_available());

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    bool fired = false;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api,
                                  [&](const AmsEditOverlay::EditResult&) { fired = true; }));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // Same linked spool (id 7), but change the material identity in place.
    SlotInfo edited = access.working_info();
    edited.material = "PLA"; // ASA -> PLA on the SAME spool 7
    access.set_working_info(edited);

    access.call_handle_save(); // header Save on the editor
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // The relink short-circuit must NOT swallow a same-spool identity edit: it
    // still routes into the confirm path (no early close). Either the confirm
    // modal is up (completion pending) or the fallback save fired against the
    // linked spool — but never a silent no-op relink close.
    const bool confirm_pending = !ModalStack::instance().stack_empty() && !fired;
    const bool save_ran = !client.spoolman_mock().spool_updates.empty() ||
                          !client.spoolman_mock().filament_updates.empty();
    CHECK((confirm_pending || save_ran));

    // Dismiss any modal so teardown is clean.
    if (!ModalStack::instance().stack_empty()) {
        Modal::hide(Modal::get_top());
        UpdateQueue::instance().drain();
        process_lvgl(10);
    }
    if (!fired) {
        close_editor_overlay();
    }
    get_printer_state().capabilities_state().set_spoolman_available(false); // restore clean slate
}

TEST_CASE_METHOD(EditorFixture, "a linked slot still saves a color while Spoolman is offline",
                 "[ams_edit_overlay][spool_edit][1653]") {
    // Colour is the lane's own, not the spool's, so the read-only identity does
    // not reach it: a swatch picked with Spoolman down still saves.
    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 0);
    get_printer_state().capabilities_state().set_spoolman_available(false);
    UpdateQueue::instance().drain();

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    bool fired = false;
    AmsEditOverlay::EditResult captured;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), nullptr,
                                  [&](const AmsEditOverlay::EditResult& r) {
                                      fired = true;
                                      captured = r;
                                  }));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    access.call_enter_editor();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.view() == AmsEditOverlay::kViewEditor);

    access.set_details_color(0x112233);
    access.call_handle_save(); // header Save on spool-edit finishes the edit
    UpdateQueue::instance().drain();
    process_lvgl(10);

    REQUIRE(fired);
    CHECK(captured.slot_info.color_rgb == 0x112233U);
    // A picked colour has no name: the old one described a different colour,
    // and nothing computed from the hex is stored in its place.
    REQUIRE_FALSE(tracked_slot().color_name.empty());
    CHECK(captured.slot_info.color_name.empty());
    CHECK(captured.slot_info.material == tracked_slot().material);
    CHECK(captured.slot_info.brand == tracked_slot().brand);
}

TEST_CASE_METHOD(EditorFixture, "Use after Different Spool links the lane and closes",
                 "[ams_edit_overlay][picker]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 0); // the local-close branch, no PATCH seam

    bool fired = false;
    AmsEditOverlay::EditResult captured;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), nullptr,
                                  [&](const AmsEditOverlay::EditResult& r) {
                                      fired = true;
                                      captured = r;
                                  }));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.mode() == AmsEditOverlay::kModeEdit);

    access.call_different_spool();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.mode() == AmsEditOverlay::kModeAssign);

    access.set_cached_spools(two_spools());
    access.use_spool(22);
    UpdateQueue::instance().drain();
    process_lvgl(10);

    CHECK(fired);
    CHECK(captured.saved);
    CHECK(captured.slot_info.spoolman_id == 22);
    CHECK(captured.slot_info.material == "PETG");
}

TEST_CASE_METHOD(EditorFixture, "Assign Spool lists the lane's linked spool first, as Current",
                 "[ams_edit_overlay][picker][preselect][2095]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    // An empty lane pins nothing; a lane linked to spool 33 (last in recency) leads with it.
    const int linked_id = GENERATE(0, 33);
    CAPTURE(linked_id);
    SlotInfo lane;
    if (linked_id) {
        lane = tracked_slot();
        lane.spoolman_id = linked_id;
    }
    REQUIRE(overlay.show_for_slot(test_screen(), 0, lane, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    if (linked_id) {
        REQUIRE(access.mode() == AmsEditOverlay::kModeEdit);
        access.call_different_spool();
        UpdateQueue::instance().drain();
        process_lvgl(10);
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

TEST_CASE_METHOD(EditorFixture, "the New Spool list always offers Not Listed? Add New Spool",
                 "[ams_edit_overlay][picker][setup_entry]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);

    bool spoolman = true;
    SECTION("spools listed") {
        lv_subject_set_int(spoolman_subj, 1);
        REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr,
                                      /*open_on_picker=*/true));
        UpdateQueue::instance().drain();
        access.set_cached_spools(two_spools());
        access.call_render_spool_list("");
    }
    SECTION("nothing matches the search") {
        lv_subject_set_int(spoolman_subj, 1);
        REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr,
                                      /*open_on_picker=*/true));
        UpdateQueue::instance().drain();
        access.set_cached_spools(two_spools());
        access.call_render_spool_list("zzzz nothing matches");
        CHECK(access.listed_ids().empty());
    }
    SECTION("no Spoolman") {
        spoolman = false;
        lv_subject_set_int(spoolman_subj, 0);
        REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr,
                                      /*open_on_picker=*/true));
        UpdateQueue::instance().drain();
    }
    process_lvgl(10);
    REQUIRE(access.page() == AmsEditOverlay::kPageList);
    CHECK(access.shown("btn_add_new"));
    CHECK(access.shown("picker_search") == spoolman);

    // It opens the Filament screen on a new spool, offering Spoolman where it is set up.
    access.click("btn_add_new");
    process_lvgl(10);
    CHECK(access.page() == AmsEditOverlay::kPageFilament);
    CHECK(access.adding() == 1);
    CHECK(access.shown("add_to_spoolman_check") == spoolman);
    CHECK(access.dropdown_selected("dropdown_brand") == "Generic");
    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture,
                 "an empty lane opens on its empty page and a filled one on its summary",
                 "[ams_edit_overlay][views]") {
    // The Save gate reads the lane-records subject, which must exist when the
    // editor is built, as it does in the app.
    AmsState::instance().init_subjects(true);
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    SECTION("empty lane") {
        REQUIRE(overlay.show_for_slot(test_screen(), 0, SlotInfo{}, nullptr, nullptr));
        UpdateQueue::instance().drain();
        process_lvgl(10);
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
        UpdateQueue::instance().drain();
        process_lvgl(10);
        CHECK(access.page() == AmsEditOverlay::kPageEmpty);
        CHECK(access.shown("btn_same_filament"));
        CHECK(access.subject_text("ams_edit_last_material") ==
              "PETG · " + helix::ams::slot_color_name(0xFF6600));
    }
    SECTION("lane with a spool") {
        REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr));
        UpdateQueue::instance().drain();
        process_lvgl(10);
        CHECK(access.mode() == AmsEditOverlay::kModeEdit);
        CHECK(access.page() == AmsEditOverlay::kPageSummary);
        CHECK(access.shown("filament_tile"));
        CHECK(access.shown("btn_my_spools"));
        CHECK_FALSE(access.shown("empty_page"));
        CHECK(access.widget("btn_edit_save") == nullptr);
    }
    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "weightless slot opens clean — no fabricated weights",
                 "[ams_edit_overlay][dirty]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    show_overlay_for_mock_slot_without_weights(*this); // SlotInfo with total/remaining = -1
    access.call_update_ui();

    REQUIRE_FALSE(access.is_dirty());
    REQUIRE(access.working_info().total_weight_g <= 0);     // untouched
    REQUIRE(access.working_info().remaining_weight_g <= 0); // untouched

    close_editor_overlay();
}

TEST_CASE("build_spool_patches splits spool-level vs filament-level fields",
          "[ams_edit_overlay][spool_details]") {
    SpoolInfo original;
    original.id = 42;
    original.filament_id = 7;
    original.remaining_weight_g = 500.0;
    original.spool_weight_g = 140.0;
    original.price = 19.99;
    original.lot_nr = "LOT-A";
    original.location = "Shelf A";
    original.comment = "";
    original.color_hex = "#FF0000";

    SpoolInfo edited = original;
    edited.remaining_weight_g = 450.0;
    edited.spool_weight_g = 200.0;
    edited.price = 24.99;
    edited.lot_nr = "LOT-B";
    edited.location = "Shelf B";
    edited.comment = "dried 4h";
    edited.color_hex = "#00FF00";

    nlohmann::json spool_patch;
    nlohmann::json filament_patch;
    AmsEditOverlayViewTestAccess::build_spool_patches(original, edited, spool_patch,
                                                      filament_patch);

    CHECK(spool_patch["remaining_weight"] == Catch::Approx(450.0));
    CHECK(spool_patch["price"] == Catch::Approx(24.99));
    CHECK(spool_patch["lot_nr"] == "LOT-B");
    CHECK(spool_patch["location"] == "Shelf B");
    CHECK(spool_patch["comment"] == "dried 4h");
    CHECK(spool_patch["spool_weight"] == Catch::Approx(200.0));

    CHECK(filament_patch.count("spool_weight") == 0);
    CHECK(filament_patch["color_hex"] == "#00FF00");
    CHECK(filament_patch.count("remaining_weight") == 0);

    // No changes -> both empty
    nlohmann::json empty_spool;
    nlohmann::json empty_filament;
    AmsEditOverlayViewTestAccess::build_spool_patches(original, original, empty_spool,
                                                      empty_filament);
    CHECK(empty_spool.empty());
    CHECK(empty_filament.empty());
}

TEST_CASE_METHOD(EditorFixture, "a failed Spoolman save keeps the editor open and commits nothing",
                 "[ams_edit_overlay][spool_edit]") {
    // A save that did not reach Spoolman has changed nothing anywhere, so the
    // editor stays on the user's edit rather than closing on a local commit
    // they would read as saved.
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);

    SpoolInfo linked;
    linked.id = 7;
    linked.filament_id = 3;
    linked.vendor = "Generic";
    linked.material = "PLA";
    linked.color_hex = "112233";
    client.spoolman_mock().get_mock_spools().push_back(linked);

    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 1);
    get_printer_state().capabilities_state().set_spoolman_available(true);
    UpdateQueue::instance().drain();

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    bool fired = false;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api,
                                  [&](const AmsEditOverlay::EditResult&) { fired = true; }));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // Every Spoolman request from here on fails.
    client.set_mock_spoolman_enabled(false);
    helix::TextLogCapture log;

    // A brand move on a linked spool changes which filament the spool points
    // at, so it PROMPTS (Update in Spoolman / Unlink) exactly like a material
    // move - not silently writing. The prompt owns this save; nothing is
    // written until a button answers it.
    SlotInfo edited = access.working_info();
    edited.brand = "Sunlu";
    access.set_working_info(edited);
    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK_FALSE(ModalStack::instance().stack_empty()); // the Update/Unlink prompt
    CHECK_FALSE(log.contains("Spoolman save failed")); // no write was attempted
    CHECK_FALSE(fired);

    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "a failed Spoolman write keeps the editor open on the staged edit",
                 "[ams_edit_overlay][spoolman][failure]") {
    // A weight-only edit (spool-level, no identity move) reaches the Spoolman
    // write with no prompt - and with every request failing, nothing is
    // written anywhere, so the editor stays on the user's edit rather than
    // closing on a local commit they would read as saved.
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

    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 1);
    get_printer_state().capabilities_state().set_spoolman_available(true);
    UpdateQueue::instance().drain();

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    bool fired = false;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api,
                                  [&](const AmsEditOverlay::EditResult&) { fired = true; }));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    client.set_mock_spoolman_enabled(false);
    helix::TextLogCapture log;

    SlotInfo weighed = access.working_info();
    weighed.remaining_weight_g = 500;
    access.set_working_info(weighed);
    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    // The toast is queued from inside the deferred save answer.
    UpdateQueue::instance().drain();
    process_lvgl(10);

    CHECK_FALSE(fired);
    CHECK(access.working_info().remaining_weight_g == 500);
    CHECK(log.contains("Spoolman save failed; nothing written"));
    // Save is available again: the edit is still staged and still unsaved.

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
        auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
        REQUIRE(spoolman_subj != nullptr);
        lv_subject_set_int(spoolman_subj, 1);
        get_printer_state().capabilities_state().set_spoolman_available(true);
        UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(EditorFixture, "a slow Spoolman write shows the save spinner until it answers",
                 "[ams_edit_overlay][spoolman][save_spinner]") {
    SpoolmanSaveRig rig;
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &rig.api, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    SlotInfo weighed = access.working_info();
    weighed.remaining_weight_g = 500;
    access.set_working_info(weighed);
    rig.client.defer_next("server.spoolman.proxy");
    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // The write is out and unanswered: Save is held and shows its spinner.
    CHECK(access.save_state() == AmsEditOverlayViewTestAccess::kSaveWaiting);

    rig.client.fire_deferred_error("server.spoolman.proxy",
                                   MoonrakerError::unknown("spoolman unreachable"));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    UpdateQueue::instance().drain();
    CHECK(access.save_state() == AmsEditOverlayViewTestAccess::kSaveFailed);

    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "a slow Spoolman notes PATCH shows the save spinner too",
                 "[ams_edit_overlay][spoolman][save_spinner]") {
    SpoolmanSaveRig rig;
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &rig.api, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    access.open_page(AmsEditOverlay::kPageFilament);
    access.click("more_row");
    process_lvgl(10);
    UpdateQueue::instance().drain();
    process_lvgl(10);
    access.set_detail_field("detail_field_comment", "keep dry");
    UpdateQueue::instance().drain();
    REQUIRE(access.is_dirty());

    rig.client.defer_next("server.spoolman.proxy");
    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);

    CHECK(access.save_state() == AmsEditOverlayViewTestAccess::kSaveWaiting);

    rig.client.fire_deferred_error("server.spoolman.proxy",
                                   MoonrakerError::unknown("spoolman unreachable"));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    UpdateQueue::instance().drain();
    CHECK(access.save_state() != AmsEditOverlayViewTestAccess::kSaveWaiting);

    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture,
                 "an incomplete new spool keeps the editor open and names what is missing",
                 "[ams_edit_overlay][spool_edit]") {
    // "It's a new spool" creates a filament, and Spoolman identifies one by
    // vendor, material and colour. With a field missing there is nothing to
    // create, so the editor stays open rather than closing on a save that
    // wrote nothing.
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);

    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 1);
    get_printer_state().capabilities_state().set_spoolman_available(true);
    UpdateQueue::instance().drain();

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    bool fired = false;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api,
                                  [&](const AmsEditOverlay::EditResult&) { fired = true; }));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    SlotInfo edited = access.working_info();
    edited.brand = "";
    edited.color_rgb = 0xE53935;
    access.set_working_info(edited);

    helix::TextLogCapture log;
    access.save_as_new_spool();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    // The toast is queued from inside the deferred save answer.
    UpdateQueue::instance().drain();
    process_lvgl(10);

    CHECK_FALSE(fired);
    // The save stopped for the missing field rather than as a generic failure,
    // which is what decides the sentence the user is shown.
    CHECK(log.contains("missing a field it is identified by"));
    CHECK_FALSE(log.contains("Spoolman save failed"));
    CHECK(client.spoolman_mock().created_spools.empty());
    CHECK(client.spoolman_mock().created_filaments.empty());

    NavigationManager::instance().go_back();
    UpdateQueue::instance().drain();
    process_lvgl(10);
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "a successful Spoolman save re-reads the linked spool onto the lane before the "
                 "next poll",
                 "[ams_edit_overlay][spoolman][1653]") {
    // A linked spool resolves its identity and its weights from the lane's
    // Spoolman record, which only a fetch writes, and the poll is a whole
    // interval wide. The save is the moment that record is known stale, so it
    // re-reads the spool it just wrote.
    seed_linked_spool(api, client, *backend);
    const helix::ams::LaneId lane = backend->lane_id(0);
    poll_lane_once(lane);
    REQUIRE(helix::ams::lane_sources(lane).spoolman->remaining_weight_g == 850.0F);

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    bool fired = false;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api,
                                  [&](const AmsEditOverlay::EditResult& r) {
                                      fired = true;
                                      commit_like_consumer(r);
                                  }));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // A weight move is an edit Spoolman has to write, and it never prompts.
    SlotInfo edited = access.working_info();
    edited.remaining_weight_g = 600.0F;
    access.set_working_info(edited);

    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(fired);
    REQUIRE(ModalStack::instance().stack_empty());

    // The save reached Spoolman. Separated from the lane check below so a
    // failure names which of the two halves broke.
    const auto& spools = client.spoolman_mock().get_mock_spools();
    const auto served =
        std::find_if(spools.begin(), spools.end(), [](const SpoolInfo& s) { return s.id == 7; });
    REQUIRE(served != spools.end());
    REQUIRE(served->remaining_weight_g == 600.0);

    // The read is issued after the commit, and its answer is filed from a
    // later drain.
    UpdateQueue::instance().drain();
    process_lvgl(10);

    const auto record = helix::ams::lane_sources(lane).spoolman;
    REQUIRE(record.has_value());
    REQUIRE(record->remaining_weight_g.has_value());
    CHECK(*record->remaining_weight_g == 600.0F);

    get_printer_state().capabilities_state().set_spoolman_available(false); // restore clean slate
    UpdateQueue::instance().drain();
    process_lvgl(10);
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "an updated spool is refiled on its lane before the next poll",
                 "[ams_edit_overlay][spoolman][1653]") {
    // A spool created by the save has never been fetched, so the lane still
    // carries the spool it was bound to before. The read follows the id the
    // commit just bound, not the one the editor opened on.
    seed_linked_spool(api, client, *backend);
    const helix::ams::LaneId lane = backend->lane_id(0);
    poll_lane_once(lane);

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    AmsEditOverlay::EditResult captured;
    bool fired = false;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api,
                                  [&](const AmsEditOverlay::EditResult& r) {
                                      fired = true;
                                      captured = r;
                                      commit_like_consumer(r);
                                  }));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // A material move is an identity change, so Save asks whose spool this is.
    SlotInfo edited = access.working_info();
    edited.material = "PETG";
    access.set_working_info(edited);

    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);

    REQUIRE_FALSE(ModalStack::instance().stack_empty()); // "Different filament?"
    lv_obj_t* dlg = ModalStack::instance().top_dialog();
    REQUIRE(dlg != nullptr);
    lv_obj_t* confirm_btn = lv_obj_find_by_name(dlg, "btn_primary");
    REQUIRE(confirm_btn != nullptr);
    lv_obj_send_event(confirm_btn, LV_EVENT_CLICKED, nullptr);
    UpdateQueue::instance().drain();
    process_lvgl(10);

    REQUIRE(fired);
    // "Update in Spoolman" REPOINTS the spool at the matching filament: the
    // spool keeps its id and the lane's record now states the new material.
    REQUIRE(captured.slot_info.spoolman_id != 0);
    REQUIRE(captured.slot_info.spoolman_id == 7);

    UpdateQueue::instance().drain();
    process_lvgl(10);

    const auto record = helix::ams::lane_sources(lane).spoolman;
    REQUIRE(record.has_value());
    CHECK(record->spoolman_id == captured.slot_info.spoolman_id);
    CHECK(record->material == "PETG");

    get_printer_state().capabilities_state().set_spoolman_available(false); // restore clean slate
    UpdateQueue::instance().drain();
    process_lvgl(10);
}

TEST_CASE("AmsEditOverlay::temps_line shows one temperature for equal ends and leaves out unknowns",
          "[ams_edit_overlay][temps]") {
    CHECK(AmsEditOverlay::temps_line(200, 230, 60) == "Nozzle 200-230°C \xC2\xB7 Bed 60°C");
    CHECK(AmsEditOverlay::temps_line(210, 210, 60) == "Nozzle 210°C \xC2\xB7 Bed 60°C");
    CHECK(AmsEditOverlay::temps_line(210, 210, 0) == "Nozzle 210°C");
    CHECK(AmsEditOverlay::temps_line(0, 0, 60) == "Bed 60°C");
    CHECK(AmsEditOverlay::temps_line(0, 0, 0).empty());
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

TEST_CASE_METHOD(EditorFixture, "apply_family_change pins the brand/variant reset rules",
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

TEST_CASE_METHOD(EditorFixture, "editor dropdowns publish families, variants, Generic-first brands",
                 "[ams_edit_overlay][dropdown]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    SlotInfo info = untracked_slot(); // PETG
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // Material dropdown: the slot's family is selected, the list carries the
    // families and ends in the browse entry.
    const std::string materials = access.dropdown_options("dropdown_material");
    CHECK(materials.find("PETG") != std::string::npos);
    CHECK(access.dropdown_selected("dropdown_material") == "PETG");
    const std::string browse = "Browse catalog...";
    CHECK(materials.size() > browse.size() + 1);
    CHECK(materials.compare(materials.size() - browse.size(), browse.size(), browse) == 0);

    // Brand dropdown: Generic leads and the browse entry trails.
    const std::string brands = access.dropdown_options("dropdown_brand");
    CHECK(brands.find("Generic\n") == 0);
    CHECK(access.dropdown_selected("dropdown_brand") == "Generic");

    close_editor_overlay();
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

TEST_CASE_METHOD(EditorFixture, "every identity dropdown stages its pick through value_changed",
                 "[ams_edit_overlay][dropdown][callback]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // Material, through the stacked layout's dropdown.
    REQUIRE(access.pick_dropdown("dropdown_material", "PLA"));
    process_lvgl(5);
    CHECK(access.sel().family == "PLA");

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
TEST_CASE_METHOD(EditorFixture, "values the catalog cannot place open selected",
                 "[ams_edit_overlay][dropdown][product]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    SlotInfo info = untracked_slot();
    auto open = [&] {
        REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
        UpdateQueue::instance().drain();
        process_lvgl(10);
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
        UpdateQueue::instance().drain();
        process_lvgl(10);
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
}

TEST_CASE_METHOD(EditorFixture, "weight pill keypad stages remaining grams",
                 "[ams_edit_overlay][weight]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    SlotInfo info = untracked_slot();
    info.remaining_weight_g = 750;
    info.total_weight_g = 1000;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    access.call_apply_weight(600);
    UpdateQueue::instance().drain();
    CHECK(access.working_info().remaining_weight_g == 600);
    CHECK(access.working_info().total_weight_g == 1000); // known total untouched
    CHECK(access.is_dirty());
    close_editor_overlay();

    // A weightless slot: the summary showed a full spool of the default size,
    // and a typed weight is what is left of that.
    SlotInfo bare = untracked_slot();
    bare.remaining_weight_g = -1;
    bare.total_weight_g = -1;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, bare, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    access.call_apply_weight(750);
    UpdateQueue::instance().drain();
    CHECK(access.working_info().remaining_weight_g == 750);
    CHECK(access.working_info().total_weight_g == spool_assign::kDefaultSpoolGrams);
    close_editor_overlay();
}

// An unweighed lane with no material opens on Assign Spool, whose size chips
// say what the spool going in weighs: 1 kg until another chip or a typed
// weight says otherwise. Back's Save commits the same form.
TEST_CASE_METHOD(EditorFixture, "a new spool on an unweighed lane saves as 1 kg",
                 "[ams_edit_overlay][weight][afc-edit-echo][spool-assign]") {
    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 0); // the local commit, no Spoolman save
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    SlotInfo fresh = untracked_slot_without_weights();
    fresh.material.clear();
    bool fired = false;
    AmsEditOverlay::EditResult result;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, fresh, nullptr,
                                  [&](const AmsEditOverlay::EditResult& r) {
                                      fired = true;
                                      result = r;
                                  }));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.mode() == AmsEditOverlay::kModeAssign);

    float want_remaining = 1000.0f;
    SECTION("a material on a lane with none: a 1 kg spool") {
        REQUIRE(access.pick_dropdown("dropdown_material", "PLA"));
    }
    SECTION("a weight typed beside it stands") {
        REQUIRE(access.pick_dropdown("dropdown_material", "PLA"));
        access.call_apply_weight(0);
        want_remaining = 0.0f;
    }
    SECTION("a colour alone is a spool of the material the form shows") {
        access.call_apply_color(0x00FF00);
    }
    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);

    REQUIRE(fired);
    CHECK(result.slot_info.material == "PLA");
    CHECK(result.slot_info.remaining_weight_g == Catch::Approx(want_remaining));
    CHECK(result.slot_info.total_weight_g == Catch::Approx(1000.0f));
}

TEST_CASE_METHOD(EditorFixture, "Assign Spool keeps the weight a lane with no material reads",
                 "[ams_edit_overlay][weight][spool-assign]") {
    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 0); // the local commit, no Spoolman save
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    // An AFC lane tracking 640 g of a 1 kg spool, its material not yet named.
    SlotInfo reading = untracked_slot_without_weights();
    reading.material.clear();
    reading.remaining_weight_g = 640.0f;
    reading.total_weight_g = 1000.0f;
    bool fired = false;
    AmsEditOverlay::EditResult result;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, reading, nullptr,
                                  [&](const AmsEditOverlay::EditResult& r) {
                                      fired = true;
                                      result = r;
                                  }));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.mode() == AmsEditOverlay::kModeAssign);
    CHECK(access.subject_text("ams_edit_remaining_text") == "640 g");

    REQUIRE(access.pick_dropdown("dropdown_material", "PLA"));
    access.call_assign_local();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(fired);
    CHECK(result.slot_info.remaining_weight_g == Catch::Approx(640.0f));
    CHECK(result.slot_info.total_weight_g == Catch::Approx(1000.0f));
}

TEST_CASE_METHOD(EditorFixture, "relabelling a lane that already had a material keeps its weight",
                 "[ams_edit_overlay][weight][afc-edit-echo]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    SlotInfo spent = untracked_slot_without_weights();
    spent.material = "PETG";
    REQUIRE(overlay.show_for_slot(test_screen(), 0, spent, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    SlotInfo edited = access.working_info();
    edited.material = "PLA";
    access.set_working_info(edited);
    CHECK(access.saving().remaining_weight_g < 0.0f);
    CHECK(access.saving().total_weight_g < 0.0f);
    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "Reset to tag restores identity, not just the colour",
                 "[ams_edit_overlay][dropdown][tag]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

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
    UpdateQueue::instance().drain();
    process_lvgl(10);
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
    UpdateQueue::instance().drain();
    process_lvgl(10);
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

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "a lane whose backend reads no tag badges the scan assigned to it",
                 "[ams_edit_overlay][tag][spool_tags]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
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
    UpdateQueue::instance().drain();
    process_lvgl(10);
    const bool tagged = access.has_tag();
    const int material_badge =
        lv_subject_get_int(lv_xml_get_subject(nullptr, "ams_edit_tag_material"));
    close_editor_overlay();
    tags.detach();
    CHECK(tagged);
    CHECK(material_badge == 1);
}

TEST_CASE_METHOD(EditorFixture, "a dropdown pick refreshes the temperature line",
                 "[ams_edit_overlay][dropdown][r10]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    SlotInfo info = untracked_slot(); // PETG opens with PETG's range
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    auto* temps = lv_xml_get_subject(nullptr, "ams_edit_temp_text");
    REQUIRE(temps != nullptr);
    const std::string petg_range = lv_subject_get_string(temps);
    REQUIRE(petg_range.find("PETG") == std::string::npos); // range text, not name
    CHECK(!petg_range.empty());

    // Move the family to PLA through the dropdown path; the temps line must
    // follow the pick immediately, not only after Save.
    AmsEditOverlay::SpoolEditSelection sel = access.sel();
    REQUIRE(sel.family == "PETG");
    REQUIRE(access.pick_dropdown("dropdown_material", "PLA"));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(access.sel().family == "PLA");
    CHECK(lv_subject_get_string(temps) != petg_range);

    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "a More-section edit lights Save and stages on it",
                 "[ams_edit_overlay][more]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    SlotInfo info = untracked_slot();
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE_FALSE(access.is_dirty());

    // A Notes-only edit is a real edit: dirty, Save lit, and it survives
    // Save's staging.
    access.set_detail_field("detail_field_comment", "keep dry");
    UpdateQueue::instance().drain();
    CHECK(access.is_dirty());

    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(access.detail_comment() == "keep dry");

    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "the Spoolman Details page shows its fields whole, unscrolled",
                 "[ams_edit_overlay][more]") {
    // The details row exists only on a Spoolman-linked slot.
    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 1);
    get_printer_state().capabilities_state().set_spoolman_available(true);
    UpdateQueue::instance().drain();

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.is_managed() == 1);
    access.open_page(AmsEditOverlay::kPageFilament);
    access.click("more_row");
    process_lvgl(10);
    REQUIRE(access.page() == AmsEditOverlay::kPageDetails);

    lv_obj_t* content = access.widget("overlay_content");
    lv_obj_t* comment = access.widget("detail_field_comment");
    REQUIRE(content);
    REQUIRE(comment);
    REQUIRE(access.shown("detail_field_comment"));
    lv_obj_update_layout(content);
    lv_area_t field;
    lv_area_t box;
    lv_obj_get_coords(comment, &field);
    lv_obj_get_coords(content, &box);
    CHECK(field.y2 <= box.y2);
    CHECK(lv_obj_get_scroll_bottom(content) <= 0);

    // Back leaves the whole form: the summary, in one step.
    access.call_handle_back();
    CHECK(access.page() == AmsEditOverlay::kPageSummary);

    close_editor_overlay();
    get_printer_state().capabilities_state().set_spoolman_available(false);
    UpdateQueue::instance().drain();
    process_lvgl(10);
}

TEST_CASE_METHOD(EditorFixture, "a scanned relink reseeds the More section to the new spool",
                 "[ams_edit_overlay][more][relink]") {
    // The More fields must describe the spool the slot NOW names, and the
    // Save PATCH must target that spool's record, never the one the editor
    // opened on.
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);

    SpoolInfo spool_b;
    spool_b.id = 22;
    spool_b.filament_id = 9;
    spool_b.vendor = "eSUN";
    spool_b.material = "PETG";
    spool_b.color_hex = "FF6600";
    spool_b.location = "Shelf B";
    client.spoolman_mock().get_mock_spools().push_back(spool_b);

    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 1);
    get_printer_state().capabilities_state().set_spoolman_available(true);
    UpdateQueue::instance().drain();

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // Relink to spool B by scanning its label.
    access.scan_spool(spool_b);
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // The More section now carries B's identity, not A's.
    CHECK(access.detail_id() == 22);
    CHECK(access.working_info().spoolman_id == 22);

    // A Notes edit on B saves against B's record.
    access.set_detail_field("detail_field_comment", "on B");
    UpdateQueue::instance().drain();
    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(20);
    UpdateQueue::instance().drain();
    process_lvgl(20);

    bool patched_b = false;
    for (const auto& upd : client.spoolman_mock().spool_updates) {
        if (upd.spool_id == 22) {
            patched_b = true;
        }
    }
    CHECK(patched_b);

    close_editor_overlay();
    get_printer_state().capabilities_state().set_spoolman_available(false);
    UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(EditorFixture, "a combined material+notes save loses neither",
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

    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 1);
    get_printer_state().capabilities_state().set_spoolman_available(true);
    UpdateQueue::instance().drain();

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    bool fired = false;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api,
                                  [&](const AmsEditOverlay::EditResult& r) { fired = r.saved; }));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    // Move the material AND edit the notes in one save.
    SlotInfo edited = access.working_info();
    edited.material = "PETG";
    access.set_working_info(edited);
    access.set_detail_field("detail_field_comment", "combined edit");
    UpdateQueue::instance().drain();

    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);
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
    get_printer_state().capabilities_state().set_spoolman_available(false);
    UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(EditorFixture, "a linked slot's family change refreshes the temps line",
                 "[ams_edit_overlay][r10][linked]") {
    // A linked slot carries its spool's stored range; a family pick must
    // show the picked family's range, not the stored one.
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);

    SpoolInfo linked;
    linked.id = 7;
    linked.filament_id = 3;
    linked.vendor = "Bambu Lab";
    linked.material = "ASA"; // ASA prints far hotter than PLA
    linked.color_hex = "8A949E";
    client.spoolman_mock().get_mock_spools().push_back(linked);

    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 1);
    get_printer_state().capabilities_state().set_spoolman_available(true);
    UpdateQueue::instance().drain();

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    // The linked spool's OWN range, as a fetched record leaves it: hot ASA
    // numbers that a PLA pick must not keep showing.
    SlotInfo info = tracked_slot();
    info.material = "ASA";
    info.nozzle_temp_min = 260;
    info.nozzle_temp_max = 290;
    info.bed_temp = 100;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, &api, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    auto* temps = lv_xml_get_subject(nullptr, "ams_edit_temp_text");
    REQUIRE(temps != nullptr);
    const std::string asa_range = lv_subject_get_string(temps); // ASA's stored range
    REQUIRE_FALSE(asa_range.empty());

    // Move the family to PLA through the dropdown; PLA's cooler range must
    // replace ASA's immediately.
    REQUIRE(access.pick_dropdown("dropdown_material", "PLA"));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    const std::string pla_range = lv_subject_get_string(temps);
    CHECK_FALSE(pla_range.empty()); // a range, not a blanked line
    CHECK(pla_range != asa_range);

    close_editor_overlay();
    get_printer_state().capabilities_state().set_spoolman_available(false);
    UpdateQueue::instance().drain();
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
struct MockApiUiFixture : EditorFixture {
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api{client, state};
};

TEST_CASE_METHOD(MockApiUiFixture, "a relink never carries the old spool's More fields over",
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

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.field_text("detail_field_location") == "Dry box 1");

    access.scan_spool(spool_b);
    // Before B's record lands the fields are blank, not A's.
    CHECK(access.field_text("detail_field_location").empty());
    CHECK(access.field_text("detail_field_comment").empty());
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(access.field_text("detail_field_location") == "Shelf B");

    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(20);
    UpdateQueue::instance().drain();

    for (const auto& upd : client.spoolman_mock().spool_updates) {
        const std::string body = upd.patch.dump();
        CHECK(body.find("Dry box 1") == std::string::npos);
        CHECK(body.find("opened 5/3") == std::string::npos);
    }

    if (overlay.get_root() && NavigationManager::instance().is_panel_in_stack(overlay.get_root())) {
        close_editor_overlay();
    }
    set_spoolman_available(false);
}

TEST_CASE_METHOD(MockApiUiFixture, "a late spool record never overwrites a relink or a pick",
                 "[ams_edit_overlay][more][relink]") {
    SpoolInfo& a = mock_spool(client, 7);
    a.vendor = "Bambu Lab";
    a.material = "ASA";
    a.location = "Dry box 1";
    set_spoolman_available(true);

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api, nullptr));
    // The open-time fetch is queued; the user picks before it lands.
    REQUIRE(access.pick_dropdown("dropdown_material", "PLA"));
    UpdateQueue::instance().drain();
    process_lvgl(10);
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
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(access.working_info().spoolman_id == 31);
    CHECK(access.working_info().brand == "Sunlu");
    CHECK(access.field_text("detail_field_location") != "Dry box 1");
    close_editor_overlay();
    set_spoolman_available(false);
}

TEST_CASE_METHOD(EditorFixture,
                 "pick-a-spool entry then Back builds Edit Spool from this slot alone",
                 "[ams_edit_overlay][picker][session]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    // A previous session on a tag-read ASA slot.
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    helix::ams::TagReading tag;
    tag.material = "ASA";
    tag.brand = "Bambu Lab";
    access.set_tag(tag);
    close_editor_overlay();

    // Picker-entry on an untracked PETG slot, then Back to the editor.
    REQUIRE(overlay.show_for_slot(test_screen(), 1, untracked_slot(), nullptr, nullptr, true));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.mode() == AmsEditOverlay::kModeAssign);
    CHECK_FALSE(access.has_tag());
    access.call_handle_back();
    UpdateQueue::instance().drain();
    process_lvgl(10);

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

TEST_CASE_METHOD(EditorFixture, "the editor reopens while its last close is still sliding out",
                 "[ams_edit_overlay][session]") {
    // Overlays slide out only on the full-effects tier with animations on.
    ScopedTier tier(helix::PlatformTier::STANDARD);
    auto& display = DisplaySettingsManager::instance();
    const bool animations_were_enabled = display.get_animations_enabled();
    display.set_animations_enabled(true);

    auto& overlay = get_ams_edit_overlay();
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

TEST_CASE_METHOD(MockApiUiFixture, "a Spoolman save completes even if the editor was covered",
                 "[ams_edit_overlay][save][session]") {
    SpoolInfo& a = mock_spool(client, 7);
    a.filament_id = 3;
    a.vendor = "Bambu Lab";
    a.material = "ASA";
    a.color_hex = "8A949E";
    a.comment = "";
    set_spoolman_available(true);

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    bool saved = false;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api,
                                  [&](const AmsEditOverlay::EditResult& r) { saved = r.saved; }));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    access.set_detail_field("detail_field_comment", "covered");
    access.call_handle_save();
    access.drop_screen_lifetime(); // covered before the PATCH answers
    UpdateQueue::instance().drain();
    process_lvgl(20);
    UpdateQueue::instance().drain();
    process_lvgl(20);

    CHECK(saved);
    if (!saved) {
        close_editor_overlay();
    }
    set_spoolman_available(false);
}

TEST_CASE_METHOD(EditorFixture, "the editor shows Spoolman's parts only for a linked spool",
                 "[ams_edit_overlay][more][add_link]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    set_spoolman_available(true);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK_FALSE(access.shown("more_row")); // the logistics fields are Spoolman's
    CHECK(access.subject_text("ams_edit_spoolman_id").empty());
    close_editor_overlay();

    // Linked: the details row shows, and the header names the spool it saves to.
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(access.shown("more_row"));
    CHECK(access.subject_text("ams_edit_spoolman_id") == "#7");
    close_editor_overlay();

    // No Spoolman: no details row, and Clear Lane stays.
    set_spoolman_available(false);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    access.open_page(AmsEditOverlay::kPageFilament);
    CHECK_FALSE(access.shown("more_row"));
    access.open_page(AmsEditOverlay::kPageSummary);
    CHECK(access.shown("btn_clear_spool"));
    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "a price the field rounds does not make the editor dirty",
                 "[ams_edit_overlay][more][price]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);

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

TEST_CASE_METHOD(EditorFixture, "a material with few makers lists Generic once",
                 "[ams_edit_overlay][dropdown]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    // PLA has many makers, HIPS one besides Generic, EVA only Generic. The
    // slot's brand spelling differs in case from the catalog's.
    for (const char* material : {"PLA", "HIPS", "EVA"}) {
        CAPTURE(material);
        SlotInfo info = untracked_slot();
        info.material = material;
        info.brand = "generic";
        REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
        UpdateQueue::instance().drain();
        process_lvgl(10);

        const auto brands = split_options(access.dropdown_options("dropdown_brand"));
        const auto generics = std::count_if(brands.begin(), brands.end(), [](const auto& b) {
            return helix::text_io::equals_ignore_case(b, "Generic");
        });
        CHECK(generics == 1);
        REQUIRE_FALSE(brands.empty());
        CHECK(brands.front() == "Generic");
        CHECK(brands.back() == lv_tr("Browse catalog..."));
        CHECK(access.dropdown_selected("dropdown_brand") == "Generic");
        close_editor_overlay();
    }
}

TEST_CASE_METHOD(EditorFixture, "picking Browse catalog opens the catalog sheet",
                 "[ams_edit_overlay][dropdown][callback]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    const std::string browse = lv_tr("Browse catalog...");

    // EVA's brand list is two entries, HIPS three, PLA many.
    for (const char* material : {"EVA", "HIPS", "PLA"}) {
        for (const char* row : {"dropdown_brand", "dropdown_material"}) {
            CAPTURE(material, row);
            SlotInfo info = untracked_slot();
            info.material = material;
            REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
            UpdateQueue::instance().drain();
            process_lvgl(10);
            const std::string before = access.dropdown_selected(row);
            REQUIRE_FALSE(access.catalog_sheet_visible());

            REQUIRE(access.pick_dropdown(row, browse));
            process_lvgl(5);
            CHECK(access.catalog_sheet_visible());
            // The row keeps showing the real selection behind the sheet.
            CHECK(access.dropdown_selected(row) == before);
            CHECK(access.sel().family == material);

            access.hide_catalog_sheet();
            process_lvgl(5);
            close_editor_overlay();
        }
    }
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture, "a Material dropdown pick reaches the saved slot",
                 "[ams_edit_overlay][dropdown][callback][commit]") {
    SlotInfo start = untracked_slot();
    start.material = "TPU-85A";
    REQUIRE(helix::test::apply_edit(*backend, 0, start).success());

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    bool fired = false;
    AmsEditOverlay::EditResult captured;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, start, nullptr,
                                  [&](const AmsEditOverlay::EditResult& r) {
                                      fired = true;
                                      captured = r;
                                      commit_like_consumer(r);
                                  }));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    REQUIRE(access.pick_dropdown("dropdown_material", "HIPS"));
    process_lvgl(5);
    SECTION("Brand left as it opened") {}
    SECTION("Brand re-picked as Generic") {
        REQUIRE(access.pick_dropdown("dropdown_brand", "Generic"));
        process_lvgl(5);
    }
    CHECK(access.dropdown_selected("dropdown_brand") == "Generic");

    // A colour change rides the same save, so Save is open whatever the
    // dropdowns staged.
    access.call_apply_color(0x1E88E6);
    UpdateQueue::instance().drain();
    process_lvgl(10);

    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);

    REQUIRE(fired);
    CHECK(captured.saved);
    CHECK(captured.slot_info.material == "HIPS");
    CHECK(captured.slot_info.brand == "Generic");
    CHECK(backend->get_slot_info(0).material == "HIPS");
    CHECK(backend->get_slot_info(0).brand == "Generic");
    CHECK(backend->get_slot_info(0).color_rgb == 0x1E88E6);
    // Save commits the color, so it leads the filament recents.
    CHECK(helix::ColorRecents::list(helix::ColorRecents::Kind::Filament).front() == 0x1E88E6);
}

TEST_CASE_METHOD(EditorFixture, "a variant the catalog lacks shows as the selected entry",
                 "[ams_edit_overlay][dropdown]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    SlotInfo info = untracked_slot();
    info.material = "PLA-Zebra";
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    REQUIRE(access.sel().family == "PLA");
    REQUIRE(access.sel().variant == "Zebra");
    CHECK(access.dropdown_selected("dropdown_material") ==
          filament::compose_family_type("PLA", "Zebra"));
    CHECK_FALSE(access.is_dirty());
    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "Browse catalog leaves the row intact and a pick sets the temps",
                 "[ams_edit_overlay][dropdown][browse][2029]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    SlotInfo info = untracked_slot(); // PETG, Generic
    info.nozzle_temp_min = 199;
    info.nozzle_temp_max = 201;
    info.bed_temp = 33;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    auto* temps = lv_xml_get_subject(nullptr, "ams_edit_temp_text");
    REQUIRE(temps != nullptr);
    const std::string stored = lv_subject_get_string(temps);
    REQUIRE(stored.find("199") != std::string::npos);

    REQUIRE(access.pick_dropdown("dropdown_material", "Browse catalog..."));
    process_lvgl(10);
    // The sheet is up and the row still names the selection, not the entry.
    lv_obj_t* dlg = ModalStack::instance().top_dialog();
    REQUIRE(dlg != nullptr);
    CHECK(access.dropdown_selected("dropdown_material") == "PETG");

    // Pick the first product row the sheet lists, then Select.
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
    lv_obj_t* select = lv_obj_find_by_name(dlg, "btn_primary");
    REQUIRE(select != nullptr);
    lv_obj_send_event(select, LV_EVENT_CLICKED, nullptr);
    UpdateQueue::instance().drain();
    process_lvgl(10);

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

TEST_CASE_METHOD(EditorFixture, "each field the tag states carries its own badge",
                 "[ams_edit_overlay][tag]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    SlotInfo info = untracked_slot();
    info.material = "PETG";
    info.brand = "Polymaker";
    info.nozzle_temp_min = 230;
    info.nozzle_temp_max = 250;
    info.bed_temp = 80;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    helix::ams::TagReading tag;
    tag.material = "PETG";
    tag.brand = "Polymaker";
    tag.color_rgb = 0x112233; // the slot shows another colour
    tag.nozzle_temp_min = 230;
    tag.nozzle_temp_max = 250;
    tag.bed_temp = 80;
    access.set_tag(tag);
    access.call_update_tag_badges();
    CHECK(subject_int("ams_edit_tag_badge_visible") == 1);
    CHECK(subject_int("ams_edit_tag_material") == 1);
    CHECK(subject_int("ams_edit_tag_brand") == 1);
    CHECK(subject_int("ams_edit_tag_temps") == 1);
    CHECK(subject_int("ams_edit_tag_color") == 0);
    CHECK(subject_int("ams_edit_tag_product") == 0);

    // Moving the material off the tag's drops that badge (and the temps it
    // brought) and keeps the brand's.
    REQUIRE(access.pick_dropdown("dropdown_material", "PLA"));
    process_lvgl(5);
    CHECK(subject_int("ams_edit_tag_material") == 0);
    CHECK(subject_int("ams_edit_tag_temps") == 0);
    CHECK(subject_int("ams_edit_tag_brand") == 1);
    close_editor_overlay();
}

namespace {
/// The "from tag" pill sharing a row with @p dropdown, or nullptr.
lv_obj_t* tag_pill_beside(AmsEditOverlayViewTestAccess& access, const char* dropdown) {
    lv_obj_t* dd = access.widget(dropdown);
    REQUIRE(dd != nullptr);
    // The pill sits in the dropdown's grid cell, beside its label.
    std::vector<lv_obj_t*> stack{lv_obj_get_parent(dd)};
    while (!stack.empty()) {
        lv_obj_t* obj = stack.back();
        stack.pop_back();
        // A status_pill is one label: the pill and its text are the same object.
        if (lv_obj_check_type(obj, &lv_label_class) &&
            std::string(lv_label_get_text(obj)) == "from tag") {
            return obj;
        }
        for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
            stack.push_back(lv_obj_get_child(obj, static_cast<int32_t>(i)));
        }
    }
    return nullptr;
}
} // namespace

TEST_CASE_METHOD(EditorFixture, "the material and brand rows show their from-tag pill",
                 "[ams_edit_overlay][tag]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    SlotInfo info = untracked_slot();
    info.material = "PETG";
    info.brand = "Polymaker";
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    helix::ams::TagReading tag;
    tag.material = "PETG";
    tag.brand = "Polymaker";
    access.set_tag(tag);
    access.call_update_tag_badges();
    process_lvgl(5);

    // The Filament row's pill says the brand is the tag's.
    lv_obj_t* pill = tag_pill_beside(access, "dropdown_brand");
    REQUIRE(pill != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(pill));
    CHECK(subject_int("ams_edit_tag_material") == 1);
    CHECK(subject_int("ams_edit_tag_brand") == 1);

    // A material the tag does not state loses its own flag; the brand keeps
    // its flag, and with it the row's pill.
    REQUIRE(access.pick_dropdown("dropdown_material", "PLA"));
    process_lvgl(5);
    CHECK(subject_int("ams_edit_tag_material") == 0);
    CHECK(subject_int("ams_edit_tag_brand") == 1);
    CHECK_FALSE(lv_obj_is_hidden(pill));

    // Generic and the tag's material: the material alone keeps the pill.
    REQUIRE(access.pick_dropdown("dropdown_brand", "Generic"));
    REQUIRE(access.pick_dropdown("dropdown_material", "PETG"));
    process_lvgl(5);
    REQUIRE(subject_int("ams_edit_tag_brand") == 0);
    REQUIRE(subject_int("ams_edit_tag_material") == 1);
    CHECK_FALSE(lv_obj_is_hidden(pill));
    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "picking another colour drops the colour's from-tag badge",
                 "[ams_edit_overlay][tag][color]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    SlotInfo info = untracked_slot();
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    helix::ams::TagReading tag;
    tag.color_rgb = info.color_rgb;
    access.set_tag(tag);
    access.call_update_tag_badges();
    REQUIRE(subject_int("ams_edit_tag_color") == 1);

    // The first recent chip in the color row, tapped.
    const std::vector<lv_obj_t*> swatches = access.row_swatches();
    REQUIRE_FALSE(swatches.empty());
    lv_obj_t* preset = swatches.front();
    REQUIRE((lv_color_to_u32(helix::ui::swatch_color_of(preset)) & 0xFFFFFF) != info.color_rgb);
    lv_obj_send_event(preset, LV_EVENT_CLICKED, nullptr);
    process_lvgl(5);

    CHECK(access.details_color_set());
    CHECK(subject_int("ams_edit_tag_color") == 0);
    CHECK(subject_int("ams_edit_tag_badge_visible") == 0);
    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "the More section opens collapsed in every session",
                 "[ams_edit_overlay][more][session]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    set_spoolman_available(true);

    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK_FALSE(access.shown("detail_field_comment"));
    access.click("more_row");
    process_lvgl(5);
    REQUIRE(access.shown("detail_field_comment"));
    close_editor_overlay();

    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK_FALSE(access.shown("detail_field_comment"));
    close_editor_overlay();
    set_spoolman_available(false);
}

TEST_CASE_METHOD(MockApiUiFixture, "a cover that drops the open-time fetches re-runs them once",
                 "[ams_edit_overlay][more][session]") {
    SpoolInfo& a = mock_spool(client, 7);
    a.vendor = "Bambu Lab";
    a.material = "ASA";
    a.location = "Dry box 1";

    // Spoolman comes up after the editor opened, so the fetches start from an
    // activation instead of from the open.
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    set_spoolman_available(true);

    // What NavigationManager runs when something (keypad, scanner) covers the
    // editor and is dismissed.
    auto cover_and_return = [&]() {
        overlay.on_deactivate(DeactivateReason::NavigateAway);
        UpdateQueue::instance().drain();
        process_lvgl(10);
        const std::string under_cover = access.field_text("detail_field_location");
        overlay.on_activate();
        return under_cover;
    };

    cover_and_return(); // the return sends both fetches
    // Covered again before either answer is applied: both die with the cover.
    CHECK(cover_and_return().empty());
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(access.field_text("detail_field_location") == "Dry box 1");

    // Both landed: the next cover costs no request.
    const int sent = client.call_count("server.spoolman.proxy");
    cover_and_return();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(client.call_count("server.spoolman.proxy") == sent);

    close_editor_overlay();
    set_spoolman_available(false);
}

TEST_CASE_METHOD(EditorFixture, "the editor's non-swatch targets reach 44px",
                 "[ams_edit_overlay][touch]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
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
    UpdateQueue::instance().drain();
    process_lvgl(10);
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
    UpdateQueue::instance().drain();
    process_lvgl(10);
    check_44("btn_same_filament");
    check_44("btn_choose_spool");
    close_editor_overlay();

    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    check_44("more_row");
    close_editor_overlay();
    set_spoolman_available(false);
}

namespace {
bool areas_overlap(const lv_area_t& a, const lv_area_t& b) {
    return a.x1 <= b.x2 && b.x1 <= a.x2 && a.y1 <= b.y2 && b.y1 <= a.y2;
}
bool area_within(const lv_area_t& inner, const lv_area_t& outer) {
    return inner.x1 >= outer.x1 && inner.y1 >= outer.y1 && inner.x2 <= outer.x2 &&
           inner.y2 <= outer.y2;
}
int y_centre(lv_obj_t* obj) {
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return (a.y1 + a.y2) / 2;
}
} // namespace

TEST_CASE_METHOD(EditorFixture, "the header's labeled buttons are full targets on the title's line",
                 "[ams_edit_overlay][touch][header]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    set_spoolman_available(true);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    auto* scan = lv_xml_get_subject(nullptr, "ams_edit_scan_enabled");
    REQUIRE(scan != nullptr);
    lv_subject_set_int(scan, 1);
    process_lvgl(5);

    lv_obj_t* title = access.widget("header_title");
    REQUIRE(title != nullptr);
    lv_obj_update_layout(title);
    for (const char* name : {"btn_hdr_scan_qr"}) {
        INFO(name);
        REQUIRE(access.shown(name));
        lv_obj_t* btn = access.widget(name);
        // A full touch target, all of it inside the parent's box: LVGL
        // never hit-tests a child outside its parent.
        const lv_area_t hit = access.click_area(name);
        CHECK(lv_area_get_width(&hit) >= 44);
        CHECK(lv_area_get_height(&hit) >= 44);
        lv_area_t parent;
        lv_obj_get_coords(lv_obj_get_parent(btn), &parent);
        CHECK(area_within(hit, parent));
        CHECK(std::abs(y_centre(btn) - y_centre(title)) <= 2);
    }

    // The linked-spool badge is an indicator: no target of its own, so a tap
    // on it is the back button's.
    lv_obj_t* badge = access.widget("header_title_badge");
    REQUIRE(badge != nullptr);
    CHECK_FALSE(lv_obj_is_clickable(badge));

    close_editor_overlay();
    set_spoolman_available(false);
}

TEST_CASE_METHOD(EditorFixture, "colour swatches keep a 7mm pitch on every class's panel",
                 "[ams_edit_overlay][touch][color][grid]") {
    struct Panel {
        int32_t w;
        int32_t h;
        double inches;
    };
    // 7" 800x480, 3.5" 480x320 (and its portrait), 4.3" 480x272.
    const Panel panels[] = {{800, 480, 7.0}, {480, 320, 3.5}, {320, 480, 3.5}, {480, 272, 4.3}};
    lv_display_t* disp = lv_display_get_default();
    // The shared swatch-grid tokens every preset grid sizes from.
    const auto token = [](const char* name) {
        const char* v = lv_xml_get_const(nullptr, name);
        REQUIRE(v != nullptr);
        return std::atoi(v);
    };
    for (const Panel& p : panels) {
        CAPTURE(p.w, p.h);
        {
            ScopedResolution res(disp, p.w, p.h);
            theme_manager_refresh_layout_constants(disp);
            const int disc = token("swatch_grid_size");
            const int gap = token("swatch_grid_gap");
            const int hit = token("swatch_grid_gap_half");
            const double dpi = std::hypot(p.w, p.h) / p.inches;
            const double floor_px = 7.0 / 25.4 * dpi;
            CAPTURE(disc, gap, hit, dpi, floor_px);
            CHECK(disc + gap >= floor_px);
            // The reach tiles the gap exactly: adjacent targets meet, never overlap.
            CHECK(2 * hit == gap);
            // The six-column grids are exactly six swatches and five gaps wide.
            CHECK(token("swatch_grid_width") == 6 * disc + 5 * gap);
        }
    }
    theme_manager_refresh_layout_constants(disp);
}

namespace {
bool shown(lv_obj_t* obj) {
    return obj && !lv_obj_is_hidden(obj);
}
} // namespace

TEST_CASE("format_spool_price shows two decimals and blanks no price",
          "[ams_edit_overlay][more][price]") {
    CHECK(format_spool_price(19.5) == "19.50");
    CHECK(format_spool_price(19.995) == "20.00"); // the editor keeps 19.995 behind it
    CHECK(format_spool_price(0).empty());
    CHECK(format_spool_price(-1).empty());
}

TEST_CASE_METHOD(MockApiUiFixture,
                 "a Spoolman save commits the slot even if the editor closed first",
                 "[ams_edit_overlay][save][session]") {
    SpoolInfo& a = mock_spool(client, 7);
    a.filament_id = 3;
    a.vendor = "Bambu Lab";
    a.material = "ASA";
    a.color_hex = "8A949E";
    set_spoolman_available(true);

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    std::vector<AmsEditOverlay::EditResult> results;
    REQUIRE(
        overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api,
                              [&](const AmsEditOverlay::EditResult& r) { results.push_back(r); }));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    SlotInfo edited = access.working_info();
    edited.material = "PETG";
    access.set_working_info(edited);
    access.save_to_record();
    access.call_fire_completion(false); // a navbar tap closes it mid-save
    for (int i = 0; i < 4; ++i) {
        UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    bool committed = false;
    for (const auto& r : results) {
        if (r.saved && r.slot_info.material == "PETG") {
            committed = true;
        }
    }
    CHECK(committed);
    close_editor_overlay();
    set_spoolman_available(false);
}

TEST_CASE_METHOD(MockApiUiFixture, "Save keeps More edits whose spool record never loaded",
                 "[ams_edit_overlay][more][save]") {
    set_spoolman_available(true);

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    SlotInfo info = tracked_slot();
    info.spoolman_id = 98765; // Spoolman has no such record
    bool fired = false;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, &api,
                                  [&](const AmsEditOverlay::EditResult&) { fired = true; }));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    std::vector<std::string> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& msg, uint32_t) { toasts.push_back(msg); });
    access.set_detail_field("detail_field_comment", "keep me");
    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    helix::ui::set_test_toast_hook(nullptr);

    CHECK_FALSE(fired);                          // still open
    CHECK(access.detail_comment() == "keep me"); // edits kept
    CHECK(toasts.empty());                       // told in the editor, not a toast
    CHECK(access.save_state() == 2);
    CHECK(access.save_error().find("haven't loaded") != std::string::npos);
    access.set_detail_field("detail_field_comment", "");
    close_editor_overlay();
    set_spoolman_available(false);
}

TEST_CASE_METHOD(MockApiUiFixture, "a spool record landing after Reset to tag keeps the reset",
                 "[ams_edit_overlay][tag][relink]") {
    SpoolInfo& a = mock_spool(client, 7);
    a.vendor = "Bambu Lab";
    a.material = "ASA";
    a.color_hex = "8A949E";
    set_spoolman_available(true);

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api, nullptr));
    // The record is queued; the user resets to the tag before it lands.
    helix::ams::TagReading tag;
    tag.material = "PETG";
    tag.brand = "Polymaker";
    tag.color_rgb = 0x112233;
    access.set_tag(tag);
    access.call_handle_reset_to_tag();
    UpdateQueue::instance().drain();
    process_lvgl(10);

    CHECK(access.working_info().material == "PETG");
    CHECK(access.working_info().brand == "Polymaker");
    CHECK(access.working_info().color_rgb == 0x112233);
    CHECK(access.sel().family == "PETG");
    close_editor_overlay();
    set_spoolman_available(false);
}

TEST_CASE_METHOD(MockApiUiFixture,
                 "a More-field save commits the slot's other edits even if the editor closed first",
                 "[ams_edit_overlay][save][session]") {
    SpoolInfo& a = mock_spool(client, 7);
    a.filament_id = 3;
    a.vendor = "Bambu Lab";
    a.material = "ASA";
    a.color_hex = "8A949E";
    a.comment = "";
    set_spoolman_available(true);

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    std::vector<AmsEditOverlay::EditResult> results;
    REQUIRE(
        overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api,
                              [&](const AmsEditOverlay::EditResult& r) { results.push_back(r); }));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    access.call_apply_weight(321);                          // slot-side
    access.set_detail_field("detail_field_comment", "dry"); // spool record
    access.call_handle_save();
    access.call_fire_completion(false); // a navbar tap closes it while the PATCH runs
    for (int i = 0; i < 4; ++i) {
        UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    bool committed = false;
    for (const auto& r : results) {
        if (r.saved && r.slot_info.remaining_weight_g == 321) {
            committed = true;
        }
    }
    CHECK(committed);
    bool patched = false;
    for (const auto& upd : client.spoolman_mock().spool_updates) {
        patched = patched || upd.patch.dump().find("dry") != std::string::npos;
    }
    CHECK(patched);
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
    UpdateQueue::instance().drain();
    fixture.process_lvgl(10);
}

void settle(LVGLUITestFixture& fixture) {
    for (int i = 0; i < 4; ++i) {
        UpdateQueue::instance().drain();
        fixture.process_lvgl(20);
    }
}
} // namespace

TEST_CASE_METHOD(MockApiUiFixture,
                 "a slot with a save still running does not reopen until it lands",
                 "[ams_edit_overlay][save][session]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    std::vector<AmsEditOverlay::EditResult> results;
    open_linked_editor(*this, client, api,
                       [&](const AmsEditOverlay::EditResult& r) { results.push_back(r); });

    SlotInfo edited = access.working_info();
    edited.material = "PETG";
    access.set_working_info(edited);
    access.save_to_record();
    access.call_fire_completion(false); // closed mid-save

    std::vector<std::string> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& msg, uint32_t) { toasts.push_back(msg); });
    CHECK_FALSE(overlay.show_for_slot(test_screen(), 0, tracked_slot(), &api, nullptr));
    helix::ui::set_test_toast_hook(nullptr);
    REQUIRE(toasts.size() == 1);
    CHECK(toasts[0].find("Still saving") != std::string::npos);

    settle(*this);
    close_editor_overlay();
    REQUIRE_FALSE(results.empty());
    REQUIRE(results.back().saved);
    // Delivered: the slot reopens, on what the save committed.
    REQUIRE(overlay.show_for_slot(test_screen(), 0, results.back().slot_info, &api, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(access.working_info().material == "PETG");
    close_editor_overlay();
    set_spoolman_available(false);
}

TEST_CASE_METHOD(MockApiUiFixture, "a chained More PATCH that fails says so and still commits",
                 "[ams_edit_overlay][save][more]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    bool saved = false;
    open_linked_editor(*this, client, api,
                       [&](const AmsEditOverlay::EditResult& r) { saved = saved || r.saved; });

    SlotInfo edited = access.working_info();
    edited.material = "PETG";
    access.set_working_info(edited);
    access.set_detail_field("detail_field_comment", "lost");
    client.spoolman_mock().refuse_spool_patch_key = "comment";
    std::vector<std::string> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& msg, uint32_t) { toasts.push_back(msg); });
    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    lv_obj_t* dlg = ModalStack::instance().top_dialog();
    REQUIRE(dlg != nullptr);
    lv_obj_send_event(lv_obj_find_by_name(dlg, "btn_primary"), LV_EVENT_CLICKED, nullptr);
    settle(*this);
    helix::ui::set_test_toast_hook(nullptr);

    CHECK(saved);
    bool told = false;
    for (const auto& t : toasts) {
        told = told || t.find("notes didn't save") != std::string::npos;
    }
    CHECK(told);
    if (!saved) {
        close_editor_overlay();
    }
    set_spoolman_available(false);
}

TEST_CASE_METHOD(MockApiUiFixture,
                 "a save that fails after its More PATCH landed says what did save",
                 "[ams_edit_overlay][save][more]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    open_linked_editor(*this, client, api, nullptr);

    access.call_apply_weight(321);
    access.set_detail_field("detail_field_comment", "kept");
    client.spoolman_mock().refuse_spool_patch_key = "remaining_weight";
    std::vector<std::string> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& msg, uint32_t) { toasts.push_back(msg); });
    access.call_handle_save();
    settle(*this);
    helix::ui::set_test_toast_hook(nullptr);

    bool notes_patched = false;
    for (const auto& upd : client.spoolman_mock().spool_updates) {
        notes_patched = notes_patched || upd.patch.dump().find("kept") != std::string::npos;
    }
    REQUIRE(notes_patched);
    // Told in the editor that stays open, not in a toast.
    CHECK(toasts.empty());
    const std::string said = access.save_error();
    CHECK(said.find("saved the price, location, lot and notes") != std::string::npos);
    CHECK(said.find("Nothing changed on this printer") == std::string::npos);
    close_editor_overlay();
    set_spoolman_available(false);
}

TEST_CASE_METHOD(MockApiUiFixture,
                 "with Spoolman offline Save commits the slot and keeps the More edits",
                 "[ams_edit_overlay][save][more]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    // A linked printer whose Spoolman is unreachable: the record never loads.
    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 1);
    get_printer_state().capabilities_state().set_spoolman_available(false);
    UpdateQueue::instance().drain();
    std::vector<AmsEditOverlay::EditResult> results;
    SlotInfo info = tracked_slot();
    info.spoolman_id = 98765;
    REQUIRE(
        overlay.show_for_slot(test_screen(), 0, info, &api,
                              [&](const AmsEditOverlay::EditResult& r) { results.push_back(r); }));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    access.call_apply_weight(321);
    access.set_detail_field("detail_field_comment", "later");
    std::vector<std::string> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& msg, uint32_t) { toasts.push_back(msg); });
    access.call_handle_save();
    settle(*this);
    helix::ui::set_test_toast_hook(nullptr);

    REQUIRE(results.size() == 1);
    CHECK(results[0].saved);
    CHECK(results[0].slot_info.remaining_weight_g == 321);
    CHECK(access.view() == AmsEditOverlay::kViewEditor); // still open
    CHECK(access.detail_comment() == "later");
    CHECK(toasts.empty());
    CHECK(access.save_error().find("offline") != std::string::npos);
    access.set_detail_field("detail_field_comment", "");
    close_editor_overlay();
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
    UpdateQueue::instance().drain();
    fx.process_lvgl(10);
}

void set_material(AmsBackendMock& backend, int slot, const char* material) {
    SlotInfo info = backend.get_slot_info(slot);
    info.material = material;
    info.status = SlotStatus::AVAILABLE;
    REQUIRE(helix::test::apply_edit(backend, slot, info).success());
}

} // namespace

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "an Assigned Tool pick writes through the backend as soon as it is picked",
                 "[ams_edit_overlay][lane_settings]") {
    REQUIRE(helix::ui::lane_settings::show_tool_row(backend));
    std::vector<std::pair<ToastSeverity, std::string>> toasts;
    helix::ui::set_test_toast_hook([&](ToastSeverity sev, const std::string& msg, uint32_t) {
        toasts.emplace_back(sev, msg);
    });

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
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

    // A lone dropdown saves when it changes: the same backend call the slot menu makes,
    // and the shared-lane warning naming both tools by their labels.
    REQUIRE(access.pick_dropdown("tool_dropdown", "T0"));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(backend->get_tool_mapping()[0] == 2);
    CHECK_FALSE(access.is_dirty());
    CHECK(access.subject_text("ams_edit_lane_line").rfind("Assigned T0", 0) == 0);
    helix::ui::set_test_toast_hook(nullptr);
    REQUIRE(toasts.size() == 1);
    CHECK(toasts[0].first == ToastSeverity::WARNING);
    CHECK(toasts[0].second.find("T0") != std::string::npos);
    CHECK(toasts[0].second.find("T2") != std::string::npos);
    // Back changes nothing more; no slot edit is sent.
    access.call_handle_back();
    REQUIRE(access.page() == AmsEditOverlay::kPageSummary);
    CHECK(completions == 0);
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
    settle();
    // The pick is written at once and refused: the lane goes back.
    SECTION("only the lane changed") {
        CHECK(access.dropdown_selected("tool_dropdown") == before);
        CHECK_FALSE(access.dirty());
        CHECK(access.save_state() == AmsEditOverlayViewTestAccess::kSaveFailed);
        CHECK(access.save_error() == "The lane settings weren't changed.");
        CHECK_FALSE(fired);
    }
    close_editor_overlay();
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "the list names the lane holding each spool, never the lane's own",
                 "[ams_edit_overlay][picker][lane_truth]") {
    // A spool is in use when a lane links it; a tool holds no spool of its own.
    const auto link = [this](int slot, int spool_id) {
        SlotInfo info = backend->get_slot_info(slot);
        info.spoolman_id = spool_id;
        helix::test::apply_edit(*backend, slot, info);
    };
    link(2, 9001);
    link(0, 9002);

    std::vector<SpoolInfo> spools(2);
    spools[0].id = 9001;
    spools[0].material = "PLA";
    spools[1].id = 9002;
    spools[1].material = "PETG";

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    // The lane the row listing @p spool_id says holds it, "" for none. Use
    // stays on every row: it moves the spool.
    const auto held_in = [&access](lv_obj_t* list, int spool_id) {
        const std::vector<int> ids = access.listed_ids();
        for (size_t i = 0; i < ids.size(); ++i) {
            if (ids[i] == spool_id) {
                lv_obj_t* row = lv_obj_get_child(list, static_cast<int32_t>(i));
                CHECK_FALSE(
                    lv_obj_has_state(lv_obj_find_by_name(row, "row_use"), LV_STATE_DISABLED));
                const std::string detail =
                    lv_label_get_text(lv_obj_find_by_name(row, "row_detail"));
                const std::string marker = " · in ";
                const size_t at = detail.find(marker);
                return at == std::string::npos ? std::string() : detail.substr(at + marker.size());
            }
        }
        FAIL("no row for spool " << spool_id);
        return std::string();
    };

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
    UpdateQueue::instance().drain();
    process_lvgl(10);

    access.set_cached_spools(spools);
    access.call_render_spool_list("");
    UpdateQueue::instance().drain();
    process_lvgl(10);

    lv_obj_t* list = access.widget("picker_spool_list");
    REQUIRE(list != nullptr);
    CHECK(held_in(list, 9001) == (external ? "Gate 3" : ""));
    CHECK(held_in(list, 9002) == "Gate 1");

    close_editor_overlay();
}

// A box that owns its tool table (CFS, like the mock) feeds every lane through
// one extruder, yet ToolState takes a tool per entry of that table from the
// backend's topology; the picker still asks the lanes which spools are taken.
TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "the list on a one-extruder box names every other lane's spool, never its own",
                 "[ams_edit_overlay][picker][tool-state]") {
    auto& ts = ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(false);
    PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array({"extruder", "heater_bed"}));
    ts.init_tools(hw);

    const auto link = [this](int slot, int spool_id) {
        SlotInfo info = backend->get_slot_info(slot);
        info.spoolman_id = spool_id;
        helix::test::apply_edit(*backend, slot, info);
    };
    link(0, 9001);
    link(2, 9003);
    backend->force_slot_status(2, SlotStatus::LOADED);
    AmsStateTestAccess::backend_frame(AmsState::instance());
    UpdateQueue::instance().drain();
    REQUIRE(backend->get_slot_info(2).mapped_tool == 2);
    REQUIRE(ts.tool_count() == 4);

    std::vector<SpoolInfo> spools(2);
    spools[0].id = 9001;
    spools[0].material = "PLA";
    spools[1].id = 9003;
    spools[1].material = "PETG";

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    // The lane the row listing @p spool_id says holds it, "" for none. Use
    // stays on every row: it moves the spool.
    const auto held_in = [&access](lv_obj_t* list, int spool_id) {
        const std::vector<int> ids = access.listed_ids();
        for (size_t i = 0; i < ids.size(); ++i) {
            if (ids[i] == spool_id) {
                lv_obj_t* row = lv_obj_get_child(list, static_cast<int32_t>(i));
                CHECK_FALSE(
                    lv_obj_has_state(lv_obj_find_by_name(row, "row_use"), LV_STATE_DISABLED));
                const std::string detail =
                    lv_label_get_text(lv_obj_find_by_name(row, "row_detail"));
                const std::string marker = " · in ";
                const size_t at = detail.find(marker);
                return at == std::string::npos ? std::string() : detail.substr(at + marker.size());
            }
        }
        FAIL("no row for spool " << spool_id);
        return std::string();
    };

    int slot = 0;
    SECTION("the lane on the tool") {
        slot = 0;
    }
    SECTION("a loaded lane numbered past the tools") {
        slot = 2;
    }
    REQUIRE(overlay.show_for_slot(test_screen(), slot, backend->get_slot_info(slot), nullptr,
                                  nullptr, /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    access.set_cached_spools(spools);
    access.call_render_spool_list("");
    UpdateQueue::instance().drain();
    process_lvgl(10);

    lv_obj_t* list = access.widget("picker_spool_list");
    REQUIRE(list != nullptr);
    // Happy Hare counts its gates from 0.
    CHECK(held_in(list, 9001) == (slot != 0 ? "Gate 0" : ""));
    CHECK(held_in(list, 9003) == (slot != 2 ? "Gate 2" : ""));

    close_editor_overlay();
    ts.deinit_subjects();
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "a Runout Backup pick saves at once and the page says what a runout does",
                 "[ams_edit_overlay][lane_settings][endless_spool]") {
    set_material(*backend, 1, "PLA");
    set_material(*backend, 2, "PLA");
    set_material(*backend, 3, "ABS");
    REQUIRE(helix::ui::lane_settings::backup_of(*backend, 1) == -1);

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    show_editor_on_lane(*this, *backend, 1);
    access.open_page(AmsEditOverlay::kPageLane);

    REQUIRE(access.shown("backup_dropdown_row"));
    CHECK(access.dropdown_selected("backup_dropdown") == "None");
    CHECK(access.subject_text("ams_edit_runout_text") ==
          "When this spool runs out, the print pauses.");

    SECTION("a compatible lane is written at the pick") {
        AmsState::instance().init_subjects(true);
        lv_subject_t* endless = lv_xml_get_subject(nullptr, "ams_endless_state");
        REQUIRE(endless != nullptr);
        lv_subject_set_int(endless, static_cast<int>(printer::EndlessSpoolStatusKind::On));
        REQUIRE(access.pick_dropdown("backup_dropdown", "Gate 3"));
        UpdateQueue::instance().drain();
        CHECK(helix::ui::lane_settings::backup_of(*backend, 1) == 2);
        CHECK(access.subject_text("ams_edit_runout_text") ==
              "When this spool runs out, printing continues from Gate 3.");
        // Switching off at the printer leaves a backup that does nothing.
        lv_subject_set_int(endless, static_cast<int>(printer::EndlessSpoolStatusKind::Off));
        REQUIRE(access.pick_dropdown("backup_dropdown", "Gate 3"));
        CHECK(access.subject_text("ams_edit_runout_text") ==
              "When this spool runs out, the print pauses.");
        access.call_handle_back();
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

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "the lane rows stay hidden where the backend has no such capability",
                 "[ams_edit_overlay][lane_settings]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    SECTION("both supported: both rows") {
        show_editor_on_lane(*this, *backend, 1);
        access.open_page(AmsEditOverlay::kPageLane);
        CHECK(access.shown("tool_dropdown_row"));
        CHECK(access.shown("backup_dropdown_row"));
        CHECK_FALSE(lv_obj_has_state(access.widget("tool_dropdown"), LV_STATE_DISABLED));
        CHECK_FALSE(access.shown("tool_refusal"));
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
    SECTION("a mapping table the backend cannot write: no Assigned Tool") {
        backend->set_remap_strategy(AmsBackend::RemapStrategy::PrePrintSend);
        show_editor_on_lane(*this, *backend, 1);
        access.open_page(AmsEditOverlay::kPageLane);
        CHECK_FALSE(access.shown("tool_dropdown_row"));
        CHECK(access.shown("backup_dropdown_row"));
    }
    SECTION("a remap route that is not ready: no Assigned Tool") {
        backend->set_remap_ready(false);
        show_editor_on_lane(*this, *backend, 1);
        access.open_page(AmsEditOverlay::kPageLane);
        CHECK_FALSE(access.shown("tool_dropdown_row"));
    }
    SECTION("no Endless Spool: no backup row") {
        backend->set_endless_spool_supported(false);
        show_editor_on_lane(*this, *backend, 1);
        access.open_page(AmsEditOverlay::kPageLane);
        CHECK(access.shown("tool_dropdown_row"));
        CHECK_FALSE(access.shown("backup_dropdown_row"));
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
        UpdateQueue::instance().drain();
        process_lvgl(10);
        CHECK_FALSE(access.shown("lane_line"));
    }
    close_editor_overlay();
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "the Lane Settings page shows both rows and its sentence without a scroll",
                 "[ams_edit_overlay][lane_settings][layout]") {
    lv_display_t* disp = lv_display_get_default();
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    for (const auto& [w, h] :
         {std::pair<int32_t, int32_t>{800, 480}, {480, 320}, {480, 272}, {320, 480}}) {
        {
            ScopedResolution res(disp, w, h);
            theme_manager_refresh_layout_constants(disp);
            show_editor_on_lane(*this, *backend, 1);
            access.click("lane_line");
            REQUIRE(access.page() == AmsEditOverlay::kPageLane);
            lv_obj_t* content = access.widget("overlay_content");
            REQUIRE(content != nullptr);
            lv_obj_update_layout(content);
            lv_area_t box;
            lv_obj_get_coords(content, &box);
            CAPTURE(w, h);
            CHECK(lv_obj_get_scroll_right(content) <= 0);
            CHECK(lv_obj_get_scroll_bottom(content) <= 0);
            for (const char* name : {"tool_dropdown", "backup_dropdown", "runout_text"}) {
                INFO(name);
                REQUIRE(access.shown(name));
                lv_area_t a;
                lv_obj_get_coords(access.widget(name), &a);
                CHECK(a.x1 >= box.x1);
                CHECK(a.x2 <= box.x2);
                CHECK(a.y2 <= box.y2);
            }
            close_editor_overlay();
        }
        theme_manager_refresh_layout_constants(disp);
    }
}

// A spool that ran out has to come off the slot even while Spoolman is down,
// and a printer with no filament system has no lane menu to do it from.
TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "Clear takes a linked external spool off with Spoolman offline",
                 "[ams_edit_overlay][spool_edit][clear_spool]") {
    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 0);
    get_printer_state().capabilities_state().set_spoolman_available(false);
    AmsState::instance().init_subjects(true);
    AmsState::instance().set_backend(nullptr);
    UpdateQueue::instance().drain();

    SlotInfo linked = tracked_slot();
    linked.slot_index = -2;
    linked.global_index = -2;
    helix::AmsStateTestAccess::seed_external_spool(linked);
    REQUIRE(AmsState::instance().get_external_spool_info().has_value());

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    bool fired = false;
    AmsEditOverlay::EditResult captured;
    REQUIRE(overlay.show_for_slot(test_screen(), -2, linked, nullptr,
                                  [&](const AmsEditOverlay::EditResult& r) {
                                      fired = true;
                                      captured = r;
                                  }));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    access.call_enter_editor();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.view() == AmsEditOverlay::kViewEditor);
    CHECK(access.clear_visible() == 1);

    access.click("btn_clear_spool");
    UpdateQueue::instance().drain();
    process_lvgl(10);
    // It asks first; Spoolman is offline, so there is nothing to archive.
    REQUIRE_FALSE(ModalStack::instance().stack_empty());
    CHECK(helix::test::top_modal_text().find("Clear External Filament?") != std::string::npos);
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

TEST_CASE_METHOD(EditorFixture, "Clear is not offered for a slot with nothing on it",
                 "[ams_edit_overlay][spool_edit][clear_spool]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    SlotInfo empty;
    empty.slot_index = -2;
    empty.global_index = -2;
    REQUIRE(overlay.show_for_slot(test_screen(), -2, empty, nullptr,
                                  [](const AmsEditOverlay::EditResult&) {}));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    access.call_enter_editor();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(access.clear_visible() == 0);
    close_editor_overlay();
}

TEST_CASE_METHOD(MockApiUiFixture,
                 "a new spool close to an existing Spoolman filament asks before filing another",
                 "[ams_edit_overlay][spoolman][similar_filament]") {
    auto& spools = client.spoolman_mock().get_mock_spools();
    spools.clear();
    client.spoolman_mock().add_vendor(2, "eSUN");
    client.spoolman_mock().add_filament(73, 2, "ABS", "636363", "Grey ABS+HS");
    client.spoolman_mock().next_created_filament_id = 117;
    client.spoolman_mock().next_created_spool_id = 152;

    auto* spoolman_subj = lv_xml_get_subject(nullptr, "printer_has_spoolman");
    REQUIRE(spoolman_subj != nullptr);
    lv_subject_set_int(spoolman_subj, 1);
    get_printer_state().capabilities_state().set_spoolman_available(true);
    UpdateQueue::instance().drain();

    SlotInfo loaded = untracked_slot();
    loaded.brand = "eSUN";
    loaded.material = "ABS+";
    loaded.color_rgb = 0x4A4A4A;
    loaded.color_name = "Deep Gray";
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    std::optional<SlotInfo> committed;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, SlotInfo{}, &api,
                                  [&](const AmsEditOverlay::EditResult& r) {
                                      if (r.saved) {
                                          committed = r.slot_info;
                                      }
                                  }));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    // Not Listed? Add New Spool, described, then Save with Add to Spoolman ticked.
    access.click("btn_choose_spool");
    access.click("btn_add_new");
    REQUIRE(access.adding() == 1);
    access.set_working_info(loaded);
    access.call_handle_back();
    REQUIRE(access.page() == AmsEditOverlay::kPageSummary);
    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);

    REQUIRE_FALSE(ModalStack::instance().stack_empty());
    lv_obj_t* dlg = ModalStack::instance().top_dialog();
    REQUIRE(dlg != nullptr);
    // The offer names the record and the lane the save is for.
    const std::string asked = helix::test::subtree_text(dlg);
    CHECK(asked.find("\"Grey ABS+HS\"") != std::string::npos);
    CHECK(asked.find("lane 1") != std::string::npos);
    // Nothing is filed while the question is open.
    CHECK(client.spoolman_mock().created_filaments.empty());
    CHECK(client.spoolman_mock().created_spools.empty());

    const auto settle = [this] {
        UpdateQueue::instance().drain();
        process_lvgl(10);
        UpdateQueue::instance().drain();
    };
    struct Answer {
        const char* what;
        const char* button;
        int filament;
    };
    for (const Answer& answer : {Answer{"Use existing points the spool at it", "btn_primary", 73},
                                 Answer{"Add new files its own filament", "btn_secondary", 117}}) {
        DYNAMIC_SECTION(answer.what) {
            lv_obj_send_event(lv_obj_find_by_name(dlg, answer.button), LV_EVENT_CLICKED, nullptr);
            settle();
            REQUIRE(client.spoolman_mock().created_spools.size() == 1);
            CHECK(client.spoolman_mock().created_spools[0]["filament_id"] == answer.filament);
            CHECK(client.spoolman_mock().created_filaments.size() ==
                  (answer.filament == 73 ? 0u : 1u));
            // The lane takes the record it points at, not what was typed.
            REQUIRE(committed.has_value());
            CHECK((committed->spool_name == "Grey ABS+HS") == (answer.filament == 73));
        }
    }
    // A save the offer is holding blocks the slot's editor until it ends,
    // and the editor closing under the offer must not strand it.
    for (const bool editor_closed : {false, true}) {
        DYNAMIC_SECTION("a dismissal ends the slot's save, editor closed: " << editor_closed) {
            if (editor_closed) {
                NavigationManager::instance().go_back();
                settle();
                REQUIRE_FALSE(ModalStack::instance().stack_empty());
            }
            helix::test::dismiss_top_modal();
            settle();
            CHECK(client.spoolman_mock().created_spools.empty());
            CHECK(overlay.show_for_slot(test_screen(), 0, loaded, &api,
                                        [](const AmsEditOverlay::EditResult&) {}));
        }
    }

    if (!ModalStack::instance().stack_empty()) {
        Modal::hide(Modal::get_top());
    }
    close_editor_overlay();
    get_printer_state().capabilities_state().set_spoolman_available(false);
    UpdateQueue::instance().drain();
    process_lvgl(10);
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

struct SaveAckFixture : EditorFixture {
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
        UpdateQueue::instance().drain();
        process_lvgl(10);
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

TEST_CASE_METHOD(SaveAckFixture, "the spool editor stays open once the lane holds the save",
                 "[ams_edit_overlay][save_ack]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    client.defer_next("server.database.post_item");
    save_petg(access);

    // The write is out: the editor waits, saying so, with the edit pending.
    CHECK_FALSE(access.closed());
    CHECK(access.save_state() == 1);
    CHECK(backend->get_slot_info(1).material == "PETG");

    client.fire_deferred("server.database.post_item");
    settle();
    CHECK_FALSE(access.closed());
    CHECK(access.save_state() == 0);
    CHECK(backend->get_slot_info(1).material == "PETG");
    CHECK_FALSE(access.dirty());
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "the lane strip lists the lanes and moves the editor between them",
                 "[ams_edit_overlay][save_ack][lane_strip]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    save_petg(access);
    settle();
    const int lanes = backend->get_system_info().total_slots;
    REQUIRE(lanes > 1);
    CHECK(access.subject_int("ams_edit_lane_count") == lanes);
    CHECK(access.subject_int("ams_edit_lane_selected") == 1);
    CHECK(access.subject_text("ams_edit_lane_label_0") == "1");

    access.call_switch_lane(0);
    settle();
    CHECK(access.subject_int("ams_edit_lane_selected") == 0);
    CHECK_FALSE(access.closed());
    CHECK(access.working_info().slot_index == 0);
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture,
                 "switching lanes while a save is in flight still commits that save",
                 "[ams_edit_overlay][save_ack][lane_strip]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    client.defer_next("server.database.post_item");
    save_petg(access);
    REQUIRE(access.save_state() == 1);

    access.call_switch_lane(0);
    settle();
    client.fire_deferred("server.database.post_item");
    settle();
    CHECK(backend->get_slot_info(1).material == "PETG");
    CHECK(access.subject_int("ams_edit_lane_selected") == 0);
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "a color confirmed after a strip switch lands on the lane shown",
                 "[ams_edit_overlay][save_ack][lane_strip]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    // The editor as Home's Active Spool opens it: on the loaded lane, with the shared consumer.
    REQUIRE(get_ams_edit_overlay().show_for_slot(
        test_screen(), 1, backend->get_slot_info(1), &api,
        [](const AmsEditOverlay::EditResult& r) { AmsEditOverlay::commit_result_to_lane(r); }));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    settle();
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

    access.call_open_color_page();
    settle();
    auto& page = helix::ui::get_color_picker_page();
    REQUIRE(page.view().attached());
    page.view().pick_cell(31);
    page.confirm();
    settle();
    process_lvgl(400);
    settle();
    CHECK(backend->get_slot_info(0).color_rgb == picked);
    CHECK(backend->get_slot_info(1).color_rgb == lane1_before);
    close_editor_overlay();
}

TEST_CASE_METHOD(
    SaveAckFixture,
    "a change queued behind a save is delivered to its own lane after the editor closes",
    "[ams_edit_overlay][save_ack][lane_strip]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    const auto open_on = [&](int lane) {
        REQUIRE(get_ams_edit_overlay().show_for_slot(
            test_screen(), lane, backend->get_slot_info(lane), &api,
            [](const AmsEditOverlay::EditResult& r) { AmsEditOverlay::commit_result_to_lane(r); }));
        UpdateQueue::instance().drain();
        process_lvgl(10);
        settle();
    };
    const auto confirm_color = [&](int cell) {
        access.call_open_color_page();
        settle();
        auto& page = helix::ui::get_color_picker_page();
        REQUIRE(page.view().attached());
        page.view().pick_cell(cell);
        page.confirm();
        settle();
        process_lvgl(400);
    };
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
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    std::vector<std::string> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& msg, uint32_t) { toasts.push_back(msg); });
    REQUIRE(get_ams_edit_overlay().show_for_slot(
        test_screen(), 1, backend->get_slot_info(1), &api,
        [](const AmsEditOverlay::EditResult& r) { AmsEditOverlay::commit_result_to_lane(r); }));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    settle();
    client.defer_next("server.database.post_item");
    access.call_open_color_page();
    settle();
    auto& page = helix::ui::get_color_picker_page();
    page.view().pick_cell(31);
    page.confirm();
    settle();
    process_lvgl(400);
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
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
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
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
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
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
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
    settle();
    CHECK(backend->get_slot_info(1).color_rgb == picked);
    CHECK(backend->get_slot_info(1).remaining_weight_g == Catch::Approx(123.0f));
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture,
                 "Other on a lane with no material asks for the material instead of saving PLA",
                 "[ams_edit_overlay][save_ack][filament_panel]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    SlotInfo blank;
    blank.slot_index = 1;
    blank.status = SlotStatus::AVAILABLE; // a lane that holds something, undescribed
    const std::string before = backend->get_slot_info(1).material;
    REQUIRE(get_ams_edit_overlay().show_for_slot(
        test_screen(), 1, blank, &api,
        [](const AmsEditOverlay::EditResult& r) { AmsEditOverlay::commit_result_to_lane(r); }));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    settle();
    access.click("filament_tile");
    settle();
    REQUIRE(access.brand_panel_open());
    access.call_brand_chip(1);
    access.call_product_chip(static_cast<int>(access.panel_product_count())); // Other
    access.call_confirm_panel();
    settle();
    process_lvgl(400);
    CHECK(access.page() == AmsEditOverlay::kPageFilament);
    CHECK(backend->get_slot_info(1).material == before);
    CHECK_FALSE(access.closed());
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture,
                 "Back from the form Other opened drops the brand and the assumed material",
                 "[ams_edit_overlay][save_ack][filament_panel]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    SlotInfo blank;
    blank.slot_index = 0;
    blank.status = SlotStatus::AVAILABLE;
    REQUIRE(backend->get_slot_info(0).material.empty());
    REQUIRE(get_ams_edit_overlay().show_for_slot(
        test_screen(), 0, blank, &api,
        [](const AmsEditOverlay::EditResult& r) { AmsEditOverlay::commit_result_to_lane(r); }));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    settle();
    const std::string shown = access.subject_text("ams_edit_product_line");
    const auto before = access.sel();
    access.click("filament_tile");
    settle();
    access.call_brand_chip(1);
    access.call_product_chip(static_cast<int>(access.panel_product_count())); // Other
    access.call_confirm_panel();
    settle();
    process_lvgl(400);
    REQUIRE(access.page() == AmsEditOverlay::kPageFilament);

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
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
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
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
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
    access.call_open_color_page();
    settle();
    page.view().pick_cell(31);
    page.confirm();
    settle();
    process_lvgl(400);
    settle();
    CHECK_FALSE(backend->get_slot_info(1).translucent);
    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "a lane nobody described reads Not set, not Generic PLA",
                 "[ams_edit_overlay][lane_strip]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    SlotInfo empty;
    empty.slot_index = 0;
    REQUIRE(get_ams_edit_overlay().show_for_slot(test_screen(), 0, empty, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    access.call_update_ui();
    CHECK(access.subject_text("ams_edit_product_line") == "Not set");
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "the Filament panel saves its pick on Confirm and not before",
                 "[ams_edit_overlay][save_ack][filament_panel]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    save_petg(access);
    settle();
    REQUIRE(access.save_state() == 0);

    access.click("filament_tile");
    REQUIRE(access.brand_panel_open());
    REQUIRE_FALSE(access.panel_brands().empty());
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
    CHECK(backend->get_slot_info(1).brand == brands[other]);
    CHECK(access.save_state() == 0);
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "Back from the Filament panel drops its pick",
                 "[ams_edit_overlay][save_ack][filament_panel]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    save_petg(access);
    settle();
    access.click("filament_tile");
    REQUIRE(access.brand_panel_open());
    access.call_brand_chip(1);
    access.call_product_chip(0);
    NavigationManager::instance().go_back();
    settle();
    process_lvgl(400);
    CHECK_FALSE(access.brand_panel_open());
    CHECK(backend->get_slot_info(1).material == "PETG");
    CHECK(backend->get_slot_info(1).brand != access.panel_brands()[1]);
    CHECK_FALSE(access.dirty());
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "the Filament panel opens on the lane's brand and product",
                 "[ams_edit_overlay][save_ack][filament_panel]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    save_petg(access);
    settle();
    access.click("filament_tile");
    REQUIRE(access.brand_panel_open());
    // The lane's own brand leads the list and is marked.
    CHECK(access.panel_brands().front() ==
          "Generic"); // a lane with a material and no brand is Generic
    CHECK(access.brand_selected() == 0);
    NavigationManager::instance().go_back();
    settle();
    process_lvgl(400);
    close_editor_overlay();
}

TEST_CASE_METHOD(
    SaveAckFixture,
    "the Filament field names the brand and the material, with the bed beside the nozzle",
    "[ams_edit_overlay][save_ack][filament_panel]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    save_petg(access);
    settle();
    // A lane with a brand and PETG: the material completes the description, and the bed shows.
    CHECK(access.subject_text("ams_edit_product_line").find("PETG") != std::string::npos);
    // A nozzle range with no bed temperature of its own borrows the material's.
    SlotInfo shown = access.working_info();
    shown.nozzle_temp_min = 220;
    shown.nozzle_temp_max = 260;
    shown.bed_temp = 0;
    access.set_working_info(shown);
    access.call_update_ui();
    CHECK(access.subject_text("ams_edit_temp_text").find("Nozzle") != std::string::npos);
    CHECK(access.subject_text("ams_edit_temp_text").find("Bed") != std::string::npos);
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture,
                 "the Filament panel's product names lose the brand's whole-word prefix",
                 "[ams_edit_overlay][save_ack][filament_panel]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    save_petg(access);
    settle();
    access.click("filament_tile");
    REQUIRE(access.brand_panel_open());
    const auto& brands = access.panel_brands();
    int bambu = -1;
    for (size_t i = 0; i < brands.size(); ++i) {
        if (brands[i] == "Bambu Lab") {
            bambu = static_cast<int>(i);
        }
    }
    REQUIRE(bambu >= 0);
    access.call_brand_chip(bambu);
    REQUIRE(access.panel_product_count() > 1);
    for (size_t i = 0; i < access.panel_product_count(); ++i) {
        const std::string label =
            access.subject_text(("ams_edit_product_label_" + std::to_string(i)).c_str());
        INFO(label);
        CHECK_FALSE(label.empty());
        CHECK(label.rfind("Bambu ", 0) != 0);
    }
    NavigationManager::instance().go_back();
    settle();
    process_lvgl(400);
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "a confirmed weight saves at once and keeps the editor open",
                 "[ams_edit_overlay][save_ack][live_save]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    save_petg(access); // opens the editor
    settle();
    REQUIRE(access.save_state() == 0);

    access.confirm_weight(250);
    settle();
    CHECK_FALSE(access.closed());
    CHECK(access.save_state() == 0);
    CHECK(backend->get_slot_info(1).remaining_weight_g == Catch::Approx(250.0f));
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "the Remaining keypad opens on the weight the summary shows",
                 "[ams_edit_overlay][save_ack][keypad]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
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
        UpdateQueue::instance().drain();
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

TEST_CASE_METHOD(SaveAckFixture, "Back from the Remaining keypad saves nothing",
                 "[ams_edit_overlay][save_ack][live_save][keypad]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    save_petg(access);
    settle();
    const float before = backend->get_slot_info(1).remaining_weight_g;
    ui_keypad_init(lv_screen_active());
    access.call_handle_weight_tap();
    UpdateQueue::instance().drain();
    REQUIRE(ui_keypad_is_visible());
    ui_keypad_hide();
    UpdateQueue::instance().drain();
    process_lvgl(400);
    settle();
    CHECK(backend->get_slot_info(1).remaining_weight_g == Catch::Approx(before));
    CHECK_FALSE(access.dirty());
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture,
                 "a second confirm while a save is in flight is resent and keeps both edits",
                 "[ams_edit_overlay][save_ack][live_save]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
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

TEST_CASE_METHOD(SaveAckFixture, "the colors of a confirm that waited join the recents",
                 "[ams_edit_overlay][save_ack][color_picker]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    client.defer_next("server.database.post_item");
    save_petg(access);
    REQUIRE(access.save_state() == 1);
    access.call_open_color_page();
    settle();
    auto& page = helix::ui::get_color_picker_page();
    page.view().pick_cell(31);
    page.confirm();
    settle();
    process_lvgl(400);
    const uint32_t picked = helix::color_palette(helix::ColorPalette::Filament)[31];
    client.fire_deferred("server.database.post_item");
    settle();
    settle();
    CHECK(backend->get_slot_info(1).color_rgb == picked);
    const auto recents = helix::ColorRecents::list(helix::ColorRecents::Kind::Filament);
    CHECK(std::find(recents.begin(), recents.end(), picked) == recents.begin());
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "a Filament panel confirm during a save keeps the waiting line",
                 "[ams_edit_overlay][save_ack][filament_panel]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    client.defer_next("server.database.post_item");
    save_petg(access);
    REQUIRE(access.save_state() == 1);
    access.click("filament_tile");
    settle();
    REQUIRE(access.brand_panel_open());
    access.call_brand_chip(0);
    access.call_product_chip(0);
    access.call_confirm_panel();
    settle();
    CHECK(access.save_state() == 1);
    client.fire_deferred("server.database.post_item");
    settle();
    settle();
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "a refusal raised over the summary is toasted, one on it is not",
                 "[ams_edit_overlay][save_ack]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    std::vector<std::string> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& msg, uint32_t) { toasts.push_back(msg); });
    save_petg(access);
    settle();
    access.show_save_problem("A spool needs a material.");
    CHECK(toasts.empty()); // the summary's own line says it
    access.call_open_color_page();
    settle();
    access.show_save_problem("A spool needs a material.");
    CHECK(toasts.size() == 1);
    helix::ui::set_test_toast_hook(nullptr);
    NavigationManager::instance().go_back();
    settle();
    process_lvgl(400);
    close_editor_overlay();
}

TEST_CASE("rebase_edits puts only the fields the later confirm changed over the settled slot",
          "[ams_edit_overlay][live_save]") {
    SlotInfo base;
    base.material = "PLA";
    base.brand = "eSUN";
    base.color_rgb = 0x112233;
    base.remaining_weight_g = 800;
    SlotInfo edited = base;
    edited.remaining_weight_g = 500;
    edited.color_rgb = 0x445566;
    SlotInfo settled = base;
    settled.material = "PETG"; // what the first save wrote
    settled.spoolman_id = 9;   // a link the first save made

    const SlotInfo merged = helix::ui::spool_change::rebase_edits(base, edited, settled);
    CHECK(merged.remaining_weight_g == 500);
    CHECK(merged.color_rgb == 0x445566);
    CHECK(merged.material == "PETG");
    CHECK(merged.spoolman_id == 9);
    CHECK(merged.brand == "eSUN");
}

TEST_CASE_METHOD(SaveAckFixture, "a save queued behind a load says which load it waits for",
                 "[ams_edit_overlay][save_ack]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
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

TEST_CASE_METHOD(SaveAckFixture, "a save with the filament system idle just says it is saving",
                 "[ams_edit_overlay][save_ack]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    client.defer_next("server.database.post_item");
    save_petg(access);

    REQUIRE(access.save_state() == 1);
    CHECK_FALSE(access.save_wait_text().empty());

    client.fire_deferred("server.database.post_item");
    settle();
    CHECK(access.save_state() == 0);
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "a save in flight or failed moves nothing on the summary page",
                 "[ams_edit_overlay][save_ack][layout]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    client.defer_next("server.database.post_item");
    save_petg(access);
    REQUIRE(access.save_state() == 1);
    process_lvgl(10);

    lv_obj_t* page = access.widget("summary_page");
    lv_obj_t* card = access.widget("filament_tile");
    lv_obj_t* save = access.widget("summary_actions");
    REQUIRE((page && card && save));
    lv_obj_update_layout(page);
    // The card heads the page, and the action row ends on the screen.
    const auto card_top = [&] { return lv_obj_get_y(card); };
    const auto save_bottom = [&] {
        lv_area_t a;
        lv_obj_get_coords(save, &a);
        return a.y2;
    };
    const int screen_h = lv_display_get_vertical_resolution(lv_obj_get_display(save));
    const int idle_top = card_top();
    const int idle_save_bottom = save_bottom();
    CHECK(idle_save_bottom < screen_h);
    CHECK(access.shown("save_waiting"));

    client.fire_deferred_error("server.database.post_item",
                               MoonrakerError::unknown("database is read-only"));
    settle();
    REQUIRE(access.save_state() == 2);
    lv_obj_update_layout(page);
    CHECK(card_top() == idle_top);
    CHECK(save_bottom() == idle_save_bottom);
    // The failure reads beside Save, inside the action row.
    lv_obj_t* error = access.widget("save_error");
    REQUIRE(error != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(error));
    lv_area_t e, row;
    lv_obj_get_coords(error, &e);
    lv_obj_get_coords(access.widget("summary_actions"), &row);
    CHECK(e.y1 >= row.y1);
    CHECK(e.y2 <= row.y2);
}

TEST_CASE_METHOD(SaveAckFixture, "a save whose write fails keeps the editor open and says why",
                 "[ams_edit_overlay][save_ack]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    client.defer_next("server.database.post_item");
    save_petg(access);
    REQUIRE(access.save_state() == 1);
    client.fire_deferred_error("server.database.post_item",
                               MoonrakerError::unknown("database is read-only"));
    settle();

    CHECK_FALSE(access.closed());
    CHECK(access.save_state() == 2);
    CHECK(access.save_error() == "Not saved: database is read-only.");
    // The form keeps the user's values; the lane shows what Moonraker holds.
    CHECK(access.working_info().material == "PETG");
    CHECK(backend->get_slot_info(1).material == "PLA");
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "a save refused before it is written keeps the editor open",
                 "[ams_edit_overlay][save_ack]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    client.fail_next("server.database.post_item", MoonrakerError::unknown("disk full"));
    save_petg(access);
    settle();
    CHECK_FALSE(access.closed());
    CHECK(access.save_state() == 2);
    CHECK(access.save_error() == "Not saved: disk full.");
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "an edit that only clears still reports a failed write",
                 "[ams_edit_overlay][save_ack]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    auto& overlay = get_ams_edit_overlay();
    REQUIRE(overlay.show_for_slot(
        test_screen(), 1, backend->get_slot_info(1), &api, [](const AmsEditOverlay::EditResult& r) {
            if (!r.saved || r.slot_index < 0) {
                return;
            }
            const SlotInfo original =
                AmsState::instance().get_backend()->get_slot_info(r.slot_index);
            (void)AmsState::instance().commit_slot_edit(r.slot_index, original, r.slot_info);
        }));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    SlotInfo cleared = backend->get_slot_info(1);
    REQUIRE(cleared.material == "PLA");
    cleared.material.clear();
    access.set_working_info(cleared);
    client.defer_next("server.database.post_item");
    access.call_handle_save();
    UpdateQueue::instance().drain();
    REQUIRE(access.save_state() == 1);

    client.fire_deferred_error("server.database.post_item",
                               MoonrakerError::unknown("database is read-only"));
    settle();
    CHECK_FALSE(access.closed());
    CHECK(access.save_state() == 2);
    CHECK(access.save_error() == "Not saved: database is read-only.");
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "a meter flush between Save and its echo still settles the save",
                 "[ams_edit_overlay][save_ack][review]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    auto& overlay = get_ams_edit_overlay();
    REQUIRE(overlay.show_for_slot(
        test_screen(), 1, backend->get_slot_info(1), &api, [](const AmsEditOverlay::EditResult& r) {
            if (!r.saved || r.slot_index < 0) {
                return;
            }
            const SlotInfo original =
                AmsState::instance().get_backend()->get_slot_info(r.slot_index);
            (void)AmsState::instance().commit_slot_edit(r.slot_index, original, r.slot_info);
        }));
    UpdateQueue::instance().drain();
    process_lvgl(10);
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

TEST_CASE_METHOD(SaveAckFixture, "a commit result nobody took is not reported by a later save",
                 "[ams_edit_overlay][save_ack][review]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    // A refusal from an earlier commit on the same slot, never taken.
    helix::AmsStateTestAccess::leave_slot_edit_result(
        AmsState::instance(), 1, AmsError(AmsResult::NOT_CONNECTED, "stale", "stale refusal"));
    auto& overlay = get_ams_edit_overlay();
    // A completion that commits nothing (the external spool's, for one).
    REQUIRE(overlay.show_for_slot(test_screen(), 1, backend->get_slot_info(1), &api,
                                  [](const AmsEditOverlay::EditResult&) {}));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    SlotInfo edited = backend->get_slot_info(1);
    edited.material = "PETG";
    access.set_working_info(edited);
    access.call_handle_save();
    settle();
    CHECK(access.save_error().find("stale") == std::string::npos);
    CHECK(access.save_state() == 0);
    close_editor_overlay();
}

TEST_CASE("a save that is not confirmed names the reason, or a generic one",
          "[ams_edit_overlay][save_ack]") {
    CHECK(helix::ui::not_saved_message(helix::ams::PendingOutcome::Failed, "lane busy") ==
          "Not saved: lane busy.");
    CHECK(helix::ui::not_saved_message(helix::ams::PendingOutcome::TimedOut, "") ==
          "Not saved: the printer did not confirm it. Try again.");
    CHECK(helix::ui::not_saved_message(helix::ams::PendingOutcome::Failed, "") ==
          "Not saved: the printer refused it.");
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

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "the material dropdown offers only what the firmware accepts",
                 "[ams_edit_overlay][dropdown][firmware_materials]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    auto open = [&](std::unique_ptr<AmsBackend> owned, const std::string& material) {
        AmsState::instance().set_backend(std::move(owned));
        SlotInfo info = untracked_slot();
        info.material = material;
        REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
        UpdateQueue::instance().drain();
        process_lvgl(10);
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
TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "the Filament panel lists only the products the firmware accepts",
                 "[ams_edit_overlay][filament_panel][firmware_materials]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    AmsState::instance().set_backend(std::make_unique<FirmwareListMock>(4));
    SlotInfo info = untracked_slot();
    info.material = "PETG";
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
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

TEST_CASE_METHOD(EditorFixture, "a new spool is assigned at the weight the summary shows",
                 "[ams_edit_overlay][spool-assign]") {
    set_spoolman_available(false);
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    AssignCapture done;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, SlotInfo{}, nullptr, done.callback()));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.mode() == AmsEditOverlay::kModeAssign);
    REQUIRE(access.pick_dropdown("dropdown_material", "PETG"));

    float want_remaining = 0;
    float want_total = 0;
    SECTION("untouched: a full 1 kg spool") {
        want_remaining = want_total = 1000;
    }
    SECTION("the keypad: what is left of a 1 kg spool") {
        access.call_apply_weight(400);
        CHECK(access.subject_text("ams_edit_remaining_text") == "400 g");
        want_remaining = 400;
        want_total = 1000;
    }
    access.call_assign_local();
    UpdateQueue::instance().drain();
    process_lvgl(10);

    REQUIRE(done.fired);
    CHECK(done.result.saved);
    CHECK(done.result.slot_info.material == "PETG");
    CHECK(done.result.slot_info.remaining_weight_g == want_remaining);
    CHECK(done.result.slot_info.total_weight_g == want_total);
}

TEST_CASE_METHOD(EditorFixture, "a common spool tile fills the form",
                 "[ams_edit_overlay][spool-assign]") {
    set_spoolman_available(false);
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, SlotInfo{}, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    // Offered only while adding a spool.
    access.open_page(AmsEditOverlay::kPageFilament);
    CHECK_FALSE(access.shown("common_spools"));
    access.click("btn_choose_spool");
    access.click("btn_add_new");
    process_lvgl(10);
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

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "without Spoolman an assigned filament is listed for the next empty lane",
                 "[ams_edit_overlay][spool-assign]") {
    set_spoolman_available(false);
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    const auto commit = [this](const AmsEditOverlay::EditResult& r) { commit_like_consumer(r); };

    // A pick-a-spool session on lane 1: nothing in the history yet.
    REQUIRE(overlay.show_for_slot(test_screen(), 0, backend->get_slot_info(0), &api, commit,
                                  /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.mode() == AmsEditOverlay::kModeAssign);
    REQUIRE(access.listed_ids().empty());
    REQUIRE(access.pick_dropdown("dropdown_material", "ASA"));
    access.call_apply_color(0x7F7F7F);
    access.call_assign_local();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    UpdateQueue::instance().drain();
    REQUIRE(backend->get_slot_info(0).material == "ASA");

    // The next session lists it, read back from the printer's database.
    AssignCapture done;
    REQUIRE(overlay.show_for_slot(test_screen(), 1, backend->get_slot_info(1), &api,
                                  done.callback(), /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    UpdateQueue::instance().drain();
    lv_obj_t* list = access.widget("picker_spool_list");
    REQUIRE(list != nullptr);
    REQUIRE(lv_obj_get_child_count(list) == 1);
    lv_obj_t* row = lv_obj_get_child(list, 0);
    CHECK(std::string(lv_label_get_text(lv_obj_find_by_name(row, "row_name"))) == "ASA");

    // Use describes the lane with it, linked to nothing.
    lv_obj_send_event(lv_obj_find_by_name(row, "row_use"), LV_EVENT_CLICKED, nullptr);
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(done.fired);
    CHECK(done.result.slot_info.material == "ASA");
    CHECK(done.result.slot_info.color_rgb == 0x7F7F7F);
    CHECK(done.result.slot_info.spoolman_id == 0);
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "an assign closes with a toast whose Undo puts the lane back",
                 "[ams_edit_overlay][spool-assign]") {
    set_spoolman_available(false);
    std::vector<std::string> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity, const std::string& msg, uint32_t) { toasts.push_back(msg); });

    const SlotInfo before = backend->get_slot_info(0);
    REQUIRE(before.spoolman_id != 22);
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(
        test_screen(), 0, before, nullptr,
        [&](const AmsEditOverlay::EditResult& r) { commit_like_consumer(r); },
        /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    access.set_cached_spools(two_spools());
    access.use_spool(22);
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(backend->get_slot_info(0).spoolman_id == 22);

    REQUIRE_FALSE(toasts.empty());
    CHECK(toasts.back().find("eSUN PETG") != std::string::npos);
    REQUIRE(helix::ui::fire_last_toast_action());
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(backend->get_slot_info(0).spoolman_id == before.spoolman_id);
    CHECK(backend->get_slot_info(0).material == before.material);
    helix::ui::set_test_toast_hook(nullptr);
}

TEST_CASE_METHOD(EditorFixture,
                 "a color pick on an empty lane describes a spool of the shown material",
                 "[ams_edit_overlay][spool-assign]") {
    set_spoolman_available(false);
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    AssignCapture done;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, SlotInfo{}, nullptr, done.callback(),
                                  /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.dropdown_selected("dropdown_material") == "PLA");

    // The list runs newest-used first whatever the form says.
    SpoolInfo pla_white;
    pla_white.id = 1;
    pla_white.material = "PLA";
    pla_white.color_hex = "FFFFFF";
    SpoolInfo tpu_clear;
    tpu_clear.id = 2;
    tpu_clear.material = "TPU";
    tpu_clear.color_hex = "F0F0F0";
    access.set_cached_spools({pla_white, tpu_clear});
    access.call_apply_color(0xFFFFFF);
    access.call_render_spool_list("");
    CHECK(access.listed_ids() == std::vector<int>{1, 2});

    // A spool going in with only a color picked is the material the dropdown shows.
    access.call_assign_local();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(done.fired);
    CHECK(done.result.slot_info.material == "PLA");
    CHECK(done.result.slot_info.color_rgb == 0xFFFFFF);
}

TEST_CASE_METHOD(EditorFixture,
                 "assigning a new spool to a lane linked to a registry spool unlinks it",
                 "[ams_edit_overlay][spool-assign][local_spools]") {
    set_spoolman_available(false);
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    AssignCapture done;
    SlotInfo linked;
    linked.material = "ASA";
    linked.color_rgb = 0x336699;
    helix::set_spool_link(linked, helix::LinkedSpool::local(7));
    REQUIRE(overlay.show_for_slot(test_screen(), 0, linked, nullptr, done.callback(),
                                  /*open_on_picker=*/false));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CAPTURE(access.mode());

    access.call_assign_local();
    UpdateQueue::instance().drain();
    process_lvgl(10);

    REQUIRE(done.fired);
    CHECK(done.result.slot_info.material == "ASA");
    CHECK(done.result.slot_info.local_spool_id == 0);
    CHECK(done.result.slot_info.spoolman_id == 0);
}

TEST_CASE_METHOD(EditorFixture,
                 "a lane linked to a registry spool keeps the material its spool states",
                 "[ams_edit_overlay][spool-assign][local_spools]") {
    set_spoolman_available(false);
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    AssignCapture done;
    SlotInfo linked;
    linked.color_rgb = 0x336699;
    helix::set_spool_link(linked, helix::LinkedSpool::local(7));
    REQUIRE(linked.material.empty());
    REQUIRE(overlay.show_for_slot(test_screen(), 0, linked, nullptr, done.callback(),
                                  /*open_on_picker=*/false));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    access.call_assign_local();
    UpdateQueue::instance().drain();
    process_lvgl(10);

    REQUIRE(done.fired);
    // The form's default type (PLA) is not written over a linked lane's own material.
    CHECK(done.result.slot_info.material.empty());
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "every editor page fits 800x480, 480x320 and 480x272 without a page scroll",
                 "[ams_edit_overlay][spool-assign][layout]") {
    lv_display_t* disp = lv_display_get_default();
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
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
            const auto page_scroll = [&access, records] {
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
    UpdateQueue::instance().drain();
    fx.process_lvgl(10);
    access.set_cached_spools(two_spools());
    access.use_spool(spool_id);
    UpdateQueue::instance().drain();
    fx.process_lvgl(10);
    REQUIRE(fx.backend->get_slot_info(slot).spoolman_id == spool_id);
}
} // namespace

TEST_CASE_METHOD(OverlayConsumerCommitFixture, "Undo on an older toast puts back its own lane",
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
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(backend->get_slot_info(0).spoolman_id == lane0.spoolman_id);
    CHECK(backend->get_slot_info(1).spoolman_id == 22);
    helix::ui::set_test_toast_hook(nullptr);
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture, "Undo leaves a lane that changed since the save",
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
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(backend->get_slot_info(0).spoolman_id == 22);
    CHECK(backend->get_slot_info(0).color_rgb == 0x123456);
    REQUIRE_FALSE(toasts.empty());
    CHECK(toasts.back().find("Not undone") != std::string::npos);
    helix::ui::set_test_toast_hook(nullptr);
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture, "Assign Spool's Use writes the staged Assigned Tool",
                 "[ams_edit_overlay][spool-assign][lane_settings]") {
    set_spoolman_available(false);
    REQUIRE(helix::ui::lane_settings::show_tool_row(backend));
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(
        test_screen(), 2, backend->get_slot_info(2), nullptr,
        [this](const AmsEditOverlay::EditResult& r) { commit_like_consumer(r); },
        /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.mode() == AmsEditOverlay::kModeAssign);
    REQUIRE(helix::ui::lane_settings::assigned_tool(*backend, 2) == 2);
    REQUIRE(access.pick_dropdown("tool_dropdown", "T0"));

    access.set_cached_spools(two_spools());
    access.use_spool(22);
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(backend->get_slot_info(2).spoolman_id == 22);
    CHECK(backend->get_tool_mapping()[0] == 2);
}

TEST_CASE_METHOD(EditorFixture, "a cover that drops Assign Spool's list load re-runs it",
                 "[ams_edit_overlay][spool-assign][session]") {
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);
    mock_spool(client, 7).material = "PLA";
    set_spoolman_available(true);
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    REQUIRE(overlay.show_for_slot(test_screen(), 0, SlotInfo{}, &api, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    // A load in flight (Different Spool, a retry) covered by the Partial
    // keypad before it answers: the answer dies with the cover.
    access.call_populate_picker();
    overlay.on_deactivate(DeactivateReason::NavigateAway);
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.picker_state() == 0);

    overlay.on_activate();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    UpdateQueue::instance().drain();
    CHECK(access.picker_state() == 2);
    CHECK_FALSE(access.listed_ids().empty());
    close_editor_overlay();
    set_spoolman_available(false);
}

TEST_CASE_METHOD(EditorFixture, "a form tap that changes nothing the list reads keeps its rows",
                 "[ams_edit_overlay][spool-assign]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, SlotInfo{}, nullptr, nullptr,
                                  /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    access.set_cached_spools(two_spools());
    access.call_render_spool_list("");
    lv_obj_t* list = access.widget("picker_spool_list");
    REQUIRE(lv_obj_get_child_count(list) == 2);
    lv_obj_t* first = lv_obj_get_child(list, 0);

    // The list reads the search and the spools, never the form.
    access.call_apply_weight(400);
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(lv_obj_get_child(list, 0) == first);
    access.call_apply_color(0x1A1A2E);
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(lv_obj_get_child(list, 0) == first);
    CHECK(access.listed_ids() == std::vector<int>{11, 22});
    close_editor_overlay();
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "two assigns saved back to back both reach the lane history",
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
        UpdateQueue::instance().drain();
        process_lvgl(10);
    }
    std::vector<helix::lane_spool_history::Entry> stored;
    bool loaded = false;
    helix::lane_spool_history::load(api, [&](std::vector<helix::lane_spool_history::Entry> e) {
        stored = std::move(e);
        loaded = true;
    });
    for (int i = 0; i < 4 && !loaded; ++i) {
        UpdateQueue::instance().drain();
        process_lvgl(10);
    }
    REQUIRE(loaded);
    REQUIRE(stored.size() == 2);
    CHECK(stored[0].material == "PETG");
    CHECK(stored[1].material == "PLA");
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "Undo after a printer switch leaves the new printer alone",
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
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(other_backend->get_slot_info(0).spoolman_id == held.spoolman_id);
    REQUIRE_FALSE(toasts.empty());
    CHECK(toasts.back().find("printer changed") != std::string::npos);
    helix::ui::set_test_toast_hook(nullptr);
}

TEST_CASE_METHOD(EditorFixture, "Undo on an External Filament toast puts the external spool back",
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

    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(
        test_screen(), -2, AmsState::instance().get_external_spool_info().value_or(before), &api,
        [](const AmsEditOverlay::EditResult& r) {
            if (r.saved) {
                AmsState::instance().commit_external_spool_edit(r.slot_info);
            }
        },
        /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    access.set_cached_spools(two_spools());
    access.use_spool(22);
    for (int i = 0; i < 3; ++i) {
        UpdateQueue::instance().drain();
        process_lvgl(10);
    }
    REQUIRE(stored_id() == 22);

    REQUIRE(helix::ui::fire_last_toast_action());
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(stored_id() == before.spoolman_id);
    helix::ui::set_test_toast_hook(nullptr);
    AmsState::instance().set_moonraker_api(nullptr);
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "Undo checks the lane against what it settled on, not the form",
                 "[ams_edit_overlay][spool-assign][undo]") {
    set_spoolman_available(false);
    helix::ui::set_test_toast_hook([](ToastSeverity, const std::string&, uint32_t) {});
    const SlotInfo before = backend->get_slot_info(0);
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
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
    UpdateQueue::instance().drain();
    process_lvgl(10);
    access.set_cached_spools(two_spools());
    access.use_spool(22);
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(backend->get_slot_info(0).material == "PETG-HF");

    REQUIRE(helix::ui::fire_last_toast_action());
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(backend->get_slot_info(0).spoolman_id == before.spoolman_id);
    CHECK(backend->get_slot_info(0).material == before.material);
    helix::ui::set_test_toast_hook(nullptr);
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "a spool another lane takes while the list shows says so on the next tap",
                 "[ams_edit_overlay][spool-assign]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, SlotInfo{}, nullptr, nullptr,
                                  /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    access.set_cached_spools(two_spools());
    access.call_render_spool_list("");
    lv_obj_t* list = access.widget("picker_spool_list");
    REQUIRE(unusable_spool_ids(list, access.listed_ids()).empty());

    SlotInfo lane3 = backend->get_slot_info(3);
    lane3.spoolman_id = 22;
    REQUIRE(helix::test::apply_edit(*backend, 3, lane3).success());
    access.call_apply_color(0x1A1A2E);
    UpdateQueue::instance().drain();
    process_lvgl(10);
    // Use stays: it moves the spool here.
    CHECK(unusable_spool_ids(list, access.listed_ids()).empty());
    const std::vector<int> ids = access.listed_ids();
    const auto row22 = std::find(ids.begin(), ids.end(), 22) - ids.begin();
    lv_obj_t* detail =
        lv_obj_find_by_name(lv_obj_get_child(list, static_cast<int32_t>(row22)), "row_detail");
    CHECK(std::string(lv_label_get_text(detail)).find("in Gate 4") != std::string::npos);
    close_editor_overlay();
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "every change of the backend set moves its generation",
                 "[ams_edit_overlay][spool-assign][undo]") {
    auto& ams = AmsState::instance();
    const uint64_t start = ams.backend_generation();
    ams.clear_backends();
    const uint64_t cleared = ams.backend_generation();
    CHECK(cleared != start);
    auto replacement = std::make_unique<AmsBackendMock>(4);
    backend = replacement.get();
    ams.set_backend(std::move(replacement));
    CHECK(ams.backend_generation() != cleared);
    const uint64_t set = ams.backend_generation();
    ams.add_backend(std::make_unique<AmsBackendMock>(2));
    CHECK(ams.backend_generation() != set);
    UpdateQueue::instance().drain();
}

namespace {
int subject_value(const char* name) {
    lv_subject_t* subj = lv_xml_get_subject(nullptr, name);
    REQUIRE(subj != nullptr);
    return lv_subject_get_int(subj);
}
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "the color page edits the draft live; Back keeps it, the slot waits for Save",
                 "[ams_edit_overlay][color_view][color_picker]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);

    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    const uint32_t before = access.working_info().color_rgb;

    access.call_open_color_page();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    auto& page = helix::ui::get_color_picker_page();
    REQUIRE(page.view().attached());
    CHECK(page.view().color() == before);

    const uint32_t picked = helix::color_palette(helix::ColorPalette::Filament)[31];
    page.view().pick_cell(31);
    CHECK(access.details_color() == picked);
    CHECK(access.details_color_set());
    CHECK(access.working_info().color_rgb == before); // slot untouched until Save
    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "ams_edit_color_name"))) ==
          helix::get_color_name_from_hex(picked));

    // Back drops the pick.
    NavigationManager::instance().go_back();
    UpdateQueue::instance().drain();
    process_lvgl(400);
    CHECK_FALSE(page.view().attached());
    CHECK(access.details_color() == before);
    CHECK(access.view() == AmsEditOverlay::kViewEditor);

    close_editor_overlay();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "the color page's header Grid | Sliders switch reaches its picker",
                 "[ams_edit_overlay][color_picker]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    access.call_open_color_page();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    auto& page = helix::ui::get_color_picker_page();
    REQUIRE(page.view().attached());
    // The switch sits in the page's header, outside the picker's own tree.
    lv_obj_t* header = lv_obj_find_by_name(page.get_root(), "overlay_header");
    REQUIRE(header != nullptr);
    lv_obj_t* sliders = lv_obj_find_by_name(header, "cp_tab_sliders");
    REQUIRE(sliders != nullptr);
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "color_picker_tab")) == 0);
    lv_obj_send_event(sliders, LV_EVENT_CLICKED, nullptr);
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "color_picker_tab")) == 1);
    NavigationManager::instance().go_back();
    UpdateQueue::instance().drain();
    process_lvgl(400);
    close_editor_overlay();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "the color page opens on the slot's black, not the gray sentinel",
                 "[ams_edit_overlay][color][1608][color_picker]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    auto& page = helix::ui::get_color_picker_page();

    SlotInfo black = untracked_slot();
    black.color_rgb = 0x000000;
    black.color_name = "Black";
    REQUIRE(overlay.show_for_slot(test_screen(), 0, black, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    access.call_open_color_page();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(page.view().color() == 0x000000);
    NavigationManager::instance().go_back();
    UpdateQueue::instance().drain();
    process_lvgl(400);
    close_editor_overlay();

    // A sentinel slot keeps its grey starting point: the picker needs some
    // seed, and the sentinel grey is what the slot's own summary already shows.
    SlotInfo sentinel = untracked_slot();
    sentinel.color_rgb = kAmsDefaultSlotColor;
    sentinel.color_name.clear();
    REQUIRE(overlay.show_for_slot(test_screen(), 0, sentinel, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    access.call_open_color_page();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(page.view().color() == 0x808080);
    NavigationManager::instance().go_back();
    UpdateQueue::instance().drain();
    process_lvgl(400);
    close_editor_overlay();
}

TEST_CASE_METHOD(LVGLUITestFixture, "a recent color chip changes the draft, not the saved slot",
                 "[ams_edit_overlay][color][color_picker]") {
    auto& data = helix::ConfigTestAccess::data(*helix::Config::get_instance());
    if (data.is_object()) {
        data.erase("color_recents");
    }
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    SlotInfo info = untracked_slot();
    info.color_rgb = 0xFFFFFF; // in the seed, so the row leaves it out
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    const auto& row = access.color_row();
    REQUIRE(row.size() >= 2);
    CHECK(std::find(row.begin(), row.end(), 0xFFFFFFu) == row.end());
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "ams_edit_recent_count")) ==
          static_cast<int>(row.size()));
    const uint32_t second = row[1];

    // The chip, through its XML callback.
    const std::vector<lv_obj_t*> swatches = access.row_swatches();
    REQUIRE(swatches.size() == row.size());
    lv_obj_send_event(swatches[1], LV_EVENT_CLICKED, nullptr);
    process_lvgl(5);
    CHECK(access.details_color() == second);
    CHECK(access.details_color_set());
    CHECK(access.working_info().color_rgb == 0xFFFFFF);
    // Picking from the row is browsing: recents stay as they were.
    CHECK(helix::ColorRecents::list(helix::ColorRecents::Kind::Filament) ==
          helix::ColorRecents::seed(helix::ColorRecents::Kind::Filament));
    // The row now leaves the new current color out and offers white again.
    CHECK(std::find(access.color_row().begin(), access.color_row().end(), second) ==
          access.color_row().end());
    close_editor_overlay();
}

TEST_CASE_METHOD(LVGLUITestFixture, "the color row's targets sit inside it, apart",
                 "[ams_edit_overlay][touch][color][color_picker]") {
    lv_display_t* disp = lv_display_get_default();
    for (const auto& [w, h] : {std::pair{480, 272}, std::pair{800, 480}}) {
        CAPTURE(w, h);
        {
            ScopedResolution res(disp, w, h);
            theme_manager_refresh_layout_constants(disp);
            const int32_t touch_min = theme_manager_get_spacing("touch_target_min");
            REQUIRE(touch_min > 0);
            auto& overlay = get_ams_edit_overlay();
            AmsEditOverlayViewTestAccess access(overlay);
            REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr));
            UpdateQueue::instance().drain();
            process_lvgl(10);
            access.open_page(AmsEditOverlay::kPageFilament);
            process_lvgl(10);
            lv_obj_t* row = access.widget("color_row");
            REQUIRE(row != nullptr);
            REQUIRE(access.shown("color_row"));
            lv_obj_update_layout(row);
            lv_area_t box;
            lv_obj_get_coords(row, &box);
            // As many recents as the column has room for, at least one.
            CHECK(access.color_row().size() >= 1);
            // Every shown tap target in the row, the dots and recents inside
            // their containers included.
            std::vector<lv_obj_t*> targets;
            std::vector<lv_obj_t*> walk{row};
            while (!walk.empty()) {
                lv_obj_t* o = walk.front();
                walk.erase(walk.begin());
                for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
                    lv_obj_t* child = lv_obj_get_child(o, static_cast<int32_t>(i));
                    if (lv_obj_is_hidden(child)) {
                        continue;
                    }
                    if (lv_obj_is_clickable(child)) {
                        targets.push_back(child);
                    } else {
                        walk.push_back(child);
                    }
                }
            }
            CHECK(targets.size() == access.color_row().size() + 2);
            // In reading order: line by line, left to right.
            std::sort(targets.begin(), targets.end(), [](lv_obj_t* a, lv_obj_t* b) {
                lv_area_t ha;
                lv_area_t hb;
                lv_obj_get_click_area(a, &ha);
                lv_obj_get_click_area(b, &hb);
                return ha.y1 != hb.y1 ? ha.y1 < hb.y1 : ha.x1 < hb.x1;
            });
            lv_area_t prev{};
            for (size_t i = 0; i < targets.size(); ++i) {
                REQUIRE(targets[i] != nullptr);
                lv_area_t hit;
                lv_obj_get_click_area(targets[i], &hit);
                INFO("target " << i);
                CHECK(area_within(hit, box));
                // Each swatch and its hit reach make a finger-sized target.
                CHECK(lv_area_get_width(&hit) >= touch_min);
                CHECK(lv_area_get_height(&hit) >= touch_min);
                // Neighbors on one line never share a pixel; a new line starts below.
                if (i > 0) {
                    CHECK((hit.y1 == prev.y1 ? prev.x2 < hit.x1 : prev.y2 <= hit.y1 + 1));
                }
                prev = hit;
            }
            // The rainbow tile ends the last line.
            CHECK(targets.back() == access.widget("btn_all_colors"));
            // The swatches fill the page, or the row's most lines: another
            // line would not fit under them.
            lv_obj_t* page = access.widget("filament_page");
            lv_area_t page_box;
            lv_obj_get_content_coords(page, &page_box);
            lv_obj_t* last = row;
            for (uint32_t i = 0; i < lv_obj_get_child_count(page); ++i) {
                lv_obj_t* child = lv_obj_get_child(page, static_cast<int32_t>(i));
                if (!lv_obj_is_hidden(child)) {
                    last = child;
                }
            }
            lv_area_t last_box;
            lv_obj_get_coords(last, &last_box);
            // Nothing reaches past the page's bottom: it never scrolls.
            CHECK(last_box.y2 <= page_box.y2);
            CHECK(lv_obj_get_scroll_bottom(page) <= 0);
            const int line = lv_obj_get_width(access.widget("btn_all_colors")) +
                             lv_obj_get_style_pad_row(row, LV_PART_MAIN);
            const int cap = std::atoi(lv_xml_get_const(
                lv_xml_component_get_scope("ams_edit_overlay"), "ams_edit_swatch_cap"));
            // Or the row already holds every color it has to offer: the
            // recents and the palette, less the one the spool has.
            std::vector<uint32_t> offered =
                helix::ColorRecents::list(helix::ColorRecents::Kind::Filament);
            for (uint32_t c : helix::color_palette(helix::ColorPalette::Filament)) {
                if (std::find(offered.begin(), offered.end(), c) == offered.end()) {
                    offered.push_back(c);
                }
            }
            const int all = static_cast<int>(offered.size()) - 1;
            const int shown = static_cast<int>(access.color_row().size());
            const bool row_full =
                lv_obj_get_height(row) + line > lv_obj_get_style_max_height(row, LV_PART_MAIN);
            CHECK((page_box.y2 - last_box.y2 < line || row_full || shown == cap || shown >= all));
            close_editor_overlay();
        }
        theme_manager_refresh_layout_constants(disp);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a portrait page shows the color row's lines of its landscape twin, no more",
                 "[ams_edit_overlay][touch][color][color_picker]") {
    lv_display_t* disp = lv_display_get_default();
    // The swatch lines the Filament page shows at a size, and how many more
    // the page has room for under them.
    auto lines_at = [&](int w, int h, int* spare_lines) {
        ScopedResolution res(disp, w, h);
        theme_manager_refresh_layout_constants(disp);
        auto& overlay = get_ams_edit_overlay();
        AmsEditOverlayViewTestAccess access(overlay);
        REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr));
        UpdateQueue::instance().drain();
        process_lvgl(10);
        access.open_page(AmsEditOverlay::kPageFilament);
        process_lvgl(10);
        lv_obj_t* row = access.widget("color_row");
        REQUIRE(row != nullptr);
        lv_obj_update_layout(row);
        std::set<int32_t> tops;
        for (lv_obj_t* swatch : access.row_swatches()) {
            if (!lv_obj_is_hidden(swatch)) {
                lv_area_t a;
                lv_obj_get_coords(swatch, &a);
                tops.insert(a.y1);
            }
        }
        lv_area_t page_box;
        lv_obj_get_content_coords(access.widget("filament_page"), &page_box);
        lv_area_t row_box;
        lv_obj_get_coords(row, &row_box);
        const int line = lv_obj_get_height(access.widget("btn_all_colors")) +
                         lv_obj_get_style_pad_row(row, LV_PART_MAIN);
        *spare_lines = (page_box.y2 - row_box.y2) / line;
        close_editor_overlay();
        return static_cast<int>(tops.size());
    };
    for (const auto& [landscape, portrait] :
         {std::pair{std::pair{800, 480}, std::pair{480, 800}},
          std::pair{std::pair{1024, 600}, std::pair{600, 1024}}}) {
        CAPTURE(landscape.first, landscape.second);
        int spare_lines = 0;
        const int wide = lines_at(landscape.first, landscape.second, &spare_lines);
        const int tall = lines_at(portrait.first, portrait.second, &spare_lines);
        REQUIRE(wide >= 2);
        CHECK(tall == wide);
        // The tall page has room for more lines; the cap is what holds it.
        CHECK(spare_lines >= 2);
    }
    theme_manager_refresh_layout_constants(disp);
}

TEST_CASE("color_row_recents leaves the current color out and fits the room",
          "[ams_edit_overlay][color][color_picker]") {
    const std::vector<uint32_t> recents = {0x111111, 0x222222, 0x333333, 0x444444};
    CHECK(AmsEditOverlay::color_row_recents(recents, 0x222222, 2) ==
          std::vector<uint32_t>{0x111111, 0x333333});
    CHECK(AmsEditOverlay::color_row_recents(recents, 0xABCDEF, 3) ==
          std::vector<uint32_t>{0x111111, 0x222222, 0x333333});
    CHECK(AmsEditOverlay::color_row_recents(recents, 0x111111, 6).size() == 3);

    SlotInfo unset;
    CHECK_FALSE(AmsEditOverlay::slot_has_colour(unset)); // the grey default
    SlotInfo bare_black;
    bare_black.color_rgb = 0x000000;
    CHECK_FALSE(AmsEditOverlay::slot_has_colour(bare_black));
    bare_black.material = "PLA";
    CHECK(AmsEditOverlay::slot_has_colour(bare_black)); // black PLA is a colour
}

TEST_CASE_METHOD(LVGLUITestFixture, "an unset slot's color line names no color",
                 "[ams_edit_overlay][color][color_picker]") {
    auto& overlay = get_ams_edit_overlay();
    SlotInfo info = untracked_slot();
    info.material.clear();
    info.color_name.clear();
    info.color_rgb = kAmsDefaultSlotColor;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, info, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    // No word stands in for a color nobody picked.
    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "ams_edit_color_name")))
              .empty());

    close_editor_overlay();
}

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
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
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

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "multi-color: add up to four, remove back to one, save colors and mode",
                 "[ams_edit_overlay][color_picker][multi_color]") {
    auto& data = helix::ConfigTestAccess::data(*helix::Config::get_instance());
    if (data.is_object()) {
        data.erase("color_recents");
    }
    SlotInfo start = untracked_slot();
    start.color_rgb = 0xD4AF37;
    REQUIRE(helix::test::apply_edit(*backend, 0, start).success());
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(
        test_screen(), 0, start, nullptr,
        [&](const AmsEditOverlay::EditResult& r) { commit_like_consumer(r); }));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(subject_value("ams_edit_multi_capable") == 1);
    REQUIRE(subject_value("ams_edit_color_mode") == AmsEditOverlay::kColorModeSingle);
    access.open_page(AmsEditOverlay::kPageFilament);

    auto back_from_page = [&] {
        UpdateQueue::instance().drain();
        process_lvgl(10);
        NavigationManager::instance().go_back();
        UpdateQueue::instance().drain();
        process_lvgl(400);
    };
    auto dots_bottom = [&] {
        lv_obj_t* dots = access.widget("color_dots");
        return lv_obj_get_y(dots) + lv_obj_get_height(dots);
    };
    for (int n = 2; n <= 4; ++n) {
        access.call_add_color();
        back_from_page();
        CHECK(access.draft_colors().size() == static_cast<size_t>(n));
        if (n == 2) {
            // The recents and All colors follow the spool's dots in one row,
            // wrapping under them only when the row is full.
            lv_obj_update_layout(access.widget("color_row"));
            lv_obj_t* dots = access.widget("color_dots");
            const std::vector<lv_obj_t*> swatches = access.row_swatches();
            REQUIRE_FALSE(swatches.empty());
            for (lv_obj_t* w : {swatches.front(), access.widget("btn_all_colors")}) {
                REQUIRE(w != nullptr);
                CHECK((lv_obj_get_y(w) >= dots_bottom() ||
                       lv_obj_get_x(w) >= lv_obj_get_x(dots) + lv_obj_get_width(dots)));
            }
        }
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
    // Gradient blends along the bar; Coaxial shows bands.
    CHECK_FALSE(lv_obj_is_hidden(access.widget("color_preview_bar")));
    CHECK(lv_obj_is_hidden(access.widget("color_preview_bands")));
    access.call_add_color(); // a fifth is refused
    CHECK(access.draft_colors().size() == 4);
    CHECK(access.draft_colors().front() == 0xD4AF37);

    // Tapping another dot selects it; a page pick then edits that one.
    access.call_seg_tap(2);
    CHECK(subject_value("ams_edit_seg_selected") == 2);
    access.call_apply_color(0x00FF00);
    CHECK(access.draft_colors()[2] == 0x00FF00);
    access.call_color_mode(AmsEditOverlay::kColorModeCoaxial);
    process_lvgl(5);
    CHECK(lv_obj_is_hidden(access.widget("color_preview_bar")));
    CHECK_FALSE(lv_obj_is_hidden(access.widget("color_preview_bands")));

    // Save writes the list and the mode; the slot's color is the first.
    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    const SlotInfo saved = backend->get_slot_info(0);
    CHECK(saved.color_rgb == 0xD4AF37);
    CHECK(AmsEditOverlay::split_color_list(saved.multi_color_hexes) == access.draft_colors());
    CHECK(saved.color_mode == "coaxial");
    close_editor_overlay();

    // Removing down to one color makes the spool single-color again.
    REQUIRE(overlay.show_for_slot(
        test_screen(), 0, saved, nullptr,
        [&](const AmsEditOverlay::EditResult& r) { commit_like_consumer(r); }));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(access.draft_colors().size() == 4);
    for (int i = 0; i < 3; ++i) {
        access.call_seg_hold(1);
    }
    CHECK(access.draft_colors() == std::vector<uint32_t>{0xD4AF37});
    CHECK(subject_value("ams_edit_color_mode") == AmsEditOverlay::kColorModeSingle);
    CHECK(summary_colors() == 0); // one color: no bar
    // One color: the swatches start on its dot's line.
    lv_obj_update_layout(access.widget("color_row"));
    REQUIRE_FALSE(access.row_swatches().empty());
    CHECK(lv_obj_get_y(access.row_swatches().front()) < dots_bottom());
    access.call_seg_hold(0); // the last color stays
    CHECK(access.draft_colors() == std::vector<uint32_t>{0xD4AF37});
    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(backend->get_slot_info(0).multi_color_hexes.empty());
    CHECK(backend->get_slot_info(0).color_mode.empty());
    close_editor_overlay();
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "multi-color: a list that starts with the no-color marker keeps its colors",
                 "[ams_edit_overlay][multi_color]") {
    SlotInfo start = untracked_slot();
    start.color_rgb = 0x808080;
    start.multi_color_hexes = "#808080,#FF0000";
    start.color_mode = "gradient";
    REQUIRE(helix::test::apply_edit(*backend, 0, start).success());
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(
        test_screen(), 0, start, nullptr,
        [&](const AmsEditOverlay::EditResult& r) { commit_like_consumer(r); }));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    access.call_color_mode(AmsEditOverlay::kColorModeCoaxial);
    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    const SlotInfo saved = backend->get_slot_info(0);
    CHECK(saved.color_rgb == 0x7F7F7F);
    CHECK(AmsEditOverlay::split_color_list(saved.multi_color_hexes) ==
          std::vector<uint32_t>{0x7F7F7F, 0xFF0000});
    CHECK(saved.color_mode == "coaxial");
    close_editor_overlay();
}

TEST_CASE_METHOD(OverlayConsumerCommitFixture,
                 "multi-color: a spool with more colors than dots keeps the rest",
                 "[ams_edit_overlay][multi_color]") {
    SlotInfo start = untracked_slot();
    start.color_rgb = 0x111111;
    start.multi_color_hexes = "#111111,#222222,#333333,#444444,#555555,#666666";
    start.color_mode = "gradient";
    REQUIRE(helix::test::apply_edit(*backend, 0, start).success());
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(
        test_screen(), 0, start, nullptr,
        [&](const AmsEditOverlay::EditResult& r) { commit_like_consumer(r); }));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(subject_value("ams_edit_seg_count") == 4);
    access.call_seg_tap(1);
    access.call_apply_color(0x00FF00);
    access.call_seg_hold(3);
    access.call_handle_save();
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(AmsEditOverlay::split_color_list(backend->get_slot_info(0).multi_color_hexes) ==
          std::vector<uint32_t>{0x111111, 0x00FF00, 0x333333, 0x555555, 0x666666});
    close_editor_overlay();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a lane that cannot store colors shows a multi-color spool read-only; a pick "
                 "replaces it",
                 "[ams_edit_overlay][color_picker][multi_color]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    SlotInfo start = untracked_slot();
    start.color_rgb = 0xD4AF37;
    start.multi_color_hexes = "#D4AF37,#C0C0C0";
    start.color_mode = "gradient";
    REQUIRE(overlay.show_for_slot(test_screen(), 0, start, nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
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

TEST_CASE_METHOD(OverlayConsumerCommitFixture, "closing the color page saves the pick",
                 "[ams_edit_overlay][color_picker]") {
    SlotInfo start = untracked_slot();
    REQUIRE(helix::test::apply_edit(*backend, 0, start).success());
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    auto open = [&] {
        REQUIRE(overlay.show_for_slot(
            test_screen(), 0, backend->get_slot_info(0), nullptr,
            [&](const AmsEditOverlay::EditResult& r) { commit_like_consumer(r); }));
        UpdateQueue::instance().drain();
        process_lvgl(10);
    };
    auto pick_on_page = [&](int cell) {
        lv_obj_send_event(access.widget("btn_all_colors"), LV_EVENT_CLICKED, nullptr);
        UpdateQueue::instance().drain();
        process_lvgl(10);
        ColorPickerView* page = ColorPickerView::active();
        REQUIRE(page != nullptr);
        page->pick_cell(cell);
        helix::ui::get_color_picker_page().confirm();
        UpdateQueue::instance().drain();
        process_lvgl(400);
        return helix::color_palette(helix::ColorPalette::Filament)[static_cast<size_t>(cell)];
    };

    open();
    const uint32_t picked = pick_on_page(12);
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(backend->get_slot_info(0).color_rgb == picked);
    close_editor_overlay();
}

TEST_CASE_METHOD(SaveAckFixture, "the color page saves nothing on Back and saves once on Confirm",
                 "[ams_edit_overlay][color_picker][save_ack]") {
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    save_petg(access);
    settle();
    const uint32_t before = backend->get_slot_info(1).color_rgb;
    const uint32_t picked = helix::color_palette(helix::ColorPalette::Filament)[31];
    REQUIRE(picked != before);

    access.call_open_color_page();
    settle();
    auto& page = helix::ui::get_color_picker_page();
    REQUIRE(page.view().attached());
    page.view().pick_cell(31);
    NavigationManager::instance().go_back();
    settle();
    process_lvgl(400);
    settle();
    CHECK(backend->get_slot_info(1).color_rgb == before);
    CHECK_FALSE(access.dirty());

    access.call_open_color_page();
    settle();
    REQUIRE(page.view().attached());
    page.view().pick_cell(31);
    page.confirm();
    settle();
    process_lvgl(400);
    settle();
    CHECK(backend->get_slot_info(1).color_rgb == picked);
    close_editor_overlay();
}

TEST_CASE_METHOD(LVGLUITestFixture, "a lane that cannot store colors offers no \"+\"",
                 "[ams_edit_overlay][color_picker][multi_color]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(overlay.show_for_slot(test_screen(), 0, untracked_slot(), nullptr, nullptr));
    UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(subject_value("ams_edit_multi_capable") == 0);
    access.call_add_color();
    CHECK(access.draft_colors().size() == 1);
    close_editor_overlay();
}

TEST_CASE_METHOD(EditorFixture, "a translucent spool draws translucent in the editor",
                 "[ams_edit_overlay][picker][translucent]") {
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    SlotInfo lane = untracked_slot();
    lane.translucent = true;
    REQUIRE(overlay.show_for_slot(test_screen(), 0, lane, nullptr, nullptr,
                                  /*open_on_picker=*/true));
    UpdateQueue::instance().drain();
    process_lvgl(10);

    access.set_working_info(lane);
    access.call_update_ui();
    UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "ams_edit_translucent")) == 1);

    auto spools = two_spools();
    spools[0].color_hex = "E8E8FF80";
    spools[1].color_hex = "2266AA";
    access.set_cached_spools(spools);
    access.call_render_spool_list("");
    UpdateQueue::instance().drain();
    process_lvgl(10);
    lv_obj_t* list = access.widget("picker_spool_list");
    REQUIRE(list != nullptr);
    REQUIRE(lv_obj_get_child_count(list) == 2);
    const std::vector<int> ids = access.listed_ids();
    for (uint32_t i = 0; i < 2; ++i) {
        lv_obj_t* canvas = lv_obj_find_by_name(lv_obj_get_child(list, i), "row_spool");
        REQUIRE(canvas != nullptr);
        REQUIRE(helix::ui::spool_canvas_data(canvas) != nullptr);
        CHECK(helix::ui::spool_canvas_data(canvas)->translucent == (ids[i] == spools[0].id));
    }
    close_editor_overlay();
}

// The header bar carries a global green-check Save for an unsaved Z offset.
// On the lane editor it sits where the edit's own confirm would, and a tap on
// it saves the Z offset and restarts Klipper (prestonbrown/helixscreen#2234).
TEST_CASE_METHOD(EditorFixture, "the lane editor's header never offers the Z-offset Save",
                 "[ams_edit_overlay][zoffset][filament][2234]") {
    helix::zoffset::deinit_save_available_subject();
    helix::zoffset::init_save_available_subject(true);
    lv_subject_t* available = helix::zoffset::get_save_available_subject();
    REQUIRE(available != nullptr);
    lv_subject_set_int(available, 1);

    // Any other overlay shows it: the binding is live.
    auto* plain = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "overlay_panel", nullptr));
    REQUIRE(plain != nullptr);
    lv_obj_t* plain_save = lv_obj_find_by_name(plain, "header_save_z_offset");
    REQUIRE(plain_save != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(plain_save));
    lv_obj_delete(plain);

    show_overlay_for_mock_untracked_slot(*this);
    lv_obj_t* root = get_ams_edit_overlay().get_root();
    REQUIRE(root != nullptr);
    lv_obj_t* save = lv_obj_find_by_name(root, "header_save_z_offset");
    REQUIRE(save != nullptr);
    CHECK(lv_obj_is_hidden(save));
    // A later change to the offset does not bring it back.
    lv_subject_set_int(available, 0);
    lv_subject_set_int(available, 1);
    CHECK(lv_obj_is_hidden(save));

    close_editor_overlay();
    helix::zoffset::deinit_save_available_subject();
}

// Every filament workflow screen that hosts a header bar opts out of the
// Z-offset Save, so the next one added cannot quietly bring it back. The
// filament screens by name, plus the shared screens a filament flow opens
// through their own classes: the color picker (the lane editor's color) and
// the temperature graph (the Filament panel's temperatures).
TEST_CASE("filament workflow headers leave the Z-offset Save out",
          "[ams_edit_overlay][zoffset][filament][2234]") {
    namespace fs = std::filesystem;
    const char* prefixes[] = {"ams_", "spool", "cold_pull", "cfs_"};
    const std::set<std::string> reached = {"color_picker_page.xml", "temp_graph_overlay.xml"};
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
