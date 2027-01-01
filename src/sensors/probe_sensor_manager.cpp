// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "probe_sensor_manager.h"

#include "core/text_io.h"
#include "json_utils.h"
#include "printer_discovery.h"
#include "probe_touch_z.h"
#include "spdlog/spdlog.h"

#include <algorithm>
#include <cmath>
#include <string_view>

#include "hv/json.hpp"

namespace helix::sensors {

namespace {

constexpr uint8_t kZProbe = static_cast<uint8_t>(ProbeSensorRole::Z_PROBE);

ProbeSensorType type_of(const SensorEntry& entry) {
    return static_cast<ProbeSensorType>(entry.type);
}

// Where each probe type publishes the keys this manager reads, per upstream
// source (table in docs/devel/SENSOR_MANAGEMENT.md). The Cartographer plugin
// nests last_z_result per mode on its own object; the flat keys live on the
// probe object it registers.
std::string status_object(ProbeSensorType type, const std::string& klipper_name) {
    return type == ProbeSensorType::CARTOGRAPHER ? "probe" : klipper_name;
}

// last_query is the result of the last QUERY_PROBE. Beacon publishes none, and
// probe_eddy_current never sets it because it rejects QUERY_PROBE.
bool publishes_last_query(ProbeSensorType type) {
    return type != ProbeSensorType::BEACON && type != ProbeSensorType::EDDY_CURRENT;
}

/// The status fields a probe is subscribed to; last_query first, for the types
/// that publish it.
constexpr const char* kProbeStatusFields[] = {"last_query", "last_probe_position", "last_z_result",
                                              "z_offset", "name"};

// One physical probe can register several objects: Klipper's probe modules,
// Beacon and Cartographer all also register the generic probe object. Keep the
// most specific object only, so a single probe reads as one sensor and is
// subscribed once. An eddy object beside a named scanner is dropped too.
// note() every type of the set first, then ask alias() of each.
struct AliasRule {
    bool has_specific = false;
    bool has_named_scanner = false;

