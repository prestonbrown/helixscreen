// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_lane_feed_overlay.h"

#include "ui_ams_context_menu.h"
#include "ui_callback_helpers.h"
#include "ui_toast_manager.h"

#include "ams_backend.h"
#include "ams_lane_move.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/update_queue.h"
#include "filament_op_slot_resolver.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <spdlog/spdlog.h>

#include <array>
#include <atomic>
#include <memory>
#include <string>

namespace helix::ui {

namespace {

constexpr std::array<float, 4> kStepMm = {10.0f, 20.0f, 50.0f, 100.0f};
/// The step chip selected when the panel opens: 50 mm.
constexpr int kDefaultStep = 2;
/// The chip for kHubOccupiedMaxStepMm: 20 mm.
constexpr int kHubOccupiedStepIndex = 1;

/// The id of the move waiting on the firmware, 0 for none. It outlives the panel, so a
/// panel opened while a move still runs sends nothing behind it. Only the move that set
/// an id can clear it, so a late-dropped callback cannot free a newer move.
std::atomic<unsigned> s_flight{0};
std::atomic<unsigned> s_next_flight_id{0};

/// Held by a move's reply callback. Whoever drops the last copy, the reply or the
/// backend discarding the callback, frees the next move.
struct MoveFlightGuard {
    explicit MoveFlightGuard(unsigned move_id) : id(move_id) {}
    ~MoveFlightGuard() {
        release();
    }
    /// Frees the next move unless a newer move has been sent since.
    void release() const {
        unsigned expected = id;
        s_flight.compare_exchange_strong(expected, 0);
    }
    unsigned id;
};

} // namespace

AmsLaneFeedOverlay::~AmsLaneFeedOverlay() = default;

void AmsLaneFeedOverlay::init_subjects() {
    UI_MANAGED_SUBJECT_STRING_N(lane_subject_, lane_buf_.data(), lane_buf_.size(), "",
                                "ams_feed_lane", subjects_);
    UI_MANAGED_SUBJECT_STRING_N(prompt_subject_, prompt_buf_.data(), prompt_buf_.size(), "",
                                "ams_feed_prompt", subjects_);
    UI_MANAGED_SUBJECT_COLOR(color_subject_, lv_color_hex(kAmsDefaultSlotColor), "ams_feed_color",
                             subjects_);
    UI_MANAGED_SUBJECT_INT(state_subject_, 0, "ams_feed_state", subjects_);
    UI_MANAGED_SUBJECT_INT(moving_subject_, 0, "ams_feed_moving", subjects_);
    UI_MANAGED_SUBJECT_INT(step_subject_, kDefaultStep, "ams_feed_step", subjects_);
    UI_MANAGED_SUBJECT_INT(retract_ok_subject_, 0, "ams_feed_retract_ok", subjects_);
    UI_MANAGED_SUBJECT_INT(feed_ok_subject_, 0, "ams_feed_feed_ok", subjects_);
    UI_MANAGED_SUBJECT_INT(load_ok_subject_, 0, "ams_feed_load_ok", subjects_);
}

void AmsLaneFeedOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_ams_feed_step",
         [](lv_event_t* e) {
             auto* self = from_event<AmsLaneFeedOverlay>(e);
             const auto index = helix::ui::event_user_int(e);
             if (self && index) {
                 self->select_step(*index);
             }
         }},
        {"on_ams_feed_retract",
         [](lv_event_t* e) {
             if (auto* self = from_event<AmsLaneFeedOverlay>(e)) {
                 self->jog(-1);
             }
         }},
        {"on_ams_feed_feed",
         [](lv_event_t* e) {
             if (auto* self = from_event<AmsLaneFeedOverlay>(e)) {
                 self->jog(1);
             }
         }},
        {"on_ams_feed_load",
         [](lv_event_t* e) {
             if (auto* self = from_event<AmsLaneFeedOverlay>(e)) {
                 self->load();
             }
         }},
    });
}

void AmsLaneFeedOverlay::reset_for_test() {
    s_flight = 0;
}

bool AmsLaneFeedOverlay::move_in_flight() {
    return s_flight != 0;
}

AmsLaneFeedOverlay::MenuRow AmsLaneFeedOverlay::menu_row(bool hand_feedable,
                                                         std::optional<bool> presence,
                                                         bool system_busy, bool print_blocks_op) {
    if (!hand_feedable || presence != std::optional<bool>(false)) {
        return MenuRow::Hidden;
    }
    return system_busy || print_blocks_op || s_flight != 0 ? MenuRow::Disabled : MenuRow::Enabled;
}

