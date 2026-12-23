// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "belt_stream_client.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "motor_ripple_analysis.h"
#include "motor_ripple_runner.h"
#include "motor_ripple_store.h"
#include "printer_state.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::calibration;
using namespace helix::calibration::ripple;

namespace {

constexpr float kRate = 3200.0f;
constexpr float kElecMm = 0.8f;

/// Ripple whose amplitude peaks where its frequency meets a 216 Hz resonance.
float synth_amp(float freq_hz) {
    const float d = (freq_hz - 216.0f) / 20.0f;
    return 2500.0f / (1.0f + d * d) + 50.0f;
}

/// A stream the test drives: emit() pushes one speed's capture synchronously.
class ScriptedSource final : public IAccelBatchSource {
  public:
    explicit ScriptedSource(int& alive) : alive_(alive) {
        ++alive_;
    }
    ~ScriptedSource() override {
        --alive_;
    }
    bool start(const std::string&, const std::string&, BatchCallback on_batch,
               ErrorCallback on_error) override {
        on_batch_ = std::move(on_batch);
        on_error_ = std::move(on_error);
        running = true;
        return true;
    }
    void stop() override {
        running = false;
    }
    [[nodiscard]] float sample_rate_hz() const override {
        return kRate;
    }

    void emit(float speed, bool dirty) {
        AccelBatch b;
        const int n = static_cast<int>(2.5f * kRate);
        for (int i = 0; i < n; ++i) {
            const float t = t_ + static_cast<float>(i) / kRate;
            float x = 0.0f;
            for (int k : kHarmonics) {
                const float f = ripple_freq_hz(speed, k, kElecMm);
                x += synth_amp(f) * std::sin(6.2831853f * f * t);
            }
            b.samples.push_back({t, x, 0.0f, 9810.0f});
        }
        t_ += 3.0f;
        b.overflows = dirty ? 1 : 0;
        on_batch_(b);
    }
    void fail(const std::string& why) {
        on_error_(why);
    }

    bool running = false;

  private:
    int& alive_;
    BatchCallback on_batch_;
    ErrorCallback on_error_;
    float t_ = 0.0f;
};

/// Records every script; a speed script makes the source emit before it acks.
class SweepAPI : public MoonrakerAPI {
  public:
    using MoonrakerAPI::MoonrakerAPI;

    void execute_gcode(const std::string& gcode, SuccessCallback on_success, ErrorCallback on_error,
                       uint32_t = 0, bool = false, SuccessCallback = nullptr, bool = true,
                       bool = false) override {
        scripts.push_back(gcode);
        if (!fail_scripts_with.empty() && gcode.find(fail_scripts_with) != std::string::npos) {
            if (on_error) {
                on_error(MoonrakerError{});
            }
            return;
        }
        if (gcode.find("G4 P250") != std::string::npos) {
            ++speed_scripts;
            if (hold_speeds) {
                held = std::move(on_success);
                return;
            }
            float x = 0, y = 0, f = 0;
            const auto second = gcode.find("\nG1 ");
            std::sscanf(gcode.c_str() + second + 1, "G1 X%f Y%f F%f", &x, &y, &f);
            if (source) {
                source->emit(f / 60.0f * std::sqrt(2.0f), dirty_remaining > 0);
            }
            if (dirty_remaining > 0) {
                --dirty_remaining;
            }
        }
        if (on_success) {
            on_success();
        }
    }

