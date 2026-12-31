// SPDX-License-Identifier: GPL-3.0-or-later
//
// Link-time stubs the slice link loop forced. AUDIT RULE (same as Task 2):
// every stub here = one row in the categorization table in
// docs/devel/ESP32_NATIVE_AUDIT.md, with the reason it is legitimately
// platform-bound (or a note that Phase 2 must port it for real).

#include "helix_psram_attr.h"
#include "panel_widget_manager.h"
#include "platform_info.h"
#include "printer_state.h"
#include "system/crash_handler.h"
#include "system/telemetry_manager.h"
#include "system/usage_history.h"
#include "temperature_controller.h"
#include "usb_manager.h"

// --- app_globals.cpp seam -------------------------------------------------
// The real src/app_globals.cpp is the Linux app-lifecycle hub (includes
// <SDL.h>, MoonrakerAPI wiring, signal handling). The slice needs only the
// PrinterState singleton accessor; definition copied from its pattern.
// PSRAM keeps it out of internal DRAM; the domain components it owns are
// heap-allocated, and malloc places them in PSRAM too
// (CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=0). App state, constructed on first
// call, never touched by DMA or an ISR.
helix::PrinterState& get_printer_state() {
    static HELIX_PSRAM_BSS helix::PrinterState instance;
    return instance;
}

// Update UX gating (app_globals.cpp on Linux). ESP32 updates ship as firmware
// OTA, never through the in-app updater, so every answer is constant-true: the
// settings UI hides its update affordances.
//
// On Linux the install and check gates are deliberately different predicates
// (an unwritable install tree still gets to LOOK for an update). Here they
// collapse, because the reason is updates_externally_managed() rather than
// writability, and that suppresses both.
bool updates_externally_managed() {
    return true;
}
bool update_install_suppressed() {
    return true;
}
bool update_checks_suppressed() {
    return true;
}

// Firmware supervision (platform_info.cpp on Linux) reads HELIX_FIRMWARE_MANAGED from a
// launch hook's environment. ESP32 firmware has no such hook and no Moonraker config root
// of its own to protect, so supervision is always off here.
namespace helix {
bool firmware_supervised() {
    return false;
}

// The app's own updates never run on the panel, and no board module recognizes a host
// whose printer.cfg the app edits, so nothing here defers to an external manager.
bool platform_defaults_to_external_updates() {
    return false;
}

// Board resolution (board_identity.cpp) asks platform_info.cpp whether this host is a
// Centauri Carbon 1 or an FLSUN V400. An ESP32 panel never is.
bool elegoo_cosmos_host(const std::string&) {
    return false;
}
bool centauri_carbon_partition_present(const std::string&) {
    return false;
}
bool device_tree_soc_is(const std::string&, const std::string&) {
    return false;
}
bool device_tree_model_contains(const std::string&, const std::string&) {
    return false;
}
} // namespace helix

// --- crash_handler seam (Task 2 bucket D: ucontext.h) ----------------------
// Signal-context register dumps are the Linux crash pipeline; ESP32 gets
// esp coredump instead. UpdateQueue/observer code registers diagnostic tag
// pointers unconditionally — accept and drop them.
namespace crash_handler {
void register_callback_tag_ptr(volatile const char* const*) {}
void register_previous_tag_ring(volatile const char* const*, volatile const uint32_t*, unsigned int,
                                volatile const unsigned int*) {}
} // namespace crash_handler

// --- telemetry seam (Task 2 bucket D: hv/requests.h) -----------------------
// Telemetry posts over libhv HTTP; a port would use esp_http_client. The
// subject pipeline calls notify_* hooks unconditionally — no-op them.
// The members this seam never uses sit in PSRAM, not internal DRAM.
TelemetryManager& TelemetryManager::instance() {
    static HELIX_PSRAM_BSS TelemetryManager t;
    return t;
}
TelemetryManager::~TelemetryManager() = default;
void TelemetryManager::notify_panel_changed(const std::string&) {}
void TelemetryManager::notify_klippy_state_changed(int) {}
std::vector<ObserverGuard> TelemetryManager::init_print_outcome_observer() {
    return {};
}
std::vector<ObserverGuard> TelemetryManager::init_filament_op_observer() {
    return {};
}

// --- USB manager seam (Linux udev/mount stack) -----------------------------
// SubjectInitializer::init_post() owns a UsbManager; USB drive detection is
// out of the audit's scope (and this K-Touch has no USB-host wiring).
UsbManager::UsbManager(bool force_mock) : force_mock_(force_mock) {}
UsbManager::~UsbManager() = default;
bool UsbManager::start() {
    return false;
}
void UsbManager::stop() {}
void UsbManager::set_drive_callback(DriveCallback) {}

// --- app_globals subjects (pattern copy from src/app_globals.cpp) ----------
// The real file is Linux-bound (SDL); the subject block is portable and the
// slice needs it REAL (notification pipeline + home edit mode + beta flag
// bind into XML). Replicated verbatim minus logging.
#include "ui_modal.h"

