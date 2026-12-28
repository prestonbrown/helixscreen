// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_wizard.h"

#include "ui_error_reporting.h"
#include "ui_keyboard_manager.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_next_tick.h"
#include "ui_panel_home.h"
#include "ui_utils.h"
#include "ui_widget_ref.h"
#include "ui_wizard_ams_identify.h"
#include "ui_wizard_connection.h"
#include "ui_wizard_fan_select.h"
#include "ui_wizard_filament_sensor_select.h"
#include "ui_wizard_heater_select.h"
#include "ui_wizard_language_chooser.h"
#include "ui_wizard_led_select.h"
#include "ui_wizard_printer_identify.h"
#include "ui_wizard_summary.h"
#include "ui_wizard_telemetry.h"
#include "ui_wizard_touch_calibration.h"
#include "ui_wizard_wifi.h"

#include "ams_state.h"
#include "app_globals.h"
#include "config.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "core/timer_guard.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "first_run_tour.h"
#include "hardware_validator.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "host_identity.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "lvgl/lvgl.h"
#include "platform_info.h"
#include "printer_discovery.h"
#include "runtime_config.h"
#include "subject_managed_panel.h"
#include "system/crash_handler.h"
#include "system/subject_registry.h"
#include "system/telemetry_manager.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"
#include "wizard_config_paths.h"
#include "wizard_step.h"
#include "wizard_step_logic.h"
#include "wizard_step_registry.h"
#include "xml_registration.h"

#include <spdlog/spdlog.h>

#include <cstdio>
#include <functional>
#include <optional>
#include <vector>

using namespace helix;

// Subject declarations (static/global scope required)
static helix::Subject current_step;
static helix::Subject total_steps;
static helix::Subject wizard_title;
static helix::Subject wizard_step_text; // "Step 3 of 9", or "Step 3" while the total is unsettled
static helix::Subject wizard_is_final_step; // Int: 0=not final, 1=final (for button visibility)
static helix::Subject wizard_back_visible;
static helix::Subject wizard_back_text; // "Back", or "Cancel" on an add-printer run's first step
static helix::Subject wizard_next_text; // "Next", or "Finish" on the last step
static helix::Subject wizard_skip_text; // "Skip", or "Skip for now" on the last step

// Non-static: accessible from other wizard step files
helix::Subject connection_test_passed{}; // Global: 0=connection not validated, 1=validated or N/A
helix::Subject wizard_subtitle{};        // Global: accessible for dynamic subtitle updates
helix::Subject wizard_show_skip{};       // Global: 0=show Next, 1=show Skip (for touch calibration)

// SubjectManager for RAII cleanup of wizard subjects
static SubjectManager wizard_subjects_;

// String buffers (must be persistent)
static char wizard_title_buffer[64];
static char wizard_step_text_buffer[64];
static char wizard_subtitle_buffer[128];
static char wizard_back_text_buffer[32];
static char wizard_next_text_buffer[32];
static char wizard_skip_text_buffer[48];

// What the frame's texts were last composed from, so a language change can
// recompose them.
namespace {
struct WizardChromeState {
    int display_step = 1;
    int display_total = 1;
    bool total_visible = true;
    bool is_last_step = false;
    bool back_is_cancel = false;
};
} // namespace
static WizardChromeState g_chrome;

// Wizard container instance
static helix::ui::WidgetRef wizard_container;
// The right padding wizard_container was built with: what the content cap adds to.
static int32_t wizard_base_pad_right = 0;

// Header and footer span the screen; the step content between is capped
// (helix::apply_content_cap()). Re-run on every resize by a layout refresh hook.
static void apply_wizard_content_cap() {
    if (wizard_container) {
        helix::apply_content_cap(wizard_container, wizard_base_pad_right, /*capped=*/true);
    }
}

// Track current screen for proper cleanup (nullopt = no screen loaded yet)
static std::optional<helix::wizard::StepId> current_screen_step;

// Guard against rapid double-clicks during navigation
static bool navigating = false;

// Bumped by every screen load. A load whose drain runs another load (or the
// wizard's completion) sees it change and leaves the screen to that one.
static uint64_t s_screen_load_gen = 0;

// The step a load cleaned whose replacement screen is not built yet. A load
// run by that load's drain finds no current screen and leaves this step in its
// place, so the redirect its exit decides (PrinterIdentify's preset) still runs.
static std::optional<helix::wizard::StepId> s_left_step;

// Targeted (subset) wizard session state. Non-empty iff a targeted session is
// active — running only these steps, in this order, for hardware
// reconfiguration without re-running the full first-run wizard. When empty, all
// navigation behaves exactly as the normal first-run wizard (every subset
// branch is gated on !g_step_subset.empty()).
static std::vector<helix::wizard::StepId> g_step_subset;
static std::function<void()> g_targeted_on_complete;
/// What ui_wizard_complete_then() runs once Home is up.
static std::function<void()> g_after_complete;

namespace helix {

// Deferred one-shots armed by ui_wizard_complete(): a 500 ms runout-modal check
// and a 100 ms navigation to Home. They reach only singletons, but nothing else
// in the wizard outlives them, so they need an owner that a new wizard session
// and shutdown can tell to stand down — a dismissal or app exit inside their
// window must not fire them into state being torn down
// (prestonbrown/helixscreen#1577).
struct WizardCompletionTimers {
    lv_timer_t* runout_check_timer_ = nullptr;
    lv_timer_t* home_nav_timer_ = nullptr;

    void arm_runout_check();
    void arm_home_navigation();
    void cancel();
    ~WizardCompletionTimers();
};

static WizardCompletionTimers g_completion_timers;

} // namespace helix

void helix::WizardCompletionTimers::arm_runout_check() {
    // Re-arming must not stack a second one-shot behind a still-pending one.
    if (runout_check_timer_) {
        helix::ui::lv_timer_cancel_safe(runout_check_timer_);
        runout_check_timer_ = nullptr;
    }
    // user_data is `this` (module-static storage), so the trampoline can null
    // the member before the one-shot retires itself.
    runout_check_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<WizardCompletionTimers*>(lv_timer_get_user_data(timer));
            if (!self) {
                return;
            }
            // One-shot: LVGL deletes it immediately after this callback
            // returns. Null the member FIRST so no later cancel can touch
            // freed memory.
            self->runout_check_timer_ = nullptr;

            auto& fsm = helix::FilamentSensorManager::instance();
            if (fsm.has_real_runout() && get_runtime_config()->should_show_runout_modal()) {
                spdlog::debug("[Wizard] Deferred runout check - triggering modal");
                get_global_home_panel().trigger_idle_runout_check();
            }
        },
        500, this);
    lv_timer_set_repeat_count(runout_check_timer_, 1);
}

void helix::WizardCompletionTimers::arm_home_navigation() {
    if (home_nav_timer_) {
        helix::ui::lv_timer_cancel_safe(home_nav_timer_);
        home_nav_timer_ = nullptr;
    }
    home_nav_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<WizardCompletionTimers*>(lv_timer_get_user_data(timer));
            if (!self) {
                return;
            }
            self->home_nav_timer_ = nullptr;

            spdlog::info("[Wizard] Deferred navigation to Home panel");
            helix::nav::set_active(PanelId::Home);
            if (auto then = std::move(g_after_complete)) {
                g_after_complete = nullptr;
                // The tour is held until what this opens lets it go.
                then();
                return;
            }
            // Home is already the active panel here, so set_active() returns
            // without running on_activate(), which is the tour's only other
            // entry point. Finishing the wizard is what opens the tour's gate,
            // so this is where it gets re-checked.
            helix::tour::FirstRunTour::instance().maybe_start();
        },
        100, this);
    lv_timer_set_repeat_count(home_nav_timer_, 1);
}

