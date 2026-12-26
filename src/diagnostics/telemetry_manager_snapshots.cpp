// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "accel_sensor_manager.h"
#include "active_theme.h"
#include "ams_backend_row.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "audio_settings_manager.h"
#include "board_identity.h"
#include "config.h"
#include "display_backend.h"
#include "display_manager.h"
#include "display_settings_manager.h"
#include "filament_sensor_manager.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "install_provenance.h"
#include "klipper_extruder_naming.h"
#include "load_cell_manager.h"
#include "memory_utils.h"
#include "panel_widget_config.h"
#include "platform_capabilities.h"
#include "platform_table.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_plugin_status_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "screen_locality.h"
#include "screensaver_registry.h"
#include "system/telemetry_manager.h"
#include "system/telemetry_outcomes.h"
#include "system/update_checker.h"
#include "system_settings_manager.h"
#include "telemetry_manager_internal.h"
#include "temperature_sensor_manager.h"
#include "theme_loader.h"
#include "tool_state.h"
#include "version.h"
#include "wizard_config_paths.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <initializer_list>
#include <sys/utsname.h>
#include <utility>

// The memory snapshot's heap fields read mallinfo; which form exists is
// HELIX_HAS_MALLINFO2 / HELIX_HAS_MALLINFO in memory_utils.h.
#if defined(__GLIBC__)
#include <malloc.h>
#endif

using json = nlohmann::json;
using namespace helix;
using namespace telemetry_manager_detail;

namespace {

const char* mismatch_decision_id(PrinterDetector::MismatchDecision decision) {
    using Decision = PrinterDetector::MismatchDecision;
    switch (decision) {
    case Decision::Warn:
        return "warn";
    case Decision::NoDetection:
        return "no_detection";
    case Decision::ConfidenceTooLow:
        return "confidence_too_low";
    case Decision::Ambiguous:
        return "ambiguous";
    case Decision::MatchesSavedType:
        return "matches";
    case Decision::SavedTypeNotSpecific:
        return "saved_not_specific";
    case Decision::AlreadyDismissed:
        return "already_answered";
    }
    return "unknown";
}

/// What detection says about @p hw now, beside who chose the saved type and how
/// a mismatch warning was answered. Carries only our own database's names,
/// patterns and scores: never the hostname or other text from the printer.
json build_detection_section(const helix::PrinterDiscovery& hw) {
    auto* cfg = Config::get_instance();
    const auto text = [cfg](const char* key, const char* fallback = "") {
        return cfg->get<std::string>(cfg->df() + key, fallback);
    };
    const auto one_of = [](const std::string& value, std::initializer_list<const char*> allowed) {
        const bool known =
            std::any_of(allowed.begin(), allowed.end(), [&](const char* a) { return value == a; });
        return known ? value : std::string("unknown");
    };

    const auto now = PrinterDetector::auto_detect(hw);
    json detection;
    detection["detected_now"] = PrinterDetector::telemetry_name(now.type_name);
    detection["confidence"] = now.confidence;
    detection["margin"] = now.detected() ? now.margin() : 0;
    detection["runner_up"] = PrinterDetector::telemetry_name(now.runner_up_type_name);
    constexpr size_t contender_cap = 5;
    json contenders = json::array();
    for (const auto& name : now.contenders) {
        if (contenders.size() >= contender_cap)
            break;
        contenders.push_back(PrinterDetector::telemetry_name(name));
    }
    detection["contenders"] = contenders;

    detection["type_source"] =
        one_of(text(helix::wizard::kTypeSource),
               {"auto", "preset", "wizard", "printer_manager", "mismatch_prompt"});

    const PrinterDetector::MismatchAnswer answered{
        PrinterDetector::canonical_type_name(text(helix::wizard::TYPE_MISMATCH_SHOWN_FOR)),
        PrinterDetector::canonical_type_name(text(helix::wizard::kTypeMismatchShownForDetected))};
    detection["mismatch_decision"] = mismatch_decision_id(PrinterDetector::classify_type_mismatch(
        PrinterDetector::canonical_type_name(text(helix::wizard::PRINTER_TYPE)), now, answered));
    if (!answered.saved.empty()) {
        detection["mismatch_answer"] =
            one_of(text(helix::wizard::kTypeMismatchAnswer), {"keep", "choose_model", "closed"});
    }

    if (PrinterDetector::is_shipped_hostname_rule(now.type_name, now.hostname_rule)) {
        detection["hostname_rule"] = now.hostname_rule;
    }

    const BuildVolume bv = hw.build_volume();
    const auto mm = [](float v) { return static_cast<int>(std::lround(v)); };
    if (bv.x_max > bv.x_min && bv.y_max > bv.y_min) {
        detection["travel"] = {{"x_min", mm(bv.x_min)},
                               {"x_max", mm(bv.x_max)},
                               {"y_min", mm(bv.y_min)},
                               {"y_max", mm(bv.y_max)},
                               {"z_max", mm(bv.z_max)}};
    }
    if (bv.declared_bed_x > 0 && bv.declared_bed_y > 0) {
        detection["declared_bed"] = {{"x", mm(bv.declared_bed_x)}, {"y", mm(bv.declared_bed_y)}};
    }
    return detection;
}

} // namespace

