// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/observer_guard.h"
#include "runtime_config.h"

#include <functional>
#include <memory>
#include <vector>

namespace helix {
class IMoonrakerAPI;
}
class PrintSelectPanel;
class PrintStatusPanel;
class MotionPanel;
class BedMeshPanel;
class TemperatureService;
class UsbManager;
namespace helix {
class TemperatureController;
class BedDryingController;
class StandingPrintOptionsController;
class TimelapseChoiceKeeper;
class ExternalPrintNozzleWarning;
class ThemePalettePublisher;
class CompanionStatusPublisher;
class FilamentAccountingController;
class PrintPhotosController;
class PluginStatusRefresh;
} // namespace helix
namespace helix::ui {
class FilamentOpHeater;
class ColdPullRunner;
#if !defined(HELIX_PLATFORM_ESP32)
class LoadCellRunner;
class RotationDistanceRunner;
class SkewRingRunner;
class ToolpathAccelLimit;
class TipFormRunner;
#endif
class PlrOfferController;
class ChamberStallPrompt;
} // namespace helix::ui

/**
 * @brief Initializes all reactive subjects for LVGL data binding
 *
 * SubjectInitializer orchestrates the initialization of all reactive subjects
 * in the correct dependency order. It manages observer guards for proper cleanup.
 *
 * Initialization is split into phases to allow IMoonrakerAPI injection:
 * 1. init_core_and_state() - Core subjects, PrinterState, AmsState
 * 2. init_panels(api) - Panel subjects with API injected at construction
 * 3. init_post() - Observers and utility subjects
 *
 * Usage:
 *   SubjectInitializer subjects;
 *   subjects.init_core_and_state();
 *   // ... initialize MoonrakerManager to get API ...
 *   subjects.init_panels(api, runtime_config);
 *   subjects.init_post(api, runtime_config);
 *
 */
class SubjectInitializer {
  public:
    SubjectInitializer();
    ~SubjectInitializer();

    /// Lets what this owns send its last commands while the client is still
    /// connected: a live cold pull turns its heater off and restores its fan.
    void before_disconnect();

    // Non-copyable, non-movable (owns observer guards)
    SubjectInitializer(const SubjectInitializer&) = delete;
    SubjectInitializer& operator=(const SubjectInitializer&) = delete;
    SubjectInitializer(SubjectInitializer&&) = delete;
    SubjectInitializer& operator=(SubjectInitializer&&) = delete;

    /**
     * @brief Initialize core subjects and state (phases 1-3)
     *
     * Initializes: app_globals, navigation, status bar, PrinterState, AmsState,
     * FilamentSensorManager. Must be called before MoonrakerManager::init()
     * so that PrinterState exists for API creation.
     */
    void init_core_and_state();

    /**
     * @brief Initialize panel subjects with API injection (phase 4)
     * @param api Pointer to the initialized IMoonrakerAPI (required)
     * @param runtime_config Runtime configuration for mock modes
     *
     * Creates all panels with the API injected at construction time.
     * Must be called after MoonrakerManager::init().
     */
    void init_panels(helix::IMoonrakerAPI* api, const RuntimeConfig& runtime_config);

    /**
     * @brief Initialize observers and utility subjects (phases 5-7)
     * @param runtime_config Runtime configuration for mock modes
     *
     * Initializes: print completion observer, print start navigation,
     * notification system, USB manager.
     */
    void init_post(helix::IMoonrakerAPI* api, const RuntimeConfig& runtime_config);

    /**
     * @brief Check if subjects have been initialized
     */
    bool is_initialized() const {
        return m_initialized;
    }

    /**
     * @brief Get the number of observer guards managed
     */
    size_t observer_count() const {
        return m_observers.size();
    }

    /**
     * @brief Get the USB manager (owned by SubjectInitializer)
     */
    UsbManager* usb_manager() const {
        return m_usb_manager.get();
    }

