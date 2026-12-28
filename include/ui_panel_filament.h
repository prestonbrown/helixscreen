// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_ams_edit_overlay.h"
#include "ui_filament_catalog_picker.h"
#include "ui_panel_base.h"
#include "ui_side_band.h"
#include "ui_widget_ref.h"

#include "active_material_provider.h"
#include "async_lifetime_guard.h"
#include "config.h"
#include "core/observer_guard.h"
#include "core/operation_timeout_guard.h"
#include "core/subject.h"
#include "core/timer_guard.h"
#include "filament_motion.h"
#include "filament_op_dispatch.h"
#include "filament_op_execute.h"
#include "filament_op_heater.h"
#include "heater_type.h"
#include "macro_param_overlay.h"
#include "moonraker_types.h"
#include "standard_macros.h"
#include "subject_managed_panel.h"
#include "target_tool.h"
#include "target_tool_selection.h"
#include "ui/temperature_observer_bundle.h"

#include <array>
#include <map>
#include <optional>
#include <string>

// Forward declarations
class TemperatureService;

namespace helix::filament_presets {
// Pure validation for a preset reassignment: slot in [0,4), non-empty name, known material.
bool validate_reassignment(int slot, const std::string& material);

/**
 * @brief Persist a preset reassignment, but only if validate_reassignment() accepts it.
 *
 * The guard-then-persist chain, named. FilamentPanel::reassign_preset() is this
 * plus the UI refresh that follows a successful write; keeping the ORDER here
 * rather than at the call site is what stops a caller from persisting first and
 * validating after — the failure the guard exists for is a bad material reaching
 * MaterialSettingsManager, not a bad return value.
 *
 * @return true when the preset was written, false when validation rejected it
 *         and MaterialSettingsManager was left untouched.
 */
bool reassign_preset_if_valid(int slot, const std::string& material);

/**
 * @brief Restore all four preset slots to the default PLA/PETG/ABS/TPU materials.
 *
 * The persistence half of FilamentPanel::reset_presets_to_defaults(); the panel
 * adds the subject/temperature/highlight refresh on top of it.
 */
void reset_to_defaults();
} // namespace helix::filament_presets

namespace helix::ui {
struct FilamentPanelTestAccess; // test-only friend (tests/test_helpers/)

/**
 * @brief What FilamentPanel does with a FilamentOpPlan, minus the dispatch itself.
 *
 * plan_load() / plan_unload() answer WHICH tier an op takes. This answers what
 * the panel does with that answer: which backend entry point and argument, which
 * toast the user sees, whether they are sent to the AMS slot picker, whether the
 * manual-pull watch is armed. Every field is a pure function of the plan, so the
 * whole post-plan branching is answerable in a binary with no panel, no display
 * and no printer -- and execute_load() / execute_unload() read the same struct,
 * so the copy the user reads cannot fork from the copy anything else believes.
 */
struct FilamentPanelOutcome {
    FilamentTier tier = FilamentTier::Refused;
    AmsCall call = AmsCall::None;
    int arg = -1;

    /// The BACKEND-op arm ran: begin_operation_guard() + backend_op_active_ +
    /// op_started(). Tier 1 only. The macro tier arms its guard inside
    /// run_filament_macro(), after any param panel is answered, and the
    /// raw-gcode tier arms operation_guard_ but never backend_op_active_ (which
    /// is what gates ams_action_observer_ to backend ops) -- so neither is the
    /// arm this describes. False on every refusal: a refused op must leave the
    /// buttons live, which is the whole fix for bundle 9KRXZ62P.
    bool guard_armed = false;

    /// Send the user to the AMS panel to pick a slot. FilamentRefusal::SelectSlot
    /// only -- BypassLoaded needs a hand at the toolhead rather than a
    /// different lane.
    bool navigate_to_ams = false;

    /// arm_manual_pull_prompt() runs before dispatch -- nothing reels this spool
    /// back down a lane. Unload only, and never on a refusal (nothing would ever
    /// complete to disarm it).
    bool arm_manual_pull = false;

    /// The already-translated copy handed to NOTIFY_*; empty when this arm raises
    /// no toast. Severity stays at the call site: the load refusals are INFO, the
    /// unload refusal is a WARNING.
    std::string toast;

    /// FilamentRefusal::BackendRefused only: the backend's error, shown through
    /// notify_ams_warning() like every other surface's, in place of @c toast.
    helix::AmsError backend_refusal{};
};

/// FilamentPanel::execute_load() from the plan onward, minus the dispatch.
[[nodiscard]] FilamentPanelOutcome panel_load_outcome(const FilamentOpPlan& plan);

/// FilamentPanel::execute_unload() from the plan onward, minus the dispatch.
///
/// @param backend_present An AmsBackend exists -- the manual-pull question, not
///                        a tier question (plan_unload already asked that one).
/// @param target_slot     The slot the unload acts on: selected_op_slot().
[[nodiscard]] FilamentPanelOutcome panel_unload_outcome(const FilamentOpPlan& plan,
                                                        bool backend_present, int target_slot);
} // namespace helix::ui

