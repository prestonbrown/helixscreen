// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_calibration_routine_overlay.h"

#include "ui_calibration_time.h"
#include "ui_callback_helpers.h"
#include "ui_emergency_stop.h"
#include "ui_modal.h"
#include "ui_nav.h"

#include "app_globals.h"
#include "bed_plate_context.h"
#include "calibration_catalog_inputs.h"
#include "calibration_history_store.h"
#include "calibration_intro_text.h"
#include "config.h"
#include "connection_state.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "first_run_tour.h"
#include "i_moonraker_api.h"
#include "klippy_state.h"
#include "moonraker_error.h"
#include "notice.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>

namespace helix::ui {

namespace cal = helix::calibration;

namespace {
constexpr const char* kTag = "[CalibrationRoutine]";
} // namespace

bool resume_opens_itself(const ResumeGate& gate) {
    return !gate.job_holds_machine && !gate.modal_up && !gate.setup_running &&
           !gate.opened_this_session;
}

CalibrationRoutineOverlay& get_calibration_routine_overlay() {
    return helix::lazy_global<CalibrationRoutineOverlay>("CalibrationRoutineOverlay");
}

void CalibrationRoutineOverlay::add_int(helix::Subject& subject, int initial, std::string name) {
    names_.push_back(std::move(name));
    UI_MANAGED_SUBJECT_INT(subject, initial, names_.back().c_str(), subjects_);
}

void CalibrationRoutineOverlay::add_string(helix::Subject& subject, char* buf, size_t size,
                                           std::string name) {
    names_.push_back(std::move(name));
    UI_MANAGED_SUBJECT_STRING_N(subject, buf, size, "", names_.back().c_str(), subjects_);
}

void CalibrationRoutineOverlay::set_text(helix::Subject& subject, const std::string& text) {
    lv_subject_set_string(&subject, text.c_str());
}

void CalibrationRoutineOverlay::init_subjects() {
    add_int(page_, 0, "cal_routine_page");
    add_string(title_, title_buf_, kShortLen, "cal_routine_title");
    add_string(desc_, desc_buf_, kLongLen, "cal_routine_desc");
    add_string(warning_, warning_buf_, kLongLen, "cal_routine_warning");
    add_int(has_warning_, 0, "cal_routine_has_warning");
    add_string(last_, last_buf_, kShortLen, "cal_routine_last");
    add_int(variant_count_, 0, "cal_routine_variant_count");
    add_int(variant_subj_, 0, "cal_routine_variant");
    for (size_t i = 0; i < kMaxVariants; ++i) {
        add_string(variant_labels_[i], variant_bufs_[i], kShortLen,
                   "cal_routine_variant_label_" + std::to_string(i));
    }
    add_string(time_, time_buf_, kShortLen, "cal_routine_time");
    add_int(step_count_, 0, "cal_routine_step_count");
    add_int(micro_hidden_, 0, "cal_routine_micro_hidden");
    for (size_t i = 0; i < cal::kRoutineIntroSteps; ++i) {
        add_string(steps_[i], step_bufs_[i], kLongLen, "cal_routine_step_" + std::to_string(i));
    }
    add_int(power_cycle_, 0, "cal_routine_power_cycle");
    add_int(loud_, 0, "cal_routine_loud");
    add_int(art_, 0, "cal_routine_art");
    add_int(busy_subj_, 0, "cal_routine_busy");
    add_string(phase_, phase_buf_, kLongLen, "cal_routine_phase");
    add_string(detail_, detail_buf_, kLongLen, "cal_routine_detail");
    add_int(progress_, 0, "cal_routine_progress");
    add_int(stop_hidden_, 1, "cal_routine_stop_hidden");
    add_string(primary_, primary_buf_, kShortLen, "cal_routine_primary");
    add_int(primary_hidden_, 1, "cal_routine_primary_hidden");

    // Runs from StaticSubjectRegistry::deinit_all(), which may come after
    // StaticPanelRegistry has destroyed the overlay.
    StaticSubjectRegistry::instance().register_deinit("CalibrationRoutineOverlay", []() {
        if (auto* self = helix::lazy_global_if_exists<CalibrationRoutineOverlay>()) {
            self->klippy_obs_.reset();
            self->connection_obs_.reset();
            self->step_.reset();
            self->ctx_.reset();
            self->holds_.release();
            self->resume_opened_this_session_ = false;
            self->resume_noticed_this_session_ = false;
            self->subjects_.deinit_all();
            self->subjects_initialized_ = false;
        }
    });
}

lv_obj_t* CalibrationRoutineOverlay::create(lv_obj_t* parent) {
    lv_obj_t* root = OverlayBase::create(parent);
    if (root) {
        helix::nav::set_overlay_width_unmanaged(root);
    }
    return root;
}

bool CalibrationRoutineOverlay::load(const std::string& step_id) {
    auto& state = get_printer_state();
    auto routine = cal::find_routine(state.get_discovery(), step_id);
    if (!routine) {
        spdlog::warn("{} {} is not offered on this printer", kTag, step_id);
        return false;
    }
    const auto steps = cal::current_printer_steps(state);
    const cal::StepInfo* found = nullptr;
    for (const auto& s : steps) {
        if (step_id == s.id) {
            found = &s;
            break;
        }
    }
    if (!found) {
        spdlog::warn("{} {} is not in this printer's catalog", kTag, step_id);
        return false;
    }
    routine_ = std::move(routine);
    info_ = *found;
    return true;
}

bool CalibrationRoutineOverlay::open(const std::string& step_id) {
    if (!subjects_initialized_) {
        init_subjects();
        subjects_initialized_ = true;
    }
    if (busy() || mode_ == Mode::Resume) {
        // One routine at a time: show the one under way.
        show_screen();
        return true;
    }
    // A routine waiting after its power cycle opens where it stopped.
    const auto& waiting = cal::CalibrationHistory::instance().resume();
    if (waiting && waiting->routine == step_id) {
        return open_resume(*waiting);
    }
    if (!load(step_id)) {
        return false;
    }
    variant_ = 0;
    publish_intro();
    set_mode(Mode::Intro);
    show_screen();
    return true;
}

bool CalibrationRoutineOverlay::open_resume(const cal::ResumePoint& point) {
    if (!subjects_initialized_) {
        init_subjects();
        subjects_initialized_ = true;
    }
    if (busy()) {
        return true;
    }
    if (!load(point.routine) || point.variant < 0 ||
        static_cast<size_t>(point.variant) >= routine_->variants.size()) {
        return false;
    }
    variant_ = point.variant;
    resume_at_ = static_cast<size_t>(point.action);
    publish_intro();
    set_mode(Mode::Resume);
    spdlog::info("{} {} waits to go on at action {} after a power cycle", kTag, point.routine,
                 point.action);
    show_screen();
    return true;
}

void CalibrationRoutineOverlay::show_screen() {
    show(lv_screen_active());
    // The header title and the footer status lines start from their static
    // text when the XML builds: publish the bound values again over it.
    lv_subject_notify(&title_);
    lv_subject_notify(&time_);
    lv_subject_notify(&primary_);
}

void CalibrationRoutineOverlay::publish_intro() {
    const auto* about = cal::routine_info(routine_->id);
    set_text(title_, lv_tr(info_.name));
    set_text(desc_, about ? lv_tr(about->description) : "");
    const bool warn = about && about->warning[0] != '\0';
    set_text(warning_, warn ? lv_tr(about->warning) : "");
    lv_subject_set_int(&has_warning_, warn ? 1 : 0);
    const auto last = cal::last_run_month_day(routine_->id);
    set_text(last_, last ? fmt::format(lv_tr("Last run {}"), *last) : lv_tr("Never run"));
    const size_t count = std::min(routine_->variants.size(), kMaxVariants);
    for (size_t i = 0; i < count; ++i) {
        set_text(variant_labels_[i], lv_tr(routine_->variants[i].label));
    }
    lv_subject_set_int(&variant_count_, static_cast<int>(count));
    lv_subject_set_int(&micro_hidden_, count < 2 ? 1 : 0);
    lv_subject_set_int(&variant_subj_, variant_);
    set_text(time_, info_.needs_hands ? cal::time_you_line(info_.minutes)
                                      : cal::time_away_line(cal::AwayKind::Runs, info_.minutes));
    int steps = 0;
    for (size_t i = 0; about && i < cal::kRoutineIntroSteps && about->steps[i]; ++i) {
        set_text(steps_[i], lv_tr(about->steps[i]));
        ++steps;
    }
    lv_subject_set_int(&step_count_, steps);
    lv_subject_set_int(&power_cycle_, info_.power_cycle ? 1 : 0);
    lv_subject_set_int(&loud_, info_.loud ? 1 : 0);
}

void CalibrationRoutineOverlay::set_mode(Mode mode) {
    mode_ = mode;
    lv_subject_set_int(&page_, mode == Mode::Intro ? 0 : 1);
    switch (mode) {
    case Mode::Intro:
        holds_.release();
        break;
    case Mode::Running:
        lv_subject_set_int(&stop_hidden_, 0);
        lv_subject_set_int(&primary_hidden_, 1);
        lv_subject_set_int(&art_, 0);
        lv_subject_set_int(&busy_subj_, 1);
        lv_subject_set_int(&progress_, 0);
        set_text(detail_, "");
        holds_.apply({/*machine_busy=*/true, /*hands_on=*/false});
        break;
    case Mode::Resume:
        lv_subject_set_int(&stop_hidden_, 1);
        lv_subject_set_int(&primary_hidden_, 0);
        lv_subject_set_int(&art_, static_cast<int>(cal::RoutineArt::Power));
        lv_subject_set_int(&busy_subj_, 0);
        set_text(phase_, lv_tr("The printer is back"));
        set_text(detail_, lv_tr("Continue from where it stopped."));
        set_text(primary_, lv_tr("Continue"));
        holds_.release();
        break;
    case Mode::Ended:
        lv_subject_set_int(&stop_hidden_, 1);
        lv_subject_set_int(&primary_hidden_, 0);
        lv_subject_set_int(&art_, 0);
        lv_subject_set_int(&busy_subj_, 0);
        set_text(primary_, lv_tr("Done"));
        holds_.release();
        break;
    }
}

void CalibrationRoutineOverlay::choose_variant(int index) {
    if (mode_ != Mode::Intro || !routine_ || index < 0 ||
        static_cast<size_t>(index) >= routine_->variants.size()) {
        return;
    }
    variant_ = index;
    lv_subject_set_int(&variant_subj_, index);
}

void CalibrationRoutineOverlay::start() {
    if (busy() || !routine_ || (mode_ != Mode::Intro && mode_ != Mode::Resume)) {
        return;
    }
    // A print can start while the intro is open (Mainsail, the job queue).
    if (lv_subject_get_int(
            get_printer_state().print_state().get_machine_motion_blocked_subject()) != 0) {
        publish_notice({NoticeSeverity::WARNING, lv_tr("Cannot calibrate while printing"), 3000});
        return;
    }
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        spdlog::warn("{} No API; cannot start {}", kTag, routine_->id);
        return;
    }
    const size_t start_at = mode_ == Mode::Resume ? resume_at_ : 0;
    // The intro is the one question before the machine moves.
    mark_bed_cleared();
    step_ = std::make_unique<cal::ScriptedStep>(info_, *routine_, static_cast<size_t>(variant_),
                                                *this, start_at);
    ctx_ = std::make_unique<cal::StepContext>(cal::StepContext{
        *api, [this](const cal::StepProgress& p) { on_progress(p); },
        [this](cal::StepOutcome o) { on_done(std::move(o)); }, [this]() { stop(); }, 0, 1});
    set_text(phase_, lv_tr(info_.name));
    set_mode(Mode::Running);
    step_->start(*ctx_);
}

