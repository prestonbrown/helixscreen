// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/subject.h"
#include "lvgl/lvgl.h"
#include "subject_managed_panel.h"
#include "wizard_step.h"

namespace helix::wizard {

/// Wizard page for how HelixScreen looks: UI size, theme and dark mode. Theme and
/// dark mode share their subject and callback with the settings overlay that owns
/// them; the UI size row is the Settings > Display row, except that a pick which
/// changes the size the app is running at makes Next restart the app and reopen the
/// wizard on the page after this one (take_pending_restart()).
class WizardAppearanceStep : public Step {
  public:
    StepId id() const override {
        return StepId::Appearance;
    }
    const char* component_name() const override {
        return "wizard_appearance";
    }
    const char* log_name() const override {
        return "WizardAppearance";
    }

    WizardAppearanceStep() = default;
    WizardAppearanceStep(const WizardAppearanceStep&) = delete;
    WizardAppearanceStep& operator=(const WizardAppearanceStep&) = delete;

    /// Every row is a global setting, so a printer added later skips the page.
    bool should_skip(const StepContext& ctx) const override {
        return ctx.is_subsequent_printer;
    }

    void init_subjects() override;
    void register_callbacks() override;
    lv_obj_t* create(lv_obj_t* parent) override;
    void cleanup() override;

    /// Save the theme at @p index and redraw every screen in it.
    static void apply_theme_by_index(int index);

    /// Whether the stored UI size differs from the one the app is drawing at, on a
    /// platform that can restart itself.
    static bool ui_scale_needs_restart();

    /// A UI size pick: store it, then show or hide the restart note.
    void on_ui_scale_picked(int index);

    /// When the UI size needs a restart, stores @p next as the step to reopen on and
    /// asks the app to restart.
    bool restarts_instead_of_leaving(StepId next) override;

  private:
    void refresh_restart_note();

    lv_obj_t* root_ = nullptr;
    SubjectManager subjects_;
    helix::Subject show_ui_scale_{};
    helix::Subject scale_restart_{};
};

WizardAppearanceStep* get_wizard_appearance_step();

} // namespace helix::wizard
