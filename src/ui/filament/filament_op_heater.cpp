// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "filament_op_heater.h"

#include "ui_error_reporting.h"
#include "ui_temperature_utils.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "app_constants.h"
#include "app_globals.h"
#include "config.h"
#include "core/observer_factory.h"
#include "core/temperature_units.h"
#include "core/timer_guard.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "panel_widget_manager.h"
#include "post_op_cooldown_manager.h"
#include "print_control_buttons.h"
#include "print_lifecycle_state.h"
#include "printer_cache_registry.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "safety_settings_manager.h"
#include "temperature_controller.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace helix::ui {

const char* filament_heat_op_name(FilamentHeatOp op) {
    switch (op) {
    case FilamentHeatOp::Load:
        return "load";
    case FilamentHeatOp::Unload:
        return "unload";
    case FilamentHeatOp::Purge:
        return "purge";
    case FilamentHeatOp::Extrude:
        return "extrude";
    case FilamentHeatOp::Retract:
        return "retract";
    }
    return "filament op";
}

PreheatDecision decide_preheat(const PreheatInputs& in) {
    const int floor = in.floor_c;

    if (in.honor_live_target && in.target_c > 0 &&
        preheat_reached(in.current_c, in.target_c, floor)) {
        return {};
    }
    const int required = filament_op_nozzle_temp(in.material_c.value_or(floor), in.held_c);
    if (preheat_reached(in.current_c, required, floor)) {
        return {};
    }

    int send = in.material_c.value_or(app_constants::ams::kDefaultLoadPreheatTemp);
    send = std::max(send, floor);
    int wait = filament_op_nozzle_temp(send, in.held_c);
    if (in.ceiling_c > 0) {
        send = std::min(send, in.ceiling_c);
        wait = std::min(wait, in.ceiling_c);
    }
    return {true, send, wait};
}

bool preheat_reached(int current_c, int wait_c, int floor_c) {
    return current_c >= std::max(wait_c - kPreheatMarginC, floor_c);
}

bool printer_reachable(PrinterState& state) {
    constexpr int kPrinterConnected = 2;
    auto& net = state.network_state();
    return lv_subject_get_int(net.get_printer_connection_state_subject()) == kPrinterConnected &&
           lv_subject_get_int(net.get_klippy_state_subject()) ==
               static_cast<int>(KlippyState::READY);
}

FilamentOpHeater* get_filament_op_heater() {
    return PanelWidgetManager::instance().shared_resource<FilamentOpHeater>();
}

PreheatSkip preheat_skip_reason_unplanned() {
    return SafetySettingsManager::instance().get_allow_cold_extrude() ? PreheatSkip::UserOverride
                                                                      : PreheatSkip::None;
}

std::optional<PreheatTarget> preheat_material_for_slot(int slot) {
    AmsBackend* backend = AmsState::instance().get_backend();
    SlotInfo info;
    const SlotInfo* info_ptr = nullptr;
    if (backend && slot >= 0) {
        info = backend->get_slot_info(slot);
        info_ptr = &info;
    }
    const auto ext = AmsState::instance().get_external_spool_info();
    return resolve_load_preheat_material(slot, info_ptr, ext ? &*ext : nullptr);
}

FilamentHeatOp heat_op_for(FilamentMacroOp op) {
    switch (op) {
    case FilamentMacroOp::Load:
        return FilamentHeatOp::Load;
    case FilamentMacroOp::Unload:
        return FilamentHeatOp::Unload;
    case FilamentMacroOp::Purge:
        return FilamentHeatOp::Purge;
    }
    return FilamentHeatOp::Load;
}

std::optional<PreheatTarget> preheat_material_for_op(FilamentHeatOp op, int slot,
                                                     const std::optional<PreheatTarget>& fallback) {
    if (auto* heater = get_filament_op_heater()) {
        return heater->material_for_op(op, slot, fallback);
    }
    if (auto lane = preheat_material_for_slot(slot)) {
        return lane;
    }
    return fallback;
}

namespace {

bool is_terminal(int action) {
    return action == static_cast<int>(AmsAction::IDLE) ||
           action == static_cast<int>(AmsAction::ERROR);
}

/// Ops that push what is already in the melt zone rather than move a spool.
bool works_the_melt_zone(FilamentHeatOp op) {
    return op == FilamentHeatOp::Purge || op == FilamentHeatOp::Extrude ||
           op == FilamentHeatOp::Retract;
}

constexpr uint32_t kDeadlineCheckMs = 1000;

} // namespace

namespace {
constexpr const char* kNozzleMaterialsKey = "filament/nozzle_materials";
/// Tickets kept for ops whose end was never reported (a preheat that ended unrun).
constexpr size_t kMaxMaterialOps = 8;
} // namespace