void CalibrationRoutineOverlay::on_progress(const cal::StepProgress& p) {
    set_text(phase_, p.phase);
    if (p.percent >= 0) {
        lv_subject_set_int(&progress_, p.percent);
    }
    // A prompt or power cycle sets its own art; every other action works.
    lv_subject_set_int(&art_, 0);
    lv_subject_set_int(&busy_subj_, 1);
    lv_subject_set_int(&primary_hidden_, 1);
    set_text(detail_, "");
    holds_.apply({/*machine_busy=*/true, /*hands_on=*/false});
}

void CalibrationRoutineOverlay::prompt(const cal::RoutineAction& action,
                                       std::function<void()> answered) {
    answered_ = std::move(answered);
    lv_subject_set_int(&art_, static_cast<int>(action.art));
    lv_subject_set_int(&busy_subj_, 0);
    set_text(primary_, lv_tr(action.button));
    lv_subject_set_int(&primary_hidden_, 0);
    holds_.apply({/*machine_busy=*/false, /*hands_on=*/true});
}

void CalibrationRoutineOverlay::keep_resume_point(std::optional<cal::ResumePoint> point) {
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        cal::CalibrationHistory::instance().set_resume(*api, std::move(point));
    }
}

void CalibrationRoutineOverlay::keep_armed(bool armed, const std::string& routine, size_t variant) {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        return;
    }
    if (!armed) {
        cal::CalibrationHistory::instance().set_armed(*api, std::nullopt);
        return;
    }
    char at[32];
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    std::strftime(at, sizeof(at), "%Y-%m-%d %H:%M:%S", &tm);
    cal::CalibrationHistory::instance().set_armed(
        *api, cal::ArmedRoutine{routine, static_cast<int>(variant), at,
                                get_printer_state().network_state().klippy_eventtime()});
}

