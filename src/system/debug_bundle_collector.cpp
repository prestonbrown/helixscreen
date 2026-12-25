// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/debug_bundle_collector.h"

#include "ui_update_queue.h"

#include "app_globals.h"
#include "data_root_resolver.h"
#include "helix_install_roots.h"
#include "helix_regex.h"
#include "helix_version.h"
#include "host_identity.h"
#include "http_executor.h"
#include "hv/requests.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "klipper_config_includes.h"
#include "log_redact.h"
#include "logging_init.h"
#include "platform_capabilities.h"
#include "platform_info.h"
#include "platform_table.h"
#include "power_loss_sensor.h"
#include "print_lifecycle_state.h"
#include "printer_state.h"
#include "system/crash_history.h"
#include "system/crash_record.h"
#include "system/diag_upload_gate.h"
#include "system/diagnostics.h"
#include "system/helix_paths.h"
#include "system/ingest_client.h"
#include "system/kernel_log.h"
#include "system/log_collector.h"
#include "system/moonraker_local_probe.h"
#include "system/telemetry_manager.h"
#include "system/update_checker.h"
#include "text_io.h"
#include "timezone_env.h"
#include "touch_calibration_wrapper.h"
#include "utils/network_validation.h"
#include "wifi_link_monitor.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <zlib.h>

using json = nlohmann::json;
namespace helix {

namespace {
double read_uptime_s();
} // namespace

// =============================================================================
// Main collect
// =============================================================================

json DebugBundleCollector::collect(const BundleOptions& options) {
    json bundle;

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

    // ISO 8601 timestamp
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

    try {
        bundle["system"] = collect_system_info(
            diag, helix::diag::collect_host_census("", options.printer.print_active));
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect system info: {}", e.what());
        bundle["system"] = json{{"error", e.what()}};
    }

    // The resolved layout. A sibling of `system` rather than a nesting of it:
    // `system` answers what the machine is, this answers where this process put
    // everything on it, which is the half an overridden box makes unguessable.
    try {
        bundle["diagnostics"] = build_diagnostics_info(diag);
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect diagnostics: {}", e.what());
        bundle["diagnostics"] = json{{"error", e.what()}};
    }

    // Why the in-app updater is (or isn't) usable on this device. Kept as a
    // top-level sibling of `system` because the answer to "cannot update" is a
    // handful of specific predicates, not general host facts.
    try {
        bundle["update"] = collect_update_info();
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect update info: {}", e.what());
        bundle["update"] = json{{"error", e.what()}};
    }

    try {
        // Only upload_async() may fill options.printer: it captures on the main
        // thread, and this runs on the slow lane where PrinterState is not safe
        // to read. An uncaptured snapshot renders as an empty section.
        bundle["printer"] = collect_printer_info(options.printer);
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect printer info: {}", e.what());
        bundle["printer"] = json{{"error", e.what()}};
    }

    // Sanitized like klipper_log/moonraker_log below. This is defence in depth,
    // not the primary control: it catches MACs, tokens and emails, but an SSID
    // is an arbitrary string no regex can recognise, so SSIDs are kept out of
    // the ring at the log call site instead (see include/log_redact.h).
    try {
        auto log_tail = collect_log_tail();
        if (!log_tail.empty()) {
            bundle["log_tail"] = log_tail;
        }
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect log tail: {}", e.what());
    }

    // Link telemetry only (frequency, RSSI, quality, retry counters): no SSID,
    // BSSID or MAC may enter this section.
    bundle["network"] = helix::WifiLinkMonitor::instance().to_json();

    // log_meta records the active sink target, the persistent level, and whether
    // the log_tail came from the live ring buffer or the on-disk cascade — so a
    // future reader knows whether debug detail was even being captured.
    try {
        bundle["log_meta"] = collect_log_meta();
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect log meta: {}", e.what());
    }

    // The launcher records every helix-screen exit code; the app's own log
    // cannot outlive the process it describes.
    try {
        auto launcher_log =
            collect_launcher_log(helix::logs::launcher_log_paths(diag.paths.install_root));
        if (!launcher_log.empty()) {
            bundle["launcher_log"] = launcher_log;
        }
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect launcher log: {}", e.what());
    }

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

    try {
        bundle["touch"] = collect_touch_info();
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect touch info: {}", e.what());
        bundle["touch"] = json{{"error", e.what()}};
    }

    try {
        bundle["settings"] = collect_sanitized_settings();
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect settings: {}", e.what());
        bundle["settings"] = json{{"error", e.what()}};
    }

    // Read once: the moonraker and filament_system sections both select from it.
    const json object_list = fetch_object_list(get_moonraker_url());

    try {
        bundle["moonraker"] = collect_moonraker_info(options.printer, object_list);
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect moonraker info: {}", e.what());
        bundle["moonraker"] = json{{"error", e.what()}};
    }

    // Always, not only when the REST calls failed: knowing Moonraker was up AND
    // where it was bound is the control case that makes the down-case readable.
    try {
        bundle["moonraker_local"] = collect_moonraker_local_probe();
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to probe local moonraker: {}", e.what());
        bundle["moonraker_local"] = json{{"error", e.what()}};
    }

    // A daemon that exited on its own leaves no trace in its log; the kernel
    // says whether it was OOM-killed or crashed.
    try {
        bundle["kernel_log"] = collect_kernel_log();
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect kernel log: {}", e.what());
        bundle["kernel_log"] = json{{"error", e.what()}};
    }

    try {
        bundle["filament_system"] = collect_filament_system_info(object_list);
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect filament system info: {}", e.what());
        bundle["filament_system"] = json{{"error", e.what()}};
    }

    try {
        auto platform_files = collect_platform_files();
        if (!platform_files.empty()) {
            bundle["platform_files"] = platform_files;
        }
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect platform files: {}", e.what());
        bundle["platform_files"] = json{{"error", e.what()}};
    }

    try {
        auto printer_config = collect_printer_config();
        if (!printer_config.empty()) {
            bundle["printer_config"] = printer_config;
        }
    } catch (const std::exception& e) {
        spdlog::warn("[DebugBundle] Failed to collect printer config: {}", e.what());
        bundle["printer_config"] = json{{"error", e.what()}};
    }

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

    std::string klipper_log;
    LogOrigin klipper_origin;
    if (options.include_klipper_logs) {
        try {
            klipper_log = collect_klipper_log_tail(8000, &klipper_origin);
        } catch (const std::exception& e) {
            spdlog::warn("[DebugBundle] Failed to collect klipper log: {}", e.what());
        }
    }

    std::string moonraker_log;
    if (options.include_moonraker_logs) {
        try {
            moonraker_log = collect_moonraker_log_tail();
            if (!moonraker_log.empty()) {
                bundle["moonraker_log"] = moonraker_log;
            }
        } catch (const std::exception& e) {
            spdlog::warn("[DebugBundle] Failed to collect moonraker log: {}", e.what());
        }
    }

    // A klippy.log tail is only evidence if it covers the running Klippy: a
    // file last written before Klippy's latest connection is some earlier
    // session's, and says so at its top.
    if (!klipper_log.empty()) {
        try {
            std::string from;
            const std::time_t connected =
                klippy_connected_for_bundle(moonraker_log, LocalEventJournal::instance().snapshot(),
                                            moonraker_on_this_host(), std::time(nullptr), &from);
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

    return bundle;
}

// =============================================================================
// System info
// =============================================================================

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

// =============================================================================
// Update diagnostics
// =============================================================================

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

// =============================================================================
// Printer info
// =============================================================================

PrinterSnapshot DebugBundleCollector::snapshot_printer_state() {
    PrinterSnapshot snap;
    try {
        auto& ps = get_printer_state();

        // Copy, do not bind: get_printer_type() returns a reference to a member
        // that a printer-type change reassigns without a mutex.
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
    // The unified MIPS row names a board family, not hardware; the mismatch check
    // against the user's printer model needs the actual board.
    if (std::string(platform->key) == "mips") {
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
        // generation should prefer platform_model when it differs from model
        // so AD5X devices stop showing as "5M Pro" in the bundle list.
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

        // Connection state
        const char* state_names[] = {"disconnected", "connecting", "connected", "reconnecting",
                                     "failed"};
        if (snap.connection_state >= 0 && snap.connection_state < 5) {
            printer["connection_state"] = state_names[snap.connection_state];
        }

        // Klippy state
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

// =============================================================================
// Log tail — cascades file → syslog → journal (see helix::logs for ordering)
// =============================================================================

size_t DebugBundleCollector::resolve_log_tail_lines(int requested, size_t ring_capacity) {
    // Historical fixed size, and logging_init's own floor (kMinRingLines). Used
    // when there is no ring to measure, so the file/syslog cascade still gets a
    // bound rather than an open-ended read.
    constexpr size_t kFallbackLogTailLines = 2000;

    if (requested > 0) {
        return static_cast<size_t>(requested);
    }
    return ring_capacity > 0 ? ring_capacity : kFallbackLogTailLines;
}

std::string DebugBundleCollector::collect_log_tail(int num_lines) {
    const size_t lines = resolve_log_tail_lines(num_lines, helix::logging::ring_buffer_capacity());

    // Sanitized here rather than at the call site so every consumer of the log
    // tail is covered. The ring captures at debug regardless of the user's
    // configured verbosity, so this text leaves the machine on every bundle.
    return sanitize_text_block(helix::logs::tail_best(static_cast<int>(lines)));
}

// =============================================================================
// Log meta — tells a bundle reader whether debug was being captured and where
// the log_tail actually came from. Cheap, no I/O, no network.
// =============================================================================

json DebugBundleCollector::collect_log_meta() {
    json meta;
    // The destination the persistent (file/syslog/journal/console) sinks write
    // to, and the level they run at. If level is "warn", the on-disk logs only
    // have WARN+; the ring buffer (below) is the only place debug survives.
    meta["target"] = helix::logging::effective_destination();
    meta["level"] = spdlog::level::to_string_view(helix::logging::effective_log_level()).data();
    meta["ring_lines"] = helix::logging::ring_buffer_capacity();

    // Where collect_log_tail() got its content. The ring buffer is preferred
    // when this process is alive; an empty ring (crash-reporter next boot)
    // falls through to the file/syslog/journal cascade.
    meta["log_tail_source"] =
        helix::logging::tail_ring_buffer(1).empty() ? "file_cascade" : "ring_buffer";
    return meta;
}

// =============================================================================
// Sanitized settings
// =============================================================================

bool DebugBundleCollector::is_sensitive_key(const std::string& key) {
    // Case-insensitive substring match for sensitive patterns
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

// Credential key names and Authorization schemes, as pattern fragments. The crash
// worker applies the same rules to older versions' bundles and must keep pace:
// server/crash-worker/src/bundle-scrub.ts on main.
#define HELIX_CREDENTIAL_NAMES                                                                     \
    "password|passwd|pwd|passphrase|psk|secret|api[_-]?key|pin_hash|userpass|lancode|"             \
    "printerserialnumber|(?:flash|polar)cloud(?:account|regcode|pincode|serialno)"
#define HELIX_AUTH_SCHEMES "(?:bearer|basic|digest|token|apikey|oauth|negotiate)"

namespace {

/// Everything sanitize_value() removes except IP addresses, which the two
/// audiences treat differently.
std::string scrub_secrets(const std::string& value, bool free_text) {
    if (value.empty())
        return value;

    // Skip regex on very long strings to prevent ReDoS / performance issues
    if (value.size() > 4096) {
        return "[REDACTED_LONG_VALUE]";
    }

    // Check webhook URLs first (full replacement)
    if (value.find("discord.com/api/webhooks") != std::string::npos ||
        value.find("hooks.slack.com") != std::string::npos ||
        value.find("api.telegram.org/bot") != std::string::npos ||
        value.find("api.pushover.net") != std::string::npos ||
        value.find("ntfy.sh/") != std::string::npos ||
        value.find("maker.ifttt.com") != std::string::npos) {
        return "[REDACTED_WEBHOOK]";
    }

    try {
        // Check for long token-like strings (40+ chars of hex/base64/alphanum with prefix)
        static const helix::Regex token_re(
            R"(^(?:ghp_|gho_|glpat-|xoxb-|xoxp-)?[A-Za-z0-9+/=_-]{36,}$)");
        // A lowercase 40-hex string is a git SHA-1 (update_manager hashes),
        // which identifies a public commit, not a secret.
        static const helix::Regex git_sha_re(R"(^[0-9a-f]{40}$)");
        if (!helix::regex_match(value, git_sha_re) && helix::regex_match(value, token_re)) {
            return "[REDACTED_TOKEN]";
        }

        std::string result = value;
        // A pattern that gives up (the matcher's step limit) has not looked at
        // the rest of the line, so the line is withheld rather than shipped.
        bool gave_up = false;
        auto redact = [&](const helix::Regex& re, std::string_view fmt) {
            bool aborted = false;
            result = helix::regex_replace(result, re, fmt, &aborted);
            gave_up = gave_up || aborted;
        };

        // A password-hash record is its salt and derived key, enough for an
        // offline guess at what it hashes: `<kdf>$<iterations>$<salt>$<key>`
        // (the lock PIN's pbkdf2-sha512 record) and the crypt(3) family
        // (`$6$...`, `$2b$12$...`, `$argon2id$v=19$...`).
        static const helix::Regex kdf_record_re(
            R"(\b[a-z0-9][a-z0-9-]*\$\d+\$[0-9a-f]+\$[0-9a-f]+\b)", helix::Regex::ICase);
        redact(kdf_record_re, "[REDACTED_HASH]");
        static const helix::Regex crypt_record_re(R"(\$[a-z0-9-]{1,32}\$[^\s"'<>]{4,})",
                                                  helix::Regex::ICase);
        redact(crypt_record_re, "[REDACTED_HASH]");

        // Redact URL credentials: ://user:pass@ -> ://[REDACTED_CREDENTIALS]@
        // The password runs to the last @ before the path: it may hold one itself.
        static const helix::Regex cred_url_re(R"(://[^/:\s]*:[^/\s]+@)");
        redact(cred_url_re, "://[REDACTED_CREDENTIALS]@");

        // A notification URL (Apprise: tgram://, discord://, pover://,
        // mailto://...) carries its bot token, webhook key or login in the
        // part after "://". Web, websocket, local socket and file URLs keep a
        // host or path worth reading, and so does our LVGL drive (A://.cache/x.bin); any
        // other scheme keeps just its name, x:// (four Twitter keys) included.
        static const helix::Regex service_url_re(
            R"(\b(?!(?:https?|wss?|unix|file|a)://)([A-Za-z][A-Za-z0-9+.-]*)://[^\s"'<>]+)",
            helix::Regex::ICase);
        redact(service_url_re, "$1://[REDACTED]");

        // A webhook's id is its secret and sits in the path after /webhook/
        // (Home Assistant) or /webhooks/, on whatever host serves it.
        static const helix::Regex webhook_path_re(R"((/webhooks?/)[^\s?#"'<>]+)",
                                                  helix::Regex::ICase);
        redact(webhook_path_re, "$1[REDACTED]");

        // A query parameter's value ends at the next & or whitespace.
        static const helix::Regex query_re(
            R"(([?&](?:[\w-]*[_-])?(?:)" HELIX_CREDENTIAL_NAMES
            R"(|tokens?|auth(?:orization)?)=)(?!\[REDACTED)[^&\s#"']*)",
            helix::Regex::ICase);
        redact(query_re, "$1[REDACTED]");

        if (free_text) {
            // Prose names credentials without giving them ("the wifi password:
            // does not work"), so only one word mixing letters and digits goes.
            static const helix::Regex note_re(R"(((?:\b|[_.-])(?:)" HELIX_CREDENTIAL_NAMES
                                              R"(|tokens?|auth(?:orization)?))"
                                              R"(["']?\s*[:=]\s*(?:)" HELIX_AUTH_SCHEMES R"(\s+)?))"
                                              R"((?=\S*[A-Za-z])(?=\S*\d)[^\s\[]\S{5,})",
                                              helix::Regex::ICase);
            redact(note_re, "$1[REDACTED]");
            // These two are often digits only, and neither is a word of prose.
            static const helix::Regex note_digits_re(
                R"(((?:\b|[_.-])(?:lancode|pin_hash)["']?\s*[:=]\s*)["']?\d{4,}\S*)",
                helix::Regex::ICase);
            redact(note_digits_re, "$1[REDACTED]");
        } else {
            // An Authorization value is a scheme name and its credential, in
            // whatever shape the scheme takes (Digest is a k=v list): the scheme
            // stays, everything after it goes. A first word that is no scheme is
            // part of the credential, which key_value_re takes whole.
            static const helix::Regex auth_scheme_re(
                R"(((?:\b|[_.-])auth(?:orization)?["']?\s*[:=]\s*)" HELIX_AUTH_SCHEMES
                R"(\s+)(?!\[REDACTED)\S.*)",
                helix::Regex::ICase);
            redact(auth_scheme_re, "$1[REDACTED]");

            // Redact the value of a credential-named key, keeping the key so the
            // line still reads: Moonraker writes its config back to its log as
            // `key = value`, Python dicts print `'api_key': '...'`, wpa_supplicant
            // writes `psk="..."`. A quoted value ends at its closing quote when a
            // separator, another key or the end of the line follows. Any other runs
            // to the end of the line: a password may hold `&`, spaces or `word:`, so
            // nothing in the line proves it is over. Not a credential: a lone switch
            // word (`enable_api_key = True`) and a short count (`tokens: 12`, `token = 3`).
            static const helix::Regex key_value_re(
                R"(((?:\b|[_.-])(?:)" HELIX_CREDENTIAL_NAMES
                R"(|(?:token(?!["']?\s*[:=]\s*\d(?:$|[\s,;}\])]))|)"
                R"(tokens(?!["']?\s*[:=]\s*\d{1,6}(?:$|[\s,;}\])]))))"
                R"(|auth(?:orization)?(?!["']?\s*[:=]\s*)" HELIX_AUTH_SCHEMES R"(\s+\[REDACTED)))"
                R"(["']?\s*[:=]\s*)(?!["']?\[REDACTED))"
                R"((?!(?:true|false|yes|no|none|null|on|off)[\s}\])]*(?:$|[,;](?:\s|$))))"
                R"((?:(?:"(?:[^"\\]|\\.)*"|'(?:[^'\\]|\\.)*'))"
                R"((?=\s*(?:$|[,;&}\])])|\s+["']?[\w.-]+["']?\s*[:=])|\S.*))",
                helix::Regex::ICase);
            redact(key_value_re, "$1[REDACTED]");
        }

        // A Philips Hue bridge's login is the option `user` of Moonraker's [power]: a long
        // opaque key, where any other `user` or `username` is a name worth reading.
        static const helix::Regex opaque_user_re(
            R"((\buser["']?\s*[:=]\s*["']?)[A-Za-z0-9_-]{30,})", helix::Regex::ICase);
        redact(opaque_user_re, "$1[REDACTED]");

        // Redact email addresses. The last label must be alphabetic, because a
        // bare `<word>@<number>.<number><unit>` is a diagnostic value, not an
        // address: an input shaper logs its result as `mzv@40.2Hz`, and a
        // pattern that accepts a numeric final label eats it. No TLD is a
        // single character, so requiring two costs no real address.
        static const helix::Regex email_re(R"(\b[\w.+-]+@[\w-]+(\.[\w-]+)*\.[A-Za-z]{2,}\b)");
        redact(email_re, "[REDACTED_EMAIL]");

        // Redact MAC addresses (aa:bb:cc:dd:ee:ff or AA-BB-CC-DD-EE-FF)
        static const helix::Regex mac_re(R"(\b([0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}\b)");
        redact(mac_re, "[REDACTED_MAC]");

        if (gave_up)
            return "[REDACTED]";

        return result;
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] sanitize_value failed: {}", e.what());
        return "[REDACTED]"; // A value that cannot be checked is not uploaded
    }
}

