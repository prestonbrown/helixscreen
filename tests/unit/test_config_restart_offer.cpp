// SPDX-License-Identifier: GPL-3.0-or-later
// The Klipper restart offered after the plugin edited printer.cfg is never one
// that restarts over a running job.

#include "ui_config_restart_offer.h"
#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_restart_offer_scope.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

struct OfferFx : LVGLUITestFixture {
    ConfigRestartOfferScope scope;
    int restarts = 0;

    OfferFx() {
        helix::ui::modal_init_subjects();
        helix::ui::set_config_edit_restart_action([this] { ++restarts; });
    }
    ~OfferFx() override {
        set_lifecycle(PrintState::Idle);
        helix::ui::UpdateQueue::instance().drain();
    }

    void set_lifecycle(PrintState state) {
        lv_subject_set_int(get_printer_state().print_state().get_print_lifecycle_subject(),
                           static_cast<int>(state));
    }
    void settle() {
        process_lvgl(50);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(50);
        helix::ui::UpdateQueue::instance().drain();
    }
    void tap_restart() {
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        REQUIRE(dialog != nullptr);
        lv_obj_t* button = lv_obj_find_by_name(dialog, "btn_primary");
        REQUIRE(button != nullptr);
        lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
        settle();
    }
};

} // namespace

TEST_CASE_METHOD(OfferFx, "the restart offer restarts Klipper when idle",
                 "[config_restart_offer]") {
    helix::ui::announce_config_edit("merged", true);
    settle();
    tap_restart();
    CHECK(restarts == 1);
}

TEST_CASE_METHOD(OfferFx, "the restart offer closes when a job takes the machine",
                 "[config_restart_offer]") {
    for (PrintState state : {PrintState::Preparing, PrintState::Printing, PrintState::Paused}) {
        helix::ui::announce_config_edit("merged", true);
        settle();
        REQUIRE(ModalStack::instance().top_dialog() != nullptr);
        set_lifecycle(state);
        settle();
        CHECK(ModalStack::instance().top_dialog() == nullptr);
        set_lifecycle(PrintState::Idle);
        settle();
    }
    CHECK(restarts == 0);
}

TEST_CASE_METHOD(OfferFx, "the restart button refuses while a job holds the machine",
                 "[config_restart_offer]") {
    helix::ui::announce_config_edit("merged", true);
    settle();
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    // The lifecycle changes and the tap lands before the close is delivered.
    set_lifecycle(PrintState::Printing);
    lv_obj_t* button = lv_obj_find_by_name(ModalStack::instance().top_dialog(), "btn_primary");
    REQUIRE(button != nullptr);
    lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
    settle();
    CHECK(restarts == 0);
}

TEST_CASE_METHOD(LVGLUITestFixture, "a test that opens an offer leaves none for the next",
                 "[config_restart_offer]") {
    helix::ui::modal_init_subjects();
    {
        ConfigRestartOfferScope scope;
        helix::ui::announce_config_edit("merged", true);
        process_lvgl(50);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    }
    process_lvgl(50);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(ModalStack::instance().top_dialog() == nullptr);

    // A fresh offer opens cleanly, and does not run the earlier test's action.
    ConfigRestartOfferScope scope;
    helix::ui::announce_config_edit("merged again", true);
    process_lvgl(50);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(ModalStack::instance().top_dialog() != nullptr);
}
