// SPDX-License-Identifier: GPL-3.0-or-later
#include "scripted_step.h"

#include "ui_emergency_stop.h"

#include "calibration_abort.h"
#include "gcode_response_lines.h"
#include "i_moonraker_api.h"
#include "moonraker_error.h"
#include "translation_loader.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <utility>

namespace helix::calibration {

namespace {
constexpr const char* kTag = "[ScriptedStep]";

double seconds_since(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
}
} // namespace

ScriptedStep::ScriptedStep(StepInfo info, Routine routine, size_t variant, RoutineHost& host,
                           size_t start_at)
    : info_(std::move(info)), routine_(std::move(routine)), variant_(variant), host_(host),
      start_at_(start_at) {}

ScriptedStep::~ScriptedStep() {
    lifetime_.invalidate();
    stop_listening();
}

const RoutineVariant& ScriptedStep::variant() const {
    static const RoutineVariant kNone{};
    return variant_ < routine_.variants.size() ? routine_.variants[variant_] : kNone;
}

void ScriptedStep::start(StepContext& ctx) {
    ctx_ = &ctx;
    gcode_in_flight_ = false;
    overdue_ = false;
    armed_ = false;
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
    case RoutineOp::Gcode:
    case RoutineOp::PositionedGcode:
        report(lv_tr(a.phase));
        send(a);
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
    }
}

void ScriptedStep::listen_for(const RoutineAction& a) {
    waits_reply_seen_ = false;
    if (a.op != RoutineOp::PositionedGcode || !ctx_) {
        return;
    }
    static unsigned s_serial = 0;
    reply_handler_ = "scripted_step_" + std::to_string(++s_serial);
    const std::string waits = a.waits_reply;
    // Klipper delivers a command's console lines before its answer, and both
    // reach the main thread in that order.
    ctx_->api.register_method_callback(
        "notify_gcode_response", reply_handler_,
        [tok = lifetime_.token(), waits, this](const nlohmann::json& msg) {
            const std::string* line = helix::first_gcode_response_param(msg);
            if (!line || !firmware_reply_begins(*line, waits)) {
                return;
            }
            tok.defer("ScriptedStep::waits_reply", [this]() { waits_reply_seen_ = true; });
        });
}

void ScriptedStep::stop_listening() {
    if (!reply_handler_.empty() && ctx_) {
        ctx_->api.unregister_method_callback("notify_gcode_response", reply_handler_);
    }
    reply_handler_.clear();
}

void ScriptedStep::send(const RoutineAction& a) {
    listen_for(a);
    gcode_in_flight_ = true;
    overdue_ = false;
    sent_at_ = std::chrono::steady_clock::now();
    spdlog::info("{} {}: {}", kTag, routine_.id, a.text);
    ctx_->api.execute_gcode(
        a.text, lifetime_.bg_cb("ScriptedStep.gcode_done", [this, a]() { command_done(a); }),
        lifetime_.bg_cb("ScriptedStep.gcode_error",
                        [this, a](const MoonrakerError& err) {
                            if (err.type == MoonrakerErrorType::TIMEOUT) {
                                // The command can still be running: Klipper's
                                // idle state reads Ready through a long Python
                                // command, so only Klipper's own answer settles it.
                                spdlog::warn("{} {} unanswered after {:.0f} s; asking whether "
                                             "the printer is still busy",
                                             kTag, a.text, seconds_since(sent_at_));
                                overdue_ = true;
                                report(lv_tr("Waiting for the printer to finish"));
                                ask_if_done(a);
                                return;
                            }
                            gcode_in_flight_ = false;
                            spdlog::warn("{} {} failed: {}", kTag, a.text, err.message);
                            fail(lv_tr("The printer reported an error."), err.message);
                        }),
        a.timeout_ms);
}

void ScriptedStep::command_done(const RoutineAction& a) {
    gcode_in_flight_ = false;
    overdue_ = false;
    stop_listening();
    if (a.op != RoutineOp::PositionedGcode) {
        advance();
        return;
    }
    armed_ = waits_reply_seen_;
    if (!armed_) {
        spdlog::info("{} {}: {} done without asking for positioning", kTag, routine_.id, a.text);
        advance();
        return;
    }
    // The firmware waits for the owner, then for the same command again.
    spdlog::info("{} {}: the firmware waits for positioning before {}", kTag, routine_.id, a.text);
    report(lv_tr(a.prompt));
    host_.prompt(a, [this, tok = lifetime_.token(), a]() {
        tok.defer("ScriptedStep::positioned", [this, a]() {
            if (!ctx_) {
                return;
            }
            report(lv_tr(a.phase));
            send(a);
        });
    });
}

void ScriptedStep::ask_if_done(const RoutineAction& a) {
    // Klipper runs one script at a time, so an M400 sent now is answered only
    // once the overdue command has finished.
    ctx_->api.execute_gcode(
        "M400",
        lifetime_.bg_cb("ScriptedStep.done_asked",
                        [this, a]() {
                            spdlog::info("{} {} finished after {:.0f} s", kTag, routine_.id,
                                         seconds_since(sent_at_));
                            command_done(a);
                        }),
        lifetime_.bg_cb("ScriptedStep.done_ask_error",
                        [this, a](const MoonrakerError& err) {
                            if (err.type == MoonrakerErrorType::TIMEOUT) {
                                spdlog::warn("{} {} still busy after {:.0f} s", kTag, a.text,
                                             seconds_since(sent_at_));
                                ask_if_done(a);
                                return;
                            }
                            gcode_in_flight_ = false;
                            overdue_ = false;
                            spdlog::warn("{} {} failed while overdue: {}", kTag, a.text,
                                         err.message);
                            fail(lv_tr("The printer reported an error."), err.message);
                        }),
        kBusyAskMs);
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
    return ctx_ && gcode_in_flight_;
}

void ScriptedStep::abort() {
    if (!ctx_) {
        return;
    }
    const bool restart = abort_restarts_firmware();
    lifetime_.invalidate();
    stop_listening();
    host_.cancel();
    gcode_in_flight_ = false;
    overdue_ = false;
    if (restart) {
        spdlog::warn("{} {} stopped mid-command: M112 and a firmware restart", kTag, routine_.id);
        helix::ui::begin_expected_klippy_restart("Firmware restarting...", &ctx_->api);
        emergency_stop_and_restart(&ctx_->api, "ScriptedStep");
    }
    host_.keep_resume_point(std::nullopt);
    finish(StepOutcome::aborted());
}

} // namespace helix::calibration