/**
 * @file ui_panel_filament.h
 * @brief Filament panel - Filament loading/unloading operations with safety checks
 *
 * Provides temperature-controlled filament operations:
 * - Material presets (PLA 210°C, PETG 240°C, ABS 250°C, Custom)
 * - Load/Unload/Purge operations with safety checks
 * - Temperature monitoring with visual feedback
 * - Safety warning when nozzle is too cold (< 170°C)
 *
 * ## Reactive Subjects:
 * - `filament_temp_display` - Temperature string (e.g., "210 / 240°C")
 * - `filament_status` - Status message (e.g., "✓ Ready to load")
 * - `filament_material_selected` - Selected material ID (-1=none, 0-3)
 * - `filament_extrusion_allowed` - Boolean: 1=hot enough, 0=too cold
 * - `filament_safety_warning_visible` - Boolean: 1=too cold to purge, extrude or retract
 * - `filament_change_needs_heat` - Boolean: 1=too cold to load or unload, and neither
 *   heats the nozzle itself
 * - `filament_warning_temps` - Warning card temp text
 *
 * ## Key Features:
 * - Temperature-driven safety logic (not a state machine)
 * - Imperative button enable/disable for performance
 * - Keypad integration for custom temperature input
 * - Visual preset selection feedback (LV_STATE_CHECKED)
 *
 * ## State management
 * Hybrid reactive/imperative.
 * Temperature updates are pushed externally via set_temp(), not observed.
 *
 * @see PanelBase for base class documentation
 * @see UITemperatureUtils for safety validation functions
 */

class FilamentPanel : public PanelBase {
    friend struct helix::ui::FilamentPanelTestAccess;

  public:
    /// How long a filament operation may run before the panel gives up on it
    /// (a purge or extrude at a slow feedrate). Backend operations get
    /// IMoonrakerAPI::kAmsOperationTimeoutMs instead.
    static constexpr uint32_t kOperationTimeoutMs = 120000;

    /**
     * @brief Construct FilamentPanel with injected dependencies
     *
     * @param printer_state Reference to helix::PrinterState
     * @param api Pointer to IMoonrakerAPI (for future temp commands)
     */
    FilamentPanel(helix::PrinterState& printer_state, helix::IMoonrakerAPI* api);

    ~FilamentPanel() override;

    //
    // PanelBase Implementation
    //

    /**
     * @brief Initialize filament subjects for XML binding
     *
     * Registers: filament_temp_display, filament_status, filament_material_selected,
     *            filament_extrusion_allowed, filament_safety_warning_visible,
     *            filament_change_needs_heat, filament_warning_temps
     */
    void init_subjects() override;

    /**
     * @brief Deinitialize all subjects for clean shutdown
     *
     * Called by StaticPanelRegistry during application teardown.
     * Must be called BEFORE lv_deinit() to avoid dangling observer references.
     */
    void deinit_subjects();

    void on_activate() override;

    /// The Load, Unload or Purge button's own path (@p slot names which), for the
    /// panel itself (no @p host) or for another screen that asks: @p host is that
    /// screen, and @p still_allowed is asked before the macro is sent.
    void run_for_host(StandardMacroSlot slot, lv_obj_t* host, std::function<bool()> still_allowed);

    /// On ultrawide the AMS panel can fill the side band beside the content.
    [[nodiscard]] bool uses_full_content_width() const override {
        return side_band_.uses_full_width();
    }

    /// The ultrawide side band hosting the AMS panel.
    helix::ui::SideBand& side_band() {
        return side_band_;
    }

    /**
     * @brief Fail the visibly-running filament operation because Klipper does not
     *        know @p command.
     *
     * A user macro that references an undefined command (a `STATUS_*` LED macro is
     * the common case) aborts mid-body, but Moonraker still returns `ok` for the
     * script — so the op's success callback fires and the button shows a green
     * checkmark for a macro that did nothing. Called from GcodeNarrationRouter,
     * which is the only component that sees the `// Unknown command:"X"` response.
     *
     * No-op when no operation is showing its spinner. A name that is template
     * residue (helix::is_template_residue) warns instead and leaves the op
     * running, because Klipper carried on with the macro. Main thread only.
     *
     * @param command The command name Klipper reported as unknown; it is the
     *                actionable part of the message, so it reaches the toast.
     */
    void fail_op_on_unknown_command(const std::string& command);

    /**
     * @brief Setup button handlers and initial visual state
     *
     * - Wires preset buttons (PLA, PETG, ABS, Custom)
     * - Wires action buttons (Load, Unload, Purge)
     * - Configures safety warning visibility
     * - Initializes temperature display
     *
     * @param panel Root panel object from lv_xml_create()
     * @param parent_screen Parent screen for navigation
     */
    void setup(lv_obj_t* panel, lv_obj_t* parent_screen) override;

    /**
     * @brief (Re)bind this panel instance to its current widget tree.
     *
     * filament_panel.xml branches on <if cond="ui_is_portrait eq 1">, which is
     * reactive: an orientation flip tears the active branch down and rebuilds
     * the other in place. setup() runs only when a whole new tree is created,
     * so this method holds everything that touches widgets — pointer finds,
     * canvas/chart creation, imperative state pushes — and runs both from
     * setup() and from the ui_is_portrait observer registered in
     * setup_orientation_rewire_observer(). The creation steps are idempotent
     * on their container, so the observer's immediate registration fire (which
     * rebinds the tree setup() just bound) creates nothing twice.
     */
    void bind_widgets();

