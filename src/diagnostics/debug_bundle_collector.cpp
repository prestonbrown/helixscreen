// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/debug_bundle_collector.h"

#include "app_globals.h"
#include "core/data_root_resolver.h"
#include "core/http_executor.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "debug_bundle_collector_internal.h"
#include "freeze_report.h"
#include "helix_version.h"
#include "json_utils.h"
#include "memory_monitor.h"
#include "platform_info.h"
#include "platform_table.h"
#include "power_loss_sensor.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "printer_versions_state.h"
#include "system/bundle_send_limiter.h"
#include "system/bundle_timeline.h"
#include "system/crash_history.h"
#include "system/crash_record.h"
#include "system/diag_upload_gate.h"
#include "system/diagnostics.h"
#include "system/helix_paths.h"
#include "system/ingest_client.h"
#include "system/log_collector.h"
#include "system/telemetry_manager.h"
#include "system/text_sanitizer.h"
#include "system/update_checker.h"
#include "touch_calibration_wrapper.h"
#include "wifi_link_monitor.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <zlib.h>

using json = nlohmann::json;
namespace helix {

using debug_bundle_collector_detail::read_uptime_s;

namespace {

/// The timeline of the bundle run on this thread, so collect() adds its steps
/// to the same record as the dump, gzip and upload that follow it.
BundleTimeline*& active_timeline() {
    thread_local BundleTimeline* timeline = nullptr;
    return timeline;
}
} // namespace

// Main collect

json DebugBundleCollector::collect(const BundleOptions& options) {
    json bundle;
    BundleTimeline local_timeline;
    BundleTimeline& tl = active_timeline() ? *active_timeline() : local_timeline;

    bundle["version"] = HELIX_VERSION;
    // The commit the binary was built from: scripts/debug-bundle.sh flags one
    // our repo does not have as a fork build.
    bundle["git_hash"] = helix_git_hash();

    // Compile-time channel marker: the endpoint rejects or flags bundles whose
    // client was not built to upload (prestonbrown/helixscreen#1410). Always
    // present so "old client" and "fork client" are the same server-side test.
    bundle["diag_upload_marked"] = diag::marked_build();

    if (!options.user_note.empty()) {
        bundle["user_note"] = sanitize_value(options.user_note, /*free_text=*/true);
    }

    auto now = std::chrono::system_clock::now();
    auto time_t_now = std::chrono::system_clock::to_time_t(now);
    char time_buf[64];
    std::tm tm_buf{};
    gmtime_r(&time_t_now, &tm_buf);
    std::strftime(time_buf, sizeof(time_buf), "%Y-%m-%dT%H:%M:%SZ", &tm_buf);
    bundle["timestamp"] = time_buf;

    // One evaluation feeds both `system` and `diagnostics`, so the sections
    // cannot disagree about the machine. collect() is stat() and small /proc
    // reads; the default-constructed fallback degrades exactly the two
    // sections it feeds if it ever throws.
    diagnostics::Diagnostics diag;
    try {
        diag = diagnostics::collect();
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect diagnostics: {}", e.what());
    }

    tl.mark("diagnostics");

    try {
        bundle["system"] = collect_system_info(
            diag, helix::diag::collect_host_census("", options.printer.print_active));
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect system info: {}", e.what());
        bundle["system"] = json{{"error", e.what()}};
    }

    tl.mark("system");

    // The resolved layout. A sibling of `system` rather than a nesting of it:
    // `system` answers what the machine is, this answers where this process put
    // everything on it, which is the half an overridden box makes unguessable.
    try {
        bundle["diagnostics"] = build_diagnostics_info(diag);
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect diagnostics: {}", e.what());
        bundle["diagnostics"] = json{{"error", e.what()}};
    }

    tl.mark("diagnostics_info");

    // Why the in-app updater is (or isn't) usable on this device. Kept as a
    // top-level sibling of `system` because the answer to "cannot update" is a
    // handful of specific predicates, not general host facts.
    try {
        bundle["update"] = collect_update_info();
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect update info: {}", e.what());
        bundle["update"] = json{{"error", e.what()}};
    }

    tl.mark("update");

    try {
        // Only upload_async() may fill options.printer: it captures on the main
        // thread, and this runs on the slow lane where PrinterState is not safe
        // to read. An uncaptured snapshot renders as an empty section.
        bundle["printer"] = options.ui_unavailable.empty()
                                ? collect_printer_info(options.printer)
                                : json{{"unavailable", options.ui_unavailable}};
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect printer info: {}", e.what());
        bundle["printer"] = json{{"error", e.what()}};
    }

    tl.mark("printer");

    // Sanitized like klipper_log/moonraker_log below. This is defence in depth,
    // not the primary control: it catches MACs, tokens and emails, but an SSID
    // is an arbitrary string no regex can recognise, so SSIDs are kept out of
    // the ring at the log call site instead (see include/core/log_redact.h).
    try {
        auto log_tail = collect_log_tail();
        if (!log_tail.empty()) {
            bundle["log_tail"] = log_tail;
        }
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect log tail: {}", e.what());
    }

    tl.mark("log_tail");

    // Link telemetry only (frequency, RSSI, quality, retry counters): no SSID,
    // BSSID or MAC may enter this section.
    bundle["network"] = helix::WifiLinkMonitor::instance().to_json();

    if (!options.ui_unavailable.empty()) {
        bundle["ui_perf"] = json{{"unavailable", options.ui_unavailable}};
    } else if (!options.ui_perf_json.empty()) {
        json ui_perf = json::parse(options.ui_perf_json, nullptr, false);
        if (!ui_perf.is_discarded()) {
            bundle["ui_perf"] = std::move(ui_perf);
        }
    }

    tl.mark("network_ui_perf");

    // log_meta records the active sink target, the persistent level, and whether
    // the log_tail came from the live ring buffer or the on-disk cascade — so a
    // future reader knows whether debug detail was even being captured.
    try {
        bundle["log_meta"] = collect_log_meta();
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect log meta: {}", e.what());
    }

    tl.mark("log_meta");

    // The launcher records every helix-screen exit code; the app's own log
    // cannot outlive the process it describes.
    try {
        auto launcher_log = collect_launcher_log(
            options.log_locator ? options.log_locator("launcher.log")
                                : helix::logs::launcher_log_paths(diag.paths.install_root));
        if (!launcher_log.empty()) {
            bundle["launcher_log"] = launcher_log;
        }
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect launcher log: {}", e.what());
    }

    tl.mark("launcher_log");

    // Crash data: report text, history, and device ID for R2 cross-referencing.
    // Use the canonical resolver so we look in the same directory CrashReporter
    // wrote to (honors $HELIX_CONFIG_DIR set by ZMOD/RatOS/etc.).
    try {
        const std::string config_dir = helix::get_user_config_dir();

        auto crash_report = collect_crash_report_txt(config_dir);
        if (!crash_report.empty()) {
            bundle["crash_report"] = crash_report;
        }

        // The raw crash record, while it still exists: the reporter rotates
        // crash.txt after reporting it on the next boot, so a bundle uploaded
        // before that still carries it.
        const std::string raw_crash_txt = find_crash_txt(config_dir);
        if (!raw_crash_txt.empty()) {
            std::string crash_txt = sanitize_text_block(raw_crash_txt);
            if (auto report = take_kill_oom_report(crash_txt); !report.empty()) {
                bundle["kill_oom_report"] = report;
            }
            bundle["crash_txt"] = crash_txt;
            // The dead run's own log: this process's ring starts after it, and on a
            // syslog or journal target the lines before the death survive only there.
            // Its boot comes from the record's boot_id, read before sanitizing.
            const auto now = static_cast<long long>(std::time(nullptr));
            const double uptime = read_uptime_s();
            const std::string record_boot = helix::crash_record::record_boot_id(raw_crash_txt);
            const auto where = helix::logs::dead_run_boot(
                record_boot,
                helix::crash_record::record_boot_id(helix::crash_record::boot_id_line()),
                crash_record_epoch(raw_crash_txt), now, uptime);
            const long long boot_epoch = uptime >= 0 ? now - static_cast<long long>(uptime) : -1;
            auto previous = helix::logs::tail_previous_runs(kPreviousRunLogMaxLines, where,
                                                            record_boot, boot_epoch);
            if (!previous.empty()) {
                bundle["previous_run_log"] = sanitize_text_block(previous);
            }
        }

        // Where the UI was stuck the last time it froze, maybe right now.
        const std::string freeze = helix::freeze_report::load();
        if (!freeze.empty()) {
            bundle["freeze_report"] = sanitize_text_block(freeze);
        }

        auto crash_history = CrashHistory::instance().to_json();
        if (!crash_history.empty()) {
            bundle["crash_history"] = sanitize_json(crash_history);
        }

        auto device_id = collect_device_id(TelemetryManager::instance().get_device_id_path());
        if (!device_id.empty()) {
            bundle["device_id"] = device_id;
        }
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect crash data: {}", e.what());
    }

    tl.mark("crash_data");

    try {
        bundle["touch"] = collect_touch_info();
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect touch info: {}", e.what());
        bundle["touch"] = json{{"error", e.what()}};
    }

    tl.mark("touch");

    try {
        bundle["settings"] = collect_sanitized_settings();
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect settings: {}", e.what());
        bundle["settings"] = json{{"error", e.what()}};
    }

    tl.mark("settings");

    // Read once: the moonraker and filament_system sections both select from it.
    const json object_list = fetch_object_list(get_moonraker_url());

    tl.mark("object_list");

    try {
        bundle["moonraker"] = collect_moonraker_info(options.printer, object_list);
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect moonraker info: {}", e.what());
        bundle["moonraker"] = json{{"error", e.what()}};
    }

    tl.mark("moonraker");

    // Always, not only when the REST calls failed: knowing Moonraker was up AND
    // where it was bound is the control case that makes the down-case readable.
    try {
        bundle["moonraker_local"] = collect_moonraker_local_probe();
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to probe local moonraker: {}", e.what());
        bundle["moonraker_local"] = json{{"error", e.what()}};
    }

    tl.mark("moonraker_local");

    // A daemon that exited on its own leaves no trace in its log; the kernel
    // says whether it was OOM-killed or crashed.
    try {
        bundle["kernel_log"] = collect_kernel_log();
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect kernel log: {}", e.what());
        bundle["kernel_log"] = json{{"error", e.what()}};
    }

    tl.mark("kernel_log");

    try {
        bundle["filament_system"] = collect_filament_system_info(object_list);
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect filament system info: {}", e.what());
        bundle["filament_system"] = json{{"error", e.what()}};
    }

    tl.mark("filament_system");

    try {
        auto platform_files = collect_platform_files();
        if (!platform_files.empty()) {
            bundle["platform_files"] = platform_files;
        }
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect platform files: {}", e.what());
        bundle["platform_files"] = json{{"error", e.what()}};
    }

    tl.mark("platform_files");

    try {
        auto printer_config = collect_printer_config();
        if (!printer_config.empty()) {
            bundle["printer_config"] = printer_config;
        }
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect printer config: {}", e.what());
        bundle["printer_config"] = json{{"error", e.what()}};
    }

    tl.mark("printer_config");

    try {
        json plugin_response;
        if (options.printer.journal_from_plugin) {
            plugin_response = moonraker_get(get_moonraker_url(), "/server/helix/journal?limit=500");
        }
        bundle["event_journal"] =
            build_event_journal(options.printer.journal_from_plugin, plugin_response,
                                LocalEventJournal::instance().snapshot());
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect event journal: {}", e.what());
        bundle["event_journal"] = json{{"error", e.what()}};
    }

    tl.mark("event_journal");

    std::string klipper_log;
    LogOrigin klipper_origin;
    if (options.include_klipper_logs) {
        try {
            klipper_log = collect_klipper_log_tail(8000, &klipper_origin, options.log_locator);
        } catch (const std::exception& e) {
            spdlog::warn("[DebugBundle] Failed to collect klipper log: {}", e.what());
        }
    }

    tl.mark("klipper_log", klipper_log.size());

    std::string moonraker_log;
    if (options.include_moonraker_logs) {
        try {
            moonraker_log = collect_moonraker_log_tail(8000, options.log_locator);
            if (!moonraker_log.empty()) {
                bundle["moonraker_log"] = moonraker_log;
            }
        } catch (const std::exception& e) {
            spdlog::warn("[DebugBundle] Failed to collect moonraker log: {}", e.what());
        }
    }

    tl.mark("moonraker_log", moonraker_log.size());

    // A klippy.log tail is only evidence if it covers the running Klippy: a
    // file last written before Klippy's latest connection is some earlier
    // session's, and says so at its top.
    if (!klipper_log.empty()) {
        try {
            std::string from;
            const std::time_t connected = klippy_connected_for_bundle(
                moonraker_log, LocalEventJournal::instance().snapshot(),
                options.log_locator || moonraker_on_this_host(), std::time(nullptr), &from);
            json meta = assess_klipper_log(klipper_origin, last_klippy_log_stamp(klipper_log),
                                           connected, from);
            const std::string banner = stale_klipper_log_banner(meta);
            if (!banner.empty())
                klipper_log = banner + "\n" + klipper_log;
            bundle["klipper_log_meta"] = std::move(meta);
        } catch (const std::exception& e) {
            spdlog::warn("[DebugBundle] Failed to assess klipper log: {}", e.what());
        }
        bundle["klipper_log"] = klipper_log;
    }
    tl.mark("klipper_log_meta");

    return bundle;
}

// System info

json DebugBundleCollector::collect_touch_info() {
    TouchRangeDiagnostics diag;
    get_touch_range_diagnostics(diag);
    return build_touch_info(diag);
}

json DebugBundleCollector::build_touch_info(const TouchRangeDiagnostics& diag) {
    json touch;
    touch["available"] = diag.available;
    if (!diag.available) {
        // Nothing else, deliberately. A wall of zeroes here reads as "the panel
        // emits (0,0) and is declared 0..0", which is a different (and wrong)
        // finding from "this build has no evdev digitizer to look at".
        touch["reason"] = diag.unavailable_reason.empty() ? "unknown" : diag.unavailable_reason;
        return touch;
    }

    const TouchPipelineInfo& pipe = diag.pipeline;
    touch["device"] = json{{"name", sanitize_value(pipe.device_name)},
                           {"path", sanitize_value(pipe.device_path)},
                           {"driver", pipe.driver}};

    touch["declared_abs"] =
        json{{"valid", pipe.declared_valid}, {"mt_fallback", pipe.declared_mt_fallback},
             {"min_x", pipe.declared_min_x}, {"max_x", pipe.declared_max_x},
             {"min_y", pipe.declared_min_y}, {"max_y", pipe.declared_max_y}};

    touch["configured"] = json{{"valid", pipe.configured_valid},
                               {"source", touch_range_source_name(pipe.source)},
                               {"swap_axes", pipe.swap_axes},
                               {"min_x", pipe.min_x},
                               {"max_x", pipe.max_x},
                               {"min_y", pipe.min_y},
                               {"max_y", pipe.max_y}};

    // The sample count is not decoration. "observed 13..470 against a declared
    // 0..272" is proof after three readings and still proof after three hundred,
    // but a NARROW observed span means nothing at all after three, and the reader
    // cannot tell those apart without it.
    touch["observed"] = json{{"distinct_samples", diag.observed.distinct_samples},
                             {"min_x", diag.observed.min_x},
                             {"max_x", diag.observed.max_x},
                             {"min_y", diag.observed.min_y},
                             {"max_y", diag.observed.max_y}};

    const TouchRangeViolation violation = touch_range_violation(diag.observed, pipe);
    touch["out_of_range"] = json{{"x", violation.x}, {"y", violation.y}};

    // Reported, never judged - see touch_axis_span_ratio().
    const TouchObservedExtremes seen =
        touch_observed_in_configured_axes(diag.observed, pipe.swap_axes);
    touch["span_ratio"] =
        json{{"x", touch_axis_span_ratio(seen.min_x, seen.max_x, pipe.min_x, pipe.max_x)},
             {"y", touch_axis_span_ratio(seen.min_y, seen.max_y, pipe.min_y, pipe.max_y)}};

    json stored = json{{"valid", pipe.stored.valid}};
    if (pipe.stored.valid) {
        stored["swap_axes"] = pipe.stored.swap_axes;
        stored["min_x"] = pipe.stored.min_x;
        stored["max_x"] = pipe.stored.max_x;
        stored["min_y"] = pipe.stored.min_y;
        stored["max_y"] = pipe.stored.max_y;
        stored["capture_rotation"] = pipe.stored.capture_rotation;
    }
    touch["stored_range"] = stored;
    touch["affine_valid"] = diag.affine_valid;

    // Absent rather than zero when no calibration completed this session: a 0.0
    // ratio reads as a total collapse of the touch span.
    if (diag.span_check_seen) {
        touch["span_check"] = json{{"x", diag.span_check_x}, {"y", diag.span_check_y}};
    }
    return touch;
}

std::string DebugBundleCollector::redact_mac_interface_name(const std::string& name) {
    // systemd's MAC-based names: "enx" or "wlx" and the adapter's 12 hex digits.
    if (name.size() != 15 || (name.compare(0, 3, "enx") != 0 && name.compare(0, 3, "wlx") != 0))
        return name;
    for (size_t i = 3; i < name.size(); ++i) {
        if (!std::isxdigit(static_cast<unsigned char>(name[i])))
            return name;
    }
    return name.substr(0, 3) + "[MAC]";
}

json DebugBundleCollector::collect_system_info(const diagnostics::Diagnostics& diag,
                                               const helix::diag::HostCensus& census) {
    json sys;

    sys["platform"] = diag.identity.platform_key;
    sys["host_arch"] = diag.identity.host_arch;
    sys["total_ram_mb"] = diag.machine.mem_total_kb / 1024;
    sys["cpu_cores"] = diag.machine.cpu_cores;
    sys["uptime_seconds"] = static_cast<int>(diag.machine.uptime_seconds);

    if (!census.os_pretty_name.empty()) {
        sys["os_pretty_name"] = sanitize_value(census.os_pretty_name);
    }
    // Absent, not empty, where systemd gave no answer: an empty list would
    // claim nothing failed on a box that cannot say.
    if (census.failed_units) {
        json units = json::array();
        for (const auto& unit : *census.failed_units) {
            units.push_back(sanitize_value(unit));
        }
        sys["failed_units"] = std::move(units);
    }
    json procs = json::array();
    for (const auto& proc : census.processes) {
        json reasons = json::array();
        for (const auto& reason : proc.reasons) {
            reasons.push_back(sanitize_value(reason));
        }
        procs.push_back(
            json{{"pid", proc.pid}, {"name", sanitize_value(proc.name)}, {"why", reasons}});
    }
    sys["display_processes"] = std::move(procs);
    // How fragmented memory is, as the kernel's allocator sees it, so a bundle
    // taken with no OOM to report can still explain one. Tables of numbers
    // through the scrubber like every other text section; absent, not empty,
    // where the host did not let the screen read them.
    if (!census.buddyinfo.empty())
        sys["buddyinfo"] = sanitize_text_block(census.buddyinfo);
    if (!census.pagetypeinfo.empty())
        sys["pagetypeinfo"] = sanitize_text_block(census.pagetypeinfo);
    else if (!census.pagetypeinfo_skipped.empty())
        sys["pagetypeinfo"] = "skipped: " + sanitize_value(census.pagetypeinfo_skipped);
    if (census.min_free_kbytes >= 0)
        sys["min_free_kbytes"] = census.min_free_kbytes;
    // Which driver backs each interface: a USB NIC's receive-buffer refill is one
    // of the kernel allocations that invokes the OOM killer on a fragmented box.
    if (!census.net_interfaces.empty()) {
        json nics = json::array();
        for (const auto& nic : census.net_interfaces) {
            json entry{{"name", sanitize_value(redact_mac_interface_name(nic.name))}};
            if (!nic.driver.empty())
                entry["driver"] = sanitize_value(nic.driver);
            if (!nic.usb_product.empty())
                entry["usb_product"] = sanitize_value(nic.usb_product);
            nics.push_back(std::move(entry));
        }
        sys["net_interfaces"] = std::move(nics);
    }

    return sys;
}

json DebugBundleCollector::build_diagnostics_info(const diagnostics::Diagnostics& diag) {
    json out;

    // A path carries the account name it sits under and the Moonraker URL is an
    // address, so both leave through sanitize_value().
    out["paths"] = json{
        {"install_root", sanitize_value(diag.paths.install_root)},
        {"config_dir", sanitize_value(diag.paths.config_dir)},
        {"settings_file", sanitize_value(diag.paths.settings_file)},
        {"cache_dir", sanitize_value(diag.paths.cache_dir)},
        {"cache_tier", diag.paths.cache_tier},
        {"state_dir", sanitize_value(diag.paths.state_dir)},
        {"log_file", sanitize_value(diag.paths.log_file)},
        {"updater_staging_dir", sanitize_value(diag.paths.updater_staging_dir)},
    };

    out["identity"] = json{
        {"platform_key", diag.identity.platform_key},
        {"board", diag.identity.board},
        {"mod_flavor", diag.identity.mod_flavor},
        {"printer_model", diag.identity.printer_model},
        {"host_arch", diag.identity.host_arch},
    };

    out["machine"] = json{
        {"cpu_model", sanitize_value(diag.machine.cpu_model)},
        {"cpu_cores", diag.machine.cpu_cores},
        {"mem_total_kb", diag.machine.mem_total_kb},
        {"mem_available_kb", diag.machine.mem_available_kb},
        {"uptime_seconds", static_cast<int64_t>(diag.machine.uptime_seconds)},
        {"loadavg", diag.machine.loadavg},
        {"kernel_release", sanitize_value(diag.machine.kernel_release)},
        {"kernel_arch", diag.machine.kernel_arch},
    };

    out["log"] = json{
        {"destination", sanitize_value(diag.log.destination)},
        {"level", diag.log.level},
        {"file", sanitize_value(diag.log.file)},
    };

    out["moonraker_url"] = sanitize_value(diag.moonraker_url);

    return out;
}

// Update diagnostics

// Readable name for the last check's status. The raw enum ordinal means nothing
// to a human reading a bundle or to the dashboard rendering it.
static const char* update_status_name(UpdateChecker::Status status) {
    switch (status) {
    case UpdateChecker::Status::Idle:
        return "idle";
    case UpdateChecker::Status::Checking:
        return "checking";
    case UpdateChecker::Status::UpdateAvailable:
        return "update_available";
    case UpdateChecker::Status::UpToDate:
        return "up_to_date";
    case UpdateChecker::Status::Error:
        return "error";
    }
    return "unknown";
}

json DebugBundleCollector::build_update_info(const UpdateDiagnostics& diag) {
    json upd;

    // install_root is a filesystem path and can embed a username
    // (/home/pi/helixscreen). It goes through sanitize_value() like every other
    // string that leaves the machine, which catches credential/email/MAC shapes
    // but deliberately leaves the directory layout intact: WHICH root the app
    // installed into is the entire diagnostic value of this field, and the same
    // path already appears verbatim throughout log_tail and crash_report.
    upd["install_root"] = sanitize_value(diag.install_root);

    // The predicates the update UI actually gates on. `suppressed` is the one
    // that decides whether the "Check for Updates" / "Install Update" rows
    // exist at all (show_update_settings = !update_checks_suppressed()); the
    // rest say which cause fired.
    //
    // The two writability terms are reported separately from self_update_supported
    // (their OR with root escalation) because each names a different update route
    // and a different fix. parent writable → install.sh takes the atomic swap;
    // only the root writable → it takes the in-place replacement; neither, with
    // self_update_supported still true → it is leaning on sudo, which the shipped
    // systemd unit forbids (NoNewPrivileges=true); neither, with
    // self_update_supported false → genuinely read-only, and the user needs to
    // re-run the installer rather than wait for the in-app updater.
    upd["install_parent_writable"] = diag.install_parent_writable;
    upd["install_root_writable"] = diag.install_root_writable;
    upd["self_update_supported"] = diag.self_update_supported;
    upd["externally_managed"] = diag.externally_managed;
    upd["suppressed"] =
        compute_update_install_suppressed(diag.externally_managed, diag.self_update_supported);

    // These two come from UpdateChecker's main-thread config snapshot, which is
    // empty until init() runs. Report that as "unknown" rather than "" so a
    // bundle reader can tell "updater never initialised" from "channel is
    // stable" — an empty string reads like a failed lookup either way.
    upd["channel"] = diag.channel.empty() ? "unknown" : diag.channel;
    upd["r2_base_url"] =
        diag.r2_base_url.empty() ? std::string("unknown") : sanitize_value(diag.r2_base_url);
    upd["last_check_status"] = diag.last_check_status;
    upd["platform_asset_name"] = diag.platform_asset_name;

    if (!diag.available_version.empty()) {
        upd["available_version"] = diag.available_version;
    }
    if (!diag.last_check_error.empty()) {
        upd["last_check_error"] = sanitize_value(diag.last_check_error);
    }

    return upd;
}

json DebugBundleCollector::collect_update_info() {
    UpdateDiagnostics diag;

    diag.install_root = app_get_install_root();
    // Probe the two writability terms directly rather than through
    // compute_self_update_supported(): that function ORs them together (plus
    // escalation), so routing either one through it reports the OR under a name
    // that promises one term. Which term is open decides which update route
    // install.sh will take, and that is the whole diagnostic value here.
    if (!diag.install_root.empty()) {
        const std::string parent = std::filesystem::path(diag.install_root).parent_path().string();
        diag.install_parent_writable = !parent.empty() && helix::paths::is_writable_dir(parent);
        diag.install_root_writable = helix::paths::is_writable_dir(diag.install_root);
    }
    diag.self_update_supported = self_update_supported();
    diag.externally_managed = updates_externally_managed();

    // upload_async() collects on HttpExecutor::slow(), so nothing here may touch
    // LVGL or Config. get_status() is atomic; get_cached_update(),
    // get_error_message() and config_snapshot() copy under UpdateChecker's own
    // mutex; platform_asset_name() is pure. The channel and manifest URL come
    // from the snapshot rather than get_channel()/effective_r2_base_url()
    // because those two read Config, which is main-thread-only (config.h).
    const auto& checker = UpdateChecker::instance();
    const auto snapshot = checker.config_snapshot();
    diag.channel = snapshot.channel;
    diag.r2_base_url = snapshot.r2_base_url;
    diag.last_check_status = update_status_name(checker.get_status());
    diag.platform_asset_name = UpdateChecker::platform_asset_name();

    if (auto cached = checker.get_cached_update()) {
        diag.available_version = cached->version;
    }
    diag.last_check_error = checker.get_error_message();

    return build_update_info(diag);
}

// Printer info

PrinterSnapshot DebugBundleCollector::snapshot_printer_state() {
    PrinterSnapshot snap;
    try {
        auto& ps = get_printer_state();

        // Copy, do not bind: profile_state().printer_type() returns a reference to
        // a member that a printer-type change reassigns without a mutex.
        snap.model = ps.profile_state().printer_type();

        // The raw string, not the display subject: the subject localizes
        // placeholder versions ("?"/"unknown" from some vendor forks) into a
        // translated label, which tells a bundle reader nothing about what
        // the host actually reported.
        if (!ps.versions_state().get_klipper_version_raw().empty()) {
            snap.klipper_version = ps.versions_state().get_klipper_version_raw();
        }
        if (auto* conn_subj = ps.network_state().get_printer_connection_state_subject())
            snap.connection_state = lv_subject_get_int(conn_subj);
        if (auto* klippy_subj = ps.network_state().get_klippy_state_subject())
            snap.klippy_state = lv_subject_get_int(klippy_subj);
        snap.klippy_state_reported = ps.network_state().klippy_state_reported();

        // Discovery is read here with the subjects, on the main thread, so the
        // worker never races a re-discovery reassigning it.
        snap.mains_status_objects = helix::power_loss::required_status_objects(ps.get_discovery());
        snap.journal_from_plugin =
            decide_journal_source(ps.plugin_status_state().plugin_feature(
                                      kJournalFeatureName, kJournalFeatureMinVersion))
                .source == JournalSource::Plugin;
        snap.print_active = job_holds_machine(ps.print_state().get_print_lifecycle());

        snap.captured = true;
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] Failed to snapshot printer state: {}", e.what());
    }
    return snap;
}

