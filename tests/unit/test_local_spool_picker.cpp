// SPDX-License-Identifier: GPL-3.0-or-later
//
// My Spools filling a place, on a printer without Spoolman: the list is the local registry's,
// Use links the spool in that place alone and tells the owner, a spool in another lane moves,
// a refused place is not written, and a spool added by hand lands in the registry, against the
// contract's producer (LanetagMockProducer).

#include "ui_panel_spoolman.h"

#include "../test_helpers/ams_edit_overlay_view_access.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/spoolman_panel_test_access.h"
#include "../test_helpers/toast_log.h"
#include "external_spool_slot.h"
#include "local_spool_links.h"
#include "mock/lanetag_mock_producer.h"
#include "spool_source_registry.h"
#include "spool_tag_controller.h"

#include <functional>
#include <string>
#include <vector>

using helix::mock::LanetagMockProducer;
using nlohmann::json;
namespace st = helix::spool_tags;

namespace {

struct RegistryEditorFixture : OverlayConsumerCommitFixture {
    LanetagMockProducer producer;
    std::vector<std::function<void()>> held;
    bool hold = false;

    RegistryEditorFixture() {
        producer.seed({{"registry", "active"}, {"contract", "1.1"}});
        producer.seed_registry(LanetagMockProducer::demo_registry());
        auto& tags = st::controller();
        tags.attach(
            [this](const std::string& method, const json& params,
                   std::function<void(const json&)> ok,
                   std::function<void(const std::string&)> fail) {
                auto run = [this, method, params, ok, fail] {
                    const auto reply = producer.call(method.substr(method.rfind('.') + 1), params);
                    reply.ok ? ok(reply.result) : fail(reply.error);
                };
                hold ? held.push_back(run) : run();
            },
            [](int, const st::Scan&, auto done) { done(std::nullopt); });
        tags.update_from_status({{"lanetag_klipper", producer.status()}});
        const auto request = [](st::Call call, json params, std::function<void(const json&)> ok,
                                std::function<void(const std::string&)> fail) {
            st::controller().request(call, std::move(params), std::move(ok), std::move(fail));
        };
        helix::attach_registry_source(request);
        helix::attach_local_spool_links(request);
        set_spoolman_available(false);
    }
    ~RegistryEditorFixture() override {
        auto& overlay = get_ams_edit_overlay();
        if (lv_obj_t* root = overlay.get_root();
            root && NavigationManager::instance().is_panel_in_stack(root)) {
            close_editor_overlay();
        }
        if (list_open()) {
            helix::nav::go_back();
            settle();
        }
        helix::detach_local_spool_links();
        helix::detach_registry_source();
        st::controller().detach();
    }

    static SpoolmanPanel& list() {
        return get_global_spoolman_panel();
    }
    static bool list_open() {
        return list().get_panel() &&
               NavigationManager::instance().is_panel_in_stack(list().get_panel());
    }
    /// Open My Spools to fill @p place.
    bool open_list(helix::ui::SpoolPlace place) {
        const bool shown = list().show_for_place(test_screen(), std::move(place));
        settle();
        return shown;
    }
    bool open_list(int slot) {
        return open_list(helix::ui::lane_place(slot));
    }
    lv_obj_t* row_of(int id) {
        lv_obj_t* row = SpoolmanPanelTestAccess::row(list(), id);
        REQUIRE(row);
        return row;
    }
    void tap(lv_obj_t* under, const char* name) {
        lv_obj_t* target = lv_obj_find_by_name(under, name);
        REQUIRE(target);
        lv_obj_send_event(target, LV_EVENT_CLICKED, nullptr);
        settle();
    }
    void use(int id) {
        tap(row_of(id), "row_use");
    }
    /// Spool @p id's menu, opened as a tap on its row does.
    void open_menu(int id) {
        lv_obj_send_event(row_of(id), LV_EVENT_CLICKED, nullptr);
        settle();
    }
    /// Open My Spools to browse, and ask where spool @p id goes.
    void ask_where(int id) {
        REQUIRE(list().show(test_screen()));
        settle();
        open_menu(id);
        tap(lv_screen_active(), "btn_use");
    }
    void settle() {
        for (int i = 0; i < 4; ++i) {
            UpdateQueue::instance().drain();
            process_lvgl(10);
        }
    }
    /// Registry spool @p id as the source holds it.
    SpoolInfo registry_spool(int id) {
        helix::registry_spool_source()->list([](helix::SpoolListing) {}, [](const std::string&) {});
        const auto* record = helix::registry_spool_source()->held().find(id);
        REQUIRE(record != nullptr);
        return record->info;
    }
    /// The registry spool lane @p slot holds, 0 for none.
    int local_spool_in(int slot) {
        return backend->get_slot_info(slot).local_spool_id;
    }
    /// Spool records in the registry, archived ones included.
    int spools_in_registry() {
        int n = 0;
        for (auto it = producer.registry().begin(); it != producer.registry().end(); ++it) {
            n += it.key().rfind("spool_", 0) == 0;
        }
        return n;
    }
};

} // namespace