FilamentOpHeater::MaterialStore FilamentOpHeater::config_material_store() {
    MaterialStore store;
    store.load = []() {
        Config* config = Config::get_instance();
        return config ? config->get<std::string>(config->df() + kNozzleMaterialsKey, "")
                      : std::string();
    };
    store.save = [](const std::string& text) {
        if (Config* config = Config::get_instance()) {
            config->set<std::string>(config->df() + kNozzleMaterialsKey, text);
            config->save();
        }
    };
    return store;
}

FilamentOpHeater::FilamentOpHeater(PrinterState& state, Clock clock, MaterialStore store)
    : state_(state), clock_(std::move(clock)), store_(std::move(store)) {
    // A switch moves Config::df() to the next printer before the old backend is torn
    // down, and anything that backend still reports belongs to the printer before.
    PrinterCacheRegistry::instance().register_invalidator(
        "FilamentOpHeater",
        [this]() {
            printer_switched_ = true;
            slots_observer_.reset();
        },
        this);
}

FilamentOpHeater::~FilamentOpHeater() {
    // Teardown sends nothing: the printer this heater talked to may already be
    // gone, and the controller with it.
    cancel_deadline_timer();
    pending_.reset();
    temp_observer_.reset();
    target_observer_.reset();
    lifecycle_observer_.reset();
    pending_action_observer_.reset();
    action_observer_.reset();
    slots_observer_.reset();
    if (!PrinterCacheRegistry::is_destroyed()) {
        PrinterCacheRegistry::instance().unregister("FilamentOpHeater", this);
    }
}

FilamentOpHeater::TimePoint FilamentOpHeater::now() const {
    return clock_ ? clock_() : std::chrono::steady_clock::now();
}

// A mapped extruder answers for itself or not at all: reading the active one in
// its place would watch the wrong nozzle.
lv_subject_t* FilamentOpHeater::temp_subject(const std::string& extruder) const {
    auto& temps = state_.temperature_state();
    return extruder.empty() ? temps.get_active_extruder_temp_subject()
                            : temps.get_extruder_temp_subject(extruder);
}

lv_subject_t* FilamentOpHeater::target_subject(const std::string& extruder) const {
    auto& temps = state_.temperature_state();
    return extruder.empty() ? temps.get_active_extruder_target_subject()
                            : temps.get_extruder_target_subject(extruder);
}

int FilamentOpHeater::read_c(lv_subject_t* subject) const {
    return subject ? helix::temperature_rules::deci_to_degrees(lv_subject_get_int(subject)) : 0;
}

const FilamentOpHeater::Heated* FilamentOpHeater::heated_for(FilamentOpTicket ticket) const {
    if (ticket == 0) {
        return nullptr;
    }
    const auto it = std::find_if(heated_.begin(), heated_.end(),
                                 [ticket](const Heated& h) { return h.ticket == ticket; });
    return it == heated_.end() ? nullptr : &*it;
}

void FilamentOpHeater::forget(FilamentOpTicket ticket) {
    heated_.erase(std::remove_if(heated_.begin(), heated_.end(),
                                 [ticket](const Heated& h) { return h.ticket == ticket; }),
                  heated_.end());
    watches_.erase(std::remove_if(watches_.begin(), watches_.end(),
                                  [ticket](const Watch& w) { return w.ticket == ticket; }),
                   watches_.end());
    if (watches_.empty()) {
        action_observer_.reset();
    }
    holds_.erase(std::remove_if(holds_.begin(), holds_.end(),
                                [ticket](const Hold& h) { return h.ticket == ticket; }),
                 holds_.end());
    sync_heater_hold();
}

void FilamentOpHeater::sync_heater_hold() {
    const bool held_heat =
        std::any_of(holds_.begin(), holds_.end(), [](const Hold& h) { return !h.heater.empty(); });
    heater_hold_.set((pending_ && pending_->prior_target_c == 0) || held_heat);
}

void FilamentOpHeater::restore_prior(const std::string& heater, int prior_target_c) {
    // Back off only if it was off: a target someone else set stays theirs.
    if (prior_target_c != 0) {
        return;
    }
    if (auto* c = get_temperature_controller()) {
        c->set_target(heater, 0.0, {.toast = false});
    }
}