void helix::WizardCompletionTimers::cancel() {
    // Neuter rather than delete: safe from inside lv_timer_handler, from the
    // destructor, and after lv_deinit() (self-guarding no-op). The cancels stay
    // inline — spelling lv_timer_cancel_safe(member) here is what keeps the
    // timer-destructor gate matching this struct; folding them behind a helper
    // would silently untrack it.
    if (runout_check_timer_) {
        helix::ui::lv_timer_cancel_safe(runout_check_timer_);
        runout_check_timer_ = nullptr;
    }
    if (home_nav_timer_) {
        helix::ui::lv_timer_cancel_safe(home_nav_timer_);
        home_nav_timer_ = nullptr;
    }
}

helix::WizardCompletionTimers::~WizardCompletionTimers() {
    // Last-resort cancel for non-static storage; with static storage this runs
    // after lv_deinit(), where lv_timer_cancel_safe() no-ops. The real shutdown
    // cancel is the one in ui_wizard_deinit_subjects().
    cancel();
}

namespace {
// A Next that lands on the Connection step while a local Moonraker is still
// starting: the current screen stays until wizard_connection_move() settles.
// Any navigation and wizard teardown cancel it.
struct ConnectionWait {
    helix::ui::LvglTimerGuard timer;
    uint32_t started = 0;
    bool discovered = false; ///< discovery had finished at the last tick
};
} // namespace
static ConnectionWait g_connection_wait;

// Index of `step` within the active subset, or -1 if not present.
static int subset_index_of(helix::wizard::StepId step) {
    for (size_t i = 0; i < g_step_subset.size(); ++i) {
        if (g_step_subset[i] == step) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// Whether Klipper answered and hardware discovery actually ran. Read from live
// hardware rather than a wizard flag: Klipper always reports at least an
// [extruder], so an empty heater list is the one unambiguous "discovery never
// ran" signal available at any point in the run, including from the two
// Connection-step escape hatches that unblock Next without it.
static bool wizard_discovery_succeeded(IMoonrakerAPI* api) {
    return api != nullptr && !api->hardware().heaters().empty();
}

// Forward declarations
static void on_back_clicked(lv_event_t* e);
static void on_wizard_key(lv_event_t* e);
static void on_next_clicked(lv_event_t* e);
static void ui_wizard_load_screen(helix::wizard::StepId step);
static void ui_wizard_cleanup_current_screen();
static void dismiss_wizard_container();
static void cancel_connection_wait();
static void publish_chrome_texts();
static const char* get_step_title_from_xml(const char* comp_name);
static const char* get_step_subtitle_from_xml(const char* comp_name);
static void ui_wizard_purge_subtree_anims(lv_obj_t* root);

// Recursively cancel every pending/in-flight animation targeting the subtree
// before the tree is destroyed. Two distinct cancellation calls are needed:
//
//   1. `lv_anim_delete(obj, NULL)` matches anims whose `var == obj`
//      (lv_anim_set_var(&a, obj)) — direct property animations.
//
//   2. `lv_obj_remove_style_all(obj)` triggers `trans_delete` per `is_trans`
//      style entry on the obj, which calls `lv_anim_delete(tr, NULL)` for
//      the matching style-transition animation. Style transitions set
//      `var = tr` (a `trans_t*`, see `lv_obj_style_create_transition` in
//      `lv_obj_style.c:465`) — `lv_anim_delete(obj, NULL)` cannot match
//      them. (1) alone leaves transition anims live, and a delayed
//      `trans_anim_start_cb` then SEGVs in `lv_obj_get_style_prop` on the
//      freed `trans_t` after the next step rebuilds the tree
//      (#871, #880, bundle XBPDDJVK on v0.99.45).
//
// Mirror `lv_obj_destructor`'s pattern: disable style refresh around the
// `remove_style_all` call so we don't kick off invalidations on widgets
// that are about to be destroyed by `lv_obj_clean` immediately after.
//
// IMPORTANT: `remove_style_all` is only safe on descendants — they're
// about to be deleted by `lv_obj_clean`. The root container itself
// SURVIVES the clean and must keep its flex/layout styles, otherwise
// the next step's widgets are added to a styleless container and the
// layout collapses. The recursion descends through children only; for
// the initial call we visit the root just for `lv_anim_delete`.
static void ui_wizard_purge_subtree_anims_recursive(lv_obj_t* obj) {
    if (!obj)
        return;
    lv_obj_enable_style_refresh(false);
    lv_obj_remove_style_all(obj);
    lv_obj_enable_style_refresh(true);
    lv_anim_delete(obj, nullptr);
    uint32_t n = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < n; ++i) {
        ui_wizard_purge_subtree_anims_recursive(lv_obj_get_child(obj, static_cast<int32_t>(i)));
    }
}

static void ui_wizard_purge_subtree_anims(lv_obj_t* root) {
    if (!root)
        return;
    // Cancel anims targeting the root itself (var == root) but DO NOT
    // strip its styles — root survives the upcoming lv_obj_clean.
    lv_anim_delete(root, nullptr);
    uint32_t n = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < n; ++i) {
        ui_wizard_purge_subtree_anims_recursive(lv_obj_get_child(root, static_cast<int32_t>(i)));
    }
}

// Async navigation: defer ui_wizard_navigate_to_step() from click handlers so
// lv_obj_clean() doesn't run inside LVGL's indev_proc_release traversal — that
// race corrupts the global event linked list and aborts in libc (#848/#843).
// The caller sets navigating=true first; the callback path clears it when
// navigate_to_step finishes.
static void schedule_navigate_to_step(helix::wizard::StepId step) {
    helix::ui::run_next_tick([step]() { ui_wizard_navigate_to_step(step); });
}

// Step Metadata (read from XML <consts>)

/**
 * Get step title from XML component's <consts> block
 *
 * Each wizard step XML file defines:
 *   <consts>
 *     <str name="step_title" value="WiFi Setup"/>
 *     <int name="step_order" value="1"/>
 *   </consts>
 *
 * This function reads step_title from the component's scope at runtime,
 * eliminating hardcoded title strings in C++. The component name comes from
 * the step registry (Step::component_name()).
 */
static const char* get_step_title_from_xml(const char* comp_name) {
    if (!comp_name) {
        return "Unknown Step";
    }

    lv_xml_component_scope_t* scope = lv_xml_component_get_scope(comp_name);
    if (!scope) {
        spdlog::warn("[Wizard] Component scope not found for '{}'", comp_name);
        return "Unknown Step";
    }

    const char* title = lv_xml_get_const(scope, "step_title");
    if (!title) {
        spdlog::warn("[Wizard] step_title not found in '{}' consts", comp_name);
        return "Unknown Step";
    }

    return title;
}

/**
 * Get step subtitle from XML component's <consts> block
 *
 * Subtitles provide contextual hints (e.g., "Skip if using Ethernet")
 * that appear below the title in the wizard header.
 */