TEST_CASE_METHOD(RegistryEditorFixture,
                 "a spool another lane holds is shown there, and Use moves it",
                 "[local_spools][ams_edit_overlay]") {
    REQUIRE(helix::ui::assign_spool(helix::ui::lane_place(0), {registry_spool(3), ""}, nullptr,
                                    nullptr));
    settle();
    REQUIRE(open_list(3));
    const std::string detail = lv_label_get_text(lv_obj_find_by_name(row_of(3), "row_detail"));
    CHECK(detail.find("in ") != std::string::npos);

    use(3);
    CHECK(local_spool_in(3) == 3);
    CHECK(local_spool_in(0) == 0);
    CHECK(local_spool_in(1) == 0);
    CHECK(producer.registry()["lanes"].value(helix::registry_lane_name(3), "") == "3");
    CHECK(producer.registry()["lanes"].value(helix::registry_lane_name(0), "") == "");
    CHECK_FALSE(list_open());

    // The place's own spool leads the next list, as Current in place of Use.
    REQUIRE(open_list(3));
    CHECK(SpoolmanPanelTestAccess::listed_ids(list()).front() == 3);
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(row_of(3), "row_use")));
    helix::nav::go_back();
    settle();
}

TEST_CASE_METHOD(RegistryEditorFixture, "Use for in a row's menu fills the place with that spool",
                 "[local_spools][ams_edit_overlay]") {
    const bool browsing = GENERATE(false, true);
    CAPTURE(browsing);
    if (browsing) {
        ask_where(4);
        tap(lv_screen_active(), "extra_choice_1");
    } else {
        REQUIRE(open_list(1));
        open_menu(4);
        CHECK(local_spool_in(1) == 0); // the tap only opens the menu
        tap(lv_screen_active(), "btn_use");
    }
    CHECK(local_spool_in(1) == 4);
    CHECK(list_open() == browsing);
    for (int slot : {0, 2, 3}) {
        CHECK(local_spool_in(slot) == 0);
    }
}

TEST_CASE_METHOD(RegistryEditorFixture,
                 "Use writes nothing once the spool feeds a print or the printer changed",
                 "[local_spools][ams_edit_overlay]") {
    REQUIRE(helix::ui::assign_spool(helix::ui::lane_place(0), {registry_spool(3), ""}, nullptr,
                                    nullptr));
    settle();
    REQUIRE(backend->slot_is_actively_loaded(0));
    const bool printing = GENERATE(true, false);
    CAPTURE(printing);
    const bool asked = GENERATE(false, true);
    CAPTURE(asked);
    if (asked) {
        ask_where(3);
    } else {
        REQUIRE(open_list(2));
    }
    const json lanes = producer.registry()["lanes"];
    // Both happen with Use offered: in the row, or in the question already up.
    if (printing) {
        get_printer_state().update_from_status({{"print_stats", {{"state", "printing"}}}});
    } else {
        auto next = std::make_unique<AmsBackendMock>(4);
        backend = next.get();
        helix::AmsState::instance().set_backend(std::move(next));
    }
    settle();
    asked ? tap(lv_screen_active(), "extra_choice_2") : use(3);
    CHECK(producer.registry()["lanes"] == lanes);
    CHECK(local_spool_in(2) == 0);
    // A refused spool leaves its list up to pick another, and so does a browsed list; a list
    // filling a place of a printer that is gone closes.
    CHECK(list_open() == (printing || asked));
    get_printer_state().update_from_status({{"print_stats", {{"state", "standby"}}}});
    if (list_open()) {
        helix::nav::go_back();
        settle();
    }
}

