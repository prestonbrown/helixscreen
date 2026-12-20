// SPDX-License-Identifier: GPL-3.0-or-later

#include "timelapse_recorder.h"

#include "i_moonraker_sub_apis.h"
#include "lvgl.h"
#include "moonraker_error.h"
#include "pre_print_option.h"
#include "print_job_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "printer_timelapse_state.h"
#include "settings_manager.h"
#include "translation_loader.h"

#include <spdlog/spdlog.h>

namespace helix::timelapse {
namespace {

/// The firmware's own line setting its timelapse setting to @p on: the database
/// option's pre-start line, which is what writes it at a print start too.
std::string firmware_line(const PrinterState& state, const Inputs& in, bool on) {
    const PrePrintOption* opt =
        state.profile_state().pre_print_option_set().find(in.firmware_option_id);
    return opt ? render_pre_start_gcode(*opt, on) : std::string();
}

class NoRecorder final : public Recorder {
  public:
    RecorderKind kind() const override {
        return RecorderKind::None;
    }
    bool records_next_print(const Inputs&) const override {
        return false;
    }
    bool changes_mid_print() const override {
        return false;
    }
    bool has_capture_settings() const override {
        return false;
    }
    void set_recording(const WriteContext&, const Inputs&, bool, IMoonrakerAPI::SuccessCallback,
                       IMoonrakerAPI::ErrorCallback on_error) const override {
        spdlog::warn("[Timelapse] Nothing on this printer records timelapses");
        if (on_error) {
            MoonrakerError err;
            err.type = MoonrakerErrorType::UNKNOWN;
            err.message_tag = TR_NOOP("This printer has no timelapse recording");
            err.message = lv_tr(err.message_tag);
            on_error(err);
        }
    }
    void note_start_choice(const WriteContext&, const Inputs&, bool) const override {}
    std::string restore_line(const PrinterState&, const Inputs&) const override {
        return {};
    }
};

/// moonraker-timelapse: a global `enabled` setting it keeps itself, read at
/// each frame, so a change applies to the running print.
class PluginRecorder final : public Recorder {
  public:
    RecorderKind kind() const override {
        return RecorderKind::Plugin;
    }
    bool records_next_print(const Inputs& in) const override {
        return in.plugin_enabled;
    }
    bool changes_mid_print() const override {
        return true;
    }
    bool has_capture_settings() const override {
        return true;
    }
    void set_recording(const WriteContext& ctx, const Inputs&, bool on,
                       IMoonrakerAPI::SuccessCallback on_done,
                       IMoonrakerAPI::ErrorCallback on_error) const override {
        spdlog::info("[Timelapse] Plugin recording {}", on ? "on" : "off");
        PrinterState* state = &ctx.state;
        ctx.api.timelapse().set_timelapse_enabled(
            on,
            [state, on, on_done = std::move(on_done)]() {
                // The plugin reports no change, so a write that succeeded is
                // the new setting.
                state->set_timelapse_plugin_enabled(on);
                if (on_done) {
                    on_done();
                }
            },
            std::move(on_error));
    }
    void note_start_choice(const WriteContext& ctx, const Inputs& in, bool on) const override {
        // The plugin has no per-print setting: the start writes the global one.
        set_recording(ctx, in, on, nullptr, [](const MoonrakerError& err) {
            spdlog::error("[Timelapse] Plugin recording not set at print start: {}", err.message);
        });
    }
    std::string restore_line(const PrinterState&, const Inputs&) const override {
        return {};
    }
};

/// A firmware the printer database declares a timelapse option for. It reads
/// its setting when a print starts, refuses a change during one, and clears it
/// when each print ends, so HelixScreen keeps the user's choice and hands it
/// back after every print.
class FirmwareRecorder final : public Recorder {
  public:
    RecorderKind kind() const override {
        return RecorderKind::Firmware;
    }
    bool records_next_print(const Inputs& in) const override {
        return in.choice.value_or(in.firmware_setting.value_or(false));
    }
    bool changes_mid_print() const override {
        return false;
    }
    bool has_capture_settings() const override {
        return false;
    }
    void set_recording(const WriteContext& ctx, const Inputs& in, bool on,
                       IMoonrakerAPI::SuccessCallback on_done,
                       IMoonrakerAPI::ErrorCallback) const override {
        remember(ctx, on);
        if (ctx.print_running) {
            spdlog::info("[Timelapse] Firmware recording {} from the next print",
                         on ? "on" : "off");
        } else {
            send(ctx, firmware_line(ctx.state, in, on));
        }
        if (on_done) {
            on_done();
        }
    }
    void note_start_choice(const WriteContext& ctx, const Inputs& in, bool on) const override {
        // The option's own pre-start line sets the firmware for this print. A
        // toggle left at its default is no choice, so the firmware's own
        // setting, made elsewhere, keeps standing.
        if (on != records_next_print(in)) {
            remember(ctx, on);
        }
    }
    std::string restore_line(const PrinterState& state, const Inputs& in) const override {
        if (!in.choice || !in.firmware_setting || *in.choice == *in.firmware_setting) {
            return {};
        }
        return firmware_line(state, in, *in.choice);
    }

