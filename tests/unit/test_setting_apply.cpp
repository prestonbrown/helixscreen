// SPDX-License-Identifier: GPL-3.0-or-later

// settings_apply: which route a change takes, what happens in which order, and what each
// failure leaves behind. The setting rules are pure and checked on their output.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scoped_env.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "setting_apply.h"
#include "setting_rules.h"
#include "test_helpers/mock_client_subclass.h"

#include <algorithm>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::settings_apply;
using helix::system::ConfigEdit;
using json = nlohmann::json;

namespace {

/// Records what the applier sends and answers the readback query from the test.
class SettingMockClient : public helix::testing::MockClientSubclass {
  public:
    SettingMockClient() {
        set_simulation_speedup(1000.0);
    }

    /// Fails printer.gcode.script with this text when non-empty.
    std::string gcode_error;
    /// What a printer.objects.query for a status object answers; null leaves it to the mock.
    json status_reply;
    bool fail_status_query = false;
    /// configfile.settings a restart's verification reads; null leaves it to the mock.
    json settings_reply;
    /// configfile.save_config_pending_items: the values a calibration staged. Null answers none.
    json pending_reply;
    bool fail_pending_query = false;
    /// What printer.info answers (state, message) while it returns a non-empty state; an
    /// empty state leaves the answer to the mock.
    std::function<std::pair<std::string, std::string>()> info_override;
    /// Runs when the live command arrives.
    std::function<void()> on_gcode;
    /// Runs on every request, with its method, before it is answered.
    std::function<void(const std::string&)> on_call;

    std::vector<std::string> methods() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<std::string> out;
        for (const auto& call : calls_)
            out.push_back(call.first);
        return out;
    }
    std::vector<std::string> scripts() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<std::string> out;
        for (const auto& [method, params] : calls_) {
            if (method == "printer.gcode.script")
                out.push_back(params.value("script", ""));
        }
        return out;
    }
    /// Whether a file was copied over @p dest: the editor's way of putting a backup back.
    bool copied_over(const std::string& dest) const {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [method, params] : calls_) {
            if (method == "server.files.copy" && params.value("dest", "") == dest)
                return true;
        }
        return false;
    }
    size_t count(const std::string& method) const {
        size_t n = 0;
        for (const auto& m : methods())
            n += m == method ? 1 : 0;
        return n;
    }

    RequestId
    send_jsonrpc(const std::string& method, const json& params,
                 helix::SharedCallback<void(const json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb,
                 uint32_t timeout_ms = 0, bool silent = false,
                 std::optional<rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            calls_.emplace_back(method, params);
        }
        if (on_call)
            on_call(method);
        if (method == "printer.info" && info_override) {
            const auto [state, message] = info_override();
            if (!state.empty()) {
                if (success_cb)
                    success_cb({{"result", {{"state", state}, {"state_message", message}}}});
                return 0;
            }
        }
        if (method == "printer.gcode.script") {
            if (on_gcode)
                on_gcode();
            if (!gcode_error.empty()) {
                if (error_cb)
                    error_cb(MoonrakerError::unknown(gcode_error, method));
                return 0;
            }
        }
        if (method == "printer.objects.query" && params.contains("objects")) {
            const bool config = params["objects"].contains("configfile");
            if (config && params["objects"]["configfile"].dump().find("save_config_pending") !=
                              std::string::npos) {
                if (fail_pending_query) {
                    if (error_cb)
                        error_cb(MoonrakerError::unknown("no answer", method));
                    return 0;
                }
                if (success_cb) {
                    json items = pending_reply.is_null() ? json::object() : pending_reply;
                    success_cb(
                        {{"result",
                          {{"status", {{"configfile", {{"save_config_pending_items", items}}}}}}}});
                }
                return 0;
            }
            if (config && !settings_reply.is_null()) {
                if (success_cb)
                    success_cb({{"result",
                                 {{"status", {{"configfile", {{"settings", settings_reply}}}}}}}});
                return 0;
            }
            if (!config && fail_status_query) {
                if (error_cb)
                    error_cb(MoonrakerError::unknown("no answer", method));
                return 0;
            }
            if (!config && !status_reply.is_null()) {
                if (success_cb)
                    success_cb({{"result", {{"status", status_reply}}}});
                return 0;
            }
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

  private:
    mutable std::mutex mutex_;
    std::vector<std::pair<std::string, json>> calls_;
};

const std::string kConfig = "[printer]\nkinematics: corexy\n[extruder]\npressure_advance: 0.04\n";

struct Outcomes {
    std::vector<Result> results;
};

/// A mock printer with a config, and the applier under test.
struct Bench {
    PrinterState state;
    helix::testing::ShutdownFirst<SettingMockClient> client;
    MoonrakerAPIMock api{client, state};
    Outcomes seen;

    explicit Bench(const std::string& config = kConfig) {
        api.set_config_files({{"printer.cfg", config}});
        MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
        client.status_reply = {{"extruder", {{"pressure_advance", 0.0375}}}};
        get_printer_state().set_klippy_state_sync(KlippyState::READY);
    }

    SettingApplier::Done recorder() {
        return [this](const Result& r) { seen.results.push_back(r); };
    }

    std::string config_now() const {
        return api.get_uploaded_config("printer.cfg").value_or(std::string());
    }
};

/// Pump the main thread until the applier answered, or the wait gives out.
bool wait_for_result(LVGLTestFixture& fixture, Bench& bench, size_t count = 1) {
    return fixture.wait_until(
        [&bench, count]() {
            helix::ui::UpdateQueue::instance().drain();
            return bench.seen.results.size() >= count;
        },
        15000);
}

SettingChange pa_change(float k = 0.0375f) {
    return rules::pressure_advance("extruder", k);
}

} // namespace