// Event Recording

void TelemetryManager::record_session() {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    spdlog::debug("[TelemetryManager] Recording session event");
    auto event = build_session_event();
    enqueue_event(std::move(event));
}

void TelemetryManager::record_memory_snapshot(const std::string& trigger) {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    spdlog::debug("[TelemetryManager] Recording memory snapshot (trigger={})", trigger);
    auto event = build_memory_snapshot_event(trigger);
    rendered_frames_at_memory_snapshot_ = rendered_frames_total_;
    watchdog_kicks_at_memory_snapshot_ =
        helix::telemetry_context::gcode_watchdog_kicks.load(std::memory_order_relaxed);
    enqueue_event(std::move(event));
}

void TelemetryManager::record_memory_warning(const helix::MemoryWarningEvent& warning) {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    spdlog::debug("[TelemetryManager] Recording memory warning (level={})",
                  helix::pressure_level_to_string(warning.level));
    // At warning and above, name who holds the memory: HelixScreen is often
    // the victim of another process on a shared board, not the cause.
    std::vector<helix::ProcessRss> top;
    if (warning.level >= helix::MemoryPressureLevel::warning) {
        top = helix::top_processes_by_rss(kTopProcessCount);
    }
    enqueue_event(build_memory_warning_event(warning, top));
}

void TelemetryManager::record_hardware_profile() {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    spdlog::debug("[TelemetryManager] Recording hardware profile");
    auto event = build_hardware_profile_event();
    enqueue_event(std::move(event));
}

void TelemetryManager::record_settings_snapshot() {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    spdlog::debug("[TelemetryManager] Recording settings snapshot");
    auto event = build_settings_snapshot_event();
    enqueue_event(std::move(event));
}

