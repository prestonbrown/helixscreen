// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_labeled_test_overlay.h"

#include "max_flow_test.h"

#include <array>
#include <string>
#include <vector>

namespace helix::ui {

/// Calibration -> Max flow: prints the labeled patches of max_flow_test.h, then shows them as
/// they lie on the bed for the user to tap the highest clean one, and saves its flow as the
/// material's limit.
class MaxFlowTestOverlay : public LabeledTestOverlay {
  public:
    MaxFlowTestOverlay();
    const char* get_name() const override {
        return "Max Flow";
    }
    const char* xml_component() const override {
        return "max_flow_test_overlay";
    }
    void register_callbacks() override;

    /// The fine test, between the picked patch and the next one up.
    void print_fine();
    /// Back to setup, above the printed range when even its highest patch is clean.
    void print_again() override;
    void pick(int patch);
    void save();

  protected:
    /// Around expected_limit(), else around a cautious one.
    [[nodiscard]] tuning::ValueRange default_range() const override;
    [[nodiscard]] tuning::ValueRange clamped(tuning::ValueRange range) const override;
    [[nodiscard]] std::vector<double> values_over(const tuning::ValueRange& range) const override;
    [[nodiscard]] double stepped(double value, int steps) const override;
    [[nodiscard]] Typing typing(End end) const override;
    [[nodiscard]] std::string value_label(double value) const override;
    [[nodiscard]] std::string source_text() const override;
    [[nodiscard]] const char* confirm_title() const override;
    [[nodiscard]] const char* confirm_message() const override;
    [[nodiscard]] std::string cut_short_text() const override;
    void init_test_subjects() override;
    void on_new_run() override {
        picked_ = -1;
    }
    void publish_test() override;

  private:
    /// The limit in use, or OrcaSlicer's for this printer model where only the material's type
    /// gives one. It places the range and holds no print.
    [[nodiscard]] max_flow::Limit expected_limit() const;
    /// The most this printer can show, and the test takes.
    [[nodiscard]] double ceiling() const;
    /// The printer can lay a patch at a higher flow than run_'s last.
    [[nodiscard]] bool can_test_above() const;
    [[nodiscard]] std::vector<double> next_flows() const;
    /// The materials a save of this run sets the limit of.
    [[nodiscard]] std::vector<std::string> saved_materials() const;
    /// Which materials a save of @p mm3_s covers, and the limits of the user's own it replaces.
    /// Empty when it covers one.
    [[nodiscard]] std::string covers_text(float mm3_s) const;
    /// Sets the user's limit for @p material; false when it could not be stored.
    static bool save_limit(const std::string& material, float mm3_s);

    int picked_ = -1;

    helix::Subject picked_subject_{};
    helix::Subject count_{};
    helix::Subject no_fine_{};
    helix::Subject save_text_{};
    helix::Subject note_{};
    helix::Subject covers_{};
    helix::Subject has_covers_{};
    std::array<helix::Subject, flow_test::kPatches> patch_{};
    char save_buf_[48]{};
    char note_buf_[256]{};
    char covers_buf_[192]{};
    char patch_buf_[flow_test::kPatches][12]{};
};

MaxFlowTestOverlay& get_max_flow_test_overlay();

/// Opens the max flow test screen.
void open_max_flow_test_overlay();
/// Takes up a max flow print an earlier run of the app started.
void resume_max_flow_test(IMoonrakerAPI& api);

} // namespace helix::ui