TEST_CASE("a change with a live command goes the live route, any other restarts",
          "[settings_apply][rules]") {
    CHECK(route_for(pa_change()) == Route::Live);
    CHECK(route_for(rules::restart_only(
              "probe", {{ConfigEdit::Type::SET_VALUE, "samples", "3"}})) == Route::Restart);
}

TEST_CASE("the setting rules name the file, the command and the readback together",
          "[settings_apply][rules]") {
    SECTION("pressure advance") {
        const auto change = rules::pressure_advance("extruder1", 0.0375f);
        CHECK(change.section == "extruder1");
        REQUIRE(change.edits.size() == 1);
        CHECK(change.edits[0].type == ConfigEdit::Type::ADD_KEY);
        CHECK(change.edits[0].key == "pressure_advance");
        CHECK(change.edits[0].value == "0.0375");
        CHECK(change.live_gcode == "SET_PRESSURE_ADVANCE EXTRUDER=extruder1 ADVANCE=0.0375");
        REQUIRE(change.readbacks.size() == 1);
        CHECK(change.readbacks[0].object == "extruder1");
        CHECK(change.readbacks[0].field == "pressure_advance");
        CHECK(change.readbacks[0].value == Catch::Approx(0.0375));
    }
    SECTION("a K beyond the firmware's range is clamped in the file and the command alike") {
        const auto change = rules::pressure_advance("extruder", 99.0f);
        REQUIRE(change.edits.size() == 1);
        CHECK(change.live_gcode.find("ADVANCE=" + change.edits[0].value) != std::string::npos);
        CHECK(change.readbacks[0].value == Catch::Approx(std::stod(change.edits[0].value)));
    }
    SECTION("nonlinear pressure advance comments out the plain K") {
        pa::NonlinearValues v;
        v.model = pa::ModelKind::Recipr;
        v.linear_advance = 0.02f;
        v.nonlinear_offset = 0.5f;
        const auto change = rules::nonlinear_pressure_advance("extruder", v);
        bool commented = false;
        bool has_model = false;
        for (const auto& e : change.edits) {
            commented = commented ||
                        (e.key == "pressure_advance" && e.type == ConfigEdit::Type::REMOVE_KEY);
            has_model = has_model || (e.key == "pressure_advance_model" && e.value == "recipr");
        }
        CHECK(commented);
        CHECK(has_model);
        CHECK(change.live_gcode.find("MODEL=recipr") != std::string::npos);
        REQUIRE(change.expected.size() == 1);
        CHECK(change.expected[0].value == "recipr");
        CHECK(change.readbacks.size() == 5);
    }
    SECTION("a shaper has a command only where the config already has the section") {
        const std::vector<ConfigEdit> edits = {
            {ConfigEdit::Type::ADD_KEY, "shaper_type_x", "mzv"},
            {ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"},
            {ConfigEdit::Type::ADD_KEY, "shaper_type_y", "ei"},
            {ConfigEdit::Type::ADD_KEY, "shaper_freq_y", "38.2"}};
        const auto live = rules::input_shaper(edits, true);
        CHECK(live.live_gcode == "SET_INPUT_SHAPER SHAPER_TYPE_X=mzv SHAPER_FREQ_X=41.6 "
                                 "SHAPER_TYPE_Y=ei SHAPER_FREQ_Y=38.2");
        CHECK(live.readbacks.empty());
        CHECK(live.edits.size() == 4);
        const auto fresh = rules::input_shaper(edits, false);
        CHECK(fresh.live_gcode.empty());
        CHECK(route_for(fresh) == Route::Restart);
    }
    SECTION("a nozzle plan maps by kind") {
        nozzle_size::ChangePlan plan;
        plan.section = "extruder1";
        plan.key = "nozzle_diameter";
        plan.value = "0.6";
        plan.gcode = "SET_NOZZLE_DIAMETER EXTRUDER=extruder1 DIAMETER=0.6";
        plan.kind = nozzle_size::ChangePlan::Kind::ConfigThenCommand;
        auto live = rules::nozzle_size(plan);
        REQUIRE(live.has_value());
        CHECK(live->live_gcode == plan.gcode);
        REQUIRE(live->readbacks.size() == 1);
        CHECK(live->readbacks[0].object == "extruder1");
        CHECK(live->readbacks[0].field == "nozzle_diameter");
        CHECK(live->readbacks[0].value == Catch::Approx(0.6));
        plan.kind = nozzle_size::ChangePlan::Kind::ConfigEdit;
        auto restart = rules::nozzle_size(plan);
        REQUIRE(restart.has_value());
        CHECK(route_for(*restart) == Route::Restart);
        plan.kind = nozzle_size::ChangePlan::Kind::KlipperCommand;
        CHECK_FALSE(rules::nozzle_size(plan).has_value());
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a live change saves first, then sends the command, then reads back",
                 "[settings_apply][live]") {
    Bench bench;
    bool saved_when_sent = false;
    bench.client.on_gcode = [&]() {
        saved_when_sent = bench.config_now().find("pressure_advance: 0.0375") != std::string::npos;
    };
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, pa_change(), bench.recorder()));
    CHECK(applier.busy());
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Applied);
    CHECK(bench.seen.results[0].route == Route::Live);
    CHECK(saved_when_sent);
    CHECK(bench.client.scripts() ==
          std::vector<std::string>{"SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0375"});
    // Nothing restarted: not a RESTART, not a FIRMWARE_RESTART.
    CHECK(bench.client.count("printer.restart") == 0);
    CHECK(bench.client.count("printer.firmware_restart") == 0);
    CHECK_FALSE(applier.busy());
}

