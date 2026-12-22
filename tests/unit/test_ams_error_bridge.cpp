// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/gcode_error_router_test_access.h"
#include "../test_helpers/recovery_modal_presenter_test_access.h"
#include "../test_helpers/scoped_language.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_error_bridge.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "gcode_error_router.h"
#include "post_op_cooldown_manager.h"
#include "printer_state.h"
#include "recovery_modal_presenter.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsAction;
using helix::AmsBackendMock;
using helix::AmsState;
using helix::AmsSystemInfo;

namespace {
class ErrorReportingBackend : public AmsBackendMock {
  public:
    explicit ErrorReportingBackend(int slots) : AmsBackendMock(slots) {}
    void set_error(std::optional<helix::ErrorEvent> e) {
        err_ = std::move(e);
    }
    std::optional<helix::ErrorEvent> current_error() const override {
        return err_;
    }

    /// Overlay the operation narration AmsBackendMock keeps private. This is
    /// what AFC's local timeout leaves behind ("<detail> (timed out)") and the
    /// only description of the fault on that path.
    void set_operation_detail(std::string detail) {
        detail_ = std::move(detail);
    }

    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        if (!detail_.empty()) {
            info.operation_detail = detail_;
        }
        return info;
    }

  private:
    std::optional<helix::ErrorEvent> err_;
    std::string detail_;
};

/// Captures the user-facing error toasts raised while it is in scope. Error
/// toasts are compiled out of the test build, so the hook in ui_test_utils is
/// the only way to observe one.
class ToastCapture {
  public:
    ToastCapture() {
        helix::ui::set_test_notification_error_hook(
            [this](const std::string& msg) { messages_.push_back(msg); });
    }
    ~ToastCapture() {
        helix::ui::set_test_notification_error_hook(nullptr);
    }
    ToastCapture(const ToastCapture&) = delete;
    ToastCapture& operator=(const ToastCapture&) = delete;

    [[nodiscard]] const std::vector<std::string>& messages() const {
        return messages_;
    }
    [[nodiscard]] bool empty() const {
        return messages_.empty();
    }

  private:
    std::vector<std::string> messages_;
};
} // namespace

namespace {

/// Not paused, not printing: error_classify makes an uncoded `!!` a WARNING, which
/// decide_presentation maps to PresentAs::TOAST, the only class reaching the router's
/// toast arms.
void park_printer_idle() {
    get_printer_state().update_from_status(
        nlohmann::json{{"pause_resume", {{"is_paused", false}}}});
}

/// AFC emits `!! <msg>` and queues the byte-identical string as its operation detail,
/// which is what the fault-surface correlation matches on.
constexpr const char* kAfcFault = "lane1 filament failed to trigger toolhead sensor";

helix::ErrorEvent fault(helix::ErrorSource source, std::string detail,
                        std::vector<helix::RecoveryAction> actions) {
    helix::ErrorEvent e;
    e.source = source;
    e.severity = helix::ErrorSeverity::CRITICAL;
    e.detail = std::move(detail);
    e.recovery_actions = std::move(actions);
    return e;
}

/// The uncoded-`!!` shape: one action whose empty gcode means dismiss (#1172).
helix::ErrorEvent dismiss_only_event(std::string detail) {
    return fault(helix::ErrorSource::IFS, std::move(detail),
                 {{"OK", "", "error_classify::dismiss"}});
}

/// A backend with no error yet, the action parked at IDLE (the subject is global, so
/// bridge.start()'s first tick must not itself be an ERROR edge), and a bridge that
/// the case starts.
struct BridgeFixture : LVGLUITestFixture {
    ErrorReportingBackend* raw = nullptr;
    helix::ui::RecoveryModalPresenter presenter{nullptr};
    helix::AmsErrorBridge bridge{presenter};

    BridgeFixture() {
        AmsState::instance().init_subjects(true);
        auto backend = std::make_unique<ErrorReportingBackend>(4);
        raw = backend.get();
        AmsState::instance().set_backend(std::move(backend));
        set_action(AmsAction::IDLE);
    }
    ~BridgeFixture() override {
        presenter.dismiss();
        process_lvgl(20);
        AmsState::instance().set_backend(nullptr);
    }