#include "config.h"
#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "detection_manager.h"
#include "platform_capabilities.h"
#include "platform_info.h"
#include "settings_manager.h"
#include "src/xml/lv_xml.h"

static helix::Subject g_notification_subject;
static helix::Subject g_show_beta_features_subject;
static helix::Subject g_home_edit_mode_subject;
static helix::Subject g_home_edit_page_deletable_subject;
static helix::Subject g_screen_power_supported_subject;
static helix::Subject g_platform_extras_subject;
static helix::Subject g_telemetry_deletion_offered_subject;
static helix::Subject g_camera_supported_subject;
static helix::Subject g_console_supported_subject;
static helix::Subject g_host_terminal_supported_subject;
static helix::Subject g_timelapse_viewer_supported_subject;
static helix::Subject g_update_channels_supported_subject;
static bool g_subjects_initialized = false;

// Namespace-scope Subjects get their node at app_globals_init_subjects(), which app_boot_ui()
// runs before any UI that calls these getters.
helix::Subject& get_notification_subject() {
    return g_notification_subject;
}
helix::Subject& get_home_edit_mode_subject() {
    return g_home_edit_mode_subject;
}
helix::Subject& get_home_edit_page_deletable_subject() {
    return g_home_edit_page_deletable_subject;
}
// These subjects are plain statics with no SubjectManager death signal, so
// observers get no lifetime, as for any subject panel_widget_manager can't name.
SubjectLifetime get_app_globals_subjects_lifetime() {
    return nullptr;
}
// Wizard-active gate (app_globals.cpp on Linux). ESP32 has no first-run wizard
// flow driving it, so it initializes to 0 and only PLR/offer code observes it.
static helix::Subject g_wizard_active_subject;
// Safety & Alerts binds DetectionManager's subjects and bed-check toggle. The firmware cut
// has no detection (detection_manager.cpp is excluded), so every gate reads 0 and the
// detection and bed-check rows stay hidden; the toggle's callback is inert.
static helix::Subject g_detection_subjects[9];
static helix::Subject g_platform_tier_subject;
// The navbar's update dot binds upgrade_settings_badge (UpgradeBanner on Linux). The firmware
// updates over its own OTA path and has no UpgradeNudge, so the dot stays hidden.
static helix::Subject g_upgrade_settings_badge_subject;
helix::Subject& get_wizard_active_subject() {
    return g_wizard_active_subject;
}

void app_globals_deinit_subjects();