TEST_CASE_METHOD(LVGLTestFixture, "a save that fails sends nothing",
                 "[settings_apply][live][failure]") {
    Bench bench;
    SettingChange change = pa_change();
    // SET_VALUE of a key in a section the config lacks cannot be written.
    change.section = "extruder9";
    change.edits = {{ConfigEdit::Type::SET_VALUE, "pressure_advance", "0.0375"}};
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, change, bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Failed);
    CHECK_FALSE(bench.seen.results[0].error.empty());
    CHECK(bench.client.scripts().empty());
    CHECK(bench.config_now() == kConfig);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a refused or unconfirmed command leaves the save and restarts nothing",
                 "[settings_apply][live][failure]") {
    enum class Trouble { CommandRefused, ValueDiffers, FieldMissing, QueryFails };
    const Trouble trouble = GENERATE(Trouble::CommandRefused, Trouble::ValueDiffers,
                                     Trouble::FieldMissing, Trouble::QueryFails);
    CAPTURE(static_cast<int>(trouble));
    Bench bench;
    switch (trouble) {
    case Trouble::CommandRefused:
        bench.client.gcode_error = "Unknown command";
        break;
    case Trouble::ValueDiffers:
        bench.client.status_reply = {{"extruder", {{"pressure_advance", 0.04}}}};
        break;
    case Trouble::FieldMissing:
        bench.client.status_reply = {{"extruder", {{"smooth_time", 0.04}}}};
        break;
    case Trouble::QueryFails:
        bench.client.fail_status_query = true;
        break;
    }
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, pa_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::SavedForNextRestart);
    CHECK(bench.seen.results[0].route == Route::Live);
    CHECK_FALSE(bench.seen.results[0].error.empty());
    // The value stays in the file for the next restart; nothing undid it.
    CHECK(bench.config_now().find("pressure_advance: 0.0375") != std::string::npos);
    CHECK_FALSE(bench.client.copied_over("config/printer.cfg"));
    CHECK(bench.client.count("printer.restart") == 0);
    CHECK(bench.client.count("printer.firmware_restart") == 0);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a change with no live command restarts Klipper and checks the value",
                 "[settings_apply][restart]") {
    const bool takes = GENERATE(true, false);
    CAPTURE(takes);
    Bench bench;
    bench.client.settings_reply = {{"probe", {{"samples", takes ? "3" : "2"}}}};
    const auto change =
        rules::restart_only("extruder", {{ConfigEdit::Type::ADD_KEY, "pressure_advance", "0.0375"}},
                            {{"probe", "samples", "3"}});
    SettingApplier applier;
    applier.set_restart_timeout_ms(400);
    REQUIRE(applier.apply(bench.api, change, bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.client.count("printer.restart") >= 1);
    CHECK(bench.client.count("printer.firmware_restart") == 0);
    CHECK(bench.client.scripts().empty());
    if (takes) {
        CHECK(bench.seen.results[0].outcome == Outcome::Applied);
        CHECK(bench.seen.results[0].route == Route::Restart);
    } else {
        // Klipper came back with another value: the file is put back.
        CHECK(bench.seen.results[0].outcome == Outcome::Failed);
        CHECK(bench.seen.results[0].error.find("Your config was put back") != std::string::npos);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "a job that holds the machine refuses every route",
                 "[settings_apply][refusal]") {
    auto& ps = get_printer_state();
    PrinterStateTestAccess::reset(ps);
    ps.init_subjects(false);
    ps.set_klippy_state_sync(KlippyState::READY);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    helix::test::set_wire_state(ps, GENERATE(PrintJobState::PRINTING, PrintJobState::PAUSED));
    helix::ui::UpdateQueue::instance().drain_until_empty();

    const bool live = GENERATE(true, false);
    CAPTURE(live);
    Bench bench;
    SettingChange change =
        live ? pa_change()
             : rules::restart_only("extruder",
                                   {{ConfigEdit::Type::ADD_KEY, "pressure_advance", "0.0375"}});
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, change, bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Failed);
    CHECK_FALSE(bench.seen.results[0].error.empty());
    if (live) {
        // Nothing restarts on this route, so the refusal must not talk about a restart.
        CHECK(bench.seen.results[0].error.find("restart") == std::string::npos);
    }
    CHECK(bench.client.scripts().empty());
    CHECK(bench.client.count("printer.restart") == 0);
    CHECK(bench.config_now() == kConfig);
    PrinterStateTestAccess::reset(ps);
}

TEST_CASE_METHOD(LVGLTestFixture, "a second change waits for the first to finish",
                 "[settings_apply][busy]") {
    Bench bench;
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, pa_change(), bench.recorder()));
    int second_called = 0;
    CHECK_FALSE(
        applier.apply(bench.api, pa_change(0.05f), [&](const Result&) { ++second_called; }));
    REQUIRE(wait_for_result(*this, bench));
    CHECK(second_called == 0);
    CHECK(bench.client.scripts().size() == 1);
    // Free again once the first one answered.
    REQUIRE(applier.apply(bench.api, pa_change(0.05f), bench.recorder()));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(wait_for_result(*this, bench, 2));
}

TEST_CASE_METHOD(LVGLTestFixture, "an applier destroyed with a change in flight answers nobody",
                 "[settings_apply][lifetime]") {
    Bench bench;
    {
        SettingApplier applier;
        REQUIRE(applier.apply(bench.api, pa_change(), bench.recorder()));
    }
    // Its callbacks are already queued or on their way: none may reach the caller.
    wait_until([]() { return false; }, 300);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(bench.seen.results.empty());
    CHECK(bench.client.scripts().empty());
}

