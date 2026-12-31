// SPDX-License-Identifier: GPL-3.0-or-later
//
// Confirmed changes from the spool editor, end to end: each is saved to the spool and lane
// the user saw, or says by lane name that it was not, also once the editor has closed.

#include "ui_color_picker_page.h"

#include "../test_helpers/ams_edit_overlay_view_access.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/spoolman_panel_test_access.h"
#include "../test_helpers/toast_log.h"
#include "ams_error.h"
#include "app_globals.h"
#include "lane_spool_history.h"
#include "moonraker_client_mock_spoolman.h"

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr const char* kProxy = "server.spoolman.proxy";

/// A mock filament system whose lane writes can be refused.
struct RefusableBackend : AmsBackendMock {
    using AmsBackendMock::AmsBackendMock;
    bool refuse = false;
    int held_lane = -1; ///< takes a write and answers it at answer_held()
    SlotInfo held;
    void answer_held() {
        AmsBackendMock::apply_user_edit(std::exchange(held_lane, -1), held);
    }
    int writes = 0;
    AmsError apply_user_edit(int slot_index, const SlotInfo& info) override {
        ++writes;
        if (slot_index == held_lane) {
            held = info;
            return AmsErrorHelper::success();
        }
        return refuse ? AmsError(AmsResult::WRONG_STATE, "refused", "refused", "", slot_index)
                      : AmsBackendMock::apply_user_edit(slot_index, info);
    }
};

/// Lane 0 on Spoolman spool 7, spool 9 on the shelf, both known to Spoolman.
struct LinkedLaneEditor : OverlayConsumerCommitFixture {
    AmsEditOverlay& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access{overlay};
    RefusableBackend* lanes = nullptr;
    helix::test::ToastLog toasts;

    LinkedLaneEditor() {
        auto owned = std::make_unique<RefusableBackend>(4);
        lanes = owned.get();
        backend = lanes;
        AmsState::instance().set_backend(std::move(owned));
        for (const int id : {7, 9}) {
            auto& spools = client.spoolman_mock().get_mock_spools();
            spools.erase(std::remove_if(spools.begin(), spools.end(),
                                        [id](const SpoolInfo& s) { return s.id == id; }),
                         spools.end());
            SpoolInfo spool;
            spool.id = id;
            spool.filament_id = 3;
            spool.vendor = "Bambu Lab";
            spool.material = "ASA";
            spool.color_hex = "8A949E";
            spool.initial_weight_g = 1000.0;
            spool.remaining_weight_g = 850.0;
            spool.location = "Shelf A";
            spools.push_back(spool);
        }
        set_spoolman_available(true);
        SpoolmanManager::instance().set_api(&api);
        set_moonraker_api(&api); // My Spools reads through it
        put_in_lane(0, 7, 850.0f);
    }
    ~LinkedLaneEditor() override {
        ModalStack::instance().clear();
        if (lv_obj_t* root = overlay.get_root();
            root && NavigationManager::instance().is_panel_in_stack(root)) {
            close_editor_overlay();
        }
        set_spoolman_available(false);
        set_moonraker_api(nullptr);
    }

    void put_in_lane(int slot, int spool_id, float grams) {
        SlotInfo lane = backend->get_slot_info(slot);
        lane.spoolman_id = spool_id;
        lane.brand = "Bambu Lab";
        lane.material = "ASA";
        lane.color_rgb = 0x8A949E;
        lane.total_weight_g = 1000.0f;
        lane.remaining_weight_g = grams;
        lane.status = SlotStatus::AVAILABLE;
        REQUIRE(helix::test::apply_edit(*backend, slot, lane).success());
        AmsState::instance().bump_slots_version();
        settle();
    }
    void settle() {
        for (int i = 0; i < 4; ++i) {
            UpdateQueue::instance().drain();
            process_lvgl(10);
        }
    }
    void open(int slot) {
        REQUIRE(overlay.show_for_slot(test_screen(), slot, backend->get_slot_info(slot), &api));
        settle();
        toasts.shown.clear();
    }
    /// Leave the way a navbar tap does.
    void leave() {
        close_editor_overlay();
        settle();
    }