std::string DebugBundleCollector::platform_model_for(const platform::Info* platform,
                                                     board::Board board) {
    if (platform == nullptr || !platform->has_printer_hardware) {
        return {};
    }
    // The unified MIPS and armv7 rows name a board family, not hardware; the mismatch
    // check against the user's printer model needs the actual board.
    const std::string key = platform->key;
    if (key == "mips" || key == "armv7") {
        return board::info(board).display_name;
    }
    return platform->display_name;
}

json DebugBundleCollector::collect_printer_info(const PrinterSnapshot& snap) {
    json printer;

    try {
        const std::string& user_model = snap.model;
        printer["model"] = user_model;

        // Platform-derived canonical hardware name. Hardware platform is
        // detected at build/runtime (e.g. /usr/prog or /ZMOD on AD5X) and is
        // ground truth; printer.model is whatever the user picked in the
        // wizard, which can disagree (the AD5X/AD5M-Pro pair is the typical
        // case — same Klipper config, different hardware). Dashboard title
        // generation should prefer platform_model when it differs from model;
        // otherwise an AD5X shows as "5M Pro" in the bundle list.
        const std::string platform_model = platform_model_for(
            helix::platform::find(helix::platform::current_key()), helix::board::current());
        if (!platform_model.empty()) {
            printer["platform_model"] = platform_model;
            // Substring match handles trim variations ("5M" vs "5M Pro"). If
            // the user-picked model doesn't even contain the platform name,
            // surface the mismatch as a flag the dashboard can render.
            if (!user_model.empty() && user_model.find(platform_model) == std::string::npos &&
                platform_model.find(user_model) == std::string::npos) {
                printer["platform_model_mismatch"] = true;
            }
        }

        if (!snap.klipper_version.empty()) {
            printer["klipper_version"] = snap.klipper_version;
        }

        const char* state_names[] = {"disconnected", "connecting", "connected", "reconnecting",
                                     "failed"};
        if (snap.connection_state >= 0 && snap.connection_state < 5) {
            printer["connection_state"] = state_names[snap.connection_state];
        }

        const char* klippy_names[] = {"ready", "startup", "shutdown", "error"};
        if (!snap.klippy_state_reported) {
            printer["klippy_state"] = "unreported";
        } else if (snap.klippy_state >= 0 && snap.klippy_state < 4) {
            printer["klippy_state"] = klippy_names[snap.klippy_state];
        }
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] Failed to collect printer info: {}", e.what());
        printer["error"] = e.what();
    }

    return printer;
}

