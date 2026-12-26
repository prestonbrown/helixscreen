// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace helix::timezone_env {

// Apply an IANA timezone (e.g. "America/New_York") to the process by setting
// the TZ environment variable and calling tzset().
//
// On first call, checks whether the host has a usable zoneinfo database at
// /usr/share/zoneinfo/. If not (observed on Elegoo Centauri Carbon running
// OpenCentauri COSMOS), points TZDIR at the bundled assets/zoneinfo/ under the
// current working directory. Application::ensure_project_root_cwd()
// (src/application/application_bootstrap.cpp) has already run: it makes the
// install root the working directory when it finds one.
//
// An unresolved zone name reads as UTC, producing times offset by the user's
// real timezone. musl does not read TZDIR, so with the bundled fallback active TZ
// is set to the zone file's absolute path (prestonbrown/helixscreen#2003).
//
// posix_tz is the zone's POSIX rule (e.g. "EST5EDT,M3.2.0,M11.1.0"). The ESP32
// firmware applies it instead of the IANA name, since newlib has no zoneinfo
// reader. Elsewhere it is the rule in force now, which a printer's own zone files
// may be too old to know: see current_zone_dir().
void apply(const char* iana_id, const char* posix_tz = nullptr);

// Return the process to the zone it started with: the TZ it inherited, or the
// host's zone when it inherited none (/etc/localtime; on Android, the device
// zone bionic reads from persist.sys.timezone). The ESP32 has no host zone and
// applies UTC.
void apply_system();

// Whether the zone the process started with names a real zone: a TZ it
// inherited, the host's /etc/localtime, or on Android the device zone. Without
// any of them the system zone is UTC by accident rather than by choice. Always
// false on the ESP32.
[[nodiscard]] bool system_zone_known();

// The rule behind system_zone_known(), on the facts the platform supplies:
// startup_tz is the inherited TZ (nullptr when none), android_zone the
// persist.sys.timezone value (nullptr off Android).
[[nodiscard]] bool host_zone_known(const char* startup_tz, bool has_localtime,
                                   const char* android_zone);

// The TZ value apply() sets for iana_id. A libc that opens TZ paths (glibc,
// musl) gets the zone file's absolute path under an active bundled tree;
// bionic opens only names from its own tzdata, so it always gets the bare id.
[[nodiscard]] std::string tz_value(const char* iana_id, const std::string& bundled_tzdir,
                                   bool libc_opens_tz_paths);

// Where to read @p iana_id when the host has zone files: @p bundled_dir when its file
// carries @p posix_tz and the one in @p system_dir does not, else "" for the host's own.
// Printer images keep the tzdata they were built with for years.
[[nodiscard]] std::string current_zone_dir(const std::string& iana_id, const char* posix_tz,
                                           const std::string& system_dir,
                                           const std::string& bundled_dir);

// The UTC offsets, in minutes east, that a POSIX TZ rule gives on 1 January and
// 1 July. Understands the M-form transition rules every offered zone uses;
// returns false for anything else.
[[nodiscard]] bool posix_offsets(const char* posix_tz, int& jan_minutes_east,
                                 int& jul_minutes_east);

// The UTC instant (Unix seconds) of a wall-clock time in the zone a POSIX TZ
// rule describes: a fixed offset ("UTC0", "<+0545>-5:45") or one with M-form
// summer time ("EST5EDT,M3.2.0,M11.1.0"), northern or southern. Reads the rule
// without touching the process zone. Nothing for a rule it cannot read
// (J-form or day-of-year transitions included).
[[nodiscard]] std::optional<std::int64_t> posix_local_to_utc(const char* posix_tz, int year,
                                                             int month, int day, int hour,
                                                             int minute, int second);

// The POSIX rule of the zone this host's other processes (Moonraker, Klipper)
// write their logs in: system_posix_tz() of the TZ this process inherited,
// never the zone apply() chose for the screen. "UTC0" when the host names no
// zone at all (no inherited TZ, no @p localtime_path), which is what libc then
// uses. Nothing when the host names one whose rule cannot be read.
[[nodiscard]] std::optional<std::string>
host_log_posix_tz(const char* localtime_path = "/etc/localtime");

// Whether @p tz can be carried in a JSON string and handed to a device as a
// POSIX TZ value: 1-63 printable ASCII characters, none of them a space, ';',
// '"' or '\\'.
[[nodiscard]] bool plausible_posix_tz(std::string_view tz);

// The POSIX TZ string in the footer of a TZif v2+ file's bytes (the text
// between the last two newlines, e.g. "EST5EDT,M3.2.0,M11.1.0"). Nothing for a
// file that is not TZif v2 or newer, or whose footer is not plausible_posix_tz().
[[nodiscard]] std::optional<std::string> tzif_posix_footer(std::string_view tzif_bytes);

// tzif_posix_footer() of the file at @p path, the host's zone by default.
// Nothing when it cannot be read.
[[nodiscard]] std::optional<std::string> host_posix_tz(const char* path = "/etc/localtime");

// The TZ the process inherited, before apply() or apply_system() changed it;
// nothing when it had none.
[[nodiscard]] std::optional<std::string> inherited_tz();

// The POSIX TZ rule the system zone gives, as apply_system() would apply it,
// by the TZ the process inherited (@p inherited_tz, nullptr when none):
//  - a rule ("EST5EDT,M3.2.0,M11.1.0"): itself;
//  - a zone file, as ":/abs/path", "/abs/path", ":Europe/Berlin" or "Europe/Berlin"
//    (a name is looked up under @p zoneinfo_dir, else $TZDIR, else
//    /usr/share/zoneinfo): that file's footer. A name with ".." is refused;
//  - nothing usable: the footer of the host's TZif file at @p localtime_path.
[[nodiscard]] std::optional<std::string>
system_posix_tz(const char* inherited_tz, const char* localtime_path = "/etc/localtime",
                const char* zoneinfo_dir = nullptr);

// Test hook: exposes the TZDIR configuration step with injectable probe paths.
// system_probe: filesystem path that, if missing, triggers the bundled fallback
//   (default: "/usr/share/zoneinfo/UTC").
// bundled_subdir: path relative to CWD holding bundled zoneinfo
//   (default: "assets/zoneinfo").
// Returns the TZDIR value that was set, or empty string if no change was made
// (system zoneinfo present, or bundled fallback also missing).
//
// Idempotent across calls within one process: the probe runs at most once per
// process lifetime so the test must be the first caller to observe the probe.
// For repeated testing, use reset_probe_state().
[[nodiscard]] const char* configure_tzdir(const char* system_probe = nullptr,
                                          const char* bundled_subdir = nullptr);

// Test hook: resets the "probe has run" flag so the next configure_tzdir()
// call re-runs the probe, and forgets the startup zone so the next apply()
// records it again. Do not call from production code.
void reset_probe_state();

} // namespace helix::timezone_env