std::optional<int> FilamentOpHeater::take_over(const std::string& heater) {
    std::optional<int> inherited;
    if (handoff_) {
        // A replaced preheat's heat: this request's if it works the same heater,
        // put back otherwise.
        if (handoff_->heater == heater) {
            inherited = handoff_->prior_target_c;
        } else {
            restore_prior(handoff_->heater, handoff_->prior_target_c);
        }
        handoff_.reset();
    }
    // A cooldown owed on this heater: the op that runs now takes it over, both so
    // the timer cannot cool the nozzle mid-op and so the heat is still cooled after.
    auto& cooldown = PostOpCooldownManager::instance();
    const auto& scheduled = cooldown.pending_heaters();
    const auto owed = std::find_if(owed_.begin(), owed_.end(), [this, &heater](const Owed& o) {
        return o.heater == heater && now() - o.at < owed_window();
    });
    const bool on_timer = std::find(scheduled.begin(), scheduled.end(), heater) != scheduled.end();
    if (owed != owed_.end() || on_timer) {
        cooldown.cancel(heater);
        inherited = 0;
    }
    owed_.erase(std::remove_if(owed_.begin(), owed_.end(),
                               [this, &heater](const Owed& o) {
                                   return o.heater == heater || now() - o.at >= owed_window();
                               }),
                owed_.end());
    // A cooldown some backend scheduled for the active extruder.
    if (heater == state_.temperature_state().active_extruder_name() &&
        std::find(scheduled.begin(), scheduled.end(), std::string()) != scheduled.end()) {
        cooldown.cancel(std::string());
    }
    return inherited;
}

std::chrono::seconds FilamentOpHeater::owed_window() const {
    auto* cfg = Config::get_instance();
    const int delay = cfg ? cfg->get<int>(cfg->df() + "filament/cooldown_delay_seconds", 120) : 120;
    return std::chrono::seconds(std::max(delay, 0));
}

// Nozzle material memory

std::string FilamentOpHeater::heater_for_slot(int slot) const {
    return resolve_op_nozzle(AmsState::instance().get_backend(), slot, state_, SafetyLimits{})
        .extruder;
}

std::optional<PreheatTarget> FilamentOpHeater::firmware_loaded_material(const std::string& heater) {
    AmsBackend* backend = AmsState::instance().get_backend();
    const auto info = backend ? AmsState::instance().system_info() : nullptr;
    if (!info) {
        return std::nullopt;
    }
    for (int slot = 0; slot < info->total_slots; ++slot) {
        if (!backend->slot_is_actively_loaded(slot) || heater_for_slot(slot) != heater) {
            continue;
        }
        const SlotInfo lane = backend->get_slot_info(slot);
        if (auto material = resolve_load_preheat_material(slot, &lane, nullptr)) {
            return material;
        }
    }
    return std::nullopt;
}

void FilamentOpHeater::watch_slots() {
    if (printer_switched_ || (slots_observer_ && slots_life_ && *slots_life_)) {
        return;
    }
    auto& ams = AmsState::instance();
    slots_life_ = ams.get_subjects_lifetime();
    slots_observer_ = observe<int>(
        ams.get_slots_version_subject(), this,
        [](FilamentOpHeater* self, int) { self->sync_firmware_materials(); }, slots_life_);
}

void FilamentOpHeater::sync_firmware_materials() {
    if (store_.load) {
        materials_ = NozzleMaterialMemory::from_json(store_.load());
    }
    if (printer_switched_) {
        return;
    }
    AmsBackend* backend = AmsState::instance().get_backend();
    const auto info = backend ? AmsState::instance().system_info() : nullptr;
    if (!info) {
        return;
    }
    bool changed = false;
    for (int slot = 0; slot < info->total_slots; ++slot) {
        if (!backend->slot_is_actively_loaded(slot)) {
            continue;
        }
        const SlotInfo lane = backend->get_slot_info(slot);
        if (const auto material = resolve_load_preheat_material(slot, &lane, nullptr)) {
            changed |= materials_.note_loaded(heater_for_slot(slot), *material, slot);
        }
    }
    if (changed) {
        save_materials();
    }
}

void FilamentOpHeater::save_materials() {
    if (store_.save) {
        store_.save(materials_.to_json());
    }
}

std::optional<PreheatTarget>
FilamentOpHeater::material_for_op(FilamentHeatOp op, int slot,
                                  const std::optional<PreheatTarget>& fallback) {
    // Loads and swaps run by another client, or by a print, reach the memory
    // through the firmware's loaded lanes.
    watch_slots();
    sync_firmware_materials();

    std::optional<PreheatTarget> lane = preheat_material_for_slot(slot);
    if (!lane) {
        lane = fallback;
    }
    const std::string heater = heater_for_slot(slot);
    const NozzleMaterial* head = materials_.find(heater);
    const auto in_nozzle = materials_.in_nozzle(heater, firmware_loaded_material(heater));
    auto material = op_preheat_material(op, lane, in_nozzle,
                                        head ? head->outgoing : std::optional<PreheatTarget>());
    if (material && lane && !same_material(*material, *lane)) {
        spdlog::info("[FilamentOpHeater] {} on {} heats for {} ({}°C), hotter than the lane's {}",
                     filament_heat_op_name(op), heater, material->material_name, material->temp_c,
                     lane->material_name);
    }
    return material;
}

