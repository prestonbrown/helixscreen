// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_labeled_test_overlay.h"

#include "pa_pattern_test.h"
#include "pa_result_store.h"
#include "setting_apply.h"
#include "spoolman_types.h"

#include <optional>
#include <string>
#include <vector>

namespace helix::ui {

/// Calibration -> Pressure advance: prints the Vs of pa_pattern_test.h, then shows them as they lie
/// on the bed for the user to tap the one with the best tip, and saves its value where the
/// filament's pressure advance belongs.
class PaPatternOverlay : public LabeledTestOverlay {
  public:
    PaPatternOverlay();
    const char* get_name() const override {
        return "Pressure Advance";
    }
    const char* xml_component() const override {
        return "pa_pattern_overlay";
    }
    void register_callbacks() override;
    void before_show() override;
    void on_activate() override;

    void pick(int v);
    void step_pick(int by);
    void save();

  protected:
    /// Direct drive's, unless the extruder already runs a value only a Bowden tube needs.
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
    void complete(tuning::GeneratedPrint& p) const override;
    void init_test_subjects() override;
    void on_new_run() override;
    void publish_test() override;

  private:
    /// Where a save goes. A lane or a Spoolman filament counts only while it holds what the test
    /// printed with.
    enum class Target { Spool, Material, Config };
    [[nodiscard]] Target target() const;
    [[nodiscard]] std::string target_text() const;
    [[nodiscard]] bool same_filament(const std::string& material) const;
    [[nodiscard]] bool nonlinear() const;
    /// The materials a save per material covers.
    [[nodiscard]] std::vector<std::string> saved_materials() const;
    /// The printed filament feeds the extruder it printed with, through the same nozzle size.
    [[nodiscard]] bool still_feeds() const;
    /// Looks for the lane and the spool that hold the printed filament.
    void find_target();
    /// The lane the test printed from, while it holds the same spool.
    [[nodiscard]] std::optional<pa::LaneTarget> printed_lane() const;
    /// How fast the user's own outer walls print, from the newest file they sliced.
    void find_walls();
    void read_walls(const std::vector<std::string>& files, size_t at);
    [[nodiscard]] std::string pace_text() const;
    void save_failed(const std::string& why);
    void saved(double k, const std::string& note);

    int picked_ = -1;
    bool saving_ = false;
    /// The spool is being asked for: where a save goes is not known yet.
    bool finding_ = false;
    int find_gen_ = 0;
    std::optional<pa::LaneTarget> lane_;
    std::optional<SpoolInfo> spool_;
    double wall_mm_s_ = 0.0;
    double wall_accel_mm_s2_ = 0.0;
    settings_apply::SettingApplier applier_;

    helix::Subject picked_subject_{};
    helix::Subject value_{};
    helix::Subject save_text_{};
    helix::Subject target_{};
    helix::Subject pace_{};
    helix::Subject saving_subject_{};
    helix::Subject has_models_{};
    char value_buf_[16]{};
    char save_buf_[48]{};
    char target_buf_[160]{};
    char pace_buf_[128]{};
};

PaPatternOverlay& get_pa_pattern_overlay();

/// Opens the pressure advance test screen.
void open_pa_pattern_overlay();
/// Takes up a pressure advance print an earlier run of the app started.
void resume_pa_pattern_test(IMoonrakerAPI& api);

} // namespace helix::ui