    void settle(int ms = 20) {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(ms);
    }
    void set_action(AmsAction action, int ms = 20) {
        AmsState::instance().set_action(action);
        settle(ms);
    }
    /// Rising edge into ERROR with @p e latched on the backend.
    void raise_error(const helix::ErrorEvent& e) {
        raw->set_error(e);
        raw->set_operation_detail(e.detail);
        set_action(AmsAction::ERROR);
    }
    /// The backend re-narrating the same latched fault: ams_action_detail moves, so
    /// the bridge re-consults current_error(), which still answers the same event.
    void churn_detail(const char* cosmetic) {
        AmsState::instance().set_action_detail(cosmetic);
        settle();
    }
    /// The backend's next sync publishes a changed or cleared error.
    void sync_error(std::optional<helix::ErrorEvent> e) {
        raw->set_error(std::move(e));
        AmsState::instance().bump_data_revision();
        settle();
    }
    void route_console(const std::string& message) {
        helix::GcodeErrorRouter router(nullptr, nullptr, presenter);
        GcodeErrorRouterTestAccess::process_line(router, "!! " + message);
        process_lvgl(300); // past present_deferred_toast's 150ms timer
    }
    void user_dismisses() {
        RecoveryModalPresenterTestAccess::user_dismiss(presenter);
        process_lvgl(20);
        REQUIRE_FALSE(presenter.is_visible());
    }
};

/// Arm a real post-op cooldown.
void arm_cooldown(LVGLUITestFixture& fx) {
    auto& cd = PostOpCooldownManager::instance();
    cd.init();
    cd.cancel();
    fx.process_lvgl(10);
    cd.schedule();
    helix::ui::UpdateQueue::instance().drain();
    fx.process_lvgl(10);
    REQUIRE(cd.has_pending_timer());
}

} // namespace

TEST_CASE_METHOD(BridgeFixture, "AmsErrorBridge presents on ERROR edge, dismisses on exit",
                 "[error-center][ams-bridge]") {
    raw->set_error(fault(helix::ErrorSource::IFS, "IFS unload timed out",
                         {{"Recover", "IFS_UNLOCK", "ifs::unlock", "primary"}}));
    bridge.start();
    set_action(AmsAction::ERROR);
    CHECK(presenter.is_visible());

    raw->set_error(std::nullopt);
    set_action(AmsAction::IDLE);
    CHECK_FALSE(presenter.is_visible());
}

// A cooldown armed by an earlier operation would zero the extruder mid-recovery, so the
// ERROR edge disarms it, with or without a backend that has an ErrorEvent (AFC has none).
TEST_CASE_METHOD(BridgeFixture,
                 "AmsErrorBridge cancels a pending post-op cooldown on the ERROR edge",
                 "[error-center][ams-bridge]") {
    const bool attached = GENERATE(true, false);
    CAPTURE(attached);
    if (!attached) {
        AmsState::instance().set_backend(nullptr);
    }
    auto& cd = PostOpCooldownManager::instance();
    arm_cooldown(*this);
    bridge.start();
    set_action(AmsAction::ERROR);

    CHECK_FALSE(cd.has_pending_timer());
    CHECK_FALSE(presenter.is_visible()); // nothing to present, cancel still ran

    cd.cancel();
    process_lvgl(10);
}

// The cooldown is armed by a successful operation, so a non-ERROR edge leaves it alone or
// the nozzle never cools after a normal swap.
TEST_CASE_METHOD(BridgeFixture, "AmsErrorBridge leaves the cooldown alone on a non-ERROR edge",
                 "[error-center][ams-bridge]") {
    auto& cd = PostOpCooldownManager::instance();
    arm_cooldown(*this);
    bridge.start();
    set_action(AmsAction::LOADING);

    CHECK(cd.has_pending_timer());

    cd.cancel();
    process_lvgl(10);
}

