// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/unique_temp_dir.h"
#include "hv/hlog.h"
#include "logging_init.h"
#include "system/log_path_probe.h"

#include <optional>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::logging;

TEST_CASE("Level names: what parses and what --log-level accepts", "[logging][config][1249]") {
    struct Row {
        const char* name;
        std::optional<spdlog::level::level_enum> parsed; // none: the caller's default
        bool cli;
    };
    using namespace spdlog::level;
    const Row rows[] = {
        {"trace", trace, true},
        {"debug", debug, true},
        {"info", info, true},
        {"warn", warn, true},
        {"error", err, true},
        {"critical", critical, true},
        {"off", off, true},
        {"warning", warn, false}, // an alias the CLI refuses
        {"", std::nullopt, false},
        {"verbose", std::nullopt, false},
        {"TRACE", std::nullopt, false}, // case sensitive
    };
    for (const auto& row : rows) {
        INFO("'" << row.name << "'");
        for (auto fallback : {warn, debug}) {
            CHECK(parse_level(row.name, fallback) == row.parsed.value_or(fallback));
        }
        CHECK(is_valid_log_level(row.name) == row.cli);
    }
}

TEST_CASE("verbosity_to_level: CLI verbosity flags", "[logging][config]") {
    const std::pair<int, spdlog::level::level_enum> rows[] = {
        {-1, spdlog::level::warn}, {0, spdlog::level::warn},  {1, spdlog::level::info},
        {2, spdlog::level::debug}, {3, spdlog::level::trace}, {10, spdlog::level::trace},
    };
    for (const auto& [flags, level] : rows) {
        CAPTURE(flags);
        CHECK(verbosity_to_level(flags) == level);
    }
}

namespace {
int g_hv_lines = 0;
void count_hv_line(int, const char*, int) {
    ++g_hv_lines;
}
} // namespace

TEST_CASE("set_runtime_level keeps libhv at WARN", "[logging][config]") {
    g_hv_lines = 0;
    hlog_set_handler(count_hv_line);
    set_runtime_level(spdlog::level::debug);

    hlogi("info from libhv");
    CHECK(g_hv_lines == 0);
    hlogw("warn from libhv");
    CHECK(g_hv_lines == 1);

    route_libhv_to_spdlog(); // the handler every process runs with
    set_runtime_level(spdlog::level::info);
}

TEST_CASE("libhv log lines reach spdlog tagged [libhv]", "[logging][config][libhv]") {
    route_libhv_to_spdlog();
    hlog_set_level(LOG_LEVEL_WARN);

    SECTION("text arrives without libhv's prefix or trailing newline") {
        TextLogCapture capture;
        hlogw("libhv probe %d", 42);
        const std::string text = capture.get_captured();
        CHECK(text.rfind("[libhv] libhv probe 42 [", 0) == 0);
        CHECK(text.find("\n") == text.size() - 1);
    }

    SECTION("libhv levels map onto spdlog levels") {
        ExclusiveLogCapture capture;
        hlogw("libhv warn probe");
        hloge("libhv error probe");
        hlogf("libhv fatal probe");
        CHECK(capture.levels_for("libhv warn probe") ==
              std::vector<spdlog::level::level_enum>{spdlog::level::warn});
        CHECK(capture.levels_for("libhv error probe") ==
              std::vector<spdlog::level::level_enum>{spdlog::level::err});
        CHECK(capture.levels_for("libhv fatal probe") ==
              std::vector<spdlog::level::level_enum>{spdlog::level::critical});
    }
}

TEST_CASE("resolve_log_level: CLI, then config, then the mode's default", "[logging][config]") {
    struct Row {
        int verbosity;
        const char* config;
        bool test_mode;
        spdlog::level::level_enum want;
    };
    const Row rows[] = {
        {2, "error", false, spdlog::level::debug}, {0, "trace", false, spdlog::level::trace},
        {0, "", true, spdlog::level::debug},       {0, "", false, spdlog::level::info},
        {1, "", true, spdlog::level::info},        {0, "warn", true, spdlog::level::warn},
    };
    for (const auto& row : rows) {
        CAPTURE(row.verbosity, row.config, row.test_mode);
        CHECK(resolve_log_level(row.verbosity, row.config, row.test_mode) == row.want);
    }
}

TEST_CASE("Log target names parse, print and validate", "[logging][config][1249]") {
    const std::pair<const char*, LogTarget> names[] = {{"auto", LogTarget::Auto},
                                                       {"journal", LogTarget::Journal},
                                                       {"syslog", LogTarget::Syslog},
                                                       {"file", LogTarget::File},
                                                       {"console", LogTarget::Console}};
    for (const auto& [name, target] : names) {
        INFO(name);
        CHECK(parse_log_target(name) == target);
        CHECK(std::string(log_target_name(target)) == name);
        CHECK(is_valid_log_target(name));
    }
    // "android" is chosen by detect_best_target(), never by a user.
    for (const char* refused :
         {"android", "", "unknown", "CONSOLE", "File", "filee", "/var/log/helix.log"}) {
        INFO(refused);
        CHECK_FALSE(is_valid_log_target(refused));
    }
    CHECK(parse_log_target("unknown") == LogTarget::Auto);
    CHECK(parse_log_target("") == LogTarget::Auto);
    CHECK(parse_log_target("CONSOLE") == LogTarget::Auto); // case sensitive
}