// Sanitized settings

bool DebugBundleCollector::is_sensitive_key(const std::string& key) {
    std::string lower_key = key;
    lower_key = helix::text_io::to_lower(lower_key);

    // "serial_number" covers cpu_info.serial_number (the Pi board serial) and
    // sd_info.serial_number, both of which arrive under /machine/system_info.
    // They are permanent hardware identifiers, and the only question they
    // answer -- "is this the same box as last time" -- is already answered by
    // the bundle's device_id. Matched as the full compound word rather than a
    // bare "serial" so Klipper's `serial: /dev/serial/by-id/...` MCU path,
    // which names the chip and is genuinely diagnostic, survives.
    //
    // The lock PIN's record and miss counts are named in full: a bare "pin"
    // would take every Klipper MCU pin (`step_pin`, `pin: PB3`, BLTouch's
    // `pin_up_*`), and a bare "hash" the update manager's git hashes.
    //
    // A denylist fails open on a secret under a name nobody listed; settings
    // would be safer as an allowlist of the keys triage reads, with everything
    // else redacted.
    static const std::vector<std::string> sensitive_patterns = {
        "token", "password", "secret", "key", "webhook", "credential", "auth", "serial_number",
        "serialnumber", "bearer", "pin_hash", "pin_misses", "salt", "psk", "passphrase", "ssid",
        // FlashForge's Adventurer5M.json: the web console login, the LAN pairing code and the
        // cloud accounts. A bare "pass" would take every `bypass` field.
        "userpass", "lancode", "regcode", "pincode", "cloudaccount", "cloudserial", "appuserinfo",
        // Config keys spelled the short way: `passwd`, `db_pwd`.
        "passwd", "pwd"};

    // Klipper's `webhooks` object is klippy state and state_message, not a
    // notification URL; webhook URLs are caught by value in sanitize_value().
    if (lower_key == "webhooks")
        return false;

    for (const auto& pattern : sensitive_patterns) {
        if (lower_key.find(pattern) != std::string::npos) {
            return true;
        }
    }
    return false;
}

