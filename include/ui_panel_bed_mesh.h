// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_widget_ref.h"

#include "async_lifetime_guard.h"
#include "bed_mesh_calibration_plan.h"
#include "bed_mesh_probe_temp.h"
#include "bed_mesh_stats.h"
#include "calibration_owned_heat.h"
#include "core/observer_guard.h"
#include "core/operation_timeout_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "i_moonraker_api.h"
#include "moonraker_types.h" // For BedMeshProfile
#include "overlay_base.h"
#include "save_config_restart.h"
#include "subject_managed_panel.h"
#include "subscription_guard.h"

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace helix {
namespace ui {
struct BedMeshPanelTestAccess; // test-only friend (tests/test_helpers/)
} // namespace ui
} // namespace helix

/**
 * @brief Bed mesh visualization panel with 3D renderer
 *
 * Interactive 3D visualization of printer bed mesh height maps with touch-drag
 * rotation, color-coded height mapping, profile switching, and statistics.
 *
 * Features:
 * - Mainsail-style two-card layout (Current Mesh stats + Profiles list)
 * - Profile management: load, rename, delete, calibrate
 * - SAVE_CONFIG prompt after modifications
 *
 * @see ui_bed_mesh.h for bed mesh widget API
 */

// Maximum number of profiles displayed in UI
constexpr int BED_MESH_MAX_PROFILES = 5;

/// Calibration modal state machine
enum class BedMeshCalibrationState {
    IDLE = 0,    ///< Modal not shown
    PROBING = 1, ///< Actively probing (progress shown)
    NAMING = 2,  ///< Awaiting the name of the profile to probe into
    ERROR = 3    ///< Error occurred
};

class BedMeshPanel : public OverlayBase {
    friend struct helix::ui::BedMeshPanelTestAccess;

  public:
    BedMeshPanel();
    ~BedMeshPanel() override;

    /// The Moonraker API this panel sends through. Set before init_subjects().
    void set_api(helix::IMoonrakerAPI* api) {
        api_ = api;
    }

    // OverlayBase interface
    void init_subjects() override;
    void deinit_subjects();
    void register_callbacks() override;
    lv_obj_t* create(lv_obj_t* parent) override;
    /// Freed on close, or kept for a fast reopen (OverlayRetention).
    bool destroy_on_close() const override {
        return true;
    }
    /// The calibration screens run for minutes and are drawn full width beside
    /// the nav bar, with no gap showing the panel beneath. #1178
    [[nodiscard]] bool is_destination() const override {
        return true;
    }

    const char* get_name() const override {
        return "Bed Mesh Panel";
    }

    /// The 3D mesh viewer uses all the room it is given.
    [[nodiscard]] bool uses_full_content_width() const override {
        return true;
    }
    const char* xml_component() const override {
        return "bed_mesh_panel";
    }

    // Lifecycle hooks
    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;
    void on_ui_destroyed() override;

    /**
     * @brief Load mesh data and render
     * @param mesh_data 2D vector of height values (row-major order)
     */
    void set_mesh_data(const std::vector<std::vector<float>>& mesh_data);

    /** @brief Force redraw of bed mesh visualization */
    void redraw();

    /// Where a guided calibration run hears how its mesh calibration ended. Both
    /// run on the main thread, and at most one of them once per calibration.
    struct RunHooks {
        /// @p range: the stored mesh's flatness, when its points could be read.
        std::function<void(const std::string& profile, std::optional<double> range)> stored;
        /// @p staged_profile: a profile the calibration left pending that could
        /// not be removed again, which a save would write; empty when none.
        /// @p cause: the firmware's untranslated words (StepOutcome::cause).
        std::function<void(const std::string& why, const std::string& staged_profile,
                           const std::string& cause)>
            failed;
        /// Each probed point: how many so far, of @p total (0 when the firmware does not say).
        std::function<void(int current, int total)> probed;
    };
    /// Calibrate into the default profile for a guided run: the same plan,
    /// preheat, homing and probing as the panel's own, without the panel's
    /// questions, its toasts or its SAVE_CONFIG prompt. The panel need not be open.
    void calibrate_for_run(helix::IMoonrakerAPI* api, RunHooks hooks);
    /// How a guided run let go of its calibration.
    enum class RunEnd {
        Finished,  ///< it reported; nothing more to do
        Cancelled, ///< stopped before BED_MESH_CALIBRATE was sent: end the preparation, heaters off
        Stopped,   ///< stopped with M112, which already turned every heater off
    };
    void end_run(RunEnd how);
    /// Whether this panel's own calibration is preparing or probing.
    [[nodiscard]] bool calibration_running();

