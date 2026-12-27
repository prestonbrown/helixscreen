// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/observer_guard.h"
#include "core/subject.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"
#include "toolpath_printer.h"

namespace helix::ui {

/// Calibration -> Test cube: prints the HelixScreen cube (test_cube_print.h) and says how
/// to read it. The print is an ordinary one: the print status screen follows it, and
/// nothing of the printer's calibration is touched.
class TestCubeOverlay : public OverlayBase {
  public:
    TestCubeOverlay();
    const char* get_name() const override {
        return "Test Cube";
    }
    const char* xml_component() const override {
        return "test_cube_overlay";
    }

    void init_subjects() override;
    void register_callbacks() override;
    void before_show() override;
    void on_activate() override;

    void select_preset(int slot);
    void pick_lane(lv_obj_t* row);
    void step_flow(int steps);
    /// "Print the cube": asks first, then starts it.
    void print_cube();

  private:
    [[nodiscard]] ToolpathRefusal refusal() const;
    void begin_print();
    void set_error(const std::string& reason);
    void publish();
    void publish_if_visible();

    ToolpathPrinter printer_;
    std::string error_text_;
    /// What the toolpath for the current nozzle says about itself.
    std::string info_asset_;
    std::optional<toolpath::ToolpathInfo> info_;

    ObserverGuard lanes_observer_;
    ObserverGuard lifecycle_observer_;

    SubjectManager subjects_;
    helix::Subject busy_{};
    helix::Subject refusal_{};
    helix::Subject has_error_{};
    helix::Subject preset_{};
    helix::Subject has_lanes_{};
    helix::Subject lane_color_{};
    helix::Subject lane_text_{};
    helix::Subject message_{};
    helix::Subject time_{};
    helix::Subject filament_{};
    helix::Subject heat_{};
    helix::Subject flow_{};
    helix::Subject primary_{};
    char lane_buf_[96]{};
    char message_buf_[256]{};
    char time_buf_[48]{};
    char filament_buf_[48]{};
    char heat_buf_[48]{};
    char flow_buf_[8]{};
    char primary_buf_[48]{};
};

TestCubeOverlay& get_test_cube_overlay();

/// Opens the test cube screen.
void open_test_cube_overlay();

} // namespace helix::ui