// A backend that raises ERROR with no ErrorEvent and no `!!` line (AFC's local action
// timeout) would show the user nothing, which reads as success. The bridge toasts after a
// deferred re-check finds the screen empty of this fault.
TEST_CASE_METHOD(BridgeFixture, "AmsErrorBridge toasts an ERROR nothing else surfaced",
                 "[error-center][ams-bridge][i18n]") {
    helix::ScopedLanguage de("de"); // AFC's timeout key must toast translated
    raw->set_operation_detail("Filament operation timed out");
    bridge.start();

    ToastCapture toasts;
    set_action(AmsAction::ERROR);

    REQUIRE_FALSE(presenter.is_visible());
    REQUIRE(toasts.messages().size() == 1);
    const std::string german = lv_tr("Filament operation timed out");
    REQUIRE(german != "Filament operation timed out");
    CHECK(toasts.messages()[0].find(german) != std::string::npos);
}

TEST_CASE_METHOD(BridgeFixture, "AmsErrorBridge does not toast when it presented the modal",
                 "[error-center][ams-bridge]") {
    raw->set_operation_detail("Unloading lane 2 (timed out)");
    raw->set_error(fault(helix::ErrorSource::IFS, "IFS unload timed out",
                         {{"Recover", "IFS_UNLOCK", "ifs::unlock", "primary"}}));
    bridge.start();

    ToastCapture toasts;
    set_action(AmsAction::ERROR);

    REQUIRE(presenter.is_visible());
    CHECK(toasts.empty());
}

// GcodeErrorRouter's recovery modal for a classified `!!` line lands in the same presenter.
TEST_CASE_METHOD(BridgeFixture, "AmsErrorBridge does not toast under a visible recovery modal",
                 "[error-center][ams-bridge]") {
    raw->set_operation_detail("Unloading lane 2 (timed out)");
    presenter.present(fault(helix::ErrorSource::KLIPPER, "AFC lane 2 jam",
                            {{"Recover", "AFC_RESET", "afc::reset", "primary"}}));
    process_lvgl(20);
    REQUIRE(presenter.is_visible());
    bridge.start();

    ToastCapture toasts;
    set_action(AmsAction::ERROR);

    CHECK(toasts.empty());
}

// The fault can end before the deferred check runs.
TEST_CASE_METHOD(BridgeFixture, "AmsErrorBridge does not toast if the action left ERROR",
                 "[error-center][ams-bridge]") {
    raw->set_operation_detail("Unloading lane 2 (timed out)");
    bridge.start();

    ToastCapture toasts;
    AmsState::instance().set_action(AmsAction::ERROR);
    // One drain runs the bridge's observer, which arms the fallback for the following
    // tick. Clear the fault inside that window.
    helix::ui::UpdateQueue::instance().drain();
    set_action(AmsAction::IDLE);

    CHECK(toasts.empty());
}

// A fault the router classified to a toast is invisible to presenter_ and to ToastManager
// (whose visibility is blanket), so the two are correlated on the fault text (#1197).
TEST_CASE_METHOD(BridgeFixture,
                 "AmsErrorBridge does not double-toast a fault the router already toasted",
                 "[error-center][ams-bridge][1197]") {
    park_printer_idle();
    REQUIRE_FALSE(get_printer_state().is_paused());
    raw->set_operation_detail(kAfcFault);
    bridge.start();

    ToastCapture toasts;
    // AFC emits `!!` before it calls pause_print(), then its status delta raises ERROR.
    helix::GcodeErrorRouter router(nullptr, nullptr, presenter);
    GcodeErrorRouterTestAccess::process_line(router, std::string("!! ") + kAfcFault);
    set_action(AmsAction::ERROR, 300);

    REQUIRE_FALSE(presenter.is_visible());
    CHECK(toasts.messages().size() == 1); // the router's, not two
    CHECK(toasts.messages()[0].find(kAfcFault) != std::string::npos);
}

