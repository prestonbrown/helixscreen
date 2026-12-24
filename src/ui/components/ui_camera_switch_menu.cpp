// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_camera_switch_menu.h"

#if HELIX_HAS_CAMERA

#include "ui_context_menu.h"
#include "ui_picker_option_row.h"

#include "app_globals.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"
#include "webcam_selection.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace helix::ui {

namespace {

constexpr const char* kCameraChoice = "camera_switch_choice";

/// Every named camera, the shown one lit, the unavailable ones disabled.
class CameraSwitchMenu : public ContextMenu {
    HELIX_CONTEXT_MENU_KIND(CameraSwitchMenu)

  public:
    void show(const std::vector<WebcamInfo>& cams, const std::string& shown, lv_obj_t* button,
              std::function<void(const std::string&)> pick) {
        choices_ = webcam::camera_choices(cams);
        shown_ = shown;
        set_action_callback([this, pick = std::move(pick)](int action, int /*item*/) {
            if (action >= 0 && static_cast<size_t>(action) < choices_.size()) {
                pick(choices_[static_cast<size_t>(action)].name);
            }
        });
        show_below_widget(lv_screen_active(), button);
    }

  protected:
    const char* xml_component_name() const override {
        return "camera_switch_menu";
    }
    CardWidth card_width() const override {
        return {50, 160, 0, true, 80};
    }
    int32_t content_width() const override {
        return widest_row_;
    }

    void on_created(lv_obj_t* /*backdrop*/) override {
        lv_obj_t* list = find_required(menu(), "camera_list", "CameraSwitchMenu");
        if (!list) {
            return;
        }
        lv_obj_set_style_max_height(list, screen_height_pct(60), 0);
        std::vector<std::pair<lv_obj_t*, std::string>> rows;
        const std::string row_height =
            std::to_string(std::max(theme_manager_get_spacing("touch_target_min"),
                                    theme_manager_get_spacing("button_height")));
        for (size_t i = 0; i < choices_.size(); ++i) {
            const auto& choice = choices_[i];
            const char* note = choice.note == webcam::CameraNote::Unavailable ? lv_tr("Unavailable")
                               : choice.note == webcam::CameraNote::SnapshotOnly
                                   ? lv_tr("Snapshot only")
                                   : "";
            const int index = static_cast<int>(i);
            lv_obj_t* row =
                create_picker_option_row(list, choice.name.c_str(), kCameraChoice, index,
                                         [this, index] { dispatch_action(index); },
                                         {"value", note, "height", row_height.c_str()});
            if (!row) {
                continue;
            }
            if (choice.note == webcam::CameraNote::Unavailable) {
                lv_obj_add_state(row, LV_STATE_DISABLED);
            }
            rows.emplace_back(row, choice.name);
        }
        const auto shown = std::find_if(choices_.begin(), choices_.end(),
                                        [this](const auto& c) { return c.name == shown_; });
        set_choice(kCameraChoice,
                   shown == choices_.end() ? -1 : static_cast<int>(shown - choices_.begin()));

        lv_obj_update_layout(card());
        widest_row_ = 0;
        for (const auto& [row, name] : rows) {
            widest_row_ = std::max(
                widest_row_,
                row_width_for_text(row, lv_obj_find_by_name(row, "option_label"), name.c_str()));
        }
    }

  private:
    std::vector<webcam::CameraChoice> choices_;
    std::string shown_;
    int32_t widest_row_ = 0;
};

CameraSwitchMenu& switch_menu() {
    // Never freed: it can be asked to hide after static destructors have run.
    static auto* menu = new CameraSwitchMenu();
    return *menu;
}

} // namespace

void switch_camera(const std::string& shown, lv_obj_t* button,
                   std::function<void(const std::string& camera)> pick) {
    const auto& cams = get_printer_state().capabilities_state().get_webcams();
    const webcam::CameraStep step = webcam::next_camera(cams, shown);
    if (step.kind == webcam::CameraStep::Kind::Flip) {
        pick(step.to);
    } else if (step.kind == webcam::CameraStep::Kind::List) {
        switch_menu().show(cams, shown, button, std::move(pick));
    }
}

void hide_camera_switch_menu() {
    switch_menu().hide();
}

} // namespace helix::ui

#endif // HELIX_HAS_CAMERA
