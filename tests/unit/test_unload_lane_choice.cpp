// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_sidebar.h"
#include "ui_bed_drying_modal.h"
#include "ui_filament_runout_handler.h"
#include "ui_filament_slot_picker.h"
#include "ui_unload_lane_choice.h"

#include "../test_fixtures.h"
#include "../test_helpers/widget_in_tree.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_state.h"
#include "bed_drying_controller.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "test_helpers/ad5x_ifs_test_access.h"
#include "test_helpers/ams_sidebar_xml.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/filament_runout_handler_test_access.h"
#include "test_helpers/filament_sensor_widget_test_access.h"
#include "test_helpers/modal_answer.h"
#include "theme_manager.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsState;

namespace {

helix::AvailableSlot slot(int index, int backend = 0) {
    helix::AvailableSlot s{};
    s.slot_index = index;
    s.backend_index = backend;
    s.material = "PLA";
    s.is_empty = false;
    s.current_tool_mapping = -1;
    return s;
}

} // namespace

namespace {

/// The standalone IFS module with filament in the head that no lane claims,
/// recording what it would send.
class UnaccountedModuleBackend : public helix::test::StartedBackend<helix::AmsBackendAd5xIfs> {
  public:
    UnaccountedModuleBackend() {
        fire_status(nlohmann::json{{"ifs",
                                    {{"connected", true},
                                     {"error", nullptr},
                                     {"channel_count", 4},
                                     {"state", 5},
                                     {"activity", "ready"},
                                     {"activity_channel", 0},
                                     {"active_channel", 0},
                                     {"loaded_channels", {1, 2, 3, 4}},
                                     {"moving_channels", nlohmann::json::array()},
                                     {"pending_insert_channels", nlohmann::json::array()},
                                     {"params", nlohmann::json::object()}}}});
        helix::Ad5xIfsTestAccess::set_head_switch(*this, true, true);
        helix::Ad5xIfsTestAccess::set_head_filament(*this, true);
        helix::Ad5xIfsTestAccess::set_zcolor_supported(*this, false);
    }

    std::vector<std::string> sent;

    helix::AmsError execute_gcode(const std::string& gcode) override {
        sent.push_back(gcode);
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError execute_gcode(const std::string& gcode,
                                  helix::SharedCallback<void()>) override {
        sent.push_back(gcode);
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()>,
                                  helix::SharedCallback<void(const MoonrakerError&)>,
                                  bool) override {
        sent.push_back(gcode);
        return helix::AmsErrorHelper::success();
    }
    bool toolhead_homed() const override {
        return true;
    }
};

struct UnloadLaneSidebarFixture : public XMLTestFixture {
    UnloadLaneSidebarFixture() {
        auto owned = std::make_unique<UnaccountedModuleBackend>();
        backend_ = owned.get();
        AmsState::instance().set_backend(std::move(owned));
        AmsState::instance().init_subjects(true);
        AmsState::instance().sync_from_backend();

        helix::test::register_ams_sidebar_xml();
        panel_ = lv_obj_create(test_screen());
        const char* attrs[] = {"name", "ams_operation_sidebar", nullptr};
        REQUIRE(lv_xml_create(panel_, "ams_sidebar", attrs) != nullptr);
        sidebar_ = std::make_unique<helix::ui::AmsOperationSidebar>(state());
        REQUIRE(sidebar_->setup(panel_));
    }

    ~UnloadLaneSidebarFixture() override {
        sidebar_.reset();
        if (panel_ && helix::test::widget_in_tree(panel_)) {
            lv_obj_delete(panel_);
        }
        helix::ui::UpdateQueue::instance().drain();
        AmsState::instance().set_backend(nullptr);
    }

