// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "json_utils.h"
#include "system/crash_handler.h"
#include "system/crash_history.h"
#include "system/telemetry_manager.h"

#include <spdlog/spdlog.h>

#include <filesystem>
#include <optional>
#include <string_view>
#include <utility>

using json = nlohmann::json;
namespace fs = std::filesystem;
using namespace helix;

// Crash Reporting

void TelemetryManager::check_previous_crash() {
    std::string crash_path = config_dir_ + "/crash.txt";

    if (!crash_handler::has_crash_file(crash_path)) {
        spdlog::debug("[TelemetryManager] No crash file found at {}", crash_path);
        return;
    }

    // If update_success.json exists alongside crash.txt, this crash was from
    // the expected post-update restart (old binary dying after install.sh swap).
    // Don't enqueue a crash telemetry event. Don't delete crash.txt here:
    // CrashReporter::consume_crash_file() rotates it to crash_1.txt for
    // offline analysis once the report is handled.
    std::string update_flag = config_dir_ + "/update_success.json";
    std::error_code ec;
    if (fs::exists(update_flag, ec) && !ec) {
        spdlog::info("[TelemetryManager] Crash file is from post-update restart, suppressing");
        had_update_restart_ = true;
        return;
    }

    spdlog::info("[TelemetryManager] Found crash file from previous session");

    auto crash_data = crash_handler::read_crash_file(crash_path);
    if (crash_data.is_null()) {
        spdlog::warn("[TelemetryManager] Failed to parse crash file, skipping telemetry event");
        return;
    }

    // Client-side dedup: skip if this fingerprint is already in the crash
    // history, where it lands when a telemetry event is queued or the
    // reporter's own send succeeds.
    std::string bt0;
    const json* backtrace = helix::json_util::find_array(crash_data, "backtrace");
    if (backtrace && !backtrace->empty()) {
        bt0 = (*backtrace)[0].get<std::string>();
    }
    std::string fp = helix::crash_fingerprint(crash_data.value("signal_name", ""),
                                              crash_data.value("app_version", ""), bt0);
    if (helix::CrashHistory::instance().has_fingerprint(fp)) {
        spdlog::info("[TelemetryManager] Duplicate crash ({}), skipping telemetry event", fp);
        return;
    }

    // Only enqueue if telemetry is enabled (respect user opt-in)
    if (enabled_.load()) {
        enqueue_event(build_crash_event(crash_data));
        save_queue();
        crash_event_queued_ = true;
        spdlog::info("[TelemetryManager] Enqueued crash event (signal={}, name={})",
                     crash_data.value("signal", 0), crash_data.value("signal_name", "unknown"));

        // Record fingerprint so we don't re-send this crash on subsequent boots.
        // CrashReporter also records when its own send succeeds, but that path may
        // not run (user dismisses modal, network down, etc.).
        helix::CrashHistoryEntry hist_entry;
        hist_entry.timestamp = get_timestamp();
        hist_entry.signal_name = crash_data.value("signal_name", "");
        hist_entry.signal = crash_data.value("signal", 0);
        hist_entry.app_version = crash_data.value("app_version", "");
        hist_entry.uptime_sec = crash_data.value("uptime_sec", 0);
        hist_entry.fault_addr = crash_data.value("fault_addr", "");
        hist_entry.fault_code_name = crash_data.value("fault_code_name", "");
        hist_entry.abort_msg = crash_data.value("abort_msg", "");
        hist_entry.sent_via = "telemetry";
        hist_entry.fingerprint = fp;
        helix::CrashHistory::instance().add_entry(hist_entry);
    } else {
        spdlog::debug("[TelemetryManager] Crash event discarded (telemetry disabled)");
    }

    // crash.txt is not removed here: CrashReporter owns its lifecycle. Once the
    // report is sent, saved locally, dismissed or suppressed, consume_crash_file()
    // rotates it to crash_1.txt.
}

