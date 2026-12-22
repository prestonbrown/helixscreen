// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_input_shaper_save_config.cpp
 * @brief End-to-end coverage for InputShaperPanel::save_configuration()
 *
 * This is the one path in the panel that rewrites the user's printer config, so
 * "it looked right on screen" is not enough - what matters is the bytes that
 * land back in conf.d/options.cfg. These cases drive the real
 * KlipperConfigEditor::safe_multi_edit() chain against the in-memory config root
 * the Moonraker mock serves, and assert on the uploaded file.
 *
 * Two things make that possible without a printer:
 *
 *  - A mock at 1000x simulation speed. The health monitor safe_multi_edit()
 *    runs after FIRMWARE_RESTART polls printer.info until Klippy is READY on
 *    the restarted config, and the mock's 3s restart then takes 3ms.
 *  - A 1ms poll interval and a 2s restart timeout, injected through
 *    InputShaperPanelTestAccess: room for the restart on a loaded box, where
 *    the panel's own 30s default would only lengthen a failing case.
 *
 * The health monitor runs on HttpExecutor::fast() and captures the panel's
 * config_editor_ and this fixture's MoonrakerAPIMock by reference, so no case
 * may return while it is still in flight. settle() is the join, and the fixture
 * destructor repeats it unconditionally.
 *
 * That one poll costs each async case 500ms of real time. Deliberately NOT
 * tagged [slow]: `make test-run` filters [slow] out, and a path that rewrites
 * the user's printer config should not be absent from the default run to save
 * half a second.
 */

#include "ui_modal.h"
#include "ui_panel_input_shaper.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/input_shaper_panel_test_access.h"
#include "../test_helpers/moonraker_client_mock_test_access.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "calibration_history_store.h"
#include "core/http_executor.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_calibration_state.h"
#include "printer_state.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using nlohmann::json;
using namespace helix;
using namespace helix::ui;