    UnaccountedModuleBackend* backend_ = nullptr;
    std::unique_ptr<helix::ui::AmsOperationSidebar> sidebar_;
    lv_obj_t* panel_ = nullptr;
};

} // namespace

namespace {

lv_obj_t* find_on_screen(const char* name) {
    return lv_obj_find_by_name(lv_screen_active(), name);
}

void tap(lv_obj_t* obj) {
    REQUIRE(obj != nullptr);
    lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
}

} // namespace

TEST_CASE_METHOD(UnloadLaneSidebarFixture,
                 "The lane picker offers the lanes, an extruder-only clear and Cancel",
                 "[ams][1324]") {
    std::vector<int> chosen;
    REQUIRE(helix::ui::choose_unload_lane(backend_, lv_obj_find_by_name(panel_, "btn_unload"),
                                          [&chosen](int slot) { chosen.push_back(slot); }));
    CHECK(ModalStack::instance().stack_empty());

    SECTION("Clear extruder only asks for the toolhead clear") {
        tap(find_on_screen("extra_choice_0"));
        CHECK(chosen == std::vector<int>{helix::kClearToolheadSlot});
    }
    SECTION("Cancel answers nothing and closes the picker") {
        tap(find_on_screen("cancel_choice"));
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(10);
        CHECK(chosen.empty());
        CHECK(find_on_screen("extra_choice_0") == nullptr);
        CHECK(backend_->sent.empty());
    }
}

TEST_CASE_METHOD(UnloadLaneSidebarFixture,
                 "The runout dialog, sensor tile and bed drying Unload ask the same question",
                 "[ams][runout][tile][bed_drying][1324]") {
    enum class Caller { Runout, Tile, Drying };
    const char* const clear = "_IFS_SENSOR_RESUME\n_IFS_CLEAR_EXTRUDER TEMP=220";
    struct Row {
        const char* name;
        Caller caller;
        bool empty_lanes; // no lane holds filament: a confirm dialog, not the picker
        const char* answer;
        const char* sends; // nullptr = nothing
    };
    // The picker's lane rows come in slot order; the first is slot 1.
    const auto row = GENERATE_COPY(values<Row>({
        {"runout cancel", Caller::Runout, false, "cancel_choice", nullptr},
        {"runout confirms the clear", Caller::Runout, true, "btn_primary", clear},
        {"tile cancel", Caller::Tile, false, "cancel_choice", nullptr},
        {"tile picks a lane", Caller::Tile, false, "filament_picker_row_0", "IFS_UNLOAD SLOT=1"},
        {"tile confirms the clear", Caller::Tile, true, "btn_primary", clear},
        {"drying cancel", Caller::Drying, false, "cancel_choice", nullptr},
        {"drying clears the extruder", Caller::Drying, false, "extra_choice_0", clear},
    }));
    INFO(row.name);
    if (row.empty_lanes) {
        backend_->fire_status(nlohmann::json{
            {"ifs", {{"loaded_channels", nlohmann::json::array()}, {"active_channel", 0}}}});
        AmsState::instance().sync_from_backend();
    }

    std::optional<helix::ui::FilamentRunoutHandler> handler;
    std::optional<helix::FilamentSensorWidget> tile;
    std::optional<helix::BedDryingController> drying;
    bool moved_on = false;
    switch (row.caller) {
    case Caller::Runout:
        handler.emplace(nullptr);
        helix::ui::FilamentRunoutHandlerTestAccess::dispatch_unload(*handler);
        break;
    case Caller::Tile:
        tile.emplace("filament");
        helix::FilamentSensorWidgetTestAccess::dispatch_unload(*tile);
        break;
    case Caller::Drying:
        drying.emplace(state(), &api(), nullptr);
        helix::ui::unload_before_drying(*drying, [&] { moved_on = true; });
        break;
    }
    CHECK(backend_->sent.empty());

    if (row.empty_lanes) {
        REQUIRE(ModalStack::instance().top_dialog() != nullptr);
        helix::test::answer_top_modal(row.answer);
    } else {
        REQUIRE(find_on_screen("extra_choice_0") != nullptr);
        tap(find_on_screen(row.answer));
    }
    if (row.sends) {
        CHECK(backend_->sent == std::vector<std::string>{row.sends});
    } else {
        CHECK(backend_->sent.empty());
        CHECK_FALSE(moved_on);
    }
}

TEST_CASE_METHOD(UnloadLaneSidebarFixture,
                 "The lane picker shows every row, Cancel included, without scrolling",
                 "[ams][1324][picker]") {
    // Four lanes plus the clear and Cancel rows: the tallest the question gets.
    REQUIRE(backend_->unload_lane_question().lanes == std::vector<int>{0, 1, 2, 3});
    REQUIRE(helix::ui::choose_unload_lane(backend_, lv_obj_find_by_name(panel_, "btn_unload"),
                                          [](int) {}));
    lv_obj_t* cancel = find_on_screen("cancel_choice");
    REQUIRE(cancel != nullptr);
    lv_obj_t* card = lv_obj_get_parent(cancel);
    lv_obj_update_layout(card);

    CHECK(lv_obj_get_scroll_bottom(card) <= 0);
    CHECK(lv_obj_get_scroll_top(card) <= 0);
    lv_area_t card_area;
    lv_obj_get_coords(card, &card_area);
    CHECK(card_area.y1 >= 0);
    CHECK(card_area.y2 < lv_display_get_vertical_resolution(lv_display_get_default()));
    lv_area_t cancel_area;
    lv_obj_get_coords(cancel, &cancel_area);
    CHECK(cancel_area.y2 <= card_area.y2);
    tap(cancel);
}

TEST_CASE_METHOD(UnloadLaneSidebarFixture,
                 "A picker row wider than the screen caps the card and ellipsizes its label",
                 "[ams][1324][picker]") {
    helix::ui::FilamentSlotPicker picker;
    helix::ui::FilamentSlotPicker::Options options;
    options.highlight_trigger = false;
    options.extra_choices = {{std::string(100, 'W')}};
    options.cancel_choice = "Cancel";
    picker.show(
        lv_screen_active(), lv_obj_find_by_name(panel_, "btn_unload"), {slot(0)},
        helix::ui::FilamentSlotPicker::Selection{},
        [](const helix::ui::FilamentSlotPicker::Selection&) {}, options);

    lv_obj_t* extra = find_on_screen("extra_choice_0");
    REQUIRE(extra != nullptr);
    lv_obj_t* card =
        lv_obj_get_parent(lv_obj_get_parent(extra)); // the rows have a list of their own
    lv_obj_update_layout(card);

    const int32_t screen_w = lv_display_get_horizontal_resolution(lv_display_get_default());
    CHECK(lv_obj_get_width(card) <= screen_w - 2 * theme_manager_get_spacing("space_md"));

    lv_obj_t* label = lv_obj_find_by_name(extra, "slot_label");
    REQUIRE(label != nullptr);
    CHECK(lv_label_get_long_mode(label) == LV_LABEL_LONG_MODE_DOTS);
    // The row's label grows to the cap, not to whatever the title leaves it.
    CHECK(lv_obj_get_width(card) == screen_w - 2 * theme_manager_get_spacing("space_md"));

    // Every lane and two more answers, as Use... asks on the largest system.
    options.extra_choices.assign(helix::kAmsMaxSlots + 2, {"lane"});
    picker.show(
        lv_screen_active(), lv_obj_find_by_name(panel_, "btn_unload"), {},
        helix::ui::FilamentSlotPicker::Selection{},
        [](const helix::ui::FilamentSlotPicker::Selection&) {}, options);
    CHECK(find_on_screen(fmt::format("extra_choice_{}", helix::kAmsMaxSlots + 1).c_str()));
    picker.hide();
}
