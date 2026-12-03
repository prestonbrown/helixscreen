// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The passes of a tip forming tune, with no UI and no I/O. Each event returns what
// to send now as a TipFormActions, and TipFormRunner applies it. Every ending goes
// through exit_actions(), so no stage leaves trial values or a forced form_tip behind.
//
//   Setup -> Confirm -> [Clearing] -> Loading -> Forming -> Ejecting -> Judge -> Result
//              ^                                                                 |
//              '------------------------- try_again --------------------------- '
//   Result -> Saving -> Saved;   any op failing -> Failed -> start_pass -> Confirm

#include "print_lifecycle_state.h"
#include "tip_forming.h"

#include <optional>
#include <string>

namespace helix::tip {

/// Published on tip_form_stage and matched in tip_forming_overlay.xml.
enum class TipFormStage : int {
    Setup = 0,
    Confirm = 1,  ///< the pass's heat and moves listed, waiting for the user's go
    Clearing = 2, ///< another lane leaves the toolhead, with the tip values it had
    Loading = 3,  ///< the lane to the nozzle; the firmware heats for it
    Forming = 4,  ///< the firmware's unload, which forms the tip
    Ejecting = 5, ///< the lane back out of its unit
    Judge = 6,
    Result = 7,
    Saving = 8,
    Saved = 9,
    Failed = 10,
};

/// Why a tune cannot start, or Ok; checked in this order. Published on tip_form_refusal.
enum class TipFormRefusal : int {
    Ok = 0,
    JobHoldsMachine = 1, ///< printing, paused or a print starting
    NotReady = 2,        ///< Klipper not ready or the link down
    NoTipForming = 3,    ///< the filament system has no tunable tip forming
    CutterInUse = 4,     ///< unloads cut, so a formed tip is never seen
    NoLane = 5,          ///< no lane chosen, or it holds no filament
    SystemBusy = 6,      ///< the filament system is already running an operation
};

[[nodiscard]] TipFormRefusal tip_form_refusal(PrintState lifecycle, bool klippy_ready, bool tunable,
                                              bool cutter_on, bool lane_has_filament,
                                              bool system_busy);

struct TipFormSetup {
    int slot = -1;
    int print_temp_c = 0; ///< the temperature the firmware heats the lane to
    int min_temp_c = 0;   ///< the material's printable floor
    HotendZones zones;
    TipFormValues loaded;    ///< what the firmware ran with before the tune
    TipFormValues first;     ///< the first pass's values
    bool form_tip_on = true; ///< whether unloads form a tip before the tune
};

/// What to send, in this order: values, form_tip, then at most one lane operation.
struct TipFormActions {
    bool apply = false;        ///< send values() at runtime
    bool apply_loaded = false; ///< send the loaded values back
    int form_tip = -1;         ///< 1 or 0: switch tip forming on unloads; -1 leaves it
    int clear_slot = -1;       ///< unload this other lane before anything changes
    int load_slot = -1;
    int unload_slot = -1;
    int eject_slot = -1;
    bool save = false;             ///< write values() to the config file
    bool save_form_tip_on = false; ///< with save: also turn tip forming on there
    bool release_heat = false;     ///< the heat the tune caused may now be turned off
    bool record = false;           ///< the save landed: record it in the calibration history
    [[nodiscard]] bool empty() const;
};

class TipFormFlow {
  public:
    explicit TipFormFlow(TipFormSetup setup);

    [[nodiscard]] TipFormStage stage() const {
        return stage_;
    }
    [[nodiscard]] const TipFormSetup& setup() const {
        return setup_;
    }
    /// The values the last pass ran (the first pass's before any has run).
    [[nodiscard]] const TipFormValues& values() const {
        return values_;
    }
    /// The values the pass being confirmed will run: try_again()'s until a pass
    /// takes them, values() otherwise.
    [[nodiscard]] const TipFormValues& next_values() const {
        return pending_ ? *pending_ : values_;
    }
    /// The pass under way or last run, 1-based; 0 before the first.
    [[nodiscard]] int pass() const {
        return pass_;
    }
    /// A lane operation is running.
    [[nodiscard]] bool busy() const;
    /// Something the tune started has not answered: a lane operation or the save.
    [[nodiscard]] bool waiting() const;
    /// The tune has finished: left, or left after an operation it waited out.
    [[nodiscard]] bool ended() const {
        return ended_;
    }

    /// Setup, Result or Failed -> Confirm with the current values.
    TipFormActions start_pass();
    /// Confirm -> back to where it came from; nothing sent.
    TipFormActions back();
    /// Confirm -> back to where it came from, with @p why as the error to show.
    TipFormActions refused(const std::string& why);
    /// What putting the firmware's own values back would send now, without sending
    /// it: a link that drops owes it to the reconnect.
    [[nodiscard]] TipFormActions owed_restore() const;
    /// Confirm -> the pass. @p loaded_slot is the lane in the toolhead now (-1 none).
    TipFormActions confirmed(int loaded_slot);
    /// The running lane operation ended.
    TipFormActions op_finished(bool ok, const std::string& error);
    /// Judge -> Result with last_adjustment().
    TipFormActions judged(TipShape shape);
    /// Result -> Confirm with the adjusted values, which become values() only once a
    /// pass is confirmed with them.
    TipFormActions try_again();
    /// Result -> Saving.
    TipFormActions save(bool turn_form_tip_on);
    TipFormActions save_finished(bool ok, const std::string& error);
    /// A job took the machine, or the firmware refused a command, while the tune is
    /// live: the firmware's own values and form_tip go back, and a pass under way
    /// stops (-> Failed). After @p firmware_restarted nothing is sent back: the
    /// restart has already put the firmware's values back.
    TipFormActions interrupted(const std::string& why, bool firmware_restarted = false);
    /// The user leaves. Mid-operation or mid-save the tune ends when that answers.
    TipFormActions leave();
    /// The screen is going away: the tune ends now, mid-operation or not. A save
    /// under way counts as made: its values stay with the firmware.
    TipFormActions abandon();

    [[nodiscard]] const TipAdjustment& last_adjustment() const {
        return adjustment_;
    }
    [[nodiscard]] TipShape last_shape() const {
        return shape_;
    }
    [[nodiscard]] const std::string& error() const {
        return error_;
    }

  private:
    TipFormActions begin_pass();
    TipFormActions exit_actions();
    /// The firmware's own values and form_tip back into @p a, once.
    void restore_into(TipFormActions& a);
    void fail(const std::string& error);

    TipFormSetup setup_;
    TipFormStage stage_ = TipFormStage::Setup;
    TipFormStage confirm_from_ = TipFormStage::Setup;
    TipFormValues values_;
    std::optional<TipFormValues> pending_;
    TipAdjustment adjustment_;
    TipShape shape_ = TipShape::CleanTaper;
    std::string error_;
    int pass_ = 0;
    bool applied_ = false;         ///< trial values have reached the firmware
    bool forced_form_tip_ = false; ///< the tune switched tip forming on
    bool saved_ = false;
    bool saved_form_tip_on_ = false;
    bool leaving_ = false;
    bool ran_op_ = false; ///< a lane operation has run, so the nozzle may be hot
    bool ended_ = false;
};

} // namespace helix::tip