nlohmann::json TelemetryManager::build_session_event() const {
    json event;
    stamp_envelope(event);
    event["event"] = "session";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();

    // app section
    json app;
    app["version"] = HELIX_VERSION;
    app["platform"] = helix::platform::current_key();
    app["board"] = helix::board::current_info().key;

    if (auto* dm = DisplayManager::instance()) {
        int w = dm->width();
        int h = dm->height();
        if (w > 0 && h > 0) {
            app["display"] = std::to_string(w) + "x" + std::to_string(h);
        }
        if (auto* backend = dm->backend()) {
            app["display_backend"] = display_backend_type_to_string(backend->type());

            // Input type: SDL=mouse, FBDEV/DRM=touch
            if (backend->type() == DisplayBackendType::SDL) {
                app["input_type"] = "mouse";
            } else {
                app["input_type"] = "touch";
            }
        }
        app["has_backlight"] = dm->has_backlight_control();
        app["has_hw_blank"] = dm->uses_hardware_blank();
    }

    // Theme and language (always available, don't depend on DisplayManager)
    app["theme"] = DisplaySettingsManager::instance().get_dark_mode() ? "dark" : "light";
    app["locale"] = SystemSettingsManager::instance().get_language();

    // Which tool (if any) this system can use to read a .zip release archive.
    // Paired with app.version this answers "can this platform go zip-only?":
    // a platform is safe to un-gate once ~100% of its active devices report
    // both a new enough version and zip_tool != "none".
    //
    // Probed at most once per process: available_zip_tool() may exec
    // `python3 -c "import zipfile, zlib"` when no unzip binary exists, which is
    // slow on MIPS hardware, and the answer cannot change while we run.
    // Deliberately OUTSIDE the DisplayManager guard above — this is not a
    // display property, and would silently vanish on headless/early-init.
    static const char* const zip_tool = []() -> const char* {
        switch (UpdateChecker::available_zip_tool(helix::ChildEnvironment::snapshot())) {
        case UpdateChecker::ZipTool::Unzip:
            return "unzip";
        case UpdateChecker::ZipTool::Python:
            return "python";
        case UpdateChecker::ZipTool::None:
            break;
        }
        return "none";
    }();
    app["zip_tool"] = zip_tool;

    // The 3D preview's inputs: what the user picked, whether a driver crash
    // blocked the GPU path, and the renderer once a GL context has existed
    // (the first G-code preview creates it, often after this event).
    app["gcode_render_mode"] =
        helix::gcode_render_mode_name(DisplaySettingsManager::instance().get_gcode_render_mode());
    if (auto* cfg = Config::get_instance()) {
        app["gpu_3d_blocked"] = cfg->get<bool>("/display/gpu_3d_blocked", false);
    }
    add_gl_renderer(app, /*allow_prior_run=*/true);

    app["install_source"] = helix::install_provenance::read_install_source(config_dir_);
    app["host_mod"] = helix::install_provenance::detect_host_mod();

    event["app"] = app;

    // host section (always available, doesn't require printer connection)
    json host;

    {
        struct utsname uts;
        if (uname(&uts) == 0) {
            host["arch"] = std::string(uts.machine);
        }
    }

    // CPU model from /proc/cpuinfo (first "model name" or "Hardware" line)
    {
        std::ifstream cpuinfo("/proc/cpuinfo");
        if (cpuinfo.good()) {
            std::string line;
            while (std::getline(cpuinfo, line)) {
                // x86: "model name	: Intel(R) Core..."
                // ARM: "Hardware	: BCM2711"
                if (line.rfind("model name", 0) == 0 || line.rfind("Hardware", 0) == 0) {
                    auto pos = line.find(':');
                    if (pos != std::string::npos && pos + 2 < line.size()) {
                        host["cpu_model"] = line.substr(pos + 2);
                    }
                    break;
                }
            }
        }
    }

    // Board and SoC from the device tree, GPU kernel driver from the DRM render
    // node: the device tree names the hardware on mainline arm64 boards, where
    // /proc/cpuinfo names neither. Each is absent when unreadable.
    add_host_hardware_identity(host, {"/proc/device-tree", "/sys/firmware/devicetree/base"},
                               "/sys/class/drm");

    // RAM and CPU cores from PlatformCapabilities
    {
        auto caps = helix::PlatformCapabilities::detect();
        if (caps.total_ram_mb > 0) {
            host["ram_total_mb"] = static_cast<int>(caps.total_ram_mb);
        }
        if (caps.cpu_cores > 0) {
            host["cpu_cores"] = caps.cpu_cores;
        }
    }

    // Where the display runs relative to the printer. Derived from the same
    // host-identity check that gates every klippy-UDS feature, so the metric
    // and the gate can never disagree.
    {
        auto* cfg = Config::get_instance();
        const std::string moonraker_host = cfg->get<std::string>(cfg->df() + "moonraker_host", "");
        host["screen_locality"] = helix::screen_locality_for_host(moonraker_host);
    }

    // printer & features sections (require discovery data)
    auto* client = get_moonraker_client();
    if (client) {
        const auto& hw = client->hardware();

        // printer section
        json printer;
        if (!hw.kinematics().empty()) {
            printer["kinematics"] = hw.kinematics();
        }

        BuildVolume bv = hw.build_volume();
        PrinterDetector::apply_nominal_build_volume(
            get_printer_state().profile_state().printer_type(), bv);
        if (bv.x_max > 0 && bv.y_max > 0) {
            // Format as "XxYxZ" using integer dimensions
            std::string vol = std::to_string(static_cast<int>(bv.printable_x())) + "x" +
                              std::to_string(static_cast<int>(bv.printable_y()));
            if (bv.printable_z() > 0) {
                vol += "x" + std::to_string(static_cast<int>(bv.printable_z()));
            }
            printer["build_volume"] = vol;
        }

        if (!hw.mcu().empty()) {
            printer["mcu"] = hw.mcu();
        }
        printer["mcu_count"] = static_cast<int>(hw.mcu_list().empty() ? (hw.mcu().empty() ? 0 : 1)
                                                                      : hw.mcu_list().size());

        // An extruder count is a tool count: strict grammar, shared with
        // detection's tool_count heuristic, so an extruder-prefixed heater
        // that is not a numbered extruder (extruder_mixing,
        // extruder_stepper) must not inflate it.
        printer["extruder_count"] = static_cast<int>(helix::count_extruder_names(hw.heaters()));

        printer["has_heated_bed"] = hw.has_heater_bed();
        printer["has_chamber"] = hw.supports_chamber();

        if (!hw.software_version().empty()) {
            printer["klipper_version"] = hw.software_version();
        }
        if (!hw.moonraker_version().empty()) {
            printer["moonraker_version"] = hw.moonraker_version();
        }

        add_detected_model(printer);

        event["printer"] = printer;

        // features array
        json features = json::array();

        // Leveling
        if (hw.has_bed_mesh())
            features.push_back("bed_mesh");
        if (hw.has_qgl())
            features.push_back("qgl");
        if (hw.has_z_tilt())
            features.push_back("z_tilt");
        if (hw.has_screws_tilt())
            features.push_back("screws_tilt");

        // Hardware
        if (hw.has_probe())
            features.push_back("probe");
        if (hw.has_heater_bed())
            features.push_back("heated_bed");
        if (hw.supports_chamber())
            features.push_back("chamber");
        if (hw.has_accelerometer())
            features.push_back("accelerometer");
        if (hw.has_filament_sensors())
            features.push_back("filament_sensor");
        if (hw.has_led())
            features.push_back("led");
        if (hw.has_speaker())
            features.push_back("speaker");

        // Software
        if (hw.has_firmware_retraction())
            features.push_back("firmware_retraction");
        if (hw.has_exclude_object())
            features.push_back("exclude_object");
        if (hw.has_timelapse())
            features.push_back("timelapse");

        // Spoolman and HelixPlugin from PrinterState
        auto& ps = get_printer_state();
        if (ps.is_spoolman_available()) {
            features.push_back("spoolman");
        }
        if (ps.plugin_status_state().service_has_helix_plugin()) {
            features.push_back("helix_plugin");
        }

        // MMU
        if (const char* feature = ams_backend_row(hw.mmu_type()).telemetry_feature) {
            features.push_back(feature);
        }

        event["features"] = features;

        // Add OS from discovery to host section
        if (!hw.os_version().empty()) {
            host["os"] = hw.os_version();
        }
    }

    // Emit host section (always, even without printer connection)
    if (!host.empty()) {
        event["host"] = host;
    }

    return event;
}