/// The rules for text a stranger can read, on top of scrub_secrets(). The crash
/// worker (deployed from main) holds the same rules, and both are held to
/// server/crash-worker/src/__tests__/public-scrub-cases.json.
std::string scrub_public_line(const std::string& line) {
    std::string result = scrub_secrets(line, false);
    bool gave_up = false;
    auto redact = [&](const helix::Regex& re, std::string_view fmt) {
        bool aborted = false;
        result = helix::regex_replace(result, re, fmt, &aborted);
        gave_up = gave_up || aborted;
    };

    // Network names: the shapes log_redact knows, then the quoted ones it does not.
    result = helix::redact::names_in_text(result);
    static const helix::Regex ssid_token_re(R"(\bnet#[0-9a-f]{6}\b)");
    redact(ssid_token_re, "[REDACTED_SSID]");
    static const helix::Regex ssid_quoted_re(
        R"re(((?:^|[^\w])(?:ssid|access point)\s*[=:]?\s*["'])[^"'\[][^"']*(?=["']))re",
        helix::Regex::ICase);
    redact(ssid_quoted_re, "$1[REDACTED_SSID]");

    // A login name, unless it is one an image ships with.
    static const helix::Regex home_re(
        R"re((/(?:home|Users)/)(?!(?:pi|mks|biqu|klipper|printer|sovol|qidi|lava|linaro|creality)(?![\w.-]))[^/\s"':,;()\[\]`]+)re");
    redact(home_re, "$1[REDACTED_USER]");

    // Interface and BlueZ names that spell out a MAC address.
    static const helix::Regex mac_name_re(
        R"(\b(wlx|enx|dev_)(?:[0-9a-fA-F]{12}|(?:[0-9A-F]{2}_){5}[0-9A-F]{2})\b)");
    redact(mac_name_re, "$1[REDACTED_MAC]");

    // Host names: in a URL, under a LAN suffix, and the one syslog stamps on a line.
    static const helix::Regex url_host_re(
        R"re(((?:https?|wss?)://(?:\[REDACTED_CREDENTIALS\]@|[^/\s@"'<>\[]*@)?)(?!(?:localhost|(?:[\w-]+\.)*(?:helixscreen\.org|github\.com|githubusercontent\.com))(?![\w.-]))(?=[\d.-]*[A-Za-z_])[\w-]+(?:\.[\w-]+)*)re",
        helix::Regex::ICase);
    redact(url_host_re, "$1[REDACTED_HOST]");
    static const helix::Regex lan_name_re(
        R"(\b[A-Za-z0-9_][\w-]*(?:\.[\w-]+)*\.(?:local|lan|home\.arpa|internal|ts\.net)(?![\w(-]|\.\w))");
    redact(lan_name_re, "[REDACTED_HOST]");
    static const helix::Regex syslog_host_re(
        R"(^([A-Z][a-z]{2} [ \d]\d \d\d:\d\d:\d\d )[A-Za-z0-9_][\w.-]*(?= ))");
    redact(syslog_host_re, "$1[REDACTED_HOST]");

    // Every IP address but loopback and netmasks, private ones included. Four
    // single digits, or a leading v, is a version number.
    static const helix::Regex ipv4_re(
        R"((^|[^\w.])(?!(?:127|0|255)\.|\d\.\d\.\d\.\d(?!\.?\d)))"
        R"(((?:(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)\.){3}(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d))(?!\.?\d))");
    redact(ipv4_re, "$1[REDACTED_IP]");
    static const helix::Regex ipv6_re(
        R"((^|[^\w.:])(?!::1?(?![\w:]))(?=[0-9A-Fa-f:]*\d))"
        R"(((?:[0-9A-Fa-f]{1,4}:){7}[0-9A-Fa-f]{1,4}|(?:[0-9A-Fa-f]{1,4}(?::[0-9A-Fa-f]{1,4}){0,6})?)"
        R"(::(?:[0-9A-Fa-f]{1,4}(?::[0-9A-Fa-f]{1,4}){0,6})?)(?![\w:]))");
    redact(ipv6_re, "$1[REDACTED_IP]");

    return gave_up ? "[REDACTED]" : result;
}

/// @p body with @p scrub applied to each of its lines.
template <typename Scrub> std::string each_line(const std::string& body, Scrub scrub) {
    std::string result;
    result.reserve(body.size());
    size_t pos = 0;
    while (pos <= body.size()) {
        size_t nl = body.find('\n', pos);
        if (nl == std::string::npos)
            nl = body.size();
        result += scrub(body.substr(pos, nl - pos));
        if (nl < body.size()) {
            result += '\n';
        }
        pos = nl + 1;
    }
    return result;
}

} // namespace

std::string DebugBundleCollector::sanitize_value(const std::string& value, bool free_text) {
    // Redact globally routable IP addresses, IPv4 and IPv6 alike. Private
    // ones are deliberately kept: 192.168.1.50 is the same address in
    // millions of houses and is exactly what "can the screen reach
    // Moonraker" needs, whereas a routable IPv6 is an ISP-allocated prefix
    // plus a stable interface ID and identifies a household. Runs last so
    // the MAC pass has already claimed six-group colon-hex strings. Shares
    // its implementation with the log call sites (include/log_redact.h).
    return helix::redact::ips_in_text(scrub_secrets(value, free_text));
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

    // Sanitize string values for PII patterns
    if (input.is_string()) {
        return sanitize_value(input.get<std::string>());
    }

    // Non-string primitives pass through unchanged
    return input;
}

json DebugBundleCollector::collect_sanitized_settings() {
    // Try common config locations for settings.json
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

// =============================================================================
// Moonraker REST collection
// =============================================================================

std::string DebugBundleCollector::get_moonraker_url() {
    auto* api = get_moonraker_api();
    if (!api)
        return {};
    return api->get_http_base_url();
}

namespace {

// Result of a raw HTTP GET. status==0 means the request never produced a
// response (network failure, timeout, or hv exception); callers should treat
// that as a hard failure distinct from an HTTP error code.
struct RawHttpResult {
    int status = 0;
    std::string body;
};

// Shared HTTP-GET primitive used by moonraker_get() (JSON) and platform-file
// fetchers (TEXT). Joins base + endpoint with a single slash if neither side
// supplies one, so callers can pass either form. Never throws.
RawHttpResult http_get_raw(const std::string& base_url, const std::string& endpoint,
                           int timeout_sec) {
    RawHttpResult result;
    if (base_url.empty()) {
        return result;
    }
    std::string url = base_url;
    if (!endpoint.empty() && endpoint[0] != '/' && !url.empty() && url.back() != '/') {
        url += '/';
    }
    url += endpoint;

    try {
        auto req = std::make_shared<HttpRequest>();
        req->method = HTTP_GET;
        req->url = url;
        req->timeout = timeout_sec;

        auto resp = requests::request(req);
        if (!resp) {
            return result;
        }
        result.status = static_cast<int>(resp->status_code);
        result.body = std::move(resp->body);
    } catch (const std::exception&) {
        // status stays 0 — caller treats as network failure.
    }
    return result;
}

/// @p t as "YYYY-MM-DDTHH:MM:SSZ".
std::string iso_utc(std::time_t t) {
    std::tm utc{};
    gmtime_r(&t, &utc);
    char when[32];
    std::strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return when;
}

} // namespace

// Sanitize a multi-line text block by sanitize_value()-ing each line. Avoids
// sanitize_value()'s 4 KB ReDoS guard kicking in on whole-file inputs (which
// would redact the entire content as [REDACTED_LONG_VALUE]).
std::string DebugBundleCollector::sanitize_text_block(const std::string& body) {
    return each_line(body, [](const std::string& line) { return sanitize_value(line); });
}

std::string DebugBundleCollector::sanitize_public_text(const std::string& body) {
    return each_line(body, scrub_public_line);
}

bool DebugBundleCollector::moonraker_on_this_host() {
    std::string host;
    uint16_t port = helix::kDefaultMoonrakerPort;
    return helix::diag::split_host_port(get_moonraker_url(), host, port) &&
           helix::is_moonraker_on_same_host(host);
}

json DebugBundleCollector::moonraker_get(const std::string& base_url, const std::string& endpoint,
                                         int timeout_sec) {
    if (base_url.empty()) {
        return json{{"error", "Moonraker not connected"}};
    }

    auto raw = http_get_raw(base_url, endpoint, timeout_sec);
    if (raw.status == 0) {
        return json{{"error", "No response from " + endpoint}};
    }
    if (raw.status < 200 || raw.status >= 300) {
        return json{{"error", "HTTP " + std::to_string(raw.status) + " from " + endpoint}};
    }
    try {
        return json::parse(raw.body);
    } catch (const json::parse_error& e) {
        return json{{"error", "JSON parse error from " + endpoint + ": " + e.what()}};
    }
}

std::string
DebugBundleCollector::printer_objects_query(const std::vector<std::string>& extra_objects) {
    std::string query = "/printer/objects/query"
                        "?heater_bed&extruder&print_stats&toolhead&motion_report"
                        "&fan&display_status&virtual_sdcard";
    for (const auto& obj : extra_objects) {
        query += "&";
        query += obj;
    }
    return query;
}

json DebugBundleCollector::collect_moonraker_info(const PrinterSnapshot& snap,
                                                  const json& object_list) {
    json mr;
    std::string base_url = get_moonraker_url();

    if (base_url.empty()) {
        spdlog::debug("[DebugBundle] Moonraker not connected, skipping moonraker info");
        mr["server_info"] = json{{"error", "Not connected"}};
        mr["printer_info"] = json{{"error", "Not connected"}};
        mr["system_info"] = json{{"error", "Not connected"}};
        mr["printer_state"] = json{{"error", "Not connected"}};
        mr["klipper_status"] = json{{"error", "Not connected"}};
        mr["update_status"] = json{{"error", "Not connected"}};
        mr["config"] = json{{"error", "Not connected"}};
        return mr;
    }

    spdlog::info("[DebugBundle] Collecting Moonraker info from {}", base_url);

    // Server info — version, components, klippy state
    try {
        mr["server_info"] = sanitize_json(moonraker_get(base_url, "/server/info"));
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] server_info collection failed: {}", e.what());
        mr["server_info"] = json{{"error", e.what()}};
    }

    // Printer info — hostname, klipper version, state
    try {
        mr["printer_info"] = sanitize_json(moonraker_get(base_url, "/printer/info"));
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] printer_info collection failed: {}", e.what());
        mr["printer_info"] = json{{"error", e.what()}};
    }

    // System info — OS, CPU, memory, network (heavy sanitization for MACs/IPs)
    try {
        mr["system_info"] = sanitize_json(moonraker_get(base_url, "/machine/system_info"));
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] system_info collection failed: {}", e.what());
        mr["system_info"] = json{{"error", e.what()}};
    }

    // Current printer state — temps, positions, fans, print progress, plus
    // the firmware's mains monitor when it publishes one: present-mains state
    // (voltage_type, duty_percent) is diagnostic data a support bundle wants.
    try {
        mr["printer_state"] = sanitize_json(
            moonraker_get(base_url, printer_objects_query(snap.mains_status_objects)));
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] printer_state collection failed: {}", e.what());
        mr["printer_state"] = json{{"error", e.what()}};
    }

    // Everything else cheap that triage keeps asking for, limited to what this
    // printer publishes so the query names no object it would answer empty.
    try {
        mr["klipper_status"] = collect_klipper_status(base_url, object_list);
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] klipper_status collection failed: {}", e.what());
        mr["klipper_status"] = json{{"error", e.what()}};
    }

    // Installed versions and commits of every managed repo (klipper, plugins
    // such as klipper_openams). Moonraker answers from its cache; no refresh.
    try {
        mr["update_status"] =
            bound_response(moonraker_get(base_url, "/machine/update/status"), "version_info");
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] update_status collection failed: {}", e.what());
        mr["update_status"] = json{{"error", e.what()}};
    }

    // Full Moonraker config — heavily sanitized
    try {
        mr["config"] = sanitize_json(moonraker_get(base_url, "/server/config"));
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] config collection failed: {}", e.what());
        mr["config"] = json{{"error", e.what()}};
    }

    return mr;
}

