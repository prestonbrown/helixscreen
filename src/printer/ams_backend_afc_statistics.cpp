// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// AFC's lifetime statistics: the afc_stats Moonraker database namespace AFC writes
// as it works, fetched on request (AFC pushes none of it), and the blade reset.

#if HELIX_HAS_AMS_STATISTICS // the whole file: kept off builds without statistics

#include "afc_statistics.h"
#include "afc_status_parse.h"
#include "ams_backend_afc.h"
#include "moonraker_error.h"

#include <spdlog/spdlog.h>

#include "hv/json.hpp"

namespace helix {

// ESP32_STUB_OK: declared only with HELIX_HAS_AMS_STATISTICS, which the firmware sets to 0
AmsStatistics AmsBackendAfc::get_statistics() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return afc_statistics_;
}

// ESP32_STUB_OK: declared only with HELIX_HAS_AMS_STATISTICS, which the firmware sets to 0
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
                    afc::hold_pending_resets(afc_statistics_, pending_counter_resets_);
                }
                emit_event(EVENT_STATE_CHANGED);
            });
        },
        [](const MoonrakerError& err) {
            spdlog::debug("[AMS AFC] No afc_stats to read: {}", err.message);
        },
        0, true);
}

// ESP32_STUB_OK: declared only with HELIX_HAS_AMS_STATISTICS, which the firmware sets to 0
AmsError AmsBackendAfc::reset_counter(const std::string& id) {
    const std::string gcode = afc::counter_reset_gcode(id);
    if (gcode.empty()) {
        return AmsErrorHelper::not_supported("Counter reset");
    }
    // AFC queues the zeroed count for its database writer and answers before it is
    // written, so a fetch right after can still read the old count: the counter
    // shows 0 here and is held there until a fetch reads the reset.
    return execute_gcode(gcode, [this, id] {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& counter : afc_statistics_.counters) {
                if (counter.id == id && counter.count > 0) {
                    pending_counter_resets_[id] = counter.count;
                    counter.count = 0;
                }
            }
        }
        emit_event(EVENT_STATE_CHANGED);
        refresh_statistics();
    });
}

} // namespace helix

#endif // HELIX_HAS_AMS_STATISTICS
