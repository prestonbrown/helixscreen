// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_print_status_tiles.h
 * @brief The print status printer tile's chips and the job tile's checklist,
 *        as subjects.
 *
 * Every chip's content comes from the pure decisions in print_status_chips.h,
 * the checklist rows from preprint_checklist.h, and the chips' places from the
 * shared CalloutPresenter, so this class only gathers readings, measures and
 * copies results into subjects the XML binds.
 *
 * Updates are coalesced: any number of requests in one frame lead to one pass
 * on the next timer tick. While nothing shows the tiles, or there is no tree, requests
 * do nothing and set_showing(Showing::Yes) brings the tiles current.
 *
 * @threading Main thread only.
 */

#pragma once

#include "async_lifetime_guard.h"
#include "callout_presenter.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "preprint_checklist.h"
#include "print_status_chips.h"
#include "printer_image_manager.h"
#include "printer_image_regions.h"
#include "src/ui/panel_widgets/exact_size_image.h"
#include "subject_managed_panel.h"

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace helix {
class PrinterState;
}

namespace helix::ui {

/// The printer tile's chips, in the order their subjects are named.
enum class PrintStatusChip {
    Nozzle = 0,
    Bed,
    Chamber,
    PartFan,
    HotendFan,
    AuxFan,
    Light,
    SpeedFlow,
    OtherTools,
};
inline constexpr size_t kPrintStatusChipCount = 9;

/// The `<key>` in `ps_chip_<key>_*`, `ps_line_<key>` and `ps_glow_<key>`.
[[nodiscard]] const char* print_status_chip_key(PrintStatusChip chip);

class PrintStatusTiles {
  public:
    /// The printer picture the tile shows. `regions` is null for an untagged
    /// image or a custom photo, which docks every chip.
    struct Image {
        std::string path;
        int natural_w = 0;
        int natural_h = 0;
        const ImageRegions* regions = nullptr;
    };

    /// What the panel knows that the printer state does not.
    struct Host {
        std::function<lv_obj_t*()> root;
        /// Past pre-print: a heater leaving its band warns instead of working.
        std::function<bool()> printing;
        std::function<int()> speed_pct;
        std::function<int()> flow_pct;
        /// The speed/flow chip's text; required, the chip has no other source.
        std::function<std::string()> speed_text;
    };

    PrintStatusTiles(PrinterState& printer_state, Host host);
    ~PrintStatusTiles();

    PrintStatusTiles(const PrintStatusTiles&) = delete;
    PrintStatusTiles& operator=(const PrintStatusTiles&) = delete;

    /// Register every ps_* subject in `subjects` and start watching the
    /// readings the panel does not already forward.
    void init_subjects(SubjectManager& subjects);
    /// Stop watching; call before the subjects are freed.
    void deinit();

    /// The fans the panel classified; empty names have no chip.
    void set_fans(const std::string& part, const std::string& hotend, const std::string& aux);

    /// What the panel knows about who sees the tiles.
    enum class Showing {
        Yes,    ///< the panel is active
        InView, ///< deactivated: updates run only while its tree is still drawn
        No,     ///< nothing is drawn
    };
    /// Yes brings the chips and checklist current before returning, so no frame
    /// shows what they read while hidden.
    void set_showing(Showing showing);
    /// Schedule one chip pass and layout for the next tick.
    void request_update();
    /// Schedule a light pass over the heater chips, for readings such as temperature and
    /// duty that change every few hundred milliseconds. It reads only the heaters again
    /// and publishes them; the chips are placed again only if one no longer fits where
    /// the last layout put it, or changes whether it shows, sheds or glows.
    void request_heater_update();
    /// The same light pass over the fan and speed/flow chips.
    void request_value_update();
    /// A head's temperature or target moved: the light heater pass, the other-tools
    /// chip included where there are other heads.
    void request_extruder_update();
    /// Run the pending update now.
    void update_now();
    /// Re-read the collector's checklist and publish the rows.
    void refresh_checklist();
    /// The widget tree went away; forget its pointers and the pending update.
    void on_tree_destroyed();

    /// Where checklist input comes from; nullopt while there is no collector.
    void set_checklist_source(std::function<std::optional<PreprintChecklistInput>()> source) {
        checklist_source_ = std::move(source);
    }
    /// Where the printer picture comes from.
    void set_image_source(std::function<Image()> source) {
        image_source_ = std::move(source);
    }
    /// The picture the printer image manager displays, the default source.
    void use_displayed_image() {
        image_source_ = [this]() { return current_image(); };
        image_stale_ = true;
    }

    /// Full chip passes run; a heater pass is not one.
    [[nodiscard]] int layout_count() const {
        return layout_count_;
    }
    /// What the last layout pass decided, chip rects included.
    [[nodiscard]] const CalloutLayout& last_layout() const {
        return last_layout_;
    }

