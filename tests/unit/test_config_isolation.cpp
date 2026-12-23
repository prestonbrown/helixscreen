// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The test binary's config sandbox. Config is a process singleton and many
// cases share a process, so each starts from a reset config inside the sandbox
// and never touches the developer's $HOME.

#include "../helix_test_fixture.h"
#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/scoped_env.h"
#include "app_constants.h"
#include "config.h"
#include "core/data_root_resolver.h"

#include <cstdlib>
#include <filesystem>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::Config;
using nlohmann::json;

namespace {

bool under_sandbox(const std::string& path) {
    const std::string& sandbox = helix::test::config_sandbox_dir();
    return !sandbox.empty() && path.rfind(sandbox, 0) == 0;
}

constexpr const char* kProbeStrip = "neopixel:config_isolation_probe";

std::string probe_key(Config* cfg) {
    return cfg->df() + "leds/selected_strips";
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "Config singleton is sandboxed and reset per test",
                 "[config][isolation]") {
    auto* cfg = Config::get_instance();

    SECTION("every path it writes stays inside the sandbox") {
        const std::string path = cfg->get_path();
        REQUIRE_FALSE(path.empty());
        REQUIRE(under_sandbox(path));
        // The roots of the rolling backups that init() and save() write.
        REQUIRE(under_sandbox(helix::app_constants::update::state_dir()));
        REQUIRE(under_sandbox(helix::app_constants::update::backup_fallback_dir()));
    }

    // Catch2 re-runs the test body once per leaf section, in declaration order,
    // in the SAME process — so "writer" is guaranteed to run before "reader"
    // with a fresh fixture in between. That is the cross-test contamination
    // this pair proves is gone.
    SECTION("writer: persists a distinctive LED selection") {
        cfg->set(probe_key(cfg), json::array({kProbeStrip}));
        REQUIRE(cfg->get_string_array(probe_key(cfg)).size() == 1);
        REQUIRE(cfg->save());
    }

    SECTION("reader: does not observe the writer's value") {
        const auto strips = cfg->get_string_array(probe_key(cfg));
        REQUIRE(strips.empty());
        // Nor is it readable back off disk — the reset unlinks the file the
        // writer's save() produced.
        REQUIRE(cfg->get<json>(probe_key(cfg), json()).is_null());
    }
}

// An empty HELIX_CONFIG_DIR does not mean "no config": Config still bootstraps a
// printer address from the user's settings backup, so a guard publishing an
// empty path aims a test run at a real printer.
TEST_CASE("ConfigDirGuard publishes its directory and restores what was there",
          "[config][isolation]") {
    for (const char* prior : {"/sentinel/config/dir", static_cast<const char*>(nullptr)}) {
        CAPTURE(prior != nullptr);
        helix::ScopedEnv seed("HELIX_CONFIG_DIR", prior);
        {
            helix::ConfigDirGuard guard("env_contract");
            const char* during = std::getenv("HELIX_CONFIG_DIR");
            REQUIRE(during != nullptr);
            CHECK(std::string(during) == guard.dir.string());
            CHECK(std::filesystem::is_directory(guard.dir));
        }
        const char* after = std::getenv("HELIX_CONFIG_DIR");
        REQUIRE((after == nullptr) == (prior == nullptr));
        if (prior) {
            CHECK(std::string(after) == prior);
        }
    }
}
