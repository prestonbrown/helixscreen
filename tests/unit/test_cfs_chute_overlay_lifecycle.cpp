// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_CFS

#include "ui_cfs_chute_calibration_overlay.h"
#include "ui_nav_manager.h"
#include "ui_panel_motion.h"
#include "ui_test_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/armed_timers.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/process_async_timers.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_cfs_calibration.h"
#include "ams_state.h"
#include "app_globals.h"
#include "chute_jog_guard.h"
#include "core/coalesced_timer.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "misc/lv_timer_private.h"
#include "moonraker_error.h"
#include "printer_motion_state.h"
#include "printer_state.h"
#include "settings_manager.h"

#include <array>
#include <functional>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::ui::get_cfs_chute_calibration_overlay;

namespace {

/// Records what the overlay asks of the backend and answers nothing until told.
class RecordingBackend : public AmsBackendMock, public ICfsCalibration {
  public:
    using AmsBackendMock::AmsBackendMock;
    void* capability(helix::TypeTag tag) override {
        return tag == helix::type_tag<ICfsCalibration>() ? static_cast<ICfsCalibration*>(this)
                                                         : AmsBackendMock::capability(tag);
    }
    AmsError calibrate_cutter(std::function<void(bool, const std::string&)>) override {
        return AmsErrorHelper::success();
    }
    AmsError start_chute_calibration(std::function<void()> on_ready, ChuteStepFailed on_failed,
                                     std::shared_ptr<std::atomic<bool>> cancel) override {
        ++starts;
        ready = std::move(on_ready);
        start_failed = std::move(on_failed);
        token = std::move(cancel);
        return AmsErrorHelper::success();
    }
    AmsError jog_chute_x(float delta) override {
        x_jogs.push_back(delta);
        return AmsErrorHelper::success();
    }
    AmsError jog_chute_y(float delta) override {
        y_jogs.push_back(delta);
        return AmsErrorHelper::success();
    }
    AmsError save_chute_position(std::function<void()>, ChuteSaveFailed on_failed) override {
        save_failed = std::move(on_failed);
        return save_result;
    }
    AmsError exit_chute_calibration() override {
        ++exits;
        return AmsErrorHelper::success();
    }
    bool last_chute_saved_position(double&, double&) const override {
        return false;
    }
    std::optional<ChuteWiperLine> chute_wiper() const override {
        return wiper;
    }

    int starts = 0;
    int exits = 0;
    std::function<void()> ready;
    ChuteStepFailed start_failed;
    ChuteSaveFailed save_failed;
    std::shared_ptr<std::atomic<bool>> token;
    std::vector<float> x_jogs;
    std::vector<float> y_jogs;
    std::optional<ChuteWiperLine> wiper;
    AmsError save_result = AmsErrorHelper::success();
};

constexpr int kIdle = 0;
constexpr int kHoming = 1;
constexpr int kAdjusting = 2;
constexpr int kDone = 4;

class ChuteOverlayFixture : public LVGLUITestFixture {
  public:
    RecordingBackend* backend = nullptr;

    ChuteOverlayFixture() {
        for (auto& p : panels_) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels_.data());
        auto& ams = AmsState::instance();
        ams.deinit_subjects();
        auto owned = std::make_unique<RecordingBackend>(4);
        backend = owned.get();
        backend->set_operation_delay(0);
        REQUIRE(backend->start().success());
        ams.set_backend(std::move(owned));
        ams.init_subjects(true);
        SettingsManager::instance().init_subjects();
        SettingsManager::instance().reset_jog_distances();

        REQUIRE(get_cfs_chute_calibration_overlay().show(lv_screen_active()));
        settle();
        get_cfs_chute_calibration_overlay().on_activate();
    }

    ~ChuteOverlayFixture() override {
        SettingsManager::instance().reset_jog_distances();
        helix::test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
        get_cfs_chute_calibration_overlay().on_deactivate(DeactivateReason::Shutdown);
        NavigationManager::instance().go_back();
        settle();
        AmsState::instance().clear_backends();
        settle();
    }