TEST_CASE_METHOD(BridgeFixture,
                 "AmsErrorBridge still toasts a fault the router's toast was not about",
                 "[error-center][ams-bridge][1197]") {
    park_printer_idle();
    raw->set_operation_detail("Unloading lane 2 (timed out)");
    bridge.start();

    ToastCapture toasts;
    helix::GcodeErrorRouter router(nullptr, nullptr, presenter);
    GcodeErrorRouterTestAccess::process_line(router, std::string("!! ") + kAfcFault);
    set_action(AmsAction::ERROR, 300);

    REQUIRE(toasts.messages().size() == 2);
    bool saw_router = false;
    bool saw_bridge = false;
    for (const auto& m : toasts.messages()) {
        saw_router |= m.find(kAfcFault) != std::string::npos;
        saw_bridge |= m.find("Unloading lane 2 (timed out)") != std::string::npos;
    }
    CHECK(saw_router);
    CHECK(saw_bridge);
}

// The reverse ordering: the backend raises ERROR before Klipper's broadcast arrives.
TEST_CASE_METHOD(BridgeFixture,
                 "The router stands its toast down when the bridge's fallback got there first",
                 "[error-center][ams-bridge][1197]") {
    park_printer_idle();
    raw->set_operation_detail(kAfcFault);
    bridge.start();

    ToastCapture toasts;
    set_action(AmsAction::ERROR, 50);
    REQUIRE(toasts.messages().size() == 1); // the fallback fired

    route_console(kAfcFault);
    CHECK(toasts.messages().size() == 1);
}

// A modal carries the recovery actions and a toast none, so a prior toast never
// suppresses it. Paused, an uncoded `!!` is CRITICAL with a Resume action (#1152).
TEST_CASE_METHOD(BridgeFixture,
                 "A prior fallback toast never stands the router's recovery modal down",
                 "[error-center][ams-bridge][1197]") {
    get_printer_state().update_from_status(nlohmann::json{{"pause_resume", {{"is_paused", true}}}});
    REQUIRE(get_printer_state().is_paused());
    raw->set_operation_detail(kAfcFault);
    bridge.start();

    ToastCapture toasts;
    set_action(AmsAction::ERROR, 50);
    REQUIRE(toasts.messages().size() == 1); // fallback claimed the fault

    route_console(kAfcFault);
    CHECK(presenter.is_visible());
}

// A dismissal holds for the rest of the ERROR episode: a latched fault reaches present()
// again on every wording change, and a dismiss-only action sends nothing back.
TEST_CASE_METHOD(BridgeFixture,
                 "AmsErrorBridge keeps a dismissed fault down until a new ERROR episode",
                 "[error-center][ams-bridge]") {
    bridge.start();
    const auto timeout = dismiss_only_event("IFS unload timed out");
    raise_error(timeout);
    REQUIRE(presenter.is_visible());
    user_dismisses();
    REQUIRE(RecoveryModalPresenterTestAccess::handled_detail(presenter) == timeout.detail);

    churn_detail("IFS unload timed out ");
    CHECK_FALSE(presenter.is_visible());
    churn_detail("IFS unload timed out (retrying)");
    CHECK_FALSE(presenter.is_visible());

    // The episode ends, and the same fault opens a new one.
    raw->set_error(std::nullopt);
    set_action(AmsAction::IDLE);
    REQUIRE(RecoveryModalPresenterTestAccess::handled_detail(presenter).empty());
    raise_error(timeout);
    CHECK(presenter.is_visible());
    CHECK(RecoveryModalPresenterTestAccess::shown_detail(presenter) == timeout.detail);
}

TEST_CASE_METHOD(BridgeFixture,
                 "AmsErrorBridge still presents a NEW fault after the user dismissed the first",
                 "[error-center][ams-bridge]") {
    bridge.start();
    raise_error(dismiss_only_event("IFS unload timed out"));
    REQUIRE(presenter.is_visible());
    user_dismisses();

    const auto second = dismiss_only_event("IFS load failed at extruder");
    raw->set_error(second);
    churn_detail(second.detail.c_str());

    CHECK(presenter.is_visible());
    CHECK(RecoveryModalPresenterTestAccess::shown_detail(presenter) == second.detail);
    // Showing something new retires the earlier answer.
    CHECK(RecoveryModalPresenterTestAccess::handled_detail(presenter).empty());
}

