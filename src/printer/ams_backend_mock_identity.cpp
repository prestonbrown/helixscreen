// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The setters that give the mock backend a particular unit's identity.

#include "ams_backend_mock.h"

#include <spdlog/spdlog.h>

#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace helix {

void AmsBackendMock::set_unit_model(const std::string& model, PathTopology topology) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (system_info_.units.empty())
        return;
    system_info_.units[0].model = model;
    system_info_.units[0].topology = topology;
    // The one unit's path is the backend's: get_unit_topology() falls back to it.
    topology_ = topology;
}

void AmsBackendMock::set_unit_layout(const std::vector<int>& lanes_per_unit) {
    std::lock_guard<std::mutex> lock(mutex_);
    int total = 0;
    for (const int lanes : lanes_per_unit) {
        total += lanes;
    }
    if (lanes_per_unit.empty() || total != slots_.slot_count() || system_info_.units.empty()) {
        spdlog::warn("[AmsBackendMock] Unit layout of {} lanes does not fit {} slots", total,
                     slots_.slot_count());
        return;
    }
    std::vector<std::pair<std::string, std::vector<std::string>>> units;
    int gate = 0;
    for (size_t u = 0; u < lanes_per_unit.size(); ++u) {
        std::vector<std::string> names;
        for (int s = 0; s < lanes_per_unit[u]; ++s) {
            names.push_back(slots_.name_of(gate));
            if (auto* entry = slots_.get_mut(gate)) {
                entry->info.slot_index = s;
            }
            ++gate;
        }
        units.emplace_back("Mock MMU " + std::to_string(u + 1), std::move(names));
    }
    slots_.reorganize(units);

    const AmsUnit first = system_info_.units.front();
    system_info_.units.clear();
    gate = 0;
    for (size_t u = 0; u < units.size(); ++u) {
        AmsUnit unit = first;
        unit.unit_index = static_cast<int>(u);
        unit.name = units[u].first;
        unit.display_name.clear();
        unit.slot_count = lanes_per_unit[u];
        unit.first_slot_global_index = gate;
        gate += lanes_per_unit[u];
        system_info_.units.push_back(std::move(unit));
    }
}

void AmsBackendMock::rename_unit(int unit_index, const std::string& name) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (unit_index >= 0 && unit_index < static_cast<int>(system_info_.units.size()))
        system_info_.units[static_cast<size_t>(unit_index)].name = name;
}

void AmsBackendMock::set_ace_identity() {
    std::lock_guard<std::mutex> lock(mutex_);
    system_info_.type = AmsType::ACE;
    system_info_.type_name = "ACE";
}

void AmsBackendMock::set_openams_identity() {
    std::lock_guard<std::mutex> lock(mutex_);
    system_info_.type = AmsType::OPENAMS;
    system_info_.type_name = "OpenAMS";
}

void AmsBackendMock::set_endless_spool_supported(bool supported) {
    std::lock_guard<std::mutex> lock(mutex_);
    endless_spool_supported_ = supported;
    system_info_.endless_spool_enabled = supported;
    spdlog::debug("[AmsBackendMock] Endless spool supported set to {}", supported);
}

void AmsBackendMock::set_endless_spool_editable(bool editable) {
    std::lock_guard<std::mutex> lock(mutex_);
    endless_spool_editable_ = editable;
    spdlog::debug("[AmsBackendMock] Endless spool editable set to {}", editable);
}

} // namespace helix