    [[nodiscard]] int toasts_naming(const std::string& lane) const {
        return static_cast<int>(
            std::count_if(toasts.shown.begin(), toasts.shown.end(),
                          [&](const auto& t) { return t.message.rfind(lane, 0) == 0; }));
    }
};

} // namespace

TEST_CASE_METHOD(LinkedLaneEditor, "a save that ends after the editor closed names what failed",
                 "[ams_edit_overlay][save][live_save]") {
    enum class End { Lands, SpoolmanFails, LaneRefuses };
    struct Row {
        const char* name;
        bool back; ///< left with Back, else by the navbar
        End end;
        float lane_grams; ///< -1: not this row's concern
        int toasts;
    };
    const auto row = GENERATE(values<Row>({
        {"Back, lands", true, End::Lands, 500.0f, 1},
        {"Back, fails", true, End::SpoolmanFails, 850.0f, 1},
        {"the lane refuses", false, End::LaneRefuses, -1.0f, 1},
    }));
    CAPTURE(row.name);
    open(0);
    client.defer_next(kProxy);
    access.confirm_weight(500.0f);
    settle();
    if (row.back) {
        access.call_handle_back();
        settle();
        lv_obj_t* root = overlay.get_root();
        CHECK_FALSE((root && NavigationManager::instance().is_panel_in_stack(root)));
    } else {
        leave();
    }

    lanes->refuse = row.end == End::LaneRefuses;
    if (row.end == End::SpoolmanFails) {
        client.fire_deferred_error(kProxy, MoonrakerError::unknown("unreachable"));
    } else {
        client.fire_deferred(kProxy);
    }
    settle();
    if (row.lane_grams >= 0) {
        CHECK(backend->get_slot_info(0).remaining_weight_g == Catch::Approx(row.lane_grams));
    }
    CHECK(toasts_naming("Gate 1: ") == row.toasts);
    CHECK(toasts.shown.size() == static_cast<size_t>(row.toasts));
}

TEST_CASE_METHOD(LinkedLaneEditor,
                 "a spool swapped under the editor clears the old spool's details",
                 "[ams_edit_overlay][live_save]") {
    open(0);
    client.defer_next(kProxy); // the new spool's record is still on its way
    put_in_lane(0, 9, 850.0f);
    CHECK(access.working_info().spoolman_id == 9);
    CHECK(access.field_text("detail_field_location").empty());

    access.confirm_weight(650.0f);
    settle();
    CHECK(access.save_state() != AmsEditOverlayViewTestAccess::kSaveFailed);
    client.fire_deferred(kProxy);
    settle();
    CHECK(backend->get_slot_info(0).remaining_weight_g == Catch::Approx(650.0f));
    leave();
}