    /// Owns the ui_is_portrait observer that calls bind_widgets() after the
    /// XML <if> rebuild. Registration order is load-bearing — see the .cpp.
    void setup_orientation_rewire_observer();

    /// Owns the ui_breakpoint observer that calls bind_widgets() after the
    /// Material and Operations cards' <if> rebuilds. Re-registered after every
    /// orientation flip, which re-creates those <if>s; see the .cpp.
    void observe_breakpoint_rebuilds();

    /// Creates the mini combined graph and the open-overlay click wiring in
    /// the current tree's temp_graph_container. Idempotent per container.
    void setup_temp_graph();

    /// Portrait only: shows the temperature graph when the column's remainder
    /// is at least kPortraitGraphMinHeight tall; otherwise the card stays in
    /// the flex flow as an invisible spacer so the column's slack lands
    /// between the material grid and the Operations divider, keeping the
    /// multi-filament strip pinned to the bottom (with several heads, which
    /// have no strip, the XML takes the card out of the column). Runs on the column's
    /// LV_EVENT_LAYOUT_CHANGED; the remainder is measured without the graph,
    /// so re-styling the card cannot change the answer.
    void fit_portrait_graph(lv_obj_t* column);
    static void on_portrait_column_layout(lv_event_t* e);
    void setup_portrait_graph_fit();
    /// Applies or lifts the spacer state: container hidden, card background
    /// and clickability removed, and the strip's graph button shown in the
    /// graph's place.
    void set_portrait_graph_spacer(bool spacer);
    static constexpr int32_t kPortraitGraphMinHeight = 70;

    /// Opens the full temperature graph overlay. The graph card's click
    /// handler and the strip's btn_temp_graph share this one entry point.
    void open_temp_graph_overlay();

    const char* get_name() const override {
        return "Filament Panel";
    }

    /// Publishes filament_on_page, which filament_panel.xml binds to tighten its
    /// spacing on a home full page.
    void on_lent_to_page(bool on_page) override;
    const char* get_xml_component_name() const override {
        return "filament_panel";
    }

    //
    // Public API
    //

    /**
     * @brief Update temperature display and safety state
     *
     * Called externally when temperature updates arrive from printer.
     * Updates subjects and triggers safety state re-evaluation.
     *
     * @param current Current nozzle temperature in °C
     * @param target Target nozzle temperature in °C
     */
    void set_temp(int current, int target);

    /**
     * @brief Get current temperature values
     *
     * @param[out] current Pointer to receive current temp (may be nullptr)
     * @param[out] target Pointer to receive target temp (may be nullptr)
     */
    void get_temp(int* current, int* target) const;

    /**
     * @brief Select a material preset
     *
     * Sets target temperature and updates visual state.
     *
     * @param material_id 0=PLA(210°C), 1=PETG(240°C), 2=ABS(250°C), 3=Custom
     */
    void set_material(int material_id);

    /**
     * @brief Get currently selected material
     * @return Material ID (-1=none, 0=PLA, 1=PETG, 2=ABS, 3=Custom)
     */
    int get_material() const {
        return selected_material_;
    }

    /**
     * @brief Check if extrusion operations are safe
     *
     * @return true if nozzle is at or above kMinExtrusionTemp (170°C)
     */
    bool is_extrusion_allowed() const;

    /**
     * @brief Take the nozzle limits from the printer's safety limits
     *
     * The nozzle range runs from the lowest heater min_temp to the hotend's own
     * max_temp (temperature::nozzle_max_temp_c()), and the extrusion minimum is
     * temperature::extrusion_floor_c().
     */
    void set_limits(const SafetyLimits& limits);

    /**
     * @brief Set TemperatureService for combined temperature graph
     *
     * @param tcp Pointer to TemperatureService (for mini combined graph)
     */
    void set_temp_control_panel(TemperatureService* tcp) {
        temp_control_panel_ = tcp;
    }

    /**
     * @brief Reassign the material a preset slot represents
     * @param slot Preset slot index (0=PLA-position, 1=PETG-position, 2=ABS-position,
     * 3=TPU-position)
     * @param material Material name (must exist in the filament database)
     */
    void reassign_preset(int slot, const std::string& material);

    /**
     * @brief Restore all 4 preset slots to the default PLA/PETG/ABS/TPU materials
     */
    void reset_presets_to_defaults();

    /**
     * @brief Handle a long-press on a preset button: opens the material picker
     * @param slot Preset slot index that was long-pressed
     * @return true when the picker opened, so the hold ends its press
     */
    bool handle_preset_longpress(int slot);

    /// Opens the preset slot's material in Material Temperatures, on @p screen,
    /// from the macro row the hold's picker offers.
    void open_preset_macro(lv_obj_t* screen, int slot);

    /// Opens the keypad that sets length button @p index's length.
    /// @return true when the keypad opened, so the hold ends its press
    bool handle_extrude_length_longpress(int index);

