// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "i_moonraker_api.h"

#include <optional>
#include <string>

namespace helix {
class PrinterState;
}

/// What records a printer's timelapses, and the one way every screen reads and
/// changes whether prints record. Screens ask the recorder's questions and
/// never which system it is.
namespace helix::timelapse {

/// Which system records. XML binds the int values of `timelapse_recorder`.
enum class RecorderKind { None = 0, Plugin = 1, Firmware = 2 };

/// What a printer holds about timelapse recording. Main thread only.
struct Inputs {
    /// Moonraker lists the moonraker-timelapse component.
    bool plugin_available = false;
    /// The plugin's global `enabled` setting.
    bool plugin_enabled = false;
    /// The printer database's option for a timelapse the firmware records
    /// itself; empty when there is none. It outranks the plugin: such firmware
    /// can serve a stub of the plugin's API that ignores every write.
    std::string firmware_option_id;
    /// The setting that firmware last reported; empty before its first report.
    std::optional<bool> firmware_setting;
    /// The user's choice for this printer, kept by HelixScreen because that
    /// firmware clears its setting when each print ends; empty until chosen.
    std::optional<bool> choice;
};

/// Where a write goes and what it may assume.
struct WriteContext {
    IMoonrakerAPI& api;
    PrinterState& state;
    /// A print holds the machine.
    bool print_running = false;
};

/// One system that records timelapses.
class Recorder {
  public:
    virtual ~Recorder() = default;

    [[nodiscard]] virtual RecorderKind kind() const = 0;

    /// Whether the next print records a timelapse.
    [[nodiscard]] virtual bool records_next_print(const Inputs& in) const = 0;

    /// A change made during a print applies to that print.
    [[nodiscard]] virtual bool changes_mid_print() const = 0;

    /// Has capture settings past on and off: mode, framerate, auto-render.
    [[nodiscard]] virtual bool has_capture_settings() const = 0;

    /// Turns recording on or off for the prints that follow.
    virtual void set_recording(const WriteContext& ctx, const Inputs& in, bool on,
                               IMoonrakerAPI::SuccessCallback on_done,
                               IMoonrakerAPI::ErrorCallback on_error) const = 0;

    /// A print start's own timelapse toggle, so the next print starts from it.
    virtual void note_start_choice(const WriteContext& ctx, const Inputs& in, bool on) const = 0;

    /// The line that makes the printer hold the user's choice again, or empty
    /// when it already does or keeps nothing to restore.
    [[nodiscard]] virtual std::string restore_line(const PrinterState& state,
                                                   const Inputs& in) const = 0;
};

/// The recorder @p in describes.
[[nodiscard]] RecorderKind recorder_kind(const Inputs& in);

/// The recorder for @p kind.
[[nodiscard]] const Recorder& recorder(RecorderKind kind);

/// True while a job, or HelixScreen's own print start, holds the machine; a
/// firmware recorder takes no change then. Main thread only.
[[nodiscard]] bool machine_busy(const PrinterState& state);

/// The recorder for this printer as it stands. Main thread only.
[[nodiscard]] const Recorder& current_recorder(const PrinterState& state);

/// Turns recording on or off through this printer's recorder. Every timelapse
/// switch goes through here. Main thread only.
/// @p on_done and @p on_error may run on any thread: the plugin answers on the
/// WebSocket thread, the firmware recorder at once. Touch LVGL only through
/// helix::ui::queue_update().
void set_recording(IMoonrakerAPI& api, PrinterState& state, bool on,
                   IMoonrakerAPI::SuccessCallback on_done, IMoonrakerAPI::ErrorCallback on_error);

/// Hands a print start's timelapse toggle to this printer's recorder. Main thread only.
void note_start_choice(IMoonrakerAPI& api, PrinterState& state, bool on);

} // namespace helix::timelapse
