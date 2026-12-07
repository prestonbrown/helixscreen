// SPDX-License-Identifier: GPL-3.0-or-later
#include "zone_host.h"

namespace helix {

IZoneHost* zone_host(printer::ZoneHostKind) {
    return nullptr;
}

IZoneHost* zone_host_of(const printer::EnvironmentZone&) {
    return nullptr;
}

std::vector<printer::EnvironmentZone> all_environment_zones() {
    return {};
}

DryerInfo zone_dryer_info(const printer::EnvironmentZone&) {
    return {};
}

bool same_device(const printer::EnvironmentZone&, const printer::EnvironmentZone&) {
    return false;
}

} // namespace helix