NozzleMaterialMemory FilamentOpHeater::nozzle_materials() const {
    return store_.load ? NozzleMaterialMemory::from_json(store_.load()) : materials_;
}

void FilamentOpHeater::settle_material_op(FilamentOpTicket ticket, bool succeeded) {
    const auto it = std::find_if(material_ops_.begin(), material_ops_.end(),
                                 [ticket](const MaterialOp& m) { return m.ticket == ticket; });
    if (it == material_ops_.end()) {
        return;
    }
    const MaterialOp done = *it;
    material_ops_.erase(it);
    if (!succeeded || printer_switched_) {
        return;
    }
    if (store_.load) {
        materials_ = NozzleMaterialMemory::from_json(store_.load());
    }
    bool changed = false;
    switch (done.op) {
    case FilamentHeatOp::Load:
        changed = done.loads && materials_.note_loaded(done.heater, *done.loads, done.slot);
        break;
    case FilamentHeatOp::Unload:
        changed = materials_.note_unloaded(done.heater);
        break;
    case FilamentHeatOp::Purge:
        changed = materials_.note_purged(done.heater);
        break;
    case FilamentHeatOp::Extrude:
    case FilamentHeatOp::Retract:
        break;
    }
    if (changed) {
        spdlog::debug("[FilamentOpHeater] {} on {} finished: nozzle materials {}",
                      filament_heat_op_name(done.op), done.heater, materials_.to_json());
        save_materials();
    }
}

FilamentOpHeater::Outcome FilamentOpHeater::run_after_preheat(PreheatRequest req) {
    if (pending_) {
        const PreheatRequest& waiting = pending_->req;
        if (waiting.op == req.op && waiting.slot == req.slot && waiting.owner == req.owner) {
            spdlog::info("{} {} requested again while its preheat waits — cancelling", req.log_tag,
                         filament_heat_op_name(req.op));
            cancel();
            return Outcome::Cancelled;
        }
        if (refuse_while_heating(req.op, req.owner, req.log_tag)) {
            return Outcome::Cancelled;
        }
        spdlog::info("{} {} replaces the pending {} preheat", req.log_tag,
                     filament_heat_op_name(req.op), filament_heat_op_name(waiting.op));
        // Whoever takes the heater next (this request, or one the replaced
        // request's surface starts from its report) takes over its heat.
        handoff_ = Handoff{pending_->heater, pending_->prior_target_c};
        end_pending(PreheatPhase::Cancelled);
        if (pending_) {
            spdlog::info("{} {} not run — another preheat took the heater", req.log_tag,
                         filament_heat_op_name(req.op));
            return Outcome::Cancelled;
        }
    }

    const FilamentOpTicket ticket = ++next_ticket_;

    SafetyLimits limits;
    if (auto* api = get_moonraker_api()) {
        limits = api->get_safety_limits();
    }
    // The lane's mapped tool names the extruder that heats; with no mapping it is
    // the active one. `heater` always names it; `extruder` is empty for the active
    // one, whose subjects and swap latch are read through the active accessors.
    const OpNozzle nozzle =
        resolve_op_nozzle(AmsState::instance().get_backend(), req.slot, state_, limits);
    auto& temps = state_.temperature_state();
    const std::string heater =
        nozzle.extruder.empty() ? temps.active_extruder_name() : nozzle.extruder;
    const std::string extruder = heater == temps.active_extruder_name() ? std::string() : heater;
    const std::optional<int> inherited = take_over(heater);
    if (heater.empty() && req.skip == PreheatSkip::None) {
        spdlog::warn("{} {} not run: no nozzle is mounted to heat", req.log_tag,
                     filament_heat_op_name(req.op));
        NOTIFY_WARNING(lv_tr("No nozzle is mounted. Pick up a tool, then try again."));
        return Outcome::Cancelled;
    }

    MaterialOp material_op{ticket, req.op, heater, req.slot, std::nullopt};
    if (req.op == FilamentHeatOp::Load) {
        material_op.loads = preheat_material_for_slot(req.slot);
        if (!material_op.loads) {
            material_op.loads = req.fallback_material;
        }
    }
    if (material_ops_.size() >= kMaxMaterialOps) {
        material_ops_.erase(material_ops_.begin());
    }
    material_ops_.push_back(std::move(material_op));
    // An op that runs on heat this heater sent, with the heater off before that,
    // is the op that heat is cooled down after.
    auto adopt_heat = [this, &inherited, &heater](FilamentOpTicket t) {
        if (inherited && *inherited == 0) {
            heated_.push_back(Heated{t, heater, now()});
        }
    };

    if (req.skip != PreheatSkip::None) {
        spdlog::info("{} Skipping preheat for {} — {}", req.log_tag, filament_heat_op_name(req.op),
                     preheat_skip_name(req.skip));
        adopt_heat(ticket);
        req.run(ticket);
        return Outcome::Ran;
    }

    const std::optional<PreheatTarget> material =
        material_for_op(req.op, req.slot, req.fallback_material);

    const bool job_holds = job_holds_machine(state_.print_state().get_print_lifecycle());
    float held = temps.get_active_extruder_last_nonzero_target();
    if (!extruder.empty()) {
        const auto it = temps.extruders().find(extruder);
        held = it != temps.extruders().end() ? it->second.last_nonzero_target : 0.0f;
    }

    PreheatInputs in;
    in.current_c = read_c(temp_subject(extruder));
    in.target_c = read_c(target_subject(extruder));
    in.material_c = material ? std::optional<int>(material->temp_c) : std::nullopt;
    in.held_c = static_cast<int>(std::lround(held));
    in.floor_c = nozzle.floor_c;
    in.ceiling_c = nozzle.ceiling_c;
    in.honor_live_target = job_holds || works_the_melt_zone(req.op);
    const PreheatDecision decision = decide_preheat(in);

    if (!decision.heat) {
        spdlog::info("{} Nozzle hot enough for {} ({}°C, target {}°C) — no preheat", req.log_tag,
                     filament_heat_op_name(req.op), in.current_c, in.target_c);
        adopt_heat(ticket);
        req.run(ticket);
        return Outcome::Ran;
    }

    Pending p;
    p.ticket = ticket;
    p.heater = heater;
    p.extruder = extruder;
    p.wait_c = decision.wait_c;
    p.floor_c = in.floor_c;
    // Heat taken over from an earlier request or op keeps its "was it off": the
    // target read just now is heat this heater sent.
    p.prior_target_c = inherited ? *inherited : in.target_c;
    p.job_free_at_request = !job_holds;
    p.paused_at_request = state_.print_state().get_print_lifecycle() == PrintState::Paused;
    p.started = now();
    p.req = std::move(req);
    start_heating(std::move(p), decision.send_c,
                  material ? material->material_name : std::string());
    return Outcome::Heating;
}

