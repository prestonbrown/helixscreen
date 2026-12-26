// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "timezone_env.h"

#include "spdlog/spdlog.h"
#include "system/child_process.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

namespace helix::timezone_env {

namespace {

constexpr const char* kDefaultSystemProbe = "/usr/share/zoneinfo/UTC";
constexpr const char* kSystemZoneDir = "/usr/share/zoneinfo";
constexpr const char* kDefaultBundledSubdir = "assets/zoneinfo";

bool probed_ = false;
std::string active_tzdir_;

// The TZ the process inherited, recorded before the first change to it.
bool startup_tz_recorded_ = false;
bool startup_tz_set_ = false;
std::string startup_tz_;

void record_startup_tz() {
    if (startup_tz_recorded_) {
        return;
    }
    startup_tz_recorded_ = true;
    const char* tz = ::getenv("TZ");
    startup_tz_set_ = tz != nullptr;
    startup_tz_ = tz ? tz : "";
}

// Parses a zone abbreviation: three or more letters, or <...> quoted.
bool parse_tz_name(const char*& p) {
    if (*p == '<') {
        const char* close = std::strchr(p, '>');
        if (close == nullptr || close == p + 1) {
            return false;
        }
        p = close + 1;
        return true;
    }
    const char* start = p;
    while (std::isalpha(static_cast<unsigned char>(*p))) {
        ++p;
    }
    return p - start >= 3;
}

// Parses [+-]hh[:mm[:ss]] and returns it as minutes EAST of UTC (POSIX counts west).
bool parse_tz_offset(const char*& p, int& minutes_east) {
    int sign = 1;
    if (*p == '+' || *p == '-') {
        sign = (*p == '-') ? -1 : 1;
        ++p;
    }
    if (!std::isdigit(static_cast<unsigned char>(*p))) {
        return false;
    }
    int fields[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(*p))) {
            return false;
        }
        while (std::isdigit(static_cast<unsigned char>(*p))) {
            fields[i] = fields[i] * 10 + (*p - '0');
            ++p;
        }
        if (*p != ':') {
            break;
        }
        ++p;
    }
    minutes_east = -sign * (fields[0] * 60 + fields[1]);
    return true;
}

// Parses ",Mm.w.d[/time]" and returns the month m.
bool parse_m_rule(const char*& p, int& month) {
    if (*p != ',' || p[1] != 'M') {
        return false;
    }
    p += 2;
    char* end = nullptr;
    long m = std::strtol(p, &end, 10);
    if (end == p || *end != '.' || m < 1 || m > 12) {
        return false;
    }
    month = static_cast<int>(m);
    p = end;
    while (*p != '\0' && *p != ',') {
        ++p;
    }
    return true;
}

#ifdef __ANDROID__
// bionic opens only zone names, from the system tzdata it ships.
constexpr bool kLibcOpensTzPaths = false;

// The device zone that bionic's tzset reads when TZ is unset.
std::string android_zone_property() {
    char buf[PROP_VALUE_MAX] = {};
    ::__system_property_get("persist.sys.timezone", buf);
    return buf;
}
#else
constexpr bool kLibcOpensTzPaths = true;
#endif

bool path_exists(const std::string& p) {
    struct stat st;
    return ::stat(p.c_str(), &st) == 0;
}

} // namespace

const char* configure_tzdir(const char* system_probe, const char* bundled_subdir) {
    if (probed_) {
        return active_tzdir_.c_str();
    }
    probed_ = true;

    const char* probe = system_probe ? system_probe : kDefaultSystemProbe;
    const char* subdir = bundled_subdir ? bundled_subdir : kDefaultBundledSubdir;

    if (path_exists(probe)) {
        // System tzdata present — let glibc use its default TZDIR.
        return active_tzdir_.c_str();
    }

    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) == nullptr) {
        spdlog::warn("[timezone_env] System zoneinfo missing and getcwd failed; "
                     "times may display as UTC");
        return active_tzdir_.c_str();
    }

    std::string bundled = std::string(cwd) + "/" + subdir;
    if (!path_exists(bundled + "/UTC")) {
        spdlog::warn("[timezone_env] System zoneinfo missing and no bundled fallback at '{}'; "
                     "times may display as UTC",
                     bundled);
        return active_tzdir_.c_str();
    }

    set_process_env("TZDIR", bundled.c_str());
    active_tzdir_ = std::move(bundled);
    spdlog::info("[timezone_env] System zoneinfo missing; using bundled TZDIR={}", active_tzdir_);
    return active_tzdir_.c_str();
}

