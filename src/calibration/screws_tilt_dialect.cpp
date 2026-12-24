// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "screws_tilt_dialect.h"

#include "printer_discovery.h"
#include "snapmaker_screws_tilt.h"

#include <cctype>
#include <string>
#include <string_view>

#include "hv/json.hpp"

namespace helix::screws_tilt {

void reconcile_on_connect(IMoonrakerClient& client, const PrinterDiscovery& hw,
                          const nlohmann::json& initial_status) {
    if (hw.screws_tilt_dialect() == ScrewsTiltDialect::SnapmakerAuto) {
        snapmaker::screws_tilt::reconcile_on_connect(client, initial_status);
    }
}

void request_exit(IMoonrakerClient& client, const PrinterDiscovery& hw) {
    if (hw.screws_tilt_dialect() == ScrewsTiltDialect::SnapmakerAuto) {
        snapmaker::screws_tilt::request_exit(client);
    }
}

bool start_dialect_sequence(IMoonrakerClient& client, IMoonrakerAPI& api,
                            const PrinterDiscovery& hw, ScrewTiltCallback on_success,
                            helix::SharedCallback<void(const MoonrakerError&)> on_error) {
    if (hw.screws_tilt_dialect() == ScrewsTiltDialect::SnapmakerAuto) {
        snapmaker::screws_tilt::start_sequence(client, api, std::move(on_success),
                                               std::move(on_error));
        return true;
    }
    return false;
}

bool plate_must_be_off(const PrinterDiscovery& hw) {
    return hw.screws_tilt_dialect() == ScrewsTiltDialect::SnapmakerAuto;
}

bool homes_itself(const PrinterDiscovery& hw) {
    return hw.screws_tilt_dialect() == ScrewsTiltDialect::SnapmakerAuto;
}

const std::vector<const char*>& config_section_names() {
    static const std::vector<const char*> names{"screws_tilt_adjust",
                                                snapmaker::screws_tilt::kModuleName};
    return names;
}

int config_screw_count(const nlohmann::json& section) {
    if (!section.is_object()) {
        return 0;
    }
    constexpr std::string_view kPrefix = "screw";
    int count = 0;
    for (const auto& item : section.items()) {
        const std::string& key = item.key();
        if (key.size() <= kPrefix.size() || key.compare(0, kPrefix.size(), kPrefix) != 0) {
            continue;
        }
        bool digits = true;
        for (size_t i = kPrefix.size(); i < key.size(); ++i) {
            digits = digits && std::isdigit(static_cast<unsigned char>(key[i])) != 0;
        }
        count += digits ? 1 : 0;
    }
    return count;
}

} // namespace helix::screws_tilt