bool CalibrationRoutineOverlay::firmware_waits_for(const std::string& routine,
                                                   size_t variant) const {
    const auto& armed = cal::CalibrationHistory::instance().armed();
    return armed && armed->routine == routine && armed->variant == static_cast<int>(variant);
}

void CalibrationRoutineOverlay::when_printer_back(std::function<void()> back) {
    printer_back_ = std::move(back);
    latch_.reset();
    lv_subject_set_int(&art_, static_cast<int>(cal::RoutineArt::Power));
    lv_subject_set_int(&busy_subj_, 1);
    set_text(detail_, lv_tr("This screen goes on once the printer is back."));
    holds_.apply({/*machine_busy=*/false, /*hands_on=*/true});
    watch_printer();
}

void CalibrationRoutineOverlay::watch_printer() {
    auto& net = get_printer_state().network_state();
    const auto lifetime = get_printer_state().get_subjects_lifetime();
    klippy_obs_ = observe<int>(
        net.get_klippy_state_subject(), this,
        [](CalibrationRoutineOverlay* self, int) { self->on_printer_state(); }, lifetime);
    connection_obs_ = observe<int>(
        net.get_printer_connection_state_subject(), this,
        [](CalibrationRoutineOverlay* self, int) { self->on_printer_state(); }, lifetime);
}