bool posix_offsets(const char* posix_tz, int& jan_minutes_east, int& jul_minutes_east) {
    if (posix_tz == nullptr) {
        return false;
    }
    const char* p = posix_tz;
    int std_offset = 0;
    if (!parse_tz_name(p) || !parse_tz_offset(p, std_offset)) {
        return false;
    }
    if (*p == '\0') {
        jan_minutes_east = jul_minutes_east = std_offset;
        return true;
    }
    if (!parse_tz_name(p)) {
        return false;
    }
    int dst_offset = std_offset + 60;
    if (*p != ',' && *p != '\0' && !parse_tz_offset(p, dst_offset)) {
        return false;
    }
    int start_month = 0;
    int end_month = 0;
    if (!parse_m_rule(p, start_month) || !parse_m_rule(p, end_month) || *p != '\0') {
        return false;
    }
    // Summer time that starts before it ends in the calendar year is northern.
    const bool northern = start_month < end_month;
    jan_minutes_east = northern ? std_offset : dst_offset;
    jul_minutes_east = northern ? dst_offset : std_offset;
    return true;
}

namespace {

/// Days from 1970-01-01 to the given civil date (proleptic Gregorian).
std::int64_t days_from_civil(int y, int m, int d) {
    y -= m <= 2 ? 1 : 0;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const int yoe = y - era * 400;
    const int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<std::int64_t>(era) * 146097 + doe - 719468;
}

int days_in_month(int y, int m) {
    static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return m == 2 && leap ? 29 : kDays[m - 1];
}

/// One ",Mm.w.d[/time]" transition: the local wall time it happens at.
struct MRule {
    int month = 0;
    int week = 0;    ///< 1-4, or 5 for the last
    int weekday = 0; ///< 0 = Sunday
    int seconds = 2 * 3600;
};

bool parse_m_rule_full(const char*& p, MRule& out) {
    if (*p != ',' || p[1] != 'M') {
        return false;
    }
    p += 2;
    char* end = nullptr;
    const long m = std::strtol(p, &end, 10);
    if (end == p || *end != '.' || m < 1 || m > 12) {
        return false;
    }
    p = end + 1;
    const long w = std::strtol(p, &end, 10);
    if (end == p || *end != '.' || w < 1 || w > 5) {
        return false;
    }
    p = end + 1;
    const long d = std::strtol(p, &end, 10);
    if (end == p || d < 0 || d > 6) {
        return false;
    }
    p = end;
    out.month = static_cast<int>(m);
    out.week = static_cast<int>(w);
    out.weekday = static_cast<int>(d);
    if (*p == '/') {
        // [+-]hh[:mm[:ss]], hours up to 167 (POSIX allows a transition on
        // another day's clock).
        ++p;
        int sign = 1;
        if (*p == '+' || *p == '-') {
            sign = *p == '-' ? -1 : 1;
            ++p;
        }
        int fields[3] = {0, 0, 0};
        for (int i = 0; i < 3; ++i) {
            if (!std::isdigit(static_cast<unsigned char>(*p))) {
                return false;
            }
            while (std::isdigit(static_cast<unsigned char>(*p))) {
                fields[i] = fields[i] * 10 + (*p - '0');
                if (fields[i] > 167) {
                    return false;
                }
                ++p;
            }
            if (*p != ':') {
                break;
            }
            ++p;
        }
        if (fields[1] > 59 || fields[2] > 59) {
            return false;
        }
        out.seconds = sign * (fields[0] * 3600 + fields[1] * 60 + fields[2]);
    }
    return true;
}

/// Seconds from local midnight of 1 January of @p year to the rule's moment.
std::int64_t m_rule_local_seconds(const MRule& r, int year) {
    const std::int64_t first = days_from_civil(year, r.month, 1);
    // 1970-01-01 was a Thursday (weekday 4).
    const int first_weekday = static_cast<int>(((first % 7) + 7 + 4) % 7);
    int day = 1 + (r.weekday - first_weekday + 7) % 7 + (r.week - 1) * 7;
    while (day > days_in_month(year, r.month)) {
        day -= 7;
    }
    return (days_from_civil(year, r.month, day) - days_from_civil(year, 1, 1)) * 86400 + r.seconds;
}

} // namespace

