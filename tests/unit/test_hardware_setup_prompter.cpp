// SPDX-License-Identifier: GPL-3.0-or-later

// Which hardware prompt a discovery pass raises, and the type mismatch a Warn decision raises:
// a sticky toast and a history entry, both leading to one review modal.

#include "ui_modal.h"
#include "ui_panel_notification_history.h"
#include "ui_toast_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/armed_timers.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/hardware_setup_prompter_test_access.h"
#include "../test_helpers/notification_history_panel_test_access.h"
#include "../test_helpers/scoped_config_write_counter.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "config.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "hardware_setup_prompter.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "wizard_config_paths.h"

#include <memory>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::choose_prompt;
using helix::HardwarePrompt;
using helix::HardwarePromptGates;

TEST_CASE("choose_prompt asks for the deferred steps only when an offer is due",
          "[hardware_prompt][discovery]") {
    int asked = 0;
    auto counting = [&asked] {
        ++asked;
        return false;
    };

    HardwarePromptGates due;
    due.hw_changed = true;
    due.hardware_setup_deferred = true;
    CHECK(choose_prompt(due, counting) == HardwarePrompt::DeferredOffer);
    CHECK(asked == 1);

    // Computing the steps touches filament-sensor discovery, so none of these may.
    asked = 0;
    HardwarePromptGates g = due;
    g.print_active = true;
    CHECK(choose_prompt(g, counting) == HardwarePrompt::None);
    g = due;
    g.wizard_blocked = true;
    CHECK(choose_prompt(g, counting) == HardwarePrompt::None);
    g = due;
    g.hw_changed = false;
    CHECK(choose_prompt(g, counting) == HardwarePrompt::None);
    g = due;
    g.deferred_prompt_shown = true;
    CHECK(choose_prompt(g, counting) == HardwarePrompt::None);
    CHECK(asked == 0);
}

namespace {

using helix::HardwareSetupPrompter;
using helix::HardwareSetupPrompterTestAccess;
using helix::kReviewPrinterTypeAction;

constexpr const char* SAVED = "Voron 2.4";
constexpr const char* DETECTED = "Creality K1";

struct ToastSeen {
    ToastSeverity severity;
    std::string message;
    uint32_t duration_ms;
};

struct HistorySeen {
    ToastSeverity severity;
    std::string message;
    std::string action;
};

class TypeMismatchFixture : public LVGLUITestFixture {
  public:
    TypeMismatchFixture() {
        animations_were_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();
        DisplaySettingsManager::instance().set_animations_enabled(false);

        cfg_ = helix::Config::get_instance();
        saved_data_ = helix::ConfigTestAccess::data(*cfg_);
        set_config(helix::wizard::PRINTER_TYPE, SAVED);
        set_config(helix::wizard::TYPE_MISMATCH_SHOWN_FOR, "");
        set_config(helix::wizard::kTypeMismatchShownForDetected, "");

        helix::ui::set_test_toast_hook([this](ToastSeverity sev, const std::string& msg,
                                              uint32_t ms) { toast_ = ToastSeen{sev, msg, ms}; });
        helix::ui::set_test_notification_action_hook(
            [this](ToastSeverity sev, const std::string& msg, const std::string& action) {
                history_ = HistorySeen{sev, msg, action};
            });

        prompter_ = std::make_unique<HardwareSetupPrompter>(
            async_, [this] { return test_screen(); }, [] { return nullptr; });
    }

    ~TypeMismatchFixture() override {
        while (lv_obj_t* top = Modal::get_top()) {
            Modal::hide(top);
            drain();
        }
        prompter_.reset();
        helix::ui::set_test_toast_hook(nullptr);
        helix::ui::set_test_notification_action_hook(nullptr);
        helix::ConfigTestAccess::data(*cfg_) = saved_data_;
        DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
    }

    void set_config(const char* key, const std::string& value) {
        cfg_->set<std::string>(cfg_->df() + key, value);
    }
    std::string dismissed_for() const {
        return cfg_->get<std::string>(cfg_->df() + helix::wizard::TYPE_MISMATCH_SHOWN_FOR, "");
    }
    std::string dismissed_for_detected() const {
        return cfg_->get<std::string>(cfg_->df() + helix::wizard::kTypeMismatchShownForDetected,
                                      "");
    }

    void warn() {
        HardwareSetupPrompterTestAccess::warn_type_mismatch(*prompter_, DETECTED, 92, SAVED);
        drain();
    }

