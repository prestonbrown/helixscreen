// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "ui_screensaver.h"

#include "config.h"
#include "display_settings_manager.h"
#include "helix_version.h"
#include "platform_capabilities.h"
#include "refresh_period_hold.h"
#include "screen_hide_hold.h"
#include "screensaver.h"
#include "screensaver_analog_clock.h"
#include "screensaver_aqua.h"
#include "screensaver_base.h"
#include "screensaver_bounce.h"
#include "screensaver_build_depth.h"
#include "screensaver_clock_saver.h"
#include "screensaver_eyes.h"
#include "screensaver_fireflies.h"
#include "screensaver_fireworks.h"
#include "screensaver_flip_clock.h"
#include "screensaver_highfly.h"
#include "screensaver_hyperspace.h"
#include "screensaver_level_store.h"
#include "screensaver_maze.h"
#include "screensaver_nixie_clock.h"
#include "screensaver_pipes.h"
#include "screensaver_starfield.h"
#include "system/notify_tr.h"
#include "translation_loader.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <utility>

namespace helix {

ScreensaverType screensaver_type_from_env(const std::string& value, ScreensaverType configured) {
    return helix::ui::resolve_screensaver_now(value, configured);
}

} // namespace helix

using helix::ui::CpuSample;
using helix::ui::GateDecision;
using helix::ui::SaverLevelEntry;

ScreensaverManager& ScreensaverManager::instance() {
    static ScreensaverManager mgr;
    return mgr;
}

ScreensaverManager::ScreensaverManager()
    : cpu_clock_(helix::ui::read_process_cpu_clock), wall_clock_(helix::ui::read_steady_clock_ns),
      random_(static_cast<std::minstd_rand::result_type>(
          std::chrono::steady_clock::now().time_since_epoch().count())),
      caps_([] { return helix::PlatformCapabilities::cached(); }) {
    screensavers_.push_back(std::make_unique<FlyingToasterScreensaver>());
    screensavers_.push_back(std::make_unique<PipesScreensaver>());
    screensavers_.push_back(std::make_unique<StarfieldScreensaver>());
    screensavers_.push_back(std::make_unique<helix::BouncingPrinterScreensaver>());
    screensavers_.push_back(std::make_unique<helix::BouncingLogoScreensaver>());
    screensavers_.push_back(std::make_unique<helix::ui::FireworksScreensaver>());
    screensavers_.push_back(std::make_unique<helix::ui::MazeScreensaver>());
    screensavers_.push_back(std::make_unique<helix::ui::HyperspaceScreensaver>());
    screensavers_.push_back(std::make_unique<helix::ui::FlipClockScreensaver>());
    screensavers_.push_back(std::make_unique<helix::ui::FirefliesScreensaver>());
    screensavers_.push_back(std::make_unique<helix::ui::AquaScreensaver>());
    screensavers_.push_back(std::make_unique<helix::ui::HighFlyScreensaver>());
    screensavers_.push_back(std::make_unique<helix::ui::NixieClockScreensaver>());
    screensavers_.push_back(std::make_unique<helix::ui::AnalogClockScreensaver>());
    screensavers_.push_back(std::make_unique<helix::ui::EyesScreensaver>());
    for (auto& saver : screensavers_) {
        if (helix::ui::ClockInputSink* sink = saver->clock_input_sink()) {
            sink->set_input_source([this] { return clock_input(); });
        }
    }

    for (const char* name : savers_missing_for_build_depth()) {
        spdlog::error("[ScreensaverManager] {} is listed as drawing at this colour depth but no "
                      "instance is registered; choosing it starts nothing",
                      name);
    }
}

std::vector<const char*> ScreensaverManager::savers_missing_for_build_depth() const {
    std::vector<const char*> missing;
    for (const helix::ui::ScreensaverInfo& row : helix::ui::kScreensavers) {
        if ((row.depths & helix::ui::kSaverBuildDepth) != 0U && find(row.type) == nullptr) {
            missing.push_back(row.name);
        }
    }
    return missing;
}

ScreensaverManager::~ScreensaverManager() = default;

void ScreensaverManager::set_host(helix::ui::SaverHost host) {
    host_ = std::move(host);
    print_latch_.reset();
}

