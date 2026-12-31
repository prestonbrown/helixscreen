// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file cold_pull_runner.h
 * @brief Runs one guided cold pull against the printer (prestonbrown/helixscreen#2011).
 *
 * App-lifetime, owned by SubjectInitializer like FilamentOpHeater: the heater is
 * watched here, never by a widget tree, so closing or rebuilding the overlay cannot
 * leave a hot nozzle unwatched. ColdPullFlow decides; this class feeds it the
 * printer's events and a 1 s tick, applies what it returns through
 * TemperatureController and IMoonrakerAPI, and publishes the stage for the overlay.
 */

#pragma once

#include "ui_widget_ref.h"

#include "async_lifetime_guard.h"
#include "cleanup_hold.h"
#include "cold_pull_flow.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "display_awake_hold.h"
#include "print_lifecycle_state.h"
#include "subject_managed_panel.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <lvgl.h>
#include <optional>
#include <string>

namespace helix {
class PrinterState;
} // namespace helix

namespace helix::ui {

/// Why a start is refused, or Ok. Published on cold_pull_refusal.
enum class ColdPullRefusal : int {
    Ok = 0,
    JobHoldsMachine,
    PreheatPending,
    NotReady,
    NoTool, ///< No tool mounted, or the active nozzle is not the mounted one's
    NoHeater,
    Running
};

/// Pure: the refusal for these inputs, checked in the order of the enum.
[[nodiscard]] ColdPullRefusal cold_pull_refusal(PrintState lifecycle, bool preheat_pending,
                                                bool klippy_ready, bool head_mounted,
                                                bool head_has_heater, bool running);

class ColdPullRunner {
  public:
    using Clock = std::function<std::chrono::steady_clock::time_point()>;

    /// @param clock Steady time; unset reads std::chrono::steady_clock.
    explicit ColdPullRunner(PrinterState& state, Clock clock = {});
    /// Applies the flow's exit_actions() when a pull is still live.
    ~ColdPullRunner();

    /// Ends a live pull with its cleanup sent while the client can still send, and
    /// owes nothing to a later connection. Teardown calls it before the disconnect,
    /// on exit and on a printer switch alike.
    void before_disconnect();

    ColdPullRunner(const ColdPullRunner&) = delete;
    ColdPullRunner& operator=(const ColdPullRunner&) = delete;

    /// Registers the cold_pull_* subjects the overlay binds. Once.
    void init_subjects();

    [[nodiscard]] ColdPullRefusal can_start() const;
    /// Shows Setup again when no pull is live, with the refusal Start would meet.
    void prepare_setup();
    /// Starts a pull on the active head with @p temps; the refusal when it cannot.
    ColdPullRefusal start(ColdPullMaterial material, ColdPullTemps temps, bool hold_pressure);

    // User events, each forwarded to the flow with what it returns applied.
    void home_and_park();
    void toolhead_ready();
    void extrude();
    void fed();
    void pulled();
    void repeat();
    void done();
    void cancel();

    [[nodiscard]] bool running() const;
    /// The live or last flow; null before the first start.
    [[nodiscard]] const ColdPullFlow* flow() const {
        return flow_ ? &*flow_ : nullptr;
    }

    /// Setup's choices, published for the overlay and read by start_from_setup().
    void select_material(ColdPullMaterial material);
    void adjust_soak(int delta_c);
    void adjust_pull(int delta_c);
    /// start() with what Setup shows; the edit is saved for the material.
    ColdPullRefusal start_from_setup();

    /// Whether Setup offers a row of nozzles: several heads, each standing for one tool.
    /// With more tools than heads a stand-in tool could load filament on the way.
    [[nodiscard]] static bool offers_nozzle_choice();
    /// start_from_setup() on the nozzle Setup aims at (TargetTool). A docked one is
    /// mounted first, and the pull starts once the change has finished. Nothing heats
    /// before.
    void start_on_target();
    /// Setup is waiting for the chosen tool.
    [[nodiscard]] bool changing_tool() const {
        return wait_.has_value();
    }
    /// Stop waiting and close the confirmation: no pull follows. A change already sent
    /// still finishes.
    void forget_tool_change();

  private:
    using TimePoint = std::chrono::steady_clock::time_point;

    /// A cleanup the printer could not take when the connection went away.
    struct Owed {
        std::string heater;
        std::string part_fan;
        int target_c = 0;
        ColdPullActions actions;
    };

    /// A start waiting for a tool change.
    struct ToolWait {
        int tool = 0;
        TimePoint since;
        bool accepted = false; ///< The request reported success
    };

    [[nodiscard]] ColdPullRefusal refusal_for(const std::string& heater, bool mounted) const;
    /// What Start on Setup would meet. A chosen nozzle's mounting is Start's to supply.
    [[nodiscard]] ColdPullRefusal setup_refusal() const;
    /// The extruder Setup's temperatures are for.
    [[nodiscard]] std::string setup_heater() const;
    /// Starts once the chosen tool is mounted and the filament system is idle; gives up
    /// on a fault, a print, a lost printer or a timeout.
    void check_tool_wait();
    void apply(const ColdPullActions& a);
    /// The heater and fan fields of @p a, sent to @p heater and @p part_fan. Needs no
    /// flow, so a cleanup owed after the flow is gone still reaches the printer.
    void send_heater_and_fan(const std::string& heater, const std::string& part_fan,
                             const ColdPullActions& a);
    void after_event();
    void publish();
    void publish_setup();
    void watch(bool on);
    void on_temperature();
    void on_lifecycle();
    void on_connection();
    void on_sensor(int value);
    /// Ends a live pull, heater off, when its head is not the one on the carriage.
    void drop_if_unmounted();
    /// @param command_id The flow's name for this send; 0 expects no reply.
    void send_gcode(const std::string& gcode, uint32_t command_id);
    /// Tell the SIGTERM handler whether a heater is on that this runner can still turn off.
    void sync_heater_cleanup_pending();
    void settle_owed();
    /// The owed cleanup, once the printer has answered with @p target_c, its heater's
    /// live target (nullopt when it did not say).
    void finish_owed(std::optional<int> target_c);
    /// finish_owed() on what the owed heater's subject shows, when the printer cannot
    /// be asked or the answer cannot wait.
    void finish_owed_from_subject();
    /// @p temps inside the range @p heater accepts.
    [[nodiscard]] ColdPullTemps clamp_for(ColdPullTemps temps, const std::string& heater) const;
    /// The pinned heater's reading and target, in degrees; 0 when it is gone.
    [[nodiscard]] int heater_temp_c() const;
    [[nodiscard]] int heater_target_c() const;
    void cancel_tick_timer();
    [[nodiscard]] bool printer_ready() const;
    [[nodiscard]] TimePoint now() const;

    PrinterState& state_;
    Clock clock_;
    std::optional<ColdPullFlow> flow_;
    int flow_head_ = -1; ///< the physical head the running pull started on
    std::optional<Owed> owed_;
    bool owed_query_in_flight_ = false;
    CleanupHold heater_hold_;
    /// Counts flows and owed queries, so a reply that lands late is matched to what
    /// sent it and ignored once that is gone.
    uint32_t flow_gen_ = 0;
    uint32_t owed_gen_ = 0;
    ColdPullMaterial material_ = ColdPullMaterial::Pla;
    ColdPullTemps setup_temps_{};
    int last_sensor_ = -1;

    std::optional<ToolWait> wait_;
    /// Expires with the wait, taking the confirmation's buttons and late replies with it.
    AsyncLifetimeGuard wait_lifetime_;
    WidgetRef confirm_dialog_;
    std::array<ObserverGuard, 5> wait_observers_;
    lv_timer_t* wait_timer_ = nullptr;
    ObserverGuard target_tool_observer_;

    DisplayAwakeToken awake_;
    ObserverGuard temp_observer_;
    ObserverGuard target_observer_;
    ObserverGuard lifecycle_observer_;
    ObserverGuard connection_observer_;
    ObserverGuard klippy_observer_;
    ObserverGuard sensor_observer_;
    ObserverGuard tool_observer_;
    lv_timer_t* tick_timer_ = nullptr;
    AsyncLifetimeGuard lifetime_;

    SubjectManager subjects_;
    bool subjects_initialized_ = false;
    helix::Subject stage_{};
    helix::Subject feed_stage_{};
    helix::Subject pass_{};
    helix::Subject end_reason_{};
    helix::Subject has_fan_{};
    helix::Subject can_home_park_{};
    helix::Subject busy_{};
    helix::Subject toolhead_loaded_{};
    helix::Subject feed_mode_{};
    helix::Subject lane_needs_reseat_{};
    helix::Subject material_subject_{};
    helix::Subject hold_pressure_{};
    helix::Subject refusal_{};
    helix::Subject nozzle_choice_{};
    helix::Subject changing_tool_{};
    helix::Subject progress_{};
    helix::Subject soak_text_{};
    char soak_text_buf_[16] = {};
    helix::Subject pull_text_{};
    char pull_text_buf_[16] = {};
    helix::Subject temp_text_{};
    char temp_text_buf_[32] = {};
    helix::Subject pass_text_{};
    char pass_text_buf_[32] = {};
    int ring_from_c_ = 0; ///< Where the ring's stage started, for its fill
};

/// The app's ColdPullRunner, or nullptr before it exists.
[[nodiscard]] ColdPullRunner* get_cold_pull_runner();

/// Opens the cold pull overlay. Registered as guided device flow "cold_pull" so
/// generic code (a clog alert's recovery action) opens it by id.
void open_cold_pull_overlay();

/// Registers the "cold_pull" guided device flow.
void register_cold_pull_flow();

} // namespace helix::ui
