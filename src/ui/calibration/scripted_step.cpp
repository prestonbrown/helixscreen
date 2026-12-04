// SPDX-License-Identifier: GPL-3.0-or-later
#include "scripted_step.h"

#include "ui_emergency_stop.h"

#include "calibration_abort.h"
#include "i_moonraker_api.h"
#include "moonraker_error.h"
#include "translation_loader.h"

#include <spdlog/spdlog.h>

#include <utility>

namespace helix::calibration {

namespace {
constexpr const char* kTag = "[ScriptedStep]";
} // namespace

ScriptedStep::ScriptedStep(StepInfo info, Routine routine, size_t variant, RoutineHost& host,
                           std::unique_ptr<PrinterBusyWatch> busy, size_t start_at)
    : info_(std::move(info)), routine_(std::move(routine)), variant_(variant), host_(host),
      busy_(std::move(busy)), start_at_(start_at) {}

ScriptedStep::~ScriptedStep() {
    lifetime_.invalidate();
    if (busy_) {
        busy_->cancel();
    }
}

const RoutineVariant& ScriptedStep::variant() const {
    static const RoutineVariant kNone{};
    return variant_ < routine_.variants.size() ? routine_.variants[variant_] : kNone;
}

void ScriptedStep::start(StepContext& ctx) {
    ctx_ = &ctx;
    gcode_in_flight_ = false;
    waiting_idle_ = false;
    next_ = start_at_;
    const auto& actions = variant().actions;
    if (actions.empty() || start_at_ > actions.size()) {
        spdlog::warn("{} {} variant {} has no action {} to run", kTag, routine_.id, variant_,
                     start_at_);
        fail(lv_tr("This calibration cannot run on this printer."));
        return;
    }
    spdlog::info("{} {} ({}) variant {} from action {}", kTag, routine_.id, routine_.provider,
                 variant_, start_at_);
    run_next();
}

void ScriptedStep::report(const std::string& phase) {
    if (!ctx_ || !ctx_->progress) {
        return;
    }
    const size_t total = variant().actions.size();
    StepProgress p;
    p.phase = phase;
    p.percent = total == 0 ? -1 : static_cast<int>(position() * 100 / total);
    ctx_->progress(p);
}

void ScriptedStep::advance() {
    if (ctx_) {
        run_next();
    }
}

void ScriptedStep::run_next() {
    const auto& actions = variant().actions;
    if (next_ >= actions.size()) {
        if (info_.power_cycle || start_at_ > 0) {
            host_.keep_resume_point(std::nullopt);
        }
        StepResult result;
        if (routine_.variants.size() > 1 && variant().label[0] != '\0') {
            result.summary = lv_tr(variant().label);
        }
        result.values = {{"variant", variant().label}};
        spdlog::info("{} {} finished", kTag, routine_.id);
        finish(StepOutcome::finished(std::move(result)));
        return;
    }
    const RoutineAction& a = actions[next_++];
    auto tok = lifetime_.token();
    switch (a.op) {
    case RoutineOp::Gcode: {
        report(lv_tr(a.phase));
        gcode_in_flight_ = true;
        spdlog::info("{} {}: {}", kTag, routine_.id, a.text);
        ctx_->api.execute_gcode(
            a.text,
            lifetime_.bg_cb("ScriptedStep.gcode_done",
                            [this]() {
                                gcode_in_flight_ = false;
                                advance();
                            }),
            lifetime_.bg_cb(
                "ScriptedStep.gcode_error",
                [this, command = std::string(a.text)](const MoonrakerError& err) {
                    gcode_in_flight_ = false;
                    if (err.type == MoonrakerErrorType::TIMEOUT && busy_ && busy_->busy()) {
                        // The answer is late, not lost: the command is still running.
                        spdlog::info("{} {} still running past its timeout; waiting", kTag,
                                     command);
                        waiting_idle_ = true;
                        busy_->when_idle(
                            [this]() {
                                waiting_idle_ = false;
                                advance();
                            },
                            wait_ceiling_ms(info_),
                            [this, command](bool) {
                                waiting_idle_ = false;
                                fail(lv_tr("The printer did not finish the calibration."), command);
                            });
                        return;
                    }
                    spdlog::warn("{} {} failed: {}", kTag, command, err.message);
                    fail(lv_tr("The printer reported an error."), err.message);
                }),
            a.timeout_ms);
        return;
    }
    case RoutineOp::WaitIdle:
        report(lv_tr("Waiting for the printer to finish"));
        if (!busy_) {
            run_next();
            return;
        }
        waiting_idle_ = true;
        busy_->when_idle(
            [this]() {
                waiting_idle_ = false;
                advance();
            },
            wait_ceiling_ms(info_),
            [this](bool) {
                waiting_idle_ = false;
                fail(lv_tr("The printer did not finish the calibration."));
            });
        return;
    case RoutineOp::Prompt:
        report(lv_tr(a.text));
        host_.prompt(a,
                     [this, tok]() { tok.defer("ScriptedStep::prompt", [this]() { advance(); }); });
        return;
    case RoutineOp::PowerCycle:
        host_.keep_resume_point(
            ResumePoint{routine_.id, static_cast<int>(variant_), static_cast<int>(next_)});
        report(lv_tr(a.text));
        spdlog::info("{} {} waits for a power cycle; resumes at action {}", kTag, routine_.id,
                     next_);
        host_.when_printer_back([this, tok]() {
            tok.defer("ScriptedStep::printer_back", [this]() {
                spdlog::info("{} {}: printer back after the power cycle", kTag, routine_.id);
                advance();
            });
        });
        return;
    case RoutineOp::SaveConfig:
        report(lv_tr("Saving the configuration"));
        host_.save_config(
            [this, tok]() { tok.defer("ScriptedStep::saved", [this]() { advance(); }); },
            [this, tok](std::string why) {
                tok.defer("ScriptedStep::save_failed", [this, why = std::move(why)]() {
                    fail(lv_tr("Saving the configuration failed."), why);
                });
            });
        return;
    }
}

void ScriptedStep::fail(std::string why, std::string cause) {
    if (info_.power_cycle || start_at_ > 0) {
        host_.keep_resume_point(std::nullopt);
    }
    finish(StepOutcome::failed(std::move(why), std::move(cause)));
}

void ScriptedStep::finish(StepOutcome outcome) {
    auto* ctx = ctx_;
    ctx_ = nullptr;
    if (ctx) {
        ctx->done(std::move(outcome));
    }
}

bool ScriptedStep::abort_restarts_firmware() const {
    return ctx_ && (gcode_in_flight_ || (waiting_idle_ && busy_ && busy_->busy()));
}

void ScriptedStep::abort() {
    if (!ctx_) {
        return;
    }
    const bool restart = abort_restarts_firmware();
    lifetime_.invalidate();
    if (busy_) {
        busy_->cancel();
    }
    host_.cancel();
    gcode_in_flight_ = false;
    waiting_idle_ = false;
    if (restart) {
        spdlog::warn("{} {} stopped mid-command: M112 and a firmware restart", kTag, routine_.id);
        helix::ui::begin_expected_klippy_restart("Firmware restarting...", &ctx_->api);
        emergency_stop_and_restart(&ctx_->api, "ScriptedStep");
    }
    host_.keep_resume_point(std::nullopt);
    finish(StepOutcome::aborted());
}

} // namespace helix::calibration