TEST_CASE_METHOD(RegistryEditorFixture, "the question offers no lane that feeds the print",
                 "[local_spools][ams_edit_overlay]") {
    REQUIRE(backend->slot_is_actively_loaded(0));
    const bool asked_first = GENERATE(false, true);
    CAPTURE(asked_first);
    const auto print = [this] {
        get_printer_state().update_from_status({{"print_stats", {{"state", "printing"}}}});
        settle();
    };
    if (!asked_first) {
        print();
    }
    ask_where(4);
    if (asked_first) {
        print();
    }
    // Asked during the print the row is gray and takes no tap; asked before it, the tap is
    // refused.
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "filament_picker_extra_0_off")) ==
          (asked_first ? 0 : 1));
    tap(lv_screen_active(), "extra_choice_0");
    CHECK(local_spool_in(0) == 0);
    get_printer_state().update_from_status({{"print_stats", {{"state", "standby"}}}});
}

TEST_CASE_METHOD(RegistryEditorFixture, "Use on the external spool's list and Undo",
                 "[local_spools][ams_edit_overlay]") {
    const SlotInfo before =
        helix::AmsState::instance().get_external_spool_info().value_or(SlotInfo{});
    REQUIRE(open_list(helix::ui::external_place()));
    use(2);
    CHECK(
        helix::AmsState::instance().get_external_spool_info().value_or(SlotInfo{}).local_spool_id ==
        2);
    for (int slot = 0; slot < 4; ++slot) {
        CHECK(local_spool_in(slot) == 0);
    }
    REQUIRE(helix::ui::fire_last_toast_action());
    settle();
    CHECK(
        helix::AmsState::instance().get_external_spool_info().value_or(SlotInfo{}).local_spool_id ==
        before.local_spool_id);
}

TEST_CASE_METHOD(RegistryEditorFixture,
                 "Clear Lane on a registry spool offers to archive it there, and only on a tick",
                 "[local_spools][ams_edit_overlay][clear_spool]") {
    REQUIRE(open_list(2));
    use(3);
    REQUIRE(local_spool_in(2) == 3);
    const bool archive = GENERATE(false, true);
    CAPTURE(archive);

    REQUIRE(
        get_ams_edit_overlay().show_for_slot(test_screen(), 2, backend->get_slot_info(2), nullptr));
    settle();
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    access.click("btn_clear_spool");
    settle();
    REQUIRE_FALSE(ModalStack::instance().stack_empty());

    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    lv_obj_t* spoolman_box = lv_obj_find_by_name(dialog, "clear_archive_check");
    lv_obj_t* registry_box = lv_obj_find_by_name(dialog, "clear_archive_local_check");
    REQUIRE(spoolman_box != nullptr);
    REQUIRE(registry_box != nullptr);
    CHECK(lv_obj_is_hidden(spoolman_box));
    REQUIRE_FALSE(lv_obj_is_hidden(registry_box));
    CHECK_FALSE(lv_obj_has_state(registry_box, LV_STATE_CHECKED));
    if (archive) {
        lv_obj_add_state(registry_box, LV_STATE_CHECKED);
        lv_obj_send_event(registry_box, LV_EVENT_VALUE_CHANGED, nullptr);
    }
    helix::test::answer_top_modal("btn_primary");
    settle();

    CHECK(local_spool_in(2) == 0);
    CHECK(producer.registry()["spool_3"].value("archived", false) == archive);
    close_editor_overlay();
}

TEST_CASE_METHOD(RegistryEditorFixture, "closing the spool list while its load is out is safe",
                 "[local_spools][ams_edit_overlay]") {
    hold = true;
    REQUIRE(open_list(1));
    REQUIRE_FALSE(held.empty());
    helix::nav::go_back();
    settle();
    // The list answers after the screen went away.
    hold = false;
    for (auto& run : std::exchange(held, {})) {
        run();
    }
    settle();
    CHECK(local_spool_in(1) == 0);
}

TEST_CASE_METHOD(RegistryEditorFixture,
                 "a spool added by hand is made in the registry and linked to the lane",
                 "[local_spools][ams_edit_overlay]") {
    REQUIRE(open_list(1));
    tap(list().get_panel(), "btn_add_spool");
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    REQUIRE(access.is_new());
    REQUIRE(access.pick_dropdown("dropdown_material", "PETG"));
    SlotInfo form = access.working_info();
    // Without a color nothing is written.
    form.color_rgb = kAmsDefaultSlotColor;
    access.set_working_info(form);
    const json untouched = producer.registry();
    access.call_handle_save();
    settle();
    CHECK(producer.registry() == untouched);
    CHECK(local_spool_in(1) == 0);

    form.color_rgb = 0x2E7BE6;
    access.set_working_info(form);

    const int before = spools_in_registry();
    access.call_handle_save();
    settle();

    REQUIRE(spools_in_registry() == before + 1);
    const int made = local_spool_in(1);
    REQUIRE(made > 0);
    const json& record = producer.registry()["spool_" + std::to_string(made)];
    CHECK(record["filament"]["material"] == "PETG");
    CHECK(record["filament"]["color_hex"] == "2E7BE6");
    // A full spool of the default size, in the lane and in the record.
    CHECK(record["initial_weight"].get<double>() == 1000.0);
    CHECK(backend->get_slot_info(1).remaining_weight_g == Catch::Approx(1000.0f));
    CHECK(producer.registry()["lanes"].value(helix::registry_lane_name(1), "") ==
          std::to_string(made));
}

