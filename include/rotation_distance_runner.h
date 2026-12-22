// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Runs one guided rotation distance calibration against the printer. App-lifetime, owned
// by SubjectInitializer: the hot nozzle and the filament in motion are watched here, so
// closing or rebuilding the screen cannot leave either unattended.
// rotation_distance::Flow decides; this class feeds it the printer's events and a 1 s
// tick, applies what it returns, saves through SettingApplier, and publishes the
// rot_dist_* subjects that rotation_distance_overlay.xml binds.

#include "async_lifetime_guard.h"
#include "cleanup_hold.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "display_awake_hold.h"
#include "rotation_distance_flow.h"
#include "setting_apply.h"
#include "subject_managed_panel.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <lvgl.h>
#include <optional>
#include <string>

namespace helix {
class IMoonrakerAPI;
class PrinterState;
} // namespace helix

namespace helix::ui {

/// Why a start is refused, or Ok.
enum class RotationDistanceRefusal : int {
    Ok = 0,
    JobHoldsMachine,
    PreheatPending,
    NotReady,
    NoHeater,
    NoDrive,    ///< the config gives the active extruder no rotation_distance
    LaneLoaded, ///< a filament system holds the filament: it cannot be marked and hand fed
};

/// What a footer button does.
enum class RotationDistanceAct {
    None, ///< the button is hidden
    Leave,
    EnterDistance,
    Prime,
    Extrude,
    MarkGone,
    Save,
    Again,
    ShowGears,
    SaveGear,
    BackToResult,
    NoMatch,
};

struct RotationDistanceButton {
    RotationDistanceAct act = RotationDistanceAct::None;
    std::string label;
};

/// The footer for a moment of the run: each button's words and what a tap on it does.
struct RotationDistanceButtons {
    RotationDistanceButton back;
    RotationDistanceButton skip;
    RotationDistanceButton primary;
    bool primary_off = false; ///< shown but disabled
};

[[nodiscard]] RotationDistanceButtons
rotation_distance_buttons(const rotation_distance::Flow& flow);

class RotationDistanceRunner {
  public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;
    using Flow = rotation_distance::Flow;
    static constexpr size_t kMatchRows = rotation_distance::kMaxGearMatches;

    /// @param clock Steady time; unset reads std::chrono::steady_clock.
    explicit RotationDistanceRunner(PrinterState& state, Clock clock = {});
    ~RotationDistanceRunner();
    RotationDistanceRunner(const RotationDistanceRunner&) = delete;
    RotationDistanceRunner& operator=(const RotationDistanceRunner&) = delete;

    /// Ends a live run with the heater turned off while the client can still send.
    void before_disconnect();

    /// Registers the rot_dist_* subjects. Once.
    void init_subjects();

    [[nodiscard]] RotationDistanceRefusal can_start() const;
    /// Shows Setup again when no run is live.
    void prepare_setup();
    /// The material preset whose nozzle temperature a start heats to.
    void select_preset(int slot);
    RotationDistanceRefusal start();

    // User events.
    void prime();
    void set_mark(double mm);
    void extrude();
    void measured(double remaining_mm);
    void mark_gone();
    /// The distance before extruding, typed wrong.
    void correct_mark(double mm);
    void edit_measurement();
    void save();
    void show_gears();
    void select_gear(int index);
    void save_gear();
    void back_to_result();
    void no_match();
    void again();
    void cancel();

    [[nodiscard]] bool running() const {
        return flow_ && flow_->live();
    }
    /// The live or last flow; null before the first start.
    [[nodiscard]] const Flow* flow() const {
        return flow_ ? &*flow_ : nullptr;
    }

    [[nodiscard]] settings_apply::SettingApplier& applier() {
        return applier_;
    }

  private:
    using TimePoint = std::chrono::steady_clock::time_point;

    /// Applies @p a, then brings the watch, the holds and the subjects in line.
    void step(const rotation_distance::Actions& a);
    void send_heater(const std::string& heater, int target_c);
    void send_gcode(const std::string& gcode, uint32_t command_id);
    void apply_setting(settings_apply::SettingChange change, double rotation_distance);
    void record_history(double rotation_distance) const;
    /// Asks Klipper for the rotation distance it runs, which status does not report.
    void ask_live_distance(const std::string& extruder);
    void restore_gcode_state();
    void stop_listening();
    void watch(bool on);
    void on_temperature();
    void on_connection();
    void on_tick();
    [[nodiscard]] bool job_holds() const;
    [[nodiscard]] bool tool_is_ours() const;
    [[nodiscard]] int preset_target_c(const std::string& heater) const;
    [[nodiscard]] int heater_temp_c() const;
    [[nodiscard]] int heater_target_c() const;
    [[nodiscard]] TimePoint now() const;
    void publish_setup();
    void publish_preset();
    void publish_refusal(RotationDistanceRefusal refusal);
    void publish();
    void publish_buttons();
    void publish_result();
    void set_words(const std::string& title, const std::string& detail);

    PrinterState& state_;
    Clock clock_;
    std::optional<Flow> flow_;
    /// Counts flows, so a reply that lands after a new start is ignored.
    uint32_t flow_gen_ = 0;
    int preset_ = 0;
    int gear_ = 0;
    std::string save_error_;
    IMoonrakerAPI* listening_on_ = nullptr;
    CleanupHold heater_hold_;
    DisplayAwakeToken awake_;
    settings_apply::SettingApplier applier_;

    ObserverGuard temp_observer_;
    ObserverGuard target_observer_;
    ObserverGuard lifecycle_observer_;
    ObserverGuard connection_observer_;
    ObserverGuard klippy_observer_;
    lv_timer_t* tick_timer_ = nullptr;
    AsyncLifetimeGuard lifetime_;

    /// A string subject with its buffer.
    template <size_t N> struct Text {
        helix::Subject subject{};
        char buf[N] = {};
        void set(const std::string& s) {
            lv_subject_set_string(&subject, s.c_str());
        }
    };

    SubjectManager subjects_;
    bool subjects_initialized_ = false;
    helix::Subject stage_{};
    helix::Subject refusal_{};
    helix::Subject preset_subject_{};
    helix::Subject progress_{};
    helix::Subject busy_{};
    helix::Subject has_result_{};
    helix::Subject has_marks_{};
    helix::Subject has_detail_{};
    helix::Subject mark_tenths_{};
    helix::Subject asked_tenths_{};
    helix::Subject fed_tenths_{};
    helix::Subject marking_{};
    helix::Subject match_count_{};
    helix::Subject match_{};
    helix::Subject back_hidden_{};
    helix::Subject skip_hidden_{};
    helix::Subject primary_hidden_{};
    helix::Subject primary_off_{};
    Text<160> refusal_text_;
    Text<32> now_value_;
    Text<64> now_gear_;
    Text<32> heat_badge_;
    Text<96> title_;
    Text<384> detail_;
    Text<32> live_;
    Text<24> mark_label_;
    Text<32> marks_;
    Text<24> moved_;
    Text<32> error_;
    Text<48> target_;
    Text<24> new_value_;
    Text<48> back_;
    Text<48> skip_;
    Text<48> primary_;
    std::array<Text<48>, kMatchRows> match_label_;
    std::array<Text<32>, kMatchRows> match_detail_;
};

/// The app's runner, or nullptr before it exists.
[[nodiscard]] RotationDistanceRunner* get_rotation_distance_runner();

/// Opens the rotation distance screen on its setup page.
void open_rotation_distance_overlay();

} // namespace helix::ui