    void settle() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }

    static void tap(const char* name) {
        lv_obj_t* btn = lv_obj_find_by_name(get_cfs_chute_calibration_overlay().get_root(), name);
        REQUIRE(btn);
        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
    }

    void tap_start() {
        tap("btn_chute_start");
    }

    void reach_adjusting() {
        tap_start();
        REQUIRE(backend->ready);
        backend->ready();
        REQUIRE(state() == kAdjusting);
    }

    static int state() {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "cfs_chute_state"));
    }

    /// Reports the head at (@p x, @p y) inside a K1 Max sized envelope, the way
    /// the status feed does.
    static void report_toolhead(double x, double y) {
        get_printer_state().motion_state().update_from_status(
            nlohmann::json{{"toolhead",
                            {{"position", {x, y, 0.0, 0.0}},
                             {"axis_minimum", {-5.0, -0.5, 0.0, 0.0}},
                             {"axis_maximum", {305.0, 307.5, 300.0, 0.0}}}}});
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Adjusting with the head at park, past the guard's settle time, and the
    /// pad laid out so a press lands where a finger would.
    void reach_settled_park() {
        report_toolhead(kParkX, kParkY);
        reach_adjusting();
        process_lvgl(ChuteJogGuard::kSettleMs + 100);
        locate_pad();
    }

    void locate_pad() {
        UITest::init(lv_screen_active());
        lv_obj_t* pad =
            lv_obj_find_by_name(get_cfs_chute_calibration_overlay().get_root(), "jog_pad");
        REQUIRE(pad);
        lv_obj_update_layout(pad);
        lv_area_t coords;
        lv_obj_get_coords(pad, &coords);
        pad_radius_ = lv_area_get_width(&coords) / 2;
        REQUIRE(pad_radius_ > 0);
        pad_x_ = coords.x1 + pad_radius_;
        pad_y_ = coords.y1 + pad_radius_;
    }

    /// A tap at the given fraction of the pad's radius from its centre.
    void tap_pad(double dx, double dy) {
        REQUIRE(UITest::click_at(pad_x_ + static_cast<int32_t>(dx * pad_radius_),
                                 pad_y_ + static_cast<int32_t>(dy * pad_radius_)));
        process_lvgl(50);
    }

    /// A press held past several repeat intervals, then released. The harness
    /// pauses periodic timers, so the periodic timer the press armed is fired by
    /// hand; one-shots armed meanwhile are left to process_lvgl().
    void hold_pad(double dx, double dy) {
        const helix::test::TimerSnapshot before;
        REQUIRE(UITest::press_at(pad_x_ + static_cast<int32_t>(dx * pad_radius_),
                                 pad_y_ + static_cast<int32_t>(dy * pad_radius_)));
        for (int i = 0; i < 40; ++i) {
            process_lvgl(50);
            helix::test::fire_new_periodic_timers(before);
        }
        REQUIRE(UITest::release());
        process_lvgl(50);
    }

    static constexpr double kParkX = 184.5;
    static constexpr double kParkY = 291.5;
    static constexpr double kInnerRing = 0.42;
    static constexpr double kOuterRing = 0.8;

  private:
    std::array<lv_obj_t*, kUiPanelCount> panels_{};
    int32_t pad_x_ = 0;
    int32_t pad_y_ = 0;
    int32_t pad_radius_ = 0;
};

} // namespace

TEST_CASE_METHOD(ChuteOverlayFixture, "Chute overlay sleep sends nothing and loses nothing",
                 "[ams][cfs][chute_overlay]") {
    auto& overlay = get_cfs_chute_calibration_overlay();

    SECTION("while adjusting: no move, and the session survives the wake") {
        reach_adjusting();
        overlay.on_deactivate(DeactivateReason::Suspended);
        CHECK(backend->exits == 0);
        overlay.on_activate();
        CHECK(state() == kAdjusting);
    }

    SECTION("while homing: the running chain is not cancelled") {
        tap_start();
        const auto token = backend->token;
        REQUIRE(token);
        overlay.on_deactivate(DeactivateReason::Suspended);
        CHECK_FALSE(token->load());
        overlay.on_activate();
        CHECK(state() == kHoming);
        CHECK_FALSE(token->load());
    }

    SECTION("leaving after a wake still re-parks and the next open starts clean") {
        reach_adjusting();
        overlay.on_deactivate(DeactivateReason::Suspended);
        overlay.on_activate();
        overlay.on_deactivate(DeactivateReason::NavigateAway);
        CHECK(backend->exits == 1);
        overlay.on_activate();
        CHECK(state() == kIdle);
    }
}