json DebugBundleCollector::collect_moonraker_local_probe() {
    json probe;

    // The endpoint comes from the API's base URL, NOT from Config: this runs on
    // HttpExecutor::slow() and Config is main-thread-only (see the note in
    // collect_update_info()). get_moonraker_url() is the same accessor
    // collect_moonraker_info() already uses from this thread.
    std::string host;
    uint16_t port = helix::kDefaultMoonrakerPort;
    const std::string base_url = get_moonraker_url();
    if (!helix::diag::split_host_port(base_url, host, port)) {
        probe["probed"] = false;
        probe["reason"] = "no moonraker endpoint configured";
        return probe;
    }

    const bool same_host = helix::is_moonraker_on_same_host(host);
    probe["same_host"] = same_host;
    probe["port"] = port;
    if (!same_host) {
        // Deliberately no listener/process data: those would describe THIS
        // machine, and a reader would take them for the printer's.
        return probe;
    }

    try {
        const auto listeners = helix::diag::listeners_on_port(port);
        probe["listening"] = !listeners.empty();
        json addrs = json::array();
        for (const auto& a : listeners) {
            addrs.push_back(a);
        }
        probe["listen_addrs"] = addrs;
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] listener probe failed: {}", e.what());
        probe["listen_error"] = e.what();
    }

    try {
        const auto procs = helix::diag::find_moonraker_processes();
        json arr = json::array();
        for (const auto& p : procs) {
            arr.push_back(json{{"pid", p.pid}, {"cmdline", sanitize_value(p.cmdline)}});
        }
        probe["processes"] = arr;
        probe["process_count"] = static_cast<int>(procs.size());
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] process probe failed: {}", e.what());
        probe["process_error"] = e.what();
    }

    return probe;
}

// =============================================================================
// Launcher log
// =============================================================================

std::string DebugBundleCollector::collect_launcher_log(const std::vector<std::string>& paths,
                                                       int max_lines) {
    helix::logs::TailSource source;
    std::string body = helix::logs::tail_file(paths, max_lines, &source);
    if (body.empty())
        return {};
    if (body.size() > kLauncherLogMaxBytes) {
        body.erase(0, body.size() - kLauncherLogMaxBytes);
        const size_t nl = body.find('\n');
        body = nl == std::string::npos ? std::string{} : body.substr(nl + 1);
    }
    return local_log_source_line(source.path, source.modified, std::time(nullptr)) + "\n" +
           sanitize_text_block(body);
}

// =============================================================================
// Kernel kill and crash records
// =============================================================================

namespace {

/// The newest kill/crash lines and whole OOM reports seen so far, each bounded
/// as they arrive so a large kernel ring never sits in memory whole.
struct KernelKillLines {
    std::deque<std::string> kept;
    size_t matched = 0;
    /// Finished OOM reports, oldest first; `report` is the one being read.
    std::deque<std::vector<std::string>> reports;
    std::vector<std::string> report;
    size_t reports_matched = 0;
    size_t report_body_kept = 0;
    size_t report_tail_kept = 0;
    /// Lines of the report being read that its line cap left out since the
    /// last line kept.
    size_t report_omitted = 0;
    std::optional<double> report_start_s;
    bool in_report = false;

    static std::string normalize(std::string line) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() > DebugBundleCollector::kKernelLogMaxLineBytes)
            line.resize(DebugBundleCollector::kKernelLogMaxLineBytes);
        return line;
    }

    /// Note placed where the cap left lines out, so a reader knows the task
    /// table has a gap.
    std::string omission_note() const {
        return "[helix] " + std::to_string(report_omitted) + " lines of this OOM report not kept";
    }

    /// A report ends at its closing line ("Killed process" or a no-kill
    /// outcome), when a line arrives more than kKernelOomReportMaxGapS past its
    /// opening timestamp, when another report starts, or when the log ends.
    void close_report() {
        if (!in_report)
            return;
        in_report = false;
        report_start_s.reset();
        report_body_kept = 0;
        report_tail_kept = 0;
        if (report_omitted > 0) {
            report.push_back(omission_note());
            report_omitted = 0;
        }
        reports.push_back(std::move(report));
        report.clear();
        while (reports.size() > DebugBundleCollector::kKernelOomReportMaxReports)
            evict_one_report();
    }

    /// Whether @p r ended by killing helix-screen: the report a bundle about our
    /// own death exists to carry.
    static bool killed_helix(const std::vector<std::string>& r) {
        const size_t from = r.size() > 4 ? r.size() - 4 : 0;
        for (size_t i = from; i < r.size(); ++i) {
            if (helix::text_io::contains_ignore_case(r[i], "killed process") &&
                r[i].find("(helix-screen)") != std::string::npos)
                return true;
        }
        return false;
    }

    /// Drop the oldest report, other than the newest, that did not kill
    /// helix-screen; the oldest of all when every older one did.
    void evict_one_report() {
        const auto older_end = std::prev(reports.end());
        const auto other = std::find_if(reports.begin(), older_end,
                                        [](const auto& r) { return !killed_helix(r); });
        reports.erase(other != older_end ? other : reports.begin());
    }

    void feed(std::string line, size_t max_lines) {
        line = normalize(std::move(line));
        if (line.empty())
            return;
        // The kill lines go to `kept` whether or not they sit in a report, so
        // that list is the same with and without the reports.
        const bool kill_line = DebugBundleCollector::is_kernel_kill_line(line);
        if (kill_line) {
            ++matched;
            kept.push_back(line);
            while (kept.size() > max_lines)
                kept.pop_front();
        }
        if (DebugBundleCollector::is_kernel_oom_report_start(line)) {
            close_report();
            in_report = true;
            ++reports_matched;
            report_start_s = helix::kernel_log::stamp_seconds(line);
            report.push_back(std::move(line));
            report_body_kept = 1;
            return;
        }
        if (!in_report)
            return;
        // Close an unclosed report before keeping a line from a later moment
        // so unrelated kernel traffic cannot ride inside it.
        if (report_start_s) {
            if (const auto stamp = helix::kernel_log::stamp_seconds(line);
                stamp && std::fabs(*stamp - *report_start_s) >
                             DebugBundleCollector::kKernelOomReportMaxGapS) {
                close_report();
                return;
            }
        }
        // Everything up to the kill is the report: the invoking task, its call
        // trace, Mem-Info, the per-order free lists and the task table. Only
        // the OOM killer's own closing lines may pass the body cap, up to a
        // fixed reserve, so unrelated fault lines cannot grow the report.
        const bool ends = DebugBundleCollector::is_kernel_oom_report_end(line);
        const bool tail = ends || DebugBundleCollector::is_kernel_oom_report_tail(line);
        if (report_body_kept < DebugBundleCollector::kKernelOomReportMaxLines) {
            report.push_back(std::move(line));
            ++report_body_kept;
        } else if (tail && report_tail_kept < DebugBundleCollector::kKernelOomReportTailReserve) {
            if (report_omitted > 0) {
                report.push_back(omission_note());
                report_omitted = 0;
            }
            report.push_back(std::move(line));
            ++report_tail_kept;
        } else {
            ++report_omitted;
        }
        if (ends)
            close_report();
    }

    /// The section; closes a report still open at the end of the log.
    json to_section(const std::string& source) {
        close_report();
        json lines = json::array();
        for (const auto& l : kept)
            lines.push_back(DebugBundleCollector::sanitize_value(l));
        json oom_reports = json::array();
        for (const auto& r : reports) {
            json report_lines = json::array();
            for (const auto& l : r)
                report_lines.push_back(DebugBundleCollector::sanitize_value(l));
            oom_reports.push_back(std::move(report_lines));
        }
        return json{{"source", source},
                    {"matched", matched},
                    {"truncated", matched > kept.size()},
                    {"lines", lines},
                    {"oom_reports", oom_reports},
                    {"reports_matched", reports_matched},
                    {"reports_truncated", reports_matched > reports.size()}};
    }
};

