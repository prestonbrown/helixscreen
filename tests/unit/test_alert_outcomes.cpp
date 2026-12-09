// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_alert_outcomes.cpp
 * @brief A tagged system alert counts once as shown and once by what closed it,
 *        through a confirmation, an action toast or a Modal subclass, and the
 *        counts ride panel_usage until reported.
 */

#include "ui_modal.h"
#include "ui_spaghetti_detection_modal.h"
#include "ui_toast_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/telemetry_manager_test_access.h"
#include "../test_helpers/telemetry_test_fixture.h"
#include "../test_helpers/toast_manager_test_access.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "system/alert_outcomes.h"
#include "system/telemetry_manager.h"
#include "system/usage_actions.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using helix::alerts::Alert;
using helix::alerts::Outcome;

namespace {

void zero_alert_counts() {
    for (auto& per_alert : helix::alerts::counters()) {
        for (auto& c : per_alert) {
            c.store(0);
        }
    }
}

/// The counts of @p a, in Outcome order: shown, acted, declined, dismissed.
std::array<uint32_t, 4> counts(Alert a) {
    return {helix::alerts::pending(a, Outcome::Shown), helix::alerts::pending(a, Outcome::Acted),
            helix::alerts::pending(a, Outcome::Declined),
            helix::alerts::pending(a, Outcome::Dismissed)};
}

using Counts = std::array<uint32_t, 4>;

void noop(void*) {}

/// A dialog that closes on ESC the default way, or ignores the key when @p declines.
class EscModal : public Modal {
  public:
    explicit EscModal(bool declines) : declines_(declines) {}
    const char* get_name() const override {
        return "Esc";
    }
    const char* component_name() const override {
        return "modal_dialog";
    }

  protected:
    void on_escape() override {
        if (!declines_) {
            Modal::on_escape();
        }
    }

  private:
    bool declines_;
};

class AlertFixture : public LVGLUITestFixture {
  protected:
    AlertFixture() {
        animations_were_enabled_ =
            helix::DisplaySettingsManager::instance().get_animations_enabled();
        helix::DisplaySettingsManager::instance().set_animations_enabled(false);
        zero_alert_counts();
        ToastManagerTestAccess::clear(ToastManager::instance());
        ToastManager::instance().init();
    }
    ~AlertFixture() override {
        ToastManager::instance().deinit_subjects();
        ToastManagerTestAccess::clear(ToastManager::instance());
        helix::DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
        settle();
        zero_alert_counts();
    }

