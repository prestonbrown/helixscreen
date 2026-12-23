// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/sample_checks.h"
#include "helix_version.h"
#include "version.h"

#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::version;

TEST_CASE("parse_version() reads a version or refuses it", "[version][parse][prerelease]") {
    struct Row {
        const char* text;
        bool parses;
        int major;
        int minor;
        int patch;
        const char* prerelease;
    };
    const auto refused = [](const char* text) { return Row{text, false, 0, 0, 0, ""}; };
    const Row rows[] = {
        {"1.2.3", true, 1, 2, 3, ""},
        {"2", true, 2, 0, 0, ""},
        {"2.5", true, 2, 5, 0, ""},
        {"v1.2.3", true, 1, 2, 3, ""},
        {"V2.0.0", true, 2, 0, 0, ""},
        {"0.0.0", true, 0, 0, 0, ""},
        {"100.200.300", true, 100, 200, 300, ""},
        {"2147483647.0.0", true, 2147483647, 0, 0, ""},
        // A version from a file or a command carries its line end.
        {"\n 1.2.3\r\n", true, 1, 2, 3, ""},
        {"1.2.3  ", true, 1, 2, 3, ""},
        // Build metadata is dropped.
        {"1.0.0+build123", true, 1, 0, 0, ""},
        {" v1.2.3+sha.abc\n", true, 1, 2, 3, ""},
        {"2.1.0-rc1+sha.abc1234", true, 2, 1, 0, "rc1"},
        {"1.0.0-beta", true, 1, 0, 0, "beta"},
        {"\t1.1.0-beta.1\n", true, 1, 1, 0, "beta.1"},
        {"v1.1.0-rc.1", true, 1, 1, 0, "rc.1"},
        {"1.0.0-alpha.beta", true, 1, 0, 0, "alpha.beta"},
        {"1.1.0-x-y.2", true, 1, 1, 0, "x-y.2"},
        {"1-beta", true, 1, 0, 0, "beta"},
        {"1.2-beta.3", true, 1, 2, 0, "beta.3"},
        {"1.1.0-0", true, 1, 1, 0, "0"},
        {"1.1.0-0alpha", true, 1, 1, 0, "0alpha"},
        refused(""),
        refused("abc"),
        refused("v"),
        refused("  \n"),
        refused("-1.0.0"),
        refused("99999999999.0.0"),
        refused("1.99999999999.0"),
        refused("1."),
        refused("1.2."),
        refused("1.2.3."),
        refused("1..2"),
        refused("1.2.3 -beta"),
        refused("1. 2.3"),
        refused("1abc"),
        refused("1.2abc"),
        refused("1.2.3abc"),
        // A fourth number is not a semantic version.
        refused("1.2.3.4"),
        refused("1.2.3.4-beta"),
        refused("1.1.0-"),
        refused("1.1.0-+sha.abc"),
        refused("1.1.0-alpha..1"),
        refused("1.1.0-.alpha"),
        refused("1.1.0-alpha."),
        refused("1.1.0-01"),
        refused("1.1.0-beta.01"),
        refused("1.1.0-beta_1"),
        refused("1.1.0-beta 1"),
        refused("1.1.0-beta/1"),
    };
    for (const Row& row : rows) {
        CAPTURE(row.text);
        const auto v = parse_version(row.text);
        REQUIRE(v.has_value() == row.parses);
        if (v) {
            CHECK(v->major == row.major);
            CHECK(v->minor == row.minor);
            CHECK(v->patch == row.patch);
            CHECK(v->prerelease == row.prerelease);
        }
    }
}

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

TEST_CASE("Build metadata does not affect precedence", "[version][precedence]") {
    CHECK(*parse_version("1.1.0+sha.aaa") == *parse_version("1.1.0+sha.bbb"));
    CHECK(*parse_version("1.1.0-beta.1+sha.aaa") == *parse_version("1.1.0-beta.1+sha.bbb"));
}

TEST_CASE("Prerelease identifiers compare in ASCII order", "[version][precedence]") {
    CHECK(Version{1, 1, 0, "RC"} < Version{1, 1, 0, "rc"});
}

TEST_CASE("to_string() round-trips a prerelease", "[version][to_string][prerelease]") {
    REQUIRE(to_string(Version{1, 1, 0, "beta.1"}) == "1.1.0-beta.1");
    REQUIRE(to_string(Version{2, 0, 0, "rc.1"}) == "2.0.0-rc.1");
    REQUIRE(to_string(Version{1, 1, 0, "x-y.2"}) == "1.1.0-x-y.2");

    for (const char* text : {"1.1.0-beta.1", "1.1.0", "0.99.118", "1.1.0-alpha.beta"}) {
        auto v = parse_version(text);
        INFO("round-tripping " << text);
        REQUIRE(v.has_value());
        CHECK(to_string(*v) == text);
    }
}

// helix::docs_url() tests

TEST_CASE("helix::docs_url() opens the running release line's docs", "[version][docs_url]") {
    REQUIRE(helix::docs_url(1, 1, "guide/") == "https://helixscreen.org/1.1/guide/");
    REQUIRE(helix::docs_url(1, 0, "guide/getting-started/") ==
            "https://helixscreen.org/1.0/guide/getting-started/");
    REQUIRE(helix::docs_url(2, 10, "upgrading/") == "https://helixscreen.org/2.10/upgrading/");

    SECTION("the one-argument form uses this build's major.minor") {
        REQUIRE(helix::docs_url("guide/") ==
                helix::docs_url(HELIX_VERSION_MAJOR, HELIX_VERSION_MINOR, "guide/"));
    }
}

TEST_CASE("helix::docs_url_text() drops the scheme and trailing slash", "[version][docs_url]") {
    REQUIRE(helix::docs_url_text("https://helixscreen.org/1.1/guide/") ==
            "helixscreen.org/1.1/guide");
    REQUIRE(helix::docs_url_text("https://helixscreen.org/1.1/guide") ==
            "helixscreen.org/1.1/guide");
    REQUIRE(helix::docs_url_text("helixscreen.org/x/") == "helixscreen.org/x");
    REQUIRE(helix::docs_url_text("") == "");
}