namespace {

/// A /proc/self/maps line with its path cut to the file name. The install
/// directory can name the account HelixScreen runs under, and symbolizing a
/// crash needs only the file name, the address range and the file offset.
std::string strip_map_directory(const std::string& line) {
    const size_t path_start = line.find('/');
    const size_t last_slash = line.rfind('/');
    if (path_start == std::string::npos) {
        return line;
    }
    return line.substr(0, path_start) + line.substr(last_slash + 1);
}

/// A whole "0x..." hex string as a number; nullopt for anything else.
std::optional<uint64_t> parse_hex_address(std::string_view text) {
    if (text.size() < 3 || text.size() > 18 || text[0] != '0' ||
        (text[1] != 'x' && text[1] != 'X')) {
        return std::nullopt;
    }
    uint64_t value = 0;
    for (char c : text.substr(2)) {
        int digit = 0;
        if (c >= '0' && c <= '9') {
            digit = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            digit = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            digit = c - 'A' + 10;
        } else {
            return std::nullopt;
        }
        value = (value << 4) | static_cast<uint64_t>(digit);
    }
    return value;
}

std::optional<uint64_t> hex_member(const json& data, const char* key) {
    const std::string text = helix::json_util::safe_string(data, key);
    return parse_hex_address(text);
}

/// The [start, end) addresses of the helix-screen binary's code: the text range
/// the crash handler wrote, or else the binary's executable mapping.
std::optional<std::pair<uint64_t, uint64_t>> binary_code_range(const json& crash_data) {
    const auto start = hex_member(crash_data, "text_start");
    const auto end = hex_member(crash_data, "text_end");
    if (start && end && *start < *end) {
        return std::make_pair(*start, *end);
    }
    const json* maps = helix::json_util::find_array(crash_data, "memory_map");
    if (maps == nullptr) {
        return std::nullopt;
    }
    for (const auto& line : *maps) {
        if (!line.is_string()) {
            continue;
        }
        const auto& text = line.get_ref<const std::string&>();
        const size_t slash = text.rfind('/');
        const size_t dash = text.find('-');
        const size_t space = text.find(' ');
        if (slash == std::string::npos || dash == std::string::npos || space == std::string::npos ||
            dash > space || text.compare(slash + 1, std::string::npos, "helix-screen") != 0 ||
            text.find(" r-xp ") == std::string::npos) {
            continue;
        }
        const auto lo = parse_hex_address("0x" + text.substr(0, dash));
        const auto hi = parse_hex_address("0x" + text.substr(dash + 1, space - dash - 1));
        if (lo && hi && *lo < *hi) {
            return std::make_pair(*lo, *hi);
        }
    }
    return std::nullopt;
}

/// The first backtrace frame inside the helix-screen binary, as "0x..." offset
/// from its load base: stable for one build across devices and ASLR. "" when no
/// frame falls inside the binary or the load base is unknown.
std::string crash_frame_offset(const json& crash_data) {
    const auto base = hex_member(crash_data, "load_base");
    const auto range = binary_code_range(crash_data);
    const json* frames = helix::json_util::find_array(crash_data, "backtrace");
    if (!base || !range || frames == nullptr) {
        return "";
    }
    for (const auto& frame : *frames) {
        if (!frame.is_string()) {
            continue;
        }
        const auto addr = parse_hex_address(frame.get_ref<const std::string&>());
        if (addr && *addr >= range->first && *addr < range->second && *addr >= *base) {
            return fmt::format("{:#x}", *addr - *base);
        }
    }
    return "";
}

} // namespace