    /// The calibration's BED_MESH_CALIBRATE has been sent.
    [[nodiscard]] bool calibration_command_sent() const {
        return command_sent_;
    }

    // Profile operations (called from XML event callbacks)
    void load_profile(int index);
    void delete_profile(int index);
    void rename_profile(int index);
    void start_calibration();
    /// The intro (0) or the profiles view (1).
    void show_view(int view);
    /// The view the next activation opens on.
    void set_opening_view(int view) {
        opening_view_ = view;
    }
    /// Back from the profiles view returns to the intro; from the intro it leaves.
    void handle_back();
    /// Shows the intro's bed temperature choice: 0 cold, 1 PLA, 2 PETG, 3 ABS / ASA.
    void set_heat_choice(int choice);
    /// Minutes the probing itself takes, from the probe type and the grid size.
    [[nodiscard]] int probing_minutes_estimate() const;
    /// The intro's duration chip for the picked choice: probing plus the bed's
    /// heat-up from where it is now, priced by ThermalRateManager.
    void refresh_intro_duration();
    /// The user's tap on a bed temperature: shows it and probes at it.
    void pick_heat_choice(int choice);
    /// The bed temperature a probe heats to: the intro's choice once the user
    /// has picked one since the panel opened (0 for a cold bed), else the default.
    [[nodiscard]] int chosen_probe_bed_c() const;
    /// start_calibration() once the bed is known clear: the profile name dialog.
    void ask_calibration_name();

    // Modal actions
    void show_rename_modal(const std::string& profile_name);
    void show_delete_confirm_modal(const std::string& profile_name);
    void show_save_config_modal();
    /// Clear heat this run owns while the client can still send.
    void before_disconnect();

    /// Whether this panel still owns a heater target it must turn off.
    [[nodiscard]] bool holds_owned_heat() const {
        return heat_.held();
    }

    void hide_all_modals();

    // Modal callback action helpers (called from free function callbacks)
    void confirm_delete_profile();
    void decline_save_config();
    void confirm_save_config();
    void confirm_rename(const std::string& new_name);

    // Calibration progress handlers (called by BedMeshProbeCollector)
    void on_probe_progress(int current, int total);
    void on_calibration_complete();
    void on_calibration_error(const std::string& message);
    void handle_emergency_stop();
    void start_calibration_probing();

    // Name-field entry points. Each validates what was typed before acting: an
    // emptied field is refused rather than read as "default"
    // (prestonbrown/helixscreen#1360), and a stored profile other than default is
    // replaced only once the user confirms. The modal callbacks read the field and
    // call these; the policy lives here, the decision in
    // helix::ui::bed_mesh::check_profile_name().
    /// The calibrate dialog's name: the profile the new mesh is probed into.
    void submit_calibration_name(std::string_view typed);
    void rename_profile_checked(std::string_view typed);

    /// The calibrate dialog's name field, as its Start button submits it.
    void submit_calibration_name_field();

    /// Profiles the printer currently stores.
    std::vector<std::string> stored_profile_names() const;

    /// Confirmation answers (called from the overwrite dialog's callbacks).
    void confirm_overwrite();
    void cancel_overwrite();

  private:
    /// Plan a calibration into @p name through StandardMacros, so a
    /// printer-shipped sequence, a user's Settings override and a plain
    /// BED_MESH_CALIBRATE are all reached the same way.
    [[nodiscard]] helix::bed_mesh::CalibrationPlan
    plan_calibration_into(const std::string& name) const;

    /// The calibrate dialog is on screen. A backdrop tap or ESC closes it without
    /// telling the panel, so the calibration state alone cannot say.
    [[nodiscard]] bool calibration_dialog_is_open() const;

    void begin_calibration(const std::string& name);
    /// Heat and home as the plan needs, then probe.
    void prepare_and_probe();
    /// Query the profiles the printer stores. Both callbacks run on the main thread.
    void read_stored_meshes(std::function<void(helix::bed_mesh::StoredMeshes)> on_read,
                            std::function<void(const std::string&)> on_failed);
    void copy_calibrated_mesh(const std::string& from, const std::string& to);
    void finish_calibration(const std::string& profile);
    /// With Z offset by material on, offer to keep the fresh mesh as the
    /// material's too, then go on to the SAVE_CONFIG prompt. False when there
    /// is nothing to offer.
    bool offer_material_mesh();

