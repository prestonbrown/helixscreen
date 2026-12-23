// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Error paths suppress a second modal when the top one already shows the same
// title, read under kModalTitleWidgetName, so every dialog's XML must name its
// title that way (#1389).

#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "action_prompt_modal.h"
#include "core/update_queue.h"
#include "recovery_modal_presenter.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

class DuplicateTitleFixture : public LVGLUITestFixture {
  public:
    DuplicateTitleFixture() {
        modal_.set_gcode_callback([](const std::string&) { /* no-op */ });
    }

    helix::ui::ActionPromptModal modal_;
};

} // namespace

TEST_CASE_METHOD(DuplicateTitleFixture,
                 "Every dialog's title is reachable by the duplicate-title check",
                 "[1389][notification][modal]") {
    auto top_title = [] {
        lv_obj_t* top = helix::ui::modal_get_top();
        REQUIRE(top != nullptr);
        lv_obj_t* label = lv_obj_find_by_name(top, helix::ui::kModalTitleWidgetName);
        REQUIRE(label != nullptr);
        return std::string(lv_label_get_text(label));
    };
    auto drain = [] { helix::ui::UpdateQueue::instance().drain(); };

    // What ui_notification_error pushes.
    lv_obj_t* dialog =
        helix::ui::modal_alert("Printer Error", "Move out of range", ModalSeverity::Error, "OK");
    drain();
    REQUIRE(dialog != nullptr);
    CHECK(top_title() == "Printer Error");
    Modal::hide(dialog);
    drain();

    helix::PromptData prompt;
    prompt.title = "Toolhead jam";
    prompt.text_lines.push_back("Clear the jam and resume.");
    helix::PromptButton resume;
    resume.label = "Resume";
    resume.gcode = "RESUME";
    prompt.buttons.push_back(resume);
    prompt.severity = "error";
    REQUIRE(modal_.show_prompt(test_screen(), prompt));
    drain();
    CHECK(top_title() == "Toolhead jam");
    modal_.hide();
    drain();

    helix::ui::RecoveryModalPresenter presenter(nullptr);
    helix::ErrorEvent e;
    e.severity = helix::ErrorSeverity::CRITICAL;
    e.title = "Filament tangle";
    e.detail = "Clear it and resume.";
    e.recovery_actions = {{"Resume", "RESUME", "t::resume", "primary"}};
    presenter.present(e);
    drain();
    REQUIRE(presenter.is_visible());
    CHECK(top_title() == "Filament tangle");
    presenter.dismiss();
    drain();
}