void app_globals_init_subjects() {
    if (g_subjects_initialized) {
        return;
    }
    g_notification_subject.init_pointer(nullptr);
    helix::Config* config = helix::Config::get_instance();
    bool beta_enabled = config && config->is_beta_features_enabled();
    g_show_beta_features_subject.init_int(beta_enabled ? 1 : 0);
    lv_xml_register_subject(nullptr, "show_beta_features", &g_show_beta_features_subject);
    g_home_edit_mode_subject.init_int(0);
    lv_xml_register_subject(nullptr, "home_edit_mode", &g_home_edit_mode_subject);
    g_home_edit_page_deletable_subject.init_int(0);
    lv_xml_register_subject(nullptr, "home_edit_page_deletable",
                            &g_home_edit_page_deletable_subject);
    g_wizard_active_subject.init_int(0); // not XML-bound, observed programmatically
    // Rows for hardware features outside the firmware cut bind hidden on 0.
    g_platform_extras_subject.init_int(0);
    g_telemetry_deletion_offered_subject.init_int(0);
    lv_xml_register_subject(nullptr, "platform_extras_available", &g_platform_extras_subject);
    lv_xml_register_subject(nullptr, "telemetry_deletion_offered",
                            &g_telemetry_deletion_offered_subject);
    // The firmware cut has no camera view (HELIX_HAS_CAMERA=0): camera rows bind hidden.
    g_camera_supported_subject.init_int(0);
    lv_xml_register_subject(nullptr, "platform_camera_supported", &g_camera_supported_subject);
    // The K-Touch feature profile leaves the G-code console out (HELIX_HAS_CONSOLE=0).
    g_console_supported_subject.init_int(0);
    lv_xml_register_subject(nullptr, "platform_console_supported", &g_console_supported_subject);
    // The firmware cut has no timelapse viewer (HELIX_HAS_TIMELAPSE_VIEWER=0): the Timelapse
    // Videos row binds hidden.
    g_timelapse_viewer_supported_subject.init_int(0);
    lv_xml_register_subject(nullptr, "platform_timelapse_viewer_supported",
                            &g_timelapse_viewer_supported_subject);
    // The firmware follows every channel the picker offers.
    g_update_channels_supported_subject.init_int(1);
    lv_xml_register_subject(nullptr, "platform_update_channels_supported",
                            &g_update_channels_supported_subject);
    // No pty on the firmware (HELIX_HAS_HOST_TERMINAL=0): the Host Terminal rows bind hidden.
    g_host_terminal_supported_subject.init_int(0);
    lv_xml_register_subject(nullptr, "platform_host_terminal_supported",
                            &g_host_terminal_supported_subject);
    // The Safety overlay hides its shutdown/reboot target row on 0.
    g_screen_power_supported_subject.init_int(helix::platform_screen_power_supported() ? 1 : 0);
    lv_xml_register_subject(nullptr, "platform_screen_power_supported",
                            &g_screen_power_supported_subject);
    // overlay_panel.xml binds square corners below STANDARD.
    g_platform_tier_subject.init_int(static_cast<int>(helix::PlatformCapabilities::detect().tier));
    lv_xml_register_subject(nullptr, "platform_tier", &g_platform_tier_subject);
    g_upgrade_settings_badge_subject.init_int(0);
    lv_xml_register_subject(nullptr, "upgrade_settings_badge", &g_upgrade_settings_badge_subject);
    for (helix::Subject& subject : g_detection_subjects) {
        subject.init_int(0);
    }
    lv_xml_register_subject(nullptr, "detection_available", &g_detection_subjects[0]);
    lv_xml_register_subject(nullptr, "detection_pause_applicable", &g_detection_subjects[1]);
    lv_xml_register_subject(nullptr, "detection_bed_check_available", &g_detection_subjects[2]);
    lv_xml_register_subject(nullptr, "detection_bed_check_enabled", &g_detection_subjects[3]);
    lv_xml_register_subject(nullptr, "detection_bed_check_switchable", &g_detection_subjects[4]);
    lv_xml_register_subject(nullptr, "detection_spaghetti_level_available",
                            &g_detection_subjects[5]);
    lv_xml_register_subject(nullptr, "detection_spaghetti_level", &g_detection_subjects[6]);
    lv_xml_register_subject(nullptr, "detection_bed_level_available", &g_detection_subjects[7]);
    lv_xml_register_subject(nullptr, "detection_bed_level", &g_detection_subjects[8]);
    helix::ui::modal_init_subjects();
    g_subjects_initialized = true;
    StaticSubjectRegistry::instance().register_deinit("AppGlobals", app_globals_deinit_subjects);
}

void app_globals_deinit_subjects() {
    g_subjects_initialized = false;
}

// Moonraker manager global accessor. app_boot.cpp now wires a real
// MoonrakerManager, so this needs real process-global storage (get returns what
// set stored) rather than the audit's nullptr slice behavior. The api/client
// storage + setters live in helixapp_platform_stubs2.cpp next to their existing
// getters. Forward decl only — opaque pointer storage needs no header.
class MoonrakerManager;
static MoonrakerManager* g_moonraker_manager = nullptr;
MoonrakerManager* get_moonraker_manager() {
    return g_moonraker_manager;
}
void set_moonraker_manager(MoonrakerManager* manager) {
    g_moonraker_manager = manager;
}

// app_boot.cpp constructs the PrintHistoryManager alongside JobQueueState and
// publishes it here; get returns what set stored.
class PrintHistoryManager;
static PrintHistoryManager* g_print_history_manager = nullptr;
PrintHistoryManager* get_print_history_manager() {
    return g_print_history_manager;
}
void set_print_history_manager(PrintHistoryManager* manager) {
    g_print_history_manager = manager;
}
// Real accessor (mirrors src/app_globals.cpp): SubjectInitializer constructs the
// controller in init_panel_subjects() and registers it as a PanelWidgetManager
// shared resource, so the lookup works on ESP32 exactly as it does on Linux.
helix::TemperatureController* get_temperature_controller() {
    return helix::PanelWidgetManager::instance().shared_resource<helix::TemperatureController>();
}
void app_request_restart_service() {} // systemd restart request — no-op on ESP
class TemperatureHistoryManager;
TemperatureHistoryManager* get_temperature_history_manager() {
    return nullptr;
}

// Font-face aliases (all faces AssetManager::register_fonts() references
// outside helixcore's 11 medium-tier faces, plus the mdi/noto_sans/
// source_code_pro tiers this component no longer compiles for real) live in
// font_aliases.cpp, not here — single source of truth, see that file's header.

// detection_manager.cpp is excluded from the firmware cut: the Safety & Alerts
// switch only stores its setting, since no printer-side detector is followed.
namespace helix::detection {
void apply_detection_switch(bool enabled) {
    SettingsManager::instance().set_detection_enabled(enabled);
}
// No detector reports a bed check here, so the row stays hidden and its switch
// has nothing to drive.
void apply_bed_check_switch(bool) {}
void apply_detection_level(DetectionSource::LevelFeature, int) {}
void refresh_detection_levels() {}
} // namespace helix::detection