json DebugBundleCollector::sanitize_json(const json& input, int depth) {
    if (depth > 32) {
        spdlog::debug("[DebugBundle] sanitize_json hit depth limit, dropping subtree");
        return "[REDACTED]";
    }

    if (input.is_object()) {
        json result = json::object();
        for (auto it = input.begin(); it != input.end(); ++it) {
            if (is_sensitive_key(it.key())) {
                result[it.key()] = "[REDACTED]";
            } else {
                result[it.key()] = sanitize_json(it.value(), depth + 1);
            }
        }
        return result;
    }

    if (input.is_array()) {
        json result = json::array();
        for (const auto& element : input) {
            result.push_back(sanitize_json(element, depth + 1));
        }
        return result;
    }

    if (input.is_string()) {
        return sanitize_value(input.get<std::string>());
    }

    return input;
}

json DebugBundleCollector::collect_sanitized_settings() {
    std::vector<std::string> settings_paths = {
        helix::writable_path("settings.json"),
        helix::writable_path("helixconfig.json"),
    };

    const char* home = std::getenv("HOME");
    if (home && home[0] != '\0') {
        settings_paths.push_back(std::string(home) + "/helixscreen/config/settings.json");
        settings_paths.push_back(std::string(home) + "/helixscreen/config/helixconfig.json");
    }

    for (const auto& path : settings_paths) {
        std::ifstream file(path);
        if (!file.good()) {
            continue;
        }

        try {
            json settings = json::parse(file);
            spdlog::debug("[DebugBundle] Read settings from {}", path);
            return sanitize_json(settings);
        } catch (const json::parse_error& e) {
            spdlog::debug("[DebugBundle] Failed to parse settings from {}: {}", path, e.what());
        }
    }

    return json::object();
}