static const char* get_step_subtitle_from_xml(const char* comp_name) {
    if (!comp_name) {
        return "";
    }

    lv_xml_component_scope_t* scope = lv_xml_component_get_scope(comp_name);
    if (!scope) {
        return "";
    }

    const char* subtitle = lv_xml_get_const(scope, "step_subtitle");
    return subtitle ? subtitle : "";
}

// Track if subjects have been initialized (to avoid double-deinit)
static bool wizard_subjects_initialized = false;

void ui_wizard_init_subjects() {
    // Idempotent: the targeted-reconfig path may call this after the first-run
    // wizard already initialized subjects. Re-initializing would re-register the
    // managed subjects (double-init). Bail out if already initialized.
    if (wizard_subjects_initialized) {
        spdlog::debug("[Wizard] Subjects already initialized; skipping re-init");
        return;
    }
    spdlog::debug("[Wizard] Initializing subjects");

    // Log the preset-driven skip plan (pre-configured printer package). The
    // actual skip decisions are recomputed at every navigation point from the
    // step registry's per-step should_skip(ctx) (see helix::wizard::build_context
    // / skip_vector), so there is no persistent skip state to seed here.
    auto* cfg = Config::get_instance();
    helix::wizard::StepContext init_ctx = helix::wizard::build_context();
    if (init_ctx.preset.first_run) {
        spdlog::info("[Wizard] Preset mode active (preset: {})", cfg->get_preset());
    } else if (init_ctx.preset.skip_hardware) {
        spdlog::info("[Wizard] Subsequent printer with preset '{}': hardware steps will be "
                     "skipped, summary shown",
                     cfg->get_preset());
    }

    UI_MANAGED_SUBJECT_INT(current_step, 1, "current_step", wizard_subjects_);
    UI_MANAGED_SUBJECT_INT(total_steps, 10, "total_steps",
                           wizard_subjects_); // 10 steps: WiFi, Connection, Printer, Heater,
                                              // Fan, AMS, LED, Filament, Input Shaper, Summary

    UI_MANAGED_SUBJECT_STRING(wizard_title, wizard_title_buffer, "Welcome", "wizard_title",
                              wizard_subjects_);
    UI_MANAGED_SUBJECT_STRING(wizard_step_text, wizard_step_text_buffer, "", "wizard_step_text",
                              wizard_subjects_);
    UI_MANAGED_SUBJECT_STRING(wizard_back_text, wizard_back_text_buffer, "Back", "wizard_back_text",
                              wizard_subjects_);
    UI_MANAGED_SUBJECT_STRING(wizard_next_text, wizard_next_text_buffer, "Next", "wizard_next_text",
                              wizard_subjects_);
    UI_MANAGED_SUBJECT_STRING(wizard_skip_text, wizard_skip_text_buffer, "Skip", "wizard_skip_text",
                              wizard_subjects_);
    UI_MANAGED_SUBJECT_INT(wizard_is_final_step, 0, "wizard_is_final_step", wizard_subjects_);
    UI_MANAGED_SUBJECT_STRING(wizard_subtitle, wizard_subtitle_buffer, "", "wizard_subtitle",
                              wizard_subjects_);

    // Initialize connection_test_passed to 1 (enabled by default for all steps)
    // Step 2 (connection) will set it to 0 until test passes
    UI_MANAGED_SUBJECT_INT(connection_test_passed, 1, "connection_test_passed", wizard_subjects_);

    // Initialize wizard_back_visible to 1 (visible by default)
    // Step navigation will hide it when at first visible step
    UI_MANAGED_SUBJECT_INT(wizard_back_visible, 1, "wizard_back_visible", wizard_subjects_);

    // Initialize wizard_show_skip to 0 (show Next by default)
    // Touch calibration step sets to 1 to show Skip button instead
    UI_MANAGED_SUBJECT_INT(wizard_show_skip, 0, "wizard_show_skip", wizard_subjects_);

    wizard_subjects_initialized = true;

    // Self-register cleanup — ensures deinit runs before lv_deinit()
    StaticPanelRegistry::instance().register_destroy("WizardSubjects", ui_wizard_deinit_subjects);

    spdlog::debug("[Wizard] Subjects initialized ({} subjects registered)",
                  wizard_subjects_.count());
}

void ui_wizard_deinit_subjects() {
    g_connection_wait.timer.reset();

    // Shutdown cancel for the completion one-shots: this runs from
    // StaticPanelRegistry::destroy_all() while LVGL is still alive, the last
    // point where an armed runout check or Home navigation can be stood down
    // before the state they reach is torn down.
    g_completion_timers.cancel();

    if (!wizard_subjects_initialized) {
        return;
    }

    // Reset screen step tracking FIRST to prevent cleanup from accessing
    // already-destroyed wizard step objects. During StaticPanelRegistry::destroy_all(),
    // step objects (registered lazily after WizardSubjects) are destroyed first in LIFO
    // order. If cleanup calls their getters, the getter re-creates the object and calls
    // register_destroy(), invalidating the destroy_all() iterator → crash.
    // The step destructors already handled their own cleanup when their unique_ptrs were reset.
    current_screen_step.reset();

    // Delete wizard container BEFORE deinitializing subjects
    // This triggers proper widget cleanup: DELETE callbacks fire
    // and remove observers from subjects while subjects are still valid.
    // Without this, shutdown while on a wizard page would leave widgets
    // with observers pointing to deinitialized subjects, causing crashes
    // in lv_deinit() when those widgets are deleted.
    if (wizard_container && lv_is_initialized()) {
        spdlog::debug("[Wizard] Deleting wizard container during deinit");
        helix::ui::safe_delete(wizard_container);
        current_screen_step.reset();
    }

    // Clear any targeted (subset) session state so a later full wizard run is
    // never accidentally treated as a subset session.
    g_step_subset.clear();
    g_targeted_on_complete = nullptr;

    wizard_subjects_.deinit_all();
    wizard_subjects_initialized = false;
    spdlog::debug("[Wizard] Subjects deinitialized");
}

// Compose the frame's texts (step counter, Back, Next, Skip) from g_chrome in the
// current language.
static void publish_chrome_texts() {
    if (!wizard_subjects_initialized) {
        return;
    }
    const std::string step_text =
        g_chrome.total_visible ? fmt::format("{} {} {} {}", lv_tr("Step"), g_chrome.display_step,
                                             lv_tr("of"), g_chrome.display_total)
                               : fmt::format("{} {}", lv_tr("Step"), g_chrome.display_step);
    lv_subject_set_string(&wizard_step_text, step_text.c_str());
    lv_subject_set_string(&wizard_back_text,
                          g_chrome.back_is_cancel ? lv_tr("Cancel") : lv_tr("Back"));
    lv_subject_set_string(&wizard_next_text,
                          g_chrome.is_last_step ? lv_tr("Finish") : lv_tr("Next"));
    lv_subject_set_string(&wizard_skip_text,
                          g_chrome.is_last_step ? lv_tr("Skip for now") : lv_tr("Skip"));
}

void ui_wizard_register_event_callbacks() {
    spdlog::debug("[Wizard] Registering event callbacks");
    lv_xml_register_event_cb(nullptr, "on_back_clicked", on_back_clicked);
    lv_xml_register_event_cb(nullptr, "on_next_clicked", on_next_clicked);
    lv_xml_register_event_cb(nullptr, "on_wizard_key", on_wizard_key);
}