// The console sink gate (prestonbrown/helixscreen#1105). A pipe or a TTY means someone is
// watching. A regular file or socket is a daemon's redirect into what the structured sink already
// writes, so a console sink there logs every line twice and fills a tmpfs. --test never runs as a
// daemon, so test mode attaches the console on any stdout.
TEST_CASE("should_add_console: which sink, stdout and flags get a console", "[logging][config]") {
    using T = LogTarget;
    using K = StdoutKind;
    const std::vector<T> structured{T::Journal, T::Syslog, T::File};
    const std::vector<K> any{K::Tty, K::Pipe, K::File, K::Socket, K::Other};
    struct Row {
        const char* name;
        std::vector<T> targets;
        bool enabled;
        std::vector<bool> verbose;
        bool test_mode;
        std::vector<K> kinds;
        bool want;
    };
    const Row rows[] = {
        {"the Console target is its only sink",
         {T::Console},
         true,
         {false, true},
         false,
         any,
         true},
        {"Android has its own sink", {T::Android}, true, {false, true}, false, any, false},
        {"a TTY", structured, true, {false, true}, false, {K::Tty}, true},
        {"no -v, not a TTY",
         structured,
         true,
         {false},
         false,
         {K::Pipe, K::File, K::Socket, K::Other},
         false},
        {"-v into a pipe", structured, true, {true}, false, {K::Pipe}, true},
        {"-v into a daemon's file or socket",
         structured,
         true,
         {true},
         false,
         {K::File, K::Socket, K::Other},
         false},
        {"enable_console=false outranks everything",
         {T::Console, T::Journal, T::Syslog, T::File, T::Android},
         false,
         {false, true},
         false,
         any,
         false},
        {"enable_console=false outranks test mode", {T::Journal}, false, {true}, true, any, false},
        {"test mode on any stdout", structured, true, {false, true}, true, any, true},
        {"test mode on Android", {T::Android}, true, {false, true}, true, any, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        for (const auto target : row.targets) {
            for (const bool verbose : row.verbose) {
                for (const auto kind : row.kinds) {
                    CAPTURE(log_target_name(target), verbose, static_cast<int>(kind));
                    CHECK(should_add_console(target, row.enabled, verbose, row.test_mode, kind) ==
                          row.want);
                }
            }
        }
    }
}

TEST_CASE("ring_capacity_for_ram scales with the machine", "[logging][config][ring]") {
    const std::pair<size_t, size_t> rows[] = {
        {0, 2000},                    // detection failed
        {107, 2000},   {128, 2048},   // AD5M, CC1
        {473, 7568},                  // AD5X
        {2048, 20000}, {8192, 20000}, // capped
    };
    for (const auto& [ram_mb, lines] : rows) {
        CAPTURE(ram_mb);
        CHECK(helix::logging::ring_capacity_for_ram(ram_mb) == lines);
    }
}

// HELIX_LOG_* is read by the app itself (#1249): a systemd unit's Environment=, a direct exec and
// third-party init scripts all start it without the launcher's --log-* flags.

TEST_CASE("log_env_override takes a valid value and drops the rest", "[logging][config][1249]") {
    using Valid = bool (*)(const std::string&);
    struct Row {
        const char* var;
        const char* value; // nullptr: unset
        Valid valid;       // nullptr: any non-empty string, as for a path
        const char* accepted;
        const char* want;
    };
    const Valid dest = +[](const std::string& v) { return is_valid_log_target(v); };
    const Valid level = +[](const std::string& v) { return is_valid_log_level(v); };
    const char* dests = log_target_accepted_values();
    const char* levels = log_level_accepted_values();
    const Row rows[] = {
        {"HELIX_LOG_DEST", "file", dest, dests, "file"},
        {"HELIX_LOG_LEVEL", "debug", level, levels, "debug"},
        {"HELIX_LOG_FILE", "/opt/config/mod_data/log/helix.log", nullptr, nullptr,
         "/opt/config/mod_data/log/helix.log"},
        {"HELIX_LOG_DEST", nullptr, dest, dests, ""},
        {"HELIX_LOG_FILE", "", nullptr, nullptr, ""}, // uncommented in helixscreen.env, no value
        // A typo in helixscreen.env must not crash-loop an appliance.
        {"HELIX_LOG_DEST", "sysloge", dest, dests, ""},
        {"HELIX_LOG_LEVEL", "louder", level, levels, ""},
    };
    for (const auto& row : rows) {
        CAPTURE(row.var, row.value ? row.value : "(unset)");
        ScopedEnv env(row.var, row.value);
        CHECK(log_env_override(row.var, row.valid, row.accepted) == row.want);
    }
}

TEST_CASE("resolve_log_setting: CLI > env > config", "[logging][config][1249]") {
    const char* rows[][4] = {
        {"console", "file", "syslog", "console"},
        {"", "file", "syslog", "file"},
        {"", "", "syslog", "syslog"},
        {"", "", "", ""}, // the caller supplies its own default
    };
    for (const auto& row : rows) {
        CAPTURE(row[0], row[1], row[2]);
        CHECK(resolve_log_setting(row[0], row[1], row[2]) == row[3]);
    }
}

using helix::system::probe_log_path_writable;
using ScratchDir = helix::test::ScopedTempDir;

// system/log_path_probe.h. An open alone succeeds on a full tmpfs (it takes only an inode), so
// the probe checks free space and writes real bytes. ENOSPC on that write needs a root mount to
// reproduce, so its unlink is not covered here.

TEST_CASE("probe_log_path_writable: happy path", "[log_path_probe]") {
    ScratchDir dir("log_path_probe");
    const std::string log = dir.file("install.log");

    // Modest threshold — /tmp on any reasonable test host has megabytes free.
    auto result = probe_log_path_writable(log, 4096);

    REQUIRE(result.ok);
    REQUIRE(result.error.empty());

    // Probe wrote the sentinel; file exists and is non-empty.
    struct stat st {};
    REQUIRE(::stat(log.c_str(), &st) == 0);
    REQUIRE(st.st_size > 0);
}