/// Seconds since boot, the clock dmesg stamps its lines with; -1 if unknown.
double read_uptime_s() {
    std::ifstream f("/proc/uptime");
    double up = -1.0;
    if (f.good())
        f >> up;
    return f.fail() ? -1.0 : up;
}

} // namespace

bool DebugBundleCollector::is_kernel_kill_line(const std::string& line) {
    // Matched case-insensitively: "Out of memory: Killed process" and a memory
    // cgroup's "Memory cgroup out of memory" are the same finding. The fault
    // spellings cover x86 ("segfault", "general protection"), MIPS ("sending
    // SIGSEGV") and ARM ("Unhandled fault", "unhandled level N ... fault").
    static const std::vector<std::string> kNeedles = {
        "out of memory",   "killed process", "invoked oom-killer", "oom-kill:",
        "oom_reaper",      "segfault",       "general protection", "sending sigsegv",
        "unhandled fault", "unhandled level"};
    const std::string lower = helix::text_io::to_lower(line);
    return std::any_of(kNeedles.begin(), kNeedles.end(),
                       [&](const std::string& n) { return lower.find(n) != std::string::npos; });
}

bool DebugBundleCollector::is_kernel_oom_report_start(const std::string& line) {
    return helix::text_io::contains_ignore_case(line, "invoked oom-killer");
}

bool DebugBundleCollector::is_kernel_oom_report_end(const std::string& line) {
    const std::string lower = helix::text_io::to_lower(line);
    return lower.find("killed process") != std::string::npos ||
           lower.find("skip killing the task") != std::string::npos ||
           lower.find("is already exiting") != std::string::npos ||
           lower.find("no killable processes") != std::string::npos;
}

bool DebugBundleCollector::is_kernel_oom_report_tail(const std::string& line) {
    if (is_kernel_oom_report_end(line))
        return true;
    const std::string lower = helix::text_io::to_lower(line);
    return lower.find("oom-kill:") != std::string::npos ||
           lower.find("out of memory: kill") != std::string::npos;
}

json DebugBundleCollector::filter_kernel_log(const std::string& text, const std::string& source,
                                             size_t max_lines) {
    KernelKillLines acc;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line))
        acc.feed(std::move(line), max_lines);
    return acc.to_section(source);
}

json DebugBundleCollector::collect_kernel_log() {
    KernelKillLines acc;
    const std::string source = helix::kernel_log::read_lines(
        [&acc](std::string line) { acc.feed(std::move(line), kKernelLogMaxLines); },
        [&acc] { acc = KernelKillLines{}; });
    json section = source.empty()
                       ? json{{"source", "none"},
                              {"note", "kernel log not readable here (dmesg and /dev/kmsg denied "
                                       "or absent)"}}
                       : acc.to_section(source);

    // Kernel stamps are seconds since boot; uptime turns them into "how long ago".
    section["uptime_s"] = read_uptime_s();

    // The kernel log describes the machine HelixScreen runs on. Whether that is
    // also the printer's host decides whether a Klippy kill could appear in it.
    section["same_host_as_moonraker"] = moonraker_on_this_host();

    return section;
}

// =============================================================================
// Filament system info (AFC, Happy Hare, ACE, Spoolman, tool changers)
// =============================================================================

json DebugBundleCollector::filter_filament_objects(const json& object_list) {
    static const std::vector<std::string> prefixes = {
        "AFC", "mmu", "toolchanger", "tool ", "filament_switch_sensor", "filament_motion_sensor",
        // Creality CFS (K2 family): [box] is the CFS controller, [filament_rack]
        // is the slot-occupancy gate. Both expose state via printer.objects.query.
        // QIDI Box publishes box_stepper / box_config / box_extras under the same prefix.
        "box", "filament_rack",
        // klipper_openams: oams_manager, [oams N] units, [fps N] pressure sensors,
        // [filament_group T0] tool groups.
        "oams", "fps", "filament_group",
        // ACE: community drivers (ace, ace_manager, ace_instance_N) and
        // GoKlipper's filament_hub. AD5X IFS: ifs, ifs_materials, zmod_*.
        "ace", "filament_hub", "ifs", "zmod",
        // Snapmaker U1, and the dock-sensing extras of hotend changers.
        "filament_detect", "filament_feed", "filament_entangle", "print_task_config", "pin_watch",
        "medusahc"};

    json result = json::array();
    if (!object_list.is_array())
        return result;

    for (const auto& obj : object_list) {
        if (!obj.is_string())
            continue;
        std::string name = obj.get<std::string>();
        for (const auto& prefix : prefixes) {
            if (name.compare(0, prefix.size(), prefix) == 0) {
                result.push_back(name);
                break;
            }
        }
    }
    return result;
}

json DebugBundleCollector::filter_triage_objects(const json& object_list) {
    static const std::vector<std::string> bases = {"webhooks",
                                                   "configfile",
                                                   "idle_timeout",
                                                   "pause_resume",
                                                   "gcode_move",
                                                   "bed_mesh",
                                                   "probe",
                                                   "bltouch",
                                                   "smart_effector",
                                                   "beacon",
                                                   "cartographer",
                                                   "scanner",
                                                   "probe_eddy_current",
                                                   "heaters",
                                                   "quad_gantry_level",
                                                   "z_tilt",
                                                   "z_tilt_ng",
                                                   "exclude_object",
                                                   "system_stats",
                                                   "mcu",
                                                   "firmware_retraction"};

    json result = json::array();
    if (!object_list.is_array())
        return result;

    for (const auto& obj : object_list) {
        if (!obj.is_string())
            continue;
        const std::string name = obj.get<std::string>();
        for (const auto& base : bases) {
            if (name == base || name.rfind(base + " ", 0) == 0) {
                result.push_back(name);
                break;
            }
        }
    }
    return result;
}

std::string DebugBundleCollector::objects_query_path(const json& names) {
    std::string query = "/printer/objects/query?";
    bool first = true;
    for (const auto& n : names) {
        if (!n.is_string())
            continue;
        if (!first)
            query += '&';
        first = false;
        const std::string name = n.get<std::string>();
        for (char c : name) {
            if (c == ' ')
                query += "%20";
            else
                query += c;
        }
        if (name == "configfile")
            query += "=warnings";
    }
    return query;
}

json DebugBundleCollector::bound_status(json status, size_t max_field_bytes,
                                        size_t max_total_bytes) {
    if (!status.is_object())
        return status;

    std::vector<std::pair<size_t, std::string>> sizes;
    size_t total = 0;
    for (auto obj = status.begin(); obj != status.end(); ++obj) {
        if (obj.value().is_object()) {
            for (auto field = obj.value().begin(); field != obj.value().end(); ++field) {
                const size_t bytes = field.value().dump().size();
                if (bytes <= max_field_bytes)
                    continue;
                json summary{{"omitted_bytes", bytes}};
                if (field.value().is_array() || field.value().is_object()) {
                    summary["length"] = field.value().size();
                }
                if (field.value().is_array() && !field.value().empty() &&
                    field.value()[0].is_array()) {
                    summary["shape"] = json::array({field.value().size(), field.value()[0].size()});
                }
                field.value() = summary;
            }
        }
        const size_t bytes = obj.value().dump().size();
        sizes.emplace_back(bytes, obj.key());
        total += bytes;
    }

    std::sort(sizes.begin(), sizes.end(), std::greater<>());
    for (const auto& [bytes, key] : sizes) {
        if (total <= max_total_bytes)
            break;
        status[key] = json{{"omitted_bytes", bytes}};
        total -= bytes;
    }
    return status;
}

json DebugBundleCollector::fetch_object_list(const std::string& base_url) {
    json resp = moonraker_get(base_url, "/printer/objects/list");
    if (resp.contains("result") && resp["result"].contains("objects") &&
        resp["result"]["objects"].is_array()) {
        return resp["result"]["objects"];
    }
    return resp.contains("error") ? resp : json{{"error", "No objects in /printer/objects/list"}};
}

json DebugBundleCollector::collect_klipper_status(const std::string& base_url,
                                                  const json& object_list) {
    if (!object_list.is_array())
        return object_list;
    return query_objects_bounded(base_url, filter_triage_objects(object_list));
}

json DebugBundleCollector::query_objects_bounded(const std::string& base_url, const json& names) {
    if (names.empty())
        return json::object();
    return bound_response(moonraker_get(base_url, objects_query_path(names)), "status");
}

json DebugBundleCollector::bound_response(json resp, const char* map_key) {
    if (resp.contains("result") && resp["result"].contains(map_key)) {
        resp["result"][map_key] = bound_status(resp["result"][map_key]);
    }
    return sanitize_json(resp);
}

json DebugBundleCollector::extract_gcode_macro_names(const json& object_list) {
    static constexpr const char* PREFIX = "gcode_macro ";
    static constexpr size_t PREFIX_LEN = 12; // strlen("gcode_macro ")

    json result = json::array();
    if (!object_list.is_array())
        return result;

    for (const auto& obj : object_list) {
        if (!obj.is_string())
            continue;
        const std::string name = obj.get<std::string>();
        if (name.compare(0, PREFIX_LEN, PREFIX) != 0)
            continue;
        // Store the bare name: "gcode_macro A_CHANGE_FILAMENT" -> "A_CHANGE_FILAMENT".
        // A macro named exactly "gcode_macro " with nothing after it is not a
        // thing Klipper accepts, but an empty push would read as a real entry.
        if (name.size() <= PREFIX_LEN)
            continue;
        result.push_back(name.substr(PREFIX_LEN));
        if (result.size() >= kMaxGcodeMacroNames)
            break;
    }
    return result;
}

json DebugBundleCollector::collect_filament_system_info(const json& object_list) {
    json fs;
    std::string base_url = get_moonraker_url();

    if (base_url.empty()) {
        spdlog::debug("[DebugBundle] Moonraker not connected, skipping filament system info");
        fs["object_list"] = json::array();
        fs["gcode_macros"] = json::array();
        fs["object_state"] = json{{"error", "Not connected"}};
        fs["spoolman_status"] = json{{"error", "Not connected"}};
        fs["afc_version"] = json{{"error", "Not connected"}};
        fs["mmu_version"] = json{{"error", "Not connected"}};
        return fs;
    }

    spdlog::info("[DebugBundle] Collecting filament system info from {}", base_url);

    // Phase 1: Discover filament-related Klipper objects
    json discovered = json::array();
    json macro_names = json::array();
    size_t total_macros = 0;
    try {
        discovered = filter_filament_objects(object_list);
        macro_names = extract_gcode_macro_names(object_list);
        for (const auto& obj : object_list) {
            if (obj.is_string() && obj.get<std::string>().rfind("gcode_macro ", 0) == 0) {
                ++total_macros;
            }
        }
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] object_list discovery failed: {}", e.what());
    }
    fs["object_list"] = discovered;
    // Names only - see extract_gcode_macro_names(). NOT folded into
    // object_list, which drives the objects/query batch below.
    fs["gcode_macros"] = macro_names;
    if (total_macros > macro_names.size()) {
        fs["gcode_macros_truncated"] =
            json{{"captured", macro_names.size()}, {"total", total_macros}};
        spdlog::info("[DebugBundle] gcode_macro names truncated: {} of {} captured",
                     macro_names.size(), total_macros);
    }

    // Phase 2: Batch query all discovered objects
    if (!discovered.empty()) {
        try {
            fs["object_state"] = query_objects_bounded(base_url, discovered);
        } catch (const std::exception& e) {
            spdlog::debug("[DebugBundle] filament object_state query failed: {}", e.what());
            fs["object_state"] = json{{"error", e.what()}};
        }
    } else {
        fs["object_state"] = json::object();
    }

    // Phase 3: Additional endpoints. Every section records its own failure: a
    // missing endpoint is diagnostic data about the printer, not a reason to
    // drop the rest of the bundle.
    const auto capture = [&](const char* key, const std::string& endpoint) {
        try {
            fs[key] = sanitize_json(moonraker_get(base_url, endpoint));
        } catch (const std::exception& e) {
            spdlog::debug("[DebugBundle] {} failed: {}", key, e.what());
            fs[key] = json{{"error", e.what()}};
        }
    };

    capture("spoolman_status", "/server/spoolman/status");
    capture("afc_version", "/server/database/item?namespace=afc-install");
    capture("mmu_version", "/server/database/item?namespace=mmu-install");

    // The per-lane override records. These decide the colour, material and
    // Spoolman link the UI actually shows, so a filament-identity report that
    // lacks them can only be answered by reading code.
    json overrides = json::object();
    for (const auto& ns : filament_override_namespaces()) {
        try {
            overrides[ns] =
                sanitize_json(moonraker_get(base_url, "/server/database/item?namespace=" + ns));
        } catch (const std::exception& e) {
            spdlog::debug("[DebugBundle] override namespace {} failed: {}", ns, e.what());
            overrides[ns] = json{{"error", e.what()}};
        }
    }
    fs["slot_overrides"] = overrides;

    // Namespace NAMES only, never their values. Enough to tell whether a
    // namespace we have never captured exists on this printer, at no risk.
    capture("database_namespaces", "/server/database/list");

    return fs;
}