    std::vector<std::string> scripts;
    std::string fail_scripts_with; ///< refuse any script containing this
    int speed_scripts = 0;
    int dirty_remaining = 0;
    bool hold_speeds = false;
    SuccessCallback held;
    ScriptedSource* source = nullptr;
};

class RunnerFixture : public LVGLTestFixture {
  public:
    RunnerFixture() : client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        state.set_klippy_state_sync(helix::KlippyState::READY);
        api = std::make_unique<SweepAPI>(client, state);
        new_runner();
    }
    /// Replaces the runner, tearing down any run the old one holds.
    void new_runner() {
        runner = std::make_unique<MotorRippleRunner>(
            *api,
            [this]() {
                auto s = std::make_unique<ScriptedSource>(sources_alive);
                api->source = s.get();
                return s;
            },
            [](std::function<void()> work) { work(); });
    }
    ~RunnerFixture() override {
        runner.reset();
        drain();
    }
    // Each speed is two queued hops (script ack, analysis), so a whole run needs
    // hundreds of passes.
    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty(1000);
    }

    MotorRippleRunner::Request request(MotorRippleRunner::Mode mode) {
        MotorRippleRunner::Request r;
        r.mode = mode;
        r.plan.kinematics = Kinematics::CoreXY;
        r.plan.x_max = 300.0f;
        r.plan.y_max = 305.0f;
        r.plan.has_xy_limits = true;
        r.plan.probe_point = std::array<float, 3>{150.0f, 150.0f, 20.0f};
        r.plan.max_velocity_mm_s = 500.0f;
        r.plan.max_accel_mm_s2 = 30000.0f;
        r.plan.max_z = 280.0f;
        r.plan.minimum_cruise_ratio = 0.5f;
        r.geometry[MotorId::StepperX] = {40.0f, 1.0f, 200};
        r.geometry[MotorId::StepperY] = {40.0f, 1.0f, 200};
        r.accel_chip[MotorId::StepperX] = "adxl345";
        r.accel_chip[MotorId::StepperY] = "adxl345";
        // FIXED_TMP_OK: read-only input: nothing listens at this socket
        r.klippy_socket = "/tmp/klippy_uds";
        r.toggle.enable_gcode = "DAMP_ON";
        r.toggle.disable_gcode = "DAMP_OFF";
        r.toggle.restore_gcode = "DAMP_RESTORE";
        return r;
    }

    MotorRippleRunner::Callbacks callbacks() {
        MotorRippleRunner::Callbacks cb;
        cb.on_phase = [this](MotorRippleRunner::Phase p) { phases.push_back(p); };
        cb.on_speed = [this](bool, MotorId, const SpeedResult&, size_t, size_t total) {
            ++speeds;
            total_speeds = total;
        };
        cb.on_done = [this](const SweepResult& r) { result = r; };
        cb.on_failed = [this](const std::string& why) { failure = why; };
        return cb;
    }

    [[nodiscard]] size_t index_of(const std::string& needle, size_t from = 0) const {
        for (size_t i = from; i < api->scripts.size(); ++i) {
            if (api->scripts[i].find(needle) != std::string::npos) {
                return i;
            }
        }
        return api->scripts.size();
    }
    [[nodiscard]] bool last_script_restores() const {
        return !api->scripts.empty() &&
               api->scripts.back().find("RESTORE_GCODE_STATE NAME=helix_ripple_sweep") !=
                   std::string::npos;
    }

    MoonrakerClientMock client;
    helix::PrinterState state;
    std::unique_ptr<SweepAPI> api;
    std::unique_ptr<MotorRippleRunner> runner;
    std::vector<MotorRippleRunner::Phase> phases;
    int speeds = 0;
    int sources_alive = 0;
    size_t total_speeds = 0;
    std::optional<SweepResult> result;
    std::optional<std::string> failure;
};

} // namespace

TEST_CASE_METHOD(RunnerFixture, "a sweep measures every speed on both motors, then restores",
                 "[ripple][runner]") {
    REQUIRE(runner->start(request(MotorRippleRunner::Mode::Sweep), callbacks()));
    drain();
    REQUIRE(result.has_value());
    CHECK_FALSE(failure.has_value());
    CHECK(speeds == 74);
    CHECK(total_speeds == 74);
    CHECK(api->speed_scripts == 74);
    CHECK(index_of("SAVE_GCODE_STATE NAME=helix_ripple_sweep") < index_of("G4 P250"));
    CHECK(last_script_restores());
    CHECK(index_of("DAMP_") == api->scripts.size()); // a plain sweep never touches compensation
    CHECK(result->ceiling_hz == Catch::Approx(0.45f * kRate).margin(5.0f));
    REQUIRE(result->sweeps.size() == 2);
    CHECK(result->compensated_sweeps.empty());
    // The synthetic resonance puts the 2x on 216 Hz at 86.4 mm/s.
    CHECK(band_containing(result->bands, 86.0f) != nullptr);
    CHECK(runner->phase() == MotorRippleRunner::Phase::Done);
    CHECK(sources_alive == 0);
}