namespace {

constexpr const char* kRootPath = "printer.cfg";
constexpr const char* kOptionsPath = "conf.d/options.cfg";

constexpr const char* kRootCfg = "[include conf.d/*.cfg]\n[printer]\nkinematics: corexy\n";

constexpr const char* kOptionsCfg = "[input_shaper]\nshaper_freq_x: 47.4\nshaper_type_x: mzv\n"
                                    "shaper_freq_y: 35.0\nshaper_type_y: mzv\n";

/// conf.d/options.cfg for a printer that has never been shaper-calibrated.
constexpr const char* kOptionsCfgNoShaper = "[stepper_x]\nstep_pin: PA1\n"
                                            "[stepper_y]\nstep_pin: PA2\n";

/// The Voron-shaped X result: firmware recommends 2hump_ei, but mzv is one of
/// the fitted options and is what the user's chip pick refers to.
InputShaperResult make_x_result() {
    InputShaperResult r;
    r.axis = 'X';
    r.shaper_type = "2hump_ei";
    r.shaper_freq = 52.8f;
    r.vibrations = 0.4f;
    r.max_accel = 4100.0f;
    r.all_shapers = {
        {"mzv", 41.6f, 1.8f, 0.09f, 6800.0f},
        {"ei", 47.2f, 1.1f, 0.12f, 5200.0f},
        {"2hump_ei", 52.8f, 0.4f, 0.16f, 4100.0f},
    };
    return r;
}

InputShaperResult make_y_result() {
    InputShaperResult r;
    r.axis = 'Y';
    r.shaper_type = "3hump_ei";
    r.shaper_freq = 44.9f;
    r.vibrations = 0.3f;
    r.max_accel = 3300.0f;
    r.all_shapers = {
        {"mzv", 32.6f, 2.4f, 0.11f, 5100.0f},
        {"ei", 38.0f, 1.5f, 0.14f, 4400.0f},
        {"3hump_ei", 44.9f, 0.3f, 0.19f, 3300.0f},
    };
    return r;
}

/// CSV-side curves. Deliberately NOT in the same order as all_shapers, and
/// deliberately carrying the rounded CSV frequency - resolve_selected_shaper()
/// joins by name and prefers the console's number, and a test that seeded them
/// identically could not tell the difference.
std::vector<ShaperResponseCurve> make_curves() {
    return {
        {"EI", 47.0f, {}},
        {"MZV", 42.0f, {}},
    };
}

/// Index of the mzv chip within make_curves().
constexpr int kMzvChip = 1;

bool has_substr(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

/// Collects the toasts ToastManager raises while it is alive. The real manager
/// is excluded from the test build, so the stub's hook is the only way to see
/// whether the user was actually told anything.
class ToastRecorder {
  public:
    ToastRecorder() {
        set_test_toast_hook(
            [this](ToastSeverity, const std::string& msg, uint32_t) { messages_.push_back(msg); });
    }
    ~ToastRecorder() {
        set_test_toast_hook(nullptr);
    }
    ToastRecorder(const ToastRecorder&) = delete;
    ToastRecorder& operator=(const ToastRecorder&) = delete;

    [[nodiscard]] bool saw(const std::string& needle) const {
        for (const auto& m : messages_) {
            if (has_substr(m, needle))
                return true;
        }
        return false;
    }

    [[nodiscard]] const std::vector<std::string>& messages() const {
        return messages_;
    }

  private:
    std::vector<std::string> messages_;
};

class SaveConfigFixture : public LVGLUITestFixture {
  public:
    SaveConfigFixture() : api_(client_, state_), panel_(get_global_input_shaper_panel()) {
        MoonrakerClientTestAccess::force_connection_state(client_, ConnectionState::CONNECTED);
        client_.set_simulation_speedup(1000.0);
        get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);

        seed_config({{kRootPath, kRootCfg}, {kOptionsPath, kOptionsCfg}});

        helix::ui::modal_init_subjects();
        panel_.init_subjects();
        panel_.set_api(&client_, &api_);
        ::InputShaperPanelTestAccess::set_save_restart_timeout_ms(panel_, kRestartTimeoutMs);
        ::InputShaperPanelTestAccess::set_restart_poll_interval(panel_, kRestartPollInterval);
        ::InputShaperPanelTestAccess::clear_results(panel_);
        UpdateQueue::instance().drain();
    }

    ~SaveConfigFixture() override {
        while (lv_obj_t* top = Modal::get_top()) {
            Modal::hide(top);
            UpdateQueue::instance().drain();
        }
        // Never leave a worker holding &api_ / &panel_.config_editor_ - the
        // fixture members below are about to be destroyed. A case that already
        // called settle() finds this a no-op.
        join_worker(kJoinTimeoutMs);
        UpdateQueue::instance().drain();

        panel_.on_deactivate(DeactivateReason::NavigateAway);
        panel_.set_api(nullptr, nullptr);
        ::InputShaperPanelTestAccess::clear_results(panel_);
        UpdateQueue::instance().drain();
    }

    void seed_config(std::map<std::string, std::string> files) {
        api_.set_config_files(std::move(files));
    }

    /// Wait for the whole async chain to finish and apply everything it queued
    /// back onto the main thread. Returns false if the worker outlived the
    /// budget, which every case asserts on rather than reading a half-written
    /// config.
    bool settle() {
        // The config walk downloads from the main thread, so the queue runs it
        // up to the write and the restart before there is a worker to join.
        UpdateQueue::instance().drain_until_empty();
        bool joined = join_worker(kJoinTimeoutMs);
        UpdateQueue::instance().drain();
        return joined;
    }

    std::string uploaded(const char* path) const {
        auto content = api_.get_uploaded_config(path);
        return content.value_or("<absent>");
    }

    MoonrakerClientMock client_;
    PrinterState state_;
    MoonrakerAPIMock api_;
    InputShaperPanel& panel_;

  private:
    /// The join budget clears the restart timeout with room for a loaded CI box.
    static constexpr uint32_t kRestartTimeoutMs = 2000;
    static constexpr std::chrono::milliseconds kRestartPollInterval{1};
    static constexpr uint32_t kJoinTimeoutMs = 20000;

    bool join_worker(uint32_t timeout_ms) {
        return wait_until([] { return helix::http::HttpExecutor::fast().inflight() == 0; },
                          timeout_ms);
    }
};

} // namespace

