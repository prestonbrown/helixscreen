// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"

#include <cstddef>

/// Rendering a timelapse video on a printer with very little memory can freeze
/// it, so moonraker-timelapse's auto-render is turned off there, once.
namespace helix {

class ITimelapseAPI;
class PrinterDiscovery;
enum class MoonrakerLocality;

namespace timelapse {

/// Below this total memory a video render can bring the Moonraker host down.
inline constexpr size_t kSmallHostKb = 128 * 1024;

/// What to do about the plugin's auto-render setting.
enum class AutorenderStep {
    Nothing, ///< write nothing
    Mark,    ///< already off: remember that this printer is settled
    TurnOff, ///< turn it off, then remember
};

/// @p host_kb is the Moonraker host's total memory, 0 when unknown. @p locked
/// means moonraker.conf holds the setting, so a change would not survive.
/// @p settled means this printer has had its turn-off, or the user chose.
/// @p on_host means this app runs on the Moonraker host. The settled mark is
/// this app's own, so an app elsewhere would undo a choice made on the printer.
[[nodiscard]] inline AutorenderStep autorender_step(size_t host_kb, bool autorender, bool locked,
                                                    bool settled, bool job_holds, bool on_host) {
    if (!on_host || settled || job_holds || host_kb == 0 || host_kb >= kSmallHostKb ||
        (autorender && locked)) {
        return AutorenderStep::Nothing;
    }
    return autorender ? AutorenderStep::TurnOff : AutorenderStep::Mark;
}

/// Total memory of the machine that renders the video, in kB, or 0 when
/// unknown. This machine's own memory counts only when Moonraker runs on it.
[[nodiscard]] size_t moonraker_host_kb(const PrinterDiscovery& hw, MoonrakerLocality locality);

/// The user used the auto-render switch: the active printer keeps their choice.
void note_autorender_choice();

/// Applies autorender_step() to the connected printer, at each connect and at
/// the end of each job. Main thread only.
class SmallHostAutorender {
  public:
    SmallHostAutorender();

    /// Reads the plugin's settings and turns auto-render off when due.
    void apply(ITimelapseAPI& api, size_t host_kb, bool job_holds, bool on_host);

    /// apply() against the connected printer, when its plugin records.
    void apply_to_printer(bool job_holds);

  private:
    bool had_job_ = false;
    ObserverGuard lifecycle_observer_;
    AsyncLifetimeGuard lifetime_;
};

SmallHostAutorender& small_host_autorender();

} // namespace timelapse
} // namespace helix