    void note(ProbeSensorType t) {
        has_specific |= t != ProbeSensorType::STANDARD;
        has_named_scanner |= t == ProbeSensorType::CARTOGRAPHER || t == ProbeSensorType::BEACON;
    }
    [[nodiscard]] bool alias(ProbeSensorType t) const {
        return (has_specific && t == ProbeSensorType::STANDARD) ||
               (has_named_scanner && t == ProbeSensorType::EDDY_CURRENT);
    }
};

// Klicky probes register as a plain [probe] and are told apart by their
// deploy/dock macro pair.
bool has_klicky_macros(const std::vector<std::string>& klipper_objects) {
    constexpr std::string_view kMacroPrefix = "gcode_macro ";
    constexpr std::string_view kMacros[] = {"ATTACH_PROBE", "DOCK_PROBE", "_Probe_Deploy",
                                            "_Probe_Stow"};
    bool found[4] = {};
    for (const auto& obj : klipper_objects) {
        const std::string_view name(obj);
        if (name.substr(0, kMacroPrefix.size()) != kMacroPrefix) {
            continue;
        }
        const std::string_view macro = name.substr(kMacroPrefix.size());
        for (size_t i = 0; i < 4; ++i) {
            found[i] = found[i] || macro == kMacros[i];
        }
    }
    return (found[0] && found[1]) || (found[2] && found[3]);
}

// Config values are strings in configfile.config.
std::optional<float> configured_z_offset(const nlohmann::json& section) {
    const auto it = section.find("z_offset");
    if (it == section.end()) {
        return std::nullopt;
    }
    if (it->is_string()) {
        return helix::text_io::parse_leading<float>(it->get<std::string>());
    }
    if (it->is_number()) {
        return it->get<float>();
    }
    return std::nullopt;
}

// register_as_probe on a probe module's config section: whether the module
// registers Klipper's generic probe object. nullopt when the section does not
// say, or says it in a spelling Klipper's getboolean would refuse.
std::optional<bool> registers_as_probe(const std::string& section_name,
                                       const PrinterDiscovery& hw) {
    const nlohmann::json* section = hw.section(section_name);
    if (section == nullptr || !section->is_object()) {
        return std::nullopt;
    }
    const auto it = section->find("register_as_probe");
    if (it == section->end()) {
        return std::nullopt;
    }
    const bool value = helix::json_util::as_bool(*it, true);
    if (value != helix::json_util::as_bool(*it, false)) {
        return std::nullopt;
    }
    return value;
}

/// The entry named @p name in @p entries, or nullptr; const follows @p entries.
template <typename Entries> auto* entry_named(Entries& entries, const std::string& name) {
    const auto it = std::find_if(entries.begin(), entries.end(),
                                 [&name](const SensorEntry& e) { return e.klipper_name == name; });
    return it == entries.end() ? nullptr : &*it;
}

ProbeSensorConfig config_of(const SensorEntry& entry) {
    ProbeSensorConfig config(entry.klipper_name, entry.display_name, type_of(entry));
    config.role = role_of<ProbeSensorRole>(entry);
    config.enabled = entry.enabled;
    return config;
}

} // namespace

ProbeSensorManager::Options ProbeSensorManager::make_options() {
    Options o;
    o.name = "ProbeSensorManager";
    o.kinds = {hw::ObjectKind::Probe};
    o.count_subject = "probe_count";
    o.revision_subject = "probe_sensor_revision";
    o.config_key = "probe_sensors";
    // z_offset seeding and the Klicky check read config sections.
    o.rediscover_on_config = true;
    o.settings_section = "probe";
    o.row_toggle = RowToggle::None;
    for (const auto& r : kProbeSensorRoles) {
        if (r.value == ProbeSensorRole::NONE) {
            continue;
        }
        // Probes are assigned by the wizard; Settings shows the role as text.
        o.roles.push_back({static_cast<uint8_t>(r.value), r.id, r.display, /*exclusive=*/true,
                           /*offered=*/false});
    }
    for (const auto& t : kProbeSensorTypes) {
        o.types.push_back({static_cast<uint8_t>(t.value), t.id, t.display});
    }
    return o;
}

ProbeSensorManager& ProbeSensorManager::instance() {
    static ProbeSensorManager instance;
    return instance;
}

ProbeSensorManager::ProbeSensorManager() : SensorManager(make_options()) {}

// Discovery

void ProbeSensorManager::on_entries_changed() {
    prune_vanished_locked(readings_);
}

namespace {

/// Config-only probe sections folded into the probe object they describe.
struct FoldedSections {
    std::string probe;                 ///< the probe object that took them
    std::vector<std::string> sections; ///< load_cell_probe, dockable_probe, ...
};

// A config-only probe section (load_cell_probe, dockable_probe) describes the
// generic probe object its module registers. Beside a probe object it refines
// that probe's type and supplies its z_offset instead of adding a second
// sensor; with no probe object it is the sensor. A section set to
// register_as_probe: False registers no probe object, so it stays a sensor of
// its own and describes nothing else.
FoldedSections fold_config_sections(std::vector<SensorEntry>& entries, const PrinterDiscovery& hw) {
    const auto objects = hw.objects_of({hw::ObjectKind::Probe});
    const auto is_object = [&objects](const SensorEntry& e) {
        return std::find(objects.begin(), objects.end(), e.klipper_name) != objects.end();
    };
    const auto standalone = [&](const SensorEntry& e) {
        return !is_object(e) && registers_as_probe(e.klipper_name, hw) == false;
    };
    auto target = std::find_if(entries.begin(), entries.end(), [&](const SensorEntry& e) {
        return e.klipper_name == "probe" && is_object(e);
    });
    if (target == entries.end()) {
        target = std::find_if(entries.begin(), entries.end(), is_object);
    }
    FoldedSections folded;
    if (target == entries.end()) {
        return folded;
    }
    folded.probe = target->klipper_name;
    // A fallback section (Jacobean's prtouch) describes the generic probe only when
    // no other probe object is fitted; beside a Cartographer it describes nothing.
    const bool other_probe = std::any_of(entries.begin(), entries.end(), [&](const SensorEntry& e) {
        return is_object(e) && e.klipper_name != "probe";
    });
    for (const auto& entry : entries) {
        if (is_object(entry) || standalone(entry)) {
            continue;
        }
        folded.sections.push_back(entry.klipper_name);
        if (other_probe && hw::is_fallback_probe_section(entry.klipper_name)) {
            continue;
        }
        if (type_of(*target) == ProbeSensorType::STANDARD &&
            type_of(entry) != ProbeSensorType::STANDARD) {
            target->type = entry.type;
        }
    }
    entries.erase(
        std::remove_if(entries.begin(), entries.end(),
                       [&](const SensorEntry& e) { return !is_object(e) && !standalone(e); }),
        entries.end());
    return folded;
}

// The entry behind Klipper's generic probe object: that object itself when it
// is kept, else the one probe object it was dropped as an alias of. A probe
// whose section says register_as_probe: False is never it, and one that says
// True wins a tie. Empty when the printer has no probe object or it is ambiguous.
std::string probe_object_owner(const std::vector<SensorEntry>& entries,
                               const PrinterDiscovery& hw) {
    const auto objects = hw.objects_of({hw::ObjectKind::Probe});
    if (std::find(objects.begin(), objects.end(), "probe") == objects.end()) {
        return {};
    }
    std::vector<std::string> candidates;
    for (const auto& entry : entries) {
        if (entry.klipper_name == "probe") {
            return entry.klipper_name;
        }
        if (std::find(objects.begin(), objects.end(), entry.klipper_name) == objects.end()) {
            continue;
        }
        const auto registers = registers_as_probe(entry.klipper_name, hw);
        if (registers == true) {
            return entry.klipper_name;
        }
        if (registers != false) {
            candidates.push_back(entry.klipper_name);
        }
    }
    return candidates.size() == 1 ? candidates.front() : std::string();
}

// Eddy NG's nozzle alignment sensor is a probe_eddy_ng section too, but never
// registers Klipper's probe object.
bool is_nozzle_sensor(ProbeSensorType type, const std::string& name, const PrinterDiscovery& hw) {
    const nlohmann::json* section = hw.section(name);
    if (type != ProbeSensorType::EDDY_NG || section == nullptr || !section->is_object()) {
        return false;
    }
    const auto it = section->find("bigfoot");
    return it != section->end() && helix::json_util::as_bool(*it, false);
}

void drop_nozzle_sensors(std::vector<SensorEntry>& entries, const PrinterDiscovery& hw) {
    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                 [&hw](const SensorEntry& e) {
                                     return is_nozzle_sensor(type_of(e), e.klipper_name, hw);
                                 }),
                  entries.end());
}

