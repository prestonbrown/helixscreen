// SPDX-License-Identifier: GPL-3.0-or-later
//
// Confirmed changes from the spool editor, end to end: each is saved to the spool and lane
// the user saw, or says by lane name that it was not, also once the editor has closed.

#include "ui_color_picker_page.h"
#include "ui_component_keypad.h"

#include "../test_helpers/ams_edit_overlay_view_access.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/toast_log.h"
#include "ams_error.h"
#include "color_picker_model.h"
#include "external_spool_slot.h"
#include "label_printer_settings.h"
#include "lane_source_store.h"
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
        put_in_lane(0, 7, 850.0f);
    }
    ~LinkedLaneEditor() override {
        ModalStack::instance().clear();
        if (lv_obj_t* root = overlay.get_root();
            root && NavigationManager::instance().is_panel_in_stack(root)) {
            access.drop_completion();
            close_editor_overlay();
        }
        set_spoolman_available(false);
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
        REQUIRE(overlay.show_for_slot(
            test_screen(), slot, backend->get_slot_info(slot), &api,
            [](const AmsEditOverlay::EditResult& r) { AmsEditOverlay::commit_result_to_lane(r); }));
        settle();
        toasts.shown.clear();
    }
    /// Leave the way a navbar tap does.
    void leave() {
        close_editor_overlay();
        settle();
    }
    [[nodiscard]] std::vector<int> weighed_spools() {
        std::vector<int> ids;
        for (const auto& w : client.spoolman_mock().weight_updates) {
            ids.push_back(w.spool_id);
        }
        return ids;
    }
    [[nodiscard]] int toasts_naming(const std::string& lane) const {
        return static_cast<int>(
            std::count_if(toasts.shown.begin(), toasts.shown.end(),
                          [&](const auto& t) { return t.message.rfind(lane, 0) == 0; }));
    }
};

} // namespace

TEST_CASE_METHOD(LinkedLaneEditor,
                 "a change waiting on a Spoolman save is saved after the editor closes",
                 "[ams_edit_overlay][live_save]") {
    open(0);
    client.defer_next(kProxy);
    access.confirm_weight(500.0f);
    settle();
    access.confirm_weight(400.0f);
    leave();

    client.fire_deferred(kProxy);
    settle();
    // Both the lane and the spool's record hold the second weight.
    CHECK(backend->get_slot_info(0).remaining_weight_g == Catch::Approx(400.0f));
    REQUIRE_FALSE(client.spoolman_mock().weight_updates.empty());
    CHECK(client.spoolman_mock().weight_updates.back().remaining_weight_g == Catch::Approx(400.0));
    CHECK(toasts.shown.empty());
}

TEST_CASE_METHOD(LinkedLaneEditor, "Back leaves the editor while a save runs",
                 "[ams_edit_overlay][save][live_save]") {
    open(0);
    client.defer_next(kProxy);
    access.confirm_weight(500.0f);
    settle();
    access.call_handle_back();
    settle();
    lv_obj_t* root = overlay.get_root();
    const bool still_open = root && NavigationManager::instance().is_panel_in_stack(root);
    CHECK_FALSE(still_open);

    SECTION("the save lands on its lane") {
        client.fire_deferred(kProxy);
        settle();
        CHECK(backend->get_slot_info(0).remaining_weight_g == Catch::Approx(500.0f));
        CHECK(toasts.shown.empty());
    }
    SECTION("a failure names the lane") {
        client.fire_deferred_error(kProxy, MoonrakerError::unknown("unreachable"));
        settle();
        CHECK(backend->get_slot_info(0).remaining_weight_g == Catch::Approx(850.0f));
        CHECK(toasts_naming("Gate 1: ") == 1);
    }
}