nlohmann::json TelemetryManager::build_memory_snapshot_event(const std::string& trigger) const {
    json event;
    stamp_envelope(event);
    event["event"] = "memory_snapshot";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["trigger"] = trigger;

    auto now = std::chrono::steady_clock::now();
    auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now - init_time_);
    event["uptime_sec"] = static_cast<int>(uptime.count());

    auto stats = helix::MemoryMonitor::get_current_stats();
    event["rss_kb"] = static_cast<int>(stats.vm_rss_kb);
    event["vm_size_kb"] = static_cast<int>(stats.vm_size_kb);
    event["vm_data_kb"] = static_cast<int>(stats.vm_data_kb);
    event["vm_swap_kb"] = static_cast<int>(stats.vm_swap_kb);
    event["vm_peak_kb"] = static_cast<int>(stats.vm_peak_kb);
    event["vm_hwm_kb"] = static_cast<int>(stats.vm_hwm_kb);

    // Smaps breakdown
    helix::SmapsRollup smaps;
    if (helix::read_smaps_rollup(smaps)) {
        event["private_dirty_kb"] = static_cast<int>(smaps.private_dirty_kb);
        event["private_clean_kb"] = static_cast<int>(smaps.private_clean_kb);
        event["shared_clean_kb"] = static_cast<int>(smaps.shared_clean_kb);
        event["pss_kb"] = static_cast<int>(smaps.pss_kb);
    }

    // System memory
    auto sys = helix::get_system_memory_info();
    event["system_total_mb"] = static_cast<int>(sys.total_mb());
    event["system_available_mb"] = static_cast<int>(sys.available_mb());

    // glibc ptmalloc arena stats — fragmentation fingerprint for heap-abort
    // crash classes (#758, #771). uordblks = allocated bytes; fordblks = bytes
    // stranded in the free list. Flat uordblks + growing fordblks is classic
    // fragmentation and is the signal we can't get from RSS alone.
#if defined(HELIX_HAS_MALLINFO2)
    {
        struct mallinfo2 mi = mallinfo2();
        event["malloc_arena_kb"] = static_cast<int>(mi.arena / 1024);
        event["malloc_uordblks_kb"] = static_cast<int>(mi.uordblks / 1024);
        event["malloc_fordblks_kb"] = static_cast<int>(mi.fordblks / 1024);
        event["malloc_hblks"] = static_cast<int>(mi.hblks);
        event["malloc_hblkhd_kb"] = static_cast<int>(mi.hblkhd / 1024);
    }
#elif defined(HELIX_HAS_MALLINFO)
    {
        struct mallinfo mi = mallinfo();
        event["malloc_arena_kb"] = static_cast<int>(mi.arena / 1024);
        event["malloc_uordblks_kb"] = static_cast<int>(mi.uordblks / 1024);
        event["malloc_fordblks_kb"] = static_cast<int>(mi.fordblks / 1024);
        event["malloc_hblks"] = static_cast<int>(mi.hblks);
        event["malloc_hblkhd_kb"] = static_cast<int>(mi.hblkhd / 1024);
    }