void drop_alias_objects(std::vector<SensorEntry>& entries) {
    AliasRule rule;
    for (const auto& entry : entries) {
        rule.note(type_of(entry));
    }
    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                 [&rule](const SensorEntry& e) { return rule.alias(type_of(e)); }),
                  entries.end());
}

// Klicky probes register as a plain [probe]; their deploy/dock macros tell them apart.
void upgrade_klicky(std::vector<SensorEntry>& entries, const PrinterDiscovery& hw) {
    if (!has_klicky_macros(hw.printer_objects())) {
        return;
    }
    for (auto& entry : entries) {
        if (type_of(entry) == ProbeSensorType::STANDARD) {
            spdlog::debug("[ProbeSensorManager] Upgrading standard probe '{}' to KLICKY",
                          entry.display_name);
            entry.type = static_cast<uint8_t>(ProbeSensorType::KLICKY);
        }
    }
}

/// The configured z_offset of config section @p section_name.
std::optional<float> section_z_offset(const std::string& section_name, const PrinterDiscovery& hw) {
    const nlohmann::json* section = hw.section(section_name);
    if (section != nullptr && section->is_object()) {
        return configured_z_offset(*section);
    }
    return std::nullopt;
}

/// The configured z_offset of @p name, or of a section folded into it.
std::optional<float> seeded_z_offset(const std::string& name, const FoldedSections& folded,
                                     const PrinterDiscovery& hw) {
    if (const auto z_offset = section_z_offset(name, hw)) {
        return z_offset;
    }
    if (name == folded.probe) {
        for (const auto& section_name : folded.sections) {
            if (const auto z_offset = section_z_offset(section_name, hw)) {
                return z_offset;
            }
        }
    }
    return std::nullopt;
}

} // namespace