helix::ui::ClockPrint ScreensaverManager::step_print_latch() {
    helix::ui::PrintLatchInput in;
    if (host_.print_status) {
        in.host = host_.print_status();
    }
    in.printer_epoch = host_.printer_epoch ? host_.printer_epoch() : 0;
    in.now_ms = lv_tick_get();
    in.inactive_ms = host_.inactive_ms ? host_.inactive_ms() : 0;
    helix::ui::ClockPrint shown = in.host;
    shown.phase = print_latch_.step(in);
    if (shown.phase == print_latch_.latched() && shown.phase != helix::ui::ClockPrintPhase::NONE) {
        // The host may already report the next state's progress; the end keeps the print's own.
        shown.progress_pct = print_latch_.latched_progress_pct();
    }
    return shown;
}

helix::ui::ClockInput ScreensaverManager::clock_input() {
    helix::ui::ClockInput in = helix::ui::saver_clock_now();
    // Stepped every frame a saver reads, so an end reaches it in the same frame.
    in.print = step_print_latch();
    in.show_print_progress = host_.show_print_progress ? host_.show_print_progress() : true;
    in.spell_states = host_.spell_states ? host_.spell_states() : true;
    return in;
}

bool ScreensaverManager::shows_print_end() const {
    return active_ != nullptr && active_->is_active();
}

void ScreensaverManager::start(ScreensaverType type, bool preview) {
    if (type == ScreensaverType::OFF) {
        stop();
        return;
    }
    // A Random run keeps the saver it drew until it stops.
    if (type == ScreensaverType::RANDOM && is_active()) {
        return;
    }

    refresh_identity();
    if (type == ScreensaverType::RANDOM) {
        type = helix::ui::random_screensaver(
            [this](ScreensaverType t) { return too_heavy_for_identity(t); },
            static_cast<uint32_t>(random_()), last_random_);
        last_random_ = type;
        spdlog::info("[ScreensaverManager] Random picked screensaver type {}",
                     static_cast<int>(type));
    }
    const ScreensaverType runs = runnable_type_for_identity(type);
    const bool already_running =
        (active_ && active_->type() == runs && active_->is_active()) || black_screen_type_ == runs;
    if (already_running) {
        return;
    }

    // The screen hold stays out until the new saver has started or failed, so the panel is
    // never uncovered between the two.
    end_current(helix::SaverRunEnd::OTHER);
    counting_ = !preview;
    if (runs != type) {
        spdlog::info("[ScreensaverManager] Type {} is stored as too heavy for board {} on {}; "
                     "running type {} instead",
                     static_cast<int>(type), board_, version_, static_cast<int>(runs));
    }
    launch(runs);
}

void ScreensaverManager::launch(ScreensaverType type) {
    helix::ui::SaverBase* saver = find(type);
    const helix::ui::ScreensaverInfo* info = helix::ui::find_screensaver(type);
    if (!saver || !info) {
        spdlog::warn("[ScreensaverManager] No screensaver registered for type {}",
                     static_cast<int>(type));
        release_screen();
        release_refresh_period();
        return;
    }

    const helix::ui::SaverCpuPlan cpu = cpu_plan(*saver, host_.is_printing && host_.is_printing());
    const StartPlan plan = plan_start(*saver, *info, cpu.threads);
    if (plan.too_heavy) {
        spdlog::warn("[ScreensaverManager] Every screensaver is stored as too heavy for board {} "
                     "on {}; showing a black screen",
                     board_, version_);
        run_black_screen(type);
        return;
    }

    // The saver moves the held display refresh to its level's period as it starts.
    hold_refresh_period();
    saver->set_start_level(plan.level);
    saver->set_waits_for_refresh(true);
    saver->set_threads(cpu.threads);
    planned_threads_ = cpu.threads;
    saver->start();
    if (!saver->is_active()) {
        spdlog::warn("[ScreensaverManager] Screensaver type {} did not start",
                     static_cast<int>(type));
        release_screen();
        release_refresh_period();
        return;
    }

    active_ = saver;
    active_info_ = info;
    begin_gate(plan);
    count_run_start(info->name);
    hold_screen();
    spdlog::debug("[ScreensaverManager] Started screensaver type {}", static_cast<int>(type));
}

ScreensaverType ScreensaverManager::runnable_type(ScreensaverType configured) {
    refresh_identity();
    return runnable_type_for_identity(configured);
}

