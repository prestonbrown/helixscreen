// SPDX-License-Identifier: GPL-3.0-or-later
//
// The lane editor on a printer without Spoolman: its spool list is the local registry's, a
// pick links the spool and tells the owner, a spool in another lane moves, and a spool added
// by hand lands in the registry, against the contract's producer (LanetagMockProducer).

#include "ui_panel_spoolman.h"

#include "../test_helpers/ams_edit_overlay_view_access.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/toast_log.h"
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
            AmsEditOverlayViewTestAccess(overlay).drop_completion();
            close_editor_overlay();
        }
        helix::detach_local_spool_links();
        helix::detach_registry_source();
        st::controller().detach();
    }

    /// Open the editor on lane @p slot at its spool list.
    bool open_picker(int slot) {
        auto& overlay = get_ams_edit_overlay();
        const bool shown = overlay.show_for_slot(
            test_screen(), slot, backend->get_slot_info(slot), nullptr,
            [this](const AmsEditOverlay::EditResult& r) { commit_like_consumer(r); },
            /*open_on_picker=*/true);
        UpdateQueue::instance().drain();
        process_lvgl(10);
        return shown;
    }
    void settle() {
        for (int i = 0; i < 4; ++i) {
            UpdateQueue::instance().drain();
            process_lvgl(10);
        }
    }
    /// The registry spool lane @p slot holds, 0 for none.
    int local_spool_in(int slot) {
        return backend->get_slot_info(slot).local_spool_id;
    }
    /// The picker row of registry spool @p id.
    size_t row_of(AmsEditOverlayViewTestAccess& access, const std::string& id) {
        for (size_t i = 0; i < access.picker_row_count(); ++i) {
            if (access.picker_row_detail(i).find("#" + id) == 0) {
                return i;
            }
        }
        FAIL("spool #" << id << " is not listed");
        return 0;
    }
};

} // namespace

TEST_CASE_METHOD(RegistryEditorFixture,
                 "the lane editor lists the registry's spools when there is no Spoolman",
                 "[local_spools][ams_edit_overlay]") {
    REQUIRE(open_picker(1));
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    // Five spools are not archived; the archived sixth is not offered.
    CHECK(access.picker_row_count() == 5);
    CHECK(access.picker_state() == 2);
    CHECK_NOTHROW(row_of(access, "1"));
}

TEST_CASE_METHOD(RegistryEditorFixture,
                 "picking a registry spool links the lane and tells the owner",
                 "[local_spools][ams_edit_overlay]") {
    REQUIRE(open_picker(2));
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    const size_t row = row_of(access, "3");
    access.call_row_use(row);
    settle();

    CHECK(local_spool_in(2) == 3);
    CHECK(backend->get_slot_info(2).spoolman_id == 0);
    const std::string lane = helix::registry_lane_name(2);
    REQUIRE_FALSE(lane.empty());
    CHECK(producer.registry()["lanes"].value(lane, "") == "3");
}

TEST_CASE_METHOD(RegistryEditorFixture, "a registry spool picked right after Clear Lane is linked",
                 "[local_spools][ams_edit_overlay]") {
    backend->force_slot_status(2, SlotStatus::UNKNOWN); // a lane with no presence sensor
    REQUIRE(open_picker(2));
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    access.call_row_use(row_of(access, "3"));
    settle();
    REQUIRE(local_spool_in(2) == 3);
    process_lvgl(400);

    REQUIRE(open_picker(2));
    access.call_handle_back();
    REQUIRE(access.page() == AmsEditOverlay::kPageSummary);
    access.clear_lane();
    settle();
    REQUIRE(local_spool_in(2) == 0);
    access.click("btn_choose_spool");
    settle();
    access.call_row_use(row_of(access, "1"));
    settle();
    CHECK(local_spool_in(2) == 1);
    CHECK(producer.registry()["lanes"].value(helix::registry_lane_name(2), "") == "1");
}

TEST_CASE_METHOD(RegistryEditorFixture,
                 "a spool another lane holds is shown there, and picking it moves it",
                 "[local_spools][ams_edit_overlay]") {
    auto& ams = helix::AmsState::instance();
    {
        REQUIRE(open_picker(0));
        AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
        access.call_row_use(row_of(access, "3"));
        settle();
        REQUIRE(local_spool_in(0) == 3);
    }
    (void)ams;
    REQUIRE(open_picker(3));
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    const size_t row = row_of(access, "3");
    // The row names the lane that holds the spool.
    CHECK(access.picker_row_detail(row).find("in ") != std::string::npos);

    access.call_row_use(row);
    settle();
    CHECK(local_spool_in(3) == 3);
    CHECK(local_spool_in(0) == 0);
    CHECK(producer.registry()["lanes"].value(helix::registry_lane_name(3), "") == "3");
    CHECK(producer.registry()["lanes"].value(helix::registry_lane_name(0), "") == "");
}

