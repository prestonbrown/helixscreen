// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "board_identity.h"
#include "platform_info.h"
#include "system/android_update_source.h"
#include "wizard_step.h"
#include "wizard_step_logic.h"

#include <optional>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::android::decide_update;
using helix::android::PlayUpdateQuery;
using helix::android::update_url;
using helix::android::UpdateVerdict;
using helix::android::version_from_version_code;

namespace {
constexpr const char* kPlay = "com.android.vending";
constexpr const char* kTagBase = "https://github.com/prestonbrown/helixscreen/releases/tag/";
constexpr const char* kLatest = "https://github.com/prestonbrown/helixscreen/releases/latest";
} // namespace

TEST_CASE("android update_url: Play listing, the offered GitHub release, or the latest",
          "[android_update]") {
    const std::string play = "market://details?id=org.helixscreen.app";
    const std::string tag = kTagBase;
    const std::string latest = kLatest;
    struct Row {
        const char* installer;
        const char* tag_name;
        const char* version;
        bool on_github;
        std::string url;
    };
    const Row rows[] = {
        {kPlay, "", "1.2.3", true, play},
        {kPlay, "v1.2.3", "1.2.3", false, play},
        {"", "", "1.2.3", true, tag + "v1.2.3"},
        {"com.google.android.packageinstaller", "", "1.2.3", true, tag + "v1.2.3"},
        {"com.android.chrome", "", "1.1.0-beta.3", true, tag + "v1.1.0-beta.3"},
        {"com.android.vending.fake", "", "1.2.3", true, tag + "v1.2.3"},
        {"", "", "1.2.3+build_1", true, tag + "v1.2.3+build_1"},
        // The release's own tag wins over the version, spelled as published.
        {"", "v1.2.3", "9.9.9", true, tag + "v1.2.3"},
        {"", "1.2.3", "1.2.3", true, tag + "1.2.3"},
        {"", "", "v1.2.3", true, tag + "v1.2.3"},
        {"", "", "V1.2.3", true, tag + "v1.2.3"},
        {"", "v1.3.0-dev.42", "1.3.0-dev.42", false, latest},
        {"", "", "", true, latest},
        {"", "", "v", true, latest},
        // A version from a remote manifest never smuggles a path or query into the URL.
        {"", "", "1.2.3/../../evil", true, latest},
        {"", "", "1.2.3?x=1", true, latest},
        {"", "", "1.2 3", true, latest},
        {"", "v1.2.3/../x", "1.2.3", true, latest},
    };
    for (const Row& r : rows) {
        CAPTURE(r.installer, r.tag_name, r.version, r.on_github);
        CHECK(update_url(r.installer, {r.tag_name, r.version, r.on_github}) == r.url);
    }
}

// Expected codes are scripts/android-version-code.sh output for each version.
TEST_CASE("android versionCode decodes back to the version that packed it", "[android_update]") {
    CHECK(version_from_version_code(100000499) == "1.0.4");
    CHECK(version_from_version_code(100000599) == "1.0.5");
    CHECK(version_from_version_code(100000099) == "1.0.0");
    CHECK(version_from_version_code(9911399) == "0.99.113");
    CHECK(version_from_version_code(100100031) == "1.1.0-beta.1");
    CHECK(version_from_version_code(100100030) == "1.1.0-beta");
    CHECK(version_from_version_code(100100062) == "1.1.0-rc.2");
    CHECK(version_from_version_code(100200003) == "1.2.0-alpha.3");
    CHECK(version_from_version_code(100200000) == "1.2.0-alpha");
    CHECK(version_from_version_code(2099999999) == "20.999.999");
}

namespace {
PlayUpdateQuery play_available(int64_t code) {
    PlayUpdateQuery q;
    q.outcome = PlayUpdateQuery::Outcome::Available;
    q.available_version_code = code;
    return q;
}

PlayUpdateQuery play_outcome(PlayUpdateQuery::Outcome outcome) {
    PlayUpdateQuery q;
    q.outcome = outcome;
    q.detail = "test detail";
    return q;
}
} // namespace

TEST_CASE("android update decision: a Play install announces Play's version", "[android_update]") {
    SECTION("Play serves the version the manifest names") {
        auto v = decide_update(kPlay, play_available(100000599), "1.0.5");
        CHECK(v.kind == UpdateVerdict::Kind::Play);
        CHECK(v.version == "1.0.5");
        CHECK(v.manifest_describes_it);
    }
    SECTION("a manifest version with a leading v still matches") {
        auto v = decide_update(kPlay, play_available(100000599), "v1.0.5");
        CHECK(v.kind == UpdateVerdict::Kind::Play);
        CHECK(v.manifest_describes_it);
    }
    SECTION("Play lags the manifest: Play's version wins") {
        auto v = decide_update(kPlay, play_available(100000599), "1.0.6");
        CHECK(v.kind == UpdateVerdict::Kind::Play);
        CHECK(v.version == "1.0.5");
        CHECK_FALSE(v.manifest_describes_it);
    }
    SECTION("the manifest could not be fetched") {
        auto v = decide_update(kPlay, play_available(100100031), "");
        CHECK(v.kind == UpdateVerdict::Kind::Play);
        CHECK(v.version == "1.1.0-beta.1");
        CHECK_FALSE(v.manifest_describes_it);
    }
}