bool AmsLaneFeedOverlay::jog_allowed(bool sensor_reads_filament, bool hub_reads_filament,
                                     float hub_distance_mm, bool blocked, bool in_flight,
                                     float net_mm, float step_mm, float limit_mm, int direction) {
    if (blocked || in_flight || direction == 0) {
        return false;
    }
    if (direction > 0) {
        const bool hub_allows =
            !hub_reads_filament || (step_mm <= kHubOccupiedMaxStepMm &&
                                    (hub_distance_mm <= 0.0f || step_mm <= hub_distance_mm));
        return !sensor_reads_filament && hub_allows && net_mm + step_mm <= limit_mm;
    }
    // Retract stays open with the sensor clear: a strand fed past where it was
    // wanted has to come back.
    return net_mm - step_mm >= -limit_mm;
}

float AmsLaneFeedOverlay::step_mm(int index) {
    if (index < 0 || index >= static_cast<int>(kStepMm.size())) {
        return kStepMm[kDefaultStep];
    }
    return kStepMm[static_cast<size_t>(index)];
}

void AmsLaneFeedOverlay::populate(const AmsBackend* backend) {
    SlotInfo info;
    bool blocked = true;
    hub_reads_filament_ = false;
    hub_distance_mm_ = 0.0f;
    if (backend) {
        info = backend->get_slot_info(slot_);
        const auto lifecycle = get_printer_state().print_state().get_print_lifecycle();
        blocked =
            backend->get_system_info().is_busy() ||
            helix::ui::print_blocks_filament_op(lifecycle, backend->paused_refuses_filament_ops());
        if (const ILaneMove* mover = backend->as<ILaneMove>()) {
            hub_reads_filament_ = mover->hub_holds_filament(slot_) == std::optional<bool>(true);
            hub_distance_mm_ = mover->lane_hub_distance_mm(slot_).value_or(0.0f);
        }
    }
    const std::string lane = AmsContextMenu::lane_label_for(backend, slot_);
    lv_subject_set_string(&lane_subject_, lane.c_str());
    lv_subject_set_color(&color_subject_, lv_color_hex(info.color_rgb));
    sensor_reads_filament_ = slot_presence(info) == std::optional<bool>(true);
    blocked_ = blocked;
    lv_subject_set_int(&state_subject_, sensor_reads_filament_ ? 1 : 0);
    // Load waits for the sensor, and for the same quiet the move itself did.
    lv_subject_set_int(&load_ok_subject_,
                       sensor_reads_filament_ && !blocked && s_flight == 0 ? 1 : 0);
    const float step = step_mm(lv_subject_get_int(&step_subject_));
    const bool in_flight = s_flight != 0;
    lv_subject_set_int(&moving_subject_, in_flight ? 1 : 0);
    const bool retract_ok =
        jog_allowed(sensor_reads_filament_, hub_reads_filament_, hub_distance_mm_, blocked_,
                    in_flight, net_mm_, step, kNetLimitMm, -1);
    const bool feed_ok = jog_allowed(sensor_reads_filament_, hub_reads_filament_, hub_distance_mm_,
                                     blocked_, in_flight, net_mm_, step, kNetLimitMm, 1);
    lv_subject_set_int(&retract_ok_subject_, retract_ok ? 1 : 0);
    lv_subject_set_int(&feed_ok_subject_, feed_ok ? 1 : 0);

    // Say why Feed is withdrawn, in the order the reasons matter.
    const char* prompt =
        lv_tr("Push the filament into the lane, then feed until the load sensor reads it.");
    if (sensor_reads_filament_) {
        prompt = lv_tr("The load sensor reads the filament. Load it, or retract to back it out.");
    } else if (hub_reads_filament_ && !feed_ok && !blocked_ && !in_flight &&
               net_mm_ + step <= kNetLimitMm) {
        prompt = lv_tr("Another lane is loaded. Feed in steps of 20 mm or less.");
    } else if (!blocked_ && !in_flight && net_mm_ + step > kNetLimitMm) {
        prompt = lv_tr("That would pass the 600 mm feed limit. Retract, or use a shorter step.");
    }
    lv_subject_set_string(&prompt_subject_, prompt);
}

void AmsLaneFeedOverlay::refresh() {
    AmsBackend* backend = AmsState::instance().get_backend();
    if (AmsState::instance().backend_generation() != backend_generation_) {
        // The slot number names a lane of the backend the panel opened for.
        auto tok = object_lifetime_.token();
        tok.defer("AmsLaneFeedOverlay::backend_replaced", [this]() { close(); });
        return;
    }
    populate(backend);
}

void AmsLaneFeedOverlay::select_step(int index) {
    lv_subject_set_int(&step_subject_, index);
    refresh();
}