  private:
    //
    // Subjects (owned by this panel)
    //

    SubjectManager subjects_;
    helix::Subject temp_display_subject_{};
    helix::Subject status_subject_{};
    helix::Subject material_selected_subject_{};
    helix::Subject extrusion_allowed_subject_{};
    helix::Subject safety_warning_visible_subject_{};
    helix::Subject change_needs_heat_subject_{};
    helix::Subject manual_heat_text_subject_{}; ///< "Heat to X°C to purge or extrude"
    helix::Subject warning_temps_subject_{};
    helix::Subject
        safety_warning_text_subject_{}; ///< "Heat to at least X°C to load/unload" with dynamic temp
    helix::Subject material_nozzle_temp_subject_{};
    helix::Subject material_bed_temp_subject_{};

    ObserverGuard active_tool_observer_;
    ObserverGuard language_observer_;
    ObserverGuard temp_unit_observer_; ///< re-formats temperature text on a °C/°F switch

    // The closed dropdown's own text is owned by sync_tool_dropdown_text().
    helix::Subject target_tool_action_subject_{};
    helix::ui::ToolArrivalWait tool_arrival_;
    /// A tool change this panel asked for has not been accepted, refused or
    /// failed yet; tool_arrival_ covers the wait after acceptance.
    bool pickup_requested_ = false;
    /// A step waits on that requested pickup and runs once the tool arrives.
    bool pickup_step_pending_ = false;

    // Clean beside Load/Unload/Purge: 1 while the CleanNozzle macro slot
    // resolves to something this printer runs, re-read whenever StandardMacros
    // re-resolves its slots.
    helix::Subject clean_nozzle_shown_subject_{};
    ObserverGuard macros_version_observer_;
    helix::ui::WidgetRef clean_nozzle_confirmation_;

    // Operation state
    OperationTimeoutGuard operation_guard_;

    // LIVE load-state gating for Load/Unload/Purge. For the SELECTED
    // tool: Load disabled when that tool is already loaded; Unload + Purge
    // disabled when it is NOT loaded. Re-evaluated on tool-selector change and
    // when live AMS state changes (observers below).
    helix::Subject load_disabled_subject_{};   ///< 1 = Load button disabled
    helix::Subject unload_disabled_subject_{}; ///< 1 = Unload/Purge buttons disabled
    ObserverGuard ams_loaded_observer_;        ///< Re-eval gating on live load change
    ObserverGuard ams_current_slot_observer_;  ///< Re-eval gating on active-slot change
    ObserverGuard ams_slots_observer_;         ///< Re-eval gating on slot presence or material
    ObserverGuard print_active_observer_;      ///< Re-eval gating on print start/pause/end
    void update_filament_op_buttons(); ///< Recompute Load/Unload/Purge gating from live state

    // Single source of truth for which global AMS slot the Load/Unload/gating
    // operate on: the dropdown-selected tool resolved through resolve_op_button_slot.
    // Returns -1 when there is no AMS backend or no resolvable slot.
    int selected_op_slot() const;

    /// The tool the panel aims at (TargetToolSelection over ToolState's tools).
    [[nodiscard]] int target_tool() const;
    /// The target tool's Klipper extruder ("extruder" when it names none).
    [[nodiscard]] std::string target_extruder_name() const;
    /// Point the nozzle current/target observers at the target tool's extruder.
    void repoint_nozzle_observers();
    /// Bring the selector, nozzle label, temperature card and op gating to the
    /// target tool after it moved.
    void sync_target_tool_ui();
    /// The Pick up / Park button beside the tool selector.
    void handle_target_tool_action();
    /// Drops a pickup's waiting step when the panel leaves the screen.
    void on_deactivating(DeactivateReason reason) override;
    void on_fault_raised() override;
    /// Deactivating withdraws a step waiting on a tool pickup; otherwise the
    /// hosted guest decides.
    [[nodiscard]] bool rebuild_safe() const override {
        return !tool_arrival_.armed() && !pickup_step_pending_ && side_band_.rebuild_safe();
    }
    helix::ui::SideBand side_band_{helix::ui::SideBandContent::Ams,
                                   helix::ui::make_ams_side_band_guest(), "filament_side_band",
                                   "ams_in_side_band"};
    /// Whether the target is the tool on the carriage (by tool index).
    [[nodiscard]] bool target_is_mounted() const;
    /// Whether the target is a different head from the one on the carriage.
    [[nodiscard]] bool target_needs_pickup() const;
    /// Whether @p plan must wait for the target to be mounted: it names no
    /// tool and the target is not on the carriage.
    [[nodiscard]] bool op_needs_pickup(const helix::ui::FilamentOpPlan& plan) const;
    /// Withdraw a step waiting on a pickup, with a toast, when one is armed.
    void drop_pending_pickup(const char* why);
    /// Withdraw the step waiting on a pickup, sent or not; false when none waits.
    bool withdraw_pickup_step();
    /// The requested pickup was declined or failed: nothing waits on it.
    void forget_pickup_request();
    /// The preset's nozzle (target tool), bed and chamber targets.
    void send_preset_targets();
    /// Pick the target up, then run @p then once ToolState reports it mounted.
    /// A declined, failed or timed-out change runs nothing, and a call while an
    /// earlier pickup is still on its way is ignored.
    void with_target_mounted(std::function<void()> then);
    /// Publish what the Pick up / Park button offers for the current target.
    void update_target_tool_action();