TEST_CASE_METHOD(ChuteOverlayFixture, "Leaving the chute overlay ends its running chain for good",
                 "[ams][cfs][chute_overlay]") {
    auto& overlay = get_cfs_chute_calibration_overlay();
    tap_start();
    const auto first = backend->token;
    REQUIRE(first);

    overlay.on_deactivate(DeactivateReason::NavigateAway);
    CHECK(first->load());
    // Reopening must not revive the chain still waiting on its home.
    overlay.on_activate();
    CHECK(first->load());

    tap_start();
    REQUIRE(backend->token != first);
    CHECK_FALSE(backend->token->load());
    CHECK(first->load());
}

TEST_CASE_METHOD(ChuteOverlayFixture, "Leaving mid-adjust re-parks once and ends the session",
                 "[ams][cfs][chute_overlay]") {
    auto& overlay = get_cfs_chute_calibration_overlay();
    reach_adjusting();
    overlay.on_deactivate(DeactivateReason::NavigateAway);
    CHECK(backend->exits == 1);
    CHECK(state() == kIdle);

    // A closed tree kept for a reopen can be deactivated again (a layout rebuild).
    overlay.on_deactivate(DeactivateReason::Rebuild);
    CHECK(backend->exits == 1);
}

TEST_CASE_METHOD(ChuteOverlayFixture, "A print starting mid-adjust ends the chute session",
                 "[ams][cfs][chute_overlay]") {
    reach_adjusting();
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(state() == kIdle);

    get_cfs_chute_calibration_overlay().on_deactivate(DeactivateReason::NavigateAway);
    CHECK(backend->exits == 0);
}

TEST_CASE_METHOD(ChuteOverlayFixture, "A refused chute save ends the session",
                 "[ams][cfs][chute_overlay]") {
    reach_adjusting();
    backend->save_result = AmsErrorHelper::print_active();
    tap("btn_chute_save");
    CHECK(state() == kIdle);
}

TEST_CASE_METHOD(ChuteOverlayFixture, "Chute readouts follow the live toolhead on both axes",
                 "[ams][cfs][chute_overlay]") {
    report_toolhead(184.5, 304.25);
    auto text = [](const char* widget) {
        lv_obj_t* label =
            lv_obj_find_by_name(get_cfs_chute_calibration_overlay().get_root(), widget);
        REQUIRE(label);
        return std::string(lv_label_get_text(label));
    };
    CHECK(text("chute_x_display").find("184.50") != std::string::npos);
    CHECK(text("chute_y_display").find("304.25") != std::string::npos);
}

TEST_CASE_METHOD(ChuteOverlayFixture,
                 "The chute jog pad sends each ring and axis through the guard",
                 "[ams][cfs][chute_overlay]") {
    const auto fine = get_jog_mode_distances(JogMode::Fine);

    SECTION("nothing moves before the guard has settled") {
        report_toolhead(kParkX, kParkY);
        reach_adjusting();
        locate_pad();
        tap_pad(kOuterRing, 0.0);
        CHECK(backend->x_jogs.empty());
    }

    SECTION("the four directions reach the matching axis and sign") {
        reach_settled_park();
        tap_pad(kOuterRing, 0.0);
        REQUIRE(backend->x_jogs.size() == 1);
        CHECK(backend->x_jogs[0] == Catch::Approx(fine.outer));
        tap_pad(-kInnerRing, 0.0);
        REQUIRE(backend->x_jogs.size() == 2);
        CHECK(backend->x_jogs[1] == Catch::Approx(-fine.inner));
        tap_pad(0.0, -kInnerRing);
        REQUIRE(backend->y_jogs.size() == 1);
        CHECK(backend->y_jogs[0] == Catch::Approx(fine.inner));
        tap_pad(0.0, kInnerRing);
        REQUIRE(backend->y_jogs.size() == 2);
        CHECK(backend->y_jogs[1] == Catch::Approx(-fine.inner));
    }

    SECTION("the pad is cardinal-only: a press off the diagonal moves the nearer axis") {
        reach_settled_park();
        tap_pad(0.55, -0.45);
        CHECK(backend->x_jogs.size() == 1);
        CHECK(backend->y_jogs.empty());
    }

    SECTION("the Coarse and Fine buttons switch the pad's step") {
        reach_settled_park();
        const auto coarse = get_jog_mode_distances(JogMode::Coarse);
        REQUIRE(coarse.inner != Catch::Approx(fine.inner));
        tap("jog_mode_coarse");
        tap_pad(0.0, -kInnerRing);
        tap("jog_mode_fine");
        tap_pad(0.0, -kInnerRing);
        REQUIRE(backend->y_jogs.size() == 2);
        CHECK(backend->y_jogs[0] == Catch::Approx(coarse.inner));
        CHECK(backend->y_jogs[1] == Catch::Approx(fine.inner));
    }

    SECTION("past park a coarse X tap is refused and a fine one goes out") {
        reach_settled_park();
        tap_pad(0.0, -kOuterRing);
        REQUIRE(backend->y_jogs.size() == 1);
        tap_pad(kOuterRing, 0.0);
        CHECK(backend->x_jogs.empty());
        REQUIRE(fine.inner <= ChuteJogGuard::kFineStepMm + ChuteJogGuard::kStepToleranceMm);
        tap_pad(kInnerRing, 0.0);
        CHECK(backend->x_jogs.size() == 1);
    }

    SECTION("past park a held X key sends one step, at park it repeats") {
        reach_settled_park();
        hold_pad(kInnerRing, 0.0);
        const size_t at_park = backend->x_jogs.size();
        CHECK(at_park > 1);

        tap_pad(0.0, -kOuterRing);
        REQUIRE(backend->y_jogs.size() == 1);
        hold_pad(kInnerRing, 0.0);
        CHECK(backend->x_jogs.size() == at_park + 1);
    }
}