lv_obj_t* ui_wizard_create(lv_obj_t* parent) {
    spdlog::debug("[Wizard] Creating wizard container");

    // A new wizard session starting inside the completion window must not have
    // the deferred Home navigation or runout check fire mid-wizard.
    g_completion_timers.cancel();

    s_left_step.reset();

    // Create wizard from XML (constants already registered)
    wizard_container = (lv_obj_t*)lv_xml_create(parent, "wizard_container", nullptr);

    if (!wizard_container) {
        spdlog::error("[Wizard] Failed to create wizard_container from XML");
        return nullptr;
    }

    // Background color applied automatically by LVGL theme (uses theme->color_card)
    // No explicit styling needed - theme patching in ui_theme.cpp handles this

    helix::nav::set_setup_screen(wizard_container);
    wizard_base_pad_right = helix::content_cap_base_pad(wizard_container);
    static const bool cap_hook_registered = [] {
        theme_manager_add_layout_refresh_hook([](lv_display_t*) { apply_wizard_content_cap(); });
        return true;
    }();
    (void)cap_hook_registered;
    apply_wizard_content_cap();

    // Update layout to ensure SIZE_CONTENT calculates correctly
    lv_obj_update_layout(wizard_container);

    spdlog::debug("[Wizard] Wizard container created successfully");
    return wizard_container;
}

const std::vector<helix::wizard::StepId>& ui_wizard_active_step_subset() {
    return g_step_subset;
}

lv_obj_t* ui_wizard_create_targeted(lv_obj_t* parent, std::vector<helix::wizard::StepId> steps,
                                    std::function<void()> on_complete) {
    g_step_subset = std::move(steps);
    g_targeted_on_complete = std::move(on_complete);
    spdlog::info("[Wizard] Creating targeted session with {} step(s)", g_step_subset.size());

    // Mark the wizard active for the duration of the targeted session (cleared
    // by dismiss_wizard_container() on completion).
    set_wizard_active(true);

    // Reuse the standard container/subject setup.
    lv_obj_t* root = ui_wizard_create(parent);

    // Navigate to the first requested step. The subset being non-empty makes the
    // Next/Back handlers and progress display honor subset order.
    if (!g_step_subset.empty()) {
        ui_wizard_navigate_to_step(g_step_subset.front());
    }
    return root;
}

void ui_wizard_navigate_to_step(helix::wizard::StepId step) {
    using helix::wizard::StepId;
    spdlog::debug("[Wizard] Navigating to step {}", helix::wizard::to_string(step));
    cancel_connection_wait();

    // When starting the wizard from the very first step, forward past any of the
    // leading steps (touch calibration, language, WiFi) that should be skipped.
    // Per-step should_skip(ctx) already folds in fbdev/already-calibrated,
    // language-already-set, Android, and subsequent-printer logic, so a single
    // wizard_next() over the live skip vector does the forwarding.
    //
    // Targeted (subset) sessions run an explicit step list and must never
    // auto-skip out of it, so this leading-step forwarding is gated off.
    if (g_step_subset.empty() && step == StepId::TouchCalibration) {
        auto ctx = helix::wizard::build_context();
        auto skips = helix::wizard::skip_vector(ctx);
        if (!skips.empty() && skips.front().id == StepId::TouchCalibration &&
            skips.front().skipped) {
            auto nxt = helix::wizard_next(StepId::TouchCalibration, skips);
            if (nxt) {
                spdlog::info("[Wizard] First step skipped; starting at {}",
                             helix::wizard::to_string(*nxt));
                step = *nxt;
            }
        }
    }

    // A forced touch step is forced once: leaving it ends that, so the progress
    // below and later wizards skip it as usual.
    if (step != StepId::TouchCalibration && current_screen_step == StepId::TouchCalibration) {
        force_touch_calibration_step(false);
    }

    const int step_idx = static_cast<int>(step);
    // The setup funnel follows full runs; a targeted reconfiguration is not one.
    if (g_step_subset.empty()) {
        TelemetryManager::instance().notify_wizard_step(helix::wizard::telemetry_key(step),
                                                        step_idx);
    }

    // Recompute the skip vector for progress + button state. should_skip(ctx)
    // queries live hardware/config state, so the vector is always current.
    auto ctx = helix::wizard::build_context();
    auto skips = helix::wizard::skip_vector(ctx);

    // Progress numbers, first/last and "previous exists" facts. In a targeted
    // (subset) session these come from the subset's own order; otherwise they
    // come from the live skip vector over the full step list (unchanged path).
    int display_step;
    int display_total;
    bool at_first_visible;
    bool is_last_step;
    bool total_visible = true;
    if (!g_step_subset.empty()) {
        int sub_idx = subset_index_of(step);
        if (sub_idx < 0) {
            sub_idx = 0;
        }
        display_step = sub_idx + 1;
        display_total = static_cast<int>(g_step_subset.size());
        at_first_visible = (sub_idx == 0);
        is_last_step = (sub_idx + 1 >= static_cast<int>(g_step_subset.size()));
    } else {
        display_step = helix::wizard_display_number(step, skips);
        display_total = helix::wizard_visible_count(skips);
        // The denominator is an estimate until the connection settles what
        // exists on this printer (AMS, sensors, and a detection-applied
        // preset all reshape the skip vector mid-run); show it only once it
        // cannot lurch.
        total_visible = helix::wizard_total_is_settled(step, skips, ctx.preset.skip_hardware,
                                                       wizard_discovery_succeeded(ctx.api));
        at_first_visible = !helix::wizard_prev(step, skips).has_value();
        is_last_step = helix::wizard_is_last(step, skips);
    }

    // Update current_step subject (internal step index for UI bindings)
    crash_handler::breadcrumb::note("wiz", "notify_current", static_cast<long>(step_idx));
    lv_subject_set_int(&current_step, step_idx);

    // Back button: visible when there is a previous non-skipped step, or when an
    // add-printer cancel callback is registered (shown as "Cancel" on step one).
    bool has_cancel = (get_wizard_cancel_callback() != nullptr);
    crash_handler::breadcrumb::note("wiz", "notify_back_vis", static_cast<long>(step_idx));
    lv_subject_set_int(&wizard_back_visible, (!at_first_visible || has_cancel) ? 1 : 0);

    // Update final step flag for button visibility binding
    crash_handler::breadcrumb::note("wiz", "notify_final", static_cast<long>(step_idx));
    lv_subject_set_int(&wizard_is_final_step, is_last_step ? 1 : 0);

    // "Cancel" replaces "Back" on the first step when add-printer cancel is available.
    g_chrome = {display_step, display_total, total_visible, is_last_step,
                at_first_visible && has_cancel};
    crash_handler::breadcrumb::note("wiz", "notify_chrome_text", static_cast<long>(step_idx));
    publish_chrome_texts();

    ui_wizard_load_screen(step);

    // Force layout update on entire wizard after screen is loaded
    if (wizard_container) {
        lv_obj_update_layout(wizard_container);
    }

    // Allow next navigation click
    navigating = false;

    spdlog::debug("[Wizard] Updated to step {} of {} (internal: {}), final: {}", display_step,
                  display_total, step_idx, is_last_step);
}

void ui_wizard_set_title(const char* title) {
    if (!title) {
        spdlog::warn("[Wizard] set_title called with nullptr, ignoring");
        return;
    }

    spdlog::debug("[Wizard] Setting title: {}", title);
    lv_subject_set_string(&wizard_title, title);
}

