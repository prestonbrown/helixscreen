// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "async_lifetime_guard.h"
#include "core/subject.h"
#include "detection_source.h"
#include "json_fwd.h"
#include "lvgl/lvgl.h"
#include "subject_managed_panel.h"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace helix {
class IMoonrakerClient;
class PrinterState;
} // namespace helix

namespace helix::detection {

enum class DetectionPolicy { Off, NotifyOnly, DeferToSource };

/// What the UI should do with a detection, combining the per-source policy
/// with the global settings (enabled / pause on detect).
enum class DetectionResponse {
    Suppressed,      ///< detection off or source policy Off: show nothing
    WarnOnly,        ///< notify without pausing (or the source paused itself)
    PauseAndRespond, ///< pause the print (unless already paused) and respond
};

/// Registry of detection sources plus per-source policy and the UI presenter hook.
///
/// Sources route their (already main-thread-marshaled) events into the manager,
/// which consults the source's policy and invokes the presenter when warranted.
class DetectionManager {
  public:
    static DetectionManager& instance();

    /// Wire up Moonraker/PrinterState deps and register a post-connect hook that
    /// (re)probes detector capabilities once the WebSocket is up. The probe is NOT
    /// run here — at init() time (PrinterSession::init_panel_subjects) the WebSocket has
    /// not connected yet, so printer.objects.list would fail and capable_ would stay
    /// false forever. Hooking add_connected_observer() runs it after every connect.
    void init(helix::IMoonrakerClient* client, helix::PrinterState* state);

    /// Re-run each source's local capability probe, then hand every source
    /// this printer's printer.objects.list answer
    /// (DetectionSource::on_objects_listed). Idempotent; safe to call on every
    /// reconnect.
    void refresh_capabilities();

    /// Take ownership of a source, route its events here, default its policy to
    /// DeferToSource if one was not already set.
    void register_source(std::unique_ptr<DetectionSource> src);

    void set_policy(const std::string& source_id, DetectionPolicy p);
    DetectionPolicy policy(const std::string& source_id) const;

    bool any_available() const;
    bool any_pause_applicable() const;

    /// Classify what a detection from a source with policy @p p should do,
    /// from the global detection settings. Sources never decide this.
    DetectionResponse response_for(DetectionPolicy p) const;

    /// "Some detection source is capable on this printer" (integer 0/1),
    /// bindable from XML to gate detection UI.
    lv_subject_t* subject_detection_available() {
        return &detection_available_subject_;
    }

    /// "Some capable source does NOT pause the print by itself" (integer
    /// 0/1): the pause-on-detect setting governs those, so the row shows.
    /// Firmware-pausing sources escalate warn-only to the response modal
    /// instead, so for them the setting is inert and the row hides.
    lv_subject_t* subject_detection_pause_applicable() {
        return &detection_pause_applicable_subject_;
    }

    /// "A capable source has a switchable pre-print bed check" (integer 0/1),
    /// bindable from XML to gate the bed-check row.
    lv_subject_t* subject_bed_check_available() {
        return &bed_check_available_subject_;
    }

    /// The bed check's state as the printer last reported or accepted it
    /// (integer 0/1). Bound two-way by the settings row's toggle.
    lv_subject_t* subject_bed_check_enabled() {
        return &bed_check_enabled_subject_;
    }

    /// 0 while the printer's detection module is switched off as a whole: the
    /// bed check is then off and its own switch does nothing, so the row greys.
    lv_subject_t* subject_bed_check_switchable() {
        return &bed_check_switchable_subject_;
    }

    /// The level dropdown rows. "Available" is 1 only while the printer
    /// reports a level for that check; "level" is its selected index (0 High,
    /// 1 Low), the printer's value as last read or accepted. Never stored.
    lv_subject_t* subject_level_available(DetectionSource::LevelFeature f) {
        return &level_subjects_[static_cast<int>(f)].available;
    }
    lv_subject_t* subject_level(DetectionSource::LevelFeature f) {
        return &level_subjects_[static_cast<int>(f)].selected;
    }

    /// Ask the capable source for its levels and publish them; a check the
    /// printer reports none for hides its row. Called on connect and when the
    /// Safety settings page opens, since the status object is not subscribed.
    void refresh_levels();

    /// Set one check's level. The subject follows at once and goes back, with
    /// a toast carrying the printer's reason, if the printer refuses. Main
    /// thread. @return false when no capable source has levels.
    bool set_level(DetectionSource::LevelFeature feature, DetectionSource::Level level);