std::vector<std::string> DebugBundleCollector::filament_override_namespaces() {
    // "lane_data" is the shared, cooperative namespace (AD5X IFS, ACE, CFS,
    // Snapmaker, plus AFC and Happy Hare's bypass-lane publishes). AFC and
    // Happy Hare keep their own records privately because their Klipper
    // plugins own lane_data and AFC rewrites it wholesale on every boot; ACE
    // does while the ACEPRO driver writes lane_data.
    return {"lane_data", "helix-screen-afc-overrides", "helix-screen-hh-overrides",
            "helix-screen-ace-overrides"};
}

// =============================================================================
// Platform-specific diagnostic files
// =============================================================================

enum class PlatformFileFormat { JSON, TEXT };

struct PlatformFile {
    std::string name;           // Logical name used as bundle key
    std::string moonraker_path; // Path rooted at Moonraker base URL
    PlatformFileFormat format;
};

// Returns the platform-specific files to capture, from the platform table.
// moonraker_path is rooted at the Moonraker base URL. Empty list = nothing to
// collect.
//
// Keep entries small (a few KB each) — this is the debug-bundle hot path. For
// larger files, route through a dedicated capture with a size cap.
static std::vector<PlatformFile> platform_diagnostic_files(const std::string& platform) {
    std::vector<PlatformFile> files;
    const auto* info = helix::platform::find(platform);
    if (!info) {
        return files;
    }
    for (const auto& path : info->diagnostic_files) {
        std::string name = path.substr(path.rfind('/') + 1);
        const bool is_json = name.size() > 5 && name.compare(name.size() - 5, 5, ".json") == 0;
        files.push_back(
            {std::move(name), path, is_json ? PlatformFileFormat::JSON : PlatformFileFormat::TEXT});
    }
    return files;
}

// Fetch a text file from Moonraker. Returns body + HTTP status; an HTTP-status
// of 404 is a normal "not present on this device" signal callers should treat
// as skip-silently. Truncates the body at kMaxTextBytes to keep bundles small.
static RawHttpResult http_get_text(const std::string& base_url, const std::string& endpoint,
                                   int timeout_sec) {
    auto raw = http_get_raw(base_url, endpoint, timeout_sec);
    // Cap text-file capture at 256 KB. Diagnostic files we currently ship are
    // < 8 KB; the cap is a guardrail against future entries that grow large.
    constexpr size_t kMaxTextBytes = 256 * 1024;
    if (raw.body.size() > kMaxTextBytes) {
        raw.body.resize(kMaxTextBytes);
        raw.body += "\n[truncated]\n";
    }
    return raw;
}

json DebugBundleCollector::collect_platform_files() {
    json result = json::object();
    const std::string platform = helix::platform::current_key();
    auto files = platform_diagnostic_files(platform);
    if (files.empty()) {
        return result;
    }

    const std::string base_url = get_moonraker_url();
    if (base_url.empty()) {
        spdlog::debug("[DebugBundle] Moonraker not connected, skipping platform files");
        return result;
    }

    spdlog::info("[DebugBundle] Collecting {} platform file(s) for platform '{}'", files.size(),
                 platform);

    for (const auto& f : files) {
        if (f.format == PlatformFileFormat::JSON) {
            json fetched = moonraker_get(base_url, f.moonraker_path);
            // Files that Moonraker can't serve come back as {"error": "..."};
            // skip 404 silently (file simply doesn't exist on this device —
            // common on non-zmod AD5M installs), keep other errors inline.
            if (fetched.is_object() && fetched.contains("error")) {
                std::string err = fetched["error"].get<std::string>();
                if (err.find("HTTP 404") != std::string::npos) {
                    spdlog::debug("[DebugBundle] platform file '{}' not present (404)", f.name);
                    continue;
                }
                result[f.name] = fetched;
                continue;
            }
            result[f.name] = sanitize_json(fetched);
        } else {
            auto raw = http_get_text(base_url, f.moonraker_path, 15);
            if (raw.status == 404) {
                spdlog::debug("[DebugBundle] platform file '{}' not present (404)", f.name);
                continue;
            }
            if (raw.status < 200 || raw.status >= 300) {
                result[f.name] = json{
                    {"error", "HTTP " + std::to_string(raw.status) + " from " + f.moonraker_path}};
                continue;
            }
            // Line-by-line sanitize so the multi-line file body doesn't trip
            // sanitize_value()'s 4 KB ReDoS guard (which would redact the
            // whole file as [REDACTED_LONG_VALUE]).
            result[f.name] = sanitize_text_block(raw.body);
        }
    }

    return result;
}

// =============================================================================
// printer.cfg + its [include] tree
// =============================================================================

std::vector<std::string> DebugBundleCollector::parse_include_patterns(const std::string& body) {
    return helix::system::extract_includes(body);
}

std::vector<std::string>
DebugBundleCollector::resolve_include_pattern(const std::string& pattern,
                                              const std::string& including_file,
                                              const std::vector<std::string>& available) {
    // Klipper resolves an include relative to the directory of the file that
    // contains it, so an include inside "mod/a.cfg" of "b.cfg" means
    // "mod/b.cfg".
    std::string base;
    const size_t slash = including_file.find_last_of('/');
    if (slash != std::string::npos) {
        base = including_file.substr(0, slash + 1);
    }
    std::string full = (!pattern.empty() && pattern.front() == '/') ? pattern : base + pattern;

    // Collapse a leading "./" so "./foo.cfg" matches the listing's "foo.cfg".
    if (full.compare(0, 2, "./") == 0) {
        full = full.substr(2);
    }

    std::vector<std::string> matches;
    for (const auto& path : available) {
        if (helix::system::config_glob_match(full, path)) {
            matches.push_back(path);
        }
    }
    return matches;
}

json DebugBundleCollector::walk_include_tree(const std::string& root,
                                             const std::vector<std::string>& available,
                                             const ConfigFetcher& fetch, std::string* truncated_out,
                                             size_t* bytes_out) {
    json files = json::object();
    size_t total_bytes = 0;
    std::string truncate_reason;

    // Breadth-first over the include tree, deduped: a config included from two
    // places is fetched once, and an include cycle terminates.
    std::vector<std::string> queue{root};
    std::set<std::string> seen{root};

    for (size_t i = 0; i < queue.size(); ++i) {
        // By value, not by reference: the include loop below pushes onto `queue`,
        // and the reallocation that follows would leave a reference to queue[i]
        // dangling for every pattern after the first match.
        const std::string path = queue[i];

        if (files.size() >= kMaxConfigFiles) {
            truncate_reason = "file count";
            break;
        }
        if (total_bytes >= kMaxConfigBytes) {
            truncate_reason = "byte budget";
            break;
        }

        const ConfigFetchResult raw = fetch(path);
        if (raw.status == 404) {
            // A stale [include] of a deleted file is a Klipper startup error,
            // not our problem to report; note it and move on.
            spdlog::debug("[DebugBundle] config '{}' not present (404)", path);
            continue;
        }
        if (raw.status < 200 || raw.status >= 300) {
            files[path] = json{{"error", "HTTP " + std::to_string(raw.status)}};
            continue;
        }

        total_bytes += raw.body.size();
        // Per-LINE sanitize: sanitize_value() replaces any string over 4 KB
        // with [REDACTED_LONG_VALUE], so handing it a whole config would redact
        // the entire file. Line granularity still catches the things that
        // actually appear in a printer.cfg - notification macros carrying
        // Pushover/Telegram tokens, camera and Spoolman URLs with embedded
        // credentials, [include] paths carrying a home-directory username.
        files[path] = sanitize_text_block(raw.body);

        for (const auto& pattern : parse_include_patterns(raw.body)) {
            for (const auto& match : resolve_include_pattern(pattern, path, available)) {
                if (seen.insert(match).second) {
                    queue.push_back(match);
                }
            }
        }
    }

    if (truncated_out)
        *truncated_out = truncate_reason;
    if (bytes_out)
        *bytes_out = total_bytes;
    return files;
}

json DebugBundleCollector::collect_printer_config() {
    json result = json::object();
    const std::string base_url = get_moonraker_url();
    if (base_url.empty()) {
        spdlog::debug("[DebugBundle] Moonraker not connected, skipping printer config");
        return result;
    }

    // The config-root listing is what turns a glob include into filenames. If
    // it fails we can still ship printer.cfg itself, just without its tree.
    std::vector<std::string> available;
    try {
        auto listing = moonraker_get(base_url, "/server/files/list?root=config");
        if (listing.contains("result") && listing["result"].is_array()) {
            for (const auto& entry : listing["result"]) {
                if (entry.is_object() && entry.contains("path") && entry["path"].is_string()) {
                    available.push_back(entry["path"].get<std::string>());
                }
            }
        }
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] config listing failed: {}", e.what());
    }

    size_t total_bytes = 0;
    std::string truncate_reason;
    json files = walk_include_tree(
        "printer.cfg", available,
        [&base_url](const std::string& path) {
            auto raw = http_get_text(base_url, "/server/files/config/" + path, 15);
            return ConfigFetchResult{raw.status, std::move(raw.body)};
        },
        &truncate_reason, &total_bytes);

    result["files"] = files;
    result["bytes"] = total_bytes;
    if (!truncate_reason.empty()) {
        result["truncated"] = truncate_reason;
        spdlog::info("[DebugBundle] printer config capture truncated ({}) after {} file(s)",
                     truncate_reason, files.size());
    }
    spdlog::info("[DebugBundle] Collected {} config file(s), {} bytes", files.size(), total_bytes);
    return result;
}

// =============================================================================
// Klipper / Moonraker log tails (via HTTP Range for memory safety)
// =============================================================================

/// Collapse digit runs so lines that differ only by numbers share a shape:
/// "Stats 14645.9: ... sysload=0.60" and "Stats 14646.9: ... sysload=0.58"
/// both become "Stats N.N: ... sysload=N.N".
static bool is_hex_digit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/// End of a Python bytes literal (b'...' or b"...") opening at `i`, or npos.
static size_t bytes_literal_end(const std::string& line, size_t i) {
    if (line[i] != 'b' || i + 1 >= line.size() || (line[i + 1] != '\'' && line[i + 1] != '"'))
        return std::string::npos;
    if (i > 0 && (std::isalnum(static_cast<unsigned char>(line[i - 1])) || line[i - 1] == '_'))
        return std::string::npos; // the tail of a word, not a literal
    const char quote = line[i + 1];
    for (size_t j = i + 2; j < line.size(); ++j) {
        if (line[j] == '\\')
            ++j;
        else if (line[j] == quote)
            return j + 1;
    }
    return std::string::npos;
}

/// A line's shape: every number folded to N, so repeats of one message collapse.
/// A number runs on through hex digits (0x1a, 3f), and a Python bytes literal
/// folds whole, because serial-bus logging (a Creality CFS polls over RS-485)
/// prints a fresh payload on every line of otherwise identical chatter.
static std::string line_shape(const std::string& line) {
    std::string shape;
    shape.reserve(line.size());
    size_t i = 0;
    while (i < line.size()) {
        const size_t literal_end = bytes_literal_end(line, i);
        if (literal_end != std::string::npos) {
            shape += "b'N'";
            i = literal_end;
            continue;
        }
        const char c = line[i];
        if (c >= '0' && c <= '9') {
            shape += 'N';
            ++i;
            if (c == '0' && i < line.size() && (line[i] == 'x' || line[i] == 'X'))
                ++i;
            while (i < line.size() && is_hex_digit(line[i]))
                ++i;
            continue;
        }
        shape += c;
        ++i;
    }
    return shape;
}

/// Klipper's config dump markers (klippy/configfile.py, PrinterConfig::log_config).
/// The whole of printer.cfg is written between them on every start and on every
/// log rollover.
static constexpr const char* kKlipperConfigHeader = "===== Config file =====";
static constexpr const char* kKlipperConfigFooter = "=======================";

