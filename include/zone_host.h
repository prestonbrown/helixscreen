// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Whoever reports environment zones and takes their dryer commands. The filament
// system is one host (an adapter over AmsState's backend); the standalone-dryer
// registry is the other. Surfaces iterate hosts and ask the zone's own host, so a
// dryer beside the filament system shows and drives exactly like one of its boxes.

#include "ams_drying_types.h"
#include "ams_environment_zone.h"

#include <vector>

namespace helix {

class IDryer;

class IZoneHost {
  public:
    [[nodiscard]] virtual printer::ZoneHostKind kind() const = 0;

    /// Every zone this host reports when @p unit is -1; otherwise the zones of the
    /// device @p unit belongs to (a filament-system unit, or one standalone dryer).
    [[nodiscard]] virtual std::vector<printer::EnvironmentZone>
    environment_zones(int unit = -1) const = 0;

    /// The dryer state behind @p unit; supported=false when there is none.
    [[nodiscard]] virtual DryerInfo dryer_info(int unit) const = 0;

    /// The command side, or nullptr when this host cannot drive a dryer.
    [[nodiscard]] virtual IDryer* dryer() = 0;

    /// Presets a surface offers for @p unit, before clamping to its limits.
    [[nodiscard]] virtual std::vector<DryingPreset> drying_presets(int unit) const = 0;

  protected:
    ~IZoneHost() = default;
};

/// The host of @p kind, or nullptr while there is none (no filament system).
[[nodiscard]] IZoneHost* zone_host(printer::ZoneHostKind kind);

/// The host that reported @p zone, or nullptr when it is gone.
[[nodiscard]] IZoneHost* zone_host_of(const printer::EnvironmentZone& zone);

/// Every host's zones: the filament system's first, then the standalone dryers in
/// registration order.
[[nodiscard]] std::vector<printer::EnvironmentZone> all_environment_zones();

/// The dryer state behind @p zone from its own host, or unsupported when the host is gone.
[[nodiscard]] DryerInfo zone_dryer_info(const printer::EnvironmentZone& zone);

/// Two zones sit in one device: one filament-system unit, or one standalone dryer.
/// Group headers and "same box" checks key on this rather than unit_index alone.
[[nodiscard]] bool same_device(const printer::EnvironmentZone& a,
                               const printer::EnvironmentZone& b);

} // namespace helix