json DebugBundleCollector::build_event_journal(bool from_plugin, const json& plugin_response,
                                               const std::vector<JournalEntry>& screen) {
    const json* result =
        from_plugin ? helix::json_util::find_member(plugin_response, "result") : nullptr;
    const json section =
        result != nullptr
            ? build_event_journal_section(JournalSource::Plugin, parse_journal_result(*result))
            : build_event_journal_section(JournalSource::Screen, screen);
    return sanitize_json(section);
}

// Device ID (double-hashed for R2 cross-referencing)

std::string DebugBundleCollector::collect_device_id(const std::string& path) {
    try {
        std::ifstream file(path);
        if (!file.good()) {
            return {};
        }

        json data = json::parse(file);
        auto uuid_field = helix::json_util::read_field<std::string>(data, "uuid");
        auto salt_field = helix::json_util::read_field<std::string>(data, "salt");
        if (!uuid_field || !salt_field) {
            spdlog::debug("[DebugBundle] telemetry_device.json missing uuid/salt");
            return {};
        }

        std::string uuid = std::move(*uuid_field);
        std::string salt = std::move(*salt_field);

        // Use the same double-hash as TelemetryManager for consistency
        return TelemetryManager::hash_device_id(uuid, salt);
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] Failed to read device ID: {}", e.what());
        return {};
    }
}