    /// BED_MESH_PROFILE SAVE under @p name. Klipper declines a save on the console
    /// and still answers the request ok, so a refusal there is reported through
    /// @p on_failed, never as success.
    void save_profile_as(const std::string& name, std::function<void()> on_saved,
                         std::function<void(const std::string&)> on_failed);

    void launch_calibration(helix::IMoonrakerAPI* api, int expected_probes, int probe_samples = 1);
    // Subject Manager (RAII cleanup)
    SubjectManager subjects_;

    // The current-mesh stats subjects (bed_mesh_available, _profile_name, _dimensions,
    // _max_value, _min_value, _variance and their coordinates, _profile_count) belong to
    // helix::BedMeshState, which exists from connect; the panel's XML binds them there.

    // Profile List Subjects (5 profiles max)
    std::array<helix::Subject, BED_MESH_MAX_PROFILES> profile_name_subjects_{};
    std::array<helix::Subject, BED_MESH_MAX_PROFILES> profile_range_subjects_{};
    std::array<helix::Subject, BED_MESH_MAX_PROFILES> profile_active_subjects_{};

    std::array<std::array<char, 64>, BED_MESH_MAX_PROFILES> profile_name_bufs_;
    std::array<std::array<char, 32>, BED_MESH_MAX_PROFILES> profile_range_bufs_;

    // Profile names stored for operations
    std::array<std::string, BED_MESH_MAX_PROFILES> profile_names_;

    // Modal State Subjects (NOT visibility - internal state)
    helix::Subject bed_mesh_rename_old_name_{}; // Display the old name in rename modal

    char rename_old_name_buf_[64];

    // Calibration Progress Subjects
    helix::Subject bed_mesh_calibrate_state_{}; ///< CalibrationState enum value
    helix::Subject bed_mesh_probe_progress_{};  ///< 0-100 percentage
    helix::Subject bed_mesh_probe_text_{};      ///< "Probing point 5 of 25"
    helix::Subject
        bed_mesh_probe_indeterminate_{};       ///< 1 = spinner (total unknown), 0 = progress bar
    helix::Subject bed_mesh_error_message_{};  ///< Error message if failed
    helix::Subject bed_mesh_calibrate_name_{}; ///< Profile name field of the calibrate dialog

    char probe_text_buf_[64];     ///< Buffer for probe_text_ subject
    char error_message_buf_[256]; ///< Buffer for error_message_ subject
    char calibrate_name_buf_[64]; ///< Buffer for calibrate_name_ subject

    // Intro: which view shows, the bed temperature choice, each material's
    // bed temperature and the caption and badges.
    helix::Subject bed_mesh_view_{};
    int opening_view_ = 0;
    /// The user picked a bed temperature on the intro since the panel opened.
    /// Until then a probe keeps the bed target the printer already has.
    bool heat_choice_picked_ = false;
    helix::Subject bed_mesh_heat_choice_{};
    std::array<helix::Subject, 3> bed_mesh_heat_temp_{};
    std::array<std::array<char, 16>, 3> heat_temp_bufs_{};
    /// Bed temperature per heat choice; index 0 is the cold bed.
    std::array<int, 4> heat_choice_bed_c_{0, 60, 80, 100};
    helix::Subject bed_mesh_intro_duration_{};
    char intro_duration_buf_[128] = {};
    helix::Subject bed_mesh_intro_heat_{};
    char intro_heat_buf_[48] = {};
    helix::Subject bed_mesh_intro_points_{};
    char intro_points_buf_[64] = {};
    helix::Subject bed_mesh_intro_caption_{};
    char intro_caption_buf_[96] = {};
    /// Fills the caption and points badge from the shown mesh and history.
    void refresh_intro_caption(const helix::MeshStats& stats);

    // Modal Widget Pointers (ComponentModal dialogs)
    helix::ui::WidgetRef calibrate_modal_widget_;
    helix::ui::WidgetRef rename_modal_widget_;
    helix::ui::WidgetRef save_config_modal_widget_;
    helix::ui::WidgetRef delete_modal_widget_;