// The chip the user picked is what gets written

TEST_CASE_METHOD(SaveConfigFixture,
                 "save_configuration writes the selected shaper, not the "
                 "firmware recommendation",
                 "[input_shaper][save_config]") {
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'X', make_x_result(), make_curves(), kMzvChip);
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'Y', make_y_result(), make_curves(), kMzvChip);

    ::InputShaperPanelTestAccess::save(panel_);
    REQUIRE(settle());

    const std::string written = uploaded(kOptionsPath);

    CHECK(has_substr(written, "shaper_type_x: mzv"));
    CHECK(has_substr(written, "shaper_freq_x: 41.6"));
    CHECK(has_substr(written, "shaper_type_y: mzv"));
    CHECK(has_substr(written, "shaper_freq_y: 32.6"));

    // The firmware's own pick must not survive anywhere in the file - not as a
    // type and not as its frequency.
    CHECK_FALSE(has_substr(written, "2hump_ei"));
    CHECK_FALSE(has_substr(written, "3hump_ei"));
    CHECK_FALSE(has_substr(written, "52.8"));
    CHECK_FALSE(has_substr(written, "44.9"));
}

// No chip selected falls back to the recommendation

TEST_CASE_METHOD(SaveConfigFixture,
                 "save_configuration falls back to the recommendation when no chip is selected",
                 "[input_shaper][save_config]") {
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'X', make_x_result(), make_curves(), -1);
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'Y', make_y_result(), make_curves(), -1);

    ::InputShaperPanelTestAccess::save(panel_);
    REQUIRE(settle());

    const std::string written = uploaded(kOptionsPath);

    CHECK(has_substr(written, "shaper_type_x: 2hump_ei"));
    CHECK(has_substr(written, "shaper_freq_x: 52.8"));
    CHECK(has_substr(written, "shaper_type_y: 3hump_ei"));
    CHECK(has_substr(written, "shaper_freq_y: 44.9"));

    // The old values are replaced in place, not left behind alongside the new.
    CHECK_FALSE(has_substr(written, "shaper_freq_x: 47.4"));
    CHECK_FALSE(has_substr(written, "shaper_freq_y: 35.0"));
}

// Nothing valid writes nothing at all

TEST_CASE_METHOD(SaveConfigFixture, "save_configuration with no valid result uploads nothing",
                 "[input_shaper][save_config]") {
    SECTION("both axes empty") {
        // clear_results() in the fixture already left both axes default-constructed.
    }

    SECTION("a result with a type but no frequency") {
        InputShaperResult bad;
        bad.shaper_type = "mzv";
        bad.shaper_freq = 0.0f;
        ::InputShaperPanelTestAccess::seed_axis(panel_, 'X', bad, {}, -1);
        ::InputShaperPanelTestAccess::seed_axis(panel_, 'Y', bad, {}, -1);
    }

    SECTION("a result with a frequency but no type") {
        InputShaperResult bad;
        bad.shaper_freq = 41.6f;
        ::InputShaperPanelTestAccess::seed_axis(panel_, 'X', bad, {}, -1);
        ::InputShaperPanelTestAccess::seed_axis(panel_, 'Y', bad, {}, -1);
    }

    REQUIRE_NOTHROW(::InputShaperPanelTestAccess::save(panel_));
    REQUIRE(settle());

    // Byte-identical to what was seeded: no upload, no backup rewrite, no
    // half-written axis.
    CHECK(uploaded(kOptionsPath) == std::string(kOptionsCfg));
    CHECK(uploaded(kRootPath) == std::string(kRootCfg));
}