/// Klipper's per-second runtime stats line. Used as the discriminator for an
/// orphan footer: the config dump contains no line starting with "Stats " (the
/// dump indents every continuation with a tab, and config keys are lowercase),
/// while a live log window is saturated with them. Measured on Vger1700's
/// printer.log: 0 before the footer, 3284 after.
static constexpr const char* kKlipperStatsPrefix = "Stats ";

/// Positional backstop for a lone footer, used alongside the "no Stats yet"
/// rule above. Deliberately generous: a real AD5X+ZMOD dump is 6668 lines, not
/// the ~1300 this was first written against, so a tight bound silently skips
/// the elision whenever the fetch cuts near the top of a dump. The Stats rule
/// is what actually prevents over-reach; this only caps the damage in a window
/// that somehow contains no runtime output at all.
static constexpr size_t kOrphanFooterMaxIndex = 25000;

/// Drop Klipper's config dump(s) from a raw log window, in place.
///
/// Every line of printer.cfg is a distinct shape, so shape-collapse keeps all of
/// them and the dump crowds out the events the bundle was uploaded to explain.
/// It is not incidental: pressing "Restart Klipper" on HelixScreen's own Klipper
/// recovery dialog re-dumps the config, so the bundles most likely to carry a
/// shutdown are the ones most likely to have buried it.
///
/// Two shapes, both real:
///   - Paired: header and footer both in the window. Drop the span.
///   - Head-truncated: the fetch starts mid-dump, so only the footer survives.
///     This is what actually ships — all three AD5X bundles measured
///     (4QA7SZAM 84%, LYGVE39Y 63%, XSNN7PX5 58% of the payload) look like this,
///     and a paired-only rule would have recovered nothing from any of them.
///
/// A header with no footer is left alone: the dump runs past the end of the
/// window, and dropping to end-of-input would discard the newest lines, which is
/// where the shutdown lives.
static void strip_klipper_config_dumps(std::vector<std::string>& lines) {
    std::vector<std::string> out;
    out.reserve(lines.size());

    size_t header_at = std::string::npos; // index of an open, unterminated header
    size_t dumps_closed = 0;
    bool runtime_output_seen = false; // a "Stats " line means we are past any dump
    auto note_elision = [&out](size_t count) {
        if (count == 0)
            return;
        out.push_back("[helix] elided " + std::to_string(count) + " lines of Klipper config dump");
    };

    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string& line = lines[i];

        if (header_at != std::string::npos) {
            if (line == kKlipperConfigFooter) {
                note_elision(i - header_at + 1);
                header_at = std::string::npos;
                ++dumps_closed;
            }
            continue; // inside the dump: header, body, and footer all go
        }

        if (line == kKlipperConfigHeader) {
            header_at = i;
            continue;
        }

        // Orphan footer: the byte-range fetch cut the header off mid-dump, so
        // everything before it is config body and goes with it. Three conditions
        // keep that from reaching across real content:
        //   - no dump has closed yet, so this stays a head-of-window rule;
        //   - no runtime "Stats " line has been seen, which is what actually
        //     distinguishes a cut-off dump from a stray rule line in a live log;
        //   - a generous positional backstop for a window with no runtime output.
        if (line == kKlipperConfigFooter && dumps_closed == 0 && !runtime_output_seen &&
            i <= kOrphanFooterMaxIndex) {
            out.clear();
            note_elision(i + 1);
            ++dumps_closed;
            continue;
        }

        if (!runtime_output_seen && line.rfind(kKlipperStatsPrefix, 0) == 0) {
            runtime_output_seen = true;
        }
        out.push_back(line);
    }

    // Header with no footer: the dump runs past the end of the window. Ship its
    // body rather than drop the newest lines, which is where the shutdown lives.
    if (header_at != std::string::npos) {
        out.insert(out.end(), lines.begin() + static_cast<std::ptrdiff_t>(header_at), lines.end());
    }

    lines = std::move(out);
}

std::string DebugBundleCollector::condense_klipper_log(const std::string& raw, int max_repeats,
                                                       int tail_lines) {
    std::vector<std::string> lines;
    {
        std::istringstream stream(raw);
        std::string line;
        while (std::getline(stream, line)) {
            lines.push_back(std::move(line));
        }
    }
    if (lines.empty()) {
        return {};
    }

    // Before shape-collapse: the dump is pure unique shapes, so it survives the
    // collapse intact and would spend the whole line budget on printer.cfg.
    strip_klipper_config_dumps(lines);
    if (lines.empty()) {
        return {};
    }

    const size_t keep_repeats = max_repeats < 0 ? 0 : static_cast<size_t>(max_repeats);
    const size_t keep_tail =
        std::min(lines.size(), tail_lines < 0 ? size_t{0} : static_cast<size_t>(tail_lines));
    const size_t cut = lines.size() - keep_tail; // [cut, end) ships verbatim

    // Pass 1: how often does each shape occur outside the verbatim tail?
    std::unordered_map<std::string, size_t> shape_total;
    for (size_t i = 0; i < cut; ++i) {
        shape_total[line_shape(lines[i])]++;
    }

    // Pass 2: for a shape that recurs more than keep_repeats times, keep only its
    // LAST keep_repeats occurrences — in place, so ordering is never disturbed.
    // Recent repeats beat old ones: the values near the failure are the ones
    // worth reading.
    std::unordered_map<std::string, size_t> shape_seen;
    std::string out;
    auto emit = [&out](const std::string& s) {
        if (!out.empty())
            out += '\n';
        out += s;
    };

    for (size_t i = 0; i < lines.size(); ++i) {
        if (i >= cut) { // verbatim tail: the shutdown dump lives here
            emit(lines[i]);
            continue;
        }
        const std::string shape = line_shape(lines[i]);
        const size_t total = shape_total[shape];
        if (total <= keep_repeats) {
            emit(lines[i]); // rare enough to be interesting on its own
            continue;
        }
        if (++shape_seen[shape] > total - keep_repeats) {
            emit(lines[i]);
        }
    }

    return out;
}

namespace {

/// The shared back half of every log tail: condense, keep the last
/// @p num_lines lines, scrub. Condensing runs BEFORE the line cap so the line
/// budget is spent on events rather than on Klipper's per-second Stats spam.
std::string shape_log_tail(std::string body, int num_lines, int condense_max_repeats,
                           const std::string& what) {
    if (condense_max_repeats > 0) {
        size_t raw_bytes = body.size();
        body = DebugBundleCollector::condense_klipper_log(body, condense_max_repeats);
        spdlog::debug("[DebugBundle] Condensed {} to {} bytes from {}", raw_bytes, body.size(),
                      what);
    }

    std::istringstream stream(body);
    std::deque<std::string> lines;
    std::string line;
    while (std::getline(stream, line)) {
        lines.push_back(std::move(line));
        if (static_cast<int>(lines.size()) > num_lines) {
            lines.pop_front();
        }
    }

    std::string joined;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i > 0)
            joined += '\n';
        joined += lines[i];
    }
    return DebugBundleCollector::sanitize_text_block(joined);
}

/// The last @p max_bytes of @p path, starting at a line boundary; "" when the
/// file cannot be read.
std::string read_file_tail_bytes(const std::string& path, size_t max_bytes) {
    std::ifstream f(path, std::ios::binary);
    if (!f.good())
        return {};
    f.seekg(0, std::ios::end);
    const std::streamoff size = f.tellg();
    if (size <= 0)
        return {};
    const std::streamoff start = size > static_cast<std::streamoff>(max_bytes)
                                     ? size - static_cast<std::streamoff>(max_bytes)
                                     : 0;
    f.seekg(start);
    std::string body(static_cast<size_t>(size - start), '\0');
    f.read(body.data(), static_cast<std::streamsize>(body.size()));
    body.resize(static_cast<size_t>(f.gcount()));
    if (start > 0) {
        const size_t nl = body.find('\n');
        body = nl == std::string::npos ? std::string{} : body.substr(nl + 1);
    }
    return body;
}

} // namespace

std::string DebugBundleCollector::fetch_log_tail(const std::string& base_url,
                                                 const std::string& endpoint, int num_lines,
                                                 int tail_bytes, int condense_max_repeats,
                                                 int* raw_bytes_out) {
    if (raw_bytes_out)
        *raw_bytes_out = 0;
    try {
        auto req = std::make_shared<HttpRequest>();
        req->method = HTTP_GET;
        req->url = base_url + endpoint;
        req->timeout = 15;

        // Request only the last chunk using HTTP Range
        // "bytes=-N" means "last N bytes of the file"
        req->headers["Range"] = "bytes=-" + std::to_string(tail_bytes);

        auto resp = requests::request(req);
        if (!resp) {
            spdlog::debug("[DebugBundle] No response fetching {}", endpoint);
            return {};
        }

        int status = static_cast<int>(resp->status_code);

        // 206 = partial content (range honored), 200 = full file (range not supported)
        if (status == 200) {
            // Server returned the full file -- check size before processing
            if (resp->body.size() > 5 * 1024 * 1024) {
                spdlog::warn("[DebugBundle] {} is too large ({} bytes), skipping", endpoint,
                             resp->body.size());
                return {};
            }
        } else if (status == 416) {
            // Range not satisfiable (file smaller than requested range) — retry without Range
            spdlog::debug("[DebugBundle] 416 for {}, retrying without Range header", endpoint);
            auto retry_req = std::make_shared<HttpRequest>();
            retry_req->method = HTTP_GET;
            retry_req->url = base_url + endpoint;
            retry_req->timeout = 15;
            resp = requests::request(retry_req);
            if (!resp)
                return {};
            status = static_cast<int>(resp->status_code);
            if (status < 200 || status >= 300)
                return {};
            // Small file — no size concern, fall through to line parsing
        } else if (status != 206) {
            spdlog::debug("[DebugBundle] HTTP {} fetching {}", status, endpoint);
            return {};
        }

        std::string body = std::move(resp->body);

        // Report the fetched size before any condensing: this is what the caller
        // compares against tail_bytes to decide whether the window was actually
        // spent. Measured here rather than on the return value, which condensing
        // shrinks ~10x and which would make "the log filled its budget" never true.
        if (raw_bytes_out)
            *raw_bytes_out = static_cast<int>(body.size());

        // If we got a partial response (206), the first line is likely truncated -- drop it
        if (status == 206) {
            size_t nl = body.find('\n');
            body = (nl == std::string::npos) ? std::string{} : body.substr(nl + 1);
        }

        spdlog::debug("[DebugBundle] Fetched {} bytes from {} (HTTP {})", body.size(), endpoint,
                      status);
        return shape_log_tail(std::move(body), num_lines, condense_max_repeats, endpoint);
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] Exception fetching {}: {}", endpoint, e.what());
        return {};
    }
}

// Both log collectors fetch through Moonraker, which is unavailable in exactly
// the case where these logs matter most: AD5X bundles TAU4PW4H / 865DXBQ7 carry
// no klipper_log and no moonraker_log because the HTTP endpoint serving them was
// refused, while both files sat on the local disk the whole time. moonraker.log
// in particular is the one artefact that would say why Moonraker stopped.
std::string DebugBundleCollector::collect_local_log_tail(const std::string& log_name, int num_lines,
                                                         int condense_max_repeats,
                                                         LogOrigin* origin) {
    // A remote printer's logs are not on our disk, and reading a same-named file
    // here would attribute this machine's logs to the printer.
    if (!moonraker_on_this_host())
        return {};

    const auto paths =
        helix::diag::candidate_log_paths(helix::diag::find_moonraker_processes(), log_name);
    if (paths.empty()) {
        spdlog::debug("[DebugBundle] No local path found for {} (no daemon argv to derive it from)",
                      log_name);
        return {};
    }

    helix::logs::TailSource source;
    std::string body = helix::logs::tail_file(paths, num_lines, &source);
    if (body.empty())
        return {};
    spdlog::info("[DebugBundle] Read {} from local disk ({} candidate path(s))", log_name,
                 paths.size());
    // Defaults, as at the HTTP call site: the second parameter is stats_context,
    // not a line count.
    if (condense_max_repeats > 0)
        body = condense_klipper_log(body, condense_max_repeats);
    if (origin != nullptr)
        *origin = LogOrigin{"local", source.path, source.modified};
    return local_log_source_line(source.path, source.modified, std::time(nullptr)) + "\n" +
           sanitize_text_block(body);
}

std::string DebugBundleCollector::local_log_source_line(const std::string& path,
                                                        std::time_t modified, std::time_t now) {
    const std::string when = iso_utc(modified);
    const long long age = static_cast<long long>(now) - static_cast<long long>(modified);
    std::string age_text;
    if (age < 0) {
        age_text = "after this bundle's clock";
    } else if (age < 3600) {
        age_text = fmt::format("{} min before this bundle", age / 60);
    } else if (age < 172800) {
        age_text = fmt::format("{} h before this bundle", age / 3600);
    } else {
        age_text = fmt::format("{} days before this bundle", age / 86400);
    }
    return fmt::format("[read from local disk: {}, last written {} ({})]", path, when, age_text);
}

