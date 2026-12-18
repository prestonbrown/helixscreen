// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_tag_service.h"

#include "ui_ams_edit_follow_up.h"

#include "ams_error.h"
#include "ams_state.h"
#include "async_lifetime_guard.h"
#include "core/subject.h"
#include "core/timer_guard.h"
#include "core/update_queue.h"
#include "fallback_sender.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "state/subject_macros.h"
#include "widget_subjects.h"

#include <spdlog/spdlog.h>

#include <chrono>
#include <string>

#include "hv/json.hpp"

namespace helix::spool_tags {
namespace {

/// How often the lease is checked; it is renewed when kRenewS has passed.
constexpr uint32_t kTickMs = 10000;

helix::Subject s_available{};
helix::Subject s_version{};
helix::WidgetSubjects s_subjects{"SpoolTagSubjects"};
bool s_bump_pending = false;
/// Ends with each printer's session, so an answer from an earlier one does nothing.
AsyncLifetimeGuard s_session;
helix::ui::LvglTimerGuard s_tick_timer;

double steady_seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

void on_change() {
    if (s_available.is_live()) {
        const int available = controller().available() ? 1 : 0;
        if (lv_subject_get_int(&s_available) != available) {
            lv_subject_set_int(&s_available, available);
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

/// Put @p scan into backend slot @p slot_index as a person's edit: the spool it names
/// linked whole, else what its tag states laid over the slot.
void apply_scan(IMoonrakerAPI* api, int slot_index, const Scan& scan,
                std::function<void(std::optional<lane_tags::SpoolRef>)> done) {
    AmsState& ams = AmsState::instance();
    AmsBackend* backend = ams.get_backend();
    if (backend == nullptr) {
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
                    const auto link = AmsState::instance().link_spool_to_slot(slot_index, *spool,
                                                                              SlotEditOrigin::User);
                    if (link.error.success() || link.error.partially_applied) {
                        helix::ui::offer_edit_follow_up(slot_index, link.original, link.linked);
                    }
                    if (!link.error.success()) {
                        helix::ui::notify_ams_error(link.error);
                        return;
                    }
                    done(lane_tags::SpoolRef{"spoolman", std::to_string(id)});
                });
            },
            [id](const MoonrakerError& err) {
                spdlog::warn("[SpoolTags] Reading spool #{} failed: {}", id, err.message);
            });
        return;
    }
    const SlotInfo before = backend->get_slot_info(slot_index);
    const SlotInfo after = ams::reset_to_tag(before, tag_reading_from(scan));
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

} // namespace

SpoolTagController& controller() {
    static SpoolTagController instance(steady_seconds);
    return instance;
}

void init_subjects() {
    s_subjects.ensure_init(
        [] {
            UI_MANAGED_SUBJECT_INT(s_available, 0, "spool_tags_available", s_subjects);
            UI_MANAGED_SUBJECT_INT(s_version, 0, "spool_tags_version", s_subjects);
            controller().set_on_change(on_change);
        },
        [] { s_bump_pending = false; });
}

void deinit_subjects() {
    s_bump_pending = false;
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
    detach_printer();
    IMoonrakerAPI* a = &api;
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
        });
    resolve_fallback_sender_role(s_session.token(), [](FallbackSenderRole role) {
        controller().set_may_lease(role == FallbackSenderRole::Sender);
    });
    s_tick_timer.reset(lv_timer_create([](lv_timer_t*) { controller().tick(); }, kTickMs, nullptr));
}

void detach_printer() {
    s_tick_timer.reset();
    controller().detach();
    s_session.invalidate();
}

} // namespace helix::spool_tags
