// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/observer_guard.h"
#include "core/subject.h"
#include "max_flow_test.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"
#include "toolpath_printer.h"

#include <array>
#include <optional>
#include <string>
#include <vector>

namespace helix::ui {

/// Calibration -> Max flow: prints the labeled patches of max_flow_test.h, then shows them as
/// they lie on the bed for the user to tap the highest clean one, and saves its flow as the
/// material's limit. What was printed is stored with the printer, so the pick can wait.
class MaxFlowTestOverlay : public OverlayBase {
  public:
    enum Stage : int { Setup = 0, Pick = 1 };

    MaxFlowTestOverlay();
    const char* get_name() const override {
        return "Max Flow";
    }
    const char* xml_component() const override {
        return "max_flow_test_overlay";
    }
    /// Kept: the finished print raises it over Print Status, and the tree must survive the
    /// pop that takes it out of the stack.
    bool destroy_on_close() const override {
        return false;
    }

    void init_subjects() override;
    void register_callbacks() override;
    void before_show() override;
    void on_activate() override;

    void select_preset(int slot);
    void pick_lane(lv_obj_t* row);
    /// Which end of the range a control changes.
    enum class End { Low, High };
    void step_end(End end, int steps);
    void type_end(End end);
    /// "Print the test": the range on the screen.
    void print_range();
    /// The fine test, between the picked patch and the next one up.
    void print_fine();
    void to_setup();
    /// "Print again": back to setup, above the printed range when even its highest patch is clean.
    void print_again();
    void to_pick();
    void pick(int patch);
    void save();

  private:
    /// The print whose patches wait for a pick.
    struct Run {
        std::vector<double> flows;
        std::string material;
        std::string catalog_id;
        int head = 0;
        /// Printed from a generic material button, so its limit is every material's that button
        /// stands for (presets::button_materials()).
        bool from_button = false;
    };

    /// What the user set, else a range around the limit in use, else around a cautious one.
    [[nodiscard]] flow_test::Range range() const;
    void set_end(End end, double mm3_s);
    [[nodiscard]] flow_test::PrintParams params(const tuning::MachineSetup& machine,
                                                const tuning::PrintArea& area) const;
    [[nodiscard]] ToolpathRefusal refusal() const;
    void confirm(const std::vector<double>& flows);
    void begin_print(const std::vector<double>& flows);
    void on_ended(PrintJobState state);
    /// Keeps the pending print once its first patch is down.
    void check_pending();
    /// The pending print is what waits for a pick now.
    void keep_pending();
    /// The most this printer can show, and the test takes.
    [[nodiscard]] double ceiling() const;
    void load_run();
    void store_run();
    /// Sets the user's limit for @p material; false when it could not be stored.
    static bool save_limit(const std::string& material, float mm3_s);
    [[nodiscard]] std::vector<double> next_flows() const;
    void set_error(const std::string& reason);
    void publish();
    void publish_if_visible();

    ToolpathPrinter printer_;
    Stage stage_ = Setup;
    /// The user's own; empty follows the limit in use.
    std::optional<flow_test::Range> own_range_;
    Run run_;
    /// What the print under way will leave as run_, once it has extruded for as long as its first
    /// patch takes; no flows without one.
    Run pending_;
    int pending_seconds_ = 0;
    int picked_ = -1;
    std::string error_text_;

    ObserverGuard lanes_observer_;
    ObserverGuard lifecycle_observer_;
    ObserverGuard duration_observer_;
    ObserverGuard progress_observer_;

    SubjectManager subjects_;
    helix::Subject stage_subject_{};
    helix::Subject busy_{};
    helix::Subject refusal_{};
    helix::Subject has_error_{};
    helix::Subject preset_{};
    helix::Subject has_lanes_{};
    helix::Subject lane_color_{};
    helix::Subject has_run_{};
    helix::Subject picked_subject_{};
    helix::Subject count_{};
    helix::Subject no_fine_{};
    helix::Subject lane_text_{};
    helix::Subject message_{};
    helix::Subject low_{};
    helix::Subject high_{};
    helix::Subject source_{};
    helix::Subject time_{};
    helix::Subject filament_{};
    helix::Subject primary_{};
    helix::Subject save_text_{};
    helix::Subject note_{};
    std::array<helix::Subject, flow_test::kPatches> patch_{};
    char lane_buf_[96]{};
    char message_buf_[256]{};
    char low_buf_[24]{};
    char high_buf_[24]{};
    char source_buf_[96]{};
    char time_buf_[48]{};
    char filament_buf_[48]{};
    char primary_buf_[48]{};
    char save_buf_[48]{};
    char note_buf_[256]{};
    char patch_buf_[flow_test::kPatches][12]{};
};

MaxFlowTestOverlay& get_max_flow_test_overlay();

/// Opens the max flow test screen.
void open_max_flow_test_overlay();

} // namespace helix::ui