TEST_CASE_METHOD(LinkedLaneEditor,
                 "an assignment left with Back still gets its history entry and its Undo",
                 "[ams_edit_overlay][live_save][history]") {
    AmsState::instance().set_moonraker_api(&api);
    const bool add = GENERATE(false, true);
    CAPTURE(add);
    put_in_lane(0, 0, 850.0f);
    open(0);
    if (add) {
        client.spoolman_mock().next_created_spool_id = 500;
        access.call_add_new_spool();
        settle();
        access.pick_filament("ABS");
        access.call_apply_color(0x12F0A0);
        lv_subject_set_int(lv_xml_get_subject(nullptr, "ams_edit_add_to_spoolman"), 1);
        client.defer_next(kProxy);
        access.call_handle_save();
    } else {
        lanes->held_lane = 0;
        access.click("btn_my_spools");
        settle();
        SpoolmanPanel& list = get_global_spoolman_panel();
        const std::vector<int> ids = SpoolmanPanelTestAccess::listed_ids(list);
        REQUIRE(ids.size() > 1);
        // The second row: the first is the lane's own spool.
        lv_obj_send_event(
            lv_obj_find_by_name(SpoolmanPanelTestAccess::row(list, ids[1]), "row_use"),
            LV_EVENT_CLICKED, nullptr);
    }
    settle();
    REQUIRE(SpoolSaveQueue::instance().busy(0));
    access.call_handle_back();
    settle();
    while (NavigationManager::instance().is_panel_in_stack(overlay.get_root())) {
        access.call_handle_back();
        settle();
    }
    REQUIRE(toasts.shown.empty());

    if (add) {
        client.fire_deferred(kProxy);
    } else {
        lanes->answer_held();
    }
    settle();
    const int spool_id = backend->get_slot_info(0).spoolman_id;
    REQUIRE(spool_id > 0);
    REQUIRE(toasts.shown.size() == 1);
    CHECK(toasts.shown[0].message.rfind("Gate 1: ", 0) == 0);
    std::vector<lane_spool_history::Entry> history;
    lane_spool_history::load(api, [&](std::vector<lane_spool_history::Entry> e) { history = e; });
    settle();
    REQUIRE_FALSE(history.empty());
    CHECK(history.front().material == backend->get_slot_info(0).material);

    REQUIRE(helix::ui::fire_last_toast_action());
    settle();
    CHECK(backend->get_slot_info(0).spoolman_id == 0);
}

TEST_CASE_METHOD(LinkedLaneEditor,
                 "filament put in an empty lane under the editor can be described",
                 "[ams_edit_overlay][live_save]") {
    SlotInfo blank = backend->get_slot_info(0);
    blank.clear_spoolman_link();
    blank.material.clear();
    blank.brand.clear();
    REQUIRE(helix::test::apply_edit(*backend, 0, blank).success());
    lanes->force_slot_status(0, SlotStatus::EMPTY);
    AmsState::instance().bump_slots_version();
    open(0);
    REQUIRE(access.page() == AmsEditOverlay::kPageEmpty);

    // Undescribed filament is still an empty holder, described as a new spool.
    lanes->force_slot_status(0, SlotStatus::AVAILABLE);
    AmsState::instance().bump_slots_version();
    settle();
    REQUIRE(access.page() == AmsEditOverlay::kPageEmpty);
    access.click("btn_new_spool");
    access.pick_filament("PETG");
    // Save waits for a color, and the line under the spool says why.
    CHECK(AmsEditOverlayViewTestAccess::subject_int("ams_edit_save_ready") == 0);
    const std::string why = access.subject_text("ams_edit_draft_note");
    access.call_handle_save();
    settle();
    CHECK(backend->get_slot_info(0).material.empty());
    access.call_apply_color(0x12F0A0);
    CHECK(access.subject_text("ams_edit_draft_note") != why);
    access.call_handle_save();
    settle();
    CHECK(backend->get_slot_info(0).material == "PETG");
    leave();
}

TEST_CASE_METHOD(LinkedLaneEditor, "an editor open through a host change ends its save, saying why",
                 "[ams_edit_overlay][live_save][retarget]") {
    open(0);
    lanes->held_lane = 0;
    access.confirm_weight(321.0f);
    settle();
    REQUIRE(access.save_state() == 1);

    SpoolSaveQueue::instance().abandon_all();
    SpoolSaveQueue::instance().show_abandoned();
    CHECK(access.save_state() == AmsEditOverlayViewTestAccess::kSaveFailed);
    CHECK(access.save_error().find("printer changed") != std::string::npos);
    // What was meant for the old printer is not left to be confirmed on the new one.
    CHECK_FALSE(access.dirty());
    CHECK(toasts.shown.empty());
    leave();
}