std::optional<std::int64_t> posix_local_to_utc(const char* posix_tz, int year, int month, int day,
                                               int hour, int minute, int second) {
    if (posix_tz == nullptr || month < 1 || month > 12 || day < 1 ||
        day > days_in_month(year, month) || hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
        second < 0 || second > 60) {
        return std::nullopt;
    }
    const char* p = posix_tz;
    int std_offset = 0;
    if (!parse_tz_name(p) || !parse_tz_offset(p, std_offset)) {
        return std::nullopt;
    }
    const std::int64_t wall = days_from_civil(year, month, day) * 86400 +
                              static_cast<std::int64_t>(hour) * 3600 + minute * 60 + second;
    if (*p == '\0') {
        return wall - static_cast<std::int64_t>(std_offset) * 60;
    }
    if (!parse_tz_name(p)) {
        return std::nullopt;
    }
    int dst_offset = std_offset + 60;
    if (*p != ',' && *p != '\0' && !parse_tz_offset(p, dst_offset)) {
        return std::nullopt;
    }
    MRule start;
    MRule end;
    if (*p == '\0') {
        // Summer time named without its rules: libc applies the US rules.
        start = MRule{3, 2, 0, 2 * 3600};
        end = MRule{11, 1, 0, 2 * 3600};
    } else if (!parse_m_rule_full(p, start) || !parse_m_rule_full(p, end) || *p != '\0') {
        return std::nullopt;
    }
    // Both edges are read on the wall clock: summer time starts at a standard-time
    // wall moment and ends at a summer-time one.
    const std::int64_t into_year = wall - days_from_civil(year, 1, 1) * 86400;
    const std::int64_t starts = m_rule_local_seconds(start, year);
    const std::int64_t ends = m_rule_local_seconds(end, year);
    const bool summer = starts < ends ? (into_year >= starts && into_year < ends)
                                      : (into_year >= starts || into_year < ends);
    return wall - static_cast<std::int64_t>(summer ? dst_offset : std_offset) * 60;
}

std::optional<std::string> host_log_posix_tz(const char* localtime_path) {
    const std::optional<std::string> inherited = inherited_tz();
    if (auto rule = system_posix_tz(inherited ? inherited->c_str() : nullptr, localtime_path)) {
        return rule;
    }
    if (!inherited && ::access(localtime_path, F_OK) != 0) {
        return std::string("UTC0");
    }
    return std::nullopt;
}

bool plausible_posix_tz(std::string_view tz) {
    if (tz.empty() || tz.size() > 63) {
        return false;
    }
    for (const char c : tz) {
        const auto u = static_cast<unsigned char>(c);
        if (u <= 0x20 || u >= 0x7F || c == ';' || c == '"' || c == '\\') {
            return false;
        }
    }
    return true;
}

std::optional<std::string> tzif_posix_footer(std::string_view bytes) {
    // "TZif", a version byte of '2' or later, and the v2+ footer after the last newline.
    if (bytes.size() < 6 || bytes.substr(0, 4) != "TZif" || bytes[4] < '2' || bytes[4] > '9' ||
        bytes.back() != '\n') {
        return std::nullopt;
    }
    const size_t end = bytes.size() - 1;
    const size_t start = bytes.rfind('\n', end - 1);
    if (start == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view footer = bytes.substr(start + 1, end - start - 1);
    if (!plausible_posix_tz(footer)) {
        return std::nullopt;
    }
    return std::string(footer);
}

std::optional<std::string> inherited_tz() {
    record_startup_tz();
    if (!startup_tz_set_) {
        return std::nullopt;
    }
    return startup_tz_;
}

std::optional<std::string> system_posix_tz(const char* inherited, const char* localtime_path,
                                           const char* zoneinfo_dir) {
    if (inherited != nullptr && inherited[0] != '\0') {
        const std::string tz = inherited;
        int jan = 0;
        int jul = 0;
        if (tz[0] != ':' && plausible_posix_tz(tz) && posix_offsets(tz.c_str(), jan, jul)) {
            return tz;
        }
        // Otherwise glibc reads a zone file: an absolute path, or a name under TZDIR.
        const std::string file = tz[0] == ':' ? tz.substr(1) : tz;
        if (!file.empty() && file.find("..") == std::string::npos) {
            std::string path = file;
            if (file[0] != '/') {
                const char* dir = zoneinfo_dir != nullptr ? zoneinfo_dir : ::getenv("TZDIR");
                path = std::string(dir != nullptr && dir[0] != '\0' ? dir : "/usr/share/zoneinfo") +
                       "/" + file;
            }
            if (auto footer = host_posix_tz(path.c_str())) {
                return footer;
            }
        }
        // A rule posix_offsets() does not read (J-form days, no transition rule) goes
        // to the device unchanged: a zone name, an offset digit and no '/' before any
        // transition rule.
        const std::string_view zone = std::string_view(tz).substr(0, tz.find(','));
        if (tz[0] != ':' && plausible_posix_tz(tz) && !zone.empty() &&
            (std::isalpha(static_cast<unsigned char>(zone[0])) || zone[0] == '<') &&
            zone.find('/') == std::string_view::npos &&
            zone.find_first_of("0123456789") != std::string_view::npos) {
            return tz;
        }
    }
    return host_posix_tz(localtime_path);
}

std::optional<std::string> host_posix_tz(const char* path) {
    // A TZ can name any path: only a regular file is opened (a FIFO or device would
    // block or never end), and no more than kMaxTzifBytes is read.
    constexpr size_t kMaxTzifBytes = 1024 * 1024;
    const int fd = ::open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        return std::nullopt;
    }
    struct stat st {};
    std::string bytes;
    if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        char buf[4096];
        while (bytes.size() < kMaxTzifBytes) {
            const ssize_t n = ::read(fd, buf, std::min(sizeof buf, kMaxTzifBytes - bytes.size()));
            if (n <= 0) {
                break;
            }
            bytes.append(buf, static_cast<size_t>(n));
            if (bytes.size() >= 4 && bytes.compare(0, 4, "TZif") != 0) {
                break;
            }
        }
    }
    ::close(fd);
    return tzif_posix_footer(bytes);
}