// A printer that has never been calibrated has no [input_shaper] to edit

TEST_CASE_METHOD(SaveConfigFixture, "save_configuration creates [input_shaper] when it is absent",
                 "[input_shaper][save_config]") {
    seed_config({{kRootPath, kRootCfg}, {kOptionsPath, kOptionsCfgNoShaper}});

    ::InputShaperPanelTestAccess::seed_axis(panel_, 'X', make_x_result(), make_curves(), kMzvChip);
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'Y', make_y_result(), make_curves(), kMzvChip);

    ::InputShaperPanelTestAccess::save(panel_);
    REQUIRE(settle());

    // Whichever file the editor decided owns the new section, exactly one of
    // them must now carry a complete [input_shaper].
    const std::string root = uploaded(kRootPath);
    const std::string options = uploaded(kOptionsPath);
    const std::string written = has_substr(options, "[input_shaper]") ? options : root;

    INFO("printer.cfg:\n" << root << "\nconf.d/options.cfg:\n" << options);

    CHECK(has_substr(written, "[input_shaper]"));
    CHECK(has_substr(written, "shaper_type_x: mzv"));
    CHECK(has_substr(written, "shaper_freq_x: 41.6"));
    CHECK(has_substr(written, "shaper_type_y: mzv"));
    CHECK(has_substr(written, "shaper_freq_y: 32.6"));

    // Creating the section must not eat what was already in the file.
    CHECK(has_substr(options, "[stepper_x]"));
    CHECK(has_substr(options, "step_pin: PA2"));
}

// Saving is a config rewrite, never SAVE_CONFIG

TEST_CASE_METHOD(SaveConfigFixture, "save_configuration never issues SAVE_CONFIG",
                 "[input_shaper][save_config]") {
    client_.clear_gcode_script_history();

    ::InputShaperPanelTestAccess::seed_axis(panel_, 'X', make_x_result(), make_curves(), kMzvChip);
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'Y', make_y_result(), make_curves(), kMzvChip);

    ::InputShaperPanelTestAccess::save(panel_);
    REQUIRE(settle());

    // SAVE_CONFIG would persist whatever SHAPER_CALIBRATE staged - the
    // firmware's recommendation - and silently overwrite the chip the user
    // picked, which is the whole reason this path rewrites the file itself.
    for (const auto& script : client_.gcode_script_history()) {
        INFO("gcode issued: " << script);
        CHECK_FALSE(has_substr(script, "SAVE_CONFIG"));
    }

    // Guard against the assertion above passing because nothing was recorded at
    // all: the config really was rewritten on this run.
    CHECK(has_substr(uploaded(kOptionsPath), "shaper_type_x: mzv"));
}

// The panel is already gone when the verdict lands
//
// handle_save_clicked() calls save_configuration() and then immediately
// clear_results() / set_state(IDLE) / go_back(), so every safe_multi_edit()
// callback fires against an expired panel token. Routing the toast through that
// token dropped the whole callback - including the one message that tells the
// user Klipper failed to restart and their config was rolled back.

TEST_CASE_METHOD(SaveConfigFixture, "the auto-revert warning survives the panel closing",
                 "[input_shaper][save_config]") {
    // Klippy refusing the restarted config is what drives safe_multi_edit()
    // into its revert branch, which is the only path that produces this warning.
    client_.set_restart_outcome(MoonrakerClientMock::KlippyState::ERROR);

    ::InputShaperPanelTestAccess::seed_axis(panel_, 'X', make_x_result(), make_curves(), kMzvChip);
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'Y', make_y_result(), make_curves(), kMzvChip);

    ToastRecorder toasts;

    ::InputShaperPanelTestAccess::save(panel_);

    // Exactly what handle_save_clicked() does the instant save_configuration()
    // returns: OverlayBase::on_deactivate() invalidates lifetime_, expiring
    // every token the async chain is holding.
    panel_.on_deactivate(DeactivateReason::NavigateAway);

    REQUIRE(settle());

    INFO("toasts seen: " << toasts.messages().size());
    CHECK(toasts.saw("Failed to save configuration"));
}

