// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_history.h"

#include "app_globals.h"
#include "calibration_catalog.h"
#include "hardware_inventory.h"
#include "json_utils.h"
#include "lvgl/lvgl.h"
#include "printer_hardware_validation_state.h"
#include "printer_state.h"

#include "hv/json.hpp"

namespace helix::web_setup {

namespace {

nlohmann::json issues(const std::vector<HardwareIssue>& list) {
    nlohmann::json a = nlohmann::json::array();
    for (const HardwareIssue& i : list) {
        a.push_back({{"name", i.hardware_name},
                     {"kind", inventory::kind_name(i.kind)},
                     {"message", lv_tr(i.message.c_str())}});
    }
    return a;
}

} // namespace

SetupReply history_reply(const HistorySources& src) {
    nlohmann::json steps = nlohmann::json::array();
    if (src.calibration) {
        // Catalog run order; an id the catalog no longer knows is still shown.
        std::vector<std::string> order(calibration::all_step_ids().begin(),
                                       calibration::all_step_ids().end());
        for (const auto& [id, entry] : *src.calibration) {
            if (std::find(order.begin(), order.end(), id) == order.end()) {
                order.push_back(id);
            }
        }
        for (const std::string& id : order) {
            const auto it = src.calibration->find(id);
            if (it == src.calibration->end()) {
                continue;
            }
            const char* name = calibration::step_name(id);
            steps.push_back({{"id", id},
                             {"name", name ? lv_tr(name) : id.c_str()},
                             {"date", it->second.date},
                             {"summary", it->second.summary}});
        }
    }
    nlohmann::json hw = {{"critical", nlohmann::json::array()},
                         {"missing", nlohmann::json::array()},
                         {"new", nlohmann::json::array()},
                         {"items", nlohmann::json::array()}};
    if (src.hardware) {
        hw["critical"] = issues(src.hardware->critical_missing);
        hw["missing"] = issues(src.hardware->expected_missing);
        hw["new"] = issues(src.hardware->newly_discovered);
        for (const inventory::Item& item : src.hardware->items) {
            if (inventory::listed_as_issue(item)) {
                continue;
            }
            hw["items"].push_back({{"name", item.name},
                                   {"kind", inventory::kind_name(item.kind)},
                                   {"state", inventory::state_name(item.state)},
                                   {"label", lv_tr(inventory::state_label(item.state))},
                                   {"present", item.present}});
        }
    }
    return {200, json_util::safe_dump(nlohmann::json{
                     {"calibration", {{"loaded", src.calibration_loaded}, {"steps", steps}}},
                     {"hardware", hw}})};
}

HistorySources app_history_sources() {
    HistorySources src;
    auto& history = calibration::CalibrationHistory::instance();
    src.calibration = &history.entries();
    src.calibration_loaded = history.loaded();
    src.hardware =
        &get_printer_state().hardware_validation_state().get_hardware_validation_result();
    return src;
}

} // namespace helix::web_setup