void CalibrationRoutineOverlay::on_printer_state() {
    if (!printer_back_) {
        return;
    }
    auto& net = get_printer_state().network_state();
    const bool ready =
        static_cast<KlippyState>(lv_subject_get_int(net.get_klippy_state_subject())) ==
        KlippyState::READY;
    const bool connected = static_cast<ConnectionState>(
                               lv_subject_get_int(net.get_printer_connection_state_subject())) ==
                           ConnectionState::CONNECTED;
    if (!latch_.update(connected, ready)) {
        return;
    }
    auto back = std::move(printer_back_);
    printer_back_ = nullptr;
    // An observer callback: go on after it returns, not inside it.
    helix::ui::queue_update("CalibrationRoutineOverlay::printer_back", [back]() { back(); });
}

void CalibrationRoutineOverlay::cancel() {
    answered_ = nullptr;
    printer_back_ = nullptr;
    klippy_obs_.reset();
    connection_obs_.reset();
}

void CalibrationRoutineOverlay::on_done(cal::StepOutcome outcome) {
    const std::string name = lv_tr(info_.name);
    switch (outcome.kind) {
    case cal::StepOutcome::Kind::Finished:
        set_text(phase_, fmt::format(lv_tr("{} finished"), name));
        set_text(detail_, outcome.result.summary);
        lv_subject_set_int(&progress_, 100);
        if (IMoonrakerAPI* api = get_moonraker_api()) {
            cal::CalibrationHistory::instance().record(*api, info_.id, outcome.result.summary,
                                                       outcome.result.values);
        }
        break;
    case cal::StepOutcome::Kind::Failed:
        set_text(phase_, fmt::format(lv_tr("{} did not finish"), name));
        set_text(detail_, outcome.cause.empty()
                              ? outcome.message
                              : fmt::format("{} ({})", outcome.message, outcome.cause));
        break;
    case cal::StepOutcome::Kind::Skipped:
    case cal::StepOutcome::Kind::Aborted:
        set_text(phase_, fmt::format(lv_tr("{} stopped"), name));
        set_text(detail_, "");
        break;
    }
    spdlog::info("{} {} ended ({})", kTag, info_.id, static_cast<int>(outcome.kind));
    release_step();
    set_mode(Mode::Ended);
}

void CalibrationRoutineOverlay::release_step() {
    cancel();
    // The step may be reporting from inside its own call stack: free it after.
    std::shared_ptr<cal::ScriptedStep> step(std::move(step_));
    std::shared_ptr<cal::StepContext> ctx(std::move(ctx_));
    helix::ui::queue_update("CalibrationRoutineOverlay::release_step", [step, ctx]() {});
}