TEST_CASE_METHOD(LinkedLaneEditor, "a new spool Spoolman took is not made again on a retry",
                 "[ams_edit_overlay][live_save]") {
    put_in_lane(0, 0, 850.0f);
    open(0);
    auto& spoolman = client.spoolman_mock();
    spoolman.next_created_spool_id = 500;
    access.call_add_new_spool();
    access.pick_filament("ABS");
    access.call_apply_color(0x12F0A0);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "ams_edit_add_to_spoolman"), 1);
    access.set_detail_field("detail_field_lot_nr", "L7");
    lanes->refuse = true;
    access.call_handle_save(); // the spool is made, and the lane refuses it
    settle();
    REQUIRE(spoolman.created_spools.size() == 1);
    CHECK(spoolman.created_spools[0]["lot_nr"] == "L7"); // in the one request
    lanes->refuse = false;
    const auto spool = [&](int id) {
        for (const SpoolInfo& s : spoolman.get_mock_spools()) {
            if (s.id == id) {
                return s;
            }
        }
        return SpoolInfo{};
    };
    SECTION("the same spool, corrected, is the one added") {
        access.set_detail_field("detail_field_lot_nr", "L9");
        access.call_apply_weight(300.0f);
        access.call_handle_save();
        settle();
        CHECK(spoolman.created_spools.size() == 1);
        CHECK(backend->get_slot_info(0).spoolman_id == 500);
        CHECK(spool(500).remaining_weight_g == Catch::Approx(300.0));
        CHECK(spool(500).lot_nr == "L9");
    }
    SECTION("another filament is another spool") {
        spoolman.next_created_spool_id = 501;
        access.pick_filament("PETG");
        access.call_handle_save();
        settle();
        CHECK(spoolman.created_spools.size() == 2);
        CHECK(backend->get_slot_info(0).spoolman_id == 501);
        CHECK(spool(500).material == "ABS");
    }
    leave();
}

TEST_CASE_METHOD(LinkedLaneEditor, "a retry after a failed save keeps filament used meanwhile",
                 "[ams_edit_overlay][live_save]") {
    open(0);
    client.defer_next(kProxy);
    access.pick_filament("ASA");
    access.call_handle_save();
    settle();
    if (ModalStack::instance().top_dialog() != nullptr) {
        helix::test::answer_top_modal("btn_primary");
        settle();
    }
    put_in_lane(0, 7, 480.0f); // a print draws from it while the save is out
    client.fire_deferred_error(kProxy, MoonrakerError::unknown("unreachable"));
    settle();
    REQUIRE(access.save_state() == AmsEditOverlayViewTestAccess::kSaveFailed);
    CHECK(access.dirty()); // the brand picked is still on the form
    CHECK(access.working_info().remaining_weight_g == Catch::Approx(480.0f));
    leave();
}

TEST_CASE_METHOD(LinkedLaneEditor, "Clear takes out the spool it asked about, or none",
                 "[ams_edit_overlay][live_save][clear_spool]") {
    // A full spool picked in and never loaded reads empty: its box opens unticked.
    lanes->force_slot_status(0, SlotStatus::EMPTY);
    AmsState::instance().bump_slots_version();
    open(0);
    access.click("btn_clear_spool");
    settle();
    lv_obj_t* box = lv_obj_find_by_name(ModalStack::instance().top_dialog(), "clear_archive_check");
    REQUIRE(box != nullptr);
    CHECK_FALSE(lv_obj_has_state(box, LV_STATE_CHECKED));
    helix::test::answer_top_modal("btn_secondary");
    leave();
    put_in_lane(0, 7, 15.0f); // all but gone: the archive box opens ticked
    open(0);
    access.click("btn_clear_spool");
    settle();
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    const bool swapped = GENERATE(true, false);
    if (swapped) {
        put_in_lane(0, 9, 850.0f);
    }
    helix::test::answer_top_modal("btn_primary");
    settle();

    std::vector<int> archived;
    for (const auto& update : client.spoolman_mock().spool_updates) {
        if (update.patch.value("archived", false)) {
            archived.push_back(update.spool_id);
        }
    }
    if (swapped) {
        CHECK(backend->get_slot_info(0).spoolman_id == 9);
        CHECK(archived.empty());
        CHECK(access.save_state() == AmsEditOverlayViewTestAccess::kSaveFailed);
        CHECK(access.working_info().spoolman_id == 9);
    } else {
        CHECK(backend->get_slot_info(0).spoolman_id == 0);
        CHECK(archived == std::vector<int>{7});
        CHECK(access.page() == AmsEditOverlay::kPageEmpty);
    }
    leave();
}

