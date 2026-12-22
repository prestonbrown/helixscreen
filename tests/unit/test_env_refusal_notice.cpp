// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The launcher exports HELIX_ENV_FILE_REFUSED (kind|detail|expected|path) and
// HELIX_ENV_LINES_SKIPPED; the app parses them and notifies (#1712). A whole-file refusal takes
// the sticky channel, skipped lines the timed one.

#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "env_refusal_notice.h"

#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("env-refusal: skipped-lines text parses to label and reason entries", "[1712]") {
    using Entries = std::vector<std::pair<std::string, std::string>>;
    struct Row {
        const char* text;
        Entries entries;
    };
    const Row rows[] = {
        {"", {}},
        {"||||", {}},
        // An entry splits on its first colon; a reason may contain more.
        {"HELIX_ALSA_DEVICE:must be default, sysdefault:... or hw:...",
         {{"HELIX_ALSA_DEVICE", "must be default, sysdefault:... or hw:..."}}},
        {"line 3:malformed line|MOONRAKER_HOST:unterminated quote",
         {{"line 3", "malformed line"}, {"MOONRAKER_HOST", "unterminated quote"}}},
        // No colon, empty label, empty reason, empty entry and trailing separator are dropped.
        {"no-colon-here|:empty-label|KEY:|KEY:ok||KEY2:also-ok|",
         {{"KEY", "ok"}, {"KEY2", "also-ok"}}},
    };
    for (const Row& row : rows) {
        CAPTURE(row.text);
        Entries got;
        for (const auto& e : parse_env_lines_skipped(row.text)) {
            got.emplace_back(e.label, e.reason);
        }
        CHECK(got == row.entries);
    }
}

TEST_CASE("env-refusal: the refusal record splits into kind, detail, expected and path", "[1712]") {
    struct Row {
        const char* text;
        bool valid;
        const char* kind;
        const char* detail;
        const char* expected;
        const char* path;
    };
    const Row rows[] = {
        {"owner|1000|root:root|/etc/helixscreen/env", true, "owner", "1000", "root:root",
         "/etc/helixscreen/env"},
        {"mode|||/odd|path", true, "mode", "", "", "/odd|path"},
        {"", false, "", "", "", ""},
        {"mode|/etc/helixscreen/env", false, "", "", "", ""},
        {"mode|||", false, "", "", "", ""},
        {"garbage|||/etc/helixscreen/env", false, "", "", "", ""},
        {"it is writable by other users (/etc/env). chmod 644", false, "", "", "", ""},
    };
    for (const Row& row : rows) {
        CAPTURE(row.text);
        const EnvFileRefusal r = parse_env_file_refused(row.text);
        REQUIRE(r.valid == row.valid);
        if (row.valid) {
            CHECK(r.kind == row.kind);
            CHECK(r.detail == row.detail);
            CHECK(r.expected == row.expected);
            CHECK(r.path == row.path);
        }
    }
}

TEST_CASE("env-refusal: each refusal kind gets its message and one fix", "[1712]") {
    struct Row {
        const char* text;
        const char* message;
        const char* fix;
    };
    const Row rows[] = {
        {"mode|||/etc/h.env", "helixscreen.env ignored: writable by other users",
         "Fix: chmod 644 /etc/h.env, then restart"},
        {"owner|1000|root:root|/etc/h.env", "helixscreen.env ignored: owned by uid 1000",
         "Fix: chown root:root /etc/h.env, then restart"},
        {"chain|||/etc/h.env", "helixscreen.env ignored: untrusted symlink chain", "See the log"},
        {"other|its permissions could not be read||/etc/h.env",
         "helixscreen.env ignored: its permissions could not be read", "See the log"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.text);
        const EnvRefusalCopy copy = env_refusal_copy(parse_env_file_refused(row.text));
        CHECK(copy.message == row.message);
        CHECK(copy.fix == row.fix);
    }
}

namespace {

/// A HELIX_ENV_LINES_SKIPPED value at the launcher's cap: 12 real entries
/// closed by the sentinel row the launcher appends once it starts dropping
/// lines (scripts/helix-launcher.sh helix_env_note_skip).
std::string capped_handoff_value() {
    std::string value;
    for (int i = 1; i <= 12; ++i) {
        value += "NOT_A_SETTING_" + std::to_string(i) + ":not a setting this file may change|";
    }
    return value + "more skipped:not every skipped line is listed";
}

} // namespace