TEST_CASE("the shaper a set of edits makes is read back from the same edits",
          "[settings_apply][rules]") {
    using helix::system::ConfigEdit;
    const auto config = helix::settings_apply::rules::shaper_config_from_edits(
        {{ConfigEdit::Type::ADD_KEY, "shaper_type_x", "mzv"},
         {ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"},
         {ConfigEdit::Type::ADD_KEY, "shaper_type_y", "ei"},
         {ConfigEdit::Type::ADD_KEY, "shaper_freq_y", "32.6"}});
    CHECK(config.is_configured);
    CHECK(config.shaper_type_x == "mzv");
    CHECK(config.shaper_freq_x == Catch::Approx(41.6f));
    CHECK(config.shaper_type_y == "ei");
    CHECK(config.shaper_freq_y == Catch::Approx(32.6f));
    CHECK_FALSE(helix::settings_apply::rules::shaper_config_from_edits({}).is_configured);
}

TEST_CASE_METHOD(LVGLTestFixture, "a Klipper that is not ready takes no change on either route",
                 "[settings_apply][refusal]") {
    Bench bench;
    get_printer_state().set_klippy_state_sync(GENERATE(KlippyState::SHUTDOWN, KlippyState::ERROR));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    const bool live = GENERATE(true, false);
    CAPTURE(live);
    SettingChange change =
        live ? pa_change()
             : rules::restart_only("extruder",
                                   {{ConfigEdit::Type::ADD_KEY, "pressure_advance", "0.0375"}});
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, change, bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Failed);
    CHECK(bench.seen.results[0].error.find("not ready") != std::string::npos);
    CHECK(bench.client.scripts().empty());
    CHECK(bench.client.count("printer.restart") == 0);
    CHECK(bench.client.count("server.files.copy") == 0);
    CHECK(bench.config_now() == kConfig);
}

TEST_CASE_METHOD(LVGLTestFixture, "a print that starts during the save stops the live command",
                 "[settings_apply][refusal]") {
    auto& ps = get_printer_state();
    PrinterStateTestAccess::reset(ps);
    ps.init_subjects(false);
    Bench bench;
    // The first thing the save does is back the file up: the print starts right there,
    // after the change was accepted and before it is applied.
    bool started = false;
    bench.client.on_call = [&started, &ps](const std::string& method) {
        if (method == "server.files.copy" && !started) {
            started = true;
            helix::ui::queue_update("test::print_starts", [&ps]() {
                helix::test::set_wire_state(ps, PrintJobState::PRINTING);
            });
        }
    };
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, pa_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(started);
    CHECK(bench.seen.results[0].outcome == Outcome::SavedForNextRestart);
    CHECK(bench.seen.results[0].error.find("restart") == std::string::npos);
    CHECK(bench.client.scripts().empty());
    CHECK(bench.config_now().find("pressure_advance: 0.0375") != std::string::npos);
    PrinterStateTestAccess::reset(ps);
}

TEST_CASE_METHOD(LVGLTestFixture, "a printer swapped during the save is sent nothing",
                 "[settings_apply][refusal]") {
    Bench bench;
    bench.client.on_call = [&bench](const std::string& method) {
        if (method == "server.files.copy") {
            set_moonraker_api(&bench.api); // the app's API was null when the change began
        }
    };
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, pa_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));
    set_moonraker_api(nullptr);

    CHECK(bench.seen.results[0].outcome == Outcome::SavedForNextRestart);
    CHECK(bench.client.scripts().empty());
    CHECK(bench.config_now().find("pressure_advance: 0.0375") != std::string::npos);
}

namespace {

const std::string kSaveConfigBlock =
    "\n#*# <---------------------- SAVE_CONFIG ---------------------->\n"
    "#*# DO NOT EDIT THIS BLOCK OR BELOW.  The contents are auto-generated.\n"
    "#*#\n"
    "#*# [extruder]\n"
    "#*# pressure_advance = 0.05\n";

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a value the SAVE_CONFIG block also holds is changed live: the regular line wins",
                 "[settings_apply][shadow]") {
    Bench bench(kConfig + kSaveConfigBlock);
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, pa_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Applied);
    CHECK(bench.seen.results[0].route == Route::Live);
    CHECK(bench.client.scripts().size() == 1);
    CHECK(bench.client.count("printer.restart") == 0);
}

namespace {

/// What SHAPER_CALIBRATE leaves staged for SAVE_CONFIG.
const json kStagedShaper = {
    {"input_shaper", {{"shaper_type_x", "mzv"}, {"shaper_freq_x", "52.4"}}}};

SettingChange shaper_change() {
    return rules::input_shaper({{ConfigEdit::Type::ADD_KEY, "shaper_type_x", "ei"},
                                {ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "61.0"}},
                               /*section_configured=*/true);
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a shaper save over a calibration's staged values asks before it restarts",
                 "[settings_apply][staged]") {
    const std::string original = "[printer]\nkinematics: corexy\n[input_shaper]\n"
                                 "shaper_type_x: mzv\nshaper_freq_x: 40\n";
    Bench bench(original);
    bench.client.pending_reply = kStagedShaper;
    SettingApplier applier;
    applier.set_restart_timeout_ms(400);
    applier.editor().set_restart_poll_interval(std::chrono::milliseconds(1));

    SECTION("nothing is written or sent until the user agrees") {
        REQUIRE(applier.apply(bench.api, shaper_change(), bench.recorder()));
        REQUIRE(wait_for_result(*this, bench));
        CHECK(bench.seen.results[0].outcome == Outcome::NeedsRestart);
        CHECK(bench.client.scripts().empty());
        CHECK(bench.client.count("printer.restart") == 0);
        CHECK(bench.config_now() == original);
    }
    SECTION("after the user agrees it restarts, which drops the staged values") {
        auto change = shaper_change();
        change.restart_confirmed = true;
        bench.client.settings_reply = {
            {"input_shaper", {{"shaper_type_x", "ei"}, {"shaper_freq_x", 61.0}}}};
        REQUIRE(applier.apply(bench.api, change, bench.recorder()));
        REQUIRE(wait_for_result(*this, bench));
        CHECK(bench.seen.results[0].outcome == Outcome::Applied);
        CHECK(bench.seen.results[0].route == Route::Restart);
        CHECK(bench.client.scripts().empty());
        CHECK(bench.client.count("printer.restart") == 1);
        CHECK(bench.config_now().find("shaper_freq_x: 61.0") != std::string::npos);
    }
    SECTION("a caller that cannot ask is refused") {
        auto change = shaper_change();
        change.can_ask_to_restart = false;
        REQUIRE(applier.apply(bench.api, change, bench.recorder()));
        REQUIRE(wait_for_result(*this, bench));
        CHECK(bench.seen.results[0].outcome == Outcome::Failed);
        CHECK(bench.client.count("printer.restart") == 0);
    }
    SECTION("staged values it cannot read fail without claiming any are waiting") {
        bench.client.pending_reply = nullptr;
        bench.client.fail_pending_query = true;
        const std::string original = bench.config_now();
        REQUIRE(applier.apply(bench.api, shaper_change(), bench.recorder()));
        REQUIRE(wait_for_result(*this, bench));
        CHECK(bench.seen.results[0].outcome == Outcome::Failed);
        CHECK(bench.seen.results[0].error.find("waiting") == std::string::npos);
        CHECK(bench.client.scripts().empty());
        CHECK(bench.config_now() == original);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "staged values that do not meet the edit leave the live route",
                 "[settings_apply][staged]") {
    Bench bench;
    // A PID calibration staged the heater's own keys; pressure advance does not meet them.
    bench.client.pending_reply = {{"extruder", {{"control", "pid"}, {"pid_kp", "22.1"}}}};
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, pa_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));
    CHECK(bench.seen.results[0].outcome == Outcome::Applied);
    CHECK(bench.seen.results[0].route == Route::Live);
}