std::string tz_value(const char* iana_id, const std::string& bundled_tzdir,
                     bool libc_opens_tz_paths) {
    if (!libc_opens_tz_paths || bundled_tzdir.empty()) {
        return iana_id;
    }
    return bundled_tzdir + "/" + iana_id;
}

std::string current_zone_dir(const std::string& iana_id, const char* posix_tz,
                             const std::string& system_dir, const std::string& bundled_dir) {
    if (posix_tz == nullptr || host_posix_tz((system_dir + "/" + iana_id).c_str()) == posix_tz ||
        host_posix_tz((bundled_dir + "/" + iana_id).c_str()) != posix_tz) {
        return "";
    }
    return bundled_dir;
}

bool host_zone_known(const char* startup_tz, bool has_localtime, const char* android_zone) {
    // bionic ignores a property of three characters or fewer and uses GMT.
    return (startup_tz != nullptr && *startup_tz != '\0') || has_localtime ||
           (android_zone != nullptr && std::strlen(android_zone) > 3);
}

void apply_system() {
    record_startup_tz();
#ifdef ESP_PLATFORM
    set_process_env("TZ", "UTC0");
#else
    if (startup_tz_set_) {
        set_process_env("TZ", startup_tz_.c_str());
    } else {
        set_process_env("TZ", nullptr);
    }
#ifdef __ANDROID__
    spdlog::info("[timezone_env] Following the device zone: TZ={}, persist.sys.timezone={}",
                 startup_tz_set_ ? startup_tz_ : "(unset)", android_zone_property());
#endif
#endif
    ::tzset();
}

bool system_zone_known() {
#ifdef ESP_PLATFORM
    return false;
#else
    record_startup_tz();
    const bool has_localtime = ::access("/etc/localtime", F_OK) == 0;
#ifdef __ANDROID__
    const std::string android_zone = android_zone_property();
    return host_zone_known(startup_tz_set_ ? startup_tz_.c_str() : nullptr, has_localtime,
                           android_zone.c_str());
#else
    return host_zone_known(startup_tz_set_ ? startup_tz_.c_str() : nullptr, has_localtime, nullptr);
#endif
#endif
}

void apply(const char* iana_id, const char* posix_tz) {
    record_startup_tz();
#ifdef ESP_PLATFORM
    // newlib reads no zoneinfo: an IANA name parses as UTC.
    if (posix_tz) {
        set_process_env("TZ", posix_tz);
        ::tzset();
        return;
    }
#endif
    // musl ignores TZDIR, and every static device build links musl, so a zone
    // from the bundled tree is named by its absolute path. glibc reads that the same way.
    // bionic reads neither and resolves the bare name from the system tzdata.
    std::string tzdir = kLibcOpensTzPaths ? std::string(configure_tzdir()) : std::string();
    char cwd[PATH_MAX];
    if (kLibcOpensTzPaths && tzdir.empty() && getcwd(cwd, sizeof(cwd)) != nullptr) {
        tzdir = current_zone_dir(iana_id, posix_tz, kSystemZoneDir,
                                 std::string(cwd) + "/" + kDefaultBundledSubdir);
    }
    const std::string tz = tz_value(iana_id, tzdir, kLibcOpensTzPaths);
    set_process_env("TZ", tz.c_str());
    ::tzset();
    spdlog::info("[timezone_env] Applied zone {}: TZ={}", iana_id, tz);
}

void reset_probe_state() {
    probed_ = false;
    active_tzdir_.clear();
    startup_tz_recorded_ = false;
    startup_tz_set_ = false;
    startup_tz_.clear();
    set_process_env("TZDIR", nullptr);
    set_process_env("TZ", nullptr);
    ::tzset();
}

} // namespace helix::timezone_env