std::string DebugBundleCollector::pick_rotated_sibling(const std::vector<LogFileEntry>& listing,
                                                       const std::vector<std::string>& stems) {
    const LogFileEntry* best = nullptr;

    for (const auto& e : listing) {
        // Root-level only. A nested "mod/init.log.1" is another component's file
        // even when the basename would match.
        if (e.path.find('/') != std::string::npos)
            continue;

        for (const auto& stem : stems) {
            // Exactly "<stem>." + a non-empty suffix. The trailing dot is what
            // keeps "printer.log" from claiming "printer.log_backup.1" or
            // "printer.logger.2", and requiring a suffix excludes the active file.
            if (e.path.size() <= stem.size() + 1)
                continue;
            if (e.path.compare(0, stem.size(), stem) != 0 || e.path[stem.size()] != '.')
                continue;

            if (best == nullptr || e.modified > best->modified)
                best = &e;
            break;
        }
    }

    return best ? best->path : std::string{};
}

std::vector<DebugBundleCollector::LogFileEntry>
DebugBundleCollector::fetch_log_listing(const std::string& base_url) {
    std::vector<LogFileEntry> out;
    if (base_url.empty())
        return out;

    try {
        auto resp = moonraker_get(base_url, "/server/files/list?root=logs");
        if (!resp.is_object() || !resp.contains("result") || !resp["result"].is_array())
            return out;

        for (const auto& item : resp["result"]) {
            if (!item.is_object() || !item.contains("path") || !item["path"].is_string())
                continue;
            LogFileEntry e;
            e.path = item["path"].get<std::string>();
            if (item.contains("size") && item["size"].is_number())
                e.size = item["size"].get<uint64_t>();
            if (item.contains("modified") && item["modified"].is_number())
                e.modified = item["modified"].get<double>();
            out.push_back(std::move(e));
        }
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] Log listing failed: {}", e.what());
    }
    return out;
}

/// Prepend the newest rotated predecessor when the active log is too short to
/// have used its byte budget.
///
/// The predicate is the point: if the active log already fills the window we
/// were willing to spend, it reaches as far back as we can afford and there is
/// nothing to gain. It is only when the active log is SHORT that the window has
/// unspent room — and a short active log is exactly the fingerprint of the case
/// that burned us, a restart or reboot after the incident. So the extra GET
/// costs nothing in the common case and fires precisely when the evidence has
/// moved next door.
///
/// `active_raw_bytes` must be the PRE-CONDENSE fetch size. Measuring
/// active_body.size() instead compares a condensed body (~340 KB) against a raw
/// budget (4 MiB), so the predicate is true for every log that ever existed and
/// the "cheap in the common case" branch becomes a second multi-MiB GET plus a
/// second full condense pass on every bundle — on the 473 MB devices this code
/// exists to serve.
std::string DebugBundleCollector::prepend_rotated_predecessor(const std::string& base_url,
                                                              const std::vector<std::string>& stems,
                                                              const std::string& active_body,
                                                              int active_raw_bytes, int tail_bytes,
                                                              int num_lines,
                                                              int condense_max_repeats) {
    const auto used = active_raw_bytes;
    if (used >= tail_bytes)
        return active_body; // window already spent; nothing older is affordable

    auto listing = fetch_log_listing(base_url);
    const std::string sibling = pick_rotated_sibling(listing, stems);
    if (sibling.empty())
        return active_body;

    const int remaining = tail_bytes - used;
    auto older = fetch_log_tail(base_url, "/server/files/logs/" + sibling, num_lines, remaining,
                                condense_max_repeats);
    if (older.empty())
        return active_body;

    spdlog::info("[DebugBundle] Active log short ({} B); prepended {} ({} B)", used, sibling,
                 older.size());
    // Older first: the two halves are contiguous in time, and a reader scanning
    // downward should move forward through the incident, not backward.
    return older + "\n[helix] ---- rotated boundary: " + sibling +
           " above, active log below ----\n" + active_body;
}

std::string DebugBundleCollector::collect_klipper_log_tail(int num_lines, LogOrigin* origin) {
    std::string base_url = get_moonraker_url();
    if (base_url.empty())
        return collect_local_log_tail("klippy.log", num_lines, kKlipperCondenseMaxRepeats, origin);
    int raw_bytes = 0;
    auto body = fetch_log_tail(base_url, "/server/files/klippy.log", num_lines, kKlipperTailBytes,
                               kKlipperCondenseMaxRepeats, &raw_bytes);
    if (body.empty())
        return collect_local_log_tail("klippy.log", num_lines, kKlipperCondenseMaxRepeats, origin);

    // klippy.log is the fragile one. Klipper's handler rotates on a clock jump,
    // and an RTC-less printer jumps its clock on every boot — Vger1700's device
    // carried both printer.log.1970-01-01 and printer.log.2025-12-31 as proof.
    // "klippy.log" is a Moonraker alias; on AD5M/AD5X the real file is
    // printer.log, so rotations must be matched under both names.
    static const std::vector<std::string> kStems = {"klippy.log", "printer.log"};

    std::time_t served_modified = 0;
    for (const auto& e : fetch_log_listing(base_url)) {
        if (std::find(kStems.begin(), kStems.end(), e.path) != kStems.end()) {
            served_modified = static_cast<std::time_t>(e.modified);
            break;
        }
    }

    // Moonraker serves <its data dir>/logs/klippy.log, but Klippy writes
    // wherever its -l points. When the running klippy.py's own file is newer,
    // the served copy is some earlier session's and the live one is the evidence.
    if (moonraker_on_this_host()) {
        const std::string live = live_klippy_log_path(helix::diag::find_moonraker_processes());
        struct ::stat st {};
        if (!live.empty() && ::stat(live.c_str(), &st) == 0 && st.st_size > 0 &&
            prefer_live_klippy_log(st.st_mtime, served_modified)) {
            std::string raw = read_file_tail_bytes(live, kKlipperTailBytes);
            if (!raw.empty()) {
                spdlog::info("[DebugBundle] Reading the running Klippy's log {} instead of "
                             "Moonraker's klippy.log",
                             live);
                if (origin != nullptr)
                    *origin = LogOrigin{"local", live, st.st_mtime};
                const std::string served_when = served_modified > 0
                                                    ? iso_utc(served_modified)
                                                    : std::string("at an unknown time");
                return local_log_source_line(live, st.st_mtime, std::time(nullptr)) +
                       "\n[helix] the running klippy.py logs to this file (its -l argument); "
                       "Moonraker's klippy.log was last written " +
                       served_when + "\n" +
                       shape_log_tail(std::move(raw), num_lines, kKlipperCondenseMaxRepeats, live);
            }
        }
    }

    if (origin != nullptr)
        *origin = LogOrigin{"moonraker", "", served_modified};
    return prepend_rotated_predecessor(base_url, kStems, body, raw_bytes, kKlipperTailBytes,
                                       num_lines, kKlipperCondenseMaxRepeats);
}

std::string DebugBundleCollector::live_klippy_log_path(const std::vector<diag::ProcMatch>& procs) {
    for (const auto& p : procs) {
        if (p.cmdline.find("klippy.py") == std::string::npos)
            continue;
        const std::string log_file = diag::parse_log_hints(p.cmdline).log_file;
        // Relative paths resolve against Klippy's cwd, which we cannot see.
        if (!log_file.empty() && log_file.front() == '/')
            return log_file;
    }
    return {};
}

bool DebugBundleCollector::prefer_live_klippy_log(std::time_t live_modified,
                                                  std::time_t served_modified) {
    if (served_modified <= 0)
        return true;
    return static_cast<long long>(live_modified) >
           static_cast<long long>(served_modified) + kLogStaleSlackS;
}