#endif

    // What the printer was doing, so a snapshot's memory reads against the
    // print. The PrintJobState value as an int, as memory_warning sends it.
    event["print_state"] =
        helix::telemetry_context::print_state_int.load(std::memory_order_relaxed);

    // Candidate causes for a heap that grows on one device class (#2215): what the
    // Moonraker link, Klipper and the display were doing, and how many descriptors and
    // threads the process holds. The state fields are -1 / 0 until first published; the
    // "_sec" companions are left out when no state was ever published.
    {
        namespace tc = helix::telemetry_context;
        event["conn_state"] = tc::conn_state.code.load(std::memory_order_relaxed);
        if (const int sec = tc::conn_state.seconds_in_state(); sec >= 0) {
            event["conn_state_sec"] = sec;
        }
        event["klippy_state"] = tc::klippy_state_int.load(std::memory_order_relaxed);
        event["display_sleep"] = tc::display_sleep.code.load(std::memory_order_relaxed);
        if (const int sec = tc::display_sleep.seconds_in_state(); sec >= 0) {
            event["display_sleep_sec"] = sec;
        }
    }
    if (const auto fds = helix::read_open_fd_count()) {
        event["fd_count"] = *fds;
    }
    if (const auto threads = helix::read_thread_count()) {
        event["thread_count"] = *threads;
    }
    add_ui_activity(event);

    return event;
}

void TelemetryManager::add_ui_activity(json& event) const {
    namespace tc = helix::telemetry_context;
    // Ids are XML component names, never user text.
    event["top_overlay"] = tc::top_overlay();
    event["top_modal"] = tc::top_modal();

    int timers = 0;
    int anims = 0;
    if (lv_is_initialized()) {
        for (lv_timer_t* t = lv_timer_get_next(nullptr); t != nullptr; t = lv_timer_get_next(t)) {
            ++timers;
        }
        anims = static_cast<int>(lv_anim_count_running());
    }
    event["lv_timer_count"] = timers;
    event["lv_anim_count"] = anims;
    event["frames_rendered"] =
        static_cast<int64_t>(rendered_frames_total_ - rendered_frames_at_memory_snapshot_);

    event["screensaver_active"] = tc::screensaver_active.load(std::memory_order_relaxed);
    event["awake_hold"] = tc::awake_hold_held.load(std::memory_order_relaxed);
    event["job_holds_machine"] = tc::job_holding_machine.load(std::memory_order_relaxed);
    event["awake_holds_lapsed"] = tc::awake_holds_lapsed.load(std::memory_order_relaxed);

    event["gcode_renderer_loaded"] = tc::gcode_renderer_loaded.load(std::memory_order_relaxed);
    event["gcode_viewer_render_mode"] =
        tc::gcode_viewer_render_mode.load(std::memory_order_relaxed);
    event["gcode_watchdog_kicks"] =
        static_cast<int64_t>(tc::gcode_watchdog_kicks.load(std::memory_order_relaxed) -
                             watchdog_kicks_at_memory_snapshot_);
}

nlohmann::json
TelemetryManager::build_memory_warning_event(const helix::MemoryWarningEvent& warning,
                                             const std::vector<helix::ProcessRss>& top) const {
    json event;
    stamp_envelope(event);
    event["event"] = "memory_warning";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["level"] = helix::pressure_level_to_string(warning.level);
    event["reason"] = warning.reason;
    if (!warning.reason_code.empty()) {
        event["reason_code"] = warning.reason_code;
    }

    auto now = std::chrono::steady_clock::now();
    auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now - init_time_);
    event["uptime_sec"] = static_cast<int>(uptime.count());

    // Process stats
    event["rss_kb"] = static_cast<int>(warning.stats.vm_rss_kb);
    event["vm_size_kb"] = static_cast<int>(warning.stats.vm_size_kb);
    event["vm_hwm_kb"] = static_cast<int>(warning.stats.vm_hwm_kb);
    event["vm_swap_kb"] = static_cast<int>(warning.stats.vm_swap_kb);

    // System memory
    event["system_total_mb"] = static_cast<int>(warning.system_info.total_mb());
    event["system_available_mb"] = static_cast<int>(warning.system_info.available_mb());

    // Growth
    event["growth_5min_kb"] = static_cast<int>(warning.growth_5min_kb);

    // Smaps breakdown
    event["private_dirty_kb"] = static_cast<int>(warning.smaps.private_dirty_kb);
    event["private_clean_kb"] = static_cast<int>(warning.smaps.private_clean_kb);
    event["shared_clean_kb"] = static_cast<int>(warning.smaps.shared_clean_kb);
    event["shared_dirty_kb"] = static_cast<int>(warning.smaps.shared_dirty_kb);
    event["pss_kb"] = static_cast<int>(warning.smaps.pss_kb);
    event["swap_pss_kb"] = static_cast<int>(warning.smaps.swap_pss_kb);

    // Context fields — populated by main-thread producers via plain atomics so
    // the monitor thread can read them without locking. Lets us distinguish
    // "3D-renderer-during-print holds memory" from "slow idle creep" without
    // cross-referencing other event streams. (No string mirror — racing reads
    // of std::string across threads is UB; the int IDs are sufficient.)
    event["print_state"] =
        helix::telemetry_context::print_state_int.load(std::memory_order_relaxed);
    event["active_panel"] =
        helix::telemetry_context::active_panel_int.load(std::memory_order_relaxed);
    event["gcode_renderer_loaded"] =
        helix::telemetry_context::gcode_renderer_loaded.load(std::memory_order_relaxed);

    if (!top.empty()) {
        json processes = json::array();
        for (const auto& p : top) {
            processes.push_back({{"name", p.name}, {"rss_mb", p.rss_mb}});
        }
        event["top_processes"] = std::move(processes);
    }

    return event;
}