    /**
     * @brief Get the TemperatureService (owned by SubjectInitializer)
     */
    TemperatureService* temp_control_panel() const {
        return m_temp_control_panel.get();
    }

    // Accessors for panels that need API injection
    PrintSelectPanel* print_select_panel() const {
        return m_print_select_panel;
    }
    PrintStatusPanel* print_status_panel() const {
        return m_print_status_panel;
    }
    MotionPanel* motion_panel() const {
        return m_motion_panel;
    }
    BedMeshPanel* bed_mesh_panel() const {
        return m_bed_mesh_panel;
    }

  private:
    // Initialization phases
    void init_core_subjects();
    void init_printer_state_subjects();
    void init_ams_subjects();
    void init_panel_subjects(helix::IMoonrakerAPI* api);
    void init_temperature_control(helix::IMoonrakerAPI* api);
    void init_observers(helix::IMoonrakerAPI* api);
    void init_utility_subjects();
    void init_usb_manager(const RuntimeConfig& runtime_config);

    // Observer guards (RAII cleanup on destruction)
    std::vector<ObserverGuard> m_observers;

    // Owned resources
    std::unique_ptr<UsbManager> m_usb_manager;
    std::unique_ptr<helix::ui::PlrOfferController> m_plr_offer_controller;
    std::unique_ptr<helix::ui::ChamberStallPrompt> m_chamber_stall_prompt;
    std::unique_ptr<helix::StandingPrintOptionsController> m_standing_print_options;
    std::unique_ptr<helix::TimelapseChoiceKeeper> m_timelapse_choice_keeper;
    std::unique_ptr<helix::ExternalPrintNozzleWarning> m_external_print_nozzle_warning;
    std::unique_ptr<helix::ThemePalettePublisher> m_theme_palette_publisher;
    std::unique_ptr<helix::CompanionStatusPublisher> m_companion_status_publisher;
    std::unique_ptr<helix::FilamentAccountingController> m_filament_accounting;
    std::unique_ptr<helix::PrintPhotosController> m_print_photos;
    std::unique_ptr<helix::PluginStatusRefresh> m_plugin_status_refresh;
    std::unique_ptr<helix::TemperatureController> m_temp_controller;
    std::unique_ptr<helix::ui::FilamentOpHeater> m_filament_op_heater;
    std::unique_ptr<helix::ui::ColdPullRunner> m_cold_pull_runner;
#if !defined(HELIX_PLATFORM_ESP32)
    // The tip forming tuner: the overlay can close mid-pass, with trial values live.
    std::unique_ptr<helix::ui::TipFormRunner> m_tip_form_runner;
    /// The rotation distance calibration: the overlay can close with the nozzle hot.
    std::unique_ptr<helix::ui::RotationDistanceRunner> m_rotation_distance_runner;
    std::unique_ptr<helix::ui::LoadCellRunner> m_load_cell_runner;
    /// The skew ring calibration: its print and its readings outlive the overlay.
    std::unique_ptr<helix::ui::SkewRingRunner> m_skew_ring_runner;
    std::unique_ptr<helix::ui::ToolpathAccelLimit> m_toolpath_accel_limit;
#endif
    std::unique_ptr<helix::BedDryingController> m_bed_drying;
    std::unique_ptr<TemperatureService> m_temp_control_panel;
    // Registered as a shared resource by this object, owned by MoonrakerManager.
    helix::IMoonrakerAPI* m_registered_api = nullptr;

    // Alive guard for the USB drive callback: its weak_ptrs expire when this
    // object is destroyed, so queued callbacks that land later do nothing
    std::shared_ptr<bool> m_usb_callback_alive = std::make_shared<bool>(true);

    // Panels that need deferred API injection (not owned)
    PrintSelectPanel* m_print_select_panel = nullptr;
    PrintStatusPanel* m_print_status_panel = nullptr;
    MotionPanel* m_motion_panel = nullptr;
    BedMeshPanel* m_bed_mesh_panel = nullptr;

    bool m_initialized = false;

    friend struct SubjectInitializerTestAccess;
};
