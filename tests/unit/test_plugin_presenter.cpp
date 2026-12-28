// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Plugin surfaces wait for app covers, one plugin's dialog at a time, and a
// plugin never waits on its own dialog.

#if HELIX_HAS_PLUGINS

#include "ui_modal.h"
#include "ui_presentation_gate.h"

#include "../lvgl_ui_test_fixture.h"
#include "action_prompt_manager.h"
#include "app_globals.h"
#include "display_settings_manager.h"
#include "plugin_presenter.h"
#include "printer_state.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::plugin::PluginPresenter;
using helix::plugin::SurfaceKind;

namespace {

constexpr const char* MODAL = "print_cancel_confirm_modal";

class PresenterFx : public LVGLUITestFixture {
  public:
    std::vector<std::string> events;
    bool wake_locks = false;
    bool locked = false;

    PresenterFx() {
        DisplaySettingsManager::instance().set_animations_enabled(false);
    }
    ~PresenterFx() override {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(100);
        DisplaySettingsManager::instance().set_animations_enabled(true);
    }

    void seam(PluginPresenter& p) {
        p.set_covers_source([this] {
            auto c = helix::ui::current_app_covers();
            c.lock_screen = locked;
            return c;
        });
        p.set_wake([this] {
            events.push_back("wake");
            if (wake_locks)
                locked = true;
        });
    }

    /// A present step that opens a dialog tagged with @p plugin, like PluginDialog does.
    PluginPresenter::PresentFn dialog_for(const std::string& plugin, lv_obj_t** out = nullptr) {
        return [this, plugin, out] {
            lv_obj_t* d = Modal::show(MODAL);
            ModalStack::instance().set_tag(ModalStack::instance().backdrop_for(d), plugin);
            if (out)
                *out = d;
            events.push_back("open " + plugin);
            return d != nullptr;
        };
    }
    PluginPresenter::CancelFn cancelled(const std::string& plugin) {
        return [this, plugin] { events.push_back("cancel " + plugin); };
    }
    void close(lv_obj_t* dialog) {
        Modal::hide(dialog);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(500);
    }
    bool saw(const std::string& e) const {
        return std::find(events.begin(), events.end(), e) != events.end();
    }
};

} // namespace

TEST_CASE_METHOD(PresenterFx, "a plugin's own confirm presents over its own dialog",
                 "[plugin][presenter]") {
    PluginPresenter p;
    seam(p);
    p.request("a", SurfaceKind::Dialog, dialog_for("a"), cancelled("a"));
    p.request("b", SurfaceKind::Dialog, dialog_for("b"), cancelled("b"));
    const int own = p.request("a", SurfaceKind::Confirm, dialog_for("a"), cancelled("a"));
    CHECK_FALSE(p.is_queued(own));
    CHECK(std::count(events.begin(), events.end(), "open a") == 2);

    // The hold to recalibrate closes dialogs: never a paused print's, nor a printer prompt.
    using helix::ui::dialogs_hold_off_touch_calibration;
    get_printer_state().init_subjects(false);
    CHECK_FALSE(dialogs_hold_off_touch_calibration());
    get_printer_state().update_from_status({{"print_stats", {{"state", "paused"}}}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(dialogs_hold_off_touch_calibration());
    get_printer_state().update_from_status({{"print_stats", {{"state", "standby"}}}});
    helix::ui::UpdateQueue::instance().drain();
    helix::ActionPromptManager prompt;
    helix::ActionPromptManager::set_instance(&prompt);
    prompt.process_line("// action:prompt_begin Runout");
    prompt.process_line("// action:prompt_show");
    CHECK(dialogs_hold_off_touch_calibration());
    helix::ActionPromptManager::set_instance(nullptr);
}

TEST_CASE_METHOD(PresenterFx, "withdraw on a queued request runs cancelled, never present",
                 "[plugin][presenter]") {
    PluginPresenter p;
    seam(p);
    lv_obj_t* app = Modal::show(MODAL);
    const int t = p.request("a", SurfaceKind::Dialog, dialog_for("a"), cancelled("a"));
    CHECK(p.withdraw(t));
    CHECK(saw("cancel a"));
    close(app);
    CHECK_FALSE(saw("open a"));
}

TEST_CASE_METHOD(PresenterFx, "drop_plugin runs nothing", "[plugin][presenter]") {
    PluginPresenter p;
    seam(p);
    lv_obj_t* app = Modal::show(MODAL);
    p.request("a", SurfaceKind::Dialog, dialog_for("a"), cancelled("a"));
    CHECK(p.queued_dialogs("a") == 1);
    p.drop_plugin("a");
    CHECK(p.queued_dialogs("a") == 0);
    close(app);
    CHECK(events.empty());
}

TEST_CASE_METHOD(PresenterFx, "wake that engages auto-lock keeps the request queued",
                 "[plugin][presenter]") {
    PluginPresenter p;
    seam(p);
    wake_locks = true;
    const int t = p.request("a", SurfaceKind::Dialog, dialog_for("a"), cancelled("a"));
    CHECK(p.is_queued(t));
    CHECK_FALSE(saw("open a"));

    wake_locks = false;
    locked = false; // unlocked
    process_lvgl(500);
    CHECK(saw("open a"));
}

#endif // HELIX_HAS_PLUGINS