TEST_CASE_METHOD(RegistryEditorFixture,
                 "Clear Lane on a registry spool offers to archive it there, and only on a tick",
                 "[local_spools][ams_edit_overlay][clear_spool]") {
    {
        REQUIRE(open_picker(2));
        AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
        access.call_row_use(row_of(access, "3"));
        settle();
        REQUIRE(local_spool_in(2) == 3);
        close_editor_overlay();
    }
    const bool archive = GENERATE(false, true);
    CAPTURE(archive);

    REQUIRE(get_ams_edit_overlay().show_for_slot(
        test_screen(), 2, backend->get_slot_info(2), nullptr,
        [this](const AmsEditOverlay::EditResult& r) { commit_like_consumer(r); }));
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

TEST_CASE_METHOD(RegistryEditorFixture, "closing the editor while its spool list is out is safe",
                 "[local_spools][ams_edit_overlay]") {
    hold = true;
    REQUIRE(open_picker(1));
    REQUIRE_FALSE(held.empty());
    close_editor_overlay();
    // The list answers after the editor went away.
    hold = false;
    for (auto& run : std::exchange(held, {})) {
        run();
    }
    settle();
    SUCCEED();
}

TEST_CASE_METHOD(RegistryEditorFixture,
                 "a spool added by hand is made in the registry and linked to the lane",
                 "[local_spools][ams_edit_overlay]") {
    REQUIRE(open_picker(1));
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    access.call_add_new_spool();
    settle();
    REQUIRE(access.adding() == 1);
    REQUIRE(access.pick_dropdown("dropdown_material", "PETG"));
    SlotInfo form = access.working_info();
    form.color_rgb = 0x2E7BE6;
    access.set_working_info(form);

    const auto spools_in_registry = [this] {
        int n = 0;
        for (auto it = producer.registry().begin(); it != producer.registry().end(); ++it) {
            n += it.key().rfind("spool_", 0) == 0;
        }
        return n;
    };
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

TEST_CASE_METHOD(RegistryEditorFixture, "a spool with no color is not made",
                 "[local_spools][ams_edit_overlay]") {
    REQUIRE(open_picker(1));
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    access.call_add_new_spool();
    settle();
    REQUIRE(access.pick_dropdown("dropdown_material", "PETG"));
    SlotInfo form = access.working_info();
    form.color_rgb = kAmsDefaultSlotColor;
    access.set_working_info(form);

    const json before = producer.registry();
    access.call_handle_save();
    settle();
    CHECK(producer.registry() == before);
    CHECK(local_spool_in(1) == 0);
}

TEST_CASE_METHOD(RegistryEditorFixture, "the spool panel adds a registry spool that no lane holds",
                 "[local_spools][ams_edit_overlay]") {
    SpoolmanPanel panel;
    panel.init_subjects();
    panel.register_callbacks();
    REQUIRE(panel.create(test_screen()) != nullptr);
    panel.on_activate();
    settle();
    // The header offers Add on a source that creates spools by hand.
    CHECK_FALSE(lv_obj_is_hidden(lv_obj_find_by_name(panel.get_panel(), "btn_add_spool")));

    const auto spool_count = [this] {
        int n = 0;
        for (auto it = producer.registry().begin(); it != producer.registry().end(); ++it) {
            n += it.key().rfind("spool_", 0) == 0;
        }
        return n;
    };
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
    const int before = spool_count();
    helix::test::ToastLog toasts;
    REQUIRE(panel.add_spool_by_hand());
    settle();
    auto& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access(overlay);
    REQUIRE(access.adding() == 1);
    REQUIRE(access.pick_dropdown("dropdown_material", "PETG"));
    SlotInfo form = access.working_info();
    form.color_rgb = 0x2E7BE6;
    access.set_working_info(form);
    access.call_handle_save();
    settle();

    // One spool is made, and no lane learns of it.
    CHECK(spool_count() == before + 1);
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
        const auto* record = helix::registry_spool_source()->held().find(id);
        if (record == nullptr) {
            helix::registry_spool_source()->list([](helix::SpoolListing) {},
                                                 [](const std::string&) {});
            record = helix::registry_spool_source()->held().find(id);
        }
        REQUIRE(record != nullptr);
        REQUIRE(helix::AmsState::instance()
                    .link_spool_to_slot(lane, record->info, helix::SlotEditOrigin::User)
                    .error.success());
        settle();
        REQUIRE(local_spool_in(lane) == id);
    }
    bool open_editor() {
        const bool shown = get_ams_edit_overlay().show_for_slot(
            test_screen(), lane, backend->get_slot_info(lane), nullptr,
            [this](const AmsEditOverlay::EditResult& r) { commit_like_consumer(r); });
        settle();
        return shown;
    }
    [[nodiscard]] const json& record(int id) {
        return producer.registry()["spool_" + std::to_string(id)];
    }
};

} // namespace

TEST_CASE_METHOD(LocalLaneEditor,
                 "a weight edit on a lane holding a registry spool is written to the record",
                 "[local_spools][ams_edit_overlay]") {
    hold_spool(1);
    REQUIRE(record(1)["used_weight"].get<double>() == 340.0);
    REQUIRE(open_editor());
    AmsEditOverlayViewTestAccess access(get_ams_edit_overlay());
    access.confirm_weight(560.0f);
    settle();

    // The owner works the used weight out from what is left: 660 - 100 = 560 left.
    CHECK(record(1)["used_weight"].get<double>() == Catch::Approx(440.0));
    CHECK(local_spool_in(lane) == 1);
    CHECK(backend->get_slot_info(lane).remaining_weight_g == Catch::Approx(560.0f).margin(1.0));
}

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