TEST_CASE_METHOD(LVGLTestFixture, "a staged value for a key the edit writes is not saved over",
                 "[settings_apply][staged]") {
    Bench bench;
    bench.client.pending_reply = {{"extruder", {{"pressure_advance", "0.05"}}}};
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, pa_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));
    CHECK(bench.seen.results[0].outcome == Outcome::Failed);
    CHECK(bench.client.scripts().empty());
    CHECK(bench.config_now() == kConfig);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "with two files defining the section the value goes to the one Klipper reads last",
                 "[settings_apply][shadow]") {
    Bench bench;
    const std::string root = "[extruder]\npressure_advance: 0.04\n[include extra.cfg]\n";
    const std::string extra = "[extruder]\npressure_advance: 0.06\nsmooth: 1\n";
    bench.api.set_config_files({{"printer.cfg", root}, {"extra.cfg", extra}});
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, pa_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Applied);
    CHECK(bench.seen.results[0].route == Route::Live);
    const auto written = bench.api.get_uploaded_config("extra.cfg");
    REQUIRE(written.has_value());
    CHECK(written->find("pressure_advance: 0.0375") != std::string::npos);
    CHECK(written->find("0.06") == std::string::npos);
    CHECK(bench.api.get_uploaded_config("printer.cfg").value_or("") == root);
    CHECK(bench.client.scripts().size() == 1);
}

namespace {

/// The nonlinear PA edit: the old linear key out, the model keys in.
SettingChange nonlinear_change() {
    SettingChange change;
    change.section = "extruder";
    change.edits = {{ConfigEdit::Type::REMOVE_KEY, "pressure_advance", ""},
                    {ConfigEdit::Type::ADD_KEY, "pressure_advance_model", "tanh"}};
    change.live_gcode = "SET_PRESSURE_ADVANCE EXTRUDER=extruder MODEL=tanh";
    return change;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a removed key that an earlier include also defines is commented out there too",
                 "[settings_apply][merged]") {
    Bench bench;
    bench.api.set_config_files({{"printer.cfg", "[include early.cfg]\n[extruder]\nstep_pin: PA1\n"},
                                {"early.cfg", "[extruder]\npressure_advance: 0.04\n"}});
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, nonlinear_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Applied);
    // Kalico refuses to start with a pressure_advance the model never reads.
    const auto early = bench.api.get_uploaded_config("early.cfg");
    REQUIRE(early.has_value());
    CHECK(early->find("#pressure_advance: 0.04") != std::string::npos);
    CHECK(bench.config_now().find("pressure_advance_model: tanh") != std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture, "a removed key repeated in one file is commented out everywhere",
                 "[settings_apply][merged]") {
    Bench bench("[extruder]\npressure_advance: 0.04\nstep_pin: PA1\npressure_advance: 0.05\n");
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, nonlinear_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Applied);
    const std::string written = bench.config_now();
    CHECK(written.find("\npressure_advance:") == std::string::npos);
    CHECK(written.find("#pressure_advance: 0.04") != std::string::npos);
    CHECK(written.find("#pressure_advance: 0.05") != std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture, "a value written the way real configs write it still saves",
                 "[settings_apply][merged]") {
    // Comment after the value, tabs, `=` and `:`, an upper case key name, a continuation line.
    Bench bench("[printer]\nkinematics: corexy\n\n[extruder]\nstep_pin: PA1\n"
                "Pressure_Advance =\t0.04   # tuned in March\n"
                "gcode_note: first\n  second\n");
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, pa_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Applied);
    const std::string written = bench.config_now();
    INFO(written);
    CHECK(written.find("0.0375") != std::string::npos);
    CHECK(written.find("0.04") == std::string::npos);
    CHECK(written.find("# tuned in March") != std::string::npos);
    CHECK(written.find("gcode_note: first\n  second\n") != std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture, "a commented copy in a later include saves, comment kept",
                 "[settings_apply][merged]") {
    Bench bench;
    bench.api.set_config_files(
        {{"printer.cfg", "[extruder]\npressure_advance: 0.04\n[include later.cfg]\n"},
         {"later.cfg", "[extruder]\npressure_advance: 0.09 ; shadow\n"}});
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, pa_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Applied);
    const auto later = bench.api.get_uploaded_config("later.cfg");
    REQUIRE(later.has_value());
    CHECK(later->find("pressure_advance: 0.0375 ; shadow") != std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a removed key the SAVE_CONFIG block also holds is removed and the model stays",
                 "[settings_apply][merged]") {
    const std::string block =
        "\n#*# <---------------------- SAVE_CONFIG ---------------------->\n"
        "#*# DO NOT EDIT THIS BLOCK OR BELOW.  The contents are auto-generated.\n"
        "#*#\n#*# [extruder]\n#*# pressure_advance = 0.05\n";
    Bench bench("[extruder]\npressure_advance: 0.04\n" + block);
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, nonlinear_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Applied);
    const std::string written = bench.config_now();
    CHECK(written.find("#pressure_advance: 0.04") != std::string::npos);
    CHECK(written.find("pressure_advance_model: tanh") != std::string::npos);
    // Klipper's block is left alone.
    CHECK(written.substr(written.find("#*# <---")) == block.substr(1));
}