TEST_CASE_METHOD(ChuteOverlayFixture,
                 "A held jog leaves a one-shot that re-arms itself to its period",
                 "[ams][cfs][chute_overlay]") {
    reach_settled_park();
    // A trailing debounce that is not due yet re-arms from its own callback,
    // the way NavigationManager's heap trim waits out its interval.
    int fires = 0;
    helix::ui::CoalescedTimer rearming(100);
    std::function<void()> rearm = [&]() {
        ++fires;
        rearming.schedule(rearm);
    };
    rearming.schedule(rearm);

    hold_pad(kInnerRing, 0.0);

    REQUIRE(fires > 0);
    CHECK(fires <= 25);
    CHECK(helix::test::armed_timer_count(&rearming) == 1);
}

TEST_CASE_METHOD(ChuteOverlayFixture, "The chute overlay stops Y short of the backend's wiper",
                 "[ams][cfs][chute_overlay][2007]") {
    const auto fine = get_jog_mode_distances(JogMode::Fine);
    constexpr double kGap = 3.8;
    constexpr double kAllowed = kGap - ChuteJogGuard::kWiperMarginMm;
    constexpr int kTaps = 5;
    REQUIRE(kTaps * fine.outer > kAllowed);
    backend->wiper = ChuteWiperLine{kParkX + 1.0, kParkX + 25.0, kParkY + kGap};
    reach_settled_park();
    report_toolhead(kParkX + 1.0, kParkY);

    for (int i = 0; i < kTaps; ++i) {
        tap_pad(0.0, -kOuterRing);
    }
    double total = 0.0;
    for (float d : backend->y_jogs) {
        total += d;
    }
    CHECK(total == Catch::Approx(kAllowed));
}

TEST_CASE_METHOD(ChuteOverlayFixture,
                 "The chute overlay jogs into a rear service zone past the print area",
                 "[ams][cfs][chute_overlay][bounds]") {
    // A K2 whose firmware caps whole-bed motion at Y 352 while the chute sits
    // in the zone behind it, up to 380. Park just inside the print area.
    constexpr double kZoneParkY = 351.5;
    const double kPrintAreaYMax = 352.0;
    const auto report = [kPrintAreaYMax](double x, double y) {
        get_printer_state().motion_state().update_from_status(
            nlohmann::json{{"toolhead",
                            {{"position", {x, y, 0.0, 0.0}},
                             {"axis_minimum", {-4.0, -6.2, 0.0, 0.0}},
                             {"axis_maximum", {352.5, 380.0, 352.5, 0.0}}}},
                           {"extended_zone_transform", {{"standard_y_max", kPrintAreaYMax}}}});
        helix::ui::UpdateQueue::instance().drain();
    };
    report(kParkX, kZoneParkY);
    reach_adjusting();
    process_lvgl(ChuteJogGuard::kSettleMs + 100);
    locate_pad();
    REQUIRE(get_printer_state().motion_state().get_axis_bounds().y_max ==
            Catch::Approx(kPrintAreaYMax));

    for (int i = 0; i < 5; ++i) {
        tap_pad(0.0, -kOuterRing);
    }
    double total = 0.0;
    for (float d : backend->y_jogs) {
        total += d;
    }
    CHECK(kZoneParkY + total > kPrintAreaYMax + 0.1);

    get_printer_state().motion_state().clear_data();
}