namespace {

/// "YYYY-MM-DD HH:MM:SS" at the start of @p s, as written; "" otherwise.
std::string leading_iso_stamp(std::string_view s) {
    if (s.size() < 19)
        return {};
    static constexpr const char* kShape = "dddd-dd-dd dd:dd:dd";
    for (size_t i = 0; i < 19; ++i) {
        const char c = s[i];
        const char want = kShape[i];
        if (want == 'd' ? !std::isdigit(static_cast<unsigned char>(c))
                        : (c != want && !(i == 10 && c == 'T')))
            return {};
    }
    std::string out(s.substr(0, 19));
    out[10] = ' ';
    return out;
}

/// Python's time.asctime() ("Mon Aug 17 17:46:01 2026") as "YYYY-MM-DD HH:MM:SS".
std::string asctime_to_iso(const std::string& s) {
    static constexpr const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    char wday[4] = {}, mon[4] = {};
    int day = 0, hh = 0, mm = 0, ss = 0, year = 0;
    if (std::sscanf(s.c_str(), "%3s %3s %d %d:%d:%d %d", wday, mon, &day, &hh, &mm, &ss, &year) !=
        7)
        return {};
    for (int m = 0; m < 12; ++m) {
        if (std::string_view(mon) == kMonths[m])
            return fmt::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", year, m + 1, day, hh, mm, ss);
    }
    return {};
}

/// The parsed wall-clock stamp as Unix seconds in the zone @p posix_tz
/// describes; 0 if either is unreadable.
std::time_t zone_stamp_to_time(const std::string& stamp, const char* posix_tz) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    if (std::sscanf(stamp.c_str(), "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6)
        return 0;
    const auto t = helix::timezone_env::posix_local_to_utc(posix_tz, y, mo, d, h, mi, s);
    return t && *t > 0 ? static_cast<std::time_t>(*t) : 0;
}

/// Lines of @p text, newest first.
template <typename Fn> void for_each_line_backward(const std::string& text, Fn&& fn) {
    size_t end = text.size();
    while (end > 0) {
        const size_t nl = text.rfind('\n', end - 1);
        const size_t begin = nl == std::string::npos ? 0 : nl + 1;
        if (fn(std::string_view(text).substr(begin, end - begin)))
            return;
        if (nl == std::string::npos)
            return;
        end = nl;
    }
}

} // namespace

std::string DebugBundleCollector::last_klippy_log_stamp(const std::string& log) {
    static const std::vector<std::string> kMarkers = {"Start printer at ", "Log rollover at "};
    std::string found;
    for_each_line_backward(log, [&](std::string_view line) {
        if (auto iso = leading_iso_stamp(line); !iso.empty()) {
            found = iso;
            return true;
        }
        for (const auto& marker : kMarkers) {
            const size_t at = line.find(marker);
            if (at == std::string_view::npos)
                continue;
            if (auto iso = asctime_to_iso(std::string(line.substr(at + marker.size())));
                !iso.empty()) {
                found = iso;
                return true;
            }
        }
        return false;
    });
    return found;
}

std::time_t DebugBundleCollector::last_klippy_connection(const std::string& moonraker_log,
                                                         const std::vector<JournalEntry>& journal,
                                                         const char* moonraker_posix_tz,
                                                         std::string* from, std::time_t not_after) {
    std::time_t best = 0;
    std::string best_from;

    // Moonraker stamps its log in its host's zone, which is not the zone the
    // screen shows once the user picks one.
    if (moonraker_posix_tz != nullptr) {
        for_each_line_backward(moonraker_log, [&](std::string_view line) {
            if (line.find("Klippy Connection Established") == std::string_view::npos)
                return false;
            std::time_t t = zone_stamp_to_time(leading_iso_stamp(line), moonraker_posix_tz);
            if (not_after > 0 && t > not_after) {
                spdlog::warn("[DebugBundle] moonraker.log's last Klippy connection reads after "
                             "this bundle; its zone is not the host's, so it is not used");
                t = 0;
            }
            if (t > 0) {
                best = t;
                best_from = "moonraker.log";
            }
            return true;
        });
    }

    for (const auto& e : journal) {
        if (e.kind != journal_kind::kReady)
            continue;
        const auto t = static_cast<std::time_t>(e.time);
        if (t > best) {
            best = t;
            best_from = "event_journal";
        }
    }

    if (from != nullptr)
        *from = best_from;
    return best;
}

std::time_t
DebugBundleCollector::klippy_connected_for_bundle(const std::string& moonraker_log,
                                                  const std::vector<JournalEntry>& journal,
                                                  bool moonraker_same_host, std::time_t bundle_time,
                                                  std::string* from, const char* localtime_path) {
    const std::optional<std::string> zone =
        moonraker_same_host ? helix::timezone_env::host_log_posix_tz(localtime_path) : std::nullopt;
    return last_klippy_connection(moonraker_log, journal, zone ? zone->c_str() : nullptr, from,
                                  bundle_time > 0 ? bundle_time + kLogStaleSlackS : 0);
}

json DebugBundleCollector::assess_klipper_log(const LogOrigin& origin,
                                              const std::string& last_stamp,
                                              std::time_t klippy_connected_at,
                                              const std::string& connected_from) {
    json meta;
    meta["source"] = origin.source;
    if (!origin.path.empty())
        meta["path"] = sanitize_value(origin.path);
    meta["modified"] = origin.modified > 0 ? json(iso_utc(origin.modified)) : json(nullptr);
    meta["last_stamp"] = last_stamp.empty() ? json(nullptr) : json(last_stamp);
    if (klippy_connected_at > 0) {
        meta["klippy_connected_at"] = iso_utc(klippy_connected_at);
        meta["klippy_connected_from"] = connected_from;
    } else {
        meta["klippy_connected_at"] = nullptr;
    }
    if (origin.modified > 0 && klippy_connected_at > 0) {
        meta["stale"] = static_cast<long long>(origin.modified) + kLogStaleSlackS <
                        static_cast<long long>(klippy_connected_at);
    } else {
        meta["stale"] = nullptr;
    }
    return meta;
}

std::string DebugBundleCollector::stale_klipper_log_banner(const json& meta) {
    const json* stale = helix::json_util::find_member(meta, "stale");
    if (stale == nullptr || !stale->is_boolean() || !stale->get<bool>())
        return {};
    return fmt::format(
        "[helix] STALE: this klippy.log was last written {}, before Klippy's latest connection "
        "at {} ({}). It does not cover the running Klippy session.",
        helix::json_util::safe_string(meta, "modified"),
        helix::json_util::safe_string(meta, "klippy_connected_at"),
        helix::json_util::safe_string(meta, "klippy_connected_from"));
}

std::string DebugBundleCollector::fetch_klipper_log_window(int tail_bytes) {
    const std::string base_url = get_moonraker_url();
    if (base_url.empty()) {
        return {};
    }
    // The line cap only backstops the byte window: a reader of shutdowns needs
    // every Stats line in it.
    constexpr int kWindowMaxLines = 1 << 20;
    return fetch_log_tail(base_url, "/server/files/klippy.log", kWindowMaxLines, tail_bytes);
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

std::string DebugBundleCollector::collect_moonraker_log_tail(int num_lines) {
    // moonraker.log used to ship raw against a 512 KiB window. Both were wrong in
    // the same direction: the condenser is shape-based rather than Klipper-specific,
    // so it collapses moonraker's log_request() padding just as well (1524 KiB of a
    // real file down to 240 KiB), and once the payload shrinks a bigger fetch costs
    // little. Measured on Vger1700's logs, 512 KiB reached 7656 lines for 167 KB
    // shipped; 2 MiB reached all 23862 for 240 KB.
    //
    // This matters more than the klippy budget does. moonraker.log carries the only
    // record of the gcode queue stalling (klippy_connection.wait() pending ages) and
    // the only host-CPU trace across a shutdown (proc_stats), it timestamps in wall
    // clock rather than uptime seconds, it sees every client rather than just us,
    // and it outlives the Klipper tree: on LYGVE39Y a rollback to Klipper 12 took
    // klippy.log with it while moonraker.log kept the whole incident.
    std::string base_url = get_moonraker_url();
    if (base_url.empty())
        return collect_local_log_tail("moonraker.log", num_lines, kMoonrakerCondenseMaxRepeats);
    int raw_bytes = 0;
    auto body = fetch_log_tail(base_url, "/server/files/moonraker.log", num_lines,
                               kMoonrakerTailBytes, kMoonrakerCondenseMaxRepeats, &raw_bytes);
    if (body.empty())
        return collect_local_log_tail("moonraker.log", num_lines, kMoonrakerCondenseMaxRepeats);

    static const std::vector<std::string> kStems = {"moonraker.log"};
    return prepend_rotated_predecessor(base_url, kStems, body, raw_bytes, kMoonrakerTailBytes,
                                       num_lines, kMoonrakerCondenseMaxRepeats);
}

// =============================================================================
// Crash report (human-readable, persists after crash.txt consumed)
// =============================================================================

std::string DebugBundleCollector::collect_crash_report_txt(const std::string& config_dir) {
    std::string path = config_dir + "/crash_report.txt";
    try {
        std::ifstream file(path);
        if (!file.good()) {
            return {};
        }

        std::ostringstream content;
        content << file.rdbuf();
        std::string result = content.str();

        if (!result.empty()) {
            spdlog::debug("[DebugBundle] Read crash_report.txt from {}", path);
        }
        return sanitize_text_block(result);
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] Failed to read crash_report.txt: {}", e.what());
        return {};
    }
}

std::string DebugBundleCollector::find_crash_txt(const std::string& config_dir) {
    // The raw crash record: the key-and-value text crash_handler writes, not JSON.
    std::vector<std::string> config_dirs = {config_dir, "config"};

    const char* home = std::getenv("HOME");
    if (home && home[0] != '\0') {
        config_dirs.push_back(std::string(home) + "/helixscreen/config");
    }

    // Every install root, not a subset: $HOME is /root on the Creality and
    // Flashforge targets and on CC1, so the home-relative entry covers none of
    // them. A root missing here is a device whose crash.txt cannot be
    // recovered from a bundle.
    for (const char* root : helix::kInstallRoots) {
        config_dirs.push_back(std::string(root) + "/config");
    }

    // The crash reporter rotates crash.txt to crash_1.txt after consuming it, so the
    // raw file is usually only available as a rotated copy. The first config root
    // holding any record decides, this install's own first; within it rotation order
    // does, newest first. Never the timestamps: a board without an RTC stamps a crash
    // before NTP with whatever time it booted with.
    static constexpr const char* suffixes[] = {"crash.txt", "crash_1.txt", "crash_2.txt",
                                               "crash_3.txt"};
    std::string best;
    try {
        for (const auto& dir : config_dirs) {
            for (const auto& suffix : suffixes) {
                std::string path = dir + "/" + suffix;
                std::ifstream file(path);
                if (!file.good()) {
                    continue;
                }
                std::ostringstream content;
                content << file.rdbuf();
                std::string result = content.str();
                if (result.empty()) {
                    continue;
                }
                spdlog::debug("[DebugBundle] Read {} from {}", suffix, path);
                best = std::move(result);
                break;
            }
            if (!best.empty()) {
                break;
            }
        }
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] Failed to read crash.txt: {}", e.what());
    }
    return best;
}

std::string DebugBundleCollector::collect_crash_txt(const std::string& config_dir) {
    const std::string raw = find_crash_txt(config_dir);
    return raw.empty() ? std::string{} : sanitize_text_block(raw);
}

std::vector<std::string> DebugBundleCollector::take_kill_oom_report(std::string& crash_txt) {
    constexpr std::string_view kKey = "kill_oom_report:";
    std::vector<std::string> report;
    std::string rest;
    rest.reserve(crash_txt.size());
    std::istringstream in(crash_txt);
    std::string line;
    while (std::getline(in, line)) {
        if (line.compare(0, kKey.size(), kKey) == 0) {
            report.push_back(line.substr(kKey.size()));
        } else {
            rest += line;
            rest += '\n';
        }
    }
    if (!report.empty()) {
        crash_txt = std::move(rest);
    }
    return report;
}

long long DebugBundleCollector::crash_record_epoch(const std::string& crash_txt) {
    constexpr std::string_view kKey = "timestamp:";
    std::istringstream in(crash_txt);
    std::string line;
    while (std::getline(in, line)) {
        if (line.compare(0, kKey.size(), kKey) == 0) {
            const auto epoch = helix::text_io::parse_leading<long long>(
                std::string_view(line).substr(kKey.size()));
            return epoch && *epoch >= 0 ? *epoch : -1;
        }
    }
    return -1;
}

// =============================================================================
// Crash history (past crash submissions from crash_history.json)
// =============================================================================

json DebugBundleCollector::collect_crash_history(const std::string& config_dir) {
    std::string path = config_dir + "/crash_history.json";
    try {
        std::ifstream file(path);
        if (!file.good()) {
            return json::array();
        }

        json arr = json::parse(file);
        if (!arr.is_array()) {
            spdlog::warn("[DebugBundle] crash_history.json is not an array");
            return json::array();
        }

        spdlog::debug("[DebugBundle] Read {} crash history entries from {}", arr.size(), path);
        return arr;
    } catch (const json::parse_error& e) {
        spdlog::warn("[DebugBundle] Failed to parse crash_history.json: {}", e.what());
        return json::array();
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] Failed to read crash_history.json: {}", e.what());
        return json::array();
    }
}

// =============================================================================
// Device ID (double-hashed for R2 cross-referencing)
// =============================================================================

std::string DebugBundleCollector::collect_device_id(const std::string& path) {
    try {
        std::ifstream file(path);
        if (!file.good()) {
            return {};
        }

        json data = json::parse(file);
        if (!data.contains("uuid") || !data["uuid"].is_string() || !data.contains("salt") ||
            !data["salt"].is_string()) {
            spdlog::debug("[DebugBundle] telemetry_device.json missing uuid/salt");
            return {};
        }

        std::string uuid = data["uuid"].get<std::string>();
        std::string salt = data["salt"].get<std::string>();

        // Use the same double-hash as TelemetryManager for consistency
        return TelemetryManager::hash_device_id(uuid, salt);
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] Failed to read device ID: {}", e.what());
        return {};
    }
}

// =============================================================================
// Log tail from explicit paths (used by tests to pin path resolution order)
// =============================================================================

std::string DebugBundleCollector::collect_log_tail_from_paths(const std::vector<std::string>& paths,
                                                              int num_lines) {
    return helix::logs::tail_file(paths, num_lines);
}

// =============================================================================
// Gzip compression
// =============================================================================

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

// =============================================================================
// Async upload
// =============================================================================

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
} // namespace

void DebugBundleCollector::set_collect_override_for_test(CollectFn fn) {
    collect_override() = std::move(fn);
}

void DebugBundleCollector::upload_async(const BundleOptions& options, ResultCallback callback) {
    // The upload gate, before any collection or worker submission: a build that
    // may not ship diagnostics must not even assemble a bundle off-device
    // (prestonbrown/helixscreen#1410). The callback fires synchronously on the
    // caller's thread here, which every caller already handles — the async
    // paths marshal to the UI thread themselves.
    if (!diag::uploads_enabled()) {
        spdlog::info("[DebugBundle] Upload refused: diagnostic uploads are disabled "
                     "in this build");
        BundleResult result;
        result.uploads_disabled = true;
        result.error_message = "Diagnostic uploads are disabled in this build";
        callback(result);
        return;
    }

    // Read PrinterState and its subjects HERE, on the main thread, and carry the
    // result into the worker as plain data. Everything past submit() runs on the
    // slow lane, where touching either is a data race (see PrinterSnapshot).
    BundleOptions opts = options;
    opts.printer = snapshot_printer_state();

    // Resolve the worker URL on the submitting thread, with the rest of the
    // caller-thread state: the slow lane can execute after the caller's
    // environment has changed, and an env read at execution time would
    // retarget an upload that was already accepted.
    const std::string url = worker_url();
    const CollectFn collect_fn = collect_override();

    // Large compressed upload — route through HttpExecutor::slow() (1-worker lane)
    // to avoid head-of-line blocking REST calls AND to avoid raw std::thread spawn,
    // which crashes with std::terminate on AD5M under thread exhaustion (#837, #724).
    helix::http::HttpExecutor::slow().submit([opts, callback = std::move(callback), url,
                                              collect_fn]() {
        BundleResult result;

        try {
            spdlog::info("[DebugBundle] Collecting debug bundle...");
            json bundle = collect_fn ? collect_fn(opts) : collect(opts);
            std::string json_str = helix::json_util::safe_dump(bundle);

            spdlog::info("[DebugBundle] Compressing {} bytes...", json_str.size());
            auto compressed = gzip_compress(json_str);

            if (compressed.empty()) {
                result.error_message = "Compression failed";
                helix::ui::queue_update("DebugBundleCollector::upload_async",
                                        [callback, result]() { callback(result); });
                return;
            }

            spdlog::info("[DebugBundle] Uploading {} bytes (compressed from {})...",
                         compressed.size(), json_str.size());

            auto [status, response_body] = helix::ingest::post(
                url,
                std::string(reinterpret_cast<const char*>(compressed.data()), compressed.size()),
                30, "gzip");

            if (status >= 200 && status < 300) {
                // Parse share_code from response
                try {
                    json resp_json = json::parse(response_body);
                    if (resp_json.contains("share_code")) {
                        result.share_code = resp_json["share_code"].get<std::string>();
                    }
                } catch (const json::parse_error&) {
                    // Response might not be JSON, but upload succeeded
                }
                result.success = true;
                spdlog::info("[DebugBundle] Upload successful (HTTP {}), share_code: {}", status,
                             result.share_code);
            } else {
                result.error_message =
                    "HTTP " + std::to_string(status) +
                    (response_body.empty() ? ": no response" : ": " + response_body.substr(0, 200));
                spdlog::warn("[DebugBundle] Upload failed: {}", result.error_message);
            }
        } catch (const std::exception& e) {
            result.error_message = std::string("Exception: ") + e.what();
            spdlog::error("[DebugBundle] Upload exception: {}", e.what());
        }

        helix::ui::queue_update("DebugBundleCollector::upload_async",
                                [callback, result]() { callback(result); });
    });
}

} // namespace helix
