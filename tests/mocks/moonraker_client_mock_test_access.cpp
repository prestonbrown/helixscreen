// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/moonraker_client_mock_test_access.h"

#include "helix_shared_callback.h"
#include "moonraker_client_mock.h"

#include <mutex>
#include <utility>

#include "hv/json.hpp"

namespace helix {

std::string MoonrakerClientMockTestAccess::chamber_heater_status_key(const MoonrakerClientMock& c) {
    return c.chamber_heater_status_key();
}

void MoonrakerClientMockTestAccess::stage_config_change(MoonrakerClientMock& c,
                                                        const std::string& section,
                                                        const std::string& option,
                                                        const std::string& value) {
    c.stage_config_change(section, option, value);
}

void MoonrakerClientMockTestAccess::drop_pending_config(MoonrakerClientMock& c) {
    std::lock_guard<std::mutex> lock(c.pending_config_mutex_);
    c.pending_config_items_.clear();
    c.pending_removed_sections_.clear();
}

void MoonrakerClientMockTestAccess::dispatch_initial_state(MoonrakerClientMock& c) {
    c.dispatch_initial_state();
}

nlohmann::json MoonrakerClientMockTestAccess::ifs_module_status(const MoonrakerClientMock& c) {
    return c.ifs_module_status_json();
}

nlohmann::json MoonrakerClientMockTestAccess::ifs_module_materials(const MoonrakerClientMock& c) {
    return c.ifs_module_materials_json();
}

nlohmann::json MoonrakerClientMockTestAccess::ifs_module_vars(const MoonrakerClientMock& c) {
    return c.ifs_module_vars_json();
}

nlohmann::json MoonrakerClientMockTestAccess::cfs_box_status(const MoonrakerClientMock& c) {
    return c.cfs_box_status_json();
}

bool MoonrakerClientMockTestAccess::ifs_module_head_loaded(const MoonrakerClientMock& c) {
    return c.ifs_module_head_loaded_.load();
}

void MoonrakerClientMockTestAccess::advance_secondary_extruders(MoonrakerClientMock& c, double dt) {
    c.advance_secondary_extruders(dt);
}

void MoonrakerClientMockTestAccess::advance_medusa(MoonrakerClientMock& c) {
    c.advance_medusa_swap();
}

uint32_t MoonrakerClientMockTestAccess::tick_count(const MoonrakerClientMock& c) {
    return c.tick_count_.load();
}

void MoonrakerClientMockTestAccess::set_replay_start(MoonrakerClientMock& c,
                                                     std::chrono::steady_clock::time_point when) {
    c.replay_start_ = when;
}

void MoonrakerClientMockTestAccess::pump_replay(MoonrakerClientMock& c) {
    c.pump_replay();
}

size_t MoonrakerClientMockTestAccess::replay_next(const MoonrakerClientMock& c) {
    return c.replay_next_;
}

void MoonrakerClientMockTestAccess::set_dragonbreath_offline(MoonrakerClientMock& c, bool offline) {
    c.dragonbreath_offline_ = offline;
}

void MoonrakerClientMockTestAccess::set_method_handler(MoonrakerClientMock& c,
                                                       const std::string& method,
                                                       mock_internal::MethodHandler handler) {
    c.method_handlers_[method] = std::move(handler);
}

void MoonrakerClientMockTestAccess::set_print_state(MoonrakerClientMock& c, int state) {
    c.print_state_.store(state);
}

void MoonrakerClientMockTestAccess::report_full_disk(MoonrakerClientMock& c) {
    set_method_handler(
        c, "server.files.get_directory",
        [](MoonrakerClientMock*, const nlohmann::json&,
           helix::SharedCallback<void(const nlohmann::json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)>) -> bool {
            if (success_cb) {
                success_cb(nlohmann::json{
                    {"result",
                     {{"dirs", nlohmann::json::array()},
                      {"files", nlohmann::json::array()},
                      {"disk_usage",
                       {{"total", 1ULL << 30}, {"used", 1ULL << 30}, {"free", 0}}}}}});
            }
            return true;
        });
}

} // namespace helix