    /// The Spaghetti Detection switch: store the setting and hand it to every
    /// capable source, so a printer whose firmware detects by itself stops (or
    /// resumes) detecting too. Every caller that changes the switch goes
    /// through here. Main thread.
    void set_detection_enabled(bool enabled);

    /// Switch the printer's bed check. The subject follows at once and goes
    /// back, with a toast carrying the printer's reason, if the printer
    /// refuses. @p on_accepted runs on the main thread once it accepts.
    /// Main thread.
    /// @return false when no capable source has a bed check, so nothing was sent
    bool set_bed_check_enabled(bool enabled, std::function<void()> on_accepted = {});

    /// Ask the capable source for the bed check's state and publish it.
    void refresh_bed_check();

    /// Whether the print is paused because a capable source detected
    /// something (DetectionSource::explains_current_pause()).
    bool pause_explained_by_detection() const;

    /// Whether the named registered source exposes tuning
    /// (DetectionSource::can_tune()). Lets generic presenters offer a Tune
    /// button without naming any vendor's source id.
    bool source_can_tune(const std::string& source_id) const;

    /// Ask the named registered source to lower its sensitivity. No-op when
    /// the id is unknown or the source cannot tune.
    void tune_source(const std::string& source_id);

    using Presenter = std::function<void(const DetectionEvent&, DetectionPolicy)>;
    void set_presenter(Presenter p) {
        presenter_ = std::move(p);
    }

    void reset_for_test();

    /// Test seam: feed a printer.objects.list "objects" array directly and apply
    /// it the way the live probe does (without a live MoonrakerClient).
    /// Returns any_available() afterwards.
    bool apply_objects_list_for_test(const nlohmann::json& objects);

  private:
    DetectionManager() = default;

    void on_event(const DetectionEvent& e);

    /// Hand a printer.objects.list "objects" array to every source, then
    /// republish availability.
    void apply_objects_list(const nlohmann::json& objects);

    /// Init + register the availability subject on first use; re-init would
    /// wipe observers bound since the first call, so only the flag gates it.
    void ensure_availability_subject();

    /// Push any_available() / pause-applicability into the subjects and run
    /// the one-time preference seed when a capable source exists.
    void update_availability();

    /// One-time copy of the printer's stored detection preference into the
    /// settings, the first start where a capable source exists.
    void maybe_seed_settings();

    /// Ask every capable source for its printer's own detection switch and
    /// send the stored setting only to one that differs: a resend rewrites
    /// the printer's config, and on some printers lights the chamber mid-print.
    void reconcile_detection_enabled();

    /// The capable source with a bed check, or nullptr.
    DetectionSource* bed_check_source() const;

    DetectionSource* levels_source() const;
    static void show_bed_check_refusal(const std::string& refusal);
    static void show_level_refusal(const std::string& refusal);
    void clear_level_subjects();
    /// Forget everything read from or sent to the previous printer.
    void reset_printer_subjects();

    struct LevelSubjects {
        helix::Subject available{};
        helix::Subject selected{};
        int pending_sets = 0; ///< set_level() calls the printer has not answered
        unsigned epoch = 0;   ///< bumped by every set_level() and by its answer
    };
    LevelSubjects level_subjects_[2];

    SubjectManager subjects_;
    helix::Subject detection_available_subject_{};
    helix::Subject detection_pause_applicable_subject_{};
    helix::Subject bed_check_available_subject_{};
    helix::Subject bed_check_enabled_subject_{};
    helix::Subject bed_check_switchable_subject_{};
    bool availability_subject_ready_ = false;

    helix::IMoonrakerClient* client_ = nullptr;
    helix::PrinterState* state_ = nullptr;

    std::vector<std::unique_ptr<DetectionSource>> sources_;
    std::map<std::string, DetectionPolicy> policies_;
    Presenter presenter_;

    helix::AsyncLifetimeGuard lifetime_;
};

/// The Spaghetti Detection switch on the settings screen: stores the setting
/// and tells any printer whose own detector follows it
/// (DetectionManager::set_detection_enabled). A free function so the screen
/// links on builds that leave detection out, where it only stores the setting.
void apply_detection_switch(bool enabled);

/// The Bed Check switch on the same screen: asks the printer to turn its own
/// bed check on or off (DetectionManager::set_bed_check_enabled). Free for the
/// same reason as apply_detection_switch().
void apply_bed_check_switch(bool enabled);

/// A level dropdown on the same screen: @p selected is the dropdown index
/// (0 High, 1 Low). DetectionManager::set_level().
void apply_detection_level(DetectionSource::LevelFeature feature, int selected);

/// The screen opened: DetectionManager::refresh_levels().
void refresh_detection_levels();

} // namespace helix::detection