ScreensaverType ScreensaverManager::runnable_type_for_identity(ScreensaverType configured) const {
    return helix::ui::runnable_screensaver(
        configured, [this](ScreensaverType t) { return too_heavy_for_identity(t); });
}

bool ScreensaverManager::too_heavy_here(ScreensaverType type) {
    refresh_identity();
    return too_heavy_for_identity(type);
}

std::optional<SaverLevelEntry> ScreensaverManager::standing_here(ScreensaverType type) {
    const helix::ui::ScreensaverInfo* info = helix::ui::find_screensaver(type);
    const helix::ui::SaverBase* saver = find(type);
    if (info == nullptr || saver == nullptr) {
        return std::nullopt;
    }
    refresh_identity();
    const helix::ui::SaverEnvOverrides env = helix::ui::saver_env_overrides();
    if (env.level && *env.level < saver->level_count()) {
        return SaverLevelEntry{*env.level, false, version_, board_};
    }
    const std::optional<SaverLevelEntry> stored =
        helix::ui::load_level_entry(*helix::Config::get_instance(), info->name);
    if (!stored || stored->version != version_ || stored->board != board_) {
        return std::nullopt;
    }
    return helix::ui::start_entry(stored, version_, board_, saver->level_count(),
                                  cpu_plan(*saver, false).threads);
}

helix::ui::ScreensaverDropdown ScreensaverManager::settings_dropdown(ScreensaverType configured) {
    ScreensaverManager& mgr = instance();
    mgr.refresh_identity();
    return helix::ui::screensaver_dropdown(
        [&mgr](ScreensaverType t) { return mgr.fit_for_identity(t); }, configured);
}

bool ScreensaverManager::retry_too_heavy(ScreensaverType type) {
    if (type == ScreensaverType::RANDOM) {
        bool any = false;
        for (const helix::ui::ScreensaverInfo& row : helix::ui::kScreensavers) {
            any = retry_too_heavy(row.type) || any;
        }
        return any;
    }
    const helix::ui::ScreensaverInfo* info = helix::ui::find_screensaver(type);
    if (info == nullptr) {
        return false;
    }
    refresh_identity();
    helix::Config* config = helix::Config::get_instance();
    std::optional<SaverLevelEntry> stored = helix::ui::load_level_entry(*config, info->name);
    if (!stored || !stored->too_heavy || stored->version != version_ || stored->board != board_) {
        return false;
    }
    stored->too_heavy = false;
    helix::ui::save_level_entry(*config, info->name, *stored);
    if (too_heavy_notice_ && too_heavy_notice_->gated == type) {
        too_heavy_notice_.reset();
    }
    spdlog::info("[ScreensaverManager] {} cleared of its too-heavy mark; the gate measures it "
                 "again from level {}",
                 info->name, stored->level);
    return true;
}

void ScreensaverManager::announce_too_heavy() {
    if (!too_heavy_notice_) {
        return;
    }
    const TooHeavyNotice notice = *too_heavy_notice_;
    too_heavy_notice_.reset();
    const std::string gated = lv_tr(helix::ui::screensaver_label_key(notice.gated));
    if (notice.shown == ScreensaverType::OFF) {
        helix::notify_tr(ToastSeverity::WARNING,
                         TR_NOOP("{} is too slow on this printer, so the screen goes black "
                                 "instead. Press Test Screensaver in Display settings to retry."),
                         gated);
    } else {
        helix::notify_tr(ToastSeverity::WARNING,
                         TR_NOOP("{} is too slow on this printer, so {} shows instead. Press "
                                 "Test Screensaver in Display settings to retry."),
                         gated, std::string(lv_tr(helix::ui::screensaver_label_key(notice.shown))));
    }
}

helix::ui::SaverFit ScreensaverManager::fit_for_identity(ScreensaverType type) const {
    using helix::ui::SaverFit;
    if (type == ScreensaverType::OFF) {
        return SaverFit::RUNS;
    }
    const helix::ui::ScreensaverInfo* info = helix::ui::find_screensaver(type);
    if (!info) {
        // Not a saver at all: launch() refuses it rather than running a fallback.
        return SaverFit::RUNS;
    }
    const helix::ui::SaverBase* saver = find(type);
    if (!saver) {
        return SaverFit::NOT_BUILT;
    }
    const helix::ui::SaverEnvOverrides env = helix::ui::saver_env_overrides();
    if (env.level && *env.level < saver->level_count()) {
        return SaverFit::RUNS;
    }
    const std::optional<SaverLevelEntry> stored =
        helix::ui::load_level_entry(*helix::Config::get_instance(), info->name);
    return helix::ui::start_entry(stored, version_, board_, saver->level_count(),
                                  cpu_plan(*saver, false).threads)
                   .too_heavy
               ? SaverFit::TOO_SLOW
               : SaverFit::RUNS;
}

