// SPDX-License-Identifier: GPL-3.0-or-later
#include "standalone_dryer.h"

#include "hv/json.hpp"

namespace helix::standalone_dryer {

struct StandaloneDryerRegistry::Zone {};
struct StandaloneDryerRegistry::Dryer {};

StandaloneDryerRegistry::StandaloneDryerRegistry() = default;
StandaloneDryerRegistry::~StandaloneDryerRegistry() = default;

StandaloneDryerRegistry& StandaloneDryerRegistry::instance() {
    static StandaloneDryerRegistry registry;
    return registry;
}

std::string validate_spec(const DryerSpec&) {
    return {};
}

std::string validate_reading(const DryerSpec&, const DryerReading&) {
    return {};
}

std::string plugin_owner(const std::string& plugin_id) {
    return "plugin:" + plugin_id;
}

void StandaloneDryerRegistry::set_gcode_sender(GcodeSender) {}
void StandaloneDryerRegistry::init_subjects() {}
void StandaloneDryerRegistry::deinit_subjects() {}
lv_subject_t* StandaloneDryerRegistry::version_subject() {
    return nullptr;
}
void StandaloneDryerRegistry::on_discovery(const PrinterDiscovery&) {}
void StandaloneDryerRegistry::update_from_status(const nlohmann::json&) {}
void StandaloneDryerRegistry::reset_printer_scope() {}
bool StandaloneDryerRegistry::empty() const {
    return true;
}
std::vector<printer::EnvironmentZone> StandaloneDryerRegistry::environment_zones(int) const {
    return {};
}
DryerInfo StandaloneDryerRegistry::dryer_info(int) const {
    return {};
}
std::vector<DryingPreset> StandaloneDryerRegistry::drying_presets(int) const {
    return {};
}
DryerInfo StandaloneDryerRegistry::get_dryer_info(int) const {
    return {};
}
AmsError StandaloneDryerRegistry::start_drying(float, int, int, int) {
    return AmsErrorHelper::not_supported("Dryer");
}
AmsError StandaloneDryerRegistry::stop_drying(int) {
    return AmsErrorHelper::not_supported("Dryer");
}
AmsError StandaloneDryerRegistry::set_keep_dry(int, bool) {
    return AmsErrorHelper::not_supported("Keep dry");
}
bool StandaloneDryerRegistry::handled_natively(std::string_view) const {
    return false;
}
std::string StandaloneDryerRegistry::add_dryer(const std::string&, DryerSpec, DryerControl) {
    return "not implemented";
}
std::string StandaloneDryerRegistry::update_dryer(const std::string&, const std::string&,
                                                  const DryerReading&) {
    return "not implemented";
}
void StandaloneDryerRegistry::remove_dryer(const std::string&, const std::string&) {}
void StandaloneDryerRegistry::remove_owner(const std::string&) {}

} // namespace helix::standalone_dryer