// Gzip compression

std::vector<uint8_t> DebugBundleCollector::gzip_compress(const std::string& data) {
    z_stream zs{};
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, MAX_WBITS + 16, 8,
                     Z_DEFAULT_STRATEGY) != Z_OK) {
        spdlog::error("[DebugBundle] deflateInit2 failed");
        return {};
    }

    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
    zs.avail_in = static_cast<uInt>(data.size());

    std::vector<uint8_t> output;
    output.resize(deflateBound(&zs, zs.avail_in));

    zs.next_out = output.data();
    zs.avail_out = static_cast<uInt>(output.size());

    int ret = deflate(&zs, Z_FINISH);
    if (ret != Z_STREAM_END) {
        spdlog::error("[DebugBundle] deflate failed with code: {}", ret);
        deflateEnd(&zs);
        return {};
    }

    output.resize(zs.total_out);
    deflateEnd(&zs);
    return output;
}

// Async upload

const char* DebugBundleCollector::worker_url() {
    if (const char* u = std::getenv("HELIX_BUNDLE_WORKER_URL")) {
        return u;
    }
    return kWorkerUrl;
}

namespace {
DebugBundleCollector::CollectFn& collect_override() {
    static DebugBundleCollector::CollectFn fn;
    return fn;
}

DebugBundleCollector::UiPerfProvider& ui_perf_provider() {
    static DebugBundleCollector::UiPerfProvider fn;
    return fn;
}
} // namespace