TEST_CASE_METHOD(RunnerFixture,
                 "a comparison sweeps with compensation off, then on, then restores it",
                 "[ripple][runner]") {
    REQUIRE(runner->start(request(MotorRippleRunner::Mode::CompensationCompare), callbacks()));
    drain();
    REQUIRE(result.has_value());
    const size_t off = index_of("DAMP_OFF");
    const size_t on = index_of("DAMP_ON");
    CHECK(off < index_of("G4 P250"));
    CHECK(on > index_of("G4 P250"));
    CHECK(api->scripts.back().find("DAMP_RESTORE") != std::string::npos);
    CHECK(last_script_restores());
    CHECK(api->speed_scripts == 148);
    CHECK(result->compensated_sweeps.size() == 2);
}

TEST_CASE_METHOD(RunnerFixture, "a capture with dropped samples is retried once, then fails",
                 "[ripple][runner]") {
    api->dirty_remaining = 1;
    REQUIRE(runner->start(request(MotorRippleRunner::Mode::Sweep), callbacks()));
    drain();
    CHECK(result.has_value());
    CHECK(api->speed_scripts == 75);

    result.reset();
    new_runner();
    api->scripts.clear();
    api->speed_scripts = 0;
    api->dirty_remaining = 2;
    REQUIRE(runner->start(request(MotorRippleRunner::Mode::Sweep), callbacks()));
    drain();
    CHECK_FALSE(result.has_value());
    CHECK(failure.has_value());
    CHECK(api->speed_scripts == 2);
    CHECK(last_script_restores());
    CHECK(runner->phase() == MotorRippleRunner::Phase::Failed);
}

TEST_CASE_METHOD(RunnerFixture, "cancel mid-speed stops the sweep and restores the printer",
                 "[ripple][runner]") {
    api->hold_speeds = true;
    REQUIRE(runner->start(request(MotorRippleRunner::Mode::CompensationCompare), callbacks()));
    drain();
    REQUIRE(api->speed_scripts == 1);
    runner->cancel();
    drain();
    CHECK(last_script_restores());
    // The limits come back before compensation is restored, so a refused
    // macro cannot leave the test limits behind.
    const std::string& cleanup = api->scripts.back();
    REQUIRE(cleanup.find("DAMP_RESTORE") != std::string::npos);
    CHECK(cleanup.find("SET_VELOCITY_LIMIT") < cleanup.find("DAMP_RESTORE"));
    api->held(); // the in-flight speed finishing late sends nothing more
    drain();
    CHECK(api->speed_scripts == 1);
    CHECK(last_script_restores());
    CHECK(runner->phase() == MotorRippleRunner::Phase::Cancelled);
    CHECK_FALSE(result.has_value());
}

TEST_CASE_METHOD(RunnerFixture, "destroying a running runner restores and calls nothing back",
                 "[ripple][runner]") {
    api->hold_speeds = true;
    REQUIRE(runner->start(request(MotorRippleRunner::Mode::Sweep), callbacks()));
    drain();
    const size_t phases_before = phases.size();
    runner.reset();
    CHECK(last_script_restores());
    api->held();
    drain();
    CHECK(phases.size() == phases_before);
    CHECK_FALSE(result.has_value());
    CHECK_FALSE(failure.has_value());
}

TEST_CASE_METHOD(RunnerFixture, "a stalled stream fails the run with the printer restored",
                 "[ripple][runner]") {
    api->hold_speeds = true;
    REQUIRE(runner->start(request(MotorRippleRunner::Mode::Sweep), callbacks()));
    drain();
    api->source->fail("no batch for 2 s");
    drain();
    CHECK(failure.has_value());
    CHECK(last_script_restores());
    CHECK(runner->phase() == MotorRippleRunner::Phase::Failed);
}

TEST_CASE_METHOD(RunnerFixture, "a refused final restore still delivers the measured sweep",
                 "[ripple][runner]") {
    api->fail_scripts_with = "RESTORE_GCODE_STATE";
    REQUIRE(runner->start(request(MotorRippleRunner::Mode::Sweep), callbacks()));
    drain();
    REQUIRE(result.has_value());
    CHECK_FALSE(result->printer_restored);
    CHECK(result->sweeps.size() == 2);
    CHECK(runner->phase() == MotorRippleRunner::Phase::Done);
}