  private:
    static constexpr size_t kChipSubjectCount = 7;
    struct ChipSubjects {
        helix::Subject shown{};
        helix::Subject text{};
        helix::Subject tone{};
        helix::Subject glow{};
        helix::Subject progress{};
        helix::Subject line{};
        helix::Subject state{};
        char text_buf[96] = "";
        /// What paint_heat_chip() last wrote, so an unchanged reading writes no style.
        struct {
            bool valid = false;
            lv_color_t color{};
            bool warn = false;
            bool off_target = false;
        } painted;
    };
    /// A step name is a translated phase label: the longest is 41 bytes
    /// (Russian, two bytes a letter), and the rest is room for longer wording.
    static constexpr size_t kStepNameBufSize = 96;
    /// A step time is a translated duration: "99 ч 59 мин" is 15 bytes.
    static constexpr size_t kStepTimeBufSize = 32;
    struct StepSubjects {
        helix::Subject name{};
        helix::Subject time{};
        helix::Subject status{};
        char name_buf[kStepNameBufSize] = "";
        char time_buf[kStepTimeBufSize] = "";
    };
    /// Where a heater started climbing, for its progress bar.
    struct HeatStart {
        int target = 0;
        int start = 0;
    };

    void cancel_update_timer();
    /// Whether an update has anyone to show it to.
    bool showing() const;
    /// What the next tick's pass reads again; a full pass covers the others.
    enum PassBits : unsigned { kHeaterPass = 1, kValuePass = 2, kFullPass = 4 };
    void schedule_update(unsigned pass);
    /// A light pass over the chips `pass` names, from the last full pass's other inputs.
    void update_values(unsigned pass);
    /// Lay laid_out_ out, publish every chip from it and the toolhead text.
    void place_and_publish(const std::string& th_text);
    /// Publish every chip and the toolhead text from laid_out_ where last_layout_ has them.
    void publish_chips(const std::string& th_text);
    /// The width a chip needs in the current mode.
    int needed_width(size_t i, const CalloutPresenter::Chip& part) const;
    /// `labeled`: fan chips name their role ("Part 30%").
    std::array<ChipContent, kPrintStatusChipCount> decide_chips(bool show_power, bool labeled);
    void publish(PrintStatusChip chip, const ChipContent& c, bool shown, bool glow, bool line);
    /// Text, outline, bar and glow take get_heating_state_color() of the chip's heat state;
    /// a Warn chip keeps the amber its tone binds on text and outline. The other-tools chip
    /// lists several heads, so it takes the color only while one climbs.
    void paint_heat_chip(PrintStatusChip chip, const ChipContent& c);
    /// The active tool's badge ("T1") on a multi-tool printer, empty otherwise.
    std::string tool_badge() const;
    /// `target_shows` false: the reading alone, as the row below shows a heater.
    ChipContent heater(PrintStatusChip chip, bool show_power, bool target_shows = true);
    int heat_start(PrintStatusChip chip, int current, int target);
    /// Every head but the printing one, read for the other-tools chip.
    std::vector<OtherToolReading> other_tool_readings();
    /// Watches every extruder's reading and target, so a parked head's pre-heat redraws.
    void watch_extruders();
    ChipContent fan(PrintStatusChip chip, bool labeled);
    ChipContent speed_flow();
    /// The merged toolhead chip's text for the nozzle chip's text and the part fan.
    std::string toolhead_text(const std::string& nozzle_text);
    Image current_image() const;

    PrinterState& printer_state_;
    Host host_;
    AsyncLifetimeGuard lifetime_;
    CalloutPresenter presenter_;
    /// The printer picture's 1:1 cached copy for the size the layout gave it.
    ExactSizeImage exact_image_;

    std::array<ChipSubjects, kPrintStatusChipCount> chips_{};
    std::array<std::string, kChipSubjectCount * kPrintStatusChipCount> chip_names_{};
    helix::Subject image_src_{};
    char image_src_buf_[256] = "";
    helix::Subject callout_mode_{};
    helix::Subject toolhead_merged_{};
    helix::Subject toolhead_text_{};
    char toolhead_text_buf_[48] = "";

    std::array<StepSubjects, kPreprintChecklistMaxRows> steps_{};
    std::array<std::string, 3 * kPreprintChecklistMaxRows> step_names_{};
    /// 1 while the printer's status line shows under the step list: it was set
    /// during this start and says more than the running step.
    void update_step_message();
    helix::Subject step_message_{};
    PrintStartPhase current_step_ = PrintStartPhase::IDLE;
    ObserverGuard message_observer_;
    ObserverGuard message_current_observer_;
    helix::Subject step_count_{};
    helix::Subject step_position_text_{};
    helix::Subject step_current_name_{};
    helix::Subject step_current_time_{};
    char step_position_buf_[32] = "";
    char step_current_name_buf_[kStepNameBufSize] = "";
    char step_current_time_buf_[kStepTimeBufSize] = "";