bool ScreensaverManager::too_heavy_for_identity(ScreensaverType type) const {
    return fit_for_identity(type) != helix::ui::SaverFit::RUNS;
}

void ScreensaverManager::refresh_identity() {
    const helix::PlatformCapabilities caps = caps_();
    cores_ = caps.cpu_cores;
    efficiency_cores_only_ = caps.efficiency_cores_only;
    fast_cores_ =
        helix::ui::saver_fast_cores(caps.cpu_cores, caps.mixed_cores, caps.fast_cpus.size());
    version_ = helix_version_full();
    board_ = helix::ui::board_fingerprint(board_facts(caps));
}

void ScreensaverManager::stop(helix::SaverRunEnd how) {
    end_current(how);
    // The idle stretch the next run subtracts starts now.
    baseline_.reset();
    sampled_ = false;
    release_screen();
    release_refresh_period();
}

void ScreensaverManager::count_run_start(const char* name) {
    if (counting_) {
        usage_.begin(name, std::chrono::steady_clock::now());
    }
}

void ScreensaverManager::count_run_end(helix::SaverRunEnd how, std::optional<size_t> level) {
    usage_.end(how, level, std::chrono::steady_clock::now());
}

void ScreensaverManager::end_current(helix::SaverRunEnd how) {
    if (active_) {
        count_run_end(how, active_->level());
        active_->stop();
        spdlog::debug("[ScreensaverManager] Stopped screensaver type {}",
                      static_cast<int>(active_->type()));
        active_ = nullptr;
        active_info_ = nullptr;
    }
    if (black_screen_type_ != ScreensaverType::OFF) {
        count_run_end(how, std::nullopt);
        black_screen_.destroy();
        spdlog::debug("[ScreensaverManager] Stopped screensaver type {} (black screen)",
                      static_cast<int>(black_screen_type_));
        black_screen_type_ = ScreensaverType::OFF;
    }
    gate_enabled_ = false;
}

ScreensaverType ScreensaverManager::running_type() const {
    if (active_ && active_->is_active()) {
        return active_->type();
    }
    return black_screen_type_;
}

bool ScreensaverManager::is_active() const {
    return (active_ && active_->is_active()) || black_screen_type_ != ScreensaverType::OFF;
}

ScreensaverType ScreensaverManager::configured_type() {
    const int type_int = helix::DisplaySettingsManager::instance().get_screensaver_type();
    return static_cast<ScreensaverType>(helix::ui::clamp_screensaver_type(type_int));
}

helix::ui::SaverBase* ScreensaverManager::find(ScreensaverType type) const {
    for (const auto& saver : screensavers_) {
        if (saver->type() == type) {
            return saver.get();
        }
    }
    return nullptr;
}

helix::ui::BoardFacts
ScreensaverManager::board_facts(const helix::PlatformCapabilities& caps) const {
    return helix::ui::current_board_facts(caps, host_.display_backend);
}

helix::ui::SaverCpuPlan ScreensaverManager::cpu_plan(const helix::ui::SaverBase& saver,
                                                     bool printing) const {
    return helix::ui::saver_cpu_plan(cores_, fast_cores_, efficiency_cores_only_, printing,
                                     saver.max_threads());
}