TEST_CASE_METHOD(LinkedLaneEditor, "the external spool's editor follows filament used from it",
                 "[ams_edit_overlay][live_save]") {
    SlotInfo external = backend->get_slot_info(0);
    external.spoolman_id = 9;
    external.remaining_weight_g = 800.0f;
    external.total_weight_g = 1000.0f;
    AmsState::instance().set_external_spool_info(external);
    settle();
    REQUIRE(overlay.show_for_slot(test_screen(), -2, external, &api));
    settle();

    SECTION("the open form shows it") {
        external.remaining_weight_g = 300.0f;
        AmsState::instance().set_external_spool_info(external);
        settle();
        CHECK(access.working_info().remaining_weight_g == Catch::Approx(300.0f));
        CHECK_FALSE(access.dirty());
    }
    SECTION("a color confirmed over it keeps the newer weight") {
        access.call_open_color_page();
        settle();
        external.remaining_weight_g = 300.0f;
        AmsState::instance().set_external_spool_info(external);
        settle();
        auto& page = helix::ui::get_color_picker_page();
        REQUIRE(page.view().attached());
        page.view().set_translucent(true);
        access.call_apply_color(0x8A949F); // within the spool's own color: no question
        page.confirm();
        settle();
        process_lvgl(400);
        settle();
        CHECK(AmsState::instance().get_external_spool_info()->remaining_weight_g ==
              Catch::Approx(300.0f));
    }
    leave();
}

TEST_CASE_METHOD(LinkedLaneEditor, "a scanned spool leaves the lane that held it",
                 "[ams_edit_overlay][live_save]") {
    put_in_lane(2, 9, 850.0f);
    open(0);
    for (const SpoolInfo& spool : client.spoolman_mock().get_mock_spools()) {
        if (spool.id == 9) {
            access.scan_spool(spool);
            break;
        }
    }
    settle();
    CHECK(backend->get_slot_info(0).spoolman_id == 9);
    CHECK(backend->get_slot_info(2).spoolman_id == 0);
    leave();
}

TEST_CASE_METHOD(LinkedLaneEditor,
                 "a spool refused from the spool list says why, and the lane keeps its own",
                 "[ams_edit_overlay][live_save]") {
    const auto tap = [this](lv_obj_t* under, const char* name) {
        lv_obj_t* target = lv_obj_find_by_name(under, name);
        REQUIRE(target);
        lv_obj_send_event(target, LV_EVENT_CLICKED, nullptr);
        settle();
    };
    open(0);
    tap(overlay.get_root(), "btn_my_spools");
    lanes->refuse = true;
    SpoolmanPanel& list = get_global_spoolman_panel();
    const std::vector<int> ids = SpoolmanPanelTestAccess::listed_ids(list);
    REQUIRE(ids.size() > 1);
    lv_obj_t* row = SpoolmanPanelTestAccess::row(list, ids[1]);
    REQUIRE(row);
    tap(row, "row_use");
    CHECK(backend->get_slot_info(0).spoolman_id == 7);
    CHECK_FALSE(NavigationManager::instance().is_panel_in_stack(overlay.get_root()));
    REQUIRE_FALSE(toasts.shown.empty());
    CHECK(toasts.shown.back().severity == ToastSeverity::ERROR);
    CHECK(toasts.shown.back().message.find("refused") != std::string::npos);
}

TEST_CASE_METHOD(LinkedLaneEditor,
                 "a different-filament question goes with the editor and saves nothing",
                 "[ams_edit_overlay][live_save]") {
    open(0);
    access.pick_filament("PETG");
    settle();
    access.call_handle_save();
    settle();
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    leave();
    open(1);
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK(backend->get_slot_info(0).spoolman_id == 7);
    CHECK(backend->get_slot_info(0).material == "ASA");
    CHECK(backend->get_slot_info(1).material != "PETG");
    CHECK_FALSE(access.dirty());
    leave();
}
