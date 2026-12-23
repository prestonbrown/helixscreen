// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_modal_owner_teardown.cpp
 * @brief ModalStack owner tracking and the teardown every way of closing a modal runs
 *
 * Modal has two hide overloads with different semantics: the instance
 * Modal::hide() runs the full teardown (lifetime invalidation, user_data
 * clearing, on_hide()), the static Modal::hide(dialog) only animates the
 * widgets away. ~50 call sites reach for the static one — usually as
 * Modal::hide(Modal::get_top()) — with no idea whether the dialog on top
 * belongs to a C++ Modal instance. ModalStack therefore records the owning
 * instance for every modal shown through the instance API so the static
 * overload can delegate.
 */

#include "ui_button.h"
#include "ui_icon_codepoints.h"
#include "ui_modal.h"

#include "../test_helpers/widget_in_tree.h"
#include "async_lifetime_guard.h"
#include "core/update_queue.h"
#include "system/telemetry_manager.h"

// LVGLUITestFixture registers ALL XML components, so print_cancel_confirm_modal
// (a self-contained dialog with no subject bindings) builds its real widget
// tree here. The fixture also forces animations off, which makes modal exit
// teardown synchronous apart from the deferred widget delete.
#include "../lvgl_ui_test_fixture.h"
#include "../ui_test_utils.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// Minimal real modal component: no subject bindings, no owning C++ class.
constexpr const char* kTestComponent = "print_cancel_confirm_modal";

/// Counts on_hide() invocations so tests can prove the instance teardown ran.
class TrackingModal : public Modal {
  public:
    int hide_calls = 0;

    const char* get_name() const override {
        return "TrackingModal";
    }
    const char* component_name() const override {
        return kTestComponent;
    }
    void on_hide() override {
        ++hide_calls;
    }
};

/// Simulates a user tap on a dialog's backdrop - the dismissal path a caller
/// did not initiate. Modal::hide(dialog) is no longer one: hide() distinguishes
/// caller closes (Programmatic) from user/environment ones, so a test that
/// means "dismissed" must drive this, not a programmatic close.
void tap_backdrop(lv_obj_t* dialog) {
    lv_obj_t* backdrop = ModalStack::instance().backdrop_for(dialog);
    REQUIRE(backdrop != nullptr);
    lv_obj_send_event(backdrop, LV_EVENT_CLICKED, nullptr);
}

/// True when `backdrop` is the last (topmost) child of its parent.
bool is_foreground_child(lv_obj_t* backdrop) {
    lv_obj_t* parent = lv_obj_get_parent(backdrop);
    if (!parent) {
        return false;
    }
    uint32_t count = lv_obj_get_child_count(parent);
    return count > 0 && lv_obj_get_child(parent, count - 1) == backdrop;
}

/// A plain screen child standing in for whatever the modal was raised above.
///
/// Without it the z-order assertions are vacuous: with the fixture's animations
/// off, hiding a modal reaches safe_delete_deferred_raw(), which reparents the
/// exiting backdrop onto lv_layer_top(). The modal beneath then ends up last
/// child of the screen whether or not anything raised it. The sentinel is
/// created between the two modals, so only an actual lv_obj_move_foreground()
/// on the lower backdrop can put it back on top.
lv_obj_t* make_z_order_sentinel(lv_obj_t* screen) {
    return lv_obj_create(screen);
}

} // namespace

// Stacking: the next modal down must be raised on the delegate path too

