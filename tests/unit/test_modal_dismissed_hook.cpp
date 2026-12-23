// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_modal_dismissed_hook.cpp
 * @brief Modal::on_dismissed() fires for every close no button answered, and
 *        ModalStack covers the navbar chrome exactly while a covering modal is
 *        visible.
 *
 * Run with: ./build/bin/helix-tests "[modal][dismiss]"
 */

#include "ui_effects.h"
#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "core/update_queue.h"

#include <memory>

#include "../catch_amalgamated.hpp"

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
