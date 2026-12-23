// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/android_update_source.h"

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

TEST_CASE("android versionCode outside the packing decodes to nothing", "[android_update]") {
    CHECK_FALSE(version_from_version_code(0).has_value());
    CHECK_FALSE(version_from_version_code(-100000599).has_value());
    // Ordinals 90-98 belong to no stage.
    CHECK_FALSE(version_from_version_code(100000590).has_value());
    CHECK_FALSE(version_from_version_code(100000598).has_value());
    // Android's versionCode ceiling is 2100000000 and the script keeps the major
    // at or below 20, so 20.999.999 packs to 2099999999 and nothing packs above.
    CHECK_FALSE(version_from_version_code(2100000000).has_value());
    CHECK_FALSE(version_from_version_code(2100000001).has_value());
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

TEST_CASE("android update decision: a non-Play install keeps the manifest result",
          "[android_update]") {
    for (const char* installer : {"", "com.google.android.packageinstaller", "org.fdroid.fdroid",
                                  "com.android.vending.fake"}) {
        CAPTURE(installer);
        // Whatever Play would say, it does not serve this install.
        CHECK(decide_update(installer, play_available(100000599), "1.0.5").kind ==
              UpdateVerdict::Kind::Manifest);
        CHECK(
            decide_update(installer, play_outcome(PlayUpdateQuery::Outcome::NotAvailable), "1.0.5")
                .kind == UpdateVerdict::Kind::Manifest);
        CHECK(decide_update(installer, {}, "").kind == UpdateVerdict::Kind::Manifest);
    }
}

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
