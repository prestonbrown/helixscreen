// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "async_lifetime_guard.h"
#include "filament_catalog.h"
#include "spoolman_catalog_search.h"
#include "spoolman_types.h"

#include <functional>
#include <string>
#include <vector>

namespace helix {

class IMoonrakerAPI;

/// A product the Filament list offers that the filament catalog does not hold: a filament of
/// the user's own Spoolman spools, or a SpoolmanDB entry. `ef.id` starts "spoolman:" or
/// "spoolmandb:".
struct PickableProduct {
    printer::EffectiveFilament ef;
    spoolman::ColorChoice color; ///< filament_id is the Spoolman record's, else 0
    float weight_g = 0;          ///< net filament weight of a full spool, 0 when unstated
    float spool_weight_g = 0;    ///< the empty spool's, 0 when unstated
    std::string color_name;      ///< the color's name, where the record states one apart
};

/// One product per filament record among @p spools, in list order.
std::vector<PickableProduct> products_from_spools(const std::vector<SpoolInfo>& spools);

/// A SpoolmanDB entry as a product.
PickableProduct product_from_external(const ExternalFilament& filament);

/// Entries of @p results in the printer's @p diameter_mm; one that states none passes.
std::vector<ExternalFilament> in_diameter(std::vector<ExternalFilament> results, float diameter_mm);

#if !defined(HELIX_PLATFORM_ESP32) // no Spoolman, no SpoolmanDB
/**
 * @brief The SpoolmanDB search behind the Filament list. Main thread only.
 *
 * One request is in flight at a time: a query typed while one runs waits, and the running
 * one's answer is dropped. A server without the route is remembered per connection
 * (SpoolmanCatalogSearch) and asked no more.
 */
class SpoolmanDbSearch {
  public:
    /// @p changed runs whenever loading(), failed() or results() may differ.
    explicit SpoolmanDbSearch(std::function<void()> changed) : changed_(std::move(changed)) {}

    /// Search for @p query; one too short to send clears the results.
    void search(IMoonrakerAPI* api, const std::string& query, float diameter_mm);
    /// Forget the query and results; a late answer does nothing.
    void reset();

    [[nodiscard]] const std::vector<PickableProduct>& results() const {
        return results_;
    }
    [[nodiscard]] bool loading() const {
        return loading_;
    }
    [[nodiscard]] bool failed() const {
        return failed_;
    }

  private:
    void send(std::string query);

    std::function<void()> changed_;
    SpoolmanCatalogSearch tickets_;
    helix::AsyncLifetimeGuard lifetime_;
    IMoonrakerAPI* api_ = nullptr;
    std::vector<PickableProduct> results_;
    std::string pending_;
    float diameter_mm_ = 1.75f;
    bool in_flight_ = false;
    bool has_pending_ = false;
    bool loading_ = false;
    bool failed_ = false;
};
#endif

} // namespace helix