// Hardware profile helper methods

nlohmann::json TelemetryManager::build_hw_fans_section(const helix::PrinterDiscovery& hw) {
    json fans;
    fans["total"] = static_cast<int>(hw.fans().size());
    int part_cooling = 0, heater_fan = 0, controller_fan = 0, generic = 0;
    for (const auto& fan_name : hw.fans()) {
        if (fan_name.rfind("controller_fan", 0) == 0) {
            controller_fan++;
        } else if (fan_name.rfind("heater_fan", 0) == 0) {
            heater_fan++;
        } else if (fan_name.rfind("fan", 0) == 0) {
            part_cooling++;
        } else {
            generic++;
        }
    }
    fans["part_cooling"] = part_cooling;
    fans["heater_fan"] = heater_fan;
    fans["controller_fan"] = controller_fan;
    fans["generic"] = generic;

    // Name-level data for printer detection analysis
    json names = json::array();
    size_t cap = 200;
    for (const auto& fan_name : hw.fans()) {
        if (names.size() >= cap)
            break;
        names.push_back(fan_name);
    }
    fans["names"] = std::move(names);

    return fans;
}

nlohmann::json TelemetryManager::build_hw_sensors_section(const helix::PrinterDiscovery& hw) {
    json sensors;
    sensors["filament"] = static_cast<int>(helix::FilamentSensorManager::instance().sensor_count());
    sensors["load_cell"] =
        static_cast<int>(helix::sensors::LoadCellManager::instance().sensor_count());
    sensors["temperature_extra"] =
        static_cast<int>(helix::sensors::TemperatureSensorManager::instance().sensor_count());
    sensors["accel"] =
        static_cast<int>(helix::sensors::AccelSensorManager::instance().sensor_count());

    // Name-level data for printer detection analysis
    constexpr size_t cap = 200;
    json temp_names = json::array();
    for (const auto& name : hw.sensors()) {
        if (temp_names.size() >= cap)
            break;
        temp_names.push_back(name);
    }
    sensors["temperature_names"] = std::move(temp_names);

    json fil_names = json::array();
    for (const auto& name : hw.filament_sensor_names()) {
        if (fil_names.size() >= cap)
            break;
        fil_names.push_back(name);
    }
    sensors["filament_names"] = std::move(fil_names);

    return sensors;
}

nlohmann::json TelemetryManager::build_hw_probe_section(const helix::PrinterDiscovery& hw) {
    json probe;
    probe["has_probe"] = hw.has_probe();
    probe["has_bed_mesh"] = hw.has_bed_mesh();
    probe["has_qgl"] = hw.has_qgl();
    probe["has_z_tilt"] = hw.has_z_tilt();
    probe["has_screws_tilt"] = hw.has_screws_tilt();
    return probe;
}

nlohmann::json TelemetryManager::build_hw_capabilities_section(const helix::PrinterDiscovery& hw) {
    json capabilities;
    capabilities["has_chamber"] = hw.supports_chamber();
    capabilities["has_accelerometer"] = hw.has_accelerometer();
    capabilities["has_firmware_retraction"] = hw.has_firmware_retraction();
    capabilities["has_exclude_object"] = hw.has_exclude_object();
    capabilities["has_timelapse"] = hw.has_timelapse();
    capabilities["has_klippain_shaketune"] = hw.has_klippain_shaketune();
    capabilities["has_speaker"] = hw.has_speaker();
    return capabilities;
}

