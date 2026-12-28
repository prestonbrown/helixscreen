// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "send_bundle_cmd.h"

#include "config_migrations.h"
#include "core/data_root_resolver.h"
#include "core/file_io.h"
#include "json_utils.h"
#include "logging_init.h"
#include "system/crash_history.h"
#include "system/debug_bundle_collector.h"
#include "utils/network_validation.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <cstdio>

#include "hv/json.hpp"

namespace helix {

std::string moonraker_url_from_settings(const nlohmann::json& settings) {
    std::string host;
    int port = kDefaultMoonrakerPort;
    const std::string active = config::detail::find_active_printer_key(settings);
    if (const auto* printer = json_util::find_path(settings, "printers", active.c_str())) {
        host = json_util::safe_string(*printer, "moonraker_host", std::string());
        port = json_util::safe_int(*printer, "moonraker_port", port);
    }
    return fmt::format("http://{}:{}", host.empty() ? "127.0.0.1" : host, port);
}

int run_send_debug_bundle() {
    // The ring would hold this command's own lines and pass for the app's log.
    spdlog::set_level(spdlog::level::off);
    logging::clear_ring_buffer();

    const std::string settings_file = writable_path("settings.json");
    const auto settings = nlohmann::json::parse(
        text_io::read_file(settings_file).value_or(std::string()), nullptr, false);
    const std::string moonraker = moonraker_url_from_settings(settings);
    printf("Settings:  %s%s\n", settings_file.c_str(),
           settings.is_object() ? "" : " (missing or not readable)");
    printf("Moonraker: %s\n", moonraker.c_str());

    uint64_t ticket = 0;
    auto result = DebugBundleCollector::refuse_send(ticket);
    if (!result) {
        printf("Making and sending a debug bundle. This can take a minute or two.\n");
        fflush(stdout);
        CrashHistory::instance().init(get_user_config_dir());
        DebugBundleCollector::use_moonraker_url(moonraker);
        BundleOptions options;
        options.include_klipper_logs = true;
        options.include_moonraker_logs = true;
        result = DebugBundleCollector::upload_without_ui(
            options, ticket, "sent from the command line, not by the running app");
    }
    printf("%s\n", bundle_outcome_text(*result).c_str());
    return result->success ? 0 : 1;
}

} // namespace helix