ScreensaverManager::StartPlan ScreensaverManager::plan_start(const helix::ui::SaverBase& saver,
                                                             const helix::ui::ScreensaverInfo& info,
                                                             size_t threads) {
    const helix::ui::SaverEnvOverrides env = helix::ui::saver_env_overrides();
    budget_override_.reset();
    if (env.budget_pct) {
        budget_override_ = static_cast<double>(*env.budget_pct) / 100.0;
    }
    if (env.level) {
        if (*env.level < saver.level_count()) {
            spdlog::info("[ScreensaverManager] HELIX_SCREENSAVER_LEVEL={} runs {} at that level "
                         "with the gate off",
                         *env.level, info.name);
            return {*env.level, false, false};
        }
        spdlog::warn("[ScreensaverManager] Ignoring HELIX_SCREENSAVER_LEVEL={}: {} has levels 0 "
                     "to {}",
                     *env.level, info.name, saver.level_count() - 1);
    }

    std::optional<SaverLevelEntry> stored;
    const helix::Config* config = helix::Config::get_instance();
    stored = helix::ui::load_level_entry(*config, info.name);

    const SaverLevelEntry entry =
        helix::ui::start_entry(stored, version_, board_, saver.level_count(), threads);
    return {entry.level, entry.too_heavy, true};
}

void ScreensaverManager::begin_gate(const StartPlan& plan) {
    gate_enabled_ = plan.gated;
    gated_level_ = active_->level();
    requested_level_ = gated_level_;
    level_ceiling_ = 0;
    over_windows_ = 0;
    comfort_.reset();
    const CpuSample now = cpu_clock_();
    session_.begin(now, baseline_.rate());
    last_sample_ns_ = now.wall_ns;
    sampled_ = true;
}

void ScreensaverManager::on_idle_check_tick() {
    if (sampled_ && wall_clock_() - last_sample_ns_ < kSampleIntervalNs) {
        return;
    }
    const CpuSample now = cpu_clock_();
    last_sample_ns_ = now.wall_ns;
    sampled_ = true;

    step_print_latch();

    if (!active_ || !active_->is_active()) {
        if (black_screen_type_ == ScreensaverType::OFF) {
            baseline_.add(now);
        }
        return;
    }

    // A print starting or ending, or a saver left short of threads, changes the threads from
    // the next frame on, gated or not; a window measured on the old count says nothing about
    // the new budget.
    const bool printing = host_.is_printing && host_.is_printing();
    const helix::ui::SaverCpuPlan cpu = cpu_plan(*active_, printing);
    if (cpu.threads != planned_threads_) {
        planned_threads_ = cpu.threads;
        active_->set_threads(cpu.threads);
        session_.restart_window(now);
        over_windows_ = 0;
        comfort_.reset();
        return;
    }
    if (!gate_enabled_) {
        return;
    }
    if (active_->level() != gated_level_) {
        // The saver applied a different level: measure that level on its own.
        gated_level_ = active_->level();
        session_.restart_window(now);
        over_windows_ = 0;
        comfort_.reset();
        return;
    }

    const std::optional<double> share = session_.add(now);
    // While a step-down waits for the saver's next natural break, windows only keep closing.
    if (!share || requested_level_ != gated_level_) {
        return;
    }

    const double budget = budget_override_.value_or(cpu.budget_share);
    const GateDecision decision =
        helix::ui::decide_saver_level(*share, budget, gated_level_, active_->level_count());
    if (decision == GateDecision::KEEP) {
        over_windows_ = 0;
    } else if (++over_windows_ < helix::ui::saver_windows_to_act(decision, printing)) {
        comfort_.reset();
        spdlog::debug("[ScreensaverManager] {} used {:.1f}% of a core against a {:.1f}% budget "
                      "({} of {} windows)",
                      active_info_->name, *share * 100.0, budget * 100.0, over_windows_,
                      helix::ui::saver_windows_to_act(decision, printing));
        return;
    }
    switch (decision) {
    case GateDecision::KEEP:
        // Comfort at this rung accumulates toward raising the level again: a
        // stored low level was earned under whatever load ran then, and a
        // sustained quiet run says the board affords more now.
        comfort_.add(*share, budget);
        if (helix::ui::decide_saver_level_up(gated_level_, comfort_.streak(), level_ceiling_) ==
            GateDecision::STEP_UP) {
            requested_level_ = gated_level_ - 1;
            spdlog::info("[ScreensaverManager] {} steady at {:.1f}% of a {:.1f}% budget{}; "
                         "stepping up to level {}",
                         active_info_->name, *share * 100.0, budget * 100.0,
                         printing ? " while printing" : "", requested_level_);
            // A raise measured while printing says nothing about what the board
            // affords idle, so only an idle raise is recorded.
            if (!printing) {
                record_level(requested_level_, false);
            }
            active_->request_level(requested_level_);
        }
        return;
    case GateDecision::STEP_UP:
        // decide_saver_level never raises; a raise comes from the streak above.
        return;
    case GateDecision::STEP_DOWN:
        requested_level_ = gated_level_ + 1;
        level_ceiling_ = std::max(level_ceiling_, requested_level_);
        over_windows_ = 0;
        comfort_.reset();
        spdlog::info("[ScreensaverManager] {} used {:.1f}% of a core against a {:.1f}% budget{}; "
                     "stepping down to level {}",
                     active_info_->name, *share * 100.0, budget * 100.0,
                     printing ? " while printing" : "", requested_level_);
        // The print's budget says nothing about what the board affords idle.
        if (!printing) {
            record_level(requested_level_, false);
        }
        active_->request_level(requested_level_);
        return;
    case GateDecision::TOO_HEAVY: {
        // The default saver's last rung redraws only the cards whose digit changes, so what is
        // over budget is other work, and a black screen would cost the same.
        if (active_->type() == helix::ui::kDefaultScreensaverType) {
            over_windows_ = 0;
            spdlog::debug("[ScreensaverManager] {} is over budget at its lowest level; keeping it",
                          active_info_->name);
            return;
        }
        if (printing) {
            spdlog::warn("[ScreensaverManager] {} used {:.1f}% of a core at its lowest level "
                         "against a {:.1f}% budget while printing; giving way for this run",
                         active_info_->name, *share * 100.0, budget * 100.0);
        } else {
            spdlog::warn("[ScreensaverManager] {} used {:.1f}% of a core at its lowest level "
                         "against a {:.1f}% budget; it is too heavy for this board until the app "
                         "version or board changes",
                         active_info_->name, *share * 100.0, budget * 100.0);
            record_level(gated_level_, true);
        }
        count_run_end(helix::SaverRunEnd::TOO_HEAVY, gated_level_);
        const ScreensaverType type = active_->type();
        active_->stop();
        active_ = nullptr;
        active_info_ = nullptr;
        gate_enabled_ = false;
        // Unmarked, the saver would resolve to itself again. During a print the flip clock
        // takes over, since it shows the print and costs least; black only when it is stored
        // as too heavy.
        if (printing) {
            const ScreensaverType fallback = helix::ui::kDefaultScreensaverType;
            if (!too_heavy_for_identity(fallback)) {
                launch(fallback);
            } else {
                run_black_screen(type);
            }
        } else {
            const ScreensaverType fallback = runnable_type_for_identity(type);
            // The fallback itself can be marked before the screen wakes: the notice keeps
            // naming the first saver, and only what shows in its place moves on.
            const ScreensaverType shown = fallback == type ? ScreensaverType::OFF : fallback;
            if (too_heavy_notice_) {
                too_heavy_notice_->shown = shown;
            } else {
                too_heavy_notice_ = TooHeavyNotice{type, shown};
            }
            launch(fallback);
        }
        return;
    }
    }
}

