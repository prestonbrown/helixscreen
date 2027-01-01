// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_source_registry.h"

#include "filament_database.h"
#include "json_utils.h"

#include <spdlog/spdlog.h>

#include <cmath>
#include <utility>

#include "hv/json.hpp"

namespace helix {
namespace {

/// A color as the registry states it: RRGGBB or RRGGBBAA, no '#'.
std::string registry_color(const std::string& hex) {
    return !hex.empty() && hex[0] == '#' ? hex.substr(1) : hex;
}

std::shared_ptr<RegistrySpoolSource> s_source;
/// The session's listener was told of s_source.
bool s_session_announced = false;
std::function<void()> s_session_listener;

} // namespace

nlohmann::json registry_edit_fields(const SpoolInfo& original, const SpoolInfo& edited) {
    nlohmann::json set = nlohmann::json::object();
    // What is left is sent as it is: the owner works out `used_weight` from it.
    if (edited.remaining_known() &&
        (!original.remaining_known() ||
         std::abs(edited.remaining_weight_g - original.remaining_weight_g) > 0.1)) {
        set["remaining_weight"] = edited.remaining_weight_g;
    }
    if (std::abs(edited.spool_weight_g - original.spool_weight_g) > 0.1) {
        set["spool_weight"] = edited.spool_weight_g;
    }
    if (edited.lot_nr != original.lot_nr) {
        set["lot_nr"] = edited.lot_nr;
    }
    if (edited.comment != original.comment) {
        set["comment"] = edited.comment;
    }
    if (edited.location != original.location) {
        set["location"] = edited.location;
    }
    if (edited.material != original.material && !edited.material.empty()) {
        set["filament"]["material"] = edited.material;
    }
    if (edited.vendor != original.vendor) {
        set["filament"]["vendor"] = edited.vendor.empty() ? nlohmann::json(nullptr)
                                                          : nlohmann::json{{"name", edited.vendor}};
    }
    if (edited.filament_name != original.filament_name) {
        set["filament"]["name"] = edited.filament_name.empty()
                                      ? nlohmann::json(nullptr)
                                      : nlohmann::json(edited.filament_name);
    }
    if (edited.color_hex != original.color_hex && !edited.color_hex.empty()) {
        set["filament"]["color_hex"] = registry_color(edited.color_hex);
        // One color replaces a multi-color filament's list.
        if (!original.multi_color_hexes.empty() && edited.multi_color_hexes.empty()) {
            set["filament"]["multi_color_hexes"] = nullptr;
            set["filament"]["multi_color_direction"] = nullptr;
        }
    }
    return set;
}

nlohmann::json registry_create_fields(const SpoolInfo& draft) {
    constexpr double kDefaultDensity = 1.24;
    constexpr double kDiameterMm = 1.75;
    nlohmann::json filament = nlohmann::json::object();
    double density = kDefaultDensity;
    if (!draft.material.empty()) {
        filament["material"] = draft.material;
        if (const auto material = filament::find_material(draft.material);
            material && material->density_g_cm3 > 0.0f) {
            density = material->density_g_cm3;
        }
    }
    filament["density"] = density;
    filament["diameter"] = kDiameterMm;
    if (!draft.color_hex.empty()) {
        filament["color_hex"] = registry_color(draft.color_hex);
    }
    if (!draft.multi_color_hexes.empty()) {
        filament["multi_color_hexes"] = draft.multi_color_hexes;
        filament["multi_color_direction"] = draft.multi_color_direction;
    }
    if (!draft.filament_name.empty()) {
        filament["name"] = draft.filament_name;
    }
    if (!draft.vendor.empty()) {
        filament["vendor"] = {{"name", draft.vendor}};
    }
    nlohmann::json set = nlohmann::json::object();
    if (draft.initial_weight_g > 0.0) {
        filament["weight"] = draft.initial_weight_g;
        set["initial_weight"] = draft.initial_weight_g;
    }
    if (draft.spool_weight_g > 0.0) {
        set["spool_weight"] = draft.spool_weight_g;
    }
    // The record states the full weight; what is left is the owner's to work out.
    if (draft.initial_weight_g > 0.0 && draft.remaining_known() &&
        draft.remaining_weight_g < draft.initial_weight_g - 0.5) {
        set["remaining_weight"] = draft.remaining_weight_g;
    }
    set["filament"] = std::move(filament);
    return set;
}

RegistrySpoolSource::RegistrySpoolSource(Send send) : send_(std::move(send)) {}

RegistrySpoolSource::~RegistrySpoolSource() = default;

const SpoolSourceCaps& RegistrySpoolSource::caps() const {
    // A record has no catalog, price, label or active spool; lanes take a spool from the
    // lane editor.
    static const SpoolSourceCaps kCaps = [] {
        SpoolSourceCaps caps;
        caps.create = true;
        return caps;
    }();
    return kCaps;
}

SpoolListing RegistrySpoolSource::snapshot() const {
    SpoolListing listing;
    for (const auto& [id, record] : list_.spools()) {
        if (!record.archived) {
            listing.spools.push_back(record.info);
        }
    }
    return listing;
}

void RegistrySpoolSource::fetch() {
    if (fetching_) {
        return;
    }
    fetching_ = true;
    fetch_again_ = false;
    if (start_over_) {
        start_over_ = false;
        list_.clear();
    }
    ++reads_sent_;
    const std::weak_ptr<int> alive = alive_;
    send_(
        spool_tags::Call::Spools, spool_tags::spools_params(list_.since(), false),
        [this, alive](const nlohmann::json& reply) {
            if (!alive.expired()) {
                fetched(reply);
            }
        },
        [this, alive](const std::string& message) {
            if (!alive.expired()) {
                fetch_failed(message);
            }
        });
}

void RegistrySpoolSource::fetched(const nlohmann::json& reply) {
    fetching_ = false;
    const std::optional<int> before = list_.since();
    if (!list_.apply(reply)) {
        list_.clear();
        fetch_failed("The registry sent a reply this screen does not read");
        return;
    }
    reads_done_ = reads_sent_;
    // Taken before a read that starts over empties the list.
    const SpoolListing listing = waiters_.empty() ? SpoolListing{} : snapshot();
    // The tag source published a newer revision while this reply was on its way.
    if (fetch_again_ ||
        (published_revision_ && list_.since() && *published_revision_ > *list_.since() &&
         (!waiters_.empty() || on_change_ || on_read_))) {
        fetch();
    }
    std::vector<Waiter> waiters;
    waiters.swap(waiters_);
    for (Waiter& w : waiters) {
        w.ok(listing);
    }
    if (waiters.empty() && before != list_.since() && on_change_) {
        on_change_();
    }
    if (on_read_) {
        on_read_();
    }
}

void RegistrySpoolSource::fetch_failed(const std::string& message) {
    fetching_ = false;
    spdlog::warn("[SpoolRegistry] Reading the spools failed: {}", message);
    std::vector<Waiter> waiters;
    waiters.swap(waiters_);
    // Once: a second failure in a row clears the debt.
    if (fetch_again_) {
        fetch();
    }
    for (Waiter& w : waiters) {
        w.fail(message);
    }
}

std::uint64_t RegistrySpoolSource::refresh() {
    if (fetching_) {
        fetch_again_ = true;
        return reads_sent_ + 1;
    }
    fetch();
    return reads_sent_;
}

void RegistrySpoolSource::set_on_read(std::function<void()> on_read) {
    on_read_ = std::move(on_read);
}

void RegistrySpoolSource::list(ListDone ok, Fail fail) {
    waiters_.push_back({std::move(ok), std::move(fail)});
    fetch();
}

void RegistrySpoolSource::changed_by_call(Done ok) {
    refresh();
    ok();
}

void RegistrySpoolSource::edit(const SpoolInfo& original, const SpoolInfo& edited, Done ok,
                               Fail fail) {
    nlohmann::json set = registry_edit_fields(original, edited);
    if (set.empty()) {
        ok();
        return;
    }
    const std::weak_ptr<int> alive = alive_;
    send_(
        spool_tags::Call::SpoolSet, spool_tags::spool_set_params(std::to_string(edited.id), set),
        [this, alive, ok](const nlohmann::json&) {
            if (!alive.expired()) {
                changed_by_call(ok);
            }
        },
        std::move(fail));
}

void RegistrySpoolSource::create(const SpoolInfo& draft, CreateDone ok, Fail fail) {
    const std::weak_ptr<int> alive = alive_;
    send_(
        spool_tags::Call::SpoolSet,
        spool_tags::spool_set_params(std::nullopt, registry_create_fields(draft)),
        [this, alive, ok, fail](const nlohmann::json& reply) {
            if (alive.expired()) {
                return;
            }
            // A reply that is no record is no spool made.
            const nlohmann::json* record = json_util::find_member(reply, "spool");
            const std::optional<spool_registry::Record> made =
                record != nullptr ? spool_registry::parse_record(*record) : std::nullopt;
            if (!made) {
                fail("The registry sent a spool this screen does not read");
                return;
            }
            const SpoolInfo created = made->info;
            changed_by_call([ok, created] { ok(created); });
        },
        std::move(fail));
}

void RegistrySpoolSource::archive(int spool_id, Done ok, Fail fail) {
    const std::weak_ptr<int> alive = alive_;
    send_(
        spool_tags::Call::SpoolArchive,
        spool_tags::spool_archive_params(std::to_string(spool_id), true),
        [this, alive, ok](const nlohmann::json&) {
            if (!alive.expired()) {
                changed_by_call(ok);
            }
        },
        std::move(fail));
}

void RegistrySpoolSource::remove(int spool_id, Done ok, Fail fail) {
    const std::weak_ptr<int> alive = alive_;
    send_(
        spool_tags::Call::SpoolDelete, spool_tags::spool_params(std::to_string(spool_id)),
        [this, alive, ok](const nlohmann::json&) {
            if (!alive.expired()) {
                changed_by_call(ok);
            }
        },
        std::move(fail));
}

void RegistrySpoolSource::set_on_change(std::function<void()> on_change) {
    on_change_ = std::move(on_change);
}

void RegistrySpoolSource::revision_changed(std::optional<int> revision) {
    const bool moved = revision != published_revision_;
    published_revision_ = revision;
    if (!moved || !revision) {
        return;
    }
    const bool replaced = last_published_ && *revision < *last_published_;
    last_published_ = revision;
    if (replaced) {
        spdlog::info("[SpoolRegistry] The registry went back to revision {}: reading all of it",
                     *revision);
        start_over_ = true;
        if (on_change_ || on_read_) {
            refresh();
        }
        return;
    }
    const bool out_of_date = list_.since() && *revision > *list_.since();
    if ((on_read_ && !list_.since()) || (out_of_date && (on_change_ || on_read_))) {
        fetch();
    }
}

void attach_registry_source(RegistrySpoolSource::Send send) {
    s_source = std::make_shared<RegistrySpoolSource>(std::move(send));
    s_session_announced = false;
}

void detach_registry_source() {
    s_source.reset();
}

void registry_state_changed(const spool_tags::ScanState& state) {
    if (!s_source) {
        return;
    }
    const bool active = state.registry == spool_tags::RegistryState::Active;
    s_source->revision_changed(active ? state.registry_revision : std::nullopt);
    if (active && !std::exchange(s_session_announced, true) && s_session_listener) {
        // A copy: the listener may clear itself.
        const auto listener = s_session_listener;
        listener();
    }
}

void set_registry_session_listener(std::function<void()> listener) {
    s_session_listener = std::move(listener);
}

std::shared_ptr<RegistrySpoolSource> registry_spool_source() {
    return s_source;
}

std::optional<SpoolInfo> held_registry_spool(int id) {
    const spool_registry::Record* held = s_source ? s_source->held().find(id) : nullptr;
    return held != nullptr ? std::optional<SpoolInfo>(held->info) : std::nullopt;
}

} // namespace helix
