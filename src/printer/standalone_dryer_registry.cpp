// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/error_reporting.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "dryer_summary.h"
#include "helix_psram_attr.h"
#include "standalone_dryer.h"
#include "standalone_dryer_providers.h"
#include "state/subject_macros.h"
#include "utf8_validation.h"
#include "widget_subjects.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

#include "hv/json.hpp"

namespace helix::standalone_dryer {
namespace {

HELIX_PSRAM_BSS helix::Subject s_version_subject{};
helix::WidgetSubjects s_subjects{"StandaloneDryerSubjects"};

/// A version bump is queued and waiting to run.
bool s_notify_pending = false;

constexpr float kNan = std::numeric_limits<float>::quiet_NaN();

void cancel_notify() {
    s_notify_pending = false;
}

void bump_version() {
    s_notify_pending = false;
    if (s_version_subject.is_live()) {
        lv_subject_set_int(&s_version_subject, lv_subject_get_int(&s_version_subject) + 1);
    }
}

bool valid_id(const std::string& id) {
    if (id.empty() || id.size() > kMaxIdBytes) {
        return false;
    }
    return std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

/// 1..max bytes of well-formed UTF-8 with no control characters.
bool valid_text(const std::string& s, size_t max_bytes, bool allow_empty = false) {
    if ((s.empty() && !allow_empty) || s.size() > max_bytes || !text_io::is_valid_utf8(s)) {
        return false;
    }
    return std::none_of(s.begin(), s.end(), [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return u < 0x20 || u == 0x7f;
    });
}

bool finite_in(float v, float lo, float hi) {
    return std::isfinite(v) && v >= lo && v <= hi;
}

std::string validate_presets(const std::vector<DryingPreset>& presets) {
    if (presets.size() > kMaxPresetsPerDryer) {
        return "too many presets";
    }
    for (const auto& p : presets) {
        if (!valid_text(p.name, kMaxLabelBytes)) {
            return "invalid preset name";
        }
        if (!finite_in(p.temp_c, 0.0f, kHostMaxTempC)) {
            return "preset temperature out of range";
        }
        if (p.duration_min < 1 || p.duration_min > kHostMaxMinutes) {
            return "preset duration out of range";
        }
    }
    return {};
}

} // namespace

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------

std::string validate_spec(const DryerSpec& spec) {
    if (!valid_id(spec.id)) {
        return "dryer id must be 1-48 characters of a-z, 0-9, _ or -";
    }
    if (!valid_text(spec.name, kMaxLabelBytes)) {
        return "dryer name must be 1-48 bytes of text";
    }
    if (!valid_text(spec.source_note, kMaxHintBytes, /*allow_empty=*/true)) {
        return "source note is not valid text";
    }
    const Limits& l = spec.limits;
    if (!finite_in(l.min_temp_c, 0.0f, kHostMaxTempC) ||
        !finite_in(l.max_temp_c, 0.0f, kHostMaxTempC) || l.max_temp_c <= 0.0f) {
        return "temperature limits must lie within 0 and 120 C";
    }
    if (l.min_temp_c > l.max_temp_c) {
        return "min_temp is above max_temp";
    }
    if (l.min_minutes < 1 || l.max_minutes < 1 || l.min_minutes > kHostMaxMinutes ||
        l.max_minutes > kHostMaxMinutes) {
        return "minute limits must lie within 1 and 2880";
    }
    if (l.min_minutes > l.max_minutes) {
        return "min_minutes is above max_minutes";
    }
    if (spec.zones.empty() || spec.zones.size() > kMaxZonesPerDryer) {
        return "a dryer needs 1 to 4 zones";
    }
    std::set<std::string> seen;
    for (const auto& z : spec.zones) {
        if (!valid_id(z.id)) {
            return "zone id must be 1-48 characters of a-z, 0-9, _ or -";
        }
        if (!valid_text(z.label, kMaxLabelBytes)) {
            return "zone label must be 1-48 bytes of text";
        }
        if (!seen.insert(z.id).second) {
            return "duplicate zone id '" + z.id + "'";
        }
    }
    if (std::string why = validate_presets(spec.presets); !why.empty()) {
        return why;
    }
    if (spec.keep_dry_off_stops_cycle && !spec.supports_keep_dry) {
        return "keep_dry_off_stops_cycle needs keep-dry support";
    }
    return {};
}

std::string validate_reading(const DryerSpec& spec, const DryerReading& reading) {
    if (reading.setup_hint && !valid_text(*reading.setup_hint, kMaxHintBytes, true)) {
        return "hint must be at most 160 bytes of text";
    }
    // A narrowing below the declared minimum is dropped at merge, not refused, so one bad
    // limit never costs the rest of the reading.
    if (reading.max_temp_c && !finite_in(*reading.max_temp_c, 0.0f, kHostMaxTempC)) {
        return "max_temp is out of range";
    }
    if (reading.max_minutes &&
        (*reading.max_minutes < 0 || *reading.max_minutes > kHostMaxMinutes)) {
        return "max_minutes is out of range";
    }
    if (reading.dryer_faults && reading.dryer_faults->size() > kMaxFaultsPerZone) {
        return "too many faults";
    }
    if (reading.presets) {
        if (std::string why = validate_presets(*reading.presets); !why.empty()) {
            return why;
        }
    }
    std::set<std::string> seen;
    for (const auto& entry : reading.zones) {
        const std::string& zone_id = entry.first;
        const ZoneReading& z = entry.second;
        const bool known = std::any_of(spec.zones.begin(), spec.zones.end(),
                                       [&](const ZoneSpec& s) { return s.id == zone_id; });
        if (!known) {
            return "unknown zone '" + zone_id + "'";
        }
        if (!seen.insert(zone_id).second) {
            return "zone '" + zone_id + "' appears twice";
        }
        // NaN is the way to clear a reading; infinity is never valid.
        const auto ok_or_clear = [](const std::optional<float>& v, float lo, float hi) {
            return !v || std::isnan(*v) || finite_in(*v, lo, hi);
        };
        if (!ok_or_clear(z.temperature_c, -40.0f, 150.0f)) {
            return "temperature must be -40 to 150";
        }
        if (!ok_or_clear(z.humidity_pct, 0.0f, 100.0f)) {
            return "humidity must be 0 to 100";
        }
        if (!ok_or_clear(z.target_temp_c, spec.limits.min_temp_c, spec.limits.max_temp_c)) {
            return "target is outside the dryer's limits";
        }
        if (z.remaining_min && (*z.remaining_min < -1 || *z.remaining_min > kHostMaxMinutes)) {
            return "remaining is out of range";
        }
        if (z.duration_min && (*z.duration_min < -1 || *z.duration_min > kHostMaxMinutes)) {
            return "duration is out of range";
        }
        if (z.faults && z.faults->size() > kMaxFaultsPerZone) {
            return "too many faults";
        }
    }
    return {};
}

std::string plugin_owner(const std::string& plugin_id) {
    return "plugin:" + plugin_id;
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

struct StandaloneDryerRegistry::Zone {
    ZoneSpec spec;
    int handle = 0;
    float temperature_c = kNan;
    float humidity_pct = kNan;
    float target_temp_c = kNan;
    int remaining_min = -1;
    int duration_min = -1; ///< as the dryer reported it; -1 not reported
    bool active = false;
    DryingPhase phase = DryingPhase::Unknown;
    bool keep_dry = false;
    std::vector<HeaterFault> faults;
    bool reported = false; ///< a reading has touched this zone
    ChamberCycle cycle;
    float sent_target_c = 0.0f; ///< from a start sent through the registry
    int sent_duration_min = 0;
};

struct StandaloneDryerRegistry::Dryer {
    std::string owner;
    DryerSpec spec;
    DryerControl control;
    bool offline = false;
    std::string hint;
    std::optional<float> reported_max_temp_c;
    std::optional<int> reported_max_minutes;
    std::optional<std::vector<DryingPreset>> reported_presets;
    std::vector<HeaterFault> dryer_faults;
    std::vector<Zone> zones;

    [[nodiscard]] float max_temp_c() const {
        return reported_max_temp_c ? std::min(*reported_max_temp_c, spec.limits.max_temp_c)
                                   : spec.limits.max_temp_c;
    }
    [[nodiscard]] int max_minutes() const {
        return reported_max_minutes ? std::min(*reported_max_minutes, spec.limits.max_minutes)
                                    : spec.limits.max_minutes;
    }
};

StandaloneDryerRegistry::StandaloneDryerRegistry() = default;
StandaloneDryerRegistry::~StandaloneDryerRegistry() = default;

StandaloneDryerRegistry& StandaloneDryerRegistry::instance() {
    static StandaloneDryerRegistry registry;
    return registry;
}

namespace {

/// The registry's gcode sender, read at send time so a native row never holds a stale one.
StandaloneDryerRegistry::GcodeSender s_gcode_sender;

} // namespace

void StandaloneDryerRegistry::set_gcode_sender(GcodeSender send) {
    s_gcode_sender = std::move(send);
}

void StandaloneDryerRegistry::init_subjects() {
    s_subjects.ensure_init(
        [] {
            UI_MANAGED_SUBJECT_INT(s_version_subject, 0, "standalone_dryer_version", s_subjects);
        },
        [] { cancel_notify(); });
}

void StandaloneDryerRegistry::deinit_subjects() {
    cancel_notify();
}

lv_subject_t* StandaloneDryerRegistry::version_subject() {
    return s_version_subject.is_live() ? &s_version_subject : nullptr;
}

SubjectLifetime StandaloneDryerRegistry::subjects_lifetime() const {
    return s_subjects.get_subjects_lifetime();
}

namespace {

/// Marks a change surfaces show: one queued bump per update-queue drain, however many
/// changes land before it runs.
void notify_changed() {
    if (!s_version_subject.is_live() || s_notify_pending) {
        return;
    }
    s_notify_pending = true;
    ui::queue_update("standalone_dryer_version", [] { bump_version(); });
}

} // namespace

bool StandaloneDryerRegistry::empty() const {
    return dryers_.empty();
}

namespace {

StandaloneDryerRegistry::TokensSink s_tokens_sink;

} // namespace

void StandaloneDryerRegistry::set_native_tokens_sink(TokensSink sink) {
    s_tokens_sink = std::move(sink);
}

std::vector<std::string> StandaloneDryerRegistry::native_command_tokens() const {
    std::vector<std::string> out;
    for (const auto& d : dryers_) {
        if (d.owner == kNativeOwner) {
            const auto tokens = command_tokens(d.spec.id);
            out.insert(out.end(), tokens.begin(), tokens.end());
        }
    }
    return out;
}

namespace {

/// What changed in @p z when @p r was merged, and the cycle bookkeeping that follows.
bool merge_zone(StandaloneDryerRegistry::Zone& z, const ZoneReading& r) {
    bool changed = !z.reported;
    z.reported = true;
    const auto set_float = [&changed](float& field, const std::optional<float>& v) {
        if (!v) {
            return;
        }
        const float next = std::isnan(*v) ? kNan : *v;
        const bool same = (std::isnan(next) && std::isnan(field)) || next == field;
        if (!same) {
            field = next;
            changed = true;
        }
    };
    const auto set_int = [&changed](int& field, const std::optional<int>& v) {
        if (v && *v != field) {
            field = *v;
            changed = true;
        }
    };
    set_float(z.temperature_c, r.temperature_c);
    set_float(z.humidity_pct, r.humidity_pct);
    set_float(z.target_temp_c, r.target_temp_c);
    set_int(z.remaining_min, r.remaining_min);
    set_int(z.duration_min, r.duration_min);
    if (r.phase && *r.phase != z.phase) {
        z.phase = *r.phase;
        changed = true;
    }
    if (r.keep_dry && *r.keep_dry != z.keep_dry) {
        z.keep_dry = *r.keep_dry;
        changed = true;
    }
    if (r.faults && *r.faults != z.faults) {
        z.faults = *r.faults;
        changed = true;
    }
    if (r.active && *r.active != z.active) {
        if (!*r.active) {
            z.sent_target_c = 0.0f;
            z.sent_duration_min = 0;
        }
        z.active = *r.active;
        changed = true;
    }
    if (!z.active) {
        z.phase = DryingPhase::Unknown;
    }
    const ChamberCycle before = z.cycle;
    z.cycle = next_chamber_cycle(z.cycle, true, z.active, z.remaining_min);
    if (z.cycle.total_min != before.total_min) {
        changed = true;
    }
    return changed;
}

} // namespace

std::string StandaloneDryerRegistry::add_dryer(const std::string& owner, DryerSpec spec,
                                               DryerControl control) {
    if (owner.empty()) {
        return "owner is empty";
    }
    if (std::string why = validate_spec(spec); !why.empty()) {
        return why;
    }
    if (!control.start || !control.stop) {
        return "start and stop are required";
    }
    if (spec.supports_keep_dry != static_cast<bool>(control.set_keep_dry)) {
        return spec.supports_keep_dry ? "set_keep_dry is required with keep_dry"
                                      : "set_keep_dry needs keep_dry in the spec";
    }
    size_t owned = 0;
    for (const auto& d : dryers_) {
        if (d.owner == owner && d.spec.id != spec.id) {
            ++owned;
        }
    }
    if (owned >= kMaxDryersPerOwner) {
        return "at most 4 dryers per owner";
    }

    Dryer dryer;
    dryer.owner = owner;
    for (const auto& z : spec.zones) {
        Zone zone;
        zone.spec = z;
        zone.handle = next_handle_++;
        dryer.zones.push_back(std::move(zone));
    }
    dryer.spec = std::move(spec);
    dryer.control = std::move(control);

    const auto it = std::find_if(dryers_.begin(), dryers_.end(), [&](const Dryer& d) {
        return d.owner == owner && d.spec.id == dryer.spec.id;
    });
    if (it != dryers_.end()) {
        *it = std::move(dryer);
    } else {
        dryers_.push_back(std::move(dryer));
    }
    notify_changed();
    return {};
}

std::string StandaloneDryerRegistry::update_dryer(const std::string& owner,
                                                  const std::string& dryer_id,
                                                  const DryerReading& reading) {
    const auto it = std::find_if(dryers_.begin(), dryers_.end(), [&](const Dryer& d) {
        return d.owner == owner && d.spec.id == dryer_id;
    });
    if (it == dryers_.end()) {
        return "no such dryer";
    }
    if (std::string why = validate_reading(it->spec, reading); !why.empty()) {
        return why;
    }
    Dryer& d = *it;
    bool changed = false;
    if (reading.offline && *reading.offline != d.offline) {
        d.offline = *reading.offline;
        changed = true;
    }
    if (reading.setup_hint && *reading.setup_hint != d.hint) {
        d.hint = *reading.setup_hint;
        changed = true;
    }
    if (reading.max_temp_c && *reading.max_temp_c < d.spec.limits.min_temp_c) {
        spdlog::debug("[StandaloneDryer] '{}': max_temp {} is below the declared minimum; ignored",
                      d.spec.id, *reading.max_temp_c);
    } else if (reading.max_temp_c && d.reported_max_temp_c != reading.max_temp_c) {
        d.reported_max_temp_c = reading.max_temp_c;
        changed = true;
    }
    if (reading.max_minutes && *reading.max_minutes < d.spec.limits.min_minutes) {
        spdlog::debug(
            "[StandaloneDryer] '{}': max_minutes {} is below the declared minimum; ignored",
            d.spec.id, *reading.max_minutes);
    } else if (reading.max_minutes && d.reported_max_minutes != reading.max_minutes) {
        d.reported_max_minutes = reading.max_minutes;
        changed = true;
    }
    if (reading.presets) {
        d.reported_presets = reading.presets->empty() ? std::nullopt : reading.presets;
        changed = true;
    }
    if (reading.dryer_faults && *reading.dryer_faults != d.dryer_faults) {
        d.dryer_faults = *reading.dryer_faults;
        changed = true;
    }
    for (const auto& entry : reading.zones) {
        for (auto& z : d.zones) {
            if (z.spec.id == entry.first) {
                changed = merge_zone(z, entry.second) || changed;
            }
        }
    }
    if (changed) {
        notify_changed();
    }
    return {};
}

namespace {

bool any_active(const std::vector<StandaloneDryerRegistry::Zone>& zones) {
    return std::any_of(zones.begin(), zones.end(),
                       [](const StandaloneDryerRegistry::Zone& z) { return z.active; });
}

} // namespace

namespace {

struct RemovedDryer {
    std::string owner;
    std::string id;
    std::string name;
};

/// Active dryers removed since the last toast pass.
std::vector<RemovedDryer> s_removed_active;
bool s_removal_toast_queued = false;

} // namespace

void StandaloneDryerRegistry::note_removed_active(const std::string& owner,
                                                  const std::string& dryer_id,
                                                  const std::string& name) {
    s_removed_active.push_back({owner, dryer_id, name});
    if (s_removal_toast_queued) {
        return;
    }
    s_removal_toast_queued = true;
    // One pass after the caller is done: a plugin reload removes its dryers and registers
    // them again in the same stack, and only a dryer that did not come back is news.
    ui::queue_update("standalone_dryer_removed", [] {
        s_removal_toast_queued = false;
        auto removed = std::move(s_removed_active);
        s_removed_active.clear();
        const auto& registry = StandaloneDryerRegistry::instance();
        for (const auto& r : removed) {
            const bool back =
                std::any_of(registry.dryers_.begin(), registry.dryers_.end(), [&r](const Dryer& d) {
                    return d.owner == r.owner && d.spec.id == r.id;
                });
            if (!back && s_subjects.initialized()) {
                NOTIFY_WARNING(lv_tr("{} is no longer connected. A cycle already running "
                                     "continues on the dryer."),
                               r.name);
            }
        }
    });
}

void StandaloneDryerRegistry::remove_dryer(const std::string& owner, const std::string& dryer_id) {
    const auto it = std::find_if(dryers_.begin(), dryers_.end(), [&](const Dryer& d) {
        return d.owner == owner && d.spec.id == dryer_id;
    });
    if (it == dryers_.end()) {
        return;
    }
    const bool was_active = any_active(it->zones);
    const std::string name = it->spec.name;
    // The closures go with the entry; a callback running now holds its own copy.
    dryers_.erase(it);
    notify_changed();
    if (was_active) {
        note_removed_active(owner, dryer_id, name);
    }
}

void StandaloneDryerRegistry::remove_owner(const std::string& owner) {
    std::vector<RemovedDryer> running;
    for (auto it = dryers_.begin(); it != dryers_.end();) {
        if (it->owner == owner) {
            if (any_active(it->zones)) {
                running.push_back({owner, it->spec.id, it->spec.name});
            }
            it = dryers_.erase(it);
        } else {
            ++it;
        }
    }
    notify_changed();
    for (const auto& r : running) {
        note_removed_active(r.owner, r.id, r.name);
    }
}

bool StandaloneDryerRegistry::handled_natively(std::string_view klipper_object) const {
    return handles_object(klipper_object);
}

void StandaloneDryerRegistry::on_discovery(const PrinterDiscovery& hw) {
    dryers_.erase(std::remove_if(dryers_.begin(), dryers_.end(),
                                 [](const Dryer& d) { return d.owner == kNativeOwner; }),
                  dryers_.end());
    for (auto& spec : native_dryers(hw)) {
        const std::string id = spec.id;
        std::string why = add_dryer(kNativeOwner, std::move(spec),
                                    native_control(id, [](const std::string& script) {
                                        return s_gcode_sender && s_gcode_sender(script);
                                    }));
        if (!why.empty()) {
            spdlog::error("[StandaloneDryer] Native dryer '{}' refused: {}", id, why);
        } else {
            spdlog::info("[StandaloneDryer] Native dryer '{}' registered", id);
        }
    }
    if (s_tokens_sink) {
        s_tokens_sink(native_command_tokens());
    }
    notify_changed();
}

void StandaloneDryerRegistry::update_from_status(const nlohmann::json& status) {
    if (!status.is_object()) {
        return;
    }
    // Index loop: a merge never adds or removes an entry, but stay safe against that.
    for (size_t i = 0; i < dryers_.size(); ++i) {
        if (dryers_[i].owner != kNativeOwner) {
            continue;
        }
        const std::string id = dryers_[i].spec.id;
        const std::optional<DryerReading> reading = read_status(id, status);
        if (!reading) {
            continue;
        }
        const std::string why = update_dryer(kNativeOwner, id, *reading);
        if (!why.empty()) {
            spdlog::debug("[StandaloneDryer] Reading for '{}' refused: {}", id, why);
        }
    }
}

void StandaloneDryerRegistry::reset_printer_scope() {
    // The sender holds the old printer's api, which dies with the session.
    s_gcode_sender = nullptr;
    const size_t before = dryers_.size();
    dryers_.erase(std::remove_if(dryers_.begin(), dryers_.end(),
                                 [](const Dryer& d) { return d.owner == kNativeOwner; }),
                  dryers_.end());
    if (dryers_.size() != before) {
        if (s_tokens_sink) {
            s_tokens_sink(native_command_tokens());
        }
        notify_changed();
    }
}

// ---------------------------------------------------------------------------
// Reading side
// ---------------------------------------------------------------------------

namespace {

const char* const kSourcePrefix = "sd/";

DryerInfo build_info(const StandaloneDryerRegistry::Dryer& d,
                     const StandaloneDryerRegistry::Zone& z) {
    DryerInfo info;
    info.supported = true;
    info.allows_during_print = true;
    info.active = z.active;
    info.current_temp_c = std::isnan(z.temperature_c) ? 0.0f : z.temperature_c;
    if (z.active) {
        float target = std::isnan(z.target_temp_c) ? 0.0f : z.target_temp_c;
        if (!(target > 0.0f)) {
            target = z.sent_target_c;
        }
        info.target_temp_c = target;
        int duration = z.duration_min > 0 ? z.duration_min : z.sent_duration_min;
        if (duration <= 0 && z.cycle.counted) {
            duration = z.cycle.total_min;
        }
        info.duration_min = std::max(duration, 0);
        info.remaining_min = std::max(z.remaining_min, 0);
        info.phase = z.phase;
    }
    info.min_temp_c = d.spec.limits.min_temp_c;
    info.max_temp_c = d.max_temp_c();
    info.max_duration_min = d.max_minutes();
    info.min_duration_min = d.spec.limits.min_minutes;
    info.duration_step_min = 1;
    info.supports_fan_control = false;
    info.supports_keep_dry = d.spec.supports_keep_dry;
    info.keep_dry = z.keep_dry;
    info.keep_dry_off_stops_cycle = d.spec.keep_dry_off_stops_cycle;
    info.offline = d.offline;
    info.faults = z.faults;
    for (const HeaterFault f : d.dryer_faults) {
        if (std::find(info.faults.begin(), info.faults.end(), f) == info.faults.end()) {
            info.faults.push_back(f);
        }
    }
    return info;
}

} // namespace

std::vector<printer::EnvironmentZone> StandaloneDryerRegistry::environment_zones(int unit) const {
    std::vector<printer::EnvironmentZone> out;
    // Native dryers first, then plugin dryers in registration order.
    for (const bool native : {true, false}) {
        for (const auto& d : dryers_) {
            if ((d.owner == kNativeOwner) != native) {
                continue;
            }
            if (unit >= 0) {
                const bool owns = std::any_of(
                    d.zones.begin(), d.zones.end(),
                    [unit](const StandaloneDryerRegistry::Zone& z) { return z.handle == unit; });
                if (!owns) {
                    continue;
                }
            }
            for (const auto& z : d.zones) {
                printer::EnvironmentZone ez;
                ez.id = std::string(kSourcePrefix) + d.owner + "/" + d.spec.id + "/" + z.spec.id;
                ez.label = z.spec.label;
                ez.unit_index = z.handle;
                ez.env.temperature_c = std::isnan(z.temperature_c) ? 0.0f : z.temperature_c;
                ez.env.humidity_pct = std::isnan(z.humidity_pct) ? 0.0f : z.humidity_pct;
                ez.env.has_humidity = !std::isnan(z.humidity_pct);
                ez.dryer = build_info(d, z);
                ez.state =
                    z.active ? printer::ZoneDryingState::Active : printer::ZoneDryingState::Idle;
                ez.host = printer::ZoneHostKind::Standalone;
                ez.device_id = d.owner + "/" + d.spec.id;
                ez.device_label = d.spec.name;
                ez.source_note = d.spec.source_note;
                ez.setup_hint = d.hint;
                out.push_back(std::move(ez));
            }
        }
    }
    return out;
}

namespace {

/// The dryer and zone holding @p handle, or nulls.
struct Found {
    const StandaloneDryerRegistry::Dryer* dryer = nullptr;
    const StandaloneDryerRegistry::Zone* zone = nullptr;
};

template <typename Dryers> Found find_handle(const Dryers& dryers, int handle) {
    for (const auto& d : dryers) {
        for (const auto& z : d.zones) {
            if (z.handle == handle) {
                return {&d, &z};
            }
        }
    }
    return {};
}

} // namespace

DryerInfo StandaloneDryerRegistry::dryer_info(int unit) const {
    return get_dryer_info(unit);
}

DryerInfo StandaloneDryerRegistry::get_dryer_info(int unit) const {
    const Found f = find_handle(dryers_, unit);
    return f.dryer ? build_info(*f.dryer, *f.zone) : DryerInfo{};
}

std::vector<DryingPreset> StandaloneDryerRegistry::drying_presets(int unit) const {
    const Found f = find_handle(dryers_, unit);
    if (f.dryer) {
        if (f.dryer->reported_presets && !f.dryer->reported_presets->empty()) {
            return *f.dryer->reported_presets;
        }
        if (!f.dryer->spec.presets.empty()) {
            return f.dryer->spec.presets;
        }
    }
    return get_default_drying_presets();
}

// ---------------------------------------------------------------------------
// Command side
// ---------------------------------------------------------------------------

AmsError StandaloneDryerRegistry::start_drying(float temp_c, int duration_min, int /*fan_pct*/,
                                               int unit) {
    const Found f = find_handle(dryers_, unit);
    if (!f.dryer) {
        return AmsErrorHelper::not_connected("dryer is gone");
    }
    const DryerInfo info = build_info(*f.dryer, *f.zone);
    if (info.offline) {
        return AmsErrorHelper::unit_offline("dryer '" + f.dryer->spec.id + "' is offline");
    }
    if (info.start_blocked()) {
        return AmsErrorHelper::invalid_parameter("dryer reports a fault that blocks heating");
    }
    // The dryer is sent whole degrees, so the whole value is what is checked.
    if (!std::isfinite(temp_c) || std::fabs(temp_c) > 1000.0f) {
        return AmsErrorHelper::invalid_parameter("temperature is not a usable number");
    }
    const int temp = static_cast<int>(std::lround(temp_c));
    if (static_cast<float>(temp) < info.min_temp_c || static_cast<float>(temp) > info.max_temp_c) {
        return AmsErrorHelper::invalid_parameter("temperature is outside the dryer's range");
    }
    if (duration_min < info.min_duration_min || duration_min > info.max_duration_min) {
        return AmsErrorHelper::invalid_parameter("duration is outside the dryer's range");
    }
    // Copy out: the callback may remove its own dryer or register another.
    const auto start = f.dryer->control.start;
    const std::string zone_id = f.zone->spec.id;
    if (!start) {
        return AmsErrorHelper::not_supported("Drying");
    }
    AmsError result = start(zone_id, temp, duration_min);
    if (result.success()) {
        for (auto& d : dryers_) {
            for (auto& z : d.zones) {
                if (z.handle == unit) {
                    z.sent_target_c = static_cast<float>(temp);
                    z.sent_duration_min = duration_min;
                    notify_changed();
                    return result;
                }
            }
        }
    }
    return result;
}

AmsError StandaloneDryerRegistry::stop_drying(int unit) {
    const Found f = find_handle(dryers_, unit);
    if (!f.dryer) {
        return AmsErrorHelper::not_connected("dryer is gone");
    }
    // Stop always goes to the owner, offline or not: a cycle the dryer still runs must
    // be stoppable, and the owner answers or does not.
    const auto stop = f.dryer->control.stop;
    const std::string zone_id = f.zone->spec.id;
    if (!stop) {
        return AmsErrorHelper::not_supported("Drying");
    }
    return stop(zone_id);
}

AmsError StandaloneDryerRegistry::set_keep_dry(int unit, bool on) {
    const Found f = find_handle(dryers_, unit);
    if (!f.dryer) {
        return AmsErrorHelper::not_connected("dryer is gone");
    }
    if (!f.dryer->spec.supports_keep_dry || !f.dryer->control.set_keep_dry) {
        return AmsErrorHelper::not_supported("Keep dry");
    }
    // Turning it on starts heating by itself, so it is refused where a start would be;
    // turning it off follows stop's rule and goes to the owner whatever the dryer's state.
    if (on && f.dryer->offline) {
        return AmsErrorHelper::unit_offline("dryer '" + f.dryer->spec.id + "' is offline");
    }
    if (on && build_info(*f.dryer, *f.zone).start_blocked()) {
        return AmsErrorHelper::invalid_parameter("dryer reports a fault that blocks heating");
    }
    const auto set_keep = f.dryer->control.set_keep_dry;
    const std::string zone_id = f.zone->spec.id;
    return set_keep(zone_id, on);
}

} // namespace helix::standalone_dryer