namespace {

/// Set an env var for the duration of one test and restore the old value.
struct EnvVarGuard {
    std::string name;
    std::string old;
    bool was_set;

    explicit EnvVarGuard(const char* var, const char* value) : name(var) {
        const char* prev = std::getenv(var);
        was_set = prev != nullptr;
        if (was_set) {
            old = prev;
        }
        ::setenv(var, value, 1);
    }
    ~EnvVarGuard() {
        if (was_set) {
            ::setenv(name.c_str(), old.c_str(), 1);
        } else {
            ::unsetenv(name.c_str());
        }
    }
};

/// Collect everything the app surfaces through the warning channels while $1
/// runs, split by channel: timed (auto-dismissing) vs sticky (stays until
/// closed). The hooks run on the calling thread, so no drain is needed.
struct Surfaced {
    std::vector<std::string> timed;
    std::vector<std::string> sticky;
};

template <typename Fn> Surfaced surfaced_warnings(Fn&& fn) {
    Surfaced out;
    helix::ui::set_test_notification_warning_hook(
        [&](const std::string& msg) { out.timed.push_back(msg); });
    helix::ui::set_test_notification_sticky_warning_hook(
        [&](const std::string& msg) { out.sticky.push_back(msg); });
    fn();
    helix::ui::UpdateQueue::instance().drain();
    helix::ui::set_test_notification_warning_hook(nullptr);
    helix::ui::set_test_notification_sticky_warning_hook(nullptr);
    return out;
}

} // namespace

TEST_CASE("env-refusal: a mode refusal becomes one sticky warning naming the chmod", "[1712]") {
    const Surfaced surfaced = surfaced_warnings([] {
        EnvVarGuard refused("HELIX_ENV_FILE_REFUSED", "mode|||/etc/helixscreen/helixscreen.env");
        surface_env_refusal_from_launcher();
    });
    // The whole file is being ignored, so the warning stays until closed.
    REQUIRE(surfaced.sticky.size() == 1);
    CHECK(surfaced.timed.empty());
    CHECK(surfaced.sticky[0].find("helixscreen.env ignored: writable by other users") !=
          std::string::npos);
    CHECK(surfaced.sticky[0].find("Fix: chmod 644 /etc/helixscreen/helixscreen.env, "
                                  "then restart") != std::string::npos);
    CHECK(surfaced.sticky[0].find("chown") == std::string::npos);
}

TEST_CASE("env-refusal: skipped lines become one timed warning naming every entry", "[1712]") {
    const std::string capped = capped_handoff_value();
    struct Row {
        const char* name;
        std::string handoff;
        std::vector<std::string> says;
        std::string never;
    };
    const Row rows[] = {
        {"two lines",
         "LD_PRELOAD:not a setting this file may change|HELIX_NICE:must be 0-19",
         {"2 lines in helixscreen.env were ignored", "LD_PRELOAD", "HELIX_NICE"},
         "At least"},
        {"one line",
         "HELIX_NICE:must be 0-19",
         {"1 line in helixscreen.env was ignored"},
         "lines in helixscreen.env were ignored"},
        // The sentinel says lines were dropped, so 13 is a count nobody has.
        {"truncated handoff",
         capped,
         {"At least 12 lines in helixscreen.env were ignored",
          "more skipped: not every skipped line is listed"},
         "13 lines in helixscreen.env"},
        {"exactly at the cap",
         capped.substr(0, capped.rfind('|')),
         {"12 lines in helixscreen.env were ignored"},
         "At least"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const Surfaced surfaced = surfaced_warnings([&] {
            EnvVarGuard skipped("HELIX_ENV_LINES_SKIPPED", row.handoff.c_str());
            surface_env_refusal_from_launcher();
        });
        // Line skips still load the rest of the file, so this one auto-dismisses.
        REQUIRE(surfaced.timed.size() == 1);
        CHECK(surfaced.sticky.empty());
        for (const std::string& text : row.says) {
            CAPTURE(text);
            CHECK(surfaced.timed[0].find(text) != std::string::npos);
        }
        CHECK(surfaced.timed[0].find(row.never) == std::string::npos);
    }
}