namespace {

MoonrakerError chute_error(MoonrakerErrorType type, std::string message) {
    MoonrakerError err;
    err.type = type;
    err.message = std::move(message);
    return err;
}

struct ToastLog {
    std::vector<std::string> shown;
    ToastLog() {
        helix::ui::set_test_notification_error_hook(
            [this](const std::string& m) { shown.push_back(m); });
    }
    ~ToastLog() {
        helix::ui::set_test_notification_error_hook(nullptr);
    }
};

} // namespace

TEST_CASE_METHOD(ChuteOverlayFixture, "Chute overlay reports each failed step once (#2007)",
                 "[ams][cfs][chute_overlay][2007]") {
    ToastLog toasts;
    const std::string envelope = R"({"code":"key165","msg":"Box did not answer","values":[]})";

    SECTION("a step Klipper raised is left to the gcode error router") {
        tap_start();
        REQUIRE(backend->start_failed);
        backend->start_failed(chute_error(MoonrakerErrorType::JSON_RPC_ERROR, envelope));
        settle();
        CHECK(toasts.shown.empty());
        CHECK(state() == kIdle);
    }

    SECTION("a step Klipper never saw is toasted, with the firmware message decoded") {
        tap_start();
        REQUIRE(backend->start_failed);
        backend->start_failed(chute_error(MoonrakerErrorType::TIMEOUT, envelope));
        settle();
        REQUIRE(toasts.shown.size() == 1);
        CHECK(toasts.shown[0].find("Box did not answer") != std::string::npos);
        CHECK(toasts.shown[0].find("key165") == std::string::npos);
        CHECK(state() == kIdle);
    }

    SECTION("a Klippy disconnect is Moonraker's answer, with no `!!` copy, so it is toasted") {
        tap_start();
        REQUIRE(backend->start_failed);
        MoonrakerError gone =
            chute_error(MoonrakerErrorType::JSON_RPC_ERROR, "Klippy Disconnected");
        gone.code = 503;
        backend->start_failed(gone);
        settle();
        CHECK(toasts.shown.size() == 1);
        CHECK(state() == kIdle);
    }

    SECTION("a park that times out after a good save names the park, not the save") {
        reach_adjusting();
        lv_obj_t* save =
            lv_obj_find_by_name(get_cfs_chute_calibration_overlay().get_root(), "btn_chute_save");
        REQUIRE(save);
        lv_obj_send_event(save, LV_EVENT_CLICKED, nullptr);
        REQUIRE(backend->save_failed);
        backend->save_failed(chute_error(MoonrakerErrorType::TIMEOUT, "Request timed out"),
                             /*position_saved=*/true);
        settle();
        REQUIRE(toasts.shown.size() == 1);
        CHECK(toasts.shown[0].find("did not return to park") != std::string::npos);
        CHECK(state() == kDone);
    }

    SECTION("a failed park after a good save ends on the done screen with a note") {
        reach_adjusting();
        lv_obj_t* save =
            lv_obj_find_by_name(get_cfs_chute_calibration_overlay().get_root(), "btn_chute_save");
        REQUIRE(save);
        lv_obj_send_event(save, LV_EVENT_CLICKED, nullptr);
        REQUIRE(backend->save_failed);
        backend->save_failed(chute_error(MoonrakerErrorType::JSON_RPC_ERROR, envelope),
                             /*position_saved=*/true);
        settle();
        CHECK(toasts.shown.empty());
        REQUIRE(state() == kDone);
        const char* text =
            lv_subject_get_string(lv_xml_get_subject(nullptr, "cfs_chute_saved_pos"));
        REQUIRE(text);
        CHECK(std::string(text).find("may still be at the chute") != std::string::npos);
    }
}

#endif // HELIX_HAS_CFS
