// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// AFC's lifetime statistics: the afc_stats Moonraker database namespace AFC writes
// as it works, fetched on request (AFC pushes none of it), and the blade reset.

#include "afc_statistics.h"
#include "afc_status_parse.h"
#include "ams_backend_afc.h"
#include "moonraker_error.h"

#include <spdlog/spdlog.h>

#include "hv/json.hpp"

namespace helix {

AmsStatistics AmsBackendAfc::get_statistics() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return afc_statistics_;
}

void AmsBackendAfc::refresh_statistics() {
    if (!client_) {
        return;
    }
    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "server.database.get_item", nlohmann::json{{"namespace", "afc_stats"}},
        [this, token](const nlohmann::json& response) {
            token.defer("AmsBackendAfc::refresh_statistics", [this, response]() {
                const nlohmann::json& value = afc::database_item_value(response);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    afc::StatisticsContext context;
                    context.cut_threshold = tool_cut_threshold_;
                    for (int i = 0; i < slots_.slot_count(); ++i) {
                        context.lanes.emplace_back(slots_.name_of(i), i);
                    }
                    afc_statistics_ = afc::read_statistics(value, context);
                }
                emit_event(EVENT_STATE_CHANGED);
            });
        },
        [](const MoonrakerError& err) {
            spdlog::debug("[AMS AFC] No afc_stats to read: {}", err.message);
        },
        0, true);
}

AmsError AmsBackendAfc::reset_counter(const std::string& id) {
    const std::string gcode = afc::counter_reset_gcode(id);
    if (gcode.empty()) {
        return AmsErrorHelper::not_supported("Counter reset");
    }
    // AFC writes the zeroed count to its database as the command runs.
    return execute_gcode(gcode, [this] { refresh_statistics(); });
}

} // namespace helix