void CalibrationRoutineOverlay::stop() {
    if (!step_) {
        return;
    }
    if (step_->firmware_armed() && !step_->abort_restarts_firmware()) {
        // The firmware remembers the first run until Klipper restarts, and
        // the next run of the same command would calibrate at once.
        ConfirmOptions options;
        options.cancel_text = lv_tr("Stop only");
        options.on_cancel = [this]() {
            if (step_) {
                step_->abort();
            }
        };
        modal_confirm(
            lv_tr("Stop calibration?"),
            lv_tr("The printer keeps waiting for the second run until Klipper "
                  "restarts, and a later run would calibrate at once, wherever the "
                  "printhead is. Restart Klipper to clear it?"),
            ModalSeverity::Warning, lv_tr("Restart Klipper"),
            [this]() {
                if (step_) {
                    step_->abort();
                }
                restart_klipper_to_clear();
            },
            options);
        return;
    }
    if (!step_->abort_restarts_firmware()) {
        step_->abort();
        return;
    }
    modal_confirm(lv_tr("Stop calibration?"),
                  lv_tr("The printer is running the calibration. Stopping it now stops the "
                        "printer at once and restarts its firmware."),
                  ModalSeverity::Warning, lv_tr("Stop"),
                  [this]() {
                      if (step_) {
                          step_->abort();
                      }
                  },
                  {});
}

void CalibrationRoutineOverlay::restart_klipper_to_clear() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        return;
    }
    spdlog::info("{} Restarting Klipper to clear the firmware's waiting calibration", kTag);
    begin_expected_klippy_restart("Restarting Klipper...", api);
    api->restart_klipper([]() { spdlog::debug("[CalibrationRoutine] Klipper restart sent"); },
                         [](const MoonrakerError& err) {
                             spdlog::warn("[CalibrationRoutine] Klipper restart failed: {}",
                                          err.message);
                         });
}

void CalibrationRoutineOverlay::primary() {
    switch (mode_) {
    case Mode::Running:
        if (answered_) {
            auto answered = std::move(answered_);
            answered_ = nullptr;
            answered();
        }
        return;
    case Mode::Resume:
        start();
        return;
    case Mode::Ended:
    case Mode::Intro:
        set_mode(Mode::Intro);
        helix::nav::go_back();
        return;
    }
}

void CalibrationRoutineOverlay::back() {
    if (mode_ == Mode::Resume) {
        // Leaving the resume page gives the routine up.
        spdlog::info("{} {} given up after its power cycle", kTag, info_.id);
        keep_resume_point(std::nullopt);
        set_mode(Mode::Intro);
    } else if (mode_ == Mode::Ended) {
        set_mode(Mode::Intro);
    }
    // A running routine keeps running; reopening its tile shows it.
    helix::nav::go_back();
}