void FilamentOpHeater::start_heating(Pending p, int send_c, const std::string& material_name) {
    spdlog::info("{} Preheating {} to {}°C ({}) for {} of slot {}: waiting for {}°C", p.req.log_tag,
                 p.extruder.empty() ? "the active extruder" : p.extruder, send_c,
                 material_name.empty() ? "default" : material_name, filament_heat_op_name(p.req.op),
                 p.req.slot, p.wait_c);
    const bool announce = p.req.announce;
    const std::string extruder = p.extruder;
    const int wait_c = p.wait_c;
    // A ticket whose op never reported back (an error a surface swallowed) is
    // dropped once it is older than any op could run.
    const TimePoint stale = now() - 2 * kBackendWatchTimeout;
    // A held op waits on the user, however long that takes.
    heated_.erase(std::remove_if(heated_.begin(), heated_.end(),
                                 [this, stale](const Heated& h) {
                                     return h.at < stale &&
                                            std::none_of(holds_.begin(), holds_.end(),
                                                         [&h](const Hold& held) {
                                                             return held.ticket == h.ticket;
                                                         });
                                 }),
                  heated_.end());
    heated_.push_back(Heated{p.ticket, p.heater, now()});

    auto& temps = state_.temperature_state();
    SubjectLifetime temp_life;
    SubjectLifetime target_life;
    lv_subject_t* temp = extruder.empty() ? temps.get_active_extruder_temp_subject()
                                          : temps.get_extruder_temp_subject(extruder, temp_life);
    lv_subject_t* target = extruder.empty()
                               ? temps.get_active_extruder_target_subject()
                               : temps.get_extruder_target_subject(extruder, target_life);
    p.extruder_life = temp_life;
    pending_ = std::move(p);
    sync_heater_hold();

    if (auto* c = get_temperature_controller()) {
        if (extruder.empty()) {
            c->set_target(HeaterType::Nozzle, static_cast<double>(send_c),
                          {.toast = false, .keep_previous_hot = true});
        } else {
            // keep_previous_hot reads the active extruder only; this one's latch
            // is already in wait_c.
            c->set_target(extruder, static_cast<double>(wait_c), {.toast = false});
        }
    }
    if (announce) {
        if (material_name.empty()) {
            NOTIFY_INFO(lv_tr("Heating to {}..."), helix::units::format_display_temp(wait_c));
        } else {
            NOTIFY_INFO(lv_tr("Heating to {} for {}..."), helix::units::format_display_temp(wait_c),
                        material_name);
        }
    }

    temp_observer_ = observe<int>(
        temp, this, [](FilamentOpHeater* self, int /*deci*/) { self->on_temperature(); },
        extruder.empty() ? state_.get_subjects_lifetime() : temp_life);
    target_observer_ = observe<int>(
        target, this, [](FilamentOpHeater* self, int deci) { self->on_target(deci); },
        extruder.empty() ? state_.get_subjects_lifetime() : target_life);
    lifecycle_observer_ = observe<int>(
        state_.print_state().get_print_lifecycle_subject(), this,
        [](FilamentOpHeater* self, int /*lifecycle*/) { self->on_lifecycle(); },
        state_.get_subjects_lifetime());
    pending_action_observer_ = observe<int>(
        PrintControlButtons::instance().pending_action_subject(), this,
        [](FilamentOpHeater* self, int /*action*/) { self->on_lifecycle(); },
        PrintControlButtons::instance().get_subjects_lifetime());
    cancel_deadline_timer();
    // TIMER_DTOR_OK: cancelled in the destructor through cancel_deadline_timer().
    deadline_timer_ = lv_timer_create(
        [](lv_timer_t* t) {
            static_cast<FilamentOpHeater*>(lv_timer_get_user_data(t))->check_deadlines();
        },
        kDeadlineCheckMs, this);

    report_heating();
}