void DebugBundleCollector::set_collect_override_for_test(CollectFn fn) {
    collect_override() = std::move(fn);
}

void DebugBundleCollector::set_ui_perf_provider(UiPerfProvider provider) {
    ui_perf_provider() = std::move(provider);
}

DebugBundleCollector::PreparedBundle DebugBundleCollector::prepare(const BundleOptions& options) {
    // Read PrinterState and its subjects HERE, on the main thread, and carry the
    // result into the worker as plain data. Everything after runs on the slow
    // lane, where touching either is a data race (see PrinterSnapshot). The
    // collect override is main-thread state too, so it is captured here.
    PreparedBundle prepared{options, collect_override()};
    prepared.options.printer = snapshot_printer_state();
    if (const auto& provider = ui_perf_provider()) {
        prepared.options.ui_perf_json = provider();
    }
    return prepared;
}

std::vector<uint8_t> DebugBundleCollector::build_compressed(const PreparedBundle& prepared) {
    BundleTimeline timeline;
    return build_compressed_timed(prepared, timeline);
}

std::vector<uint8_t> DebugBundleCollector::build_compressed_timed(const PreparedBundle& prepared,
                                                                  BundleTimeline& timeline) {
    spdlog::info("[DebugBundle] Collecting debug bundle...");
    BundleTimeline*& active = active_timeline();
    active = &timeline;
    json bundle;
    try {
        bundle = prepared.collect ? prepared.collect(prepared.options) : collect(prepared.options);
    } catch (...) {
        active = nullptr;
        throw;
    }
    active = nullptr;
    // The time after collect()'s last own step, so no step is billed to json_dump.
    timeline.mark("collect_tail");
    std::string json_str = helix::json_util::safe_dump(bundle);
    timeline.mark("json_dump", json_str.size());
    spdlog::info("[DebugBundle] Compressing {} bytes...", json_str.size());
    auto compressed = gzip_compress(json_str);
    timeline.mark("gzip", compressed.size());
    return compressed;
}

std::string bundle_outcome_text(const BundleResult& result) {
    if (result.success) {
        return result.share_code.empty()
                   ? std::string("Debug bundle sent, but the server gave no share code.")
                   : fmt::format("Debug bundle sent. Share code: {}", result.share_code);
    }
    if (result.uploads_disabled) {
        return "This build of HelixScreen does not send debug bundles.";
    }
    if (result.busy) {
        return "A debug bundle is already being made. Wait for its share code.";
    }
    if (result.retry_after_s > 0) {
        return result.previous_code.empty()
                   ? fmt::format("The last try failed moments ago. Try again in {} seconds.",
                                 result.retry_after_s)
                   : fmt::format("A debug bundle was sent moments ago. Share code: {}. The next "
                                 "one can be sent in {} seconds.",
                                 result.previous_code, result.retry_after_s);
    }
    if (result.http_status > 0) {
        return fmt::format("The debug bundle was not sent: the server answered HTTP {}.",
                           result.http_status);
    }
    return "The debug bundle was not sent: no answer from crash.helixscreen.org. Check the "
           "printer's internet connection.";
}

std::optional<BundleResult> DebugBundleCollector::refuse_send(uint64_t& ticket) {
    // The upload gate, before any collection or worker submission: a build that
    // may not ship diagnostics must not even assemble a bundle off-device
    // (prestonbrown/helixscreen#1410).
    BundleResult refused;
    if (!diag::uploads_enabled()) {
        spdlog::info("[DebugBundle] Upload refused: diagnostic uploads are disabled "
                     "in this build");
        refused.uploads_disabled = true;
        refused.error_message = "Diagnostic uploads are disabled in this build";
        return refused;
    }
    const auto answer = BundleSendLimiter::instance().begin(BundleSendLimiter::now_s());
    switch (answer.verdict) {
    case BundleSendLimiter::Verdict::Go:
        ticket = answer.ticket;
        return std::nullopt;
    case BundleSendLimiter::Verdict::Busy:
        refused.busy = true;
        refused.error_message = "A debug bundle is already being sent";
        break;
    case BundleSendLimiter::Verdict::Cooldown:
        refused.retry_after_s = answer.wait_s;
        refused.previous_code = answer.last_code;
        refused.error_message = "A debug bundle was sent moments ago";
        break;
    }
    spdlog::info("[DebugBundle] Upload refused: {}", refused.error_message);
    return refused;
}