    // Cooldown button visibility (1 when nozzle target > 0, 0 otherwise)
    helix::Subject nozzle_heating_subject_{};

    // Portrait spacer state (1 = the graph card is an invisible spacer and the
    // strip button stands in for it). C++ decides via fit_portrait_graph();
    // the XML bindings on the card, its container and btn_temp_graph draw it.
    helix::Subject graph_spacer_subject_{};
    /// 1 while the tree is lent to a home full page (on_lent_to_page()).
    helix::Subject on_page_subject_{};

    // Extrude length button active subjects (boolean: 0=inactive, 1=active)
    // Using separate subjects because bind_style doesn't work with multiple ref_values
    helix::Subject extrude_length_index_subject_{}; ///< which length button is chosen

    // Per-op button feedback state (int: 0=idle, 1=busy/spinner, 2=done/check).
    // Drives ui_button bind_op_state so the triggering button shows on-button
    // progress instead of stacked start/complete toasts. Only one is non-zero at
    // a time. A pending revert timer resets the active op back to idle after the
    // brief "done" checkmark.
    enum class FilamentOp { Load, Unload, Purge, Extrude, Retract };
    helix::Subject op_load_state_subject_{};
    helix::Subject op_unload_state_subject_{};
    helix::Subject op_purge_state_subject_{};
    helix::Subject op_extrude_state_subject_{};
    helix::Subject op_retract_state_subject_{};
    lv_timer_t* op_revert_timer_ = nullptr; ///< shared one-shot timer (min-spinner delay / revert)
    FilamentOp op_revert_target_ = FilamentOp::Load; ///< which op the timer resets
    std::optional<FilamentOp> op_in_flight_; ///< op driven by run_filament_macro (one at a time)
    /// Op currently showing the spinner. Set by op_started() — the one funnel every
    /// path uses — so the timeout handler can clear the right button no matter which
    /// of the guard's callsites armed it. op_in_flight_ is not enough: the gcode and
    /// inline-macro paths never set it.
    std::optional<FilamentOp> op_showing_busy_;
    /// Op torn down out-of-band while its RPC was still outstanding. Klipper aborts
    /// a macro at an unknown command but Moonraker still answers `ok`, so the
    /// success callback arrives anyway; this swallows exactly one such callback so
    /// the checkmark cannot contradict the error toast. See
    /// fail_op_on_unknown_command().
    std::optional<FilamentOp> op_aborted_;
    uint32_t op_busy_started_tick_ = 0; ///< lv_tick when busy began (min-spinner floor)

    /// The manual move running (helix::FilamentMotion), published as
    /// "filament_manual_motion" for the motion glyph and the AMS path canvas.
    helix::Subject manual_motion_subject_{};
    /// One-shot timer for the move's own duration (Klipper answers a G1 once
    /// queued). The guard neuters it on reset and on destruction.
    helix::ui::LvglTimerGuard motion_timer_;
    bool motion_rpc_pending_ = false; ///< the move's G1 has not answered yet

    /// Show @p motion for the move about to be sent, timed by its length and speed.
    void begin_manual_motion(helix::FilamentMotion motion, int speed_mm_s);
    /// The move's G1 answered: the motion ends now if its duration already ran out.
    void manual_motion_answered();
    /// End the motion display immediately (failure, timeout, teardown).
    void end_manual_motion();
    bool backend_op_active_ = false; ///< true while an AMS-backend op awaits ams_action IDLE
    /// This load takes the macro tier on an unhomed toolhead, so execute_load()
    /// homes right before the macro is sent, after any preheat. Consumed there.
    bool home_before_load_macro_ = false;
    lv_obj_t* op_host_ = nullptr;
    std::function<bool()> op_still_allowed_;

    lv_subject_t* op_state_subject(FilamentOp op);
    void set_op_state(FilamentOp op, int state); ///< main-thread: set state subject
    void op_started(FilamentOp op);              ///< main-thread: → busy (state 1)
    void op_succeeded(FilamentOp op);            ///< main-thread: → done (after min floor)
    void op_failed(FilamentOp op);               ///< main-thread: → idle (state 0)
    void enter_op_done_state(FilamentOp op);     ///< main-thread: → done + arm revert timer
    void schedule_op_timer(uint32_t delay_ms, lv_timer_cb_t cb); ///< (re)arm shared op timer
    void cancel_op_revert_timer();
    /// Arm operation_guard_ with the shared timeout handler.
    void begin_operation_guard(uint32_t timeout_ms = kOperationTimeoutMs);
    /// Whether the purge started before its preamble is still the op on screen.
    [[nodiscard]] bool purge_still_running() const;
    void handle_operation_timeout(); ///< main-thread: toast + tear down the stalled op

    // Extrude length state
    int extrude_length_index_ = 1; ///< length button chosen; its length is a setting

    // Preset slot identity and the name/temps label subjects now live in
    // helix::presets (include/preset_materials.h), globally scoped and
    // slot-indexed: the nozzle/bed/chamber temp panels are a different XML scope
    // and cannot bind panel-scoped subjects.