TEST_CASE_METHOD(RegistryEditorFixture, "the spool panel adds a registry spool that no lane holds",
                 "[local_spools][ams_edit_overlay]") {
    SpoolmanPanel panel;
    panel.init_subjects();
    panel.register_callbacks();
    REQUIRE(panel.create(test_screen()) != nullptr);
    panel.on_activate();
    settle();
    lv_obj_t* list = lv_obj_find_by_name(panel.get_panel(), "spool_list");
    const auto listed_rows = [list] {
        int rows = 0;
        for (uint32_t i = 0; i < lv_obj_get_child_count(list); ++i) {
            lv_obj_t* child = lv_obj_get_child(list, i);
            rows += !lv_obj_is_hidden(child) && lv_obj_get_user_data(child) != nullptr ? 1 : 0;
        }
        return rows;
    };
    const int rows_before = listed_rows();
    REQUIRE(rows_before == 5);
    const json lanes_before = producer.registry()["lanes"];
    const int before = spools_in_registry();
    helix::test::ToastLog toasts;
    REQUIRE(panel.add_spool_by_hand());
    settle();
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(access.is_new());
    REQUIRE(access.pick_dropdown("dropdown_material", "PETG"));
    SlotInfo form = access.working_info();
    form.color_rgb = 0x2E7BE6;
    access.set_working_info(form);
    access.call_handle_save();
    settle();

    // One spool is made, and no lane learns of it.
    CHECK(spools_in_registry() == before + 1);
    CHECK(producer.registry()["lanes"] == lanes_before);
    for (int slot = 0; slot < 4; ++slot) {
        CHECK(local_spool_in(slot) == 0);
    }
    // The editor is closed and the panel's list holds the new spool.
    CHECK_FALSE(NavigationManager::instance().is_panel_in_stack(overlay.get_root()));
    CHECK(listed_rows() == rows_before + 1);
    // No place was assigned, so no toast names one.
    CHECK(toasts.shown.empty());
}

namespace {

/// A lane that holds registry spool @p id, opened for editing.
struct LocalLaneEditor : RegistryEditorFixture {
    int lane = 2;
    void hold_spool(int id) {
        REQUIRE(helix::AmsState::instance()
                    .link_spool_to_slot(lane, registry_spool(id), helix::SlotEditOrigin::User)
                    .error.success());
        settle();
        REQUIRE(local_spool_in(lane) == id);
    }
    bool open_editor() {
        const bool shown = get_ams_edit_overlay().show_for_slot(
            test_screen(), lane, backend->get_slot_info(lane), nullptr);
        settle();
        return shown;
    }
    [[nodiscard]] const json& record(int id) {
        return producer.registry()["spool_" + std::to_string(id)];
    }
};

} // namespace

TEST_CASE_METHOD(LocalLaneEditor,
                 "another filament on a registry lane is not written until the person says so",
                 "[local_spools][ams_edit_overlay]") {
    hold_spool(1);
    REQUIRE(open_editor());
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    REQUIRE(access.pick_dropdown("dropdown_material", "PETG"));
    settle();
    access.call_handle_save();
    settle();
    // The question is up; nothing was written and the lane still holds its spool.
    CHECK(record(1)["filament"]["material"] == "PLA");
    CHECK(local_spool_in(lane) == 1);
    CHECK(backend->get_slot_info(lane).material == "PLA");

    // "Update spool": the record and the lane take the new filament, and the link stays.
    helix::test::answer_top_modal("btn_primary");
    settle();
    CHECK(record(1)["filament"]["material"] == "PETG");
    CHECK(local_spool_in(lane) == 1);
    CHECK(backend->get_slot_info(lane).material == "PETG");
}