void FilamentOpHeater::report_heating() {
    if (!pending_ || !pending_->req.on_progress) {
        return;
    }
    // Copied: the callback may start another op, which replaces pending_.
    auto cb = pending_->req.on_progress;
    cb(PreheatProgress{PreheatPhase::Heating, read_c(temp_subject(pending_->extruder)),
                       pending_->wait_c});
}

void FilamentOpHeater::cancel_deadline_timer() {
    lv_timer_cancel_safe(deadline_timer_);
    deadline_timer_ = nullptr;
}

void FilamentOpHeater::end_pending(PreheatPhase phase) {
    if (!pending_) {
        return;
    }
    Pending ended = std::move(*pending_);
    pending_.reset();
    sync_heater_hold();
    temp_observer_.reset();
    target_observer_.reset();
    lifecycle_observer_.reset();
    pending_action_observer_.reset();
    cancel_deadline_timer();
    if (phase != PreheatPhase::Reached) {
        forget(ended.ticket);
    }
    if (ended.req.on_progress) {
        ended.req.on_progress(
            PreheatProgress{phase, read_c(temp_subject(ended.extruder)), ended.wait_c});
    }
    if (phase == PreheatPhase::Reached && ended.req.run) {
        ended.req.run(ended.ticket);
    }
}

void FilamentOpHeater::abandon(const char* why, const char* toast, bool restore) {
    if (!pending_) {
        return;
    }
    spdlog::info("{} {} — not running {}", pending_->req.log_tag, why,
                 filament_heat_op_name(pending_->req.op));
    NOTIFY_WARNING("{}", toast);
    if (restore) {
        restore_prior(pending_->heater, pending_->prior_target_c);
    }
    end_pending(PreheatPhase::Abandoned);
}

void FilamentOpHeater::on_temperature() {
    if (!pending_) {
        return;
    }
    lv_subject_t* subject = temp_subject(pending_->extruder);
    if (!subject) {
        check_deadlines();
        return;
    }
    const int current = read_c(subject);
    if (!preheat_reached(current, pending_->wait_c, pending_->floor_c)) {
        report_heating();
        return;
    }
    if (lifecycle_lost()) {
        on_lifecycle();
        return;
    }
    spdlog::info("{} Preheat reached {}°C, running {}", pending_->req.log_tag, current,
                 filament_heat_op_name(pending_->req.op));
    end_pending(PreheatPhase::Reached);
}

void FilamentOpHeater::on_target(int target_deci) {
    if (!pending_) {
        return;
    }
    // The target reaches ours some time after the send, so only a drop from a
    // target already seen means the preheat was undone (cleared by the user, a
    // heater fault, a Klipper shutdown). Such a preheat would never complete.
    const int target = helix::temperature_rules::deci_to_degrees(target_deci);
    if (target >= pending_->wait_c - kPreheatMarginC) {
        pending_->target_seen = true;
        return;
    }
    if (!pending_->target_seen) {
        return;
    }
    // Whoever took the target away decided where the heater stands.
    if (pending_->req.op == FilamentHeatOp::Load) {
        abandon("Nozzle target dropped during the preheat",
                lv_tr("Load canceled: nozzle target dropped"), /*restore=*/false);
    } else {
        abandon("Nozzle target dropped during the preheat", lv_tr("Preheat canceled"),
                /*restore=*/false);
    }
}