nlohmann::json TelemetryManager::build_hw_ams_section(const helix::PrinterDiscovery& hw) const {
    json ams;
    ams["type"] = ams_type_telemetry_slug(hw.mmu_type());
    ams["unit_count"] = lv_subject_get_int(AmsState::instance().get_backend_count_subject());
    // Bays that exist: the slot-count subject is the index span, which counts a
    // box held at its address while off the bus.
    AmsBackend* ams_backend = AmsState::instance().get_backend();
    ams["total_slots"] = ams_backend ? ams_backend->get_system_info().present_slot_count() : 0;
    return ams;
}

nlohmann::json TelemetryManager::build_hw_macros_section(const helix::PrinterDiscovery& hw) {
    json macros;
    macros["total_count"] = static_cast<int>(hw.macros().size());
    macros["has_helix_macros"] = !hw.helix_macros().empty();
    macros["has_print_start"] = hw.has_macro("PRINT_START");
    // Each flag reports what PrinterDiscovery's macro scan matched (name tables in
    // include/macro_patterns.h and the scan itself), so telemetry never spells names.
    macros["has_nozzle_clean"] = hw.has_nozzle_clean_macro();
    macros["has_heat_soak"] = hw.has_heat_soak_macro();
    macros["has_purge_line"] = hw.has_purge_line_macro();
    macros["led_macro_count"] = static_cast<int>(hw.led_macros().size());

    // Name-level data for printer detection analysis. Sorted, so the report and
    // which names the cap keeps do not depend on the set's hash order.
    std::vector<std::string> sorted(hw.macros().begin(), hw.macros().end());
    std::sort(sorted.begin(), sorted.end());
    constexpr size_t cap = 200;
    if (sorted.size() > cap)
        sorted.resize(cap);
    macros["names"] = sorted;

    return macros;
}

nlohmann::json TelemetryManager::build_hardware_profile_event() const {
    json event;
    stamp_envelope(event);
    event["event"] = "hardware_profile";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();

    try {
        // printer section
        json printer;
        add_detected_model(printer);

        // Moonraker topology
        // Whether HelixScreen runs on the printer or drives it over the network.
        // Omitted, never guessed, when no URL is known: absent has to stay
        // distinguishable from a measured "remote".
        if (auto* topology_api = get_moonraker_api()) {
            if (auto is_local = classify_moonraker_locality(topology_api->get_websocket_url())) {
                event["moonraker_is_local"] = *is_local;
            }
        }

        auto* client = get_moonraker_client();
        if (client) {
            const auto& hw = client->hardware();

            if (!hw.kinematics().empty()) {
                printer["kinematics"] = hw.kinematics();
            }
            event["printer"] = printer;

            auto* detect_api = get_moonraker_api();
            event["detection"] = build_detection_section(detect_api ? detect_api->hardware() : hw);

            // mcus section
            json mcus;
            mcus["primary"] = hw.mcu();
            mcus["count"] = static_cast<int>(hw.mcu_list().empty() ? (hw.mcu().empty() ? 0 : 1)
                                                                   : hw.mcu_list().size());
            if (!hw.mcu_list().empty()) {
                mcus["chips"] = json(hw.mcu_list());
            }
            event["mcus"] = mcus;

            // build_volume section
            // Read from IMoonrakerAPI (not client): the build volume a later
            // configfile read sets lands in the main thread's discovery only
            auto* api = get_moonraker_api();
            BuildVolume bv = api ? api->hardware().build_volume() : hw.build_volume();
            PrinterDetector::apply_nominal_build_volume(
                get_printer_state().profile_state().printer_type(), bv);
            if (bv.x_max > 0 && bv.y_max > 0) {
                json build_volume;
                build_volume["x_mm"] = static_cast<int>(bv.printable_x());
                build_volume["y_mm"] = static_cast<int>(bv.printable_y());
                build_volume["z_mm"] = static_cast<int>(bv.printable_z());
                event["build_volume"] = build_volume;
            }

            // extruders section
            // The same tool count the session event's extruder_count
            // reports, through the same counter.
            json extruders;
            extruders["count"] = static_cast<int>(helix::count_extruder_names(hw.heaters()));
            extruders["has_chamber_heater"] = hw.has_chamber_heater();
            extruders["has_heater_bed"] = hw.has_heater_bed();
            event["extruders"] = extruders;

            event["fans"] = build_hw_fans_section(hw);

            // steppers section
            json steppers;
            steppers["count"] = static_cast<int>(hw.steppers().size());
            json stepper_names = json::array();
            constexpr size_t stepper_cap = 200;
            for (const auto& name : hw.steppers()) {
                if (stepper_names.size() >= stepper_cap)
                    break;
                stepper_names.push_back(name);
            }
            steppers["names"] = std::move(stepper_names);
            event["steppers"] = steppers;

            // leds section
            json leds;
            leds["count"] = static_cast<int>(hw.leds().size());
            leds["has_led_effects"] = hw.has_led_effects();
            json led_names = json::array();
            constexpr size_t led_cap = 200;
            for (const auto& name : hw.leds()) {
                if (led_names.size() >= led_cap)
                    break;
                led_names.push_back(name);
            }
            leds["names"] = std::move(led_names);
            event["leds"] = leds;

            event["sensors"] = build_hw_sensors_section(hw);
            event["probe"] = build_hw_probe_section(hw);
            event["capabilities"] = build_hw_capabilities_section(hw);

            // ams section (only if MMU detected)
            if (hw.mmu_type() != AmsType::NONE) {
                event["ams"] = build_hw_ams_section(hw);
            }

            // tools section
            json tools;
            tools["count"] = ToolState::instance().tool_count();
            tools["is_multi_tool"] = ToolState::instance().is_multi_tool();
            event["tools"] = tools;

            event["macros"] = build_hw_macros_section(hw);

            // Full Klipper object list for detection analysis
            json objects = json::array();
            constexpr size_t obj_cap = 500;
            for (const auto& obj : hw.printer_objects()) {
                if (objects.size() >= obj_cap)
                    break;
                objects.push_back(obj);
            }
            event["printer_objects"] = std::move(objects);
        } else {
            event["printer"] = printer;
        }

        // plugins section
        json plugins;
        plugins["helix_plugin_installed"] =
            get_printer_state().plugin_status_state().service_has_helix_plugin();
        event["plugins"] = plugins;

        // display_backend
        if (auto* dm = DisplayManager::instance()) {
            if (auto* backend = dm->backend()) {
                event["display_backend"] = display_backend_type_to_string(backend->type());
            }
        }

    } catch (const std::exception& e) {
        spdlog::warn("[TelemetryManager] Error building hardware profile: {}", e.what());
    }

    return event;
}