void ui_wizard_refresh_header_translations() {
    // Re-translate the frame's bound texts after a language change: the step's
    // title and subtitle (from its XML consts), the step counter and the
    // Back/Next/Skip captions.
    int step_idx = lv_subject_get_int(&current_step);
    helix::wizard::Step* s =
        helix::wizard::step_by_id(static_cast<helix::wizard::StepId>(step_idx));
    const char* comp_name = s ? s->component_name() : nullptr;
    const char* title = get_step_title_from_xml(comp_name);
    const char* subtitle = get_step_subtitle_from_xml(comp_name);

    lv_subject_set_string(&wizard_title, lv_tr(title));
    lv_subject_set_string(&wizard_subtitle, lv_tr(subtitle));
    publish_chrome_texts();

    spdlog::debug("[Wizard] Refreshed header translations for step {}", step_idx);
}

/// Ensure the FilamentSensorManager is populated before any filament-sensor
/// skip decision. The filament step's should_skip(ctx) reads the manager, which
/// is empty until discovery runs; the connection step's post-success burst
/// normally fills it, but jumping directly to the filament step (tests, resume)
/// can outrun that. Idempotent.
static void ui_wizard_ensure_filament_sensors_discovered() {
    auto& fsm = helix::FilamentSensorManager::instance();
    if (!fsm.get_sensors().empty()) {
        return;
    }
    IMoonrakerAPI* api = get_moonraker_api();
    if (api && api->hardware().has_filament_sensors()) {
        fsm.discover(api->hardware());
        spdlog::debug("[Wizard] Populated FilamentSensorManager for skip calculation");
    }
}

// Screen Cleanup

/**
 * Cleanup the current wizard screen before navigating to a new one
 *
 * Calls the appropriate cleanup function based on current_screen_step.
 * This ensures resources are properly released and screen pointers are reset.
 */
static void ui_wizard_cleanup_current_screen() {
    if (!current_screen_step) {
        return; // No screen loaded yet
    }

    helix::wizard::Step* s = helix::wizard::step_by_id(*current_screen_step);
    if (!s) {
        spdlog::warn("[Wizard] Unknown screen step {} during cleanup",
                     static_cast<int>(*current_screen_step));
        return;
    }
    spdlog::debug("[Wizard] Cleaning up screen for step {}", s->log_name());
    s->cleanup();
}

// Screen Loading

static void ui_wizard_load_screen(helix::wizard::StepId step) {
    using helix::wizard::StepId;
    const int step_idx = static_cast<int>(step);
    spdlog::debug("[Wizard] Loading screen for step {}", helix::wizard::to_string(step));

    helix::wizard::Step* s = helix::wizard::step_by_id(step);
    if (!s) {
        spdlog::warn("[Wizard] Invalid step {}, ignoring", step_idx);
        return;
    }

    lv_obj_t* content = lv_xml_component_get_slot(wizard_container, "wizard_content");
    if (!content) {
        spdlog::error("[Wizard] wizard_container has no wizard_content slot");
        return;
    }

    const std::optional<helix::wizard::StepId> leaving =
        current_screen_step ? current_screen_step : s_left_step;
    const int prev_idx = leaving ? static_cast<int>(*leaving) : -1;
    const uint64_t load_gen = ++s_screen_load_gen;
    lv_obj_t* const container = wizard_container;

    // Cleanup previous screen resources BEFORE clearing widgets. Freeze the
    // update queue around cleanup + drain + destroy so background-thread
    // callbacks (Moonraker WebSocket, HTTP executor) enqueued while the step
    // was running can't fire after its widgets are gone. Without this the
    // connection step's post-success burst (subscription notifications, probe/
    // LED discovery, PrinterNameSync, hardware validator) can race with
    // lv_obj_clean and corrupt the heap, manifesting as SIGABRT/std::terminate
    // in the next step's XML/subject init (#793 for WiFi, #827 for the
    // connection → printer-identify transition).
    {
        auto freeze = helix::ui::UpdateQueue::instance().scoped_freeze();
        crash_handler::breadcrumb::note("wiz", "cleanup_begin", static_cast<long>(prev_idx));
        ui_wizard_cleanup_current_screen();
        // Cleaned: a load the drain below runs must not clean this step again.
        current_screen_step.reset();
        s_left_step = leaving;
        crash_handler::breadcrumb::note("wiz", "drain_begin", static_cast<long>(step_idx));
        helix::ui::UpdateQueue::instance().drain();
        // The drained work loaded another screen, which now owns `content`, or
        // completed the wizard, which condemned it, and possibly started another.
        if (load_gen != s_screen_load_gen || wizard_container != container) {
            spdlog::debug("[Wizard] Load of step {} superseded during its drain", step_idx);
            return;
        }
        // Cancel every pending animation targeting any descendant of the wizard
        // content container before deletion. Style transitions (lv_obj_set_style_*
        // with a transition descriptor) queue animations that aren't tied to the
        // styled widget — `lv_anim_delete(obj, NULL)` in the destructor doesn't
        // catch them, so a delayed `trans_anim_start_cb` can fire on a freed
        // widget after the next step has rebuilt the tree at the same address
        // (#871).
        crash_handler::breadcrumb::note("wiz", "anim_purge", static_cast<long>(step_idx));
        ui_wizard_purge_subtree_anims(content);
        crash_handler::breadcrumb::note("wiz", "clean_begin", static_cast<long>(step_idx));
        lv_obj_clean(content);
        crash_handler::breadcrumb::note("wiz", "clean_end", static_cast<long>(step_idx));
    }
    spdlog::debug("[Wizard] Cleared wizard_content container");

    // Printer-identify step applies a preset on cleanup based on the user's pick
    // (or the auto-detection result). On a fresh install this is the first moment
    // a preset can possibly be applied — when we left the connection step no
    // preset existed yet. Rebuild the context + skip vector now (it reads the
    // freshly-written preset via Config::has_preset()) so newly-skippable
    // hardware steps collapse, then forward to the next non-skipped step if our
    // requested destination is now skipped.
    if (prev_idx == static_cast<int>(StepId::PrinterIdentify) &&
        step_idx > static_cast<int>(StepId::PrinterIdentify)) {
        auto ctx = helix::wizard::build_context();
        auto skips = helix::wizard::skip_vector(ctx);
        StepId redirected = step;
        for (const auto& entry : skips) {
            if (entry.id == redirected && entry.skipped) {
                auto nxt = helix::wizard_next(redirected, skips);
                if (!nxt) {
                    spdlog::info("[Wizard] Preset applied during printer-identify cleanup; "
                                 "no further steps, completing");
                    ui_wizard_complete();
                    return;
                }
                redirected = *nxt;
                break;
            }
        }
        if (redirected != step) {
            spdlog::info("[Wizard] Preset applied during printer-identify cleanup; redirecting "
                         "{} -> {}",
                         helix::wizard::to_string(step), helix::wizard::to_string(redirected));
            ui_wizard_navigate_to_step(redirected);
            return;
        }
    }

    // Set title and subtitle from XML metadata, translated by lv_tr().
    // Per-notify breadcrumbs pin which subject observer is faulty if #848/#843 recurs.
    const char* comp_name = s->component_name();
    const char* title = get_step_title_from_xml(comp_name);
    crash_handler::breadcrumb::note("wiz", "notify_title", static_cast<long>(step_idx));
    ui_wizard_set_title(lv_tr(title));
    const char* subtitle = get_step_subtitle_from_xml(comp_name);
    crash_handler::breadcrumb::note("wiz", "notify_subtitle", static_cast<long>(step_idx));
    lv_subject_set_string(&wizard_subtitle, lv_tr(subtitle));

    // Default Next button to enabled - steps that gate on validation (language,
    // connection, printer identify, fan select) will set it to 0 in their init
    crash_handler::breadcrumb::note("wiz", "notify_test_passed", static_cast<long>(step_idx));
    lv_subject_set_int(&connection_test_passed, 1);

    // Language step: disable Next until a language is selected (must happen before
    // create() so the gated state is set when widgets bind).
    if (step == StepId::Language) {
        lv_subject_set_int(&connection_test_passed, 0);
    }

    // Generic create path — every step exposes the same lifecycle via the registry.
    crash_handler::breadcrumb::note("wiz", "create_begin", static_cast<long>(step_idx));
    spdlog::debug("[Wizard] Creating screen for {}", s->log_name());
    s->init_subjects();
    s->register_callbacks();
    s->create(content);
    lv_obj_update_layout(content);

    // Step-specific post-create hooks that the generic path can't express.
    switch (step) {
    case StepId::Wifi:
        get_wizard_wifi_step()->init_wifi_manager();
        break;
    case StepId::PrinterIdentify:
        lv_subject_set_string(&wizard_subtitle,
                              get_wizard_printer_identify_step()->get_detection_status());
        break;
    case StepId::FilamentSensor:
        // Sensors can be discovered after screen creation (jumping directly to
        // this step outruns discovery), so refresh once more on a timer. The
        // step owns the one-shot and cancels it on cleanup and destruction.
        get_wizard_filament_sensor_select_step()->schedule_deferred_refresh();
        break;
    default:
        break;
    }
    crash_handler::breadcrumb::note("wiz", "create_end", static_cast<long>(step_idx));

    current_screen_step = step;
    s_left_step.reset();
}