TEST_CASE_METHOD(RunnerFixture, "a print that takes the printer mid-run gets nothing more sent",
                 "[ripple][runner]") {
    auto req = request(MotorRippleRunner::Mode::CompensationCompare);
    req.motion_blocked = [this]() { return api->speed_scripts >= 2; };
    REQUIRE(runner->start(req, callbacks()));
    drain();
    CHECK(api->speed_scripts == 2);
    CHECK(failure.has_value());
    CHECK_FALSE(result.has_value());
    // No restore, no compensation toggle, no limits: a print owns the machine now.
    CHECK(api->scripts.back().find("G4 P250") != std::string::npos);
    CHECK(runner->phase() == MotorRippleRunner::Phase::Failed);
}

using json = nlohmann::json;

namespace {

SweepResult sample_result() {
    SweepResult r;
    r.sample_rate_hz = 3105.0f;
    r.ceiling_hz = 1397.0f;
    r.unix_time = 1762990000;
    MotorSweep x;
    x.motor = MotorId::StepperX;
    SpeedResult s;
    s.speed_mm_s = 86.3f;
    s.ripple = {192.0f, 3011.0f, std::nullopt};
    s.broadband = 4.2f;
    s.frames_used = 50;
    x.speeds.push_back(s);
    r.sweeps.push_back(x);
    r.compensated_sweeps.push_back(x);
    r.bands.push_back({MotorId::StepperY, 77.0f, 96.95f, 2, 86.3f, 2805.0f, 215.75f});
    r.skipped.push_back({MotorId::StepperY, "no accelerometer rides the Y axis"});
    return r;
}

/// Serves one stored document and records what gets saved.
class DatabaseAPI : public MoonrakerAPI {
  public:
    using MoonrakerAPI::MoonrakerAPI;
    void database_get_item(const std::string& ns, const std::string& key,
                           helix::SharedCallback<void(const json&)> on_success,
                           ErrorCallback) override {
        asked = ns + "/" + key;
        on_success(stored);
    }
    void database_post_item(const std::string& ns, const std::string& key, const json& value,
                            helix::SharedCallback<void()> on_success, ErrorCallback) override {
        posted = ns + "/" + key;
        stored = value;
        if (on_success) {
            on_success();
        }
    }
    json stored;
    std::string asked;
    std::string posted;
};

} // namespace

TEST_CASE("a saved sweep result reads back as it was, unmeasured ripples included",
          "[ripple][store]") {
    const auto j = ripple_result_to_json(sample_result());
    CHECK(j["sweeps"][0]["speeds"][0]["r"][2].is_null());
    const auto back = ripple_result_from_json(j);
    REQUIRE(back.has_value());
    CHECK(back->sample_rate_hz == Catch::Approx(3105.0f));
    CHECK(back->unix_time == 1762990000);
    REQUIRE(back->sweeps.size() == 1);
    REQUIRE(back->sweeps[0].speeds.size() == 1);
    const auto& s = back->sweeps[0].speeds[0];
    CHECK(*s.ripple[1] == Catch::Approx(3011.0f));
    CHECK_FALSE(s.ripple[2].has_value());
    CHECK(back->compensated_sweeps.size() == 1);
    REQUIRE(back->bands.size() == 1);
    CHECK(back->bands[0].motor == MotorId::StepperY);
    CHECK(back->bands[0].hi_mm_s == Catch::Approx(96.95f));
    CHECK(back->bands[0].harmonic == 2);
    REQUIRE(back->skipped.size() == 1);
    CHECK(back->skipped[0].reason == "no accelerometer rides the Y axis");
}

TEST_CASE_METHOD(LVGLTestFixture, "the result cache serves bands only once a result is loaded",
                 "[ripple][store]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    DatabaseAPI api(client, state);
    RippleResultCache cache;
    CHECK(cache.bands().empty());

    api.stored = ripple_result_to_json(sample_result());
    cache.load(api);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(api.asked == "helix-screen/speed_sweep");
    REQUIRE(cache.bands().size() == 1);

    auto newer = sample_result();
    newer.bands.clear();
    cache.save(api, newer);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(api.posted == "helix-screen/speed_sweep");
    CHECK(cache.bands().empty());

    api.stored = json{{"version", 1}};
    cache.load(api);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK_FALSE(cache.result().has_value());
}