TEST_CASE_METHOD(
    LinkedLaneEditor,
    "a Spoolman save that fails after the editor closed names the lane for each change",
    "[ams_edit_overlay][live_save]") {
    open(0);
    client.defer_next(kProxy);
    access.confirm_weight(500.0f);
    settle();
    access.confirm_weight(400.0f);
    leave();

    client.fire_deferred_error(kProxy, MoonrakerError::unknown("unreachable"));
    settle();
    CHECK(backend->get_slot_info(0).remaining_weight_g == Catch::Approx(850.0f));
    CHECK(toasts_naming("Gate 1: ") == 2);
}

TEST_CASE_METHOD(LinkedLaneEditor, "a lane write refused after the editor closed names the lane",
                 "[ams_edit_overlay][live_save]") {
    open(0);
    client.defer_next(kProxy);
    access.confirm_weight(500.0f);
    leave();

    lanes->refuse = true;
    client.fire_deferred(kProxy);
    settle();
    CHECK(toasts_naming("Gate 1: ") == 1);
}

TEST_CASE_METHOD(LinkedLaneEditor, "filament used by a print leaves the spool's details alone",
                 "[ams_edit_overlay][live_save]") {
    open(0);
    REQUIRE(access.field_text("detail_field_location") == "Shelf A");
    const int asked = client.call_count(kProxy);

    put_in_lane(0, 7, 700.0f);
    CHECK(access.working_info().remaining_weight_g == Catch::Approx(700.0f));
    CHECK_FALSE(access.dirty());
    CHECK(client.call_count(kProxy) == asked);

    // The next confirm is a plain weight save, not one refused for details still loading.
    access.confirm_weight(650.0f);
    settle();
    CHECK(access.save_state() == AmsEditOverlayViewTestAccess::kSaveIdle);
    CHECK(backend->get_slot_info(0).remaining_weight_g == Catch::Approx(650.0f));
    leave();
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

TEST_CASE_METHOD(LinkedLaneEditor, "a change confirmed for a spool that was swapped writes nothing",
                 "[ams_edit_overlay][live_save]") {
    open(0);
    access.call_open_color_page();
    settle();
    put_in_lane(0, 9, 850.0f); // swapped while the page covers the form
    const auto& updates = client.spoolman_mock();
    const size_t weighed = updates.weight_updates.size();
    const size_t patched = updates.spool_updates.size();

    access.confirm_weight(400.0f);
    settle();
    CHECK(updates.weight_updates.size() == weighed);
    CHECK(updates.spool_updates.size() == patched);
    CHECK(backend->get_slot_info(0).spoolman_id == 9);
    CHECK(backend->get_slot_info(0).remaining_weight_g == Catch::Approx(850.0f));
    // Said, and the form now shows the spool that is there.
    CHECK(access.save_state() == AmsEditOverlayViewTestAccess::kSaveFailed);
    CHECK(access.working_info().spoolman_id == 9);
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
        REQUIRE(access.pick_dropdown("dropdown_brand", "Generic"));
        REQUIRE(access.pick_dropdown("dropdown_material", "ABS"));
        access.call_apply_color(0x12F0A0);
        client.defer_next(kProxy);
        access.call_handle_save();
    } else {
        lanes->held_lane = 0;
        access.click("btn_my_spools");
        settle();
        access.call_row_use(0);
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

#if HELIX_HAS_LABEL_PRINTER
TEST_CASE_METHOD(LinkedLaneEditor, "a spool added and left with Back still prints its label",
                 "[ams_edit_overlay][live_save][label_outcome]") {
    // A sheet printer asks for its copies first, so its dialog shows the print began.
    auto& printer = helix::LabelPrinterSettingsManager::instance();
    const std::string type = printer.get_printer_type();
    const std::string protocol = printer.get_printer_protocol();
    const std::string address = printer.get_printer_address();
    printer.set_printer_type("network");
    printer.set_printer_protocol("ipp");
    printer.set_printer_address("127.0.0.1");

    put_in_lane(0, 0, 850.0f);
    open(0);
    client.spoolman_mock().next_created_spool_id = 500;
    access.call_add_new_spool();
    settle();
    REQUIRE(access.pick_dropdown("dropdown_brand", "Generic"));
    REQUIRE(access.pick_dropdown("dropdown_material", "ABS"));
    access.call_apply_color(0x12F0A0);
    client.defer_next(kProxy);
    access.call_handle_save();
    settle();
    while (NavigationManager::instance().is_panel_in_stack(overlay.get_root())) {
        access.call_handle_back();
        settle();
    }
    REQUIRE(ModalStack::instance().empty());

    client.fire_deferred(kProxy);
    settle();
    CHECK(backend->get_slot_info(0).spoolman_id == 500);
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    CHECK(dialog != nullptr);
    CHECK((dialog && lv_obj_find_by_name(dialog, "template_name")));

    printer.set_printer_address(address);
    printer.set_printer_protocol(protocol);
    printer.set_printer_type(type);
}
#endif

/// A lane or external spool that holds filament nobody has described.
struct NoMaterialEditor : LinkedLaneEditor {
    int place = 0;

    SlotInfo now() {
        return place == kExternalSpoolSlot
                   ? AmsState::instance().get_external_spool_info().value_or(SlotInfo{})
                   : backend->get_slot_info(place);
    }
    void open_blank(int at) {
        place = at;
        if (at == kExternalSpoolSlot) {
            // A spool nobody described, on a spool holder that weighs it.
            helix::ams::Observation weighed(helix::ams::ObservationSource::Metered);
            weighed.remaining_weight_g = 640.0f;
            helix::ams::ingest(helix::ams::kBypassLaneId, weighed);
            settle();
            REQUIRE(overlay.show_for_slot(
                test_screen(), at, now(), &api, [](const AmsEditOverlay::EditResult& r) {
                    if (r.saved) {
                        AmsState::instance().commit_external_spool_edit(r.slot_info);
                    }
                }));
        } else {
            SlotInfo blank = backend->get_slot_info(at);
            blank.clear_spoolman_link();
            blank.material.clear();
            blank.brand.clear();
            blank.spool_name.clear();
            blank.catalog_id.clear();
            blank.product_name.clear();
            REQUIRE(helix::test::apply_edit(*backend, at, blank).success());
            AmsState::instance().bump_slots_version();
            settle();
            open(at);
        }
        settle();
        REQUIRE(now().material.empty());
        REQUIRE(access.page() == AmsEditOverlay::kPageSummary);
        toasts.shown.clear();
        lanes->writes = 0;
    }
    void click(const char* name) {
        REQUIRE(access.widget(name) != nullptr);
        lv_obj_send_event(access.widget(name), LV_EVENT_CLICKED, nullptr);
    }
    void confirm_color() {
        access.call_open_color_page();
        settle();
        get_color_picker_page().view().pick_cell(31);
        get_color_picker_page().confirm();
        slide();
    }
    void slide() {
        settle();
        process_lvgl(400);
        settle();
    }
    /// The waiting note, as its own flag says: its page may be hidden around it.
    bool waiting_note() {
        return !lv_obj_is_hidden(access.widget("material_wait_note"));
    }
    bool material_list_open() {
        return lv_dropdown_is_open(access.widget("dropdown_material"));
    }
};

TEST_CASE_METHOD(NoMaterialEditor, "a change to filament with no material waits for one",
                 "[ams_edit_overlay][live_save][filament_panel][external_spool]") {
    const uint32_t color = color_palette(ColorPalette::Filament)[31];
    const int at = GENERATE(0, static_cast<int>(kExternalSpoolSlot));
    const std::string change = GENERATE("color", "weight", "brand");
    CAPTURE(at, change);
    open_blank(at);
    const SlotInfo before = now();
    std::string brand;

    if (change == "color") {
        confirm_color();
    } else if (change == "weight") {
        // Through the real keypad, which is still up while its answer is handled.
        ui_keypad_init(lv_screen_active());
        click("remaining_tile");
        slide();
        for (const char* digit : {"btn_3", "btn_2", "btn_1", "btn_set"}) {
            lv_obj_t* key = lv_obj_find_by_name(helix::nav::top_overlay(), digit);
            REQUIRE(key != nullptr);
            lv_obj_send_event(key, LV_EVENT_CLICKED, nullptr);
        }
        slide();
    } else {
        access.call_open_brand_panel();
        settle();
        access.call_brand_chip(1);
        access.call_product_chip(static_cast<int>(access.panel_product_count())); // Other
        brand = access.panel_brands()[1];
        access.call_confirm_panel();
        slide();
    }

    // Nothing is written; the list of materials is up, and none of them is marked.
    CHECK(lanes->writes == 0);
    CHECK(now().color_rgb == before.color_rgb);
    CHECK(now().remaining_weight_g == Catch::Approx(before.remaining_weight_g));
    CHECK(now().brand == before.brand);
    CHECK(access.page() == AmsEditOverlay::kPageFilament);
    CHECK(material_list_open());
    CHECK(access.dropdown_selected("dropdown_material") == "Not set");
    // Said on the page itself, where nothing covers it.
    CHECK(toasts.shown.empty());
    CHECK(waiting_note());

    SECTION("PLA is a choice like any other") {
        REQUIRE(access.pick_dropdown("dropdown_material", "PLA"));
        slide();
        CHECK(now().material == "PLA");
        CHECK(now().color_rgb == (change == "color" ? color : before.color_rgb));
        if (change == "weight") {
            CHECK(now().remaining_weight_g == Catch::Approx(321.0f));
        }
        if (change == "brand") {
            CHECK(now().brand == brand);
        }
        CHECK(lanes->writes == (at == 0 ? 1 : 0)); // all of it in one change
        CHECK(access.page() == AmsEditOverlay::kPageSummary);
        CHECK_FALSE(waiting_note());
        leave();
    }
    SECTION("Back leaves it unsaved and says so") {
        access.call_handle_back();
        settle();
        CHECK(access.page() == AmsEditOverlay::kPageSummary);
        CHECK(access.save_state() == AmsEditOverlayViewTestAccess::kSaveFailed);
        CHECK_FALSE(access.dirty());
        CHECK_FALSE(waiting_note());
        CHECK(now().material.empty());
        CHECK(now().color_rgb == before.color_rgb);
        leave();
        CHECK(toasts.shown.empty()); // said once
    }
    SECTION("leaving by the navbar says so, by name") {
        leave();
        CHECK(now().material.empty());
        CHECK(now().color_rgb == before.color_rgb);
        REQUIRE(toasts.shown.size() == 1);
        CHECK(toasts.shown[0].message.find(": ") != std::string::npos);
    }
}

TEST_CASE_METHOD(NoMaterialEditor, "PLA alone is saved on a lane with no material",
                 "[ams_edit_overlay][live_save]") {
    open_blank(0);
    access.call_set_page(AmsEditOverlay::kPageFilament);
    REQUIRE(access.pick_dropdown("dropdown_material", "PLA"));
    access.call_handle_back();
    settle();
    CHECK(now().material == "PLA");
    CHECK(lanes->writes == 1);
    leave();
}

TEST_CASE_METHOD(NoMaterialEditor, "a brand picked on the form asks for its material at once",
                 "[ams_edit_overlay][live_save]") {
    open_blank(0);
    access.call_set_page(AmsEditOverlay::kPageFilament);
    REQUIRE(access.pick_dropdown("dropdown_brand", "eSUN"));
    settle();
    CHECK(material_list_open());
    CHECK(lanes->writes == 0);
    const std::string material = GENERATE("PETG", "PPS"); // eSUN lists no PPS
    REQUIRE(access.pick_dropdown("dropdown_material", material));
    settle();
    CHECK(now().material == material);
    CHECK(now().brand == "eSUN");
    CHECK(lanes->writes == 1);
    leave();
}

TEST_CASE_METHOD(NoMaterialEditor,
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

    // Told of once: nothing but the status is new.
    lanes->force_slot_status(0, SlotStatus::AVAILABLE);
    AmsState::instance().bump_slots_version();
    settle();
    REQUIRE(access.page() == AmsEditOverlay::kPageSummary);
    access.call_set_page(AmsEditOverlay::kPageFilament);
    REQUIRE(access.pick_dropdown("dropdown_material", "PETG"));
    access.call_handle_back();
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

TEST_CASE_METHOD(LinkedLaneEditor, "a spool added once and linked is not what the next add links",
                 "[ams_edit_overlay][live_save]") {
    const auto untracked = [this](float grams) {
        SlotInfo spool = backend->get_slot_info(0);
        spool.clear_spoolman_link();
        spool.brand = "Polymaker"; // no filament of theirs to offer instead
        spool.color_rgb = 0x12F0A0;
        spool.remaining_weight_g = grams;
        REQUIRE(helix::test::apply_edit(*backend, 0, spool).success());
        AmsState::instance().bump_slots_version();
        settle();
    };
    untracked(850.0f);
    open(0);
    auto& spoolman = client.spoolman_mock();
    spoolman.next_created_spool_id = 500;
    lanes->refuse = true;
    access.call_handle_link_to_spoolman(); // the spool is made, and the lane refuses it
    settle();
    REQUIRE(spoolman.created_spools.size() == 1);
    lanes->refuse = false;
    access.call_handle_link_to_spoolman();
    settle();
    REQUIRE(spoolman.created_spools.size() == 1);
    REQUIRE(backend->get_slot_info(0).spoolman_id == 500);

    untracked(900.0f); // unlinked elsewhere: another spool by now
    spoolman.next_created_spool_id = 501;
    access.call_handle_link_to_spoolman();
    settle();
    CHECK(spoolman.created_spools.size() == 2);
    CHECK(backend->get_slot_info(0).spoolman_id == 501);
    leave();
}

TEST_CASE_METHOD(LinkedLaneEditor, "a retry after a failed save keeps filament used meanwhile",
                 "[ams_edit_overlay][live_save]") {
    open(0);
    client.defer_next(kProxy);
    REQUIRE(access.pick_dropdown("dropdown_brand", "Generic"));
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

TEST_CASE_METHOD(LinkedLaneEditor, "a spool goes into a lane the editor watched being emptied",
                 "[ams_edit_overlay][live_save]") {
    open(0);
    SlotInfo gone = backend->get_slot_info(0);
    gone.clear_spoolman_link();
    gone.material.clear();
    REQUIRE(helix::test::apply_edit(*backend, 0, gone).success());
    lanes->force_slot_status(0, SlotStatus::EMPTY);
    AmsState::instance().bump_slots_version();
    UpdateQueue::instance().drain();
    REQUIRE(access.page() == AmsEditOverlay::kPageEmpty);
    toasts.shown.clear();

    access.click("btn_choose_spool");
    settle();
    access.call_row_use(0);
    settle();
    CHECK(backend->get_slot_info(0).spoolman_id > 0);
    leave();
}

TEST_CASE_METHOD(LinkedLaneEditor, "Clear takes out the spool it asked about, or none",
                 "[ams_edit_overlay][live_save][clear_spool]") {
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
    REQUIRE(overlay.show_for_slot(test_screen(), -2, external, &api,
                                  [](const AmsEditOverlay::EditResult& r) {
                                      AmsState::instance().commit_external_spool_edit(r.slot_info);
                                  }));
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

TEST_CASE_METHOD(LinkedLaneEditor, "a spool refused from the spool list says so over the list",
                 "[ams_edit_overlay][live_save]") {
    const auto tap = [this](lv_obj_t* under, const char* name) {
        lv_obj_t* target = lv_obj_find_by_name(under, name);
        REQUIRE(target);
        lv_obj_send_event(target, LV_EVENT_CLICKED, nullptr);
        settle();
    };
    open(0);
    tap(overlay.get_root(), "btn_my_spools");
    REQUIRE(access.page() == AmsEditOverlay::kPageList);
    lanes->refuse = true;
    lv_obj_t* row = lv_obj_find_by_name(overlay.get_root(), "spool_assign_row_0");
    REQUIRE(row);
    tap(row, "row_use");
    CHECK(backend->get_slot_info(0).spoolman_id == 7);
    REQUIRE(toasts.shown.size() == 1);
    CHECK(toasts.shown[0].message == "Not saved: refused.");
    leave();
}

TEST_CASE_METHOD(LinkedLaneEditor, "the spool list says a pick is being saved until it lands",
                 "[ams_edit_overlay][live_save]") {
    open(0);
    lv_obj_t* to_list = lv_obj_find_by_name(overlay.get_root(), "btn_my_spools");
    REQUIRE(to_list);
    lv_obj_send_event(to_list, LV_EVENT_CLICKED, nullptr);
    settle();
    REQUIRE(access.page() == AmsEditOverlay::kPageList);
    lv_obj_t* saving = lv_obj_find_by_name(overlay.get_root(), "picker_saving");
    REQUIRE(saving);
    CHECK(lv_obj_is_hidden(saving));

    lanes->held_lane = 0;
    access.call_row_use(0);
    settle();
    CHECK_FALSE(lv_obj_is_hidden(saving));
    CHECK(NavigationManager::instance().is_panel_in_stack(overlay.get_root()));

    lanes->answer_held();
    settle();
    process_lvgl(400);
    settle();
    // The landed save closes the editor and deletes its widgets, `saving` with them: the state
    // that line is bound to is what says the save is no longer waiting.
    CHECK_FALSE(NavigationManager::instance().is_panel_in_stack(overlay.get_root()));
    CHECK(access.save_state() == AmsEditOverlayViewTestAccess::kSaveIdle);
}

TEST_CASE_METHOD(LinkedLaneEditor, "a save that settles under the color page keeps the page's pick",
                 "[ams_edit_overlay][live_save][color_picker]") {
    open(0);
    client.defer_next(kProxy);
    access.confirm_weight(500.0f);
    settle();
    access.call_open_color_page();
    settle();
    access.call_apply_color(0x112233);
    client.fire_deferred(kProxy);
    settle();
    CHECK(backend->get_slot_info(0).remaining_weight_g == Catch::Approx(500.0f));
    CHECK(access.details_color() == 0x112233U);
    CHECK(access.details_color_set());
    NavigationManager::instance().go_back();
    settle();
    process_lvgl(400);
    CHECK_FALSE(access.dirty());
    leave();
}

TEST_CASE_METHOD(LinkedLaneEditor,
                 "a different-filament question answered after the editor closed still counts",
                 "[ams_edit_overlay][live_save]") {
    open(0);
    REQUIRE(access.pick_dropdown("dropdown_material", "PETG"));
    settle();
    access.call_handle_save();
    settle();
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    leave();
    open(1); // another lane's session is up when the answer comes
    SECTION("unlinked") {
        helix::test::answer_top_modal("btn_secondary");
        settle();
        CHECK(backend->get_slot_info(0).spoolman_id == 0);
        CHECK(backend->get_slot_info(0).material == "PETG");
    }
    SECTION("updated, but Spoolman fails") {
        client.fail_next(kProxy, MoonrakerError::unknown("unreachable"));
        helix::test::answer_top_modal("btn_primary");
        settle();
        CHECK(backend->get_slot_info(0).spoolman_id == 7);
        CHECK(backend->get_slot_info(0).material == "ASA");
        CHECK(toasts_naming("Gate 1: ") == 1);
    }
    CHECK(backend->get_slot_info(1).material != "PETG");
    CHECK_FALSE(access.dirty());
    leave();
}
