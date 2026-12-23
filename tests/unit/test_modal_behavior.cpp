// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_effects.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_pin_entry_modal.h"
#include "ui_pin_utils.h"
#include "ui_runout_guidance_modal.h"
#include "ui_spaghetti_detection_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/label_fits.h"
#include "../test_helpers/process_async_timers.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lib/lvgl/src/misc/lv_timer_private.h"
#include "platform_capabilities.h"
#include "remote_screen_settings_manager.h"

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

void press_escape(lv_obj_t* dialog) {
    lv_obj_t* backdrop = ModalStack::instance().backdrop_for(dialog);
    REQUIRE(backdrop != nullptr);
    uint32_t key = LV_KEY_ESC;
    lv_obj_send_event(backdrop, LV_EVENT_KEY, &key);
}

/// How many of a PIN pad's six dots show filled.
int filled_dots(lv_obj_t* root, const std::string& prefix) {
    int n = 0;
    for (int i = 0; i < 6; ++i) {
        const std::string name = prefix + std::to_string(i);
        n += lv_obj_get_style_bg_opa(lv_obj_find_by_name(root, name.c_str()), LV_PART_MAIN) ==
             LV_OPA_COVER;
    }
    return n;
}

std::string label_text(lv_obj_t* root, const char* name) {
    return lv_label_get_text(lv_obj_find_by_name(root, name));
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "ESC closes a print-safety modal without acting on the print",
                 "[modal][escape]") {
    int acted = 0;
    auto closes_on_escape = [this](std::unique_ptr<Modal> owned) {
        REQUIRE(Modal::show_owned(std::move(owned), test_screen()));
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        REQUIRE(dialog != nullptr);
        press_escape(dialog);
        process_lvgl(50);
        return ModalStack::instance().top_dialog() != dialog;
    };

    auto spaghetti = std::make_unique<SpaghettiDetectionModal>();
    spaghetti->set_on_abort([&] { ++acted; });
    spaghetti->set_on_resume([&] { ++acted; });
    spaghetti->set_detection("detected noodle", nullptr);
    CHECK(closes_on_escape(std::move(spaghetti)));

    auto runout = std::make_unique<RunoutGuidanceModal>();
    runout->set_on_resume([&] { ++acted; });
    runout->set_on_cancel_print([&] { ++acted; });
    CHECK(closes_on_escape(std::move(runout)));
    CHECK(acted == 0);
}

TEST_CASE_METHOD(LVGLUITestFixture, "a PIN pad opened from a PIN callback keeps the navbar covered",
                 "[modal][pin_entry][modal_covers_navbar][from_event]") {
    REQUIRE_FALSE(ui::chrome_covered());
    ui::PinEntryModal::show_pin_entry("Enter PIN", [](const std::string&) {
        ui::PinEntryModal::show_pin_entry("Confirm PIN",
                                          [](const std::string&) { return std::string(); });
        return std::string();
    });
    REQUIRE(ui::chrome_covered());
    lv_obj_t* first_close = lv_obj_find_by_name(lv_screen_active(), "pin_close_btn");
    REQUIRE(first_close != nullptr);

    // Cancelling the first pad opens the second; the closing pad's button then answers nothing.
    lv_obj_send_event(first_close, LV_EVENT_CLICKED, nullptr);
    lv_obj_send_event(first_close, LV_EVENT_CLICKED, nullptr);
    process_lvgl(50);
    CHECK(ui::chrome_covered());

    ui::PinEntryModal::dismiss();
    process_lvgl(50);
    CHECK_FALSE(ui::chrome_covered());
}