bool FilamentOpHeater::lifecycle_lost() const {
    if (!pending_) {
        return false;
    }
    const PrintState now = state_.print_state().get_print_lifecycle();
    if (pending_->job_free_at_request) {
        return job_holds_machine(now); // a print started
    }
    // Asked for during a pause (a runout reload): the op belongs to that pause,
    // and once the print resumes or ends it would run into whatever comes next.
    // A sent Resume leaves the lifecycle Paused until RESUME ends, and anything sent
    // meanwhile queues behind it, into the resumed print.
    return pending_->paused_at_request &&
           (now != PrintState::Paused ||
            PrintControlButtons::instance().pending_action() == PendingAction::Resuming);
}

void FilamentOpHeater::on_lifecycle() {
    if (!lifecycle_lost()) {
        return;
    }
    // A print that holds the machine owns the heater now; one that has ended
    // leaves it to the restore rule.
    const bool restore = !job_holds_machine(state_.print_state().get_print_lifecycle());
    abandon(pending_->job_free_at_request ? "A print took the machine during the preheat"
                                          : "The pause ended during the preheat",
            pending_->job_free_at_request ? lv_tr("Preheat canceled")
                                          : lv_tr("Not run: the print is no longer paused"),
            restore);
}

void FilamentOpHeater::check_deadlines() {
    if (!pending_) {
        return;
    }
    if (!pending_->extruder.empty() &&
        (pending_->extruder_life.expired() || !temp_subject(pending_->extruder))) {
        // A reconnect rebuilt the extruders: the subjects this preheat watched
        // are gone, and nothing would ever say it got hot.
        abandon("The extruder being heated went away", lv_tr("Preheat canceled"),
                /*restore=*/false);
        return;
    }
    const TimePoint t = now();
    if (!pending_->target_seen && t - pending_->started > kTargetLandTimeout) {
        abandon("The nozzle target never arrived", lv_tr("Filament operation timed out"),
                /*restore=*/true);
        return;
    }
    if (t - pending_->started > kPreheatTimeout) {
        abandon("The nozzle never reached temperature", lv_tr("Filament operation timed out"),
                /*restore=*/true);
    }
}

void FilamentOpHeater::before_disconnect() {
    if (handoff_) {
        restore_prior(handoff_->heater, handoff_->prior_target_c);
        handoff_.reset();
    }
    // Taken out first: a lost report may close a surface that names its ticket.
    std::vector<Hold> holds = std::move(holds_);
    holds_.clear();
    const bool job_holds = job_holds_machine(state_.print_state().get_print_lifecycle());
    for (const Hold& h : holds) {
        forget(h.ticket);
        if (!h.heater.empty() && !job_holds) {
            spdlog::info("[FilamentOpHeater] Disconnecting while an op holds {} hot: heater off",
                         h.heater);
            if (auto* c = get_temperature_controller()) {
                c->set_target(h.heater, 0.0, {.toast = false});
            }
        }
        if (h.on_lost) {
            h.on_lost();
        }
    }
    if (!pending_) {
        return;
    }
    spdlog::info("{} Disconnecting while {} preheats: backing the heater off",
                 pending_->req.log_tag, filament_heat_op_name(pending_->req.op));
    restore_prior(pending_->heater, pending_->prior_target_c);
    end_pending(PreheatPhase::Cancelled);
}

bool FilamentOpHeater::cancel() {
    if (!pending_) {
        return false;
    }
    spdlog::info("{} Preheat for {} cancelled", pending_->req.log_tag,
                 filament_heat_op_name(pending_->req.op));
    restore_prior(pending_->heater, pending_->prior_target_c);
    NOTIFY_INFO(lv_tr("Preheat canceled"));
    end_pending(PreheatPhase::Cancelled);
    return true;
}

bool FilamentOpHeater::refuse_while_heating(FilamentHeatOp op, const void* owner,
                                            const char* log_tag) const {
    if (!pending_ || pending_->req.owner != owner || pending_->req.op == op) {
        return false;
    }
    // One surface, one op at a time: a dialog that stays open after Load offers
    // Purge next, and a Purge tapped while the Load heats must not drop the Load
    // the user is waiting on.
    spdlog::info("{} {} refused — this surface's {} is still heating", log_tag,
                 filament_heat_op_name(op), filament_heat_op_name(pending_->req.op));
    NOTIFY_WARNING(lv_tr("Wait for the current filament operation to finish"));
    return true;
}

bool FilamentOpHeater::cancel_owned(const void* owner) {
    if (!pending_ || pending_->req.owner != owner) {
        return false;
    }
    return cancel();
}

