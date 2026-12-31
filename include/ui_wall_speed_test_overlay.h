// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_labeled_test_overlay.h"

#include "wall_speed_test.h"

#include <array>
#include <string>
#include <vector>

namespace helix::ui {

/// Calibration -> Wall speed: prints the labeled bands of wall_speed_test.h, then shows them as
/// they stand on the bed for the user to tap every clean one, and stores which outer wall speeds
/// are clean and which to avoid, for the slicer's profile.
class WallSpeedTestOverlay : public LabeledTestOverlay {
  public:
    WallSpeedTestOverlay();
    const char* get_name() const override {
        return "Wall Speed";
    }
    const char* xml_component() const override {
        return "wall_speed_test_overlay";
    }
    void register_callbacks() override;
    void before_show() override;

    /// The first band tapped is the best, later taps mark others clean or take the mark back.
    /// Tapping the best leaves it clean and lets the next tap choose the best again. Bands count
    /// from the bottom.
    void toggle(int band);
    void clear_marks();
    /// Stores what is marked; nothing marked makes every printed speed one to avoid.
    void save();

  protected:
    [[nodiscard]] tuning::ValueRange default_range() const override;
    [[nodiscard]] tuning::ValueRange clamped(tuning::ValueRange range) const override;
    [[nodiscard]] std::vector<double> values_over(const tuning::ValueRange& range) const override;
    [[nodiscard]] double stepped(double value, int steps) const override;
    [[nodiscard]] Typing typing(End end) const override;
    [[nodiscard]] std::string value_label(double value) const override;
    [[nodiscard]] std::string source_text() const override;
    [[nodiscard]] const char* confirm_title() const override;
    [[nodiscard]] const char* confirm_message() const override;
    [[nodiscard]] std::string no_plan_text() const override;
    [[nodiscard]] std::string cut_short_text() const override;
    void init_test_subjects() override;
    void on_new_run() override {
        clean_.assign(wall_test::kBands, false);
        best_band_.reset();
    }
    void publish_test() override;

  private:
    [[nodiscard]] wall_test::Result result() const;
    void load_result();
    void store(const wall_test::Result& r);
    void saved(const wall_test::Result& stored);

    std::vector<bool> clean_ = std::vector<bool>(wall_test::kBands, false);
    std::optional<size_t> best_band_;
    /// "Last result: ..."; empty without one.
    std::string last_text_;

    helix::Subject any_clean_{};
    helix::Subject unmarked_{};
    helix::Subject has_best_{};
    helix::Subject has_last_{};
    helix::Subject save_text_{};
    helix::Subject last_{};
    std::array<helix::Subject, wall_test::kBands> band_{};
    std::array<helix::Subject, wall_test::kBands> band_clean_{};
    char save_buf_[48]{};
    char last_buf_[96]{};
    char band_buf_[wall_test::kBands][12]{};
};

WallSpeedTestOverlay& get_wall_speed_test_overlay();

/// Opens the wall speed test screen.
void open_wall_speed_test_overlay();
/// Takes up a wall speed print an earlier run of the app started.
void resume_wall_speed_test(IMoonrakerAPI& api);

} // namespace helix::ui