    // Offline branded-filament catalog picker shown on preset long-press.
    helix::ui::FilamentCatalogPickerOverlay catalog_picker_;

    // Subject storage buffers
    char temp_display_buf_[32];
    char status_buf_[64];
    char warning_temps_buf_[64];
    char safety_warning_text_buf_[128]; ///< "Heat to at least X°C for filament operations"
    char manual_heat_text_buf_[128] = {};
    char material_nozzle_buf_[16];
    char material_bed_buf_[16];

    //
    // Instance State
    //

    int nozzle_current_ = 25;
    int nozzle_target_ = 0;
    int bed_current_ = 25;
    int bed_target_ = 0;
    int chamber_current_ = 25; ///< Chamber current temperature (degrees, observer converts)
    int chamber_target_ = 0;   ///< Chamber target temperature (decidegrees, matches PrinterState)
    int prev_nozzle_target_ = -1; ///< Previous target for change detection in update_all_temps
    int prev_bed_target_ = -1;    ///< Previous target for change detection in update_all_temps
    int selected_material_ = -1;  // -1=none, 0=PLA, 1=PETG, 2=ABS, 3=TPU
    int nozzle_min_temp_ = 0;
    int nozzle_max_temp_ = 500;
    int bed_max_temp_ = 150;
    int chamber_max_temp_ = 150;
    int min_extrude_temp_ = 170; ///< Klipper's min_extrude_temp (default 170°C)
    SafetyLimits limits_;        ///< As set_limits() last received them, for per-extruder lookups

    /// The lane the user named for this unload; consumed by execute_unload().
    std::optional<int> chosen_unload_lane_;

    // Filament macros now resolved via StandardMacros singleton (load, unload, purge)

    // Child widgets (for imperative state management)
    // Action buttons (btn_load_, btn_unload_, btn_purge_) - disabled state managed by XML bindings
    lv_obj_t* safety_warning_ = nullptr;
    lv_obj_t* status_icon_ = nullptr;

    // The preset buttons and the spool's own (shown when the active material
    // matches no preset) live in <if>s that rebuild them, so they are found
    // in the live tree on every use, never kept.
    [[nodiscard]] lv_obj_t* preset_button(int slot) const;
    [[nodiscard]] lv_obj_t* spool_preset_button() const;
    /// The material the spool preset was tapped for while it shows; empty
    /// when it is not the selection. Rebuilt buttons get their highlight from it.
    std::string spool_preset_chosen_;
    void apply_spool_preset_checked();
    std::optional<helix::ActiveMaterial> cached_active_material_;
    // 1 while the spool's material is novel enough to earn its own preset
    // button; the button's two lines bind the name and the temperatures.
    helix::Subject spool_preset_shown_subject_{};
    helix::Subject spool_preset_name_subject_{};
    char spool_preset_name_buf_[64] = {};
    helix::Subject spool_preset_temps_subject_{};
    char spool_preset_temps_buf_[32] = {};
    helix::Subject spool_preset_nozzle_temp_subject_{};
    char spool_preset_nozzle_temp_buf_[16] = {};
    // 1 while the spool's material names a macro: the mark on its preset.
    helix::Subject spool_preset_has_macro_subject_{};
    // 1 while the spool preset's name fits beside its macro mark, as the button is laid out.
    helix::Subject spool_preset_mark_beside_name_subject_{};
    // Warning dialogs for filament sensor integration
    helix::ui::WidgetRef load_warning_dialog_;
    helix::ui::WidgetRef unload_warning_dialog_;

    // Temperature graph (managed by TemperatureService)
    TemperatureService* temp_control_panel_ = nullptr;

    // Graph button on the multi-filament strip; portrait-only stand-in for a
    // graph too short to draw. Lives in filament_spool_card.xml.
    helix::ui::WidgetRef btn_temp_graph_;

    // Temperature graph (for dynamic sizing when bottom card changes)
    lv_obj_t* temp_graph_card_ = nullptr;
    // The container the mini graph was last built into. bind_widgets() runs
    // on every orientation flip; comparing containers keeps the chart, and
    // the open-overlay click handler, created once per widget tree.
    helix::ui::WidgetRef temp_graph_container_wired_;
    // The portrait column fit_portrait_graph() is attached to; same rebind guard.
    helix::ui::WidgetRef portrait_column_wired_;
    // Whether the portrait graph card currently carries the spacer state.
    // Every fresh tree starts with the graph shown, so bind_widgets() resets
    // it alongside re-finding the card.
    bool portrait_graph_spacer_ = false;

