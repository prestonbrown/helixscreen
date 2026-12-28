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
#include <ctime>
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
    api_ = &ctx.api;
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

void ScriptedStep::report(const std::string& phase, double fraction, const std::string& detail) {
    if (!ctx_ || !ctx_->progress) {
        return;
    }
    const size_t total = variant().actions.size();
    StepProgress p;
    p.phase = phase;
    p.detail = detail;
    p.percent = total == 0 ? -1
                           : static_cast<int>((static_cast<double>(position()) + fraction) * 100.0 /
                                              static_cast<double>(total));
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
    case RoutineOp::SaveConfig:
        report(lv_tr(a.phase));
        save_config();
        return;
    case RoutineOp::Prompt:
        report(lv_tr(a.text));
        ask_then_go_on(a);
        return;
    case RoutineOp::PowerCycle:
        host_.keep_resume_point(ResumePoint{routine_.id, static_cast<int>(variant_),
                                            static_cast<int>(next_),
                                            static_cast<int64_t>(std::time(nullptr))});
        report(lv_tr(a.text));
        spdlog::info("{} {} waits for a power cycle; resumes at action {}", kTag, routine_.id,
                     next_);
        host_.when_printer_back([this, tok, a]() {
            tok.defer("ScriptedStep::printer_back", [this, a]() {
                if (!ctx_) {
                    return;
                }
                // Nothing goes out until the owner says to go on.
                spdlog::info("{} {}: printer back after the power cycle", kTag, routine_.id);
                report(lv_tr(a.back_prompt));
                ask_then_go_on(a);
            });
        });
        return;
    }
}

void ScriptedStep::save_config() {
    // A print queued from elsewhere starts the moment the routine's command
    // ends, and SAVE_CONFIG restarts Klipper under it.
    if (host_.job_holds_machine()) {
        spdlog::warn("{} {}: a print holds the machine; nothing saved", kTag, routine_.id);
        fail(lv_tr("A print is running. Try again when it ends."));
        return;
    }
    auto tok = lifetime_.token();
    // The watch reads a refused SAVE_CONFIG as the restart it expects, and then
    // waits for a Klipper that never went down.
    save_timeout_.begin(kSaveTimeoutMs, [this]() {
        if (ctx_) {
            save_.end();
            spdlog::warn("{} {}: no restart after SAVE_CONFIG", kTag, routine_.id);
            fail(lv_tr("The printer did not confirm the calibration."));
        }
    });
    save_.begin(
        api_, lv_tr("Saving config... Klipper will restart."),
        [this, tok]() {
            tok.defer("ScriptedStep::saved", [this]() {
                save_timeout_.end();
                advance();
            });
        },
        [this, tok](const std::string& why) {
            tok.defer("ScriptedStep::save_failed", [this, why]() {
                if (ctx_) {
                    fail(lv_tr("The printer reported an error."), why);
                }
            });
        });
}

void ScriptedStep::ask_then_go_on(const RoutineAction& a) {
    host_.prompt(a, [this, tok = lifetime_.token(), a]() {
        tok.defer("ScriptedStep::go_on", [this, a]() {
            if (!ctx_) {
                return;
            }
            // A print can start from elsewhere while the prompt is up.
            if (host_.job_holds_machine()) {
                spdlog::info("{} {}: a print holds the machine; staying on the prompt", kTag,
                             routine_.id);
                report(lv_tr("A print holds the printer. Continue once it ends."));
                ask_then_go_on(a);
                return;
            }
            advance();
        });
    });
}