void AmsLaneFeedOverlay::jog(int direction) {
    // Read fresh: the sensor and the busy state move between the last sync and the tap.
    refresh();
    const float step = step_mm(lv_subject_get_int(&step_subject_));
    AmsBackend* backend = AmsState::instance().get_backend();
    if (AmsState::instance().backend_generation() != backend_generation_ ||
        !jog_allowed(sensor_reads_filament_, hub_reads_filament_, hub_distance_mm_, blocked_,
                     s_flight != 0, net_mm_, step, kNetLimitMm, direction)) {
        spdlog::debug("[AmsLaneFeedOverlay] Jog refused: sensor {}, hub {}, blocked {}, in flight "
                      "{}, net {} mm",
                      sensor_reads_filament_, hub_reads_filament_, blocked_, s_flight.load() != 0,
                      net_mm_);
        return;
    }
    ILaneMove* mover = backend ? backend->as<ILaneMove>() : nullptr;
    if (!mover) {
        spdlog::warn("[AmsLaneFeedOverlay] The filament system cannot move a lane");
        return;
    }
    const float mm = direction > 0 ? step : -step;
    spdlog::info("[AmsLaneFeedOverlay] Jog slot {} by {} mm (net {} mm)", slot_, mm, net_mm_ + mm);
    const unsigned id = ++s_next_flight_id;
    s_flight = id;
    net_mm_ += mm;
    // The reply is owed to the machine, not the screen: it lands whether the panel is
    // open, covered or asleep, and leaves a later opening's travel alone.
    auto tok = object_lifetime_.token();
    const unsigned opening = open_id_;
    auto flight = std::make_shared<MoveFlightGuard>(id);
    // Whether the take-back has happened: a request that was never sent fails through
    // the returned error and through the reply callback alike.
    auto taken_back = std::make_shared<bool>(false);
    const AmsError err =
        mover->move_lane(slot_, mm, [tok, this, mm, flight, taken_back, opening](bool moved) {
            // The reply can come on any thread and after the panel is closed: free the
            // next move now, and let the panel redraw if it is still up.
            flight->release();
            tok.defer("AmsLaneFeedOverlay::move_done", [this, mm, moved, taken_back, opening]() {
                if (opening == open_id_ && !moved && !*taken_back) {
                    net_mm_ -= mm; // a refused move travelled nowhere
                    *taken_back = true;
                }
                refresh();
            });
        });
    if (!err) {
        if (!*taken_back) {
            net_mm_ -= mm;
            *taken_back = true;
        }
        flight->release();
        ToastManager::instance().show(ToastSeverity::WARNING, err.user_msg.c_str(), 5000);
    }
    refresh();
}

void AmsLaneFeedOverlay::before_show() {
    ++open_id_;
    net_mm_ = 0.0f;
    backend_generation_ = AmsState::instance().backend_generation();
    // With the hub occupied only short steps feed, so open on the longest one that does.
    const AmsBackend* backend = AmsState::instance().get_backend();
    const ILaneMove* mover = backend ? backend->as<ILaneMove>() : nullptr;
    const bool hub_occupied =
        mover && mover->hub_holds_filament(slot_) == std::optional<bool>(true);
    lv_subject_set_int(&step_subject_, hub_occupied ? kHubOccupiedStepIndex : kDefaultStep);
    refresh();

    // The sensor follows each backend sync while the panel is open; a move's reply
    // is followed by one, which frees the next move.
    auto& ams = AmsState::instance();
    revision_observer_ = observe<int>(
        ams.get_ams_data_revision_subject(), this,
        [](AmsLaneFeedOverlay* self, int) { self->refresh(); }, ams.get_subjects_lifetime());
    backend_observer_ = observe<int>(
        ams.get_backend_count_subject(), this,
        [](AmsLaneFeedOverlay* self, int) { self->refresh(); }, ams.get_subjects_lifetime());
}

void AmsLaneFeedOverlay::on_dismissed() {
    revision_observer_.reset();
    backend_observer_.reset();
}

void AmsLaneFeedOverlay::load() {
    // Read fresh, as a jog does: the button was enabled by the last sync.
    refresh();
    if (AmsState::instance().backend_generation() != backend_generation_ ||
        lv_subject_get_int(&load_ok_subject_) == 0) {
        spdlog::debug("[AmsLaneFeedOverlay] Load refused: sensor {}, blocked {}, in flight {}",
                      sensor_reads_filament_, blocked_, s_flight.load() != 0);
        return;
    }
    spdlog::info("[AmsLaneFeedOverlay] Load requested for slot {}", slot_);
    // Copied first: closing can free the tree this runs from.
    LoadLane run = load_;
    const int slot = slot_;
    close();
    if (run) {
        run(slot);
    }
}

void AmsLaneFeedOverlay::show_for(int slot, LoadLane load) {
    auto& self = get_ams_lane_feed_overlay();
    self.slot_ = slot;
    self.load_ = std::move(load);
    self.show(lv_screen_active());
}

} // namespace helix::ui