TEST_CASE_METHOD(SaveConfigFixture, "the success toast survives the panel closing",
                 "[input_shaper][save_config][pa_mutation]") {
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'X', make_x_result(), make_curves(), kMzvChip);
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'Y', make_y_result(), make_curves(), kMzvChip);
    // The restart loads what was written, and the save is judged on it.
    client_.set_config_settings_section("input_shaper", {{"shaper_type_x", "mzv"},
                                                         {"shaper_freq_x", 41.6},
                                                         {"shaper_type_y", "mzv"},
                                                         {"shaper_freq_y", 32.6}});

    ToastRecorder toasts;

    ::InputShaperPanelTestAccess::save(panel_);
    panel_.on_deactivate(DeactivateReason::NavigateAway);

    REQUIRE(settle());

    CHECK(toasts.saw("Input shaper settings applied!"));
    // A section the config did not have yet loads by restarting Klipper, and says so.
    CHECK(toasts.messages().size() >= 2);
    CHECK(toasts.saw("Klipper restarting"));
    CHECK_FALSE(toasts.saw("Firmware restarting"));

    // The write itself still happened - the toast is not standing in for it.
    CHECK(has_substr(uploaded(kOptionsPath), "shaper_type_x: mzv"));
}

// A config that already has [input_shaper] takes the values live

TEST_CASE_METHOD(SaveConfigFixture,
                 "a one-axis live save keeps the other axis and the damping ratios in the note",
                 "[input_shaper][save_config][live]") {
    InputShaperConfig before;
    before.is_configured = true;
    before.shaper_type_x = "mzv";
    before.shaper_freq_x = 47.4f;
    before.shaper_type_y = "ei";
    before.shaper_freq_y = 35.0f;
    before.damping_ratio_x = 0.12f;
    before.damping_ratio_y = 0.08f;
    ::InputShaperPanelTestAccess::seed_config_before(panel_, before);
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'X', make_x_result(), make_curves(), kMzvChip);

    ::InputShaperPanelTestAccess::save(panel_);
    REQUIRE(settle());

    const auto applied = get_printer_state().calibration_state().applied_input_shaper();
    REQUIRE(applied.has_value());
    CHECK(applied->shaper_freq_x == Catch::Approx(41.6f));
    CHECK(applied->shaper_type_y == "ei");
    CHECK(applied->shaper_freq_y == Catch::Approx(35.0f));
    CHECK(applied->damping_ratio_x == Catch::Approx(0.12f));
    CHECK(applied->damping_ratio_y == Catch::Approx(0.08f));
    get_printer_state().calibration_state().reset_klippy_volatile();
}

TEST_CASE_METHOD(SaveConfigFixture,
                 "a live save over the calibration's staged shaper writes nothing until asked",
                 "[input_shaper][save_config][live][staged]") {
    InputShaperConfig before;
    before.is_configured = true;
    before.shaper_type_x = "mzv";
    before.shaper_freq_x = 47.4f;
    ::InputShaperPanelTestAccess::seed_config_before(panel_, before);
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'X', make_x_result(), make_curves(), kMzvChip);
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'Y', make_y_result(), make_curves(), kMzvChip);
    // SHAPER_CALIBRATE staged its own pick for SAVE_CONFIG.
    helix::MoonrakerClientMockTestAccess::stage_config_change(client_, "input_shaper",
                                                              "shaper_type_x", "2hump_ei");
    client_.clear_gcode_script_history();

    ToastRecorder toasts;
    ::InputShaperPanelTestAccess::save(panel_);
    REQUIRE(settle());

    CHECK_FALSE(toasts.saw("Input shaper settings applied!"));
    CHECK_FALSE(has_substr(uploaded(kOptionsPath), "shaper_freq_x: 41.6"));
    for (const auto& script : client_.gcode_script_history()) {
        CHECK_FALSE(has_substr(script, "SET_INPUT_SHAPER"));
    }
    // Waiting on the user's yes: no restart went out either.
    CHECK_FALSE(toasts.saw("restarting"));
}