TEST_CASE("android update decision: a Play install announces nothing Play will not serve",
          "[android_update]") {
    SECTION("Play reports no update while the manifest has a newer release") {
        auto v =
            decide_update(kPlay, play_outcome(PlayUpdateQuery::Outcome::NotAvailable), "1.0.5");
        CHECK(v.kind == UpdateVerdict::Kind::None);
        CHECK_FALSE(v.reason.empty());
    }
    SECTION("the Play query failed or timed out") {
        auto v = decide_update(kPlay, play_outcome(PlayUpdateQuery::Outcome::Failed), "1.0.5");
        CHECK(v.kind == UpdateVerdict::Kind::None);
        CHECK(v.reason.find("test detail") != std::string::npos);
    }
    SECTION("a default query is a failure, not an update") {
        CHECK(decide_update(kPlay, {}, "1.0.5").kind == UpdateVerdict::Kind::None);
    }
    SECTION("Play reports an update whose versionCode is outside the packing") {
        auto v = decide_update(kPlay, play_available(100000595), "1.0.5");
        CHECK(v.kind == UpdateVerdict::Kind::None);
        CHECK_FALSE(v.reason.empty());
    }
}

using namespace helix;
using helix::wizard::StepId;

static std::vector<StepSkip> all_steps() {
    std::vector<StepSkip> v;
    for (int i = 0; i < wizard::STEP_COUNT; ++i)
        v.push_back({static_cast<StepId>(i), false});
    return v;
}

static void skip(std::vector<StepSkip>& v, StepId s) {
    for (auto& e : v)
        if (e.id == s)
            e.skipped = true;
}

// Platform Detection Tests

// The app-store builds share every "no host of our own" rule, and only Android
// answers the Android-only questions (its nav bar, its keyboard, Play updates).
TEST_CASE("An iOS build is a sandboxed app like Android, and not Android", "[platform][ios]") {
    set_app_platform_override(AppPlatform::Ios);
    CHECK(is_sandboxed_app_platform());
    CHECK_FALSE(is_android_platform());
    CHECK_FALSE(platform_screen_power_supported());
    CHECK_FALSE(platform_host_terminal_supported());
    CHECK_FALSE(platform_update_channels_supported());

    set_app_platform_override(AppPlatform::Android);
    CHECK(is_sandboxed_app_platform());
    CHECK(is_android_platform());
    CHECK(platform_update_channels_supported());

    set_app_platform_override(std::nullopt);
    CHECK_FALSE(is_sandboxed_app_platform());
    CHECK(platform_screen_power_supported());

    set_platform_override(-1);
}

// Wizard step logic: id-based registry navigation

TEST_CASE("Wizard navigation and numbering pass over skipped steps", "[android][wizard]") {
    using S = StepId;
    // Empty is not pinned; `none` is "there is no such step".
    using Step = std::optional<std::optional<StepId>>;
    const std::optional<StepId> none;
    const std::vector<S> wifi{S::Wifi};
    const std::vector<S> middle{S::Wifi, S::AmsIdentify, S::LedSelect};
    const std::vector<S> early{S::Wifi, S::ScreenPower, S::RegionUnits, S::Appearance, S::Language};
    struct Row {
        std::vector<S> skipped;
        S from;
        Step next, prev;
        int number; // 1-based, counting visible steps before `from`; 0 is not pinned
    };
    const int last = wizard::STEP_COUNT;
    const Row rows[] = {
        {{}, S::TouchCalibration, S::Language, none, 1},
        {{}, S::Calibration, none, {}, last},
        {wifi, S::RegionUnits, S::ScreenPower, S::Appearance, 4},
        {wifi, S::ScreenPower, S::Connection, S::RegionUnits, 5},
        // Standing on a skipped step still finds the next visible one.
        {wifi, S::Wifi, S::Connection, S::ScreenPower, 6},
        {wifi, S::Connection, S::PrinterIdentify, S::ScreenPower, 6},
        {wifi, S::PrinterIdentify, {}, S::Connection, 7},
        {wifi, S::Calibration, none, {}, last - 1},
        {middle, S::FanSelect, S::FilamentSensor, {}, 0},
        {middle, S::FilamentSensor, {}, S::FanSelect, 10},
        {early, S::Connection, {}, S::TouchCalibration, 2},
        {{S::Wifi, S::ScreenPower, S::RegionUnits, S::Appearance, S::Language, S::TouchCalibration},
         S::Connection,
         {},
         none,
         1},
    };
    for (const Row& r : rows) {
        CAPTURE(static_cast<int>(r.from), r.skipped.size());
        auto v = all_steps();
        for (StepId s : r.skipped)
            skip(v, s);
        CHECK(wizard_visible_count(v) == wizard::STEP_COUNT - static_cast<int>(r.skipped.size()));
        CHECK(wizard_is_last(r.from, v) == (r.from == S::Calibration));
        if (r.number > 0)
            CHECK(wizard_display_number(r.from, v) == r.number);
        if (r.next)
            CHECK(wizard_next(r.from, v) == *r.next);
        if (r.prev)
            CHECK(wizard_prev(r.from, v) == *r.prev);
    }
}

// is_printer_embedded()
//
// The first-run wizard asks for a Moonraker address. On a package that runs ON
// the printer, Moonraker is on the same box and the question has exactly one
// answer, so the wizard's connected-fast-path treats it as nothing to ask.
// A desktop or Pi build has no such guarantee and must still ask.

TEST_CASE("is_printer_embedded follows the board", "[platform]") {
    set_printer_embedded_override(-1);

    board::set_current_override(board::Board::Generic);
    CHECK_FALSE(is_printer_embedded());

    for (board::Board b : {board::Board::Ad5m, board::Board::Ad5x, board::Board::Creator5,
                           board::Board::Creator5Pro, board::Board::K1, board::Board::K2,
                           board::Board::Cc1, board::Board::FlsunV400, board::Board::SnapmakerU1}) {
        board::set_current_override(b);
        INFO("board: " << board::info(b).key);
        CHECK(is_printer_embedded());
    }
    board::set_current_override(std::nullopt);
}