void init_calibration_routine_handlers() {
    register_xml_callbacks({
        {"on_firmware_routine_clicked",
         [](lv_event_t* e) {
             const char* id = static_cast<const char*>(lv_event_get_user_data(e));
             if (id && !get_calibration_routine_overlay().open(id)) {
                 publish_notice({NoticeSeverity::WARNING,
                                 lv_tr("This calibration is not available on this printer"), 3000});
             }
         }},
        {"on_cal_routine_variant",
         [](lv_event_t* e) {
             const char* index = static_cast<const char*>(lv_event_get_user_data(e));
             get_calibration_routine_overlay().choose_variant(index ? std::atoi(index) : -1);
         }},
        {"on_cal_routine_start", [](lv_event_t*) { get_calibration_routine_overlay().start(); }},
        {"on_cal_routine_stop", [](lv_event_t*) { get_calibration_routine_overlay().stop(); }},
        {"on_cal_routine_primary",
         [](lv_event_t*) { get_calibration_routine_overlay().primary(); }},
        {"on_cal_routine_back", [](lv_event_t*) { get_calibration_routine_overlay().back(); }},
    });

    // A routine that stopped for a power cycle is picked up once the history
    // the reconnect reads back holds its resume point. It opens by itself at
    // most once per app session and only over nothing that matters; otherwise
    // one notice says so, and its tile on the Calibration screen leads back.
    // A routine still waiting in this process goes on through its own wait.
    static ObserverGuard resume_obs;
    auto& history = cal::CalibrationHistory::instance();
    if (lv_subject_t* version = history.version_subject()) {
        resume_obs = observe<int>(
            version, &history,
            [](cal::CalibrationHistory* h, int) {
                if (!h->loaded() || !h->resume()) {
                    return;
                }
                auto& overlay = get_calibration_routine_overlay();
                if (overlay.busy() || overlay.resume_shown()) {
                    return;
                }
                const cal::ResumePoint point = *h->resume();
                helix::ui::queue_update("CalibrationRoutineOverlay::resume", [point]() {
                    auto& o = get_calibration_routine_overlay();
                    if (o.busy() || o.resume_shown()) {
                        return;
                    }
                    if (!cal::find_routine(get_printer_state().get_discovery(), point.routine)) {
                        spdlog::warn("{} {} cannot resume on this printer; dropping it", kTag,
                                     point.routine);
                        o.keep_resume_point(std::nullopt);
                        return;
                    }
                    ResumeGate gate;
                    gate.job_holds_machine =
                        lv_subject_get_int(get_printer_state()
                                               .print_state()
                                               .get_machine_motion_blocked_subject()) != 0;
                    gate.modal_up = Modal::get_top() != nullptr;
                    Config* config = Config::get_instance();
                    gate.setup_running = (config && config->is_wizard_required()) ||
                                         tour::FirstRunTour::instance().is_running();
                    gate.opened_this_session = o.resume_opened_this_session_;
                    if (resume_opens_itself(gate) && o.open_resume(point)) {
                        o.resume_opened_this_session_ = true;
                        return;
                    }
                    if (!o.resume_noticed_this_session_) {
                        o.resume_noticed_this_session_ = true;
                        publish_notice({NoticeSeverity::INFO,
                                        lv_tr("A calibration is waiting to continue. Open it "
                                              "from Calibration."),
                                        6000});
                    }
                });
            },
            history.version_lifetime());
        // A firmware hold (FirmwareHold::Arms) lasts until Klipper restarts.
        // A restart seen live clears the kept one; so does a host reboot since
        // it was kept, which Klipper's eventtime reading lower shows.
        static ObserverGuard armed_history_obs;
        armed_history_obs = observe<int>(
            version, &history,
            [](cal::CalibrationHistory* h, int) {
                if (!h->loaded() || !h->armed()) {
                    return;
                }
                const double now = get_printer_state().network_state().klippy_eventtime();
                if (!host_rebooted_since(h->armed()->klippy_eventtime, now)) {
                    return;
                }
                helix::ui::queue_update("CalibrationRoutineOverlay::armed_rebooted", []() {
                    auto& hist = cal::CalibrationHistory::instance();
                    if (IMoonrakerAPI* api = get_moonraker_api(); api && hist.armed()) {
                        spdlog::info("{} The printer rebooted since {} was armed; the firmware "
                                     "no longer waits",
                                     kTag, hist.armed()->routine);
                        hist.set_armed(*api, std::nullopt);
                    }
                });
            },
            history.version_lifetime());
        static KlipperRestartWatch restart_watch;
        static ObserverGuard armed_klippy_obs;
        static ObserverGuard armed_connection_obs;
        const auto on_state = [](CalibrationRoutineOverlay*, int) {
            auto& net = get_printer_state().network_state();
            const bool connected =
                static_cast<ConnectionState>(lv_subject_get_int(
                    net.get_printer_connection_state_subject())) == ConnectionState::CONNECTED;
            const bool ready =
                static_cast<KlippyState>(lv_subject_get_int(net.get_klippy_state_subject())) ==
                KlippyState::READY;
            if (!restart_watch.update(connected, net.klippy_state_reported(), ready)) {
                return;
            }
            auto& hist = cal::CalibrationHistory::instance();
            if (!hist.armed()) {
                return;
            }
            helix::ui::queue_update("CalibrationRoutineOverlay::armed_restart", []() {
                auto& h = cal::CalibrationHistory::instance();
                if (IMoonrakerAPI* api = get_moonraker_api(); api && h.armed()) {
                    spdlog::info("{} Klipper restarted; the firmware no longer waits for {}", kTag,
                                 h.armed()->routine);
                    h.set_armed(*api, std::nullopt);
                }
            });
        };
        auto& net = get_printer_state().network_state();
        const auto lifetime = get_printer_state().get_subjects_lifetime();
        auto* overlay = &get_calibration_routine_overlay();
        armed_klippy_obs =
            observe<int>(net.get_klippy_state_subject(), overlay, on_state, lifetime);
        armed_connection_obs =
            observe<int>(net.get_printer_connection_state_subject(), overlay, on_state, lifetime);
        StaticSubjectRegistry::instance().register_deinit("CalibrationRoutineResume", []() {
            resume_obs.reset();
            armed_history_obs.reset();
            armed_klippy_obs.reset();
            armed_connection_obs.reset();
        });
    }
}

} // namespace helix::ui
