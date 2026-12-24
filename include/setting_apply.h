// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// One way to change a Klipper setting from the screen.
//
// A caller describes the change (SettingChange): the config edits that keep it and,
// where the firmware has one, the command that makes it effective now. SettingApplier
// picks the gentlest way that works: save and send the command, or save and RESTART.
// It owns the order, the refusals, the readback and the wording of the result, so a
// panel never sends a config edit or a restart itself.
//
// Which command a setting has on which printer is decided in src/printer/setting_rules.cpp
// (nozzle size keeps its own table in nozzle_size.cpp), by capability and never by a
// firmware's name.

#include "async_lifetime_guard.h"
#include "klipper_config_editor.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace helix {
class IMoonrakerAPI;
}

namespace helix::settings_apply {

/// Where the printer reports a value after a live change. configfile.settings keeps
/// the startup value until a restart, so it can never be the readback.
struct Readback {
    std::string object; ///< "extruder"
    std::string field;  ///< "pressure_advance"
    double value = 0.0;
    double tolerance = 1e-6;
};

struct SettingChange {
    std::string section; ///< config section the edits go to
    std::vector<system::ConfigEdit> edits;
    /// What configfile.settings must hold after a restart. Unused on the live path.
    std::vector<system::ExpectedSetting> expected;
    /// Whole files already worked out and shown to the user, written in place of @c edits.
    /// Restart route only.
    std::vector<system::FileRewrite> files;
    /// The command that makes the value effective now; empty when only a restart can.
    std::string live_gcode;
    /// The printer has not shown that it knows live_gcode. Klipper answers an unknown command
    /// with an info line, not an error, so its success proves nothing: the change is saved for
    /// the next restart and the command is not sent.
    bool live_unproven = false;
    /// Empty when the firmware reports the value nowhere (input shaper).
    std::vector<Readback> readbacks;
    /// A calibration's staged values for this section (configfile.save_config_pending_items)
    /// clash with the edit at the next SAVE_CONFIG: they win over the regular lines, or fail
    /// it against an included value. Only a restart drops them. By default a clash means a
    /// staged key the edit writes; set, any staged value for the section does.
    bool any_staged_blocks = false;
    /// The caller can ask the user and apply again with restart_confirmed. Without it a
    /// clash ends as Failed.
    bool can_ask_to_restart = false;
    /// The user agreed to the restart a NeedsRestart result named.
    bool restart_confirmed = false;
};

/// How a change reaches the running Klipper.
enum class Route {
    Live,    ///< save, then the command; nothing restarts
    Restart, ///< save, then RESTART; a Klipper that does not come back is reverted
};

[[nodiscard]] Route route_for(const SettingChange& change);

enum class Outcome {
    Applied,             ///< saved and in effect
    SavedForNextRestart, ///< saved; the command was refused, unproven, or did not take
    Failed,              ///< not saved, or undone; `error` says why
    NeedsRestart,        ///< nothing written: only a restart can apply it; ask, then repeat
};

struct Result {
    Outcome outcome = Outcome::Failed;
    Route route = Route::Restart;
    std::string error; ///< untranslated detail for Failed
};

/// What a panel says when the value is saved and Klipper has not taken it yet: untranslated
/// (wrap in lv_tr). One wording for every setting that goes through the applier.
[[nodiscard]] const char* saved_for_next_restart_message();

/// Applies one change at a time. A member of the panel that uses it, like the config
/// editor it owns: destroying it cancels what is in flight and no callback follows.
/// Main thread only; the callback arrives on the main thread.
class SettingApplier {
  public:
    using Done = std::function<void(const Result&)>;

    /// False, with @p done not called, while an earlier change is still in flight.
    bool apply(IMoonrakerAPI& api, SettingChange change, Done done);

    [[nodiscard]] bool busy() const {
        return busy_;
    }

    /// The editor the applier saves through: for wiring its feature-state source and
    /// restart poll interval in a test or a mock run, never to send an edit.
    [[nodiscard]] system::KlipperConfigEditor& editor() {
        return editor_;
    }

    /// How long a restart waits for Klipper to come back READY before it is undone.
    void set_restart_timeout_ms(int timeout_ms) {
        restart_timeout_ms_ = timeout_ms;
    }

  private:
    /// The restart route: save, RESTART, check the expected values, undo on a miss.
    void run_restart(IMoonrakerAPI& api, std::shared_ptr<const SettingChange> change, Done done);
    /// The live route once the staged values are known: restart over a clash, else save.
    void continue_live(IMoonrakerAPI& api, std::shared_ptr<const SettingChange> change, Done done,
                       bool clash);
    /// The live route's first half: save the file with no restart, then send_live_command().
    void save_then_apply(IMoonrakerAPI& api, std::shared_ptr<const SettingChange> change,
                         Done done);
    /// The live route after the save: the command, then the readback.
    void send_live_command(IMoonrakerAPI& api, std::shared_ptr<const SettingChange> change,
                           Done done);
    void read_back(IMoonrakerAPI& api, std::shared_ptr<const SettingChange> change, Done done);
    /// Ends the change on the main thread: frees the applier, then tells the caller.
    void finish(Done done, Result result);

    system::KlipperConfigEditor editor_;
    AsyncLifetimeGuard lifetime_;
    int restart_timeout_ms_ = system::kSafeEditRestartTimeoutMs;
    bool busy_ = false;
    /// The API in use when the change was asked for; the live command goes out only while
    /// it is still the one.
    IMoonrakerAPI* asked_through_ = nullptr;
};

} // namespace helix::settings_apply