void ProbeSensorManager::on_discovered(const PrinterDiscovery& hw) {
    auto& entries = entries_locked();
    drop_nozzle_sensors(entries, hw);
    const FoldedSections folded = fold_config_sections(entries, hw);
    folded_probe_ = folded.probe;
    folded_z_offsets_.clear();
    for (const auto& section_name : folded.sections) {
        if (const auto z_offset = section_z_offset(section_name, hw)) {
            folded_z_offsets_[section_name] = *z_offset;
        }
    }
    drop_alias_objects(entries);
    upgrade_klicky(entries, hw);
    apply_type_override_locked();
    on_entries_changed();

    // Seed z_offset from the configfile for probes whose runtime status reports
    // null (flashforge_loadcell); the configfile always has the persisted value.
    for (const auto& entry : entries) {
        readings_[entry.klipper_name].sets_z_by_touch =
            touch_z::from_config(type_of(entry), entry.klipper_name, hw);
        if (const auto z_offset = seeded_z_offset(entry.klipper_name, folded, hw)) {
            ProbeSensorState& state = readings_[entry.klipper_name];
            state.z_offset = *z_offset;
            state.z_offset_known = true;
            spdlog::debug("[ProbeSensorManager] Seeded z_offset={:.3f}mm from config for {}",
                          *z_offset, entry.display_name);
        }
    }

    // A single probe is the Z probe; among several, the one behind Klipper's
    // probe object is. A saved role, applied by load_settings() afterwards,
    // overrides this.
    probe_object_owner_ = probe_object_owner(entries, hw);
    const bool held = std::any_of(entries.begin(), entries.end(),
                                  [](const SensorEntry& e) { return e.role == kZProbe; });
    SensorEntry* const owner = entry_named(entries, probe_object_owner_);
    SensorEntry* const pick = entries.size() == 1 ? &entries.front() : owner;
    if (pick != nullptr && !held) {
        pick->role = kZProbe;
        spdlog::info("[ProbeSensorManager] Auto-assigned Z_PROBE role to '{}'", pick->display_name);
    }
    spdlog::debug("[ProbeSensorManager] Discovered {} probe sensors", entries.size());
}

nlohmann::json ProbeSensorManager::extra_subscriptions(const PrinterDiscovery& hw) const {
    auto names = hw.objects_of({hw::ObjectKind::Probe});
    names.erase(std::remove_if(names.begin(), names.end(),
                               [&hw](const std::string& name) {
                                   return is_nozzle_sensor(
                                       static_cast<ProbeSensorType>(hw::classify_object(name).chip),
                                       name, hw);
                               }),
                names.end());
    std::vector<ProbeSensorType> types;
    types.reserve(names.size());
    AliasRule rule;
    for (const auto& name : names) {
        types.push_back(static_cast<ProbeSensorType>(hw::classify_object(name).chip));
        rule.note(types.back());
    }

    nlohmann::json objects = nlohmann::json::object();
    for (size_t i = 0; i < names.size(); ++i) {
        if (rule.alias(types[i])) {
            continue;
        }
        nlohmann::json fields = nlohmann::json::array();
        const size_t first = publishes_last_query(types[i]) ? 0 : 1;
        for (size_t f = first; f < std::size(kProbeStatusFields); ++f) {
            fields.push_back(nlohmann::json(kProbeStatusFields[f]));
        }
        objects[status_object(types[i], names[i])] = std::move(fields);
        if (const auto touch = touch_z::status_field(types[i], names[i])) {
            auto& touch_fields = objects[touch->object];
            if (!touch_fields.is_array()) {
                touch_fields = nlohmann::json::array();
            }
            touch_fields.push_back(touch->field);
        }
    }
    return objects;
}