// Wizard Completion

// Shared container teardown used by BOTH completion paths (DRY).
//
// Performs only the container/UI teardown that is identical between the full
// first-run completion (ui_wizard_complete) and the targeted completion
// (ui_wizard_complete_targeted): clean up the active step, dismiss the
// keyboard, async-delete the container, and clear the global active flag.
//
// It deliberately does NOT touch config flags, the hardware inventory, the
// post-wizard re-discovery, or the deferred Home navigation — those are
// completion-mode specific and remain in ui_wizard_complete().
static void dismiss_wizard_container() {
    g_connection_wait.timer.reset();
    ui_wizard_cleanup_current_screen();
    force_touch_calibration_step(false);

    // Dismiss any on-screen keyboard left over from wizard text inputs
    // (prevents stale textarea focus from wizard_connection step)
    KeyboardManager::instance().hide();

    // Delete wizard container (main UI is already created underneath)
    // SAFETY: Use lv_obj_delete_async — the Finish button that triggered this call is a
    // child of wizard_container. Synchronous delete causes use-after-free (issue #80).
    // Hide immediately so user sees the app layout underneath without waiting for async delete.
    if (wizard_container) {
        spdlog::debug("[Wizard] Hiding and deleting wizard container (async)");
        helix::nav::set_setup_screen(nullptr);
        lv_obj_set_hidden(wizard_container, true);
        lv_obj_delete_async(wizard_container);
        wizard_container = nullptr;
    }

    set_wizard_active(false);
}

std::vector<helix::wizard::StepId> ui_wizard_deferred_hardware_steps() {
    // Populate the filament manager first — the filament step's skip decision
    // reads it, and an unpopulated manager would drop the step from the offer.
    ui_wizard_ensure_filament_sensors_discovered();
    auto ctx = helix::wizard::build_context();
    return helix::wizard_deferred_hardware_steps(helix::wizard::skip_vector(ctx));
}

size_t ui_wizard_record_hardware(helix::Config* config) {
    if (!config) {
        return 0;
    }

    // Heater / fan / LED roles the user picked (or a preset supplied).
    const char* hardware_suffixes[] = {
        helix::wizard::BED_HEATER,    // "heaters/bed"
        helix::wizard::HOTEND_HEATER, // "heaters/hotend"
        helix::wizard::PART_FAN,      // "fans/part"
        helix::wizard::HOTEND_FAN,    // "fans/hotend"
        helix::wizard::LED_STRIP      // "leds/strip"
    };

    std::vector<std::string> names;
    for (const auto* suffix : hardware_suffixes) {
        std::string hw_name = config->get<std::string>(config->df() + suffix, "");
        if (!hw_name.empty() && hw_name != "None") {
            names.push_back(std::move(hw_name));
        }
    }

    {
        auto& sensor_mgr = helix::FilamentSensorManager::instance();
        auto sensors = sensor_mgr.get_sensors();
        for (const auto& sensor : sensors) {
            if (sensor.role == helix::FilamentSensorRole::RUNOUT && !sensor.klipper_name.empty()) {
                names.push_back(sensor.klipper_name);
                break;
            }
        }
    }

    // AMS, if detected. This lets the hardware validator warn if the AMS
    // disappears between sessions. Gate on the AMS step's hardware check
    // (no-arg should_skip() == "no AMS detected") rather than a tracked skip
    // flag — a preset printer that physically has an AMS still has hardware
    // worth recording.
    if (!get_wizard_ams_identify_step()->should_skip()) {
        auto& ams = AmsState::instance();
        AmsBackend* backend = ams.get_backend();
        if (backend) {
            std::string ams_hw_name = ams_type_traits(backend->get_type()).expected_hardware;
            if (!ams_hw_name.empty()) {
                names.push_back(std::move(ams_hw_name));
            }
        }
    }

    // The picks are in use; the inventory records them as seen in use, and a
    // filament system as accepted, since it stays in use only while detected.
    helix::inventory::Inventory inventory = helix::inventory::Inventory::load(*config);
    for (const auto& name : names) {
        const auto kind = helix::inventory::kind_of(name);
        if (kind && !inventory.stored(name)) {
            inventory.set(name, kind == helix::inventory::Kind::FilamentSystem
                                    ? helix::inventory::Stored::Acknowledged
                                    : helix::inventory::Stored::Seen);
            spdlog::debug("[Wizard] Recorded '{}' in the hardware inventory", name);
        }
    }
    inventory.store(*config);

    // Everything else the printer reported was on screen during setup, so none of
    // it is news at the next discovery.
    size_t discovered = 0;
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        const auto& hw = api->hardware();
        discovered = helix::inventory::discovered_items(hw).size();
        HardwareValidator::acknowledge_discovered_hardware(config, hw);
    }
    return names.size() + discovered;
}