    // Spool card widgets — serves both Multi-Filament (AMS/multi-tool) and
    // External Spool presentations; C++ swaps the visible rows.
    lv_obj_t* spool_card_ = nullptr;
    /// Extrude/retract speed presets beside the length choice. It edits
    /// SettingsManager's extrude_speed, the value Machine Limits also sets.
    helix::ui::WidgetRef extrude_speed_dropdown_;
    ObserverGuard extrude_speed_observer_;
    /// Re-finds extrude_speed_dropdown_ when the heads count moves it.
    ObserverGuard speed_dropdown_rewire_observer_;
    void bind_extrude_speed_dropdown();
    void observe_speed_dropdown_moves();
    /// A preset's macro mark takes room without resizing any widget, and a
    /// temperature line already hidden resizes for nothing: so each of a
    /// preset's data subjects re-measures its own button. Per preset: has-macro,
    /// name, temperatures, nozzle.
    ObserverGuard preset_fit_observers_[4][4]{};
    ObserverGuard spool_fit_observers_[4]{};
    void observe_preset_data();
    // 1 with no AMS and one head: the card shows the external spool row in
    // place of the AMS row, centered, without its header.
    helix::Subject external_spool_mode_subject_{};
    ObserverGuard tools_version_observer_;
    ObserverGuard klippy_observer_;
    // The shared target tool (TargetTool), and its nozzle's reading.
    ObserverGuard target_tool_observer_;
    ObserverGuard target_nozzle_temp_observer_;
    ObserverGuard target_nozzle_target_observer_;

    void update_multi_filament_card_visibility();
    void apply_left_column_sizing(bool external_spool_mode);

    // External spool display (no-AMS mode)
    lv_obj_t* external_spool_container_ = nullptr;
    lv_obj_t* external_spool_canvas_ = nullptr;
    // The container the spool canvas was last created in; same rebind guard
    // as temp_graph_container_wired_.
    helix::ui::WidgetRef external_spool_container_wired_;
    // 1 while a spool is assigned; with none the row shows its own
    // translated "No spool assigned" / "Tap to assign" lines instead.
    helix::Subject external_spool_assigned_subject_{};
    helix::Subject external_spool_material_subject_{};
    char external_spool_material_buf_[96] = {};
    helix::Subject external_spool_detail_subject_{};
    char external_spool_detail_buf_[64] = {};
    ObserverGuard external_spool_observer_;
    helix::Subject card_title_subject_{};
    char card_title_buf_[32] = {};

    void setup_external_spool_display();
    void update_external_spool_from_state();
    void show_external_spool_edit_modal();

    // Temperature observer bundle (nozzle + bed current/target)
    helix::ui::TemperatureObserverBundle<FilamentPanel> temp_observers_;
    ObserverGuard ams_type_observer_;       ///< Adjusts temp card size when AMS hidden
    ObserverGuard chamber_temp_observer_;   ///< Chamber temperature observer
    ObserverGuard chamber_target_observer_; ///< Chamber target temperature observer
    ObserverGuard ams_action_observer_; ///< Ends operation guard when AMS action returns to idle
    ObserverGuard
        orientation_observer_; ///< Rebinds widgets after the portrait/landscape <if> rebuild
    ObserverGuard breakpoint_observer_; ///< Rebinds widgets after the ui_breakpoint <if> rebuilds

    //
    // Private Helpers
    //

    void update_temp_display();

    /// Which arm of update_status() last produced the status line.
    ///
    /// Two of the arms render a constant string. Re-running them costs a
    /// lv_translation_get(), which is a linear scan of the whole translation
    /// table, plus two imperative icon writes — and update_status() is driven by
    /// the chamber temperature observer, so it fires several times a second for
    /// as long as the app is running, panel on screen or not. Remembering the
    /// arm lets those two return immediately. The interpolating arms still run
    /// every time: their text carries live temperatures.
    enum class StatusBranch : uint8_t {
        None, ///< Nothing rendered yet, or the widget tree was rebuilt.
        Ready,
        NozzleHeating,
        ChamberHeating,
        ChamberAtTarget,
        Cold,
    };
    StatusBranch last_status_branch_ = StatusBranch::None;

    void update_status();
    void update_status_icon(const char* icon_name, const char* color_token);
    void update_warning_text();
    void update_safety_warning_text();
    void update_safety_state();
    void update_preset_buttons_visual();
    // Label/temps refresh moved to helix::presets::refresh_subjects().
    void check_and_auto_select_preset(); ///< Auto-select preset if targets match
    /// Apply a branded product picked from the catalog picker to a preset slot:
    /// updates the plain type (reassign_preset), attaches the exact branded product
    /// (set_preset_filament), then refreshes labels/temps/highlight to reflect it.
    void apply_preset_pick(int slot, const helix::printer::EffectiveFilament& ef);
    void update_all_temps();   ///< Unified handler for temp observer bundle
    void defer_temps_update(); ///< Queues update_all_temps() behind the cached values
    /// A tap on any op button while this panel's own preheat waits withdraws it.
    /// True when one did; a preheat another surface asked for is left to the
    /// heater, which the tap's own request replaces.
    bool cancel_pending_preheat();
    /// The panel's material preset, offered to FilamentOpHeater as the material
    /// to heat for when neither the lane nor the external spool names one.
    std::optional<helix::ui::PreheatTarget> preset_preheat_material() const;
    /// Heat for @p op as FilamentOpHeater decides, then run @p execute.
    void run_after_preheat(helix::ui::FilamentHeatOp op, void (FilamentPanel::*execute)());
    /// The heater's ticket for the extrude / retract / purge in flight, so its
    /// success cools down what the heater heated for it. 0 for none.
    helix::ui::FilamentOpTicket op_heat_ticket_ = 0;
    /// That op succeeded: hand its ticket back to the heater.
    void heat_op_succeeded();
    /// That op failed: the heater forgets its ticket and leaves the nozzle hot.
    void heat_op_failed();
    /// Nozzle-temperature parameter values for @p op's macro, from the live target of
    /// the extruder the op heats and the material it heats for
    /// (helix::ui::preheat_material_for_op(), the panel's preset as the fallback), held above that
    /// extruder's extrusion minimum and at most its max_temp (helix::ui::resolve_op_nozzle(),
    /// helix::ui::nozzle_temp_prefill()).
    std::map<std::string, std::string> macro_temp_prefill(helix::ui::FilamentMacroOp op) const;
    /// Which slot's material a given op should heat for. Load/Unload follow the
    /// dropdown selection (selected_op_slot); Extrude/Retract/Purge follow the
    /// LOADED lane, since they push what is already in the melt zone.
    int preheat_slot_for_op(helix::ui::FilamentHeatOp op) const;
    /// Whether every slot a cold-nozzle op would preheat for names a material:
    /// the selected slot (Load/Unload) and the loaded lane (Purge/Extrude/Retract).
    bool has_known_op_material() const;
    /// Load and Unload each heat the nozzle themselves (the filament system or the macro),
    /// so a cold nozzle holds back neither.
    bool filament_change_heats_itself() const;