void ScriptedStep::listen_for(const RoutineAction& a) {
    stop_listening();
    waits_reply_seen_ = false;
    done_reply_seen_ = false;
    error_line_.clear();
    resent_ = false;
    if (!api_) {
        return;
    }
    static unsigned s_serial = 0;
    reply_handler_ = "scripted_step_" + std::to_string(++s_serial);
    const ProgressSource* source = a.progress;
    progress_fraction_ = 0.0;
    if (source) {
        progress_range_ = {source->start_fallback, source->end_fallback};
        load_progress_range(a);
    }
    const bool positioned = a.op == RoutineOp::PositionedGcode;
    const std::string waits = positioned ? a.waits_reply : "";
    const std::string done = positioned ? a.done_reply : "";
    // Klipper delivers a command's console lines before its answer, and both
    // reach the main thread in that order. Lines of anything else are ignored.
    api_->register_method_callback(
        "notify_gcode_response", reply_handler_,
        [tok = lifetime_.token(), waits, done, source, a, this](const nlohmann::json& msg) {
            const std::string* line = helix::first_gcode_response_param(msg);
            if (!line) {
                return;
            }
            if (source && (firmware_reply_begins(*line, source->prefix) ||
                           firmware_reply_begins(*line, source->done_prefix))) {
                tok.defer("ScriptedStep::progress_line", [this, a, text = *line]() {
                    if (!ctx_ || !gcode_in_flight_) {
                        return;
                    }
                    const auto fraction = progress_fraction(*a.progress, text, progress_range_);
                    if (!fraction) {
                        return;
                    }
                    progress_fraction_ = std::max(progress_fraction_, *fraction);
                    report(lv_tr(a.phase), progress_fraction_, firmware_reply_text(text));
                });
            } else if (line->rfind("!!", 0) == 0) {
                tok.defer("ScriptedStep::error_reply",
                          [this, text = *line]() { error_line_ = text; });
            } else if (firmware_reply_is(*line, done)) {
                tok.defer("ScriptedStep::done_reply", [this]() { done_reply_seen_ = true; });
            } else if (firmware_reply_begins(*line, waits)) {
                tok.defer("ScriptedStep::waits_reply", [this]() { waits_reply_seen_ = true; });
            }
        });
}

void ScriptedStep::load_progress_range(const RoutineAction& a) {
    if (!api_ || !a.progress) {
        return;
    }
    api_->query_configfile(
        [tok = lifetime_.token(), this, a](const nlohmann::json& config) {
            // The range is only read, so a copy of the answer's two ends crosses over.
            const ProgressRange range = progress_range(*a.progress, config);
            tok.defer("ScriptedStep::progress_range", [this, range]() { progress_range_ = range; });
        },
        [](const MoonrakerError&) {});
}

void ScriptedStep::stop_listening() {
    if (!reply_handler_.empty() && api_) {
        api_->unregister_method_callback("notify_gcode_response", reply_handler_);
    }
    reply_handler_.clear();
}

void ScriptedStep::send(const RoutineAction& a, bool keep_listening) {
    if (!keep_listening) {
        listen_for(a);
    }
    gcode_in_flight_ = true;
    overdue_ = false;
    answer_lost_ = false;
    sent_at_ = std::chrono::steady_clock::now();
    session_at_send_ = host_.connection_session();
    spdlog::info("{} {}: {}", kTag, routine_.id, a.text);
    api_->execute_gcode(
        a.text, lifetime_.bg_cb("ScriptedStep.gcode_done", [this, a]() { command_done(a); }),
        lifetime_.bg_cb("ScriptedStep.gcode_error",
                        [this, a](const MoonrakerError& err) {
                            if (err.type == MoonrakerErrorType::TIMEOUT) {
                                command_lost(a, /*connection_lost=*/false);
                                return;
                            }
                            if (err.type == MoonrakerErrorType::CONNECTION_LOST) {
                                command_lost(a, /*connection_lost=*/true);
                                return;
                            }
                            gcode_in_flight_ = false;
                            stop_listening();
                            spdlog::warn("{} {} failed: {}", kTag, a.text, err.message);
                            fail(lv_tr("The printer reported an error."), err.message);
                        }),
        a.timeout_ms);
}

