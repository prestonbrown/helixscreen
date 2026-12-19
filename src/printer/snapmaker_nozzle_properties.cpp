// SPDX-License-Identifier: GPL-3.0-or-later

#include "snapmaker_nozzle_properties.h"

#include "json_utils.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>

namespace helix::snapmaker::nozzle {

namespace {

using json = nlohmann::json;

/// A reading this close to a listed diameter is that diameter.
constexpr double kReadingTolerance = 1e-4;

/// The one rule for "is this a listed diameter": the kDiameters entry @p mm is
/// within tolerance of, or nullopt.
std::optional<double> listed_diameter(double mm) {
    const auto it = std::find_if(kDiameters.begin(), kDiameters.end(), [mm](double listed) {
        return std::fabs(listed - mm) <= kReadingTolerance;
    });
    return it == kDiameters.end() ? std::nullopt : std::optional<double>(*it);
}

std::string format_option(double mm) {
    return fmt::format("{:.1f} mm", mm);
}

bool is_high_flow_size(double mm) {
    return std::fabs(mm - kHighFlowDiameter) <= kReadingTolerance;
}

bool reports_high_flow(const Nozzle& n) {
    return n.volume_type && *n.volume_type == kHighFlow;
}

} // namespace

std::vector<std::string> diameter_options() {
    std::vector<std::string> out;
    for (const double mm : kDiameters) {
        out.push_back(format_option(mm));
    }
    return out;
}

std::vector<std::string> flow_options() {
    return {"Standard", "High Flow"};
}

std::string diameter_option(double mm) {
    const auto listed = listed_diameter(mm);
    return listed ? format_option(*listed) : std::string();
}

std::string flow_option(const std::string& volume_type) {
    if (volume_type == kStandard) {
        return "Standard";
    }
    return volume_type == kHighFlow ? "High Flow" : std::string();
}

std::optional<double> diameter_from_option(const std::string& option) {
    for (const double mm : kDiameters) {
        if (option == format_option(mm)) {
            return mm;
        }
    }
    return std::nullopt;
}

std::optional<std::string> volume_type_from_option(const std::string& option) {
    if (option == "Standard") {
        return std::string(kStandard);
    }
    if (option == "High Flow") {
        return std::string(kHighFlow);
    }
    return std::nullopt;
}

bool flow_selectable(const Nozzle& reported) {
    if (!reported.diameter || !listed_diameter(*reported.diameter)) {
        return false;
    }
    return is_high_flow_size(*reported.diameter) || reports_high_flow(reported);
}

std::optional<json> change_params(int head, const Nozzle& reported, const Nozzle& wanted) {
    const std::optional<double> source = wanted.diameter ? wanted.diameter : reported.diameter;
    const std::optional<double> diameter = source ? listed_diameter(*source) : std::nullopt;
    if (!diameter) {
        return std::nullopt;
    }
    const bool at_high_flow_size = is_high_flow_size(*diameter);
    if (wanted.volume_type && *wanted.volume_type == kHighFlow && !at_high_flow_size) {
        return std::nullopt;
    }

    std::optional<std::string> volume_type;
    if (wanted.volume_type) {
        if (wanted.volume_type != reported.volume_type) {
            volume_type = wanted.volume_type;
        }
    } else if (!at_high_flow_size && reports_high_flow(reported)) {
        volume_type = std::string(kStandard);
    }

    const bool same_diameter = reported.diameter && listed_diameter(*reported.diameter) == diameter;
    if (same_diameter && !volume_type) {
        return std::nullopt;
    }

    json_util::ObjectBuilder params;
    params.add("extruder", head).add("diameter", *diameter);
    if (volume_type) {
        params.add("volume_type", *volume_type);
    }
    return params.build();
}

Reply read_reply(const json& response) {
    const json* result = json_util::find_member(response, "result");
    const json& body = result != nullptr ? *result : response;
    const json* state = json_util::find_member(body, "state");
    if (state == nullptr || !state->is_string()) {
        return {};
    }
    const std::string& text = state->get_ref<const std::string&>();
    if (text == "success") {
        return {ReplyKind::Accepted, {}};
    }
    if (text == "error") {
        return {ReplyKind::Refused, json_util::safe_string(body, "message")};
    }
    return {};
}

} // namespace helix::snapmaker::nozzle