TEST_CASE_METHOD(LVGLTestFixture, "MPC to PID drops the model keys MPC_CALIBRATE saved",
                 "[settings_apply][merged]") {
    Bench bench("[extruder]\ncontrol: mpc\nheater_power: 40\nblock_heat_capacity: 8\n"
                "sensor_responsiveness: 0.1\n\n"
                "#*# <---------------------- SAVE_CONFIG ---------------------->\n"
                "#*# DO NOT EDIT THIS BLOCK OR BELOW.  The contents are auto-generated.\n"
                "#*#\n#*# [extruder]\n#*# block_heat_capacity = 9\n"
                "#*# sensor_responsiveness = 0.2\n");
    SettingChange change;
    change.section = "extruder";
    change.edits = {{ConfigEdit::Type::ADD_KEY, "control", "pid"},
                    {ConfigEdit::Type::REMOVE_KEY, "block_heat_capacity", ""},
                    {ConfigEdit::Type::REMOVE_KEY, "sensor_responsiveness", ""}};
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, change, bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].error.empty());
    const std::string written = bench.config_now();
    CHECK(written.find("control: pid") != std::string::npos);
    CHECK(written.find("\nblock_heat_capacity") == std::string::npos);
    CHECK(written.find("\nsensor_responsiveness: 0.1") == std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture, "an include outside the config folder does not block a save",
                 "[settings_apply][merged]") {
    Bench bench("[include ../shared/macros.cfg]\n[extruder]\npressure_advance: 0.04\n");
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, pa_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Applied);
    CHECK(bench.config_now().find("pressure_advance: 0.0375") != std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture, "a written key that a later include redefines is set there too",
                 "[settings_apply][merged]") {
    Bench bench;
    // The section's last definition is in later.cfg, so the edit is written there.
    bench.api.set_config_files(
        {{"printer.cfg", "[include late.cfg]\n[extruder]\npressure_advance: 0.04\n"
                         "[include later.cfg]\n"},
         {"late.cfg", "[heater_bed]\nmax_temp: 120\n"},
         {"later.cfg", "[extruder]\npressure_advance: 0.09\n"}});
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, pa_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Applied);
    const auto later = bench.api.get_uploaded_config("later.cfg");
    REQUIRE(later.has_value());
    CHECK(later->find("pressure_advance: 0.0375") != std::string::npos);
    CHECK(later->find("0.09") == std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture, "a failed edit puts back and forgets only the files it changed",
                 "[settings_apply][backups]") {
    Bench bench;
    // An earlier failed edit left a backup of another file, and that file has since changed.
    bench.api.set_config_files(
        {{"printer.cfg", kConfig},
         {"other.cfg", "[heater_bed]\nmax_temp: 130\n"},
         {".helix_backups/other.cfg.helix_backup", "[heater_bed]\nmax_temp: 100\n"}});
    bench.api.transfers_mock().set_config_upload_error(
        "printer.cfg", MoonrakerError::unknown("disk full", "upload"));
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, pa_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Failed);
    CHECK_FALSE(bench.client.copied_over("config/other.cfg"));
    const auto deleted = bench.api.files_mock().deleted_files();
    CHECK(std::find(deleted.begin(), deleted.end(),
                    "config/.helix_backups/printer.cfg.helix_backup") != deleted.end());
    CHECK(std::find(deleted.begin(), deleted.end(),
                    "config/.helix_backups/other.cfg.helix_backup") == deleted.end());
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "the file that only loses a key is written before the one that gains",
                 "[settings_apply][backups]") {
    Bench bench;
    bench.api.set_config_files({{"printer.cfg", "[include zz.cfg]\n[extruder]\nstep_pin: PA1\n"},
                                {"zz.cfg", "[extruder]\npressure_advance: 0.04\n"}});
    // The first write fails: printer.cfg, with the new model, must not have been written yet.
    bench.api.transfers_mock().set_config_upload_error(
        "zz.cfg", MoonrakerError::unknown("disk full", "upload"));
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, nonlinear_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Failed);
    CHECK_FALSE(bench.client.copied_over("config/printer.cfg"));
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a file that cannot be put back keeps its backup and the error names it",
                 "[settings_apply][backups]") {
    Bench bench;
    bench.api.set_config_files({{"printer.cfg", "[include early.cfg]\n[extruder]\nstep_pin: PA1\n"},
                                {"early.cfg", "[extruder]\npressure_advance: 0.04\n"}});
    bench.api.transfers_mock().set_config_upload_error(
        "printer.cfg", MoonrakerError::unknown("disk full", "upload"));
    // Copies: two backups, then the restores. The restore of early.cfg fails.
    std::atomic<int> copies{0};
    bench.client.on_call = [&bench, &copies](const std::string& method) {
        if (method == "server.files.copy" && ++copies == 3)
            bench.client.fail_next("server.files.copy");
    };
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, nonlinear_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Failed);
    const std::string& shown = bench.seen.results[0].error;
    CHECK(shown.rfind("The change was not saved, and early.cfg could not be put back.", 0) == 0);
    // One sentence about the config, never "put back" and "could not be put back" together.
    CHECK(shown.find("Your config was put back") == std::string::npos);
    CHECK(shown.find("disk full") == std::string::npos);
    const auto deleted = bench.api.files_mock().deleted_files();
    CHECK(std::find(deleted.begin(), deleted.end(),
                    "config/.helix_backups/early.cfg.helix_backup") == deleted.end());
    CHECK(std::find(deleted.begin(), deleted.end(),
                    "config/.helix_backups/printer.cfg.helix_backup") != deleted.end());
}

