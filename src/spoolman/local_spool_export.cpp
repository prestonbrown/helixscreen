// SPDX-License-Identifier: GPL-3.0-or-later
#include "local_spool_export.h"

#include "json_utils.h"
#include "local_spool_links.h"
#include "spool_registry.h"

#include <spdlog/spdlog.h>

#include <cstdlib>

#include "hv/json.hpp"

namespace helix {
namespace {

using spool_tags::RegistryExport;
using spool_tags::RegistryState;
using Phase = LocalSpoolExportView::Phase;

constexpr const char* kSpoolmanTracker = "spoolman";

std::unique_ptr<LocalSpoolExport> s_export;
std::function<void()> s_listener;

/// The Spoolman id @p exported names, 0 for another tracker or an id that is no number.
int spoolman_id_of(const lane_tags::SpoolRef& exported) {
    if (exported.tracker != kSpoolmanTracker || exported.id.empty() || exported.id.size() > 9) {
        return 0;
    }
    int id = 0;
    for (const char c : exported.id) {
        if (c < '0' || c > '9') {
            return 0;
        }
        id = id * 10 + (c - '0');
    }
    return id;
}

} // namespace

LocalSpoolExportView local_spool_export_view(RegistryState registry, std::optional<int> pending,
                                             const std::optional<RegistryExport>& copy,
                                             bool started_here) {
    LocalSpoolExportView view;
    if (registry != RegistryState::Spoolman) {
        return view;
    }
    view.pending = pending.value_or(0);
    if (copy) {
        view.done = copy->done;
        view.total = copy->total;
        view.message = copy->message;
        if (copy->phase == RegistryExport::Phase::Running) {
            view.phase = Phase::Running;
            return view;
        }
        if (started_here) {
            view.phase = copy->phase == RegistryExport::Phase::Done ? Phase::Done : Phase::Failed;
            return view;
        }
    }
    view = {};
    view.pending = pending.value_or(0);
    view.phase = view.pending > 0 ? Phase::Offer : Phase::Hidden;
    return view;
}

LocalSpoolExport::LocalSpoolExport(RegistrySpoolSource::Send send,
                                   std::function<bool()> lanes_hold_local,
                                   std::function<void(const std::map<int, int>&)> repoint)
    : send_(std::move(send)), lanes_hold_local_(std::move(lanes_hold_local)),
      repoint_(std::move(repoint)) {}

LocalSpoolExport::~LocalSpoolExport() = default;

void LocalSpoolExport::set_on_change(std::function<void()> on_change) {
    on_change_ = std::move(on_change);
}

void LocalSpoolExport::refresh_view() {
    const LocalSpoolExportView next =
        local_spool_export_view(registry_, pending_, copy_, started_here_);
    if (next == view_) {
        return;
    }
    view_ = next;
    if (on_change_) {
        on_change_();
    }
}

void LocalSpoolExport::state_changed(const spool_tags::ScanState& state) {
    const RegistryState before = registry_;
    const bool was_running = copy_ && copy_->phase == RegistryExport::Phase::Running;
    registry_ = state.registry;
    copy_ = state.registry_export;
    if (registry_ != RegistryState::Spoolman) {
        pending_.reset();
        revision_.reset();
        checked_after_switch_ = false;
        refresh_view();
        return;
    }
    if (copy_ && copy_->phase == RegistryExport::Phase::Running && !was_running) {
        reconciled_ = false;
    }
    // A copy this screen started has ended: the lanes follow their spools, from a read that
    // was sent after the end.
    const bool ended =
        started_here_ && copy_ && copy_->phase == RegistryExport::Phase::Done && !reconciled_;
    if (before != registry_ || revision_ != state.registry_revision || !pending_ || ended) {
        revision_ = state.registry_revision;
        if (ended && reading_) {
            read_again_ = true;
        }
        read();
    }
    refresh_view();
}

void LocalSpoolExport::read() {
    if (reading_) {
        return;
    }
    reading_ = true;
    read_again_ = false;
    const std::weak_ptr<int> alive = alive_;
    send_(
        spool_tags::Call::Spools, spool_tags::spools_params(std::nullopt, true),
        [this, alive](const nlohmann::json& reply) {
            if (alive.expired()) {
                return;
            }
            reading_ = false;
            if (read_again_) {
                read();
                return;
            }
            read_answered(reply);
        },
        [this, alive](const std::string& message) {
            if (alive.expired()) {
                return;
            }
            reading_ = false;
            spdlog::warn("[LocalSpoolExport] Reading the spools to copy failed: {}", message);
        });
}

void LocalSpoolExport::read_answered(const nlohmann::json& reply) {
    int pending = 0;
    std::map<int, int> became;
    if (const nlohmann::json* spools = json_util::find_array(reply, "spools")) {
        for (const nlohmann::json& item : *spools) {
            const auto record = spool_registry::parse_record(item);
            if (!record) {
                continue;
            }
            if (!record->exported) {
                ++pending;
            } else if (const int id = spoolman_id_of(*record->exported); id > 0) {
                became[record->info.id] = id;
            }
        }
    }
    pending_ = pending;
    const bool ended = started_here_ && copy_ && copy_->phase == RegistryExport::Phase::Done;
    // A copy finished while this screen was closed leaves lanes on the old spools too.
    const bool owed = (ended && !reconciled_) ||
                      (!checked_after_switch_ && lanes_hold_local_ && lanes_hold_local_());
    reconciled_ = reconciled_ || ended;
    checked_after_switch_ = true;
    if (owed && !became.empty() && repoint_) {
        repoint_(became);
    }
    refresh_view();
}

void LocalSpoolExport::start(std::function<void(const std::string& message)> refused) {
    if (view_.phase != Phase::Offer && view_.phase != Phase::Done && view_.phase != Phase::Failed) {
        return;
    }
    started_here_ = true;
    reconciled_ = false;
    const std::weak_ptr<int> alive = alive_;
    spdlog::info("[LocalSpoolExport] Asking the registry to copy {} spools to Spoolman",
                 view_.pending);
    send_(
        spool_tags::Call::ExportSpoolman, spool_tags::export_params({}),
        [](const nlohmann::json&) {},
        [this, alive, refused](const std::string& message) {
            if (alive.expired()) {
                return;
            }
            spdlog::warn("[LocalSpoolExport] The registry would not copy: {}", message);
            started_here_ = false;
            refresh_view();
            if (refused) {
                refused(spool_tags::clean_text(message));
            }
        });
}

void attach_local_spool_export(RegistrySpoolSource::Send send) {
    detach_local_spool_export();
    s_export = std::make_unique<LocalSpoolExport>(
        std::move(send), [] { return lanes_hold_local_spools(); },
        [](const std::map<int, int>& became) { repoint_exported_lanes(became); });
    s_export->set_on_change([] {
        if (s_listener) {
            s_listener();
        }
    });
}

void detach_local_spool_export() {
    s_export.reset();
    if (s_listener) {
        s_listener();
    }
}

void local_spool_export_state_changed(const spool_tags::ScanState& state) {
    if (s_export) {
        s_export->state_changed(state);
    }
}

LocalSpoolExportView current_local_spool_export() {
    return s_export ? s_export->view() : LocalSpoolExportView{};
}

void start_local_spool_export(std::function<void(const std::string& message)> refused) {
    if (s_export) {
        s_export->start(std::move(refused));
    }
}

void set_local_spool_export_listener(std::function<void()> on_change) {
    s_listener = std::move(on_change);
}

} // namespace helix