    // UI Widget Pointers
    helix::ui::WidgetRef canvas_;
    // The overlay_content wire_canvas_and_content() last registered
    // on_content_size_changed on. Tracked rather than re-derived from
    // overlay_root_ at destruction: overlay_root_ is null on every path that
    // wires without create(), so a lookup through it removes nothing and the
    // registration outlives `this` with user_data pointing at freed memory.
    helix::ui::WidgetRef content_;
    lv_obj_t* profile_dropdown_ = nullptr;
    lv_obj_t* rename_name_input_ = nullptr;

    // State
    std::string pending_delete_profile_;
    std::string pending_rename_old_;
    std::string pending_rename_new_;

    /// Which action the overwrite confirmation is holding, and under what name.
    enum class OverwriteTarget { None, Calibrate, Rename };
    OverwriteTarget pending_overwrite_ = OverwriteTarget::None;
    std::string pending_overwrite_name_;

    /// Ask before replacing the stored profiles @p replaced (one or two), then run
    /// the held action under @p name.
    void ask_before_overwrite(OverwriteTarget target, const std::string& name,
                              const std::vector<std::string>& replaced);
    enum class PendingOperation { None, Delete, Rename, Calibrate };
    PendingOperation pending_operation_ = PendingOperation::None;

    // Operation timeout guard (no subject needed — modals prevent interaction)
    OperationTimeoutGuard operation_guard_;

    /// Owns the SAVE_CONFIG contract: absorbs the rpc the restart drops
    /// and reports success only once Klipper is back.
    helix::ui::SaveConfigWatch save_watch_;
    static constexpr uint32_t kOperationTimeoutMs = 15000; // quick ops (delete, rename)
    static constexpr uint32_t kSlowOperationTimeoutMs =
        120000; // load, save_config (Klipper restart)
    /// Bounds the TEMPERATURE_WAIT that preheats for probing. The probing itself
    /// is timed by the advanced API.
    static constexpr uint32_t kPreheatTimeoutMs = 300000; // 5 min
    static constexpr double kProbeNozzleTemp = 150.0; // °C — warm nozzle prevents ooze interference
    static constexpr double kProbeBedTemp =
        helix::bed_mesh::kDefaultProbeBedTempC; // °C — thermal expansion for accurate mesh

    helix::IMoonrakerAPI* api_ = nullptr;

    // RAII subscription guard - auto-unsubscribes from Moonraker on destruction
    SubscriptionGuard subscription_;

    // Observer for build_volume changes to refresh bed bounds
    ObserverGuard build_volume_observer_;

    // Observer that re-wires canvas_/SIZE_CHANGED after bed_mesh_panel.xml's
    // top-level <if cond="ui_is_portrait ..."> rebuilds overlay_content in
    // place (rotation). See rewire_after_orientation_flip() in the .cpp.
    ObserverGuard portrait_rewire_observer_;

    // Cached mesh bounds for refreshing when build_volume changes
    double cached_mesh_min_x_ = 0.0;
    double cached_mesh_max_x_ = 0.0;
    double cached_mesh_min_y_ = 0.0;
    double cached_mesh_max_y_ = 0.0;
    bool has_cached_mesh_bounds_ = false;

    // Pending mesh data - stored until build_volume is available
    std::vector<std::vector<float>> pending_mesh_data_;
    bool has_pending_mesh_data_ = false;

    /// Set while a guided run's calibration is under way.
    RunHooks run_hooks_;
    bool in_run_ = false;
    bool command_sent_ = false;
    /// A stopped run's calibration: every later link of its chain does nothing.
    bool calibration_cancelled_ = false;
    /// The points of the mesh the last calibration stored, for the run's result.
    nlohmann::json calibrated_points_;
    /// A calibration that probed but stored nothing usable: tell the run, or
    /// the owner. @p user_message is translated.
    void report_store_failure(const std::string& user_message);

    /// What begin_calibration() planned: launch_calibration() sends its command,
    /// and on_calibration_complete() finishes where it says the mesh went.
    helix::bed_mesh::CalibrationPlan calibration_plan_;

    /// The profiles the printer stored when the calibration began.
    helix::bed_mesh::StoredMeshes meshes_before_;

    /// Sends one owned heater's off through the TemperatureController.
    static void send_heater_off(const std::string& heater);

