// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/fresh_printer_state.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/sample_checks.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "helix_version.h"
#include "printer_state.h"
#include "printer_versions_state.h"
#include "version.h"

#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::version;
using namespace helix;
using namespace helix::ui;

namespace {

/// Resolve tests/fixtures/ from __FILE__ so the test does not depend on cwd.
std::string fixture_dir() {
    std::string src = __FILE__;
    auto pos = src.rfind("/tests/unit/");
    if (pos != std::string::npos) {
        return src.substr(0, pos) + "/tests/fixtures/";
    }
    return "tests/fixtures/";
}

/// The corpus in file order, each entry paired with the line it came from.
/// Blank lines and #-comments are skipped; a line that fails to parse is a
/// failure, never a silent skip.
std::vector<std::pair<std::string, Version>> load_precedence_corpus() {
    const std::string path = fixture_dir() + "version_precedence.txt";
    std::ifstream f(path);
    INFO("corpus missing or unreadable: " << path);
    REQUIRE(f.is_open());

    std::vector<std::pair<std::string, Version>> out;
    std::string line;
    while (std::getline(f, line)) {
        while (!line.empty() &&
               (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#') {
            continue;
        }
        auto v = parse_version(line);
        INFO("corpus line does not parse: " << line);
        REQUIRE(v.has_value());
        out.emplace_back(line, *v);
    }
    return out;
}

} // namespace

// Ordering and compatibility are different questions: the constraint check answers
// on the core triple, so a plugin built against 1.1.0 loads on a 1.1.0 beta.
TEST_CASE("check_version_constraint() compares the core triple",
          "[version][constraint][prerelease]") {
    struct Row {
        const char* constraint;
        const char* version;
        bool allowed;
    };
    const Row rows[] = {
        {">=2.0.0", "2.0.0", true},
        {">=2.0.0", "2.0.1", true},
        {">=2.0.0", "2.1.0", true},
        {">=2.0.0", "3.0.0", true},
        {">=2.0.0", "1.9.9", false},
        {">=2.1.0", "2.0.9", false},
        {">=2.0.1", "2.0.0", false},
        {">2.0.0", "2.0.0", false},
        {">1.0.0", "1.0.1", true},
        {">2.0.0", "1.9.9", false},
        {"=2.0.0", "2.0.0", true},
        {"=2.0.0", "2.0.1", false},
        {"=2.0.0", "1.9.9", false},
        {"2.0.0", "2.0.0", true},
        {"2.0.0", "2.0.1", false},
        {"<3.0.0", "2.9.9", true},
        {"<2.0.0", "2.0.0", false},
        {"<2.0.0", "2.0.1", false},
        {"<=2.5.0", "2.4.9", true},
        {"<=2.5.0", "2.5.0", true},
        {"<=2.5.0", "2.5.1", false},
        {"", "999.0.0", true},
        {">= 2.0.0", "2.0.0", true},
        {"  >=2.0.0", "2.1.0", true},
        {">=2.0.0", "v2.0.0", true},
        {">=v2.0.0", "2.0.0", true},
        {">=", "2.0.0", false},
        {">=abc", "2.0.0", false},
        {">=2.0.0", "", false},
        {">=2.0.0", "invalid", false},
        {">=1.1.0", "1.1.0-beta.5", true},
        {">=1.1.0", "1.1.0-rc.1+sha.abc1234", true},
        {">1.1.0", "1.1.0-beta.5", false},
        {"<1.1.0", "1.1.0-beta.5", false},
        {"<=1.1.0", "1.1.0-beta.5", true},
        {"=1.1.0", "1.1.0-beta.5", true},
        {"=1.1.0-beta.5", "1.1.0", true},
        {"1.1.0", "1.1.0-beta.5", true},
        {">=1.1.0", "1.0.9-beta.5", false},
        {">=1.1.0", "1.1.1-beta.1", true},
        {"=1.1.0", "1.1.1-beta.1", false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.constraint, row.version);
        CHECK(check_version_constraint(row.constraint, row.version) == row.allowed);
    }
}

// Precedence corpus
//
// tests/fixtures/version_precedence.txt is the single ordering corpus. The bats
// test for scripts/version-compare.sh reads the same file, so the two
// implementations of one rule cannot drift apart unnoticed.

TEST_CASE("Precedence corpus orders strictly ascending", "[version][precedence][corpus]") {
    const auto corpus = load_precedence_corpus();

    // An unreadable or truncated corpus would otherwise satisfy every loop below
    // by iterating zero times.
    INFO("corpus entries loaded: " << corpus.size());
    REQUIRE(corpus.size() >= 15);

    helix::test::SampleChecks samples;
    for (size_t i = 0; i < corpus.size(); ++i) {
        const std::string& text_i = corpus[i].first;
        const Version& vi = corpus[i].second;

        {
            INFO("reflexive: " << text_i);
            SAMPLE_CHECK(samples, vi == vi, text_i);
            SAMPLE_CHECK_FALSE(samples, vi != vi, text_i);
            SAMPLE_CHECK_FALSE(samples, vi < vi, text_i);
            SAMPLE_CHECK(samples, vi <= vi, text_i);
            SAMPLE_CHECK(samples, vi >= vi, text_i);
            // The corpus carries no v prefix and no build metadata, so each line
            // is also the canonical spelling of what it parsed to.
            SAMPLE_CHECK(samples, to_string(vi) == text_i, text_i);
        }

        // Every later entry outranks this one, not just the adjacent line.
        for (size_t j = i + 1; j < corpus.size(); ++j) {
            const std::string& text_j = corpus[j].first;
            const Version& vj = corpus[j].second;
            INFO(text_i << " must precede " << text_j);
            SAMPLE_CHECK(samples, vi < vj, text_i + " < " + text_j);
            SAMPLE_CHECK(samples, vj > vi, text_i + " < " + text_j);
            SAMPLE_CHECK_FALSE(samples, vj < vi, text_i + " < " + text_j);
            SAMPLE_CHECK_FALSE(samples, vi == vj, text_i + " < " + text_j);
            SAMPLE_CHECK(samples, vi != vj, text_i + " < " + text_j);
            SAMPLE_CHECK(samples, vi <= vj, text_i + " < " + text_j);
            SAMPLE_CHECK(samples, vj >= vi, text_i + " < " + text_j);
        }
    }
    // Six reflexive checks per entry, seven per ordered pair.
    const size_t n = corpus.size();
    samples.done(6 * n + 7 * (n * (n - 1) / 2));

    // ASCII order puts uppercase below lowercase. The corpus cannot carry this pair:
    // the Android versionCode packing, which reads it too, has no uppercase suffix.
    CHECK(Version{1, 1, 0, "RC"} < Version{1, 1, 0, "rc"});
}

TEST_CASE("Prerelease identifiers compare in ASCII order", "[version][precedence]") {
    CHECK(Version{1, 1, 0, "RC"} < Version{1, 1, 0, "rc"});
}

// helix::docs_url() tests

TEST_CASE("helix::docs_url_text() drops the scheme and trailing slash", "[version][docs_url]") {
    REQUIRE(helix::docs_url_text("https://helixscreen.org/1.1/guide/") ==
            "helixscreen.org/1.1/guide");
    REQUIRE(helix::docs_url_text("https://helixscreen.org/1.1/guide") ==
            "helixscreen.org/1.1/guide");
    REQUIRE(helix::docs_url_text("helixscreen.org/x/") == "helixscreen.org/x");
    REQUIRE(helix::docs_url_text("") == "");
}

TEST_CASE_METHOD(FreshPrinterState,
                 "Versions characterization: each version setter publishes the display form",
                 "[characterization][versions][setter]") {
    state.set_klipper_version(" v0.12.0-108-g2c7a9d58\n");
    state.set_moonraker_version("v0.8.0");
    state.set_os_version("Debian GNU/Linux 12 (bookworm)");
    UpdateQueue::instance().drain();

    auto text = [](lv_subject_t* s) { return std::string(lv_subject_get_string(s)); };
    CHECK(text(state.versions_state().get_klipper_version_subject()) == "v0.12.0-108-g2c7a9d58");
    CHECK(text(state.versions_state().get_moonraker_version_subject()) == "v0.8.0");
    CHECK(text(state.versions_state().get_os_version_subject()) ==
          "Debian GNU/Linux 12 (bookworm)");
}

// Some Moonraker forks report a literal "?" and the discovery parse substitutes
// "unknown" for a missing key; both display as "Unknown" (#1068). The raw string,
// which the debug bundle ships, keeps what the host sent.
TEST_CASE_METHOD(FreshPrinterState, "Versions: placeholder version strings normalize to Unknown",
                 "[versions][setter][normalization]") {
    auto& versions = state.versions_state();
    REQUIRE(versions.get_klipper_version_raw().empty());

    const std::pair<const char*, const char*> rows[] = {
        {"?", "Unknown"},           {"unknown", "Unknown"},
        {"UNKNOWN", "Unknown"},     {"", "Unknown"},
        {"   ", "Unknown"},         {"v0.12.0-108-g2c7a9d58", "v0.12.0-108-g2c7a9d58"},
        {"  v0.12.0  ", "v0.12.0"},
    };
    for (const auto& [sent, shown] : rows) {
        CAPTURE(sent);
        state.set_klipper_version(sent);
        state.set_moonraker_version(sent);
        UpdateQueue::instance().drain();
        CHECK(std::string(lv_subject_get_string(versions.get_klipper_version_subject())) == shown);
        CHECK(std::string(lv_subject_get_string(versions.get_moonraker_version_subject())) ==
              shown);
        CHECK(versions.get_klipper_version_raw() == sent);
    }
}
