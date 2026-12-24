// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// How an ActionPromptModal closes: an empty-gcode button is a dismiss that sends
// nothing (#1172), and every close the owner did not ask for reaches the dismiss
// callback, which is how a firmware prompt closed on screen gets ended.

#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "action_prompt_manager.h"
#include "action_prompt_modal.h"
#include "display_settings_manager.h"

#include <functional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

class DismissFixture : public LVGLUITestFixture {
  public:
    DismissFixture() {
        prev_animations_ = helix::DisplaySettingsManager::instance().get_animations_enabled();
        helix::DisplaySettingsManager::instance().set_animations_enabled(false);
        modal_.set_gcode_callback([this](const std::string& g) { sent_.push_back(g); });
        modal_.set_dismiss_callback(
            [this](helix::PromptCloseKind kind) { dismissals_.push_back(kind); });
    }
    ~DismissFixture() override {
        helix::DisplaySettingsManager::instance().set_animations_enabled(prev_animations_);
    }

    /// Depth-first search for the nth shown lv_button in the dialog tree. The
    /// modal's buttons are nameless, so type + order is the only handle; the
    /// frame's hidden header close button is skipped.
    lv_obj_t* nth_button(size_t n) {
        std::vector<lv_obj_t*> found;
        std::function<void(lv_obj_t*)> walk = [&](lv_obj_t* node) {
            if (!node || lv_obj_is_hidden(node))
                return;
            if (lv_obj_check_type(node, &lv_button_class))
                found.push_back(node);
            uint32_t count = lv_obj_get_child_count(node);
            for (uint32_t i = 0; i < count; ++i)
                walk(lv_obj_get_child(node, i));
        };
        walk(modal_.dialog());
        return n < found.size() ? found[n] : nullptr;
    }

    helix::ui::ActionPromptModal modal_;
    std::vector<std::string> sent_;
    std::vector<helix::PromptCloseKind> dismissals_; ///< One entry per dismiss callback
    bool prev_animations_ = true;
};

helix::PromptData two_button_prompt() {
    helix::PromptData data;
    data.title = "Printer Error";
    data.text_lines.push_back("Unattributed fault");

    helix::PromptButton resume;
    resume.label = "Resume";
    resume.gcode = "RESUME";
    data.buttons.push_back(std::move(resume));

    // The dismiss affordance: a label, deliberately no gcode.
    helix::PromptButton dismiss;
    dismiss.label = "OK";
    data.buttons.push_back(std::move(dismiss));

    return data;
}

} // namespace

TEST_CASE_METHOD(DismissFixture, "each way to close sends its gcode and reports its kind",
                 "[action_prompt][1172][dismiss][ui_integration]") {
    using helix::PromptCloseKind;
    struct Row {
        const char* name;
        int button;              ///< 0 = Resume, 1 = OK (no gcode), -1 = closed by `reason`
        ModalCloseReason reason; ///< used when button is -1
        std::vector<std::string> sent;
        PromptCloseKind kind;
    };
    const auto none = ModalCloseReason::External;
    // In order on one modal: the OK row follows a gcode send, which must not leak into it.
    const Row rows[] = {
        {"button with gcode", 0, none, {"RESUME"}, PromptCloseKind::ButtonWithGcode},
        // `OK` is a label, not a command.
        {"button without gcode", 1, none, {}, PromptCloseKind::ButtonWithoutGcode},
        {"backdrop tap", -1, ModalCloseReason::BackdropTap, {}, PromptCloseKind::UserDismiss},
        {"ESC", -1, ModalCloseReason::EscKey, {}, PromptCloseKind::UserDismiss},
        {"hot reload", -1, ModalCloseReason::HotReload, {}, PromptCloseKind::HotReload},
        {"external", -1, ModalCloseReason::External, {}, PromptCloseKind::External},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        sent_.clear();
        dismissals_.clear();
        REQUIRE(modal_.show_prompt(test_screen(), two_button_prompt()));
        if (row.button >= 0) {
            lv_obj_t* button = nth_button(static_cast<size_t>(row.button));
            REQUIRE(button != nullptr);
            lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
        } else {
            modal_.hide(row.reason);
        }
        process_lvgl(40);
        CHECK_FALSE(modal_.is_visible());
        CHECK(sent_ == row.sent);
        CHECK(dismissals_ == std::vector<PromptCloseKind>{row.kind});
    }

    // The owner's own hide is not a dismissal, and replacing the content hides the old
    // dialog too.
    dismissals_.clear();
    REQUIRE(modal_.show_prompt(test_screen(), two_button_prompt()));
    modal_.hide();
    process_lvgl(40);
    REQUIRE(modal_.show_prompt(test_screen(), two_button_prompt()));
    REQUIRE(modal_.show_prompt(test_screen(), two_button_prompt()));
    modal_.hide();
    process_lvgl(40);
    CHECK(dismissals_.empty());
}