void ScreensaverManager::run_black_screen(ScreensaverType type) {
    release_refresh_period();
    show_black_screen(type);
    count_run_start(helix::kSaverUsageBlackScreen);
    hold_screen();
}

void ScreensaverManager::show_black_screen(ScreensaverType type) {
    black_screen_.create();
    black_screen_type_ = type;
    gate_enabled_ = false;
}

void ScreensaverManager::record_level(size_t level, bool too_heavy) {
    helix::Config* config = helix::Config::get_instance();
    if (!active_info_) {
        return;
    }
    helix::ui::save_level_entry(*config, active_info_->name,
                                {level, too_heavy, version_, board_, planned_threads_});
}

void ScreensaverManager::hold_screen() {
    if (!holds_screen_) {
        helix::active_screen_hide_hold().acquire(lv_screen_active());
        holds_screen_ = true;
    }
}

void ScreensaverManager::release_screen() {
    if (holds_screen_) {
        holds_screen_ = false;
        helix::active_screen_hide_hold().release();
    }
}

void ScreensaverManager::hold_refresh_period() {
    if (!holds_refresh_period_) {
        helix::active_refresh_period_hold().acquire();
        holds_refresh_period_ = true;
    }
}

void ScreensaverManager::release_refresh_period() {
    if (holds_refresh_period_) {
        holds_refresh_period_ = false;
        helix::active_refresh_period_hold().release();
    }
}

#endif // HELIX_ENABLE_SCREENSAVER