void ui_wizard_complete() {
    spdlog::info("[Wizard] Completing wizard and transitioning to main UI");

    TelemetryManager::instance().notify_wizard_finished();

    // Any full completion ends targeted mode unconditionally (defense in depth):
    // guarantees the next wizard run is never accidentally a subset session.
    g_step_subset.clear();
    g_targeted_on_complete = nullptr;

    // 1. Mark wizard as completed in config
    Config* config = Config::get_instance();
    spdlog::debug("[Wizard] Setting wizard_completed flag");
    config->set<bool>(config->df() + "wizard_completed", true);
    // Also set root-level for backward compat
    config->set<bool>("/wizard_completed", true);

    // 1b. Populate expected_hardware from wizard selections so later
    // discoveries don't report already-present hardware as newly appeared.
    const size_t recorded = ui_wizard_record_hardware(config);

    // 1c. A run that never reached Klipper had empty pickers and recorded
    // nothing. Committing that emptiness as the final snapshot makes the
    // first boot where Klipper does come up flag every fan, filament sensor
    // and LED as new (#1160). Record the debt instead; the first successful
    // discovery pays it and offers the skipped hardware steps.
    //
    // Stays correct no matter which path reached Finish.
    const bool discovery_succeeded = wizard_discovery_succeeded(get_moonraker_api());
    helix::wizard_apply_hardware_snapshot_decision(config, discovery_succeeded, recorded > 0);

    if (!config->save()) {
        NOTIFY_ERROR(lv_tr("Failed to save setup completion"));
    }

    // 2-5. Shared container teardown (cleanup screen, hide keyboard, delete
    // container, clear active flag).
    dismiss_wizard_container();

    // 6. Schedule deferred runout check - modal may need to show after wizard
    g_completion_timers.arm_runout_check(); // 500ms delay for UI to stabilize

    // 7. Trigger re-discovery through Application's pre-registered callbacks.
    // Discovery callbacks (set_hardware, init_fans, hardware validation, plugin detection,
    // etc.) were registered in PrinterSession::init_moonraker() via setup_discovery_callbacks().
    IMoonrakerClient* client = get_moonraker_client();
    if (client && client->get_connection_state() == ConnectionState::CONNECTED) {
        helix::inventory::push_non_tool_extruders(*client, *config);
        client->discover_printer([]() { spdlog::info("[Wizard] Post-wizard discovery complete"); });
    } else {
        spdlog::warn("[Wizard] Not connected after wizard - subsystems will initialize on restart");
    }

    // Tell Home Panel to reload immediately for printer image, type overlay
    // (LED and other hardware will update async when discovery completes)
    get_global_home_panel().apply_printer_config();

    // Defer navigation to Home panel — discovery callbacks queue deferred subject updates
    // via queue_update() that can override panel state. A short timer ensures we
    // navigate AFTER those queued updates have been processed.
    g_completion_timers.arm_home_navigation();

    if (config->get_printer_ids().size() > 1) {
        NOTIFY_SUCCESS(lv_tr("New printer successfully added"));
    }

    spdlog::info("[Wizard] Wizard complete, transitioning to main UI");
}

void helix::wizard::complete_then(std::function<void()> then) {
    // Held before completion opens the tour's wizard gate, so neither the Home
    // navigation below nor a printer-ready can start it over what @p then opens.
    helix::tour::FirstRunTour::instance().hold_auto_start();
    ui_wizard_complete();
    g_after_complete = std::move(then);
}

void helix::wizard::set_finish_skips(bool skips) {
    lv_subject_set_int(&wizard_show_skip, skips ? 1 : 0);
}

void ui_wizard_complete_targeted() {
    spdlog::info("[Wizard] Targeted reconfiguration complete");

    // NOTE: do NOT set wizard_completed here — targeted sessions reconfigure
    // specific hardware step(s) without re-running / re-finishing the full
    // first-run wizard, so the completion flag and hardware inventory recording
    // done by ui_wizard_complete() are intentionally skipped.

    // Capture + clear the callback and subset BEFORE tearing down / firing, so
    // a later full wizard run is never treated as a subset session and the
    // callback can safely (re)launch UI.
    auto cb = g_targeted_on_complete;
    g_step_subset.clear();
    g_targeted_on_complete = nullptr;

    // Shared teardown (same as the full-wizard path, minus the flag writes).
    dismiss_wizard_container();
    current_screen_step.reset();

    if (cb) {
        cb();
    }
}

// Event Handlers

static void on_back_clicked(lv_event_t* e) {
    using helix::wizard::StepId;
    (void)e;
    if (navigating)
        return;
    navigating = true;
    cancel_connection_wait();
    auto current = static_cast<StepId>(lv_subject_get_int(&current_step));

    // Targeted (subset) session: retreat only within the requested subset.
    if (!g_step_subset.empty()) {
        int idx = subset_index_of(current);
        if (idx > 0) {
            schedule_navigate_to_step(g_step_subset[idx - 1]);
            spdlog::debug("[Wizard] Targeted back, step: {}",
                          helix::wizard::to_string(g_step_subset[idx - 1]));
            return;
        }
        // At the first subset step — invoke cancel callback if one is registered.
        auto cancel_cb = get_wizard_cancel_callback();
        if (cancel_cb) {
            spdlog::info("[Wizard] Targeted back from first step — invoking cancel callback");
            cancel_cb();
        }
        navigating = false;
        return;
    }

    auto ctx = helix::wizard::build_context();
    auto skips = helix::wizard::skip_vector(ctx);
    auto prev = helix::wizard_prev(current, skips);

    if (prev) {
        schedule_navigate_to_step(*prev);
        spdlog::debug("[Wizard] Back button clicked, step: {}", helix::wizard::to_string(*prev));
        return;
    }

    // At first visible step — invoke cancel callback if registered (add-printer mode)
    auto cancel_cb = get_wizard_cancel_callback();
    if (cancel_cb) {
        spdlog::info("[Wizard] Back from first step — invoking cancel callback");
        cancel_cb();
    }
    navigating = false;
}

/// Escape, a remote's Back included, does what the wizard's Back button does.
static void on_wizard_key(lv_event_t* e) {
    if (lv_event_get_key(e) == LV_KEY_ESC) {
        on_back_clicked(e);
    }
}

/// Configures the one standalone sensor as the runout sensor when the
/// filament-sensor step is skipped for having too few sensors. A preset that
/// skips the hardware, or a step that will be shown, configures nothing.
static void ui_wizard_maybe_auto_configure_single_sensor(const helix::wizard::StepContext& ctx) {
    if (ctx.preset.skip_hardware) {
        return; // Skipped due to preset, not sparse sensors — do not auto-configure.
    }
    ui_wizard_ensure_filament_sensors_discovered();
    auto* fstep = get_wizard_filament_sensor_select_step();
    if (!fstep->should_skip()) {
        return; // Not sparse — the step will be shown, nothing to auto-configure.
    }
    if (fstep->get_standalone_sensor_count() == 1) {
        fstep->auto_configure_single_sensor();
        spdlog::info("[Wizard] Auto-configured single filament sensor as RUNOUT");
    }
}

/// The verdict on a Next that lands on the Connection step, from the connection
/// as it is now.
static helix::ConnectionMove connection_move(const helix::wizard::StepContext& ctx, bool discovered,
                                             uint32_t waited_ms) {
    IMoonrakerClient* client = get_moonraker_client();
    if (!client) {
        return helix::ConnectionMove::Show;
    }
    // The URL the client is dialing covers both --moonraker and the saved host.
    const std::string host = helix::extract_host_from_websocket_url(client->get_last_url());
    const bool local = !host.empty() && helix::is_moonraker_on_same_host(host);
    return helix::wizard_connection_move(ctx.preset.first_run || helix::is_printer_embedded(),
                                         ctx.preset.first_run || discovered, local,
                                         client->get_connection_state(), waited_ms);
}