    std::array<HeatStart, 3> heat_starts_{};
    /// Keyed by extruder name, for the other-tools chip's bar.
    std::unordered_map<std::string, HeatStart> other_heat_starts_;
    std::string part_fan_;
    std::string hotend_fan_;
    std::string aux_fan_;
    /// The last layout's mode: heater duty is sized for it.
    CalloutMode last_mode_ = CalloutMode::ImageOnly;

    std::function<std::optional<PreprintChecklistInput>()> checklist_source_;
    std::function<Image()> image_source_;
    /// The displayed image's path, resolved again only after one of
    /// image_observers_ fires: resolving reads the filesystem and config.
    mutable std::string image_path_;
    mutable bool image_stale_ = true;
    mutable std::string natural_size_path_;
    std::vector<ObserverGuard> image_observers_;
    PrinterImageManager::DetectionWatch detection_watch_;
    mutable int natural_w_ = 0;
    mutable int natural_h_ = 0;

    lv_timer_t* update_timer_ = nullptr;
    unsigned pending_passes_ = 0;
    Showing showing_ = Showing::Yes;
    int layout_count_ = 0;
    /// The last full pass's layout input and chip content. A light pass edits the
    /// entries it reads again and leaves the others.
    struct LaidOut {
        bool valid = false;
        lv_obj_t* probe = nullptr;
        CalloutPresenter::Parts parts;
        CalloutPresenter::Config cfg;
        Image image;
        std::array<ChipContent, kPrintStatusChipCount> contents{};
        std::array<ChipContent, kPrintStatusChipCount> bare{};
        /// The heaters as the row below shows them, their readings alone.
        std::array<ChipContent, kPrintStatusChipCount> row{};
        int column_w = 0;
        /// The acceleration limit was known at the last placement, so the chip was
        /// judged for it.
        bool accel_known = false;
        /// Each chip's needed_width() when it was last placed.
        std::array<int, kPrintStatusChipCount> fit_w{};
        int toolhead_fit_w = 0;
        /// What the measured widths came from; a change takes a full pass.
        std::string language;
        int theme_generation = 0;
    };
    LaidOut laid_out_;
    /// The speed/flow chip has room for its acceleration line, as last placed.
    bool accel_line_ = false;
    /// laid_out_.parts with the speed/flow chip sized for its third line.
    [[nodiscard]] CalloutPresenter::Parts parts_with_accel_line() const;
    [[nodiscard]] int max_accel() const;

    /// The widgets update_now() places, found by name once per tree. A tree that
    /// is rebuilt has a new root, and on_tree_destroyed() drops them all.
    struct Widgets {
        lv_obj_t* root = nullptr;
        lv_obj_t* area = nullptr;
        lv_obj_t* image = nullptr;
        lv_obj_t* layer = nullptr;
        lv_obj_t* row = nullptr;
        lv_obj_t* toolhead = nullptr;
        std::array<lv_obj_t*, kPrintStatusChipCount> chip{};
        std::array<lv_obj_t*, kPrintStatusChipCount> line{};
        std::array<lv_obj_t*, kPrintStatusChipCount> glow{};
    };
    Widgets widgets_;
    /// The tree's widgets, found again only when the root is not the one cached.
    const Widgets& widgets_for(lv_obj_t* root);
    /// True when the last full pass laid out a chip for the other heads.
    bool others_shown_ = false;
    CalloutLayout last_layout_;
    bool subjects_ready_ = false;

    ObserverGuard led_version_observer_;
    ObserverGuard led_controllable_observer_;
    ObserverGuard tool_badge_observer_;
    ObserverGuard tool_badge_text_observer_;
    ObserverGuard nozzle_power_observer_;
    ObserverGuard bed_power_observer_;
    ObserverGuard chamber_power_observer_;
    ObserverGuard temp_unit_observer_;
    ObserverGuard max_accel_observer_;
    ObserverGuard print_active_observer_; ///< the speed/flow chip shows only while a job runs

    // Lifetimes before observers: members destroy in reverse, so each guard
    // goes while its lifetime still says whether the subject lives.
    struct ExtruderWatch {
        SubjectLifetime temp_lifetime;
        SubjectLifetime target_lifetime;
        ObserverGuard temp;
        ObserverGuard target;
    };
    std::vector<ExtruderWatch> extruder_watches_;
    ObserverGuard extruder_version_observer_;
    ObserverGuard tools_version_observer_;
};

} // namespace helix::ui
