// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/**
 * @file tip_forming_runner.h
 * @brief Runs one tip forming tune against the printer (#2187).
 *
 * App-lifetime, owned by SubjectInitializer like ColdPullRunner, so closing the
 * overlay never leaves trial values, a forced form_tip or the tune's heat behind.
 * TipFormFlow decides; this class feeds it the printer's answers, applies what it
 * returns through the filament system's ITipForming, and publishes the tip_form_*
 * subjects the overlay binds.
 */

#include "ui_calibration_holds.h"

#include "ams_tip_forming.h"
#include "async_lifetime_guard.h"
#include "calibration_owned_heat.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "subject_managed_panel.h"
#include "tip_forming_flow.h"

#include <array>
#include <cstdint>
#include <lvgl.h>
#include <optional>
#include <string>

namespace helix {
class PrinterState;
class AmsBackend;
} // namespace helix

namespace helix::ui {

/// What the hotend choice on Setup is.
enum class TipHotendChoice : int { Profile = 0, Measured = 1 };

/// The measurements "Measure your own" edits, in the order Setup lists them.
enum class TipGeometryField : int { NozzleToBlockTop = 0, BlockTopToSinkTop = 1, Heatsink = 2 };

class TipFormRunner {
  public:
    /// The rows of the values card, in the order the overlay lists them.
    static constexpr int kValueRows = 7;
    /// How long a lane may take to reach, or leave, the toolhead after the firmware
    /// answers, before the step counts as failed.
    static constexpr uint32_t kSettleTimeoutMs = 60000;
    static constexpr uint32_t kSettlePollMs = 250;
    /// After a reconnect, how long before an owed restore is read and sent.
    static constexpr uint32_t kOwedSettleMs = 5000;

    explicit TipFormRunner(PrinterState& state);
    ~TipFormRunner(); ///< ends a live tune with its cleanup sent

    TipFormRunner(const TipFormRunner&) = delete;
    TipFormRunner& operator=(const TipFormRunner&) = delete;

    void init_subjects(); ///< the tip_form_* subjects; once
    /// Ends a live tune with its cleanup sent while the client can still send.
    void before_disconnect();

    /// Shows Setup again when no tune is live, from the printer as it is now.
    void prepare_setup();
    [[nodiscard]] tip::TipFormRefusal can_start() const;

    // Setup's choices.
    void select_lane(int step); ///< the next (+1) or previous (-1) lane holding filament
    void select_hotend(TipHotendChoice choice);
    void adjust_geometry(TipGeometryField field, int delta_tenths_mm);

    // User events, each forwarded to the flow with what it returns applied.
    tip::TipFormRefusal start(); ///< Setup -> Confirm
    void retry();                ///< Result or Failed -> Confirm with the same values
    void confirm();
    void back();
    void judge(tip::TipShape shape);
    void try_again();
    void save(bool turn_form_tip_on);
    void leave();

    /// A tune has run a pass, or has something under way, and has not ended.
    [[nodiscard]] bool running() const;
    [[nodiscard]] const tip::TipFormFlow* flow() const {
        return flow_ ? &*flow_ : nullptr;
    }
    [[nodiscard]] int slot() const {
        return slot_;
    }
    [[nodiscard]] const tip::TipFormValues& suggested() const {
        return suggested_;
    }

    /// A link drop left the tune's changes to put back once the printer answers again.
    [[nodiscard]] bool owes_restore() const {
        return owed_.has_value();
    }

    /// The filament system to tune instead of the app's: tests only.
    void set_backend_for_test(AmsBackend* backend) {
        backend_override_ = backend;
    }

  private:
    enum class Expect { Nothing, Loaded, Unloaded };

    [[nodiscard]] AmsBackend* backend() const;
    [[nodiscard]] ITipForming* control() const;
    [[nodiscard]] int loaded_slot() const;
    [[nodiscard]] bool lane_has_filament(int slot) const;
    [[nodiscard]] bool settled(Expect expect, int slot) const;
    void apply(const tip::TipFormActions& a);
    void run_step(ITipForming::Step step, int slot, Expect expect);
    void step_answered(uint32_t gen, bool ok, const std::string& error, Expect expect, int slot);
    void finish_step(bool ok, const std::string& error);
    void cancel_settle_timer();
    void watch(bool on);
    void on_printer_state();
    /// A command that tries values was refused: the tune stops and puts them back.
    void command_refused(uint32_t gen, const std::string& error);
    /// A lane operation's answer no longer counts.
    void stop_waiting_on_step();
    /// Drop the flow with its timer and any answer still on its way.
    void reset_flow();
    /// A link drop leaves what the tune changed live: owe its undoing to the reconnect.
    void owe(const tip::TipFormActions& owed);
    void drop_owed();
    void on_owed_link();
    void settle_owed();
    void send_owed();
    void cancel_owed_timer();
    /// Setup follows a restart's config while no tune runs.
    void watch_ready();
    void on_klippy_state(int klippy);
    void own_heat();
    void refresh_setup();
    void publish();
    /// The saved values in the calibration history, for the Calibration screen's tile.
    void record_history() const;
    void publish_setup();
    void load_geometry();
    void save_geometry() const;

    PrinterState& state_;
    AmsBackend* backend_override_ = nullptr;
    std::optional<tip::TipFormFlow> flow_;
    CalibrationOwnedHeat heat_;
    calibration::StageHolds holds_;

    int slot_ = -1;
    int print_temp_c_ = 0;
    int min_temp_c_ = 0;
    TipHotendChoice hotend_ = TipHotendChoice::Profile;
    tip::HotendGeometry measured_{};
    tip::TipFormValues loaded_{};
    tip::TipFormValues suggested_{};
    bool form_tip_on_ = false;

    uint32_t step_gen_ = 0;
    /// Counts flows, so a refusal that lands after its tune is gone is ignored.
    uint32_t tune_gen_ = 0;
    std::string system_name_;
    Expect settle_expect_ = Expect::Nothing;
    int settle_slot_ = -1;
    uint32_t settle_waited_ms_ = 0;
    lv_timer_t* settle_timer_ = nullptr;

    ObserverGuard lifecycle_observer_;
    ObserverGuard klippy_observer_;
    ObserverGuard connection_observer_;
    /// What a link drop left to put back; outlives the flow until it is sent.
    struct OwedRestore {
        bool values;
        bool form_tip_off;
    };
    std::optional<OwedRestore> owed_;
    ObserverGuard owed_conn_observer_;
    ObserverGuard owed_klippy_observer_;
    lv_timer_t* owed_timer_ = nullptr;
    ObserverGuard ready_observer_;
    int last_klippy_state_ = -1;
    AsyncLifetimeGuard lifetime_;

    SubjectManager subjects_;
    bool subjects_initialized_ = false;
    helix::Subject stage_{};
    helix::Subject refusal_{};
    helix::Subject pass_{};
    helix::Subject hotend_subject_{};
    helix::Subject value_hl_{};
    helix::Subject needs_clear_{};
    helix::Subject zone_block_{};
    helix::Subject zone_sink_bottom_{};
    helix::Subject zone_sink_top_{};
    helix::Subject span_low_{};
    helix::Subject span_high_{};
    helix::Subject lane_text_{};
    char lane_text_buf_[64] = {};
    helix::Subject temp_text_{};
    char temp_text_buf_[32] = {};
    helix::Subject pass_text_{};
    char pass_text_buf_[32] = {};
    helix::Subject change_text_{};
    char change_text_buf_[160] = {};
    helix::Subject error_text_{};
    char error_text_buf_[512] = {};
    helix::Subject reason_text_{};
    char reason_text_buf_[128] = {};
    helix::Subject clear_text_{};
    char clear_text_buf_[96] = {};
    helix::Subject heats_text_{};
    char heats_text_buf_[96] = {};
    helix::Subject saving_text_{};
    char saving_text_buf_[96] = {};
    helix::Subject saved_text_{};
    char saved_text_buf_[192] = {};
    std::array<helix::Subject, kValueRows> values_{};
    std::array<std::array<char, 32>, kValueRows> value_bufs_{};
    std::array<helix::Subject, kValueRows> details_{};
    std::array<std::array<char, 32>, kValueRows> detail_bufs_{};
    std::array<helix::Subject, 3> geometry_{};
    std::array<std::array<char, 16>, 3> geometry_bufs_{};
};

/// The app's TipFormRunner, or nullptr before it exists.
[[nodiscard]] TipFormRunner* get_tip_form_runner();

/// Opens the tip forming overlay on Setup.
void open_tip_forming_overlay();

/// Whether the connected filament system offers tip forming to tune.
[[nodiscard]] bool tip_forming_offered();

} // namespace helix::ui