// Status and subjects

bool ProbeSensorManager::parse_status(const nlohmann::json& status) {
    bool changed = false;
    for (const auto& entry : entries_locked()) {
        if (const auto touch = touch_z::from_status(type_of(entry), entry.klipper_name, status)) {
            bool& sets = readings_[entry.klipper_name].sets_z_by_touch;
            if (sets != *touch) {
                sets = *touch;
                changed = true;
                spdlog::debug("[ProbeSensorManager] Sensor {} sets Z by touch: {}",
                              entry.display_name, sets);
            }
        }
        const std::string key = status_object(type_of(entry), entry.klipper_name);
        auto* sensor = helix::json_util::find_object(status, key);
        if (sensor == nullptr) {
            continue;
        }
        ProbeSensorState& state = readings_[entry.klipper_name];
        const ProbeSensorState before = state;

        // A null or absent field keeps the previous value. Klipper answers a
        // requested key its module lacks with null, so the configfile-seeded
        // z_offset survives on mainline, where no probe module publishes it.
        // The Creality K1/K2 and QIDI forks do, and K1's Z_OFFSET_APPLY_PROBE
        // changes it live.
        // A probe built from several folded sections (one inductance_coil per
        // U1 head) names the one in use; its configured offset applies until
        // the module publishes a live one.
        const auto active = sensor->find("name");
        if (entry.klipper_name == folded_probe_ && active != sensor->end() && active->is_string()) {
            const auto configured = folded_z_offsets_.find(active->get<std::string>());
            if (configured != folded_z_offsets_.end()) {
                state.z_offset = configured->second;
                state.z_offset_known = true;
            }
        }
        if (const auto offset = helix::json_util::read_field<float>(*sensor, "z_offset")) {
            state.z_offset = *offset;
            state.z_offset_known = true;
        }
        // Where last_z_result is gone, last_probe_position's Z is the same result
        // with the probe's z_offset already taken off. Beacon's is XY only.
        if (const auto z = helix::json_util::read_field<float>(*sensor, "last_z_result")) {
            state.last_z_result = *z;
        } else if (const auto* pos = helix::json_util::find_array(*sensor, "last_probe_position");
                   pos != nullptr && pos->size() >= 3 && (*pos)[2].is_number()) {
            state.last_z_result = (*pos)[2].get<float>() + state.z_offset;
        }
        // Klipper publishes a bool, Cartographer an int.
        const auto query = sensor->find("last_query");
        if (query != sensor->end() && (query->is_boolean() || query->is_number())) {
            state.triggered = query->is_boolean() ? query->get<bool>() : query->get<int>() != 0;
        }

        if (state.last_z_result != before.last_z_result || state.triggered != before.triggered ||
            state.z_offset != before.z_offset || state.z_offset_known != before.z_offset_known) {
            changed = true;
            spdlog::debug("[ProbeSensorManager] Sensor {} updated: last_z_result={:.3f}mm, "
                          "last_query={}, z_offset={:.3f}mm",
                          entry.display_name, state.last_z_result, state.triggered, state.z_offset);
        }
    }
    return changed;
}

const ProbeSensorState* ProbeSensorManager::z_probe_reading_locked() const {
    static const ProbeSensorState kNoReading;
    const SensorEntry* entry = active_entry_locked();
    if (entry == nullptr || !entry->enabled || !entry->available) {
        return nullptr;
    }
    const auto reading = readings_.find(entry->klipper_name);
    return reading != readings_.end() ? &reading->second : &kNoReading;
}

void ProbeSensorManager::register_subjects(SubjectManager& subjects) {
    // -1 = no sensor assigned
    UI_MANAGED_SUBJECT_INT(z_offset_, -1, "probe_z_offset", subjects);
}

