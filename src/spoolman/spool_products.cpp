// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "spool_products.h"

#include "core/text_io.h"
#include "i_moonraker_api.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <set>

namespace helix {

std::vector<PickableProduct> products_from_spools(const std::vector<SpoolInfo>& spools) {
    std::vector<PickableProduct> products;
    std::set<int> seen;
    for (const SpoolInfo& spool : spools) {
        if (spool.filament_id <= 0 || spool.vendor.empty() || spool.material.empty() ||
            !seen.insert(spool.filament_id).second) {
            continue;
        }
        PickableProduct p;
        p.ef.id = "spoolman:" + std::to_string(spool.filament_id);
        p.ef.brand = spool.vendor;
        p.ef.name = spool.filament_name.empty() ? spool.material : spool.filament_name;
        p.ef.type = spool.material;
        p.ef.nozzle_min = spool.nozzle_temp_min;
        p.ef.nozzle_max = spool.nozzle_temp_max;
        p.ef.nozzle_recommended = spool.nozzle_temp_recommended;
        p.ef.bed_temp =
            spool.bed_temp_recommended > 0 ? spool.bed_temp_recommended : spool.bed_temp_max;
        p.color = spoolman::record_colors(spool.color_hex, spool.multi_color_hexes,
                                          spool.multi_color_direction);
        p.color.filament_id = spool.filament_id;
        p.color_name = spool.color_name;
        p.weight_g = static_cast<float>(spool.filament_weight_g);
        p.spool_weight_g = static_cast<float>(spool.filament_spool_weight_g);
        products.push_back(std::move(p));
    }
    return products;
}

PickableProduct product_from_external(const ExternalFilament& f) {
    PickableProduct p;
    p.ef.id = "spoolmandb:" + f.id;
    p.ef.brand = f.manufacturer;
    p.ef.name = f.name.empty() ? f.id : f.name;
    p.ef.type = f.material;
    p.ef.nozzle_min = p.ef.nozzle_max = p.ef.nozzle_recommended = f.extruder_temp;
    p.ef.bed_temp = f.bed_temp;
    p.ef.density_g_cm3 = f.density;
    std::string multi;
    for (const std::string& hex : f.color_hexes) {
        multi += (multi.empty() ? "" : ",") + hex;
    }
    p.color = spoolman::record_colors(f.color_hex, multi, f.multi_color_direction);
    p.weight_g = f.weight;
    p.spool_weight_g = f.spool_weight;
    return p;
}

std::vector<ExternalFilament> in_diameter(std::vector<ExternalFilament> results,
                                          float diameter_mm) {
    results.erase(std::remove_if(results.begin(), results.end(),
                                 [diameter_mm](const ExternalFilament& f) {
                                     return f.diameter > 0 &&
                                            std::abs(f.diameter - diameter_mm) > 0.1f;
                                 }),
                  results.end());
    return results;
}

void SpoolmanDbSearch::reset() {
    tickets_.invalidate();
    lifetime_.invalidate();
    in_flight_ = has_pending_ = loading_ = failed_ = false;
    results_.clear();
    api_ = nullptr;
}

void SpoolmanDbSearch::search(IMoonrakerAPI* api, const std::string& query, float diameter_mm) {
    api_ = api;
    diameter_mm_ = diameter_mm;
    const std::string wanted(text_io::trim(query));
    const bool unavailable =
        !api || SpoolmanCatalogSearch::availability(api->get_client().connection_generation()) ==
                    SpoolmanCatalogSearch::Availability::Unavailable;
    results_.clear();
    failed_ = false;
    if (unavailable || !SpoolmanCatalogSearch::is_searchable(wanted)) {
        tickets_.invalidate();
        has_pending_ = loading_ = false;
        changed_();
        return;
    }
    loading_ = true;
    if (in_flight_) {
        tickets_.invalidate();
        pending_ = wanted;
        has_pending_ = true;
    } else {
        send(wanted);
    }
    changed_();
}

void SpoolmanDbSearch::send(std::string query) {
    const uint64_t conn = api_->get_client().connection_generation();
    const uint64_t ticket = tickets_.begin();
    in_flight_ = true;
    // Whichever way it ends, the slot frees and a waiting query goes.
    const auto finish = [this, ticket]() {
        in_flight_ = false;
        if (has_pending_) {
            has_pending_ = false;
            send(std::move(pending_));
            return false;
        }
        return tickets_.is_current(ticket);
    };
    api_->spoolman().search_spoolman_external_filaments(
        query, SpoolmanCatalogSearch::kResultLimit,
        lifetime_.bg_cb("SpoolmanDbSearch::results",
                        [this, conn, finish](std::vector<ExternalFilament> results) {
                            SpoolmanCatalogSearch::record_success(conn);
                            if (!finish()) {
                                return;
                            }
                            loading_ = false;
                            results_.clear();
                            for (const ExternalFilament& f :
                                 in_diameter(std::move(results), diameter_mm_)) {
                                results_.push_back(product_from_external(f));
                            }
                            changed_();
                        }),
        lifetime_.bg_cb("SpoolmanDbSearch::error", [this, conn, finish](const MoonrakerError& err) {
            SpoolmanCatalogSearch::record_error(conn, err);
            if (!finish()) {
                return;
            }
            loading_ = false;
            failed_ = !err.is_not_found();
            spdlog::warn("[SpoolmanDbSearch] search failed: {}", err.message);
            changed_();
        }));
}

} // namespace helix