namespace {

/// A shaper save over values the calibration staged for SAVE_CONFIG: the panel asks first.
void seed_staged_save(SaveConfigFixture& f, MoonrakerClientMock& client, InputShaperPanel& panel) {
    InputShaperConfig before;
    before.is_configured = true;
    before.shaper_type_x = "mzv";
    before.shaper_freq_x = 47.4f;
    ::InputShaperPanelTestAccess::seed_config_before(panel, before);
    ::InputShaperPanelTestAccess::seed_axis(panel, 'X', make_x_result(), make_curves(), kMzvChip);
    ::InputShaperPanelTestAccess::seed_axis(panel, 'Y', make_y_result(), make_curves(), kMzvChip);
    helix::MoonrakerClientMockTestAccess::stage_config_change(client, "input_shaper",
                                                              "shaper_type_x", "2hump_ei");
    client.clear_gcode_script_history();
    (void)f;
}

} // namespace

TEST_CASE_METHOD(SaveConfigFixture, "the staged-values question: Save and Restart saves the pick",
                 "[input_shaper][save_config][staged][modal]") {
    seed_staged_save(*this, client_, panel_);
    ::InputShaperPanelTestAccess::save(panel_);
    UpdateQueue::instance().drain_until_empty();
    process_lvgl(50);

    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    CHECK_FALSE(has_substr(uploaded(kOptionsPath), "shaper_freq_x: 41.6"));

    lv_obj_t* yes = lv_obj_find_by_name(dialog, "btn_primary");
    REQUIRE(yes != nullptr);
    lv_obj_send_event(yes, LV_EVENT_CLICKED, nullptr);
    UpdateQueue::instance().drain();
    panel_.on_deactivate(DeactivateReason::NavigateAway);
    REQUIRE(settle());

    CHECK(has_substr(uploaded(kOptionsPath), "shaper_freq_x: 41.6"));
    CHECK(has_substr(uploaded(kOptionsPath), "shaper_type_x: mzv"));
}

TEST_CASE_METHOD(SaveConfigFixture,
                 "the staged-values question: Cancel leaves everything as it was",
                 "[input_shaper][save_config][staged][modal]") {
    seed_staged_save(*this, client_, panel_);
    ::InputShaperPanelTestAccess::save(panel_);
    UpdateQueue::instance().drain_until_empty();
    process_lvgl(50);

    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    lv_obj_t* no = lv_obj_find_by_name(dialog, "btn_secondary");
    REQUIRE(no != nullptr);
    lv_obj_send_event(no, LV_EVENT_CLICKED, nullptr);
    UpdateQueue::instance().drain();
    REQUIRE(settle());

    CHECK(Modal::get_top() == nullptr);
    CHECK(uploaded(kOptionsPath) == kOptionsCfg);
    for (const auto& script : client_.gcode_script_history()) {
        CHECK_FALSE(has_substr(script, "SET_INPUT_SHAPER"));
        CHECK_FALSE(has_substr(script, "RESTART"));
    }
}

