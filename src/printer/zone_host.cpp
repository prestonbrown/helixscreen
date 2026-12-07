// SPDX-License-Identifier: GPL-3.0-or-later
#include "zone_host.h"

#include "ams_backend.h"
#include "ams_dryer.h"
#include "ams_state.h"
#include "standalone_dryer.h"

#include <algorithm>

namespace helix {
namespace {

/// The printer's filament system as a host. Reads AmsState's backend on every call and
/// holds no pointer, so a backend swap cannot leave it dangling.
class FilamentSystemZoneHost final : public IZoneHost {
  public:
    [[nodiscard]] printer::ZoneHostKind kind() const override {
        return printer::ZoneHostKind::FilamentSystem;
    }

    [[nodiscard]] std::vector<printer::EnvironmentZone> environment_zones(int unit) const override {
        AmsBackend* backend = AmsState::instance().get_backend();
        return backend ? backend->get_environment_zones(unit)
                       : std::vector<printer::EnvironmentZone>{};
    }

    [[nodiscard]] DryerInfo dryer_info(int unit) const override {
        AmsBackend* backend = AmsState::instance().get_backend();
        return backend ? helix::dryer_info(*backend, unit) : DryerInfo{};
    }

    [[nodiscard]] IDryer* dryer() override {
        AmsBackend* backend = AmsState::instance().get_backend();
        return backend ? backend->as<IDryer>() : nullptr;
    }

    [[nodiscard]] std::vector<DryingPreset> drying_presets(int /*unit*/) const override {
        AmsBackend* backend = AmsState::instance().get_backend();
        const IDryer* d = backend ? backend->as<IDryer>() : nullptr;
        return d ? d->get_drying_presets() : get_default_drying_presets();
    }
};

FilamentSystemZoneHost& filament_system_host() {
    static FilamentSystemZoneHost host;
    return host;
}

} // namespace

IZoneHost* zone_host(printer::ZoneHostKind kind) {
    switch (kind) {
    case printer::ZoneHostKind::FilamentSystem:
        return AmsState::instance().get_backend() ? &filament_system_host() : nullptr;
    case printer::ZoneHostKind::Standalone:
        return &standalone_dryer::StandaloneDryerRegistry::instance();
    }
    return nullptr;
}

IZoneHost* zone_host_of(const printer::EnvironmentZone& zone) {
    return zone_host(zone.host);
}

std::vector<printer::EnvironmentZone> all_environment_zones() {
    std::vector<printer::EnvironmentZone> zones;
    if (IZoneHost* fs = zone_host(printer::ZoneHostKind::FilamentSystem)) {
        zones = fs->environment_zones(-1);
    }
    auto standalone = standalone_dryer::StandaloneDryerRegistry::instance().environment_zones(-1);
    zones.insert(zones.end(), std::make_move_iterator(standalone.begin()),
                 std::make_move_iterator(standalone.end()));
    return zones;
}

DryerInfo zone_dryer_info(const printer::EnvironmentZone& zone) {
    const IZoneHost* host = zone_host_of(zone);
    return host ? host->dryer_info(zone.unit_index) : DryerInfo{};
}

bool same_device(const printer::EnvironmentZone& a, const printer::EnvironmentZone& b) {
    if (a.host != b.host) {
        return false;
    }
    if (a.host == printer::ZoneHostKind::Standalone) {
        return a.device_id == b.device_id;
    }
    return a.unit_index == b.unit_index;
}

} // namespace helix