TEST_CASE_METHOD(LVGLUITestFixture, "two PIN pads show their own dots and error line",
                 "[modal][pin_entry]") {
    struct Pad {
        const char* component;
        const char* dot_prefix;
        const char* error_label;
    };
    for (const Pad& pad : {Pad{"pin_entry_modal", "pin_dot_", "pin_error_label"},
                           Pad{"lock_screen", "lock_dot_", "lock_error_label"}}) {
        CAPTURE(pad.component);
        ui::PinDisplay first("test_pin");
        ui::PinDisplay second("test_pin");
        auto* a =
            static_cast<lv_obj_t*>(lv_xml_create(test_screen(), pad.component, first.attrs()));
        auto* b =
            static_cast<lv_obj_t*>(lv_xml_create(test_screen(), pad.component, second.attrs()));
        REQUIRE(a != nullptr);
        REQUIRE(b != nullptr);
        auto filled = [&pad](lv_obj_t* root) { return filled_dots(root, pad.dot_prefix); };
        auto error = [&pad](lv_obj_t* root) { return label_text(root, pad.error_label); };

        first.set_digit_count(3);
        first.show_error("Wrong PIN");
        CHECK(filled(a) == 3);
        CHECK(error(a) == "Wrong PIN");
        CHECK(filled(b) == 0);
        CHECK(error(b) == " ");

        second.set_digit_count(6);
        first.hide_error();
        CHECK(filled(a) == 3);
        CHECK(filled(b) == 6);
        CHECK(error(a) == " ");

        lv_obj_delete(a);
        lv_obj_delete(b);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "the PIN pad's dots and error line follow its keys",
                 "[modal][pin_entry]") {
    std::string entered;
    ui::PinEntryModal::show_pin_entry("Enter PIN", [&entered](const std::string& pin) {
        entered = pin;
        return std::string("Wrong PIN");
    });
    lv_obj_t* screen = lv_screen_active();
    auto press = [screen](const char* name) {
        lv_obj_t* key = lv_obj_find_by_name(screen, name);
        REQUIRE(key != nullptr);
        lv_obj_send_event(key, LV_EVENT_CLICKED, nullptr);
    };
    for (const char* key : {"pin_digit_1", "pin_digit_9", "pin_digit_0", "pin_digit_4"}) {
        press(key);
    }
    CHECK(filled_dots(screen, "pin_dot_") == 4);
    press("pin_confirm");
    CHECK(entered == "1904");
    // A rejected PIN clears the dots and says why.
    CHECK(filled_dots(screen, "pin_dot_") == 0);
    CHECK(label_text(screen, "pin_error_label") == "Wrong PIN"); // the callback's own return
    helix::test::require_label_fits(lv_obj_find_by_name(screen, "pin_error_label"),
                                    "pin error line");

    ui::PinEntryModal::dismiss();
    process_lvgl(50);
}

// Modal::on_dismissed() fires for every close no button answered, and
//        ModalStack covers the navbar chrome exactly while a covering modal is
//        visible.

namespace {

/// Counts dismissals; every button hook keeps Modal's default.
class CountingModal : public Modal {
  public:
    const char* get_name() const override {
        return "Counting";
    }
    const char* component_name() const override {
        return "modal_dialog";
    }
    using Modal::on_cancel;
    using Modal::on_ok;
    using Modal::on_quaternary;
    using Modal::on_quinary;
    using Modal::on_senary;
    using Modal::on_tertiary;

    int dismissed = 0;

  protected:
    void on_dismissed() override {
        ++dismissed;
    }
};

void settle(LVGLTestFixture& fx) {
    fx.process_lvgl(400);
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "a default button hook is an answer, not a dismissal",
                 "[modal][dismiss][on_dismissed]") {
    struct Button {
        const char* name;
        void (CountingModal::*press)();
    };
    const Button buttons[] = {
        {"ok", &CountingModal::on_ok},
        {"cancel", &CountingModal::on_cancel},
        {"tertiary", &CountingModal::on_tertiary},
        {"quaternary", &CountingModal::on_quaternary},
        {"quinary", &CountingModal::on_quinary},
        {"senary", &CountingModal::on_senary},
    };
    for (const Button& button : buttons) {
        CAPTURE(button.name);
        CountingModal modal;
        REQUIRE(modal.show(test_screen()));
        (modal.*button.press)();
        CHECK_FALSE(modal.is_visible());
        CHECK(modal.dismissed == 0);
        settle(*this);
    }
}

// Modals and overlays are siblings on the active screen, so z-order is child
// order. An overlay pushed while a modal is up must still sit below it.

namespace {

class LayeringFx : public LVGLUITestFixture {
  public:
    std::array<lv_obj_t*, kUiPanelCount> panels{};

    LayeringFx() {
        DisplaySettingsManager::instance().set_animations_enabled(false);
        for (auto& p : panels)
            p = lv_obj_create(lv_screen_active());
        NavigationManager::instance().set_panels(panels.data());
    }
    ~LayeringFx() override {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(100);
        DisplaySettingsManager::instance().set_animations_enabled(true);
    }

    lv_obj_t* push_overlay() {
        lv_obj_t* overlay = lv_obj_create(lv_screen_active());
        NavigationManager::instance().register_overlay_instance(overlay, nullptr);
        NavigationManager::instance().push_overlay(overlay);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(500);
        return overlay;
    }
};

} // namespace

TEST_CASE_METHOD(LayeringFx, "push_overlay keeps stacked modals in their order",
                 "[modal][layering]") {
    lv_obj_t* first = helix::ui::modal_alert("First", "Message");
    lv_obj_t* second = helix::ui::modal_alert("Second", "Message");
    REQUIRE(first != nullptr);
    REQUIRE(second != nullptr);
    lv_obj_t* lower = ModalStack::instance().backdrop_for(first);
    lv_obj_t* upper = ModalStack::instance().backdrop_for(second);

    lv_obj_t* overlay = push_overlay();
    CHECK(lv_obj_get_index(lower) > lv_obj_get_index(overlay));
    CHECK(lv_obj_get_index(upper) > lv_obj_get_index(lower));
}

// A modal's entrance and exit fade the full-screen backdrop and scale the
// dialog through a transform layer on every frame. The limited tiers show and
// remove the modal in its final state instead.

using helix::PlatformTier;

namespace {
constexpr const char* kTestComponent = "print_cancel_confirm_modal";

/// An owned modal records whether its widget tree was already deleted when its
/// destructor ran; a destructor that touches its widgets needs them alive.
bool g_tree_deleted = false;
int g_destroyed = 0;
bool g_tree_deleted_at_dtor = false;

class TreeOrderModal : public Modal {
  public:
    ~TreeOrderModal() override {
        ++g_destroyed;
        g_tree_deleted_at_dtor = g_tree_deleted;
    }
    const char* get_name() const override {
        return "TreeOrderModal";
    }
    const char* component_name() const override {
        return kTestComponent;
    }
    void on_show() override {
        lv_obj_add_event_cb(
            dialog(), [](lv_event_t*) { g_tree_deleted = true; }, LV_EVENT_DELETE, nullptr);
    }
};

/// Fires the ready one-shot timers (lv_async_call, lv_obj_delete_async) without
/// draining the UpdateQueue first. On the device a fresh one-shot sits at the
/// head of LVGL's timer list and runs before the queue's own timer; the test
/// pump drains the queue first, which would hide an instance-after-tree order.
void fire_one_shots_before_queue() {
    for (int safety = 0; safety < 100; ++safety) {
        lv_timer_t* t = lv_timer_get_next(nullptr);
        while (t && !(t->repeat_count > 0 && t->period == 0 && t->timer_cb && !t->paused))
            t = lv_timer_get_next(t);
        if (!t)
            return;
        helix::test::fire_timer_once(t);
    }
}

struct TierScope {
    lv_subject_t* tier = lv_xml_get_subject(nullptr, "platform_tier");
    int saved_tier = 0;
    bool saved_anims = helix::DisplaySettingsManager::instance().get_animations_enabled();

    explicit TierScope(PlatformTier t, bool animations = true) {
        REQUIRE(tier != nullptr);
        saved_tier = lv_subject_get_int(tier);
        lv_subject_set_int(tier, static_cast<int>(t));
        helix::DisplaySettingsManager::instance().set_animations_enabled(animations);
    }
    ~TierScope() {
        lv_anim_delete_all();
        ModalStack::instance().clear();
        lv_subject_set_int(tier, saved_tier);
        helix::DisplaySettingsManager::instance().set_animations_enabled(saved_anims);
        helix::ui::UpdateQueue::instance().drain();
    }
};
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "modal: the capable tier still animates entrance and exit",
                 "[modal][modal_tier][platform_tier]") {
    TierScope scope(PlatformTier::STANDARD);
    lv_obj_t* dialog = Modal::show(kTestComponent);
    REQUIRE(dialog != nullptr);
    lv_obj_t* backdrop = ModalStack::instance().backdrop_for(dialog);
    REQUIRE(backdrop != nullptr);

    CHECK(lv_obj_get_style_transform_scale_x(dialog, LV_PART_MAIN) < LV_SCALE_NONE);
    CHECK(lv_anim_get(dialog, nullptr) != nullptr);
    CHECK(lv_anim_get(backdrop, nullptr) != nullptr);

    Modal::hide(dialog);
    CHECK(ModalStack::instance().is_exiting(backdrop));
    CHECK(lv_anim_get(backdrop, nullptr) != nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture, "modal: an immediate exit frees the owned instance first",
                 "[modal][modal_tier][platform_tier]") {
    auto [tier, animations] =
        GENERATE(std::pair{PlatformTier::EMBEDDED, true}, std::pair{PlatformTier::STANDARD, false});
    TierScope scope(tier, animations);
    g_tree_deleted = false;
    g_destroyed = 0;
    g_tree_deleted_at_dtor = true;

    REQUIRE(Modal::show_owned(std::make_unique<TreeOrderModal>(), test_screen()));
    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);

    Modal::hide(dialog);
    fire_one_shots_before_queue();
    for (int i = 0; i < 5 && (g_destroyed == 0 || !g_tree_deleted); ++i) {
        process_lvgl(20);
    }
    REQUIRE(g_destroyed == 1);
    REQUIRE(g_tree_deleted);
    CHECK_FALSE(g_tree_deleted_at_dtor);
    CHECK(ModalStack::instance().stack_empty());
}
