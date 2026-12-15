// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file belt_tension_calibrator.cpp
 * @brief Implementation of BeltTensionCalibrator
 *
 * One measure_path() call homes if needed, then sweeps one belt path through
 * IAdvancedAPI::test_belt_resonance(); settle() homes if needed, then runs the
 * settling laps. Every off-thread API callback reaches the LVGL thread via
 * lifetime_.bg_cb().
 */

#include "belt_tension_calibrator.h"

#include "calibration_abort.h"
#include "i_moonraker_api.h"
#include "spdlog/spdlog.h"
#include "toolhead_homing.h"

namespace helix::calibration {

// ============================================================================
// Constructors / Destructor
// ============================================================================

BeltTensionCalibrator::BeltTensionCalibrator() : api_(nullptr) {
    spdlog::debug("[BeltTension] Created without API (test mode)");
}

BeltTensionCalibrator::BeltTensionCalibrator(IMoonrakerAPI* api) : api_(api) {
    spdlog::debug("[BeltTension] Created with API");
}

BeltTensionCalibrator::~BeltTensionCalibrator() {
    cancel();
}

// ============================================================================
// Path names
// ============================================================================

const char* BeltTensionCalibrator::axis_param(BeltPath p) {
    return p == BeltPath::PATH_A ? "1,-1" : "1,1";
}

const char* BeltTensionCalibrator::output_name(BeltPath p) {
    return p == BeltPath::PATH_A ? "helix_belt_a" : "helix_belt_b";
}

// ============================================================================
// detect_hardware() — thin wrapper around API
// ============================================================================

void BeltTensionCalibrator::detect_hardware(BeltHardwareDetectCallback on_complete,
                                            BeltErrorCallback on_error) {
    if (!api_) {
        spdlog::warn("[BeltTension] detect_hardware called without API");
        if (on_error) {
            on_error("No API available");
        }
        return;
    }

    state_.store(State::DETECTING_HARDWARE);
    spdlog::info("[BeltTension] Detecting printer hardware capabilities");

    api_->advanced().detect_belt_hardware(
        lifetime_.bg_cb("BeltTensionCalibrator::detect_hw_success",
                        [this, on_complete](const BeltTensionHardware& hw) {
                            hardware_ = hw;
                            state_.store(State::IDLE);
                            if (on_complete)
                                on_complete(hw);
                        }),
        lifetime_.bg_cb("BeltTensionCalibrator::detect_hw_error",
                        [this, on_error](const MoonrakerError& err) {
                            state_.store(State::ERROR);
                            if (on_error)
                                on_error("Hardware detection failed: " + err.message);
                        }));
}

namespace {

/// Ends one counted motion when its answer's handler returns, after the state it stores.
struct MotionEnd {
    std::function<void()> end;
    ~MotionEnd() {
        end();
    }
};

} // namespace

// ============================================================================
// measure_path() — home, then sweep one belt diagonal
// ============================================================================

void BeltTensionCalibrator::measure_path(
    BeltPath path, std::function<void(int percent, float freq_hz)> on_progress,
    std::function<void(BeltResponse)> on_complete, BeltErrorCallback on_error,
    std::optional<BeltSweepWindow> window) {
    if (!api_) {
        spdlog::warn("[BeltTension] measure_path called without API");
        if (on_error) {
            on_error("No printer connection");
        }
        return;
    }

    // A run may still be sweeping; stop listening to it before starting anew.
    cancel();
    const uint32_t generation = ++run_generation_;

    state_.store(State::HOMING);
    // One counted motion spans the homing and the sweep: it ends when the printer answers the
    // TEST_RESONANCES request, or earlier when homing fails or the run was cancelled before
    // the sweep was sent.
    motion_begin();
    spdlog::info("[BeltTension] Measuring belt path {}", output_name(path));

    ensure_homed_then(
        api_, lifetime_,
        [this, generation, path, window, on_progress, on_complete, on_error]() {
            if (generation != run_generation_) {
                spdlog::debug("[BeltTension] Cancelled while homing; not starting the sweep");
                motion_end();
                return;
            }
            state_.store(State::MEASURING);
            run_cancel_ = api_->advanced().test_belt_resonance(
                axis_param(path), output_name(path),
                lifetime_.bg_cb("BeltTensionCalibrator::sweep_progress",
                                [this, generation, on_progress](int percent, float freq_hz) {
                                    if (generation == run_generation_ && on_progress)
                                        on_progress(percent, freq_hz);
                                }),
                lifetime_.bg_cb("BeltTensionCalibrator::sweep_complete",
                                [this, generation, on_complete](const BeltResponse& response) {
                                    if (generation != run_generation_)
                                        return;
                                    run_cancel_ = nullptr;
                                    state_.store(State::IDLE);
                                    if (on_complete)
                                        on_complete(response);
                                }),
                lifetime_.bg_cb("BeltTensionCalibrator::sweep_error",
                                [this, generation, on_error](const MoonrakerError& err) {
                                    if (generation != run_generation_)
                                        return;
                                    run_cancel_ = nullptr;
                                    state_.store(State::ERROR);
                                    spdlog::error("[BeltTension] Sweep failed: {}", err.message);
                                    if (on_error)
                                        on_error(err.message);
                                }),
                window, lifetime_.bg_cb("BeltTensionCalibrator::sweep_answered", [this]() {
                    motion_end();
                }));
        },
        [this, generation, on_error](const MoonrakerError& err) {
            const MotionEnd end{[this]() { motion_end(); }};
            if (generation != run_generation_)
                return;
            state_.store(State::ERROR);
            spdlog::error("[BeltTension] Homing failed: {}", err.message);
            if (on_error)
                on_error(err.message);
        });
}

// ============================================================================
// settle() - home, then run the settling laps
// ============================================================================

void BeltTensionCalibrator::motion_begin() {
    motion_in_flight_.fetch_add(1);
}

void BeltTensionCalibrator::motion_end() {
    if (motion_in_flight_.fetch_sub(1) == 1 && on_motion_settled_) {
        on_motion_settled_();
    }
}

void BeltTensionCalibrator::settle(const BeltSettleInputs& inputs, std::function<void()> on_done,
                                   std::function<void(BeltSettleRefusal)> on_refused,
                                   BeltErrorCallback on_error) {
    if (!api_) {
        spdlog::warn("[BeltTension] settle called without API");
        if (on_error) {
            on_error("No printer connection");
        }
        return;
    }

    cancel();
    const uint32_t generation = ++run_generation_;

    // Planned before homing, so a refusal sends nothing at all. A G28 homes
    // every axis, so the plan holds once homing is done.
    const BeltSettlePlan plan = plan_belt_settle(inputs);
    if (plan.refusal != BeltSettleRefusal::NONE) {
        spdlog::warn("[BeltTension] Settling refused: {}", static_cast<int>(plan.refusal));
        if (on_refused) {
            on_refused(plan.refusal);
        }
        return;
    }

    state_.store(State::HOMING);
    motion_begin(); // ends with the laps' answer, or the homing's when nothing follows it
    spdlog::info("[BeltTension] Settling belts: {} laps at {:.0f} mm/s, about {:.0f} s, over "
                 "X[{:.1f},{:.1f}] Y[{:.1f},{:.1f}] (front clearance {:.0f} mm, plate {})",
                 std::max(1, inputs.laps), plan.speed_mm_s, plan.seconds, plan.lap_area.x_min,
                 plan.lap_area.x_max, plan.lap_area.y_min, plan.lap_area.y_max,
                 inputs.front_clearance_mm, inputs.plate ? "known" : "unknown");

    ensure_homed_then(
        api_, lifetime_,
        [this, generation, plan, on_done, on_error]() {
            if (generation != run_generation_) {
                spdlog::debug("[BeltTension] Cancelled while homing; not settling");
                motion_end();
                return;
            }
            state_.store(State::SETTLING);
            api_->execute_gcode(
                plan.gcode,
                lifetime_.bg_cb("BeltTensionCalibrator::settle_done",
                                [this, generation, on_done]() {
                                    const MotionEnd end{[this]() { motion_end(); }};
                                    if (generation != run_generation_)
                                        return;
                                    state_.store(State::IDLE);
                                    if (on_done)
                                        on_done();
                                }),
                lifetime_.bg_cb("BeltTensionCalibrator::settle_error",
                                [this, generation, on_error](const MoonrakerError& err) {
                                    const MotionEnd end{[this]() { motion_end(); }};
                                    if (generation != run_generation_)
                                        return;
                                    state_.store(State::ERROR);
                                    spdlog::error("[BeltTension] Settling failed: {}", err.message);
                                    if (on_error)
                                        on_error(err.message);
                                }),
                plan.timeout_ms, /*silent=*/false, /*on_queued=*/nullptr,
                /*caller_surfaces_errors=*/true);
        },
        [this, generation, on_error](const MoonrakerError& err) {
            const MotionEnd end{[this]() { motion_end(); }};
            if (generation != run_generation_)
                return;
            state_.store(State::ERROR);
            spdlog::error("[BeltTension] Homing failed: {}", err.message);
            if (on_error)
                on_error(err.message);
        });
}

// ============================================================================
// buzz_path() - identify a path's motor
// ============================================================================

void BeltTensionCalibrator::buzz_path(BeltPath path, std::function<void()> on_done,
                                      BeltErrorCallback on_error) {
    if (!api_) {
        spdlog::warn("[BeltTension] buzz_path called without API");
        if (on_error) {
            on_error("No printer connection");
        }
        return;
    }

    cancel();
    const uint32_t generation = ++run_generation_;
    const std::string gcode = std::string("STEPPER_BUZZ STEPPER=") + belt_path_stepper(path);
    state_.store(State::BUZZING);
    spdlog::info("[BeltTension] Identifying path {}: {}", output_name(path), gcode);

    auto done = [this, generation, on_done]() {
        const MotionEnd end{[this]() { motion_end(); }};
        if (generation != run_generation_)
            return;
        state_.store(State::IDLE);
        if (on_done)
            on_done();
    };
    motion_begin();
    api_->execute_gcode(gcode, lifetime_.bg_cb("BeltTensionCalibrator::buzz_done", done),
                        lifetime_.bg_cb("BeltTensionCalibrator::buzz_error",
                                        [this, generation, on_error](const MoonrakerError& err) {
                                            const MotionEnd end{[this]() { motion_end(); }};
                                            if (generation != run_generation_)
                                                return;
                                            state_.store(State::IDLE);
                                            spdlog::warn("[BeltTension] Buzz failed: {}",
                                                         err.message);
                                            if (on_error)
                                                on_error(err.message);
                                        }),
                        /*timeout_ms=*/0, /*silent=*/false, /*on_queued=*/nullptr,
                        /*caller_surfaces_errors=*/true);
}

// ============================================================================
// cancel() / emergency_abort() / reset()
// ============================================================================

void BeltTensionCalibrator::cancel() {
    spdlog::info("[BeltTension] Cancelling (was state={})", static_cast<int>(state_.load()));
    ++run_generation_;
    if (run_cancel_) {
        run_cancel_();
        run_cancel_ = nullptr;
    }
    state_.store(State::IDLE);
}

void BeltTensionCalibrator::emergency_abort() {
    cancel();
    helix::emergency_stop_and_restart(api_, "BeltTensionCalibrator");
}

void BeltTensionCalibrator::reset() {
    spdlog::info("[BeltTension] Resetting calibrator");
    cancel();
    hardware_ = BeltTensionHardware{};
}

} // namespace helix::calibration