void FilamentOpHeater::op_succeeded(FilamentOpTicket ticket) {
    settle_material_op(ticket, true);
    const Heated* heated = heated_for(ticket);
    if (!heated) {
        return;
    }
    const std::string heater = heated->extruder;
    forget(ticket);
    // A preheat waiting on the same heater wants it hot: the cooldown owed here
    // passes to it, so its cancel or abandon turns the heater off and its own op
    // is cooled down after.
    if (pending_ && pending_->heater == heater) {
        spdlog::debug("[FilamentOpHeater] Op finished while a preheat waits on {} — the "
                      "cooldown passes to it",
                      heater);
        pending_->prior_target_c = 0;
        sync_heater_hold();
        return;
    }
    // A job that is starting is about to heat the nozzle itself, and a paused
    // one is waiting to resume at its own temperature.
    if (job_holds_machine(state_.print_state().get_print_lifecycle())) {
        spdlog::debug("[FilamentOpHeater] Op finished during a job — no cooldown");
        return;
    }
    spdlog::info("[FilamentOpHeater] Op finished — scheduling the post-op cooldown of {}", heater);
    owed_.push_back(Owed{heater, now()});
    PostOpCooldownManager::instance().schedule(heater);
}

void FilamentOpHeater::op_failed(FilamentOpTicket ticket) {
    settle_material_op(ticket, false);
    forget(ticket);
}

void FilamentOpHeater::op_cancelled(FilamentOpTicket ticket) {
    settle_material_op(ticket, false);
    const Heated* heated = heated_for(ticket);
    if (!heated) {
        forget(ticket);
        return;
    }
    const std::string heater = heated->extruder;
    forget(ticket);
    // A preheat waiting on the same heater wants it hot, as in op_succeeded().
    if (pending_ && pending_->heater == heater) {
        pending_->prior_target_c = 0;
        sync_heater_hold();
        return;
    }
    if (job_holds_machine(state_.print_state().get_print_lifecycle())) {
        spdlog::debug("[FilamentOpHeater] Op stopped during a job: the heater is the job's");
        return;
    }
    if (!printer_reachable(state_)) {
        spdlog::info("[FilamentOpHeater] Op stopped with the printer unreachable: scheduling "
                     "the cooldown of {}",
                     heater);
        owed_.push_back(Owed{heater, now()});
        PostOpCooldownManager::instance().schedule(heater);
        return;
    }
    spdlog::info("[FilamentOpHeater] Op stopped before it was done: {} off", heater);
    if (auto* c = get_temperature_controller()) {
        c->set_target(heater, 0.0, {.toast = false});
    }
}

void FilamentOpHeater::hold_heat(FilamentOpTicket ticket, helix::SharedCallback<void()> on_lost) {
    if (ticket == 0) {
        return;
    }
    const Heated* heated = heated_for(ticket);
    holds_.push_back(Hold{ticket, heated ? heated->extruder : std::string(), std::move(on_lost)});
    sync_heater_hold();
}

void FilamentOpHeater::watch_backend_completion(FilamentOpTicket ticket) {
    if (!heated_for(ticket)) {
        return;
    }
    // The action as it stands before the dispatch: a busy left over from an
    // earlier op is not this one starting.
    lv_subject_t* action = AmsState::instance().get_ams_action_subject();
    const int current = action ? lv_subject_get_int(action) : -1;
    watches_.push_back(Watch{ticket, current, false, now() + kBackendWatchTimeout});
    if (!action_observer_) {
        action_observer_ = observe<int>(
            action, this, [](FilamentOpHeater* self, int value) { self->on_ams_action(value); },
            AmsState::instance().get_subjects_lifetime());
    }
}

void FilamentOpHeater::on_ams_action(int action) {
    const TimePoint t = now();
    std::vector<FilamentOpTicket> expired;
    std::vector<FilamentOpTicket> done;
    for (auto& w : watches_) {
        if (t > w.deadline) {
            expired.push_back(w.ticket);
            continue;
        }
        if (action == w.last_action) {
            continue; // no edge since this watch last looked
        }
        w.last_action = action;
        if (!is_terminal(action)) {
            w.seen_busy = true;
        } else if (w.seen_busy) {
            // A backend reports IDLE until its firmware starts, so only a
            // terminal edge after a busy one is the end of the op.
            done.push_back(w.ticket);
        }
    }
    for (FilamentOpTicket ticket : expired) {
        forget(ticket);
    }
    for (FilamentOpTicket ticket : done) {
        if (action == static_cast<int>(AmsAction::IDLE)) {
            op_succeeded(ticket);
        } else {
            op_failed(ticket);
        }
    }
}

} // namespace helix::ui
