// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_tag_service.h"

#include "ui_ams_edit_follow_up.h"

#include "ams_error.h"
#include "ams_state.h"
#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "core/timer_guard.h"
#include "core/update_queue.h"
#include "fallback_sender.h"
#include "i18n_plural.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "local_spool_export.h"
#include "local_spool_links.h"
#include "local_spool_ref.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "spool_source_registry.h"
#include "state/subject_macros.h"
#include "widget_subjects.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <map>
#include <string>
#include <utility>

#include "hv/json.hpp"

namespace helix::spool_tags {
namespace {

/// How often the lease is checked; it is renewed when kRenewS has passed.
constexpr uint32_t kTickMs = 10000;

constexpr const char* kSessionEnded = "This printer's session has ended";

helix::Subject s_available{};
helix::Subject s_version{};
helix::Subject s_reader{};
char s_reader_buf[96] = {};
helix::Subject s_slot_reader{};
helix::Subject s_owns_pa{};
helix::Subject s_source_available{};
helix::Subject s_export_shown{};
helix::Subject s_export_text{};
char s_export_buf[160] = {};
ObserverGuard s_pick_here_observer;
ObserverGuard s_spoolman_observer;
// The observer's owner argument; the handler uses no instance state.
int s_anchor = 0;
helix::WidgetSubjects s_subjects{"SpoolTagSubjects"};
bool s_bump_pending = false;
/// Ends with each printer's session, so an answer from an earlier one does nothing.
AsyncLifetimeGuard s_session;
/// Ends when the printer does, not when its session restarts after a reconnect. A source an
/// open dialog kept past it must not reach the next printer's registry.
AsyncLifetimeGuard s_printer;
helix::ui::LvglTimerGuard s_tick_timer;
/// What tells each caller of a source that its request failed, while the request is out. The
/// end of the session answers the ones still here: their replies will not be delivered.
std::map<int, std::function<void(const std::string&)>> s_open_requests;
int s_last_request = 0;

/// Take @p id's failure callback. False when the request has been answered already.
bool close_request(int id, std::function<void(const std::string&)>* fail = nullptr) {
    const auto it = s_open_requests.find(id);
    if (it == s_open_requests.end()) {
        return false;
    }
    if (fail != nullptr) {
        *fail = std::move(it->second);
    }
    s_open_requests.erase(it);
    return true;
}

void fail_open_requests() {
    for (const auto& [id, fail] : std::exchange(s_open_requests, {})) {
        if (fail) {
            fail(kSessionEnded);
        }
    }
}

void set_int_if_changed(helix::Subject& subject, int value) {
    if (subject.is_live() && lv_subject_get_int(&subject) != value) {
        lv_subject_set_int(&subject, value);
    }
}

/// Show the copy to Spoolman as the export module now stands.
void export_changed() {
    const LocalSpoolExportView view = current_local_spool_export();
    set_int_if_changed(s_export_shown, view.phase != LocalSpoolExportView::Phase::Hidden ? 1 : 0);
    if (s_export_text.is_live()) {
        const std::string text = export_row_text(view);
        if (text != lv_subject_get_string(&s_export_text)) {
            lv_subject_set_string(&s_export_text, text.c_str());
        }
    }
}

void on_change() {
    set_int_if_changed(s_available, controller().available() ? 1 : 0);
    set_int_if_changed(s_slot_reader, controller().state().slot_reader ? 1 : 0);
    set_int_if_changed(s_owns_pa, controller().owns_pressure_advance() ? 1 : 0);
    set_int_if_changed(s_source_available, spool_source_kind() != SpoolSourceKind::None ? 1 : 0);
    registry_state_changed(controller().state());
    local_spool_export_state_changed(controller().state());
    if (s_reader.is_live()) {
        const std::string text = reader_status_text(controller().state());
        if (text != lv_subject_get_string(&s_reader)) {
            lv_subject_set_string(&s_reader, text.c_str());
        }
    }
    if (!s_version.is_live() || s_bump_pending) {
        return;
    }
    s_bump_pending = true;
    ui::queue_update("spool_tags_version", [] {
        s_bump_pending = false;
        if (s_version.is_live()) {
            lv_subject_set_int(&s_version, lv_subject_get_int(&s_version) + 1);
        }
    });
}

/// Lay what @p scan's tag states over backend slot @p slot_index, linked to no spool.
void apply_tag(int slot_index, const Scan& scan,
               const std::function<void(std::optional<lane_tags::SpoolRef>)>& done) {
    AmsState& ams = AmsState::instance();
    const AmsBackend* backend = ams.get_backend();
    if (backend == nullptr) {
        return;
    }
    const SlotInfo before = backend->get_slot_info(slot_index);
    SlotInfo after = ams::place_tagged_spool(before, tag_reading_from(scan));
    // A tag that names no spool is a different spool in the slot: the old link goes.
    if (has_tracked_spool(before)) {
        after.unlink_as_different_filament(before);
    }
    const AmsError err = ams.commit_slot_edit(slot_index, before, after, SlotEditOrigin::User);
    if (err.success() || err.partially_applied) {
        helix::ui::offer_edit_follow_up(slot_index, before, after);
    }
    if (!err.success()) {
        helix::ui::notify_ams_error(err);
        return;
    }
    done(std::nullopt);
}

/// Link @p spool to backend slot @p slot_index as a person's edit, and report it as @p ref.
void link_spool(int slot_index, const SpoolInfo& spool, const lane_tags::SpoolRef& ref,
                const std::function<void(std::optional<lane_tags::SpoolRef>)>& done) {
    const auto link =
        AmsState::instance().link_spool_to_slot(slot_index, spool, SlotEditOrigin::User);
    if (link.error.success() || link.error.partially_applied) {
        helix::ui::offer_edit_follow_up(slot_index, link.original, link.linked);
    }
    if (!link.error.success()) {
        helix::ui::notify_ams_error(link.error);
        return;
    }
    done(ref);
}

/// Put @p scan into backend slot @p slot_index as a person's edit: the spool it names
/// linked whole, else what its tag states laid over the slot.
void apply_scan(IMoonrakerAPI* api, int slot_index, const Scan& scan,
                std::function<void(std::optional<lane_tags::SpoolRef>)> done) {
    if (AmsState::instance().get_backend() == nullptr) {
        return;
    }
    if (scan.spoolman_id) {
        const int id = *scan.spoolman_id;
        const LifetimeToken tok = s_session.token();
        api->spoolman().get_spoolman_spool(
            id,
            [tok, slot_index, id, done](const std::optional<SpoolInfo>& spool) {
                tok.defer("SpoolTags::link", [slot_index, id, spool, done] {
                    if (!spool) {
                        spdlog::warn("[SpoolTags] Spoolman has no spool #{}", id);
                        return;
                    }
                    link_spool(slot_index, *spool, {"spoolman", std::to_string(id)}, done);
                });
            },
            [id](const MoonrakerError& err) {
                spdlog::warn("[SpoolTags] Reading spool #{} failed: {}", id, err.message);
            });
        return;
    }
    if (const auto id = spool_registry::local_id(scan.spool_ref); id && links_registry_spools()) {
        read_registry_spool(*id, [slot_index, scan, done](const std::optional<SpoolInfo>& spool) {
            if (spool) {
                link_spool(slot_index, *spool, *scan.spool_ref, done);
            } else {
                apply_tag(slot_index, scan, done);
            }
        });
        return;
    }
    apply_tag(slot_index, scan, done);
}

void end_session() {
    s_tick_timer.reset();
    controller().detach();
    // While the modules that asked are still here to hear it.
    fail_open_requests();
    detach_local_spool_export();
    detach_local_spool_links();
    detach_registry_source();
    s_session.invalidate();
}

} // namespace

void init_subjects() {
    s_subjects.ensure_init(
        [] {
            UI_MANAGED_SUBJECT_INT(s_available, 0, "spool_tags_available", s_subjects);
            UI_MANAGED_SUBJECT_INT(s_version, 0, "spool_tags_version", s_subjects);
            UI_MANAGED_SUBJECT_STRING(s_reader, s_reader_buf, "", "spool_tags_reader", s_subjects);
            UI_MANAGED_SUBJECT_INT(s_slot_reader, 0, "spool_tags_slot_reader", s_subjects);
            UI_MANAGED_SUBJECT_INT(s_owns_pa, 0, "spool_tags_owns_pa", s_subjects);
            UI_MANAGED_SUBJECT_INT(s_source_available, 0, "spool_source_available", s_subjects);
            UI_MANAGED_SUBJECT_INT(s_export_shown, 0, "spool_export_shown", s_subjects);
            UI_MANAGED_SUBJECT_STRING(s_export_text, s_export_buf, "", "spool_export_text",
                                      s_subjects);
            set_local_spool_export_listener(export_changed);
            controller().set_on_change(on_change);
            s_spoolman_observer = ui::observe<int>(
                get_printer_state().capabilities_state().subject(helix::Capability::HasSpoolman),
                &s_anchor, [](int*, int) { on_change(); },
                get_printer_state().get_subjects_lifetime(), ui::Dispatch::Immediate);
            auto& settings = SettingsManager::instance();
            if (settings.are_subjects_initialized()) {
                s_pick_here_observer = ui::observe<int>(
                    settings.subject_spool_tag_pick_here(), &s_anchor,
                    [](int*, int pick_here) { controller().set_lease_wanted(pick_here != 0); },
                    settings.get_subjects_lifetime(), ui::Dispatch::Immediate);
            }
        },
        [] { s_bump_pending = false; });
}

void deinit_subjects() {
    s_bump_pending = false;
}

std::string export_row_text(const LocalSpoolExportView& view) {
    using Phase = LocalSpoolExportView::Phase;
    switch (view.phase) {
    case Phase::Hidden:
        return {};
    case Phase::Offer:
        return fmt::format(fmt::runtime(ui::tr_plural("1 local spool is not in Spoolman yet",
                                                      "{} local spools are not in Spoolman yet",
                                                      static_cast<uint64_t>(view.pending))),
                           view.pending);
    case Phase::Running:
        return fmt::format(fmt::runtime(lv_tr("Copying {} of {}")), view.done, view.total);
    case Phase::Done:
        return fmt::format(
            fmt::runtime(ui::tr_plural("Copied 1 spool to Spoolman", "Copied {} spools to Spoolman",
                                       static_cast<uint64_t>(view.done))),
            view.done);
    case Phase::Failed:
        return view.message.empty()
                   ? std::string(lv_tr("The copy did not finish"))
                   : fmt::format(fmt::runtime(lv_tr("The copy did not finish: {}")), view.message);
    }
    return {};
}

std::string reader_status_text(const ScanState& state) {
    if (!state.enabled) {
        return lv_tr("Scanning is off");
    }
    if (state.reader_state == "connected") {
        return state.reader.empty() ? std::string(lv_tr("Connected")) : state.reader;
    }
    if (state.reader_state == "error") {
        return fmt::format(fmt::runtime(lv_tr("Reader error: {}")), state.reader_error);
    }
    return lv_tr("No reader found");
}

lv_subject_t* available_subject() {
    return s_available.is_live() ? &s_available : nullptr;
}

lv_subject_t* version_subject() {
    return s_version.is_live() ? &s_version : nullptr;
}

SubjectLifetime subjects_lifetime() {
    return s_subjects.get_subjects_lifetime();
}

void attach_printer(IMoonrakerAPI& api) {
    end_session();
    IMoonrakerAPI* a = &api;
    const auto request = [printer =
                              s_printer.token()](Call call, nlohmann::json params,
                                                 std::function<void(const nlohmann::json&)> ok,
                                                 std::function<void(const std::string&)> fail) {
        if (printer.expired()) { // L081_OK: main thread only, like every caller of a source
            fail(kSessionEnded);
            return;
        }
        const int id = ++s_last_request;
        s_open_requests.emplace(id, std::move(fail));
        controller().request(
            call, std::move(params),
            [id, ok = std::move(ok)](const nlohmann::json& reply) {
                if (close_request(id)) {
                    ok(reply);
                }
            },
            [id](const std::string& message) {
                std::function<void(const std::string&)> failed;
                if (close_request(id, &failed) && failed) {
                    failed(message);
                }
            });
    };
    attach_registry_source(request);
    attach_local_spool_links(request);
    attach_local_spool_export(request);
    controller().attach(
        [a](const std::string& method, const nlohmann::json& params,
            std::function<void(const nlohmann::json&)> ok,
            std::function<void(const std::string&)> fail) {
            const LifetimeToken tok = s_session.token();
            a->get_client().send_jsonrpc(
                method, params,
                [tok, ok](const nlohmann::json& response) {
                    tok.defer("SpoolTags::rpc", [ok, response] {
                        const nlohmann::json* result = json_util::find_member(response, "result");
                        ok(result != nullptr ? *result : nlohmann::json::object());
                    });
                },
                [tok, fail](const MoonrakerError& err) {
                    const std::string message = err.message;
                    tok.defer("SpoolTags::rpc_error", [fail, message] { fail(message); });
                },
                0, /*silent=*/true);
        },
        [a](int slot_index, const Scan& scan,
            std::function<void(std::optional<lane_tags::SpoolRef>)> done) {
            apply_scan(a, slot_index, scan, std::move(done));
        },
        links_registry_spools() ? registry_lane_name : SpoolTagController::LaneNamer());
    resolve_fallback_sender_role(s_session.token(), [](FallbackSenderRole role) {
        controller().set_may_lease(role == FallbackSenderRole::Sender);
    });
    s_tick_timer.reset(lv_timer_create(
        [](lv_timer_t*) {
            controller().tick();
            tick_local_spool_links();
            tick_local_spool_export();
        },
        kTickMs, nullptr));
}

void detach_printer() {
    end_session();
    forget_local_spool_links();
    s_printer.invalidate();
}

} // namespace helix::spool_tags