    //
    // Instance Handlers
    //

    void handle_preset_button(int material_id);
    void handle_spool_preset_button();
    void update_spool_preset();
    /// The novel spool's "210 / 60°C", and "210°C" for a button too narrow for both.
    void publish_spool_preset_temps();
    /// Whether the novel spool's material names a macro, for the mark on its preset.
    void publish_spool_preset_has_macro();
    /// Send nozzle_target_ through TemperatureController; a refusal or failure
    /// puts the printer's real target back on screen.
    void send_nozzle_target();
    /// Show the printer's own nozzle target in place of a request it did not take.
    void show_printer_nozzle_target();
    void handle_load_button();
    /// @param chosen_lane the lane the user named as the one in the toolhead,
    ///        when the backend could not (see helix::ui::choose_unload_lane)
    void handle_unload_button(std::optional<int> chosen_lane = std::nullopt);
    void handle_extrude_button();
    void handle_purge_button();
    void handle_clean_nozzle_button();
    void sync_clean_nozzle_shown();
    void handle_retract_button();
    void handle_extrude_length_select(int index);
    /// The chosen length button's length in mm.
    [[nodiscard]] int extrude_length_mm() const;
    /// Shows the setting's current speed on the dropdown, a preset or not.
    void sync_extrude_speed_dropdown();
    void handle_cooldown();
    void update_material_temp_display();
    void update_status_icon_for_state();

    // Filament sensor warning helpers
    void show_load_warning();
    void show_unload_warning();
    /// The Load / Unload plan for the current dropdown selection, against live
    /// backend state. Computed rather than stashed: the dispatch can follow a heat
    /// cycle the firmware changes state during, so each asks fresh.
    [[nodiscard]] helix::ui::FilamentOpPlan current_load_plan() const;

    /// An unload plan and the loaded answer it was built from, which the
    /// dispatch needs as well — read together so both describe one instant.
    struct UnloadContext {
        helix::ui::FilamentOpPlan plan;
        bool target_loaded = false;
    };
    [[nodiscard]] UnloadContext current_unload_context() const;
    [[nodiscard]] helix::ui::FilamentOpPlan current_unload_plan() const;

    /**
     * @brief This panel's half of a shared dispatch.
     *
     * The guard, the on-button spinner, the heater restore and the nozzle
     * temperature its macros are offered (macro_temp_prefill()) are what make this
     * panel's dispatch look different from every other surface's; the ladder
     * underneath is the same one. @p op names which button the spinner drives.
     *
     * Every hook is safe to capture [this] in: FilamentPanel is an immortal
     * singleton [L012], which is also why the surface needs no lifetime guard.
     */
    [[nodiscard]] helix::ui::FilamentOpSurface op_surface(FilamentOp op);

    /// The load path from the toolhead-sensor check onward. Reached both
    /// directly and from the home-confirmation callback, which is why it is not
    /// inline in handle_load_button().
    void continue_load_after_checks();

    void execute_load();
    void execute_unload();
    void execute_extrude();
    void execute_retract();
    void execute_purge();
    /// Settle the Purge button and report @p error (main thread).
    void purge_failed(const MoonrakerError& error);
    void run_filament_macro(const std::string& macro_name, const std::string& op_label,
                            const helix::MacroParamResult& params);
};

// Global instance accessor (needed by main.cpp)
FilamentPanel& get_global_filament_panel();

/// Route a `// Unknown command:"X"` response to the filament panel, failing
/// whichever operation is visibly running. No-op when the panel has not been
/// created yet — deliberately does NOT construct it, because the caller is a
/// gcode-response path that must not bring a panel into existence as a side
/// effect. Main thread only. @see FilamentPanel::fail_op_on_unknown_command
void filament_panel_report_unknown_command(const std::string& command);