nlohmann::json TelemetryManager::build_crash_event(const nlohmann::json& crash_data) const {
    json event;
    stamp_envelope(event);
    // The crash belongs to whichever binary wrote crash.txt, which after an
    // update is not the one running now. Without a recorded version it is unknown.
    event["app_version"] = "unknown";
    event["event"] = "crash";
    event["device_id"] = get_hashed_device_id();

    // Use timestamp from crash file if available, otherwise current time
    const json* timestamp = helix::json_util::find_member(crash_data, "timestamp");
    event["timestamp"] = timestamp ? *timestamp : json(get_timestamp());

    // Copy crash-specific fields (signal info, backtrace, register state).
    // "app_version" is in this list on purpose: it carries the version that crashed.
    for (const char* key : {"signal", "signal_name", "app_version", "uptime_sec", "recorded_by",
                            "backtrace", "fault_addr", "fault_code", "fault_code_name", "reg_pc",
                            "reg_sp", "reg_lr", "reg_bp", "load_base"}) {
        if (const json* value = helix::json_util::find_member(crash_data, key)) {
            event[key] = *value;
        }
    }
    // Only the offset leaves the device, never an absolute address or a path.
    event["crash_frame"] = crash_frame_offset(crash_data);

    // MIPS spells the link register "ra". Forward it under "reg_lr" so the
    // crash worker's Registers table shows the return address alongside PC.
    if (!event.contains("reg_lr")) {
        if (const json* reg_ra = helix::json_util::find_member(crash_data, "reg_ra")) {
            event["reg_lr"] = *reg_ra;
        }
    }

    // The callee-saved registers, so one holding a wrong value reaches the
    // crash event. Argument and scratch registers stay in the local report:
    // at a crash they can hold a piece of user data.
    const auto extra =
        crash_handler::extra_registers(crash_data, crash_handler::RegisterSet::CalleeSaved);
    if (!extra.empty()) {
        json regs = json::object();
        for (const auto& [name, value] : extra) {
            regs[name] = value;
        }
        event["extra_registers"] = std::move(regs);
    }

    // Filter memory map to executable mappings (.so files, main binary) to keep
    // telemetry payload small while retaining the data needed to identify which
    // library a crash PC belongs to.
    if (const json* memory_map = helix::json_util::find_array(crash_data, "memory_map")) {
        json filtered_maps = json::array();
        for (const auto& line : *memory_map) {
            if (!line.is_string()) {
                continue;
            }
            const auto& s = line.get_ref<const std::string&>();
            // Only include executable mappings (r-xp) that map a file
            if (s.find("r-xp") != std::string::npos &&
                (s.find(".so") != std::string::npos ||
                 s.find("helix-screen") != std::string::npos ||
                 s.find("helix_screen") != std::string::npos)) {
                filtered_maps.push_back(strip_map_directory(s));
            }
        }
        if (!filtered_maps.empty()) {
            event["memory_map"] = std::move(filtered_maps);
        }
    }

    return event;
}

bool TelemetryManager::enqueue_crash_event_unconditional() {
    if (!initialized_.load() || shutting_down_.load()) {
        return false;
    }

    // The opt-in boot path (or a prior consent) already captured this crash;
    // don't enqueue a second copy.
    if (crash_event_queued_) {
        spdlog::debug(
            "[TelemetryManager] Crash already queued this session, skipping consent enqueue");
        return false;
    }

    std::string crash_path = config_dir_ + "/crash.txt";
    if (!crash_handler::has_crash_file(crash_path)) {
        return false;
    }

    // A crash alongside update_success.json is the expected post-update restart
    // (old binary dying after the install.sh swap), not a real crash.
    std::string update_flag = config_dir_ + "/update_success.json";
    std::error_code ec;
    if (fs::exists(update_flag, ec) && !ec) {
        spdlog::debug("[TelemetryManager] Consent crash is post-update restart, suppressing");
        return false;
    }

    auto crash_data = crash_handler::read_crash_file(crash_path);
    if (crash_data.is_null()) {
        spdlog::warn("[TelemetryManager] Consent crash: unparseable crash file at {}", crash_path);
        return false;
    }

    // The user explicitly consented to share this crash by sending the bundle,
    // so emit the telemetry crash event regardless of the opt-in setting.
    //
    // Deliberately NO CrashHistory fingerprint dedup here: the caller reaches
    // this only after CrashReporter::try_auto_send() succeeded, which already
    // recorded this crash's fingerprint. A has_fingerprint() check would
    // therefore ALWAYS be true and silently suppress every consent event.
    // Duplicate boot-vs-consent enqueues are prevented by crash_event_queued_
    // above, and the modal is only shown for fresh, non-duplicate crashes
    // (see Application crash-dialog gating on had_update_restart()/is_duplicate()).
    enqueue_event(build_crash_event(crash_data));
    save_queue();
    crash_event_queued_ = true;
    spdlog::info("[TelemetryManager] Enqueued crash event via bundle consent "
                 "(opt-in bypassed, signal={}, name={})",
                 crash_data.value("signal", 0), crash_data.value("signal_name", "unknown"));
    return true;
}
