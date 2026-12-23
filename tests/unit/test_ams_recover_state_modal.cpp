// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_recover_state_modal.h"
#include "ui_ams_selector_menu.h"
#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "test_helpers/afc_wire.h"

#include <memory>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::RecoverStateRequest;
using helix::ui::AmsRecoverStateModal;

namespace {
/// Records what the modal asks for instead of acting on it.
class RecordingMock : public helix::AmsBackendMock {
  public:
    using helix::AmsBackendMock::AmsBackendMock;
    helix::AmsError recover_with_state(const RecoverStateRequest& request) override {
        requests.push_back(request);
        return helix::AmsErrorHelper::success();
    }
    std::vector<RecoverStateRequest> requests;
};

RecordingMock* install(int slots) {
    auto mock = std::make_unique<RecordingMock>(slots);
    RecordingMock* raw = mock.get();
    helix::AmsState::instance().init_subjects(true);
    helix::AmsState::instance().set_backend(std::move(mock));
    raw->start();
    return raw;
}

void click_primary() {
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_t* btn = lv_obj_find_by_name(dialog, "btn_primary");
    REQUIRE(btn != nullptr);
    lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "Recover state modal sends the pre-filled gate on confirm",
                 "[ams][recover_state]") {
    RecordingMock* mock = install(4);
    const int current = mock->get_system_info().current_slot;

    REQUIRE(AmsRecoverStateModal::show_owned());
    CHECK(ModalStack::instance().top_component_name() == "ams_recover_state_modal");
    click_primary();
    process_lvgl(20);

    REQUIRE(mock->requests.size() == 1);
    CHECK(mock->requests[0].slot == (current >= 0 ? current : -1));
    CHECK_FALSE(mock->requests[0].loaded.has_value());
    helix::AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Recover state modal sends nothing to a backend it never saw",
                 "[ams][recover_state]") {
    install(4);
    REQUIRE(AmsRecoverStateModal::show_owned());

    // The rows were built for a 4-gate system; a 6-gate one replaced it.
    RecordingMock* replacement = install(6);
    click_primary();
    process_lvgl(20);

    CHECK(replacement->requests.empty());
    CHECK(ModalStack::instance().top_component_name() != "ams_recover_state_modal");
    helix::AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Selector-menu Recover opens the modal when the backend can take it",
                 "[ams][recover_state]") {
    install(4);
    helix::ui::ams_dispatch_selector_action(helix::ui::AmsSelectorMenu::SelectorAction::RECOVER);
    process_lvgl(20);
    CHECK(ModalStack::instance().top_component_name() == "ams_recover_state_modal");
    helix::AmsState::instance().set_backend(nullptr);
}