TEST_CASE_METHOD(LVGLUITestFixture, "Closing the top modal raises the one beneath it",
                 "[modal][1230]") {
    for (const bool owned : {true, false}) {
        CAPTURE(owned);
        lv_obj_t* lower = Modal::show(kTestComponent);
        REQUIRE(lower != nullptr);
        lv_obj_t* lower_backdrop = ModalStack::instance().backdrop_for(lower);
        REQUIRE(lower_backdrop != nullptr);
        REQUIRE(make_z_order_sentinel(test_screen()) != nullptr);

        TrackingModal instance;
        lv_obj_t* upper = nullptr;
        if (owned) {
            REQUIRE(instance.show(test_screen()));
            upper = instance.dialog();
        } else {
            upper = Modal::show(kTestComponent);
        }
        REQUIRE(upper != nullptr);
        REQUIRE_FALSE(is_foreground_child(lower_backdrop));

        Modal::hide(upper);

        CHECK(instance.hide_calls == (owned ? 1 : 0));
        CHECK(is_foreground_child(lower_backdrop));
        CHECK(Modal::get_top() == lower);

        process_lvgl(50);
        Modal::hide(lower);
        process_lvgl(50);
        CHECK(ModalStack::instance().stack_empty());
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "A modal whose backdrop was deleted behind the stack stays inert",
                 "[modal][1983]") {
    auto& stack = ModalStack::instance();
    lv_obj_t* beneath = Modal::show(kTestComponent);
    lv_obj_t* above = Modal::show(kTestComponent);
    REQUIRE((beneath && above));
    lv_obj_t* above_backdrop = stack.backdrop_for(above);

    lv_obj_delete(above_backdrop);

    // The dead entry answers no query, nullptr included, and hides nothing below it.
    CHECK(stack.top_dialog() == beneath);
    CHECK(stack.dialog_for_component(kTestComponent) == beneath);
    CHECK_FALSE(stack.backdrop_for_backdrop(nullptr));
    CHECK(stack.backdrop_for(nullptr) == nullptr);
    stack.remove(nullptr);
    CHECK(stack.backdrop_for(beneath) != nullptr);
    stack.clear(); // deletes the live backdrop, skips the dead one
    CHECK(stack.stack_empty());
}

TEST_CASE_METHOD(LVGLUITestFixture, "rebuild_top hides a statically shown modal too",
                 "[modal][1230]") {
    lv_obj_t* original = Modal::show(kTestComponent);
    REQUIRE(original != nullptr);

    // A re-show cannot carry the runtime attrs or the post-show button wiring
    // the static factories attach, so hot reload closes the dialog rather than
    // bringing back a mislabelled, inert copy.
    CHECK_FALSE(Modal::rebuild_top());
    process_lvgl(50);

    CHECK(Modal::get_top() == nullptr);
    CHECK(ModalStack::instance().stack_empty());
}

// The owner-less path has to disarm its own dialog

// The buttons that matter are NOT direct children. print_cancel_confirm_modal
// mounts a modal_button_row, whose own view is an lv_obj wrapping a divider and
// an inner flex row, so btn_primary sits three levels below the dialog. Assert
// the depth explicitly so a shallow recursion cannot pass.
TEST_CASE_METHOD(LVGLUITestFixture, "Owner-less hide disarms deeply nested buttons",
                 "[modal][teardown]") {
    lv_obj_t* dialog = Modal::show("print_cancel_confirm_modal");
    REQUIRE(dialog != nullptr);
    REQUIRE(ModalStack::instance().owner_for(dialog) == nullptr);

    lv_obj_t* primary = lv_obj_find_by_name(dialog, "btn_primary");
    REQUIRE(primary != nullptr);

    // Prove this component really does nest the button below grandchild depth,
    // so the assertion below exercises deep recursion rather than depth 1 or 2.
    int depth = 0;
    for (lv_obj_t* p = lv_obj_get_parent(primary); p && p != dialog; p = lv_obj_get_parent(p)) {
        depth++;
    }
    REQUIRE(depth >= 2); // >= 2 ancestors between button and dialog
    REQUIRE(lv_obj_is_clickable(primary));

    Modal::hide(dialog);

    REQUIRE(helix::test::widget_in_tree(primary));
    CHECK_FALSE(lv_obj_is_clickable(primary));

    process_lvgl(50);
    CHECK(ModalStack::instance().stack_empty());
}

// Clearing CLICKABLE only stops a NEW press. LVGL dispatches LV_EVENT_CLICKED on
// release to the object captured at press time, gated on LV_STATE_DISABLED and
// not on the flag, so a finger already down when the modal closes would still
// fire the confirm callback on lift-off.
//
// The first half of this test is a known-positive: it drives a full press and
// release through the virtual indev and REQUIREs the callback fired. Without it
// a mis-aimed press (wrong coordinates, dialog still mid-entrance-animation)
// would make the real assertion below pass for the wrong reason - removing
// lv_indev_reset would not turn it red. modal_confirm closes itself on a press,
// so that press consumes the dialog and the held-press half below raises a
// fresh one.
TEST_CASE_METHOD(LVGLUITestFixture, "A press held across hide does not fire the confirm callback",
                 "[modal][teardown]") {
    helix::ui::modal_init_subjects();
    UITest::init(test_screen());

    int confirms = 0;
    auto show_delete_dialog = [&]() -> lv_obj_t* {
        lv_obj_t* dialog = helix::ui::modal_confirm(
            "Delete Page", "Remove this page and all its widgets?", ModalSeverity::Warning,
            "Delete", [&confirms]() { ++confirms; });
        REQUIRE(dialog != nullptr);

        // Let the entrance animation finish before measuring -
        // kModalEntranceDurationMs is 250, and coordinates taken mid-animation
        // point at a scaled dialog.
        process_lvgl(400);
        // process_lvgl() pumps timers but does not force a layout pass, and
        // without one every widget still reads back as a zero-area rect at the
        // origin - which would send the press below to (0,0) and quietly make
        // this test vacuous.
        lv_obj_update_layout(lv_screen_active());
        return dialog;
    };

    auto confirm_button_center = [](lv_obj_t* dialog) {
        lv_obj_t* primary = lv_obj_find_by_name(dialog, "btn_primary");
        REQUIRE(primary != nullptr);
        lv_area_t coords;
        lv_obj_get_coords(primary, &coords);
        return std::pair{coords.x1 + lv_area_get_width(&coords) / 2,
                         coords.y1 + lv_area_get_height(&coords) / 2};
    };

    // Known-positive: this press/release MUST reach the callback, or everything
    // below is vacuous. It also closes the dialog, per the contract.
    {
        auto [cx, cy] = confirm_button_center(show_delete_dialog());
        REQUIRE(UITest::press_at(cx, cy));
        REQUIRE(UITest::release());
        process_lvgl(50);
        REQUIRE(confirms == 1);
    }

    // Now the real case. Finger down on the confirm button...
    lv_obj_t* dialog = show_delete_dialog();
    auto [cx, cy] = confirm_button_center(dialog);
    REQUIRE(UITest::press_at(cx, cy));

    // ...modal torn down underneath it (an emergency-stop state change, the
    // remote-control server clearing modals, a hot-reload rebuild)...
    Modal::hide(dialog);

    // ...finger lifts. The press was captured before the teardown, so LVGL will
    // still deliver CLICKED to it unless disarm_tree dropped the captured object.
    REQUIRE(UITest::release());
    process_lvgl(50);

    CHECK(confirms == 1); // still 1, not 2

    UITest::cleanup();
    process_lvgl(50);
}

// Which callback a close runs (#1379, #1380, #1383)

namespace {

enum class Close { ConfirmButton, CancelButton, Escape, Backdrop, CallerHide, HotReload };

void send_click(lv_obj_t* dialog, const char* button) {
    lv_obj_t* widget = lv_obj_find_by_name(dialog, button);
    REQUIRE(widget != nullptr);
    lv_obj_send_event(widget, LV_EVENT_CLICKED, nullptr);
}

} // namespace

// The callbacks' lifetime tie

// The dialog outlives its exit animation, so a capture whose owner dies first is a
// use-after-free. The owner token is checked when a callback actually fires, which
// is what makes a `this` capture safe to hand to modal_confirm().
TEST_CASE_METHOD(LVGLUITestFixture, "A dead owner token suppresses every callback, a live one none",
                 "[modal][teardown][1379][1383]") {
    helix::ui::modal_init_subjects();

    struct Row {
        const char* name;
        bool alert;
        Close close;
    };
    const Row rows[] = {
        {"confirm", false, Close::ConfirmButton},
        {"cancel", false, Close::CancelButton},
        {"dismiss", false, Close::Backdrop},
        {"alert", true, Close::ConfirmButton},
    };
    for (const Row& row : rows) {
        for (const bool alive : {false, true}) {
            CAPTURE(row.name, alive);
            int ran = 0;
            const auto count = [&ran] { ++ran; };
            auto guard = std::make_unique<helix::AsyncLifetimeGuard>();
            lv_obj_t* dialog = nullptr;
            if (row.alert) {
                helix::ui::AlertOptions opts;
                opts.owner_token = guard->token();
                dialog = helix::ui::modal_alert("Heads up", "Something happened",
                                                ModalSeverity::Info, "OK", count, opts);
            } else {
                helix::ui::ConfirmOptions opts;
                opts.owner_token = guard->token();
                opts.on_cancel = count;
                opts.on_dismiss = count;
                dialog = helix::ui::modal_confirm("Delete Page", "Remove this page?",
                                                  ModalSeverity::Warning, "Delete", count, opts);
            }
            REQUIRE(dialog != nullptr);

            if (!alive) {
                guard.reset(); // the owner dies with the dialog still on screen
            }
            if (row.close == Close::Backdrop) {
                tap_backdrop(dialog);
            } else {
                send_click(dialog,
                           row.close == Close::CancelButton ? "btn_secondary" : "btn_primary");
            }
            process_lvgl(50);

            CHECK(ran == (alive ? 1 : 0));
            CHECK(ModalStack::instance().stack_empty()); // the dialog still closes
        }
    }
}

// on_hide() runs mid-teardown: the stack entry has been un-owned but is not yet
// marked exiting. Invoking caller code there lets the natural "clear my handle
// and make sure it's closed" shape (ui_print_start_controller.cpp does exactly
// this) re-enter Modal::hide on the SAME backdrop, which then finds the entry
// present, un-owned and not exiting, and runs a second full teardown - two
// animate_exit calls on one object, and with animations off two deferred
// deletes. Deferring the callback to the next tick closes that window: by the
// time it runs, the entry is exiting and the reentrant hide is a no-op.
TEST_CASE_METHOD(LVGLUITestFixture, "A dismissal callback may close its own dialog",
                 "[modal][teardown][1379]") {
    helix::ui::modal_init_subjects();

    lv_obj_t* handle = nullptr;
    int dismissed = 0;
    lv_obj_t* top_when_dismissed = nullptr;
    bool top_was_captured = false;

    helix::ui::ConfirmOptions opts;
    opts.on_dismiss = [&]() {
        ++dismissed;
        // Deferral is what makes the reentrant call below safe, and this is the
        // observable difference: by the time a DEFERRED callback runs, the
        // dialog is already marked exiting, so it is no longer the top modal
        // and a reentrant hide cannot target it. Fired synchronously from
        // on_hide() it would still be top - which is precisely the window
        // where a second full teardown lands on the same backdrop.
        top_when_dismissed = Modal::get_top();
        top_was_captured = true;
        if (handle) {
            helix::ui::modal_hide(handle);
            handle = nullptr;
        }
    };
    handle = helix::ui::modal_confirm("Delete Page", "Remove this page?", ModalSeverity::Warning,
                                      "Delete", nullptr, opts);
    REQUIRE(handle != nullptr);

    tap_backdrop(handle);
    process_lvgl(50);

    CHECK(dismissed == 1);
    REQUIRE(top_was_captured);
    // The load-bearing assertion: the dialog was NOT the top modal when the
    // callback ran, so its reentrant hide had nothing to re-tear-down.
    CHECK(top_when_dismissed == nullptr);
    CHECK(ModalStack::instance().stack_empty());
    CHECK(Modal::get_top() == nullptr);
}