static void advance_past_connection(const helix::wizard::StepContext& ctx,
                                    const std::vector<helix::StepSkip>& skips) {
    spdlog::info("[Wizard] Connected, skipping connection step");
    auto after_conn = helix::wizard_next(helix::wizard::StepId::Connection, skips);
    if (!after_conn) {
        ui_wizard_complete();
        navigating = false;
        return;
    }
    // The filament step may be among the steps we jump over; honor the
    // single-sensor auto-config side effect if applicable.
    ui_wizard_maybe_auto_configure_single_sensor(ctx);
    schedule_navigate_to_step(*after_conn);
}

/// Drops a pending wait and gives the screen it held its subtitle and Next back.
static void cancel_connection_wait() {
    if (!g_connection_wait.timer) {
        return;
    }
    g_connection_wait.timer.reset();
    lv_subject_set_int(&connection_test_passed, 1);
    const auto step = static_cast<helix::wizard::StepId>(lv_subject_get_int(&current_step));
    if (auto* s = helix::wizard::step_by_id(step)) {
        lv_subject_set_string(&wizard_subtitle,
                              lv_tr(get_step_subtitle_from_xml(s->component_name())));
    }
}

static void on_connection_wait_tick(lv_timer_t* /*timer*/) {
    if (!wizard_container) {
        g_connection_wait.timer.reset();
        return;
    }
    // Moving on would strand a dialog the user opened on this screen, a WiFi password say.
    if (Modal::any_visible()) {
        return;
    }
    // Discovery hands its results to this thread just before it reports itself finished, so
    // they are in place one tick later.
    const bool discovered = g_connection_wait.discovered;
    IMoonrakerClient* client = get_moonraker_client();
    g_connection_wait.discovered = client && client->discovery_completed();
    const uint32_t waited = lv_tick_elaps(g_connection_wait.started);
    // Context and skips are read now: connecting can change which steps apply.
    auto ctx = helix::wizard::build_context();
    const helix::ConnectionMove move = connection_move(ctx, discovered, waited);
    if (move == helix::ConnectionMove::Wait) {
        return;
    }
    g_connection_wait.timer.reset();
    navigating = true;
    if (move == helix::ConnectionMove::Skip) {
        ui_wizard_ensure_filament_sensors_discovered();
        advance_past_connection(ctx, helix::wizard::skip_vector(ctx));
        return;
    }
    spdlog::warn("[Wizard] No printer connection after {} ms, showing the connection step", waited);
    schedule_navigate_to_step(helix::wizard::StepId::Connection);
}

static void start_connection_wait() {
    spdlog::info("[Wizard] Waiting for the printer before leaving this step");
    lv_subject_set_string(&wizard_subtitle, lv_tr("Waiting for the printer"));
    lv_subject_set_int(&connection_test_passed, 0);
    g_connection_wait.started = lv_tick_get();
    g_connection_wait.discovered = false;
    g_connection_wait.timer.reset(lv_timer_create(on_connection_wait_tick, 250, nullptr));
}

static void on_next_clicked(lv_event_t* e) {
    using helix::wizard::StepId;
    (void)e;
    if (navigating || g_connection_wait.timer)
        return;
    navigating = true;
    auto current = static_cast<StepId>(lv_subject_get_int(&current_step));

    // Targeted (subset) session: advance only within the requested subset; the
    // last subset step finishes via ui_wizard_complete_targeted() (which does
    // NOT set wizard_completed).
    if (!g_step_subset.empty()) {
        int idx = subset_index_of(current);
        // idx < 0 (current not in subset) is unreachable in practice because
        // navigate_to_step always sets current_step to a subset member; handled
        // defensively as completion alongside the normal last-step case.
        if (idx < 0 || idx + 1 >= static_cast<int>(g_step_subset.size())) {
            spdlog::info("[Wizard] Targeted subset finished, completing targeted session");
            ui_wizard_complete_targeted();
            navigating = false;
            return;
        }
        schedule_navigate_to_step(g_step_subset[idx + 1]);
        spdlog::debug("[Wizard] Targeted next, step: {}",
                      helix::wizard::to_string(g_step_subset[idx + 1]));
        return;
    }

    // Ensure the filament manager is populated so the filament step's skip
    // decision (and the single-sensor auto-config side effect) is accurate.
    ui_wizard_ensure_filament_sensors_discovered();

    auto ctx = helix::wizard::build_context();
    auto skips = helix::wizard::skip_vector(ctx);

    if (helix::wizard_is_last(current, skips)) {
        spdlog::info("[Wizard] Finish button clicked, completing wizard");
        ui_wizard_complete();
        navigating = false;
        return;
    }

    // Commit touch calibration when leaving it (only saves if user completed calibration)
    if (current == StepId::TouchCalibration) {
        get_wizard_touch_calibration_step()->commit_calibration();
    }

    auto next = helix::wizard_next(current, skips);
    if (!next) {
        // Defensive: wizard_is_last already returned false, so this should not
        // happen, but treat a missing next as completion.
        ui_wizard_complete();
        navigating = false;
        return;
    }

    // A step may restart the app instead of leaving (Appearance, for a new UI size); the
    // restart reopens the wizard on `next`.
    if (helix::wizard::Step* leaving = helix::wizard::step_by_id(current);
        leaving && leaving->restarts_instead_of_leaving(*next)) {
        return;
    }

    // The connection step asks nothing on a preset first run or a printer-embedded
    // build, once Moonraker answers.
    if (*next == StepId::Connection) {
        IMoonrakerClient* client = get_moonraker_client();
        switch (connection_move(ctx, client && client->discovery_completed(), 0)) {
        case helix::ConnectionMove::Skip:
            advance_past_connection(ctx, skips);
            return;
        case helix::ConnectionMove::Wait:
            start_connection_wait();
            navigating = false;
            return;
        case helix::ConnectionMove::Show:
            break;
        }
    }

    // If the forward jump passes OVER a sparse-skipped filament step,
    // auto-configure a lone standalone sensor as RUNOUT before we move on.
    // wizard_next already excluded the (skipped) filament step from *next, so
    // detect the pass-over by index range [current, next).
    {
        int cur_idx = static_cast<int>(current);
        int next_idx = static_cast<int>(*next);
        int fil_idx = static_cast<int>(StepId::FilamentSensor);
        if (fil_idx > cur_idx && fil_idx < next_idx) {
            ui_wizard_maybe_auto_configure_single_sensor(ctx);
        }
    }

    schedule_navigate_to_step(*next);
    spdlog::debug("[Wizard] Next button clicked, step: {}", helix::wizard::to_string(*next));
}

// NAMESPACE_OK: joins this header's global ui_wizard_* free-function API
bool ui_wizard_is_navigating() {
    return navigating;
}

// NAMESPACE_OK: joins this header's global ui_wizard_* free-function API
bool ui_wizard_request_step(helix::wizard::StepId step) {
    if (navigating || !wizard_container) {
        return false;
    }
    navigating = true;
    schedule_navigate_to_step(step);
    return true;
}

// NAMESPACE_OK: joins this header's global ui_wizard_* free-function API
bool ui_wizard_cancel_session() {
    auto cancel_cb = get_wizard_cancel_callback();
    if (navigating || !cancel_cb) {
        return false;
    }
    navigating = true;
    cancel_cb();
    navigating = false;
    return true;
}