// The modal closes on the tap while the recovery may still be in flight; live buttons
// over it would let a second tap re-arm the whole recovery.
TEST_CASE_METHOD(BridgeFixture,
                 "AmsErrorBridge does not re-offer a recovery the user already tapped",
                 "[error-center][ams-bridge]") {
    bridge.start();
    raise_error(fault(helix::ErrorSource::IFS, "IFS jam at lane 2",
                      {{"Recover", "IFS_UNLOCK", "ifs::unlock", "primary"}}));
    REQUIRE(presenter.is_visible());

    // handle_button_click: run the callback, then close.
    RecoveryModalPresenterTestAccess::tap(presenter, "IFS_UNLOCK");
    user_dismisses();

    churn_detail("IFS jam at lane 2 (recovering)");
    CHECK_FALSE(presenter.is_visible());
}

// Happy Hare's load failure reaches the dialog from the console while the action never
// enters ERROR, and the next load can fail with the same words.
TEST_CASE_METHOD(BridgeFixture,
                 "AmsErrorBridge presents an answered fault again once a new operation ran",
                 "[error-center][ams-bridge]") {
    bridge.start();
    const auto failed =
        fault(helix::ErrorSource::HAPPY_HARE,
              "Load sequence failed: filament from gate 0 did not reach the extruder",
              {{"Recover", "MMU_RECOVER", "hh::recover", "primary"}});

    presenter.present(failed);
    REQUIRE(presenter.is_visible());
    RecoveryModalPresenterTestAccess::tap(presenter, "MMU_RECOVER");
    user_dismisses();

    // No operation in between: the same fault re-sent is the answered one.
    presenter.present(failed);
    REQUIRE_FALSE(presenter.is_visible());

    set_action(AmsAction::LOADING, 10);
    set_action(AmsAction::IDLE, 10);
    presenter.present(failed);
    CHECK(presenter.is_visible());
}

TEST_CASE_METHOD(BridgeFixture,
                 "AmsErrorBridge withdraws the buttons a standing fault stops offering",
                 "[error-center][ams-bridge][2240]") {
    auto e = fault(helix::ErrorSource::IFS, "Load filament to the toolhead, then tap Resume.",
                   {{"Load", "INSERT_PRUTOK_IFS PRUTOK=2", "ifs::load", "primary"},
                    {"Resume", "RESUME", "ifs::resume", ""},
                    {"Recover", "IFS_UNLOCK", "ifs::unlock", ""}});
    e.title = "Filament runout";
    raw->set_error(e);
    bridge.start();
    set_action(AmsAction::ERROR);
    REQUIRE(presenter.shown_fault() != nullptr);
    REQUIRE(presenter.shown_fault()->recovery_actions.size() == 3);

    // The unit stops answering: the same fault, its detail unchanged, now offers only
    // what does not need the unit.
    e.recovery_actions = {{"Resume", "RESUME", "ifs::resume", ""}};
    sync_error(e);

    REQUIRE(presenter.shown_fault() != nullptr);
    const auto& shown = presenter.shown_fault()->recovery_actions;
    REQUIRE(shown.size() == 1);
    CHECK(shown[0].gcode == "RESUME");
}

TEST_CASE_METHOD(BridgeFixture,
                 "AmsErrorBridge holds a standing fault after ERROR, with its newest text",
                 "[error-center][ams-bridge][2186][2230]") {
    auto e =
        fault(helix::ErrorSource::AFC, "lane1 couldn't load: lane0's filament is still in the hub.",
              {{"Recover", "AFC_RESET", "afc::reset", "danger"}});
    raw->set_error(e);
    bridge.start();
    set_action(AmsAction::ERROR);
    REQUIRE(presenter.is_visible());

    // A lane jog: the firmware reports Moving, then Idle, and keeps the fault.
    AmsState::instance().set_action(AmsAction::LOADING);
    helix::ui::UpdateQueue::instance().drain();
    set_action(AmsAction::IDLE);
    CHECK(presenter.is_visible());

    // The same fault, told in other words.
    e.detail = "lane0's filament is still in the hub; lane1 can't load.";
    sync_error(e);
    CHECK(presenter.is_visible());
    CHECK(RecoveryModalPresenterTestAccess::shown_detail(presenter) == e.detail);

    sync_error(std::nullopt);
    CHECK_FALSE(presenter.is_visible());
}
