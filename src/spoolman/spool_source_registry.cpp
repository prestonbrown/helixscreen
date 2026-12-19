// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_source_registry.h"

#include <spdlog/spdlog.h>

#include <cmath>

#include "hv/json.hpp"

namespace helix {
namespace {

/// A color as the registry states it: RRGGBB or RRGGBBAA, no '#'.
std::string registry_color(const std::string& hex) {
    return !hex.empty() && hex[0] == '#' ? hex.substr(1) : hex;
}

std::shared_ptr<RegistrySpoolSource> s_source;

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

RegistrySpoolSource::RegistrySpoolSource(Send send) : send_(std::move(send)) {}

RegistrySpoolSource::~RegistrySpoolSource() = default;

const SpoolSourceCaps& RegistrySpoolSource::caps() const {
    // A record has no catalog, price, label or active spool; lanes take a spool from the
    // lane editor.
    static const SpoolSourceCaps kCaps{};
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
    // The tag source published a newer revision while this reply was on its way.
    if (fetch_again_ ||
        (published_revision_ && list_.since() && *published_revision_ > *list_.since() &&
         (!waiters_.empty() || on_change_ || on_read_))) {
        fetch();
    }
    std::vector<Waiter> waiters;
    waiters.swap(waiters_);
    for (Waiter& w : waiters) {
        w.ok(snapshot());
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
    fetch();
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
    const bool out_of_date = list_.since() && *revision > *list_.since();
    if ((on_read_ && !list_.since()) || (out_of_date && (on_change_ || on_read_))) {
        fetch();
    }
}

void attach_registry_source(RegistrySpoolSource::Send send) {
    s_source = std::make_shared<RegistrySpoolSource>(std::move(send));
}

void detach_registry_source() {
    s_source.reset();
}

void registry_state_changed(const spool_tags::ScanState& state) {
    if (s_source) {
        s_source->revision_changed(state.registry == spool_tags::RegistryState::Active
                                       ? state.registry_revision
                                       : std::nullopt);
    }
}

std::shared_ptr<RegistrySpoolSource> registry_spool_source() {
    return s_source;
}

} // namespace helix