nlohmann::json TelemetryManager::build_settings_snapshot_event() const {
    json event;
    stamp_envelope(event);
    event["event"] = "settings_snapshot";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();

    const auto& active_theme = helix::active_theme();
    bool dark_mode = DisplaySettingsManager::instance().get_dark_mode();
    // theme_name: full theme identifier e.g. "Nord (Dark)", "Catppuccin (Light)"
    event["theme_name"] = active_theme.name + (dark_mode ? " (Dark)" : " (Light)");
    event["theme"] = dark_mode ? "dark" : "light";
    event["brightness_pct"] = DisplaySettingsManager::instance().get_brightness();
    event["screensaver_timeout_sec"] = DisplaySettingsManager::instance().get_display_dim_sec();
    event["screen_blank_timeout_sec"] = DisplaySettingsManager::instance().get_display_sleep_sec();
    const auto& display = DisplaySettingsManager::instance();
    event["screensaver_type"] = display.screensaver_enabled()
                                    ? helix::ui::screensaver_name(static_cast<ScreensaverType>(
                                          display.get_screensaver_type()))
                                    : helix::ui::kScreensaverOffName;
    event["locale"] = SystemSettingsManager::instance().get_language();
    event["sound_enabled"] = AudioSettingsManager::instance().get_sounds_enabled();
    event["auto_update_channel"] = SystemSettingsManager::instance().get_update_channel();
    event["animations_enabled"] = DisplaySettingsManager::instance().get_animations_enabled();
    event["time_format"] =
        DisplaySettingsManager::instance().get_time_format() == TimeFormat::HOUR_12 ? "12h" : "24h";

    // Adoption flags with no overlay or widget visit to derive them from.
    event["spoolman_configured"] = get_printer_state().is_spoolman_available();
    event["theme_changed"] = active_theme.filename != helix::kDefaultTheme;
    auto* cfg = Config::get_instance();
    event["multi_printer"] = cfg && cfg->get_printer_ids().size() > 1;

    // Home widget placement snapshot
    try {
        json widgets = json::array();
        auto& widget_config = helix::cached_panel_widget_config("home");
        for (const auto& page : widget_config.pages()) {
            for (const auto& entry : page.widgets) {
                if (entry.enabled) {
                    widgets.push_back(home_widget_key(strip_instance_suffix(entry.id)));
                }
            }
        }
        event["home_widgets"] = widgets;
    } catch (const std::exception& e) {
        spdlog::debug("[TelemetryManager] Failed to snapshot home widgets: {}", e.what());
    }

    return event;
}