    void settle() {
        process_lvgl(50);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    lv_obj_t* confirm(std::optional<Alert> alert) {
        helix::ui::ConfirmOptions opts;
        opts.alert = alert;
        lv_obj_t* dialog = helix::ui::modal_confirm(
            "Door Open", "Start anyway?", ModalSeverity::Warning, "Start", [] {}, opts);
        REQUIRE(dialog != nullptr);
        return dialog;
    }

    static void click(lv_obj_t* root, const char* name) {
        lv_obj_t* btn = lv_obj_find_by_name(root, name);
        REQUIRE(btn != nullptr);
        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
    }

    void show_toast(std::optional<Alert> alert, uint32_t duration_ms = 0) {
        ToastManager::instance().show_with_action(
            ToastSeverity::WARNING, "Update available", "Install", noop, this, duration_ms, nullptr,
            helix::ToastAction{"Later", noop, nullptr}, nullptr, alert);
        settle();
        REQUIRE(ToastManager::instance().is_visible());
    }

    bool animations_were_enabled_ = true;
};

} // namespace

TEST_CASE_METHOD(AlertFixture, "Alert outcomes: a confirmation counts by the button pressed",
                 "[telemetry][alert_outcomes]") {
    click(confirm(Alert::DoorOpenBeforePrint), "btn_primary");
    settle();
    click(confirm(Alert::DoorOpenBeforePrint), "btn_secondary");
    settle();
    CHECK(counts(Alert::DoorOpenBeforePrint) == Counts{2, 1, 1, 0});
}

TEST_CASE_METHOD(
    AlertFixture,
    "Alert outcomes: a backdrop tap dismisses; the app's own close or a sweep adds nothing",
    "[telemetry][alert_outcomes]") {
    lv_obj_t* dialog = confirm(Alert::ChamberStall);
    lv_obj_t* backdrop = ModalStack::instance().backdrop_for(dialog);
    REQUIRE(backdrop != nullptr);
    lv_obj_send_event(backdrop, LV_EVENT_CLICKED, nullptr);
    settle();
    CHECK(counts(Alert::ChamberStall) == Counts{1, 0, 0, 1});

    helix::ui::modal_hide(confirm(Alert::ChamberStall));
    settle();
    CHECK(counts(Alert::ChamberStall) == Counts{2, 0, 0, 1});
    // A system sweep (a new print closing the print-complete dialog) is not the user.
    Modal::hide(confirm(Alert::ChamberStall), ModalCloseReason::External);
    settle();
    CHECK(counts(Alert::ChamberStall) == Counts{3, 0, 0, 1});

    // An untagged confirmation counts nothing.
    click(confirm(std::nullopt), "btn_primary");
    settle();
    CHECK(counts(Alert::ChamberStall) == Counts{3, 0, 0, 1});
}

TEST_CASE_METHOD(AlertFixture, "Alert outcomes: a dialog maps its own buttons",
                 "[telemetry][alert_outcomes]") {
    auto open = [&] {
        auto modal = std::make_unique<SpaghettiDetectionModal>();
        modal->set_on_resume([] {});
        modal->set_on_abort([] {});
        SpaghettiDetectionModal* raw = modal.get();
        REQUIRE(Modal::show_owned(std::move(modal), test_screen()));
        raw->set_alert(Alert::SpaghettiDetected);
        return raw->dialog();
    };
    click(open(), "btn_primary"); // Resume: the print goes on
    settle();
    CHECK(counts(Alert::SpaghettiDetected) == Counts{1, 0, 1, 0});
    click(open(), "btn_secondary"); // Abort: acts on the detection
    settle();
    CHECK(counts(Alert::SpaghettiDetected) == Counts{2, 1, 1, 0});
}

TEST_CASE_METHOD(AlertFixture, "Alert outcomes: an action toast counts each way it can go",
                 "[telemetry][alert_outcomes]") {
    auto* layer = lv_layer_top();
    show_toast(Alert::UpdateAvailable);
    click(layer, "toast_action_below_btn");
    settle();
    show_toast(Alert::UpdateAvailable);
    click(layer, "toast_action2_btn");
    settle();
    show_toast(Alert::UpdateAvailable);
    click(layer, "toast_close_btn");
    settle();
    CHECK(counts(Alert::UpdateAvailable) == Counts{3, 1, 2, 0});

    show_toast(Alert::UpdateAvailable, 1000);
    process_lvgl(1500);
    settle();
    CHECK(counts(Alert::UpdateAvailable) == Counts{4, 1, 2, 1});

    // The caller withdrawing its toast is no outcome.
    show_toast(Alert::UpdateAvailable);
    ToastManager::instance().hide(noop, this);
    settle();
    CHECK(counts(Alert::UpdateAvailable) == Counts{5, 1, 2, 1});
}

TEST_CASE_METHOD(AlertFixture, "Alert outcomes: a toast pushed off the stack is dismissed",
                 "[telemetry][alert_outcomes]") {
    show_toast(Alert::FilamentRunout);
    for (size_t i = 0; i < 5; ++i) {
        const std::string text = "Info " + std::to_string(i);
        ToastManager::instance().show(ToastSeverity::INFO, text.c_str(), 0);
        settle();
    }
    CHECK(counts(Alert::FilamentRunout) == Counts{1, 0, 0, 1});
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Alert outcomes: panel_usage carries the counts once, and a recovered window "
                 "keeps only listed keys",
                 "[telemetry][alert_outcomes][panel_usage]") {
    zero_alert_counts();
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);
    tm.notify_panel_changed("home");
    helix::alerts::record(Alert::PrintComplete, Outcome::Shown);
    helix::alerts::record(Alert::PrintComplete, Outcome::Acted);
    tm.record_panel_usage();
    helix::alerts::record(Alert::PrintComplete, Outcome::Shown);
    tm.record_panel_usage();