  private:
    static void remember(const WriteContext& ctx, bool on) {
        SettingsManager::instance().set_timelapse_choice(on);
        ctx.state.set_timelapse_choice(on);
    }
    static void send(const WriteContext& ctx, const std::string& line) {
        if (line.empty()) {
            return;
        }
        spdlog::info("[Timelapse] Firmware recording: {}", line);
        // The firmware reports the stored setting back; a refusal leaves the
        // choice in place for the next print, so it is logged, not shown.
        ctx.api.execute_gcode(
            line, nullptr,
            [line](const MoonrakerError& err) {
                spdlog::warn("[Timelapse] '{}' refused: {}", line, err.message);
            },
            /*timeout_ms=*/0, /*silent=*/false, /*on_queued=*/nullptr,
            /*caller_surfaces_errors=*/false);
    }
};

const NoRecorder kNone;
const PluginRecorder kPlugin;
const FirmwareRecorder kFirmware;

WriteContext context_for(IMoonrakerAPI& api, PrinterState& state) {
    return WriteContext{api, state, machine_busy(state)};
}

} // namespace

bool machine_busy(const PrinterState& state) {
    // RAW_PRINT_STATE_OK: the firmware refuses a change while it holds a job.
    return printer_has_job(state.print_state().get_print_job_state()) ||
           state.print_state().get_print_lifecycle() == PrintState::Preparing;
}

RecorderKind recorder_kind(const Inputs& in) {
    if (!in.firmware_option_id.empty()) {
        return RecorderKind::Firmware;
    }
    return in.plugin_available ? RecorderKind::Plugin : RecorderKind::None;
}

const Recorder& recorder(RecorderKind kind) {
    switch (kind) {
    case RecorderKind::Plugin:
        return kPlugin;
    case RecorderKind::Firmware:
        return kFirmware;
    case RecorderKind::None:
        break;
    }
    return kNone;
}

const Recorder& current_recorder(const PrinterState& state) {
    return state.timelapse_state().recorder();
}

void set_recording(IMoonrakerAPI& api, PrinterState& state, bool on,
                   IMoonrakerAPI::SuccessCallback on_done, IMoonrakerAPI::ErrorCallback on_error) {
    const Inputs in = state.timelapse_state().inputs();
    recorder(recorder_kind(in))
        .set_recording(context_for(api, state), in, on, std::move(on_done), std::move(on_error));
}

void note_start_choice(IMoonrakerAPI& api, PrinterState& state, bool on) {
    const Inputs in = state.timelapse_state().inputs();
    recorder(recorder_kind(in)).note_start_choice(context_for(api, state), in, on);
}

} // namespace helix::timelapse