    // The heaters that were off when probing began. The panel's preheat or a
    // self-preparing sequence turns them on; cooldown_after_probing() turns them off.
    helix::CalibrationOwnedHeat heat_{"BedMeshPanel", &BedMeshPanel::send_heater_off};

    // Private Methods
    /// Record which heaters are off now, for cooldown_after_probing() to restore.
    /// @param nozzle_c, bed_c The targets probing sets; 0 when a sequence chooses them.
    ///        No nozzle_c when probing leaves the nozzle alone.
    void remember_heaters_probing_turns_on(std::optional<int> nozzle_c, int bed_c);
    void preheat_for_probing();
    void cooldown_after_probing();
    void start_home_and_probe();
    void setup_profile_dropdown();
    void setup_moonraker_subscription();
    void setup_build_volume_observer();
    void refresh_bed_bounds();

    // Canvas / content wiring (create(), and rebuild survival)
    // Finds bed_mesh_canvas under overlay_content, guards canvas_ against
    // dangling by nulling it on the widget's own LV_EVENT_DELETE (fires
    // whether the deletion is full panel teardown or an XML <if> rebuild
    // condemning the old overlay_content — see the fix note on
    // portrait_rewire_observer_ above), and (re-)registers SIZE_CHANGED on
    // overlay_content. Returns false (canvas_ left null) if the widget isn't
    // found. Shared by create() (initial) and rewire_after_orientation_flip()
    // (post-rebuild) so the two paths cannot silently diverge.
    bool wire_canvas_and_content(lv_obj_t* overlay_content);
    // Re-applies the render-mode/zero-plane/auto-evaluate settings create()
    // applies once at startup — split out so rewire_after_orientation_flip()
    // can re-run it against the brand-new custom widget instance a rebuild
    // creates, which starts from ui_bed_mesh's own defaults.
    void apply_canvas_render_settings();
    // Registers the ui_is_portrait observer that drives
    // rewire_after_orientation_flip(). Must be called AFTER lv_xml_create()
    // in create() so this observer is added to the subject's list strictly
    // after bed_mesh_panel.xml's own <if> observer — see the .cpp for why
    // that ordering (not deferred, not coincidental) is what makes the
    // rewire safe.
    void setup_orientation_rewire_observer();
    // Runs when ui_is_portrait changes while this panel's tree exists:
    // re-finds canvas_/overlay_content, re-wires them, reloads the current
    // mesh into the fresh canvas, and re-applies the portrait sizing. See
    // the .cpp for the full rationale (the CRITICAL fix this exists for).
    void rewire_after_orientation_flip();
    void on_mesh_update_internal(const BedMeshProfile& mesh);
    void update_profile_list_subjects();
    void ensure_async_rendering();

    // Calculate range (variance) for a profile
    float calculate_profile_range(const std::string& profile_name);

    // Profile operation implementations
    void execute_delete_profile(const std::string& name);
    void execute_rename_profile(const std::string& old_name, const std::string& new_name);
    void execute_save_config();

    static void on_profile_dropdown_changed(lv_event_t* e);

    // Portrait canvas sizing — see apply_portrait_canvas_height() in the .cpp
    // and include/bed_mesh_portrait_layout.h for the decision itself. Wired
    // on overlay_content's LV_EVENT_SIZE_CHANGED; direct lv_obj_add_event_cb
    // is correct here (SIZE_CHANGED has no XML binding equivalent, same
    // rationale as ui_panel_print_status.cpp:941).
    static void on_content_size_changed(lv_event_t* e);
    void apply_portrait_canvas_height();
    // Re-entrancy guard: apply_portrait_canvas_height() calls
    // lv_obj_set_height() on canvas_wrapper, which can itself emit another
    // SIZE_CHANGED on overlay_content. Set for the duration of the call so a
    // nested invocation bails instead of recursing indefinitely (#1173-style
    // layout loop presents as a hung UI, not a crash).
    bool applying_portrait_canvas_height_ = false;
};

// Global instance accessor (needed by main.cpp)
// Defined out of line: the ESP32 build, which excludes this panel, supplies its own.
BedMeshPanel& get_global_bed_mesh_panel();

/// Open the Bed Mesh panel over @p parent_screen: on its calibration intro, or
/// with @p profiles on the mesh and its profiles (a tap on the home tile).
namespace helix::ui {
void open_bed_mesh_panel(lv_obj_t* parent_screen, bool profiles = false);
} // namespace helix::ui