    // Each window sends only its own counts, so across windows they add to what happened.
    json total = json::object();
    for (const auto& e : tm.get_queue_snapshot()) {
        if (e.value("event", "") == "panel_usage" && e.contains("alert_outcomes")) {
            for (const auto& [k, v] : e["alert_outcomes"].items()) {
                total[k] = total.value(k, 0) + v.get<int>();
            }
        }
    }
    CHECK(total == json{{"print_complete:shown", 2}, {"print_complete:acted", 1}});
    CHECK(helix::alerts::pending(Alert::PrintComplete, Outcome::Shown) == 0);

    TelemetryManagerTestAccess::simulate_unclean_exit(tm);
    write_file(
        "telemetry_snapshot.json",
        json{
            {"boot_id", "oldboot0"},
            {"snapshot_seq", 1},
            {"app_version", "1.2.0"},
            {"persisted_at", "2026-12-01T00:00:00Z"},
            {"panel_usage",
             {{"session_duration_sec", 60},
              {"alert_outcomes",
               {{"chamber_stall:shown", 1}, {"chamber_stall:ignored", 1}, {"my_macro:shown", 1}}}}}}
            .dump());
    tm.init(temp_dir().string());
    json recovered;
    for (const auto& e : tm.get_queue_snapshot()) {
        if (e.value("boot_id", "") == "oldboot0") {
            recovered = e;
        }
    }
    REQUIRE(recovered.contains("alert_outcomes"));
    CHECK(recovered["alert_outcomes"] == json{{"chamber_stall:shown", 1}});
    zero_alert_counts();
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Telemetry off: nothing done while it is off reaches a report",
                 "[telemetry][alert_outcomes][usage_off]") {
    zero_alert_counts();
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    auto use_while_off = [&] {
        helix::usage::count(helix::usage::Action::CoachRunStarted);
        helix::alerts::record(Alert::DoorOpenBeforePrint, Outcome::Shown);
        tm.notify_modal_opened("job_queue_modal");
        tm.notify_modal_closed("job_queue_modal", true);
        tm.notify_overlay_opened("fan_control_overlay");
        tm.notify_overlay_closed("fan_control_overlay", true);
    };
    auto reported = [&](const char* map) {
        json total = json::object();
        for (const auto& e : tm.get_queue_snapshot()) {
            if (e.value("event", "") == "panel_usage" && e.contains(map)) {
                total.update(e[map]);
            }
        }
        return total;
    };

    SECTION("before the first turn-on") {
        use_while_off();
    }
    SECTION("between a turn-off and a turn-on") {
        tm.set_enabled(true);
        tm.set_enabled(false);
        use_while_off();
    }
    tm.set_enabled(true);
    tm.notify_panel_changed("home");
    tm.record_panel_usage();
    CHECK(reported("feature_actions").empty());
    CHECK(reported("alert_outcomes").empty());
    CHECK(reported("modal_opens").empty());
    CHECK(reported("modal_bounces").empty());
    CHECK(reported("overlay_bounces").empty());
    zero_alert_counts();
}

TEST_CASE_METHOD(AlertFixture, "Alert outcomes: ESC dismisses only a dialog it closes",
                 "[telemetry][alert_outcomes]") {
    auto press_esc = [&](Modal& modal) {
        uint32_t key = LV_KEY_ESC;
        lv_obj_send_event(modal.backdrop(), LV_EVENT_KEY, &key);
        settle();
    };
    EscModal stays(true);
    REQUIRE(stays.show(test_screen()));
    stays.set_alert(Alert::KlippyShutdown);
    press_esc(stays);
    REQUIRE(stays.is_visible());
    CHECK(counts(Alert::KlippyShutdown) == Counts{1, 0, 0, 0});
    stays.hide();
    settle();

    EscModal closes(false);
    REQUIRE(closes.show(test_screen()));
    closes.set_alert(Alert::KlippyShutdown);
    press_esc(closes);
    REQUIRE_FALSE(closes.is_visible());
    CHECK(counts(Alert::KlippyShutdown) == Counts{2, 0, 0, 1});
}