namespace {

SettingChange restart_change() {
    return rules::restart_only("extruder",
                               {{ConfigEdit::Type::ADD_KEY, "pressure_advance", "0.0375"}});
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a print that starts while the restart is judged gets no second restart",
                 "[settings_apply][refusal][restart]") {
    auto& ps = get_printer_state();
    PrinterStateTestAccess::reset(ps);
    ps.init_subjects(false);
    Bench bench;
    // Klipper is READY on the old value; a print starts from another client at that moment.
    bench.client.settings_reply = {{"extruder", {{"pressure_advance", 0.04}}}};
    bool started = false;
    bench.client.on_call = [&started, &ps](const std::string& method) {
        if (method == "printer.restart" && !started) {
            started = true;
            helix::ui::queue_update("test::print_starts", [&ps]() {
                helix::test::set_wire_state(ps, PrintJobState::PRINTING);
            });
        }
    };
    SettingApplier applier;
    applier.set_restart_timeout_ms(3000);
    applier.editor().set_restart_poll_interval(std::chrono::milliseconds(1));
    REQUIRE(applier.apply(bench.api, restart_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(started);
    CHECK(bench.seen.results[0].outcome == Outcome::Failed);
    // The file is put back; the print is not restarted over.
    CHECK(bench.client.copied_over("config/printer.cfg"));
    CHECK(bench.client.count("printer.restart") == 1);
    CHECK(bench.seen.results[0].error.find("not restarted") != std::string::npos);
    PrinterStateTestAccess::reset(ps);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a READY Klipper that holds the wrong value fails at once, not at the timeout",
                 "[settings_apply][restart]") {
    Bench bench;
    bench.client.settings_reply = {{"extruder", {{"pressure_advance", 0.04}}}};
    SettingApplier applier;
    applier.set_restart_timeout_ms(12000);
    applier.editor().set_restart_poll_interval(std::chrono::milliseconds(1));
    const auto start = std::chrono::steady_clock::now();
    REQUIRE(applier.apply(bench.api, restart_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Failed);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(6));
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a restart that loads the wrong value puts every changed file back and forgets "
                 "each backup",
                 "[settings_apply][restart][backups]") {
    Bench bench;
    bench.api.set_config_files({{"printer.cfg", "[include early.cfg]\n[extruder]\nstep_pin: PA1\n"},
                                {"early.cfg", "[extruder]\npressure_advance: 0.04\n"}});
    bench.client.settings_reply = {{"extruder", {{"pressure_advance_model", "linear"}}}};
    SettingApplier applier;
    applier.set_restart_timeout_ms(3000);
    applier.editor().set_restart_poll_interval(std::chrono::milliseconds(1));
    const SettingChange restart_over_two_files =
        rules::restart_only("extruder", nonlinear_change().edits);
    REQUIRE(applier.apply(bench.api, restart_over_two_files, bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Failed);
    CHECK(bench.client.copied_over("config/printer.cfg"));
    CHECK(bench.client.copied_over("config/early.cfg"));
    const auto deleted = bench.api.files_mock().deleted_files();
    for (const char* file : {"printer.cfg", "early.cfg"}) {
        CAPTURE(file);
        CHECK(std::find(deleted.begin(), deleted.end(),
                        std::string("config/.helix_backups/") + file + ".helix_backup") !=
              deleted.end());
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "a restart reads the nozzle size from the file it wrote",
                 "[settings_apply][restart]") {
    Bench bench("[extruder]\nnozzle_diameter: 0.400  # stock\nstep_pin: PA1\n");
    SettingApplier applier;
    applier.set_restart_timeout_ms(3000);
    applier.editor().set_restart_poll_interval(std::chrono::milliseconds(1));
    REQUIRE(applier.apply(
        bench.api,
        rules::restart_only("extruder", {{ConfigEdit::Type::ADD_KEY, "nozzle_diameter", "0.5"}}),
        bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Applied);
    CHECK(bench.config_now().find("nozzle_diameter: 0.5") != std::string::npos);
    CHECK(bench.config_now().find("# stock") != std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a nozzle size the restart does not take fails in words about the setting",
                 "[settings_apply][restart]") {
    helix::ScopedEnv keeps("HELIX_MOCK_RESTART_KEEPS_OLD_VALUES", "1");
    const std::string config = "[extruder]\nnozzle_diameter: 0.400  # stock\nstep_pin: PA1\n";
    Bench bench(config);
    SettingApplier applier;
    applier.set_restart_timeout_ms(3000);
    applier.editor().set_restart_poll_interval(std::chrono::milliseconds(1));
    REQUIRE(applier.apply(
        bench.api,
        rules::restart_only("extruder", {{ConfigEdit::Type::ADD_KEY, "nozzle_diameter", "0.5"}}),
        bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Failed);
    const std::string& shown = bench.seen.results[0].error;
    CHECK(shown.find("still uses the old value") != std::string::npos);
    CHECK(shown.find("Your config was put back") != std::string::npos);
    // The screen says what happened to the setting; section and key are for the log.
    CHECK(shown.find("nozzle_diameter") == std::string::npos);
    CHECK(bench.client.copied_over("config/printer.cfg"));
}

TEST_CASE_METHOD(LVGLTestFixture, "a RESTART that is refused leaves the edit saved, not failed",
                 "[settings_apply][restart]") {
    Bench bench;
    bench.client.fail_next("printer.restart");
    SettingApplier applier;
    applier.set_restart_timeout_ms(600);
    applier.editor().set_restart_poll_interval(std::chrono::milliseconds(1));
    REQUIRE(applier.apply(bench.api, restart_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::SavedForNextRestart);
    CHECK(bench.seen.results[0].route == Route::Restart);
    CHECK(bench.config_now().find("pressure_advance: 0.0375") != std::string::npos);
    CHECK_FALSE(bench.client.copied_over("config/printer.cfg"));
    const auto deleted = bench.api.files_mock().deleted_files();
    CHECK(std::find(deleted.begin(), deleted.end(),
                    "config/.helix_backups/printer.cfg.helix_backup") != deleted.end());
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "an MCU fault is undone with FIRMWARE_RESTART until Klippy is READY",
                 "[settings_apply][restart]") {
    Bench bench;
    bench.client.settings_reply = {{"extruder", {{"pressure_advance", 0.04}}}};
    // The new config loads, the MCU does not connect, and a plain RESTART never clears it.
    bench.client.info_override = [&bench]() -> std::pair<std::string, std::string> {
        if (bench.client.count("printer.firmware_restart") == 0 &&
            bench.client.count("printer.restart") >= 1) {
            return {"error", "MCU 'mcu' error during connect"};
        }
        return {};
    };
    SettingApplier applier;
    applier.set_restart_timeout_ms(600);
    applier.editor().set_restart_poll_interval(std::chrono::milliseconds(1));
    REQUIRE(applier.apply(bench.api, restart_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Failed);
    INFO("error: " << bench.seen.results[0].error);
    CHECK(bench.client.count("printer.firmware_restart") == 1);
    CHECK(bench.seen.results[0].error.find("Your config was put back.") != std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture, "an undo that does not bring Klippy back is not reported as done",
                 "[settings_apply][restart]") {
    Bench bench;
    bench.client.settings_reply = {{"extruder", {{"pressure_advance", 0.04}}}};
    bench.client.info_override = [&bench]() -> std::pair<std::string, std::string> {
        if (bench.client.count("printer.restart") >= 2) {
            return {"startup", ""}; // the undo's restart never gets Klippy back
        }
        return {};
    };
    SettingApplier applier;
    applier.set_restart_timeout_ms(300);
    applier.editor().set_restart_poll_interval(std::chrono::milliseconds(1));
    REQUIRE(applier.apply(bench.api, restart_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == Outcome::Failed);
    CHECK(bench.seen.results[0].error.find("did not come back ready") != std::string::npos);
    CHECK(bench.seen.results[0].error.find("Your config was put back.") == std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a print that starts between the write and the restart is never restarted over",
                 "[settings_apply][refusal][restart]") {
    auto& ps = get_printer_state();
    PrinterStateTestAccess::reset(ps);
    ps.init_subjects(false);
    Bench bench;
    bool started = false;
    bench.client.on_call = [&started, &ps](const std::string& method) {
        if (method == "server.files.copy" && !started) {
            started = true;
            helix::ui::queue_update("test::print_starts", [&ps]() {
                helix::test::set_wire_state(ps, PrintJobState::PRINTING);
            });
        }
    };
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, restart_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(started);
    CHECK(bench.seen.results[0].outcome == Outcome::Failed);
    CHECK(bench.client.count("printer.restart") == 0);
    PrinterStateTestAccess::reset(ps);
}

TEST_CASE_METHOD(LVGLTestFixture, "Klippy going down during the save stops the live command",
                 "[settings_apply][refusal]") {
    Bench bench;
    bench.client.on_call = [](const std::string& method) {
        if (method == "server.files.copy") {
            helix::ui::queue_update("test::klippy_down", []() {
                get_printer_state().set_klippy_state_sync(KlippyState::SHUTDOWN);
            });
        }
    };
    SettingApplier applier;
    REQUIRE(applier.apply(bench.api, pa_change(), bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));
    get_printer_state().set_klippy_state_sync(KlippyState::READY);

    CHECK(bench.seen.results[0].outcome == Outcome::SavedForNextRestart);
    CHECK(bench.client.scripts().empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "a printer switch that destroys the applier sends nothing",
                 "[settings_apply][refusal][lifetime]") {
    Bench bench;
    auto applier = std::make_unique<SettingApplier>();
    bench.client.on_call = [&bench, &applier](const std::string& method) {
        if (method == "server.files.copy" && applier) {
            // The switch tears the panel, and its applier, down before the new API is set.
            helix::ui::queue_update("test::switch", [&bench, &applier]() {
                applier.reset();
                set_moonraker_api(&bench.api);
            });
        }
    };
    REQUIRE(applier->apply(bench.api, pa_change(), bench.recorder()));
    wait_until(
        [&applier]() {
            helix::ui::UpdateQueue::instance().drain();
            return !applier;
        },
        5000);
    wait_until([]() { return false; }, 300);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    set_moonraker_api(nullptr);

    CHECK(bench.seen.results.empty());
    CHECK(bench.client.scripts().empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "whole files are written only while they read as planned",
                 "[settings_apply][calibration][skew_save]") {
    Bench bench;
    const std::string planned = kConfig + "[skew_correction]\n";
    SettingChange change;
    change.section = "skew_correction";
    const bool stale = GENERATE(false, true);
    CAPTURE(stale);
    change.files = {{"printer.cfg", stale ? "[printer]\n" : kConfig, planned}};
    bench.client.settings_reply = {{"skew_correction", nlohmann::json::object()}};
    SettingApplier applier;
    applier.editor().set_restart_poll_interval(std::chrono::milliseconds(1));
    REQUIRE(applier.apply(bench.api, change, bench.recorder()));
    REQUIRE(wait_for_result(*this, bench));

    CHECK(bench.seen.results[0].outcome == (stale ? Outcome::Failed : Outcome::Applied));
    CHECK(bench.config_now() == (stale ? kConfig : planned));
    CHECK(bench.client.count("printer.restart") == (stale ? 0u : 1u));
}