void ScriptedStep::command_lost(const RoutineAction& a, bool connection_lost) {
    // The command can still be running: Klipper's idle state reads Ready
    // through a long Python command, so only Klipper's own answer settles it.
    // The listener stays, so an error line or the firmware's reply still counts.
    spdlog::warn("{} {} {} after {:.0f} s; asking whether the printer is still busy", kTag, a.text,
                 connection_lost ? "lost with the connection" : "unanswered",
                 seconds_since(sent_at_));
    overdue_ = true;
    report(lv_tr("Waiting for the printer to finish"), progress_fraction_);
    if (connection_lost) {
        answer_lost_ = true;
        host_.when_reconnected(session_at_send_, [this, tok = lifetime_.token(), a]() {
            tok.defer("ScriptedStep::reconnected", [this, a]() {
                if (ctx_) {
                    ask_if_done(a);
                }
            });
        });
        return;
    }
    ask_if_done(a);
}

void ScriptedStep::command_done(const RoutineAction& a) {
    gcode_in_flight_ = false;
    overdue_ = false;
    if (!error_line_.empty()) {
        stop_listening();
        spdlog::warn("{} {} answered with an error: {}", kTag, a.text, error_line_);
        fail(lv_tr("The printer reported an error."), error_line_);
        return;
    }
    if (answer_lost_ && saves_later()) {
        // An error line sent while the link was down was never seen, and M400
        // answers after a failed command just as after a good one.
        stop_listening();
        spdlog::warn("{} {}: {} ended unseen; not saving its result", kTag, routine_.id, a.text);
        fail(lv_tr("The printer did not confirm the calibration."));
        return;
    }
    if (a.op != RoutineOp::PositionedGcode) {
        stop_listening();
        advance();
        return;
    }
    if (done_reply_seen_) {
        armed_ = false;
        stop_listening();
        spdlog::info("{} {}: {} finished", kTag, routine_.id, a.text);
        advance();
        return;
    }
    if (waits_reply_seen_ && !resent_) {
        // The firmware wanted the machine positioned, which the owner already
        // did: it now waits for the same command again.
        armed_ = true;
        resent_ = true;
        waits_reply_seen_ = false;
        spdlog::info("{} {}: the firmware asked for positioning; sending {} again", kTag,
                     routine_.id, a.text);
        send(a, /*keep_listening=*/true);
        return;
    }
    stop_listening();
    spdlog::warn("{} {}: {} answered without finishing", kTag, routine_.id, a.text);
    fail(lv_tr("The printer did not confirm the calibration."));
}

void ScriptedStep::ask_if_done(const RoutineAction& a) {
    // Klipper runs one script at a time, so an M400 sent now is answered only
    // once the overdue command has finished.
    api_->execute_gcode(
        "M400",
        lifetime_.bg_cb("ScriptedStep.done_asked",
                        [this, a]() {
                            spdlog::info("{} {} answered after {:.0f} s", kTag, a.text,
                                         seconds_since(sent_at_));
                            command_done(a);
                        }),
        lifetime_.bg_cb("ScriptedStep.done_ask_error",
                        [this, a](const MoonrakerError& err) {
                            if (err.type == MoonrakerErrorType::TIMEOUT ||
                                err.type == MoonrakerErrorType::CONNECTION_LOST) {
                                command_lost(a, err.type == MoonrakerErrorType::CONNECTION_LOST);
                                return;
                            }
                            gcode_in_flight_ = false;
                            overdue_ = false;
                            stop_listening();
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

bool ScriptedStep::saves_later() const {
    const auto& actions = variant().actions;
    return std::any_of(actions.begin() + static_cast<std::ptrdiff_t>(next_), actions.end(),
                       [](const RoutineAction& a) { return a.op == RoutineOp::SaveConfig; });
}

void ScriptedStep::finish(StepOutcome outcome) {
    stop_listening();
    save_timeout_.end();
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
    save_.end();
    host_.cancel();
    gcode_in_flight_ = false;
    overdue_ = false;
    if (restart) {
        spdlog::warn("{} {} stopped mid-command: M112 and a firmware restart", kTag, routine_.id);
        helix::ui::begin_expected_klippy_restart("Firmware restarting...", api_);
        emergency_stop_and_restart(api_, "ScriptedStep");
    }
    host_.keep_resume_point(std::nullopt);
    finish(StepOutcome::aborted());
}

} // namespace helix::calibration
