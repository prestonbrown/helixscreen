// SPDX-License-Identifier: GPL-3.0-or-later

#include "belt_pluck_gate.h"

#include "belt_dsp_probe.h"
#include "config.h"
#include "helix_version.h"
#include "platform_capabilities.h"
#include "screensaver_gate.h"

#include <algorithm>

namespace helix::ui {

double pluck_read_budget_ms(int cores, bool efficiency_cores_only) {
    // The screensavers' share of one core: what a job beside the UI may take here.
    const double share = saver_budget_share(cores, efficiency_cores_only, /*printing=*/false);
    return std::min(helix::calibration::kMaxReadMs, share * kPluckEveryS * 1000.0);
}

bool pluck_read_too_slow(double read_ms, double budget_ms) {
    return read_ms > 0.0 && read_ms > budget_ms;
}

std::optional<PluckReadEntry> parse_pluck_read(const nlohmann::json* node) {
    if (node == nullptr || !node->is_object()) {
        return std::nullopt;
    }
    const auto read_ms = node->find("read_ms");
    const auto key = parse_measurement_key(*node);
    if (read_ms == node->end() || !read_ms->is_number() || !key) {
        return std::nullopt;
    }
    const double ms = read_ms->get<double>();
    if (!(ms > 0.0)) {
        return std::nullopt;
    }
    return PluckReadEntry{ms, key->board, key->version};
}

nlohmann::json pluck_read_json(const PluckReadEntry& entry) {
    nlohmann::json node{{"read_ms", entry.read_ms}};
    write_measurement_key(node, {entry.board, entry.version});
    return node;
}

double stored_pluck_read_ms(const helix::Config& config, const MeasurementKey& key) {
    const auto entry = parse_pluck_read(config.try_get_json(kPluckReadPath));
    if (!entry || !(MeasurementKey{entry->board, entry->version} == key)) {
        return 0.0;
    }
    return entry->read_ms;
}

void save_pluck_read(helix::Config& config, const PluckReadEntry& entry) {
    config.set<nlohmann::json>(kPluckReadPath, pluck_read_json(entry));
    config.save();
}

const MeasurementKey& pluck_measurement_key() {
    // The display backend is left out: it does not change what one read costs.
    static const MeasurementKey key{
        board_fingerprint(current_board_facts(helix::PlatformCapabilities::detect(), "")),
        helix_version_full()};
    return key;
}

} // namespace helix::ui
