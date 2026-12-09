// SPDX-License-Identifier: GPL-3.0-or-later

#include "tip_forming_runner.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "app_globals.h"
#include "calibration_history_store.h"
#include "config.h"
#include "core/observer_factory.h"
#include "core/temperature_units.h"
#include "display_numbering.h"
#include "filament_database.h"
#include "filament_op_heater.h"
#include "i_moonraker_api.h"
#include "panel_widget_manager.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "temperature_controller.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <utility>

#include "hv/json.hpp"

namespace helix::ui {

namespace {

constexpr const char* kLogTag = "[TipForm]";

constexpr const char* kValueNames[TipFormRunner::kValueRows] = {
    "tip_form_value_0", "tip_form_value_1", "tip_form_value_2", "tip_form_value_3",
    "tip_form_value_4", "tip_form_value_5", "tip_form_value_6"};
constexpr const char* kDetailNames[TipFormRunner::kValueRows] = {
    "tip_form_detail_0", "tip_form_detail_1", "tip_form_detail_2", "tip_form_detail_3",
    "tip_form_detail_4", "tip_form_detail_5", "tip_form_detail_6"};
constexpr const char* kGeometryNames[3] = {"tip_form_geo_0", "tip_form_geo_1", "tip_form_geo_2"};

// Rows of the values card.
constexpr int kRowSpan = 0;
constexpr int kRowStrokes = 1;
constexpr int kRowCoolDown = 2;
constexpr int kRowFirstPull = 3;
constexpr int kRowSlowPull = 4;
constexpr int kRowRamming = 5;
constexpr int kRowDip = 6;

/// Where the hotend choice and measurements are kept, under the printer's settings.
constexpr const char* kSettingsKey = "tip_forming/";
/// The smallest a measurement may be edited down to, in tenths of a mm.
constexpr int kMinMeasureTenths = 5;
constexpr int kMaxMeasureTenths = 800;
/// A floor for the cool-down when the material is not known.
constexpr int kFallbackFloorC = 180;

int tenths(float mm) {
    return static_cast<int>(std::lround(mm * 10.0f));
}

std::string mm_text(float mm) {
    return fmt::format("{:g} mm", std::round(mm * 10.0f) / 10.0f);
}

std::string speed_text(float mm_s) {
    return fmt::format("{:g} mm/s", mm_s);
}

std::string value_row_text(const tip::TipFormValues& v, int row) {
    switch (row) {
    case kRowSpan: {
        const auto span = tip::cooling_span(v);
        return fmt::format(fmt::runtime(lv_tr("{} to {} mm")), span.low_mm, span.high_mm);
    }
    case kRowStrokes:
        return std::to_string(v.cooling_moves);
    case kRowCoolDown:
        return v.toolchange_temp > 0.0f ? units::format_display_temp(v.toolchange_temp)
                                        : std::string(lv_tr("Off"));
    case kRowFirstPull:
        return speed_text(v.unloading_speed_start);
    case kRowSlowPull:
        return speed_text(v.unloading_speed);
    case kRowRamming:
        return v.ramming_volume > 0.0f ? fmt::format("{:g} mm³", v.ramming_volume)
                                       : std::string(lv_tr("Off"));
    case kRowDip:
        return v.use_skinnydip ? mm_text(v.skinnydip_distance) : std::string(lv_tr("Off"));
    default:
        return {};
    }
}

/// A row's earlier value, short enough to sit beside the new one: the band by its
/// bottom, since its length never changes between passes.
std::string was_text(const tip::TipFormValues& v, int row) {
    if (row == kRowSpan) {
        return fmt::format("{:g}", tip::cooling_span(v).low_mm);
    }
    return value_row_text(v, row);
}

/// Why a pass cannot run now, for a screen that has no refusal line of its own.
std::string refusal_text(tip::TipFormRefusal refusal, ITipForming* tf) {
    switch (refusal) {
    case tip::TipFormRefusal::JobHoldsMachine:
        return lv_tr("A print holds the printer.");
    case tip::TipFormRefusal::NotReady:
        return lv_tr("The printer is not ready.");
    case tip::TipFormRefusal::NoTipForming:
        return tf ? tf->tip_forming_unavailable_reason()
                  : std::string(lv_tr("This filament system has no tip forming to tune"));
    case tip::TipFormRefusal::CutterInUse:
        return lv_tr("Unloads cut the filament, so no formed tip comes out to tune.");
    case tip::TipFormRefusal::NoLane:
        return lv_tr("Put the strand back into its lane so the unit loads it, then run the "
                     "pass.");
    case tip::TipFormRefusal::SystemBusy:
        return lv_tr("The filament system is busy. Try again when it is idle.");
    case tip::TipFormRefusal::Ok:
        break;
    }
    return {};
}

int row_of(tip::TipKey key) {
    switch (key) {
    case tip::TipKey::RammingVolume:
        return kRowRamming;
    case tip::TipKey::ToolchangeTemp:
        return kRowCoolDown;
    case tip::TipKey::CoolingTubePosition:
        return kRowSpan;
    case tip::TipKey::CoolingMoves:
        return kRowStrokes;
    case tip::TipKey::UseSkinnydip:
    case tip::TipKey::SkinnydipDistance:
        return kRowDip;
    }
    return -1;
}

std::string shape_advice(tip::TipShape shape, bool at_limit, const std::string& system) {
    if (shape == tip::TipShape::CleanTaper) {
        return lv_tr("A clean taper. Save these values.");
    }
    if (at_limit) {
        return fmt::format(fmt::runtime(lv_tr("No value has room to change for this tip. Save "
                                              "these values, or tune {} by hand.")),
                           system);
    }
    switch (shape) {
    case tip::TipShape::LongHair:
        return lv_tr("A hair is pulled from soft plastic. A skinny dip melts it off.");
    case tip::TipShape::FatRibbed:
        return lv_tr("Ribs mean the cooling strokes run too low, or too much was rammed.");
    case tip::TipShape::Blob:
        return lv_tr("A blob was still molten. More cooling strokes and a cooler cool-down.");
    case tip::TipShape::CleanTaper:
        break;
    }
    return "";
}

/// Every text subject is written through here; the buffer is the subject's own.
template <typename Buf> void set_text(helix::Subject& subject, Buf& /*buf*/, const std::string& t) {
    lv_subject_set_string(&subject, t.c_str());
}

void send_heater_off(const std::string& heater) {
    if (auto* controller = get_temperature_controller()) {
        controller->set_target(heater, 0.0, {.toast = false});
    }
}

} // namespace

TipFormRunner* get_tip_form_runner() {
    return PanelWidgetManager::instance().shared_resource<TipFormRunner>();
}

bool tip_forming_offered() {
    AmsBackend* backend = AmsState::instance().get_backend();
    return backend != nullptr && backend->as<ITipForming>() != nullptr;
}

TipFormRunner::TipFormRunner(PrinterState& state)
    : state_(state), heat_(kLogTag, &send_heater_off) {
    load_geometry();
}

TipFormRunner::~TipFormRunner() {
    if (flow_ && !flow_->ended()) {
        spdlog::info("{} Shutting down mid-tune: values and form_tip put back", kLogTag);
        apply(flow_->abandon());
    }
    cancel_settle_timer();
    cancel_owed_timer();
    owed_conn_observer_.reset();
    owed_klippy_observer_.reset();
    ready_observer_.reset();
    watch(false);
    holds_.release();
    lifetime_.invalidate();
    if (subjects_initialized_) {
        subjects_initialized_ = false;
        subjects_.deinit_all();
    }
}

void TipFormRunner::before_disconnect() {
    if (flow_ && !flow_->ended()) {
        spdlog::info("{} Disconnecting mid-tune: values and form_tip put back", kLogTag);
        apply(flow_->abandon());
        publish();
    }
    cancel_settle_timer();
    watch(false);
    if (owed_) {
        spdlog::warn("{} Leaving this printer with tip forming still owed back", kLogTag);
    }
    drop_owed();
    ready_observer_.reset();
    heat_.before_disconnect();
}

void TipFormRunner::init_subjects() {
    if (subjects_initialized_) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(stage_, 0, "tip_form_stage", subjects_);
    UI_MANAGED_SUBJECT_INT(refusal_, 0, "tip_form_refusal", subjects_);
    UI_MANAGED_SUBJECT_INT(pass_, 0, "tip_form_pass", subjects_);
    UI_MANAGED_SUBJECT_INT(hotend_subject_, 0, "tip_form_hotend", subjects_);
    UI_MANAGED_SUBJECT_INT(value_hl_, -1, "tip_form_value_hl", subjects_);
    UI_MANAGED_SUBJECT_INT(needs_clear_, 0, "tip_form_needs_clear", subjects_);
    UI_MANAGED_SUBJECT_INT(zone_block_, 0, "tip_form_zone_block", subjects_);
    UI_MANAGED_SUBJECT_INT(zone_sink_bottom_, 0, "tip_form_zone_sink_bottom", subjects_);
    UI_MANAGED_SUBJECT_INT(zone_sink_top_, 0, "tip_form_zone_sink_top", subjects_);
    UI_MANAGED_SUBJECT_INT(span_low_, 0, "tip_form_span_low", subjects_);
    UI_MANAGED_SUBJECT_INT(span_high_, 0, "tip_form_span_high", subjects_);
    UI_MANAGED_SUBJECT_STRING(lane_text_, lane_text_buf_, "", "tip_form_lane_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(temp_text_, temp_text_buf_, "", "tip_form_temp_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(pass_text_, pass_text_buf_, "", "tip_form_pass_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(change_text_, change_text_buf_, "", "tip_form_change_text",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(error_text_, error_text_buf_, "", "tip_form_error", subjects_);
    UI_MANAGED_SUBJECT_STRING(reason_text_, reason_text_buf_, "", "tip_form_reason", subjects_);
    UI_MANAGED_SUBJECT_STRING(clear_text_, clear_text_buf_, "", "tip_form_clear_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(heats_text_, heats_text_buf_, "", "tip_form_heats_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(saving_text_, saving_text_buf_, "", "tip_form_saving_text",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(saved_text_, saved_text_buf_, "", "tip_form_saved_text", subjects_);
    for (int i = 0; i < kValueRows; ++i) {
        UI_MANAGED_SUBJECT_STRING_N(values_[i], value_bufs_[i].data(), value_bufs_[i].size(), "",
                                    kValueNames[i], subjects_);
        UI_MANAGED_SUBJECT_STRING_N(details_[i], detail_bufs_[i].data(), detail_bufs_[i].size(), "",
                                    kDetailNames[i], subjects_);
    }
    for (int i = 0; i < 3; ++i) {
        UI_MANAGED_SUBJECT_STRING_N(geometry_[i], geometry_bufs_[i].data(),
                                    geometry_bufs_[i].size(), "", kGeometryNames[i], subjects_);
    }
    subjects_initialized_ = true;
    publish_setup();
}

AmsBackend* TipFormRunner::backend() const {
    return backend_override_ ? backend_override_ : AmsState::instance().get_backend();
}

ITipForming* TipFormRunner::control() const {
    AmsBackend* b = backend();
    return b ? b->as<ITipForming>() : nullptr;
}

int TipFormRunner::loaded_slot() const {
    AmsBackend* b = backend();
    if (!b || b->is_bypass_active() || !b->is_filament_loaded()) {
        return -1;
    }
    return b->get_system_info().current_slot;
}

bool TipFormRunner::lane_has_filament(int slot) const {
    AmsBackend* b = backend();
    if (!b || slot < 0 || slot >= b->get_system_info().total_slots) {
        return false;
    }
    const SlotStatus status = b->get_slot_info(slot).status;
    return status == SlotStatus::AVAILABLE || status == SlotStatus::LOADED ||
           status == SlotStatus::FROM_BUFFER;
}

bool TipFormRunner::running() const {
    return flow_ && !flow_->ended() && (flow_->pass() > 0 || flow_->waiting());
}

void TipFormRunner::reset_flow() {
    cancel_settle_timer();
    ++step_gen_; // an answer still on its way belongs to the flow going away
    ++tune_gen_;
    watch(false);
    flow_.reset();
}

tip::TipFormRefusal TipFormRunner::can_start() const {
    ITipForming* tf = control();
    const bool tunable = tf != nullptr && tf->tip_forming_unavailable_reason().empty();
    AmsBackend* b = backend();
    const bool busy = b != nullptr && ams_action_holds_system(b->get_system_info().action);
    return tip::tip_form_refusal(
        state_.print_state().get_print_lifecycle(), printer_reachable(state_), tunable,
        tf != nullptr && tf->tip_forming_cutter_on(), lane_has_filament(slot_), busy);
}

void TipFormRunner::prepare_setup() {
    watch_ready();
    if (running()) {
        publish();
        return;
    }
    reset_flow();
    AmsBackend* b = backend();
    // The lane in the toolhead, else the first lane holding filament.
    slot_ = -1;
    if (const int loaded = loaded_slot(); loaded >= 0 && lane_has_filament(loaded)) {
        slot_ = loaded;
    } else if (b) {
        const int total = b->get_system_info().total_slots;
        for (int i = 0; i < total && slot_ < 0; ++i) {
            if (lane_has_filament(i)) {
                slot_ = i;
            }
        }
    }
    refresh_setup();
}

void TipFormRunner::watch_ready() {
    if (ready_observer_) {
        return;
    }
    last_klippy_state_ = -1;
    ready_observer_ = observe<int>(
        state_.network_state().get_klippy_state_subject(), this,
        [](TipFormRunner* self, int klippy) { self->on_klippy_state(klippy); },
        state_.get_subjects_lifetime());
}

void TipFormRunner::on_klippy_state(int klippy) {
    constexpr int kReady = static_cast<int>(KlippyState::READY);
    const bool became_ready =
        last_klippy_state_ != -1 && last_klippy_state_ != kReady && klippy == kReady;
    last_klippy_state_ = klippy;
    ITipForming* tf = control();
    if (!became_ready || running() || !tf) {
        return;
    }
    // A restart may have brought a changed config: Setup shows what it runs now.
    auto tok = lifetime_.token();
    tf->refresh_tip_forming([this, tok]() {
        tok.defer("TipFormRunner::ready_refreshed", [this]() {
            if (!running()) {
                reset_flow();
                refresh_setup();
            }
        });
    });
}

void TipFormRunner::refresh_setup() {
    ITipForming* tf = control();
    loaded_ = tf ? tf->tip_forming_values() : tip::TipFormValues{};
    form_tip_on_ = tf != nullptr && tf->tip_forming_enabled();

    // The temperature the firmware heats this lane to, as far as the screen knows.
    print_temp_c_ = 0;
    min_temp_c_ = 0;
    std::string material;
    if (AmsBackend* b = backend(); b && slot_ >= 0) {
        const SlotInfo info = b->get_slot_info(slot_);
        material = info.material;
        print_temp_c_ = info.nozzle_temp_recommended;
        min_temp_c_ = info.nozzle_temp_min;
        if (const auto m = filament::find_material(material)) {
            if (print_temp_c_ <= 0) {
                print_temp_c_ = (m->nozzle_min + m->nozzle_max) / 2;
            }
            if (min_temp_c_ <= 0) {
                min_temp_c_ = m->nozzle_min;
            }
        }
    }
    if (min_temp_c_ <= 0) {
        min_temp_c_ = kFallbackFloorC;
    }

    const tip::HotendGeometry g =
        hotend_ == TipHotendChoice::Profile ? tip::hotend_profiles().front().geometry : measured_;
    suggested_ = loaded_;
    if (const auto zones = tip::hotend_zones(g)) {
        suggested_ = tip::suggest(*zones, print_temp_c_, loaded_);
        if (print_temp_c_ <= 0) {
            suggested_.toolchange_temp = loaded_.toolchange_temp;
        } else {
            // Never below what the material prints at.
            suggested_.toolchange_temp =
                std::max(suggested_.toolchange_temp, static_cast<float>(min_temp_c_));
        }
    }

    if (!subjects_initialized_) {
        return;
    }
    const std::string lane =
        slot_ >= 0
            ? (material.empty()
                   ? fmt::format(fmt::runtime(lv_tr("Lane {}")), lane_number(slot_))
                   : fmt::format(fmt::runtime(lv_tr("Lane {} · {}")), lane_number(slot_), material))
            : std::string(lv_tr("No lane holds filament"));
    set_text(lane_text_, lane_text_buf_, lane);
    set_text(temp_text_, temp_text_buf_,
             print_temp_c_ > 0 ? units::format_display_temp(print_temp_c_) : std::string("?"));
    set_text(reason_text_, reason_text_buf_,
             tf ? tf->tip_forming_unavailable_reason()
                : std::string(lv_tr("This filament system has no tip forming to tune")));
    // The system and its file by the names the user knows them.
    system_name_ = tf ? tf->tip_forming_system_name() : std::string();
    const std::string file = tf ? tf->tip_forming_config_file() : std::string();
    set_text(heats_text_, heats_text_buf_,
             fmt::format(fmt::runtime(lv_tr("{} heats this lane to about")), system_name_));
    set_text(saving_text_, saving_text_buf_,
             fmt::format(fmt::runtime(lv_tr("Saving to {}")), file));
    set_text(saved_text_, saved_text_buf_,
             fmt::format(fmt::runtime(lv_tr("{} holds these values, and they run from the "
                                            "next unload.")),
                         file));
    publish_setup();
    publish();
}

void TipFormRunner::select_lane(int step) {
    if (running()) {
        return;
    }
    AmsBackend* b = backend();
    const int total = b ? b->get_system_info().total_slots : 0;
    if (total <= 0) {
        return;
    }
    int next = slot_;
    for (int i = 0; i < total; ++i) {
        next = ((next + (step < 0 ? -1 : 1)) % total + total) % total;
        if (lane_has_filament(next)) {
            slot_ = next;
            break;
        }
    }
    reset_flow();
    refresh_setup();
}

void TipFormRunner::select_hotend(TipHotendChoice choice) {
    if (running()) {
        return;
    }
    hotend_ = choice;
    save_geometry();
    reset_flow();
    refresh_setup();
}

void TipFormRunner::adjust_geometry(TipGeometryField field, int delta_tenths_mm) {
    if (running() || hotend_ != TipHotendChoice::Measured) {
        return;
    }
    float* target = nullptr;
    switch (field) {
    case TipGeometryField::NozzleToBlockTop:
        target = &measured_.nozzle_to_block_top_mm;
        break;
    case TipGeometryField::BlockTopToSinkTop:
        target = &measured_.block_top_to_sink_top_mm;
        break;
    case TipGeometryField::Heatsink:
        target = &measured_.heatsink_mm;
        break;
    }
    if (!target) {
        return;
    }
    const int next =
        std::clamp(tenths(*target) + delta_tenths_mm, kMinMeasureTenths, kMaxMeasureTenths);
    *target = static_cast<float>(next) / 10.0f;
    save_geometry();
    reset_flow();
    refresh_setup();
}

void TipFormRunner::load_geometry() {
    measured_ = tip::hotend_profiles().front().geometry;
    Config* cfg = Config::get_instance();
    if (!cfg) {
        return;
    }
    const std::string base = cfg->df() + kSettingsKey;
    hotend_ = cfg->get<std::string>(base + "hotend", "") == tip::kCustomHotendId
                  ? TipHotendChoice::Measured
                  : TipHotendChoice::Profile;
    measured_.nozzle_to_block_top_mm = static_cast<float>(
        cfg->get<double>(base + "nozzle_to_block_top", measured_.nozzle_to_block_top_mm));
    measured_.block_top_to_sink_top_mm = static_cast<float>(
        cfg->get<double>(base + "block_top_to_sink_top", measured_.block_top_to_sink_top_mm));
    measured_.heatsink_mm =
        static_cast<float>(cfg->get<double>(base + "heatsink", measured_.heatsink_mm));
}

void TipFormRunner::save_geometry() const {
    Config* cfg = Config::get_instance();
    if (!cfg) {
        return;
    }
    const std::string base = cfg->df() + kSettingsKey;
    cfg->set<std::string>(base + "hotend", hotend_ == TipHotendChoice::Measured
                                               ? tip::kCustomHotendId
                                               : tip::hotend_profiles().front().id);
    cfg->set<double>(base + "nozzle_to_block_top", measured_.nozzle_to_block_top_mm);
    cfg->set<double>(base + "block_top_to_sink_top", measured_.block_top_to_sink_top_mm);
    cfg->set<double>(base + "heatsink", measured_.heatsink_mm);
    cfg->save();
}

tip::TipFormRefusal TipFormRunner::start() {
    // What the firmware runs now, not what Setup read when it opened.
    if (!running()) {
        reset_flow();
        refresh_setup();
    }
    const tip::TipFormRefusal refusal = can_start();
    if (subjects_initialized_) {
        lv_subject_set_int(&refusal_, static_cast<int>(refusal));
    }
    if (refusal != tip::TipFormRefusal::Ok) {
        spdlog::info("{} Start refused ({})", kLogTag, static_cast<int>(refusal));
        return refusal;
    }
    const tip::HotendGeometry g =
        hotend_ == TipHotendChoice::Profile ? tip::hotend_profiles().front().geometry : measured_;
    const auto zones = tip::hotend_zones(g);
    if (!zones) {
        return tip::TipFormRefusal::NoTipForming;
    }
    if (!flow_ || flow_->ended()) {
        tip::TipFormSetup setup;
        setup.slot = slot_;
        setup.print_temp_c = print_temp_c_;
        setup.min_temp_c = min_temp_c_;
        setup.zones = *zones;
        setup.loaded = loaded_;
        setup.first = suggested_;
        setup.form_tip_on = form_tip_on_;
        flow_.emplace(std::move(setup));
        watch(true);
    }
    apply(flow_->start_pass());
    publish();
    return tip::TipFormRefusal::Ok;
}

void TipFormRunner::retry() {
    if (flow_) {
        apply(flow_->start_pass());
        publish();
    }
}

void TipFormRunner::confirm() {
    if (!flow_ || flow_->stage() != tip::TipFormStage::Confirm) {
        return;
    }
    // The printer may have changed since the confirm was drawn.
    const tip::TipFormRefusal refusal = can_start();
    if (refusal != tip::TipFormRefusal::Ok) {
        spdlog::info("{} Confirm refused ({})", kLogTag, static_cast<int>(refusal));
        lv_subject_set_int(&refusal_, static_cast<int>(refusal));
        apply(flow_->refused(refusal_text(refusal, control())));
        publish();
        return;
    }
    // The pass sends its own values, and the tune's exit puts the firmware's back: a
    // restore owed from a dropped link would land on top of them.
    drop_owed();
    own_heat();
    apply(flow_->confirmed(loaded_slot()));
    publish();
}

void TipFormRunner::back() {
    if (flow_) {
        apply(flow_->back());
        publish();
    }
}

void TipFormRunner::judge(tip::TipShape shape) {
    if (flow_) {
        apply(flow_->judged(shape));
        publish();
    }
}

void TipFormRunner::try_again() {
    if (flow_) {
        apply(flow_->try_again());
        publish();
    }
}

void TipFormRunner::save(bool turn_form_tip_on) {
    if (flow_) {
        drop_owed(); // the save sends the values it keeps
        apply(flow_->save(turn_form_tip_on));
        publish();
    }
}

void TipFormRunner::leave() {
    if (!flow_) {
        return;
    }
    apply(flow_->leave());
    if (flow_->ended()) {
        cancel_settle_timer();
        watch(false);
    }
    publish();
}

void TipFormRunner::own_heat() {
    auto& temps = state_.temperature_state();
    const std::string& heater = temps.active_extruder_name();
    if (heater.empty() || heat_.owns(heater)) {
        return;
    }
    lv_subject_t* target = temps.get_extruder_target_subject(heater);
    // Only a nozzle that was off is the tune's to turn off again.
    if (target && lv_subject_get_int(target) == 0) {
        heat_.own(heater, 0);
        heat_.let_firmware_set(heater);
    }
}

void TipFormRunner::apply(const tip::TipFormActions& a) {
    if (a.empty()) {
        return;
    }
    ITipForming* tf = control();
    if (tf) {
        // What the tune sends to try values: a refusal stops the tune. What it sends to
        // put them back is only logged, since nothing is left to stop.
        const uint32_t gen = tune_gen_;
        auto tok = lifetime_.token();
        auto stop_on_refusal = [this, tok, gen](bool ok, const std::string& error) {
            if (ok) {
                return;
            }
            tok.defer("TipFormRunner::command_refused",
                      [this, gen, error]() { command_refused(gen, error); });
        };
        auto log_only = [](bool ok, const std::string& error) {
            if (!ok) {
                spdlog::warn("{} Putting tip forming back was refused: {}", kLogTag, error);
            }
        };
        if (a.apply && flow_) {
            tf->apply_tip_forming(flow_->values(), stop_on_refusal);
        }
        if (a.apply_loaded && flow_) {
            tf->apply_tip_forming(flow_->setup().loaded, log_only);
        }
        if (a.form_tip >= 0) {
            tf->set_tip_forming_enabled(a.form_tip == 1, a.form_tip == 1
                                                             ? ITipForming::Done(stop_on_refusal)
                                                             : ITipForming::Done(log_only));
        }
    }
    if (a.record) {
        record_history();
    }
    if (a.release_heat) {
        heat_.turn_off();
    }
    if (a.save && flow_) {
        if (!tf) {
            apply(flow_->save_finished(false, lv_tr("The filament system went away")));
            return;
        }
        const uint32_t gen = ++step_gen_;
        auto tok = lifetime_.token();
        tf->save_tip_forming(flow_->values(), a.save_form_tip_on,
                             [this, tok, gen](bool ok, const std::string& error) {
                                 tok.defer("TipFormRunner::save_done", [this, gen, ok, error]() {
                                     if (gen != step_gen_ || !flow_) {
                                         return;
                                     }
                                     if (ok) {
                                         drop_owed(); // a restore now would undo the save
                                     }
                                     apply(flow_->save_finished(ok, error));
                                     if (flow_->ended()) {
                                         watch(false);
                                     }
                                     publish();
                                 });
                             });
    }
    if (a.clear_slot >= 0) {
        run_step(ITipForming::Step::Unload, a.clear_slot, Expect::Unloaded);
    } else if (a.load_slot >= 0) {
        run_step(ITipForming::Step::Load, a.load_slot, Expect::Loaded);
    } else if (a.unload_slot >= 0) {
        run_step(ITipForming::Step::Unload, a.unload_slot, Expect::Unloaded);
    } else if (a.eject_slot >= 0) {
        run_step(ITipForming::Step::Eject, a.eject_slot, Expect::Nothing);
    }
}

void TipFormRunner::record_history() const {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api || !flow_) {
        return;
    }
    nlohmann::json values = nlohmann::json::object();
    for (const auto& [key, text] : tip::config_lines(flow_->values(), tip::TipFormValues{})) {
        values[key] = text;
    }
    calibration::CalibrationHistory::instance().record(*api, "tip_forming", "", values);
}

void TipFormRunner::run_step(ITipForming::Step step, int slot, Expect expect) {
    ITipForming* tf = control();
    if (!flow_) {
        return;
    }
    // The last look before the machine moves.
    if (job_holds_machine(state_.print_state().get_print_lifecycle())) {
        apply(flow_->interrupted(lv_tr("A print holds the printer")));
        publish();
        return;
    }
    if (!tf) {
        apply(flow_->op_finished(false, lv_tr("The filament system went away")));
        publish();
        return;
    }
    const uint32_t gen = ++step_gen_;
    auto tok = lifetime_.token();
    tf->run_tip_forming_step(step, slot,
                             [this, tok, gen, expect, slot](bool ok, const std::string& error) {
                                 tok.defer("TipFormRunner::step_done",
                                           [=]() { step_answered(gen, ok, error, expect, slot); });
                             });
}

bool TipFormRunner::settled(Expect expect, int slot) const {
    switch (expect) {
    case Expect::Nothing:
        return true;
    case Expect::Loaded:
        return loaded_slot() == slot;
    case Expect::Unloaded:
        return loaded_slot() < 0;
    }
    return true;
}

void TipFormRunner::step_answered(uint32_t gen, bool ok, const std::string& error, Expect expect,
                                  int slot) {
    if (gen != step_gen_ || !flow_ || !flow_->busy()) {
        return;
    }
    if (!ok || settled(expect, slot)) {
        finish_step(ok, error);
        return;
    }
    // The firmware has answered; its status may land a frame or a few seconds later.
    settle_expect_ = expect;
    settle_slot_ = slot;
    settle_waited_ms_ = 0;
    cancel_settle_timer();
    // TIMER_DTOR_OK: cancelled in the destructor through cancel_settle_timer().
    settle_timer_ = lv_timer_create(
        [](lv_timer_t* t) {
            auto* self = static_cast<TipFormRunner*>(lv_timer_get_user_data(t));
            self->settle_waited_ms_ += kSettlePollMs;
            if (self->settled(self->settle_expect_, self->settle_slot_)) {
                self->cancel_settle_timer();
                self->finish_step(true, {});
            } else if (self->settle_waited_ms_ >= kSettleTimeoutMs) {
                self->cancel_settle_timer();
                self->finish_step(false, self->settle_expect_ == Expect::Loaded
                                             ? lv_tr("The lane did not reach the toolhead")
                                             : lv_tr("The filament did not leave the toolhead"));
            }
        },
        kSettlePollMs, this);
}

void TipFormRunner::finish_step(bool ok, const std::string& error) {
    if (!flow_) {
        return;
    }
    apply(flow_->op_finished(ok, error));
    if (flow_->ended()) {
        watch(false);
    }
    publish();
}

void TipFormRunner::cancel_settle_timer() {
    lv_timer_cancel_safe(settle_timer_);
    settle_timer_ = nullptr;
}

void TipFormRunner::watch(bool on) {
    lifecycle_observer_.reset();
    klippy_observer_.reset();
    connection_observer_.reset();
    if (!on) {
        return;
    }
    const SubjectLifetime life = state_.get_subjects_lifetime();
    lifecycle_observer_ = observe<int>(
        state_.print_state().get_print_lifecycle_subject(), this,
        [](TipFormRunner* self, int) { self->on_printer_state(); }, life);
    klippy_observer_ = observe<int>(
        state_.network_state().get_klippy_state_subject(), this,
        [](TipFormRunner* self, int) { self->on_printer_state(); }, life);
    connection_observer_ = observe<int>(
        state_.network_state().get_printer_connection_state_subject(), this,
        [](TipFormRunner* self, int) { self->on_printer_state(); }, life);
}

void TipFormRunner::stop_waiting_on_step() {
    if (flow_ && flow_->busy()) {
        cancel_settle_timer();
        ++step_gen_;
    }
}

void TipFormRunner::on_printer_state() {
    if (!flow_ || flow_->ended()) {
        return;
    }
    constexpr int kPrinterConnected = 2;
    auto& net = state_.network_state();
    const bool connected =
        lv_subject_get_int(net.get_printer_connection_state_subject()) == kPrinterConnected;
    if (job_holds_machine(state_.print_state().get_print_lifecycle())) {
        stop_waiting_on_step();
        apply(flow_->interrupted(lv_tr("A print started")));
        publish();
    } else if (!connected) {
        // Klipper may still run the trial values: owe their undoing to the reconnect. A
        // save under way keeps its values, so it owes nothing.
        if (flow_->stage() != tip::TipFormStage::Saving) {
            owe(flow_->owed_restore());
        }
        stop_waiting_on_step();
        apply(flow_->interrupted(lv_tr("The printer stopped answering"),
                                 /*firmware_restarted=*/true));
        publish();
    } else if (lv_subject_get_int(net.get_klippy_state_subject()) !=
               static_cast<int>(KlippyState::READY)) {
        // A restart has put the firmware's own values back, and nothing can be sent. An
        // owed restore stays: sending it again after READY is harmless.
        stop_waiting_on_step();
        apply(flow_->interrupted(lv_tr("The printer stopped answering"),
                                 /*firmware_restarted=*/true));
        publish();
    }
}

void TipFormRunner::owe(const tip::TipFormActions& owed) {
    if (!owed.apply_loaded && owed.form_tip != 0) {
        return;
    }
    if (!owed_) {
        owed_ = OwedRestore{false, false};
    }
    owed_->values = owed_->values || owed.apply_loaded;
    owed_->form_tip_off = owed_->form_tip_off || owed.form_tip == 0;
    spdlog::info("{} Link lost: owing tip forming back (values {}, form_tip {})", kLogTag,
                 owed_->values, owed_->form_tip_off);
    const SubjectLifetime life = state_.get_subjects_lifetime();
    auto& net = state_.network_state();
    owed_conn_observer_ = observe<int>(
        net.get_printer_connection_state_subject(), this,
        [](TipFormRunner* self, int) { self->on_owed_link(); }, life);
    owed_klippy_observer_ = observe<int>(
        net.get_klippy_state_subject(), this,
        [](TipFormRunner* self, int) { self->on_owed_link(); }, life);
}

void TipFormRunner::drop_owed() {
    owed_.reset();
    cancel_owed_timer();
    owed_conn_observer_.reset();
    owed_klippy_observer_.reset();
}

void TipFormRunner::cancel_owed_timer() {
    lv_timer_cancel_safe(owed_timer_);
    owed_timer_ = nullptr;
}

void TipFormRunner::on_owed_link() {
    if (!owed_) {
        return;
    }
    if (!printer_reachable(state_)) {
        cancel_owed_timer();
        return;
    }
    if (owed_timer_) {
        return;
    }
    // The first status after a reconnect lands within this; then the values are read
    // again before anything is sent.
    // TIMER_DTOR_OK: cancelled in the destructor through cancel_owed_timer().
    owed_timer_ = lv_timer_create(
        [](lv_timer_t* t) {
            auto* self = static_cast<TipFormRunner*>(lv_timer_get_user_data(t));
            self->cancel_owed_timer();
            self->settle_owed();
        },
        kOwedSettleMs, this);
    lv_timer_set_repeat_count(owed_timer_, 1);
}

void TipFormRunner::settle_owed() {
    ITipForming* tf = control();
    if (!owed_ || !printer_reachable(state_)) {
        return;
    }
    if (!tf) {
        drop_owed();
        return;
    }
    auto tok = lifetime_.token();
    tf->refresh_tip_forming(
        [this, tok]() { tok.defer("TipFormRunner::owed_refreshed", [this]() { send_owed(); }); });
}

void TipFormRunner::send_owed() {
    ITipForming* tf = control();
    if (!owed_ || !tf || !printer_reachable(state_)) {
        return;
    }
    auto log_only = [](bool ok, const std::string& error) {
        if (!ok) {
            spdlog::warn("{} Putting tip forming back after the reconnect was refused: {}", kLogTag,
                         error);
        }
    };
    spdlog::info("{} Reconnected: putting tip forming back", kLogTag);
    // The firmware's values as read just now, not as the tune started with them.
    if (owed_->values) {
        tf->apply_tip_forming(tf->tip_forming_values(), log_only);
    }
    if (owed_->form_tip_off) {
        tf->set_tip_forming_enabled(tf->tip_forming_enabled_in_config(), log_only);
    }
    drop_owed();
}

void TipFormRunner::command_refused(uint32_t gen, const std::string& error) {
    if (gen != tune_gen_ || !flow_ || flow_->ended()) {
        return;
    }
    stop_waiting_on_step();
    apply(flow_->interrupted(error));
    publish();
}

void TipFormRunner::publish_setup() {
    if (!subjects_initialized_) {
        return;
    }
    lv_subject_set_int(&hotend_subject_, static_cast<int>(hotend_));
    set_text(geometry_[0], geometry_bufs_[0], mm_text(measured_.nozzle_to_block_top_mm));
    set_text(geometry_[1], geometry_bufs_[1], mm_text(measured_.block_top_to_sink_top_mm));
    set_text(geometry_[2], geometry_bufs_[2], mm_text(measured_.heatsink_mm));
    lv_subject_set_int(&refusal_, static_cast<int>(can_start()));
}

void TipFormRunner::publish() {
    if (!subjects_initialized_) {
        return;
    }
    const tip::TipFormStage stage =
        flow_ && !flow_->ended() ? flow_->stage() : tip::TipFormStage::Setup;
    lv_subject_set_int(&stage_, static_cast<int>(stage));
    const int pass = flow_ ? flow_->pass() : 0;
    lv_subject_set_int(&pass_, pass);
    set_text(pass_text_, pass_text_buf_,
             fmt::format(fmt::runtime(lv_tr("Pass {}")), std::max(pass, 1)));

    // The values the card shows: the next pass's on Result, else the current ones.
    const bool result = stage == tip::TipFormStage::Result;
    const tip::TipFormValues& shown =
        !flow_ || flow_->ended() ? suggested_
                                 : (result ? flow_->last_adjustment().next : flow_->next_values());
    int hl = -1;
    std::array<bool, kValueRows> changed{};
    if (result) {
        for (const auto& c : flow_->last_adjustment().changes) {
            const int row = row_of(c.key);
            if (row >= 0) {
                changed[row] = true;
                hl = hl < 0 ? row : hl;
            }
        }
    }
    for (int i = 0; i < kValueRows; ++i) {
        set_text(values_[i], value_bufs_[i], value_row_text(shown, i));
        set_text(details_[i], detail_bufs_[i],
                 changed[i]
                     ? fmt::format(fmt::runtime(lv_tr("was {}")), was_text(flow_->values(), i))
                     : std::string());
    }
    lv_subject_set_int(&value_hl_, hl);

    // The side view's zones and cooling span, in tenths of a mm above the nozzle tip.
    const tip::HotendGeometry g =
        hotend_ == TipHotendChoice::Profile ? tip::hotend_profiles().front().geometry : measured_;
    const auto zones = tip::hotend_zones(g);
    const auto span = tip::cooling_span(shown);
    lv_subject_set_int(&zone_block_, zones ? tenths(zones->block_top_mm) : 0);
    lv_subject_set_int(&zone_sink_bottom_, zones ? tenths(zones->sink_bottom_mm) : 0);
    lv_subject_set_int(&zone_sink_top_, zones ? tenths(zones->sink_top_mm) : 0);
    lv_subject_set_int(&span_low_, tenths(span.low_mm));
    lv_subject_set_int(&span_high_, tenths(span.high_mm));

    set_text(
        change_text_, change_text_buf_,
        flow_ && (result || stage == tip::TipFormStage::Saving)
            ? shape_advice(flow_->last_shape(), flow_->last_adjustment().at_limit, system_name_)
            : std::string());
    set_text(error_text_, error_text_buf_, flow_ ? flow_->error() : std::string());

    const int other = loaded_slot();
    const bool needs_clear = stage == tip::TipFormStage::Confirm && other >= 0 && other != slot_;
    lv_subject_set_int(&needs_clear_, needs_clear ? 1 : 0);
    set_text(
        clear_text_, clear_text_buf_,
        needs_clear
            ? fmt::format(fmt::runtime(lv_tr("Unload lane {} with its own tip values")), other + 1)
            : std::string());

    // The E-stop shows while the machine moves; the screen stays up while hands work.
    const bool busy = flow_ && !flow_->ended() && flow_->busy();
    const bool hands = stage == tip::TipFormStage::Judge;
    holds_.apply({.machine_busy = busy, .hands_on = hands});
}

} // namespace helix::ui