TEST_CASE_METHOD(SaveConfigFixture,
                 "save_configuration applies the shaper live when the config already has one",
                 "[input_shaper][save_config][live]") {
    InputShaperConfig before;
    before.is_configured = true;
    before.shaper_type_x = "mzv";
    before.shaper_freq_x = 47.4f;
    before.shaper_type_y = "mzv";
    before.shaper_freq_y = 35.0f;
    ::InputShaperPanelTestAccess::seed_config_before(panel_, before);
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'X', make_x_result(), make_curves(), kMzvChip);
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'Y', make_y_result(), make_curves(), kMzvChip);
    client_.clear_gcode_script_history();

    ToastRecorder toasts;
    ::InputShaperPanelTestAccess::save(panel_);
    // handle_save_clicked() closes the panel the moment save returns.
    panel_.on_deactivate(DeactivateReason::NavigateAway);
    REQUIRE(settle());

    CHECK(has_substr(uploaded(kOptionsPath), "shaper_freq_x: 41.6"));
    CHECK(toasts.saw("Input shaper settings applied!"));
    // Nothing restarts: no announcement, and the values go to the running Klipper.
    CHECK_FALSE(toasts.saw("restarting"));
    bool sent = false;
    for (const auto& script : client_.gcode_script_history()) {
        sent = sent || script == "SET_INPUT_SHAPER SHAPER_TYPE_X=mzv SHAPER_FREQ_X=41.6 "
                                 "SHAPER_TYPE_Y=mzv SHAPER_FREQ_Y=32.6";
    }
    CHECK(sent);

    // The config file still holds the old shaper until Klipper restarts, so the
    // printer's current shaper is the one just applied.
    const auto applied = get_printer_state().calibration_state().applied_input_shaper();
    REQUIRE(applied.has_value());
    CHECK(applied->shaper_type_x == "mzv");
    CHECK(applied->shaper_freq_x == Catch::Approx(41.6f));
    get_printer_state().calibration_state().reset_klippy_volatile();
}

// The Calibration screen records the shaper the Save button kept.

TEST_CASE_METHOD(SaveConfigFixture, "the Save button records the saved shaper for both axes",
                 "[input_shaper][save_config][history]") {
    auto& history = helix::calibration::CalibrationHistory::instance();
    history.clear();
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'X', make_x_result(), make_curves(), kMzvChip);
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'Y', make_y_result(), make_curves(), kMzvChip);
    client_.set_config_settings_section("input_shaper", {{"shaper_type_x", "mzv"},
                                                         {"shaper_freq_x", 41.6},
                                                         {"shaper_type_y", "mzv"},
                                                         {"shaper_freq_y", 32.6}});
    REQUIRE(history.entry("input_shaper") == nullptr);

    panel_.handle_save_clicked();
    REQUIRE(settle());

    const auto* entry = history.entry("input_shaper");
    REQUIRE(entry != nullptr);
    CHECK(entry->values["x"]["type"] == "mzv");
    CHECK(entry->values["x"]["freq"].get<double>() == Catch::Approx(41.6));
    CHECK(entry->values["y"]["type"] == "mzv");
    CHECK(entry->values["y"]["freq"].get<double>() == Catch::Approx(32.6));
    history.clear();
}

TEST_CASE_METHOD(SaveConfigFixture, "a shaper saved for the next restart is recorded too",
                 "[input_shaper][save_config][history]") {
    auto& history = helix::calibration::CalibrationHistory::instance();
    history.clear();
    InputShaperConfig before;
    before.is_configured = true;
    before.shaper_type_x = "mzv";
    before.shaper_freq_x = 47.4f;
    before.shaper_type_y = "mzv";
    before.shaper_freq_y = 35.0f;
    ::InputShaperPanelTestAccess::seed_config_before(panel_, before);
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'X', make_x_result(), make_curves(), kMzvChip);
    ::InputShaperPanelTestAccess::seed_axis(panel_, 'Y', make_y_result(), make_curves(), kMzvChip);
    auto* previous_api = get_moonraker_api();

    panel_.handle_save_clicked();
    // The printer changes while the save is in flight: the file is written, the live command
    // is not sent, and the next restart reads the shaper.
    set_moonraker_api(&api_);
    REQUIRE(settle());
    set_moonraker_api(previous_api);

    CHECK(history.entry("input_shaper") != nullptr);
    history.clear();
}