BundleResult DebugBundleCollector::build_and_upload(const PreparedBundle& prepared,
                                                    const std::string& url, uint64_t ticket,
                                                    const std::function<void()>& on_uploading) {
    BundleResult result;
    BundleTimeline timeline;

    try {
        const std::vector<uint8_t> compressed = build_compressed_timed(prepared, timeline);

        if (compressed.empty()) {
            result.error_message = "Compression failed";
        } else {
            spdlog::info("[DebugBundle] Uploading {} bytes...", compressed.size());
            if (on_uploading) {
                on_uploading();
            }

            const auto post_start = BundleTimeline::Clock::now();
            auto [status, response_body] = helix::ingest::post(
                url,
                std::string(reinterpret_cast<const char*>(compressed.data()), compressed.size()),
                30, "gzip");
            timeline.record("upload",
                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                BundleTimeline::Clock::now() - post_start)
                                .count(),
                            compressed.size());
            timeline.log_summary();

            result.http_status = status;
            if (status >= 200 && status < 300) {
                // Response might not be JSON, but the upload succeeded.
                const json resp_json = json::parse(response_body, nullptr, false);
                result.share_code =
                    helix::json_util::safe_string(resp_json, "share_code", std::string());
                result.success = true;
                spdlog::info("[DebugBundle] Upload successful (HTTP {}), share_code: {}", status,
                             result.share_code);
            } else {
                result.error_message =
                    "HTTP " + std::to_string(status) +
                    (response_body.empty() ? ": no response" : ": " + response_body.substr(0, 200));
                spdlog::warn("[DebugBundle] Upload failed: {}", result.error_message);
            }
        }
    } catch (const std::exception& e) {
        result.error_message = std::string("Exception: ") + e.what();
        spdlog::error("[DebugBundle] Upload exception: {}", e.what());
    }

    BundleSendLimiter::instance().end(ticket, result.success, result.share_code,
                                      BundleSendLimiter::now_s());
    return result;
}

void DebugBundleCollector::upload_async(const BundleOptions& options, ResultCallback callback,
                                        std::function<void()> on_uploading) {
    // A refusal fires the callback synchronously on the caller's thread, which every
    // caller already handles: the async paths marshal to the UI thread themselves.
    uint64_t ticket = 0;
    if (const auto refused = refuse_send(ticket)) {
        callback(*refused);
        return;
    }

    PreparedBundle prepared = prepare(options);

    // Resolve the worker URL on the submitting thread, with the rest of the
    // caller-thread state: the slow lane can execute after the caller's
    // environment has changed, and an env read at execution time would
    // retarget an upload that was already accepted.
    const std::string url = worker_url();

    // Large compressed upload — route through HttpExecutor::slow() (1-worker lane)
    // to avoid head-of-line blocking REST calls AND to avoid raw std::thread spawn,
    // which crashes with std::terminate on AD5M under thread exhaustion (#837, #724).
    helix::http::HttpExecutor::slow().submit([prepared = std::move(prepared),
                                              callback = std::move(callback), url, ticket,
                                              on_uploading = std::move(on_uploading)]() {
        const BundleResult result = build_and_upload(prepared, url, ticket, [&on_uploading] {
            if (on_uploading) {
                helix::ui::queue_update("DebugBundleCollector::on_uploading", on_uploading);
            }
        });
        helix::ui::queue_update("DebugBundleCollector::upload_async",
                                [callback, result]() { callback(result); });
    });
}

namespace {

/// The UI thread's share of a bundle, asked for from another thread.
struct UiShare {
    std::mutex mutex;
    std::condition_variable answered;
    std::optional<DebugBundleCollector::PreparedBundle> prepared;
};

} // namespace

BundleResult DebugBundleCollector::upload_from_worker(const BundleOptions& options,
                                                      uint64_t ticket) {
    // Shared, because a frozen UI thread may run the update long after this returned.
    auto share = std::make_shared<UiShare>();
    helix::ui::queue_update("DebugBundleCollector::ui_share", [share, options]() {
        auto prepared = prepare(options);
        std::lock_guard<std::mutex> lock(share->mutex);
        share->prepared = std::move(prepared);
        share->answered.notify_all();
    });

    std::optional<PreparedBundle> prepared;
    {
        std::unique_lock<std::mutex> lock(share->mutex);
        share->answered.wait_for(lock, kUiAnswerWait,
                                 [&share] { return share->prepared.has_value(); });
        prepared = std::move(share->prepared);
    }
    if (!prepared) {
        const auto stalled_s = std::max<int64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(kUiAnswerWait).count(),
            helix::MemoryMonitor::instance().main_loop_stalled_ms() / 1000);
        prepared = prepare_without_ui(options, fmt::format("screen frozen for {} s", stalled_s));
        spdlog::warn("[DebugBundle] The UI thread did not answer: {}",
                     prepared->options.ui_unavailable);
    }
    return build_and_upload(*prepared, worker_url(), ticket, nullptr);
}

DebugBundleCollector::PreparedBundle
DebugBundleCollector::prepare_without_ui(const BundleOptions& options, const std::string& why) {
    PreparedBundle prepared{options, collect_override()};
    prepared.options.ui_unavailable = why;
    prepared.options.printer.print_active = true;
    return prepared;
}

BundleResult DebugBundleCollector::upload_without_ui(const BundleOptions& options, uint64_t ticket,
                                                     const std::string& why) {
    return build_and_upload(prepare_without_ui(options, why), worker_url(), ticket, nullptr);
}

} // namespace helix
