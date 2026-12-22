// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_settings_template_contract.cpp
 * @brief config/settings.json.template is what a contributor copies to config/settings.json.
 *
 * The loader depends on its structure: a missing config_version reads as a tarball
 * default and a backup is restored over the file, and a singular "printer" object
 * beside "printers" is never migrated.
 */

#include "config.h"
#include "theme_loader.h"

#include <fstream>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {

/// Resolve the repo root from __FILE__ so the test does not depend on cwd.
std::string repo_root() {
    std::string src = __FILE__;
    auto pos = src.rfind("/tests/unit/");
    if (pos != std::string::npos) {
        return src.substr(0, pos);
    }
    return ".";
}

nlohmann::json load_template() {
    const std::string path = repo_root() + "/config/settings.json.template";
    std::ifstream f(path);
    INFO("template missing or unreadable: " << path);
    REQUIRE(f.is_open());
    // Parse non-throwing so a malformed template reports as a clean failure
    // rather than an exception escaping the test binary.
    auto data = nlohmann::json::parse(f, nullptr, false);
    INFO("template is not valid JSON: " << path);
    REQUIRE_FALSE(data.is_discarded());
    return data;
}

bool theme_file_exists(const std::string& name) {
    const std::string path = repo_root() + "/assets/config/themes/defaults/" + name + ".json";
    std::ifstream f(path);
    return f.is_open();
}

} // namespace

TEST_CASE("settings template is a config the loader applies", "[config][template]") {
    auto tpl = load_template();

    REQUIRE(tpl.contains("config_version"));
    CHECK(tpl["config_version"] == helix::kCurrentConfigVersion);

    CHECK_FALSE(tpl.contains("printer"));
    REQUIRE(tpl.contains("active_printer_id"));
    const auto active = tpl["active_printer_id"].get<std::string>();
    CAPTURE(active);
    REQUIRE(tpl["printers"].contains(active));
    // Copied verbatim, so loopback and never a real LAN address.
    const auto host = tpl["printers"][active]["moonraker_host"].get<std::string>();
    CAPTURE(host);
    CHECK((host == "127.0.0.1" || host == "localhost"));

    const auto theme = tpl["display"]["theme"].get<std::string>();
    CAPTURE(theme);
    CHECK(theme_file_exists(theme));
}
