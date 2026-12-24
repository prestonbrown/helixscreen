// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "recovery_hub_block.h"

#include "ui_fault_path.h"
#include "ui_toast_manager.h"

#include "ams_backend.h"
#include "ams_lane_move.h"
#include "ams_state.h"
#include "core/observer_factory.h"
#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "recovery_fault_overlay.h"
#include "subject_managed_panel.h"

#include <spdlog/spdlog.h>

#include <array>
#include <cstdlib>

namespace helix::ui {

namespace {

constexpr std::array<float, 3> kStepMm = {5.0f, 10.0f, 20.0f};
/// The step chip selected when a fault opens: 10 mm.
constexpr int kDefaultStep = 1;

helix::Subject g_state{};
helix::Subject g_load_held{};
helix::Subject g_lane_known{};
helix::Subject g_lane_name{};
helix::Subject g_lane_color{};
helix::Subject g_clear_text{};
helix::Subject g_jog_step{};
helix::Subject g_retract_ok{};
helix::Subject g_feed_ok{};
char g_lane_name_buf[64] = {};
char g_clear_text_buf[256] = {};
SubjectManager g_subjects;
bool g_initialized = false;

void deinit_subjects() {
    if (!g_initialized) {
        return;
    }
    g_subjects.deinit_all();
    g_initialized = false;
}

void ensure_subjects() {
    if (g_initialized) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(g_state, 0, "recovery_hub_state", g_subjects);
    UI_MANAGED_SUBJECT_INT(g_load_held, 0, "recovery_hub_load_held", g_subjects);
    UI_MANAGED_SUBJECT_INT(g_lane_known, 0, "recovery_hub_lane_known", g_subjects);
    UI_MANAGED_SUBJECT_STRING(g_lane_name, g_lane_name_buf, "", "recovery_hub_lane_name",
                              g_subjects);
    UI_MANAGED_SUBJECT_COLOR(g_lane_color, lv_color_hex(kAmsDefaultSlotColor),
                             "recovery_hub_lane_color", g_subjects);
    UI_MANAGED_SUBJECT_STRING(g_clear_text, g_clear_text_buf, "", "recovery_hub_clear_text",
                              g_subjects);
    UI_MANAGED_SUBJECT_INT(g_jog_step, kDefaultStep, "recovery_hub_jog_step", g_subjects);
    UI_MANAGED_SUBJECT_INT(g_retract_ok, 0, "recovery_hub_retract_ok", g_subjects);
    UI_MANAGED_SUBJECT_INT(g_feed_ok, 0, "recovery_hub_feed_ok", g_subjects);
    g_initialized = true;
    // It backs a component registered once at boot, so it outlives a printer switch.
    StaticSubjectRegistry::instance().register_deinit("RecoveryHubBlock", deinit_subjects,
                                                      StaticSubjectRegistry::Lifetime::Process);
}

int user_data_int(lv_event_t* e) {
    const char* ud = static_cast<const char*>(lv_event_get_user_data(e));
    return ud ? std::atoi(ud) : kDefaultStep;
}

} // namespace

HubBlockState hub_block_state(std::optional<bool> hub_holds_filament) {
    if (!hub_holds_filament) {
        return HubBlockState::Unread;
    }
    return *hub_holds_filament ? HubBlockState::Filament : HubBlockState::Clear;
}

bool hub_block_load_enabled(HubBlockState state) {
    return state == HubBlockState::Clear || state == HubBlockState::None;
}

bool hub_jog_allowed(HubBlockState state, bool in_flight, float net_mm, float step_mm,
                     float limit_mm, int direction) {
    if (in_flight || direction == 0 || state == HubBlockState::None) {
        return false;
    }
    if (direction > 0) {
        return state != HubBlockState::Filament && net_mm + step_mm <= limit_mm;
    }
    return state != HubBlockState::Clear && net_mm - step_mm >= -limit_mm;
}

float hub_block_step_mm(int index) {
    if (index < 0 || index >= static_cast<int>(kStepMm.size())) {
        return kStepMm[kDefaultStep];
    }
    return kStepMm[static_cast<size_t>(index)];
}

void recovery_hub_block_register() {
    ensure_subjects();
    lv_xml_register_event_cb(nullptr, "on_recovery_hub_jog_step", [](lv_event_t* e) {
        if (auto* panel = OverlayBase::from_event<RecoveryFaultOverlay>(e)) {
            panel->hub_block().select_step(user_data_int(e));
        }
    });
    lv_xml_register_event_cb(nullptr, "on_recovery_hub_retract", [](lv_event_t* e) {
        if (auto* panel = OverlayBase::from_event<RecoveryFaultOverlay>(e)) {
            panel->hub_block().jog(-1);
        }
    });
    lv_xml_register_event_cb(nullptr, "on_recovery_hub_feed", [](lv_event_t* e) {
        if (auto* panel = OverlayBase::from_event<RecoveryFaultOverlay>(e)) {
            panel->hub_block().jog(1);
        }
    });
}

RecoveryHubBlock::~RecoveryHubBlock() {
    end();
}

void RecoveryHubBlock::begin(const HubBlockedLoad& block, FaultPathHold* fault_path,
                             bool holds_primary) {
    end();
    ensure_subjects();
    block_ = block;
    fault_path_ = fault_path;
    holds_primary_ = holds_primary;
    active_ = true;
    in_flight_ = false;
    net_mm_ = 0.0f;
    ++jog_generation_;

    AmsState& ams = AmsState::instance();
    const AmsBackend* backend = ams.get_backend();
    const ILaneMove* mover = backend ? backend->as<ILaneMove>() : nullptr;
    const bool known = block_.hub_lane >= 0;
    limit_mm_ = mover && known ? mover->jog_travel_limit_mm(block_.hub_lane) : 0.0f;
    lv_subject_set_int(g_lane_known.get(), known ? 1 : 0);
    lv_subject_set_string(g_lane_name.get(), block_.hub_lane_name.c_str());
    const uint32_t rgb =
        known && backend ? backend->get_slot_info(block_.hub_lane).color_rgb : kAmsDefaultSlotColor;
    lv_subject_set_color(g_lane_color.get(), lv_color_hex(rgb));
    lv_subject_set_string(g_clear_text.get(), block_.clear_text.c_str());
    lv_subject_set_int(g_jog_step.get(), kDefaultStep);

    revision_observer_ = observe<int>(
        ams.get_ams_data_revision_subject(), this,
        [](RecoveryHubBlock* self, int) { self->refresh(); }, ams.get_subjects_lifetime());
    refresh();
}

void RecoveryHubBlock::end() {
    if (!active_) {
        return;
    }
    revision_observer_.reset();
    active_ = false;
    fault_path_ = nullptr;
    state_ = HubBlockState::None;
    if (g_initialized) {
        lv_subject_set_int(g_state.get(), static_cast<int>(HubBlockState::None));
        lv_subject_set_int(g_load_held.get(), 0);
        lv_subject_set_int(g_retract_ok.get(), 0);
        lv_subject_set_int(g_feed_ok.get(), 0);
    }
}

void RecoveryHubBlock::refresh() {
    if (!active_) {
        return;
    }
    const AmsBackend* backend = AmsState::instance().get_backend();
    const ILaneMove* mover = backend ? backend->as<ILaneMove>() : nullptr;
    apply(hub_block_state(mover ? mover->hub_holds_filament(block_.loading_lane)
                                : std::optional<bool>{}));
}

void RecoveryHubBlock::apply(HubBlockState state) {
    if (!active_) {
        return;
    }
    state_ = state;
    // The diagram marks the loading lane stopped short of the hub only while the hub
    // holds filament; once it reads clear nothing stands in its way.
    if (fault_path_) {
        fault_path_->set(state == HubBlockState::Clear ? PathSegment::NONE : PathSegment::HUB);
    }
    publish();
}

void RecoveryHubBlock::select_step(int index) {
    lv_subject_set_int(g_jog_step.get(), index);
    publish();
}

void RecoveryHubBlock::publish() {
    if (!active_) {
        return;
    }
    lv_subject_set_int(g_state.get(), static_cast<int>(state_));
    lv_subject_set_int(g_load_held.get(),
                       holds_primary_ && !hub_block_load_enabled(state_) ? 1 : 0);
    const float step = hub_block_step_mm(lv_subject_get_int(g_jog_step.get()));
    const bool known = block_.hub_lane >= 0;
    lv_subject_set_int(g_retract_ok.get(),
                       known && hub_jog_allowed(state_, in_flight_, net_mm_, step, limit_mm_, -1));
    lv_subject_set_int(g_feed_ok.get(),
                       known && hub_jog_allowed(state_, in_flight_, net_mm_, step, limit_mm_, 1));
}

void RecoveryHubBlock::jog(int direction) {
    if (!active_ || block_.hub_lane < 0) {
        return;
    }
    const float step = hub_block_step_mm(lv_subject_get_int(g_jog_step.get()));
    if (!hub_jog_allowed(state_, in_flight_, net_mm_, step, limit_mm_, direction)) {
        spdlog::debug("[RecoveryHubBlock] Jog refused: hub {}, in flight {}, net {} mm",
                      static_cast<int>(state_), in_flight_, net_mm_);
        return;
    }
    AmsBackend* backend = AmsState::instance().get_backend();
    ILaneMove* mover = backend ? backend->as<ILaneMove>() : nullptr;
    if (!mover) {
        spdlog::warn("[RecoveryHubBlock] The filament system cannot move a lane");
        return;
    }
    const float mm = direction > 0 ? step : -step;
    spdlog::info("[RecoveryHubBlock] Jog {} by {} mm (net {} mm)", block_.hub_lane_name, mm,
                 net_mm_ + mm);
    in_flight_ = true;
    const unsigned generation = jog_generation_;
    auto tok = lifetime_.token();
    const AmsError err = mover->move_lane(block_.hub_lane, mm, [tok, this, generation](bool) {
        tok.defer("RecoveryHubBlock::jog_done", [this, generation]() {
            if (generation == jog_generation_) {
                in_flight_ = false;
                publish();
            }
        });
    });
    if (!err) {
        in_flight_ = false;
        publish();
        ToastManager::instance().show(ToastSeverity::WARNING, err.user_msg.c_str(), 5000);
        return;
    }
    net_mm_ += mm;
    publish();
}

} // namespace helix::ui