void ProbeSensorManager::refresh_subjects() {
    int z_offset = -1;
    {
        std::lock_guard<std::recursive_mutex> lock(mutex());
        if (const auto* reading = z_probe_reading_locked()) {
            z_offset = static_cast<int>(std::lround(reading->z_offset * 1000.0f));
        }
    }
    lv_subject_set_int(&z_offset_, z_offset);
    spdlog::trace("[ProbeSensorManager] z_offset={}", z_offset);
}

// Reads and edits

std::vector<ProbeSensorConfig> ProbeSensorManager::get_sensors() const {
    std::vector<ProbeSensorConfig> out;
    for (const auto& entry : entries()) {
        out.push_back(config_of(entry));
    }
    return out;
}

const SensorEntry* ProbeSensorManager::active_entry_locked() const {
    const auto& all = entries_locked();
    for (const auto& entry : all) {
        if (entry.role == kZProbe && entry.enabled) {
            return &entry;
        }
    }
    // A none the user chose keeps a probe from being picked by default; a stored
    // none the user never set does not.
    const SensorEntry* owner = entry_named(all, probe_object_owner_);
    if (owner != nullptr && !owner->role_user_set) {
        return owner;
    }
    if (all.size() == 1 && !all.front().role_user_set) {
        return &all.front();
    }
    return nullptr;
}

std::optional<ProbeSensorConfig> ProbeSensorManager::active_probe() const {
    std::lock_guard<std::recursive_mutex> lock(mutex());
    const SensorEntry* entry = active_entry_locked();
    return entry != nullptr ? std::optional<ProbeSensorConfig>(config_of(*entry)) : std::nullopt;
}

float ProbeSensorManager::get_z_offset() const {
    std::lock_guard<std::recursive_mutex> lock(mutex());
    const auto* reading = z_probe_reading_locked();
    return reading ? reading->z_offset : 0.0f;
}

bool ProbeSensorManager::nozzle_may_touch_bed(const PrinterDiscovery& hw) const {
    const auto probe = active_probe();
    if (!probe || probe->type == ProbeSensorType::EDDY_NG) {
        return true;
    }
    const auto& offset = hw.probe_xy_offset();
    const bool may_be_the_nozzle =
        probe->type == ProbeSensorType::STANDARD && (!offset || (offset->x == 0 && offset->y == 0));
    return may_be_the_nozzle || probe_contacts_nozzle(probe->type) || z_probe_sets_z_by_touch() ||
           touch_z::firmware_touch_sets_z(hw);
}

bool ProbeSensorManager::z_probe_sets_z_by_touch() const {
    std::lock_guard<std::recursive_mutex> lock(mutex());
    const auto* reading = z_probe_reading_locked();
    return reading != nullptr && reading->sets_z_by_touch;
}

bool ProbeSensorManager::has_z_offset() const {
    std::lock_guard<std::recursive_mutex> lock(mutex());
    const auto* reading = z_probe_reading_locked();
    return reading != nullptr && reading->z_offset_known;
}

lv_subject_t* ProbeSensorManager::get_probe_z_offset_subject() {
    return &z_offset_;
}

bool ProbeSensorManager::apply_type_override_locked() {
    if (type_override_ == ProbeSensorType::STANDARD) {
        return false;
    }
    for (auto& entry : entries_locked()) {
        if (type_of(entry) == ProbeSensorType::STANDARD) {
            spdlog::info("[ProbeSensorManager] Overriding probe type from STANDARD to {} "
                         "(printer database)",
                         probe_type_to_string(type_override_));
            entry.type = static_cast<uint8_t>(type_override_);
            return true;
        }
    }
    return false;
}

void ProbeSensorManager::set_probe_type_override(ProbeSensorType type) {
    bool changed = false;
    {
        std::lock_guard<std::recursive_mutex> lock(mutex());
        type_override_ = type;
        changed = apply_type_override_locked();
    }
    if (changed) {
        publish();
    } else {
        spdlog::debug("[ProbeSensorManager] No STANDARD probe to override (may already be typed)");
    }
}

} // namespace helix::sensors
