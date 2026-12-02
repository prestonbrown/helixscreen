// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_recovery_hub_block.cpp
 * @brief The fault dialog's card for a load the hub refused (#2186): Load and Resume
 *        waits on the hub reading clear, and the jog moves the lane in the hub.
 */

#include "../lvgl_ui_test_fixture.h"
#include "ams_backend_mock.h"
#include "ams_lane_move.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "error_event.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "recovery_hub_block.h"
#include "recovery_modal_presenter.h"

#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::HubBlockState;

namespace {

/// A filament system that can jog a lane, with a hub reading the test sets.
class HubMoverBackend : public helix::AmsBackendMock, public helix::ILaneMove {
  public:
    HubMoverBackend() : AmsBackendMock(4) {}

    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::ILaneMove>()) {
            return static_cast<helix::ILaneMove*>(this);
        }
        return AmsBackendMock::capability(tag);
    }

    helix::AmsError move_lane(int slot_index, float distance_mm) override {
        moves.emplace_back(slot_index, distance_mm);
        return helix::AmsErrorHelper::success();
    }

    [[nodiscard]] std::optional<bool> hub_holds_filament(int slot_index) const override {
        read_lane = slot_index;
        return hub;
    }

    std::optional<bool> hub = true;
    mutable int read_lane = -1;
    std::vector<std::pair<int, float>> moves;
};

helix::ErrorEvent hub_blocked_event() {
    helix::ErrorEvent e;
    e.source = helix::ErrorSource::AFC;
    e.severity = helix::ErrorSeverity::CRITICAL;
    e.title = "Filament System Error";
    e.detail = "lane3 couldn't load: lane2's filament is still in the hub.";
    e.recovery_actions = {
        {"Load T2 and Resume", "T2\nRESUME", "afc::load_and_resume", "primary", true},
        {"Eject lane2", "LANE_UNLOAD LANE=lane2", "afc::lane_unload", ""},
        {"Recover", "AFC_RESET", "afc::reset", "danger"},
    };
    e.hub_blocked = helix::HubBlockedLoad{2, 1, "lane2", "The hub is clear. lane3 can load now."};
    return e;
}

bool primary_disabled() {
    lv_obj_t* btn = lv_obj_find_by_name(lv_screen_active(), "btn_primary");
    REQUIRE(btn != nullptr);
    return lv_obj_has_state(btn, LV_STATE_DISABLED);
}

bool shown(const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(lv_screen_active(), name);
    REQUIRE(obj != nullptr);
    return !lv_obj_is_hidden(obj);
}

struct BackendScope {
    explicit BackendScope(std::unique_ptr<HubMoverBackend> b) : backend(b.get()) {
        helix::AmsState::instance().set_backend(std::move(b));
    }
    ~BackendScope() {
        helix::AmsState::instance().set_backend(nullptr);
    }
    HubMoverBackend* backend;
};

} // namespace

TEST_CASE("Hub block: Load and Resume waits on the hub reading clear", "[hub_blocked]") {
    CHECK_FALSE(helix::ui::hub_block_load_enabled(HubBlockState::Filament));
    CHECK(helix::ui::hub_block_load_enabled(HubBlockState::Clear));
    // A hub with no reading never holds the load: the user judges it by eye.
    CHECK(helix::ui::hub_block_load_enabled(HubBlockState::Unread));

    CHECK(helix::ui::hub_block_state(true) == HubBlockState::Filament);
    CHECK(helix::ui::hub_block_state(false) == HubBlockState::Clear);
    CHECK(helix::ui::hub_block_state(std::nullopt) == HubBlockState::Unread);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Hub block: the dialog holds the load until the hub clears",
                 "[hub_blocked][modal]") {
    BackendScope scope(std::make_unique<HubMoverBackend>());
    helix::ui::RecoveryModalPresenter presenter(api());
    presenter.present(hub_blocked_event());
    process_lvgl(20);
    REQUIRE(presenter.is_visible());

    // The hub is read for the lane that could not load.
    CHECK(scope.backend->read_lane == 2);
    CHECK(shown("hub_lane_card"));
    CHECK(shown("hub_jog_row"));
    CHECK(shown("hub_state_filament"));
    CHECK_FALSE(shown("hub_state_clear"));
    CHECK(primary_disabled());

    scope.backend->hub = false;
    helix::AmsState::instance().bump_data_revision();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(20);
    CHECK_FALSE(primary_disabled());
    CHECK(shown("hub_state_clear"));
    CHECK(shown("dialog_message_hub_clear"));
    CHECK_FALSE(shown("dialog_message"));

    presenter.dismiss();
    process_lvgl(20);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Hub block: the jog moves the lane in the hub by the step",
                 "[hub_blocked][modal]") {
    BackendScope scope(std::make_unique<HubMoverBackend>());
    helix::ui::RecoveryModalPresenter presenter(api());
    presenter.present(hub_blocked_event());
    process_lvgl(20);
    REQUIRE(presenter.is_visible());

    lv_obj_t* retract = lv_obj_find_by_name(lv_screen_active(), "btn_hub_retract");
    lv_obj_t* feed = lv_obj_find_by_name(lv_screen_active(), "btn_hub_feed");
    lv_obj_t* step20 = lv_obj_find_by_name(lv_screen_active(), "zo_step_2");
    REQUIRE(retract != nullptr);
    REQUIRE(feed != nullptr);
    REQUIRE(step20 != nullptr);

    lv_obj_send_event(retract, LV_EVENT_CLICKED, nullptr);
    lv_obj_send_event(step20, LV_EVENT_CLICKED, nullptr);
    lv_obj_send_event(feed, LV_EVENT_CLICKED, nullptr);

    REQUIRE(scope.backend->moves.size() == 2);
    CHECK(scope.backend->moves[0] == std::make_pair(1, -10.0f));
    CHECK(scope.backend->moves[1] == std::make_pair(1, 20.0f));
    // The jog leaves the dialog up.
    CHECK(presenter.is_visible());

    presenter.dismiss();
    process_lvgl(20);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Hub block: an ordinary fault shows no hub card",
                 "[hub_blocked][modal]") {
    BackendScope scope(std::make_unique<HubMoverBackend>());
    helix::ui::RecoveryModalPresenter presenter(api());
    helix::ErrorEvent e = hub_blocked_event();
    e.hub_blocked.reset();
    presenter.present(e);
    process_lvgl(20);
    REQUIRE(presenter.is_visible());

    CHECK_FALSE(shown("hub_lane_card"));
    CHECK_FALSE(primary_disabled());

    presenter.dismiss();
    process_lvgl(20);
}