    /// Tap the history entry the warning added, through the panel's dispatch.
    void tap_history_entry() {
        REQUIRE(history_.has_value());
        NotificationHistoryPanel panel(get_printer_state(), nullptr);
        NotificationHistoryPanelTestAccess::dispatch_action(panel, history_->action.c_str());
        drain();
    }

    static void click(lv_obj_t* dialog, const char* name) {
        lv_obj_t* btn = lv_obj_find_by_name(dialog, name);
        REQUIRE(btn != nullptr);
        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
        drain();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    helix::Config* cfg_ = nullptr;
    helix::AsyncLifetimeGuard async_;
    std::unique_ptr<HardwareSetupPrompter> prompter_;
    std::optional<ToastSeen> toast_;
    std::optional<HistorySeen> history_;
    ScopedConfigWriteCounter writes_;

  private:
    nlohmann::json saved_data_;
    bool animations_were_enabled_ = true;
};

} // namespace

TEST_CASE_METHOD(TypeMismatchFixture,
                 "Type mismatch: an ambiguous detection warns about the saved machine's contender",
                 "[type-mismatch][hardware_setup][mismatch_subject]") {
    ScopedRuntimeConfig runtime_config;
    get_runtime_config()->test_mode = false;
    cfg_->set<bool>(cfg_->df() + "wizard_completed", true);
    cfg_->set<bool>("/wizard_completed", true);

    // A K2 on k2-improvements that declares no bed ties the Plus and Pro mod entries.
    helix::PrinterDiscovery hw;
    hw.parse_objects(
        nlohmann::json::array({"extruder", "heater_bed", "motor_control", "fan_feedback", "load_ai",
                               "gcode_macro _START_PRINT_VARS", "gcode_macro START_PRINT"}));
    hw.set_hostname("k2plus");
    hw.set_kinematics("corexy");
    REQUIRE(PrinterDetector::auto_detect(hw).ambiguous());

    // Whichever entry detection ranks first, one of these two saved models is the other one.
    const bool saved_plus = GENERATE(false, true);
    const std::string saved = saved_plus ? "Creality K2 Plus" : "Creality K2 Pro";
    const std::string other_model = saved_plus ? "Creality K2 Pro" : "Creality K2 Plus";
    set_config(helix::wizard::PRINTER_TYPE, saved);

    REQUIRE(prompter_->run_discovery_prompts(hw, true, false, false) ==
            helix::HardwarePrompt::TypeMismatch);
    drain();

    REQUIRE(toast_.has_value());
    INFO(toast_->message);
    CHECK(toast_->message.find("k2-improvements") != std::string::npos);
    CHECK(toast_->message.find(saved) != std::string::npos);
    CHECK(toast_->message.find(other_model) == std::string::npos);
}

TEST_CASE_METHOD(TypeMismatchFixture,
                 "Type mismatch: two entries for one machine are worded as the variant",
                 "[type-mismatch][hardware_setup]") {
    const std::string base = "Creality K2 Plus";
    const std::string variant = "Creality K2 Plus (k2-improvements)";
    const bool saved_is_variant = GENERATE(false, true);
    const std::string saved = saved_is_variant ? variant : base;
    const std::string detected = saved_is_variant ? base : variant;
    set_config(helix::wizard::PRINTER_TYPE, saved);
    HardwareSetupPrompterTestAccess::warn_type_mismatch(*prompter_, detected, 92, saved);
    drain();

    REQUIRE(toast_.has_value());
    INFO(toast_->message);
    CHECK(toast_->message.find("k2-improvements") != std::string::npos);
    CHECK(toast_->message.find(base) != std::string::npos);
    // The base is named once, not as both the detected and the saved printer.
    CHECK(toast_->message.find(variant) == std::string::npos);
    CHECK(toast_->message.find(base) == toast_->message.rfind(base));

    REQUIRE(helix::ui::fire_last_toast_action());
    drain();
    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    lv_obj_t* body = lv_obj_find_by_name(dialog, "dialog_message");
    REQUIRE(body != nullptr);
    const std::string text = lv_label_get_text(body);
    INFO(text);
    CHECK(text.find("k2-improvements") != std::string::npos);
    CHECK(text.find("92%") != std::string::npos);
    CHECK(text.find(variant) == std::string::npos);
}

TEST_CASE_METHOD(TypeMismatchFixture,
                 "Type mismatch: Review from the toast or history entry opens one review, and "
                 "either answer settles it",
                 "[type-mismatch][hardware_setup]") {
    warn();
    // Keep current from the toast, Choose Model from the history entry.
    const bool from_toast = GENERATE(true, false);
    const auto review = [&](bool toast) {
        if (toast) {
            REQUIRE(helix::ui::fire_last_toast_action());
            drain();
        } else {
            tap_history_entry();
        }
    };
    review(from_toast);
    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    CHECK(dismissed_for().empty());
    CHECK_FALSE(helix::ui::last_action_toast_dismissed());

    review(!from_toast);
    CHECK(Modal::get_top() == dialog); // never a second modal

    click(dialog, from_toast ? "btn_secondary" : "btn_primary");

    CHECK(Modal::get_top() == nullptr);
    CHECK(dismissed_for() == SAVED);
    // The answer is for this pair only (prestonbrown/helixscreen#2075).
    CHECK(dismissed_for_detected() == DETECTED);
    CHECK(writes_.writes() > 0);
    // Answered, so the sticky toast goes too.
    CHECK(helix::ui::last_action_toast_dismissed());
}

// Closing the toast is an answer too: the X means "keep my type, stop asking", and persists
// across boots as a Keep-current answer does (prestonbrown/helixscreen#1881).
TEST_CASE_METHOD(TypeMismatchFixture, "Type mismatch: the toast's own X settles it",
                 "[type-mismatch][hardware_setup]") {
    auto& tm = ToastManager::instance();
    tm.init();
    warn();
    REQUIRE(toast_.has_value());
    REQUIRE(helix::ui::last_shown_toast_has_closed_cb());

    lv_obj_t* btn = lv_obj_find_by_name(lv_layer_top(), "toast_close_btn");
    REQUIRE(btn != nullptr);
    lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
    drain();

    CHECK(dismissed_for() == SAVED);
    CHECK(dismissed_for_detected() == DETECTED);
    CHECK(writes_.writes() > 0);
    CHECK_FALSE(tm.is_visible());

    tm.deinit_subjects();
    drain();
}

// Only the warning's own close settles anything, and the prompter takes its handlers with it: a
// toast or history entry outliving it reaches nothing.
TEST_CASE_METHOD(TypeMismatchFixture,
                 "Type mismatch: a stale close, or anything after the prompter is gone, does "
                 "nothing",
                 "[type-mismatch][hardware_setup]") {
    warn();
    REQUIRE(history_.has_value());
    const size_t colon = history_->action.find(':');
    REQUIRE(colon != std::string::npos);
    const int generation = std::stoi(history_->action.substr(colon + 1));
    const auto close = [](int gen) {
        const std::string action = fmt::format("type_mismatch_closed:{}", gen);
        NotificationHistoryPanel panel(get_printer_state(), nullptr);
        NotificationHistoryPanelTestAccess::dispatch_action(panel, action.c_str());
        drain();
    };
    close(generation + 1);
    CHECK(dismissed_for().empty());

    prompter_.reset();
    drain();
    CHECK_FALSE(
        helix::ui::notification_action_handler(fmt::format("type_mismatch_closed:{}", generation)));
    CHECK_FALSE(helix::ui::notification_action_handler(kReviewPrinterTypeAction));
    close(generation);
    CHECK(dismissed_for().empty());
    REQUIRE(helix::ui::fire_last_toast_action());
    drain();
    tap_history_entry();
    CHECK(Modal::get_top() == nullptr);
}

// A printer switch rebuilds PrinterState's subjects. The warning raised on the
// next printer must still come down when its type is fixed elsewhere.
TEST_CASE_METHOD(TypeMismatchFixture,
                 "Type mismatch: after a printer switch a type change still takes the toast down",
                 "[type-mismatch][hardware_setup][2087]") {
    state().set_printer_type_sync(SAVED);
    drain();
    warn();
    REQUIRE(toast_.has_value());

    state().deinit_subjects();
    state().init_subjects(true);
    prompter_->reset_for_new_connection();
    state().set_printer_type_sync(SAVED);
    drain();

    toast_.reset();
    warn();
    REQUIRE(toast_.has_value());
    REQUIRE_FALSE(helix::ui::last_action_toast_dismissed());

    set_config(helix::wizard::PRINTER_TYPE, DETECTED);
    state().set_printer_type_sync(DETECTED);
    drain();
    CHECK(helix::ui::last_action_toast_dismissed());
}

TEST_CASE_METHOD(TypeMismatchFixture,
                 "Type mismatch: a prompter destroyed during Choose Model's delay launches nothing",
                 "[type-mismatch][hardware_setup]") {
    warn();
    tap_history_entry();
    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    click(dialog, "btn_primary");

    const void* owner = prompter_.get();
    REQUIRE(helix::test::armed_timer_count(owner) == 1);
    prompter_.reset();
    CHECK(helix::test::armed_timer_count(owner) == 0);
}
