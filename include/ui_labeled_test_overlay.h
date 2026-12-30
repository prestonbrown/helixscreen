// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/observer_guard.h"
#include "core/subject.h"
#include "generated_test_print.h"
#include "json_fwd.h"
#include "max_flow.h"
#include "overlay_base.h"
#include "print_history_data.h"
#include "subject_managed_panel.h"
#include "toolpath_printer.h"

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace helix::ui {

/// A test print of labeled pieces, one value each, that the user judges by eye: what the max flow
/// test and the wall speed test share. It chooses the filament and the range, prints, follows the
/// job, comes back over Print Status for the pick, and keeps what was printed with the printer, so
/// the pick can wait. A subclass brings the print and the pick.
///
/// Publishes <prefix>_stage and the subjects ui_xml/components/labeled_test_setup.xml binds.
class LabeledTestOverlay : public OverlayBase {
  public:
    enum Stage : int { Setup = 0, Pick = 1 };
    /// Which end of the range a control changes.
    enum class End { Low, High };

    /// Kept: the finished print raises it over Print Status, and the tree must survive the
    /// pop that takes it out of the stack.
    bool destroy_on_close() const override {
        return false;
    }
    void init_subjects() override;
    void register_callbacks() override;
    void before_show() override;
    void on_activate() override;

    /// Opens the screen on its setup.
    void open();

    void select_preset(int slot);
    void pick_lane(lv_obj_t* row);
    void step_end(End end, int steps);
    void type_end(End end);
    /// "Print the test": the range on the screen.
    void print_range();
    void to_setup();
    /// "Print again".
    virtual void print_again() {
        to_setup();
    }
    void to_pick();

    /// Takes up a print an earlier run of the app started and that nothing follows yet.
    void resume_print();

  protected:
    /// What makes a test this one. The functions run off the main thread as well.
    struct Test {
        const char* log_tag; ///< "[MaxFlowTest]"
        const char* prefix;  ///< of its subjects
        const char* db_key;  ///< of the run waiting for a pick
        const char* db_values;
        size_t min_values;
        size_t max_values;
        bool (*plausible)(double value);
        std::string filename;
        /// Starts the file's comment before its first labeled piece.
        const char* first_piece;
        /// nullopt when it does not fit or cannot print @p values.
        std::optional<tuning::PrintPlan> (*plan)(const tuning::GeneratedPrint& p,
                                                 const std::vector<double>& values);
        std::string (*generate)(const tuning::GeneratedPrint& p, const std::vector<double>& values);
    };
    /// The print whose pieces wait for a pick.
    struct Run {
        std::vector<double> values; ///< rising
        std::string material;
        std::string catalog_id;
        int head = 0;
        /// Printed from a generic material button, so its result is every material's that button
        /// stands for (presets::button_materials()).
        bool from_button = false;
    };
    /// What the keypad takes for one end of the range.
    struct Typing {
        double min = 0.0;
        double max = 0.0;
        bool tenths = false;
        const char* unit = "";
    };

    /// The flow limit taken for a material nobody states one for, mm³/s.
    static constexpr double kUnknownLimitMm3S = 8.0;

    explicit LabeledTestOverlay(Test test);

    // What a test decides

    /// The range until the user sets one, within what the test takes.
    [[nodiscard]] virtual tuning::ValueRange default_range() const = 0;
    [[nodiscard]] virtual tuning::ValueRange clamped(tuning::ValueRange range) const = 0;
    [[nodiscard]] virtual std::vector<double>
    values_over(const tuning::ValueRange& range) const = 0;
    [[nodiscard]] virtual double stepped(double value, int steps) const = 0;
    [[nodiscard]] virtual Typing typing(End end) const = 0;
    [[nodiscard]] virtual std::string value_label(double value) const = 0;
    /// Where the range comes from, while it is not the user's own.
    [[nodiscard]] virtual std::string source_text() const = 0;
    [[nodiscard]] virtual const char* confirm_title() const = 0;
    [[nodiscard]] virtual const char* confirm_message() const = 0;
    /// Why plan() has no print for the range.
    [[nodiscard]] virtual std::string no_plan_text() const;
    /// The print ended too soon to judge.
    [[nodiscard]] virtual std::string cut_short_text() const = 0;
    /// Also registers deinit_subjects() with StaticSubjectRegistry, which only the test's own type
    /// can: it may run after StaticPanelRegistry has destroyed the overlay.
    virtual void init_test_subjects() = 0;
    /// run_ is another print now: nothing is picked.
    virtual void on_new_run() = 0;
    virtual void publish_test() = 0;

    // For the test

    void deinit_subjects();
    [[nodiscard]] tuning::ValueRange range() const;
    /// The filament's flow limit on the head that prints the test.
    [[nodiscard]] max_flow::Limit flow_limit() const;
    /// The printer and the filament as they are now; no area while the printer reports none.
    [[nodiscard]] tuning::GeneratedPrint params() const;
    /// Asks, then prints @p values. @p is_range: they are the range on the screen, and nothing
    /// else prints.
    void confirm(const std::vector<double>& values, bool is_range = false);
    void publish();
    void set_error(const std::string& reason);
    void close_on_setup();

    const Test test_;
    ToolpathPrinter printer_;
    SubjectManager subjects_;
    Stage stage_ = Setup;
    /// The user's own; empty follows default_range().
    std::optional<tuning::ValueRange> own_range_;
    Run run_;
    std::string error_text_;

  private:
    /// The print from its start to its end.
    struct Print {
        Run run;
        std::optional<tuning::PrintPlan::Partial> partial;
        /// How far the file has come, in percent, once it lays labeled pieces. Written off the
        /// main thread with the file.
        std::shared_ptr<std::atomic<int>> pieces_from = std::make_shared<std::atomic<int>>(0);
        bool started = false; ///< the printer was asked to print it
        /// When its job started by the printer's history, Unix seconds; 0: not known yet.
        double job_start = 0.0;
        /// The progress shown is this print's, not the last one's.
        bool own_progress = false;
        bool judgeable = false; ///< run_ holds it, as much of it as is printed
        /// The speed or flow was changed while a labeled piece printed.
        bool mislabeled = false;
    };
    [[nodiscard]] tuning::GeneratedPrint params(const tuning::MachineSetup& machine) const;
    [[nodiscard]] std::optional<tuning::PrintPlan> plan(const tuning::MachineSetup& machine,
                                                        const std::vector<double>& values) const;
    [[nodiscard]] std::string refusal_text(ToolpathRefusal refusal,
                                           const tuning::MachineMacros& macros) const;
    void set_end(End end, double value);
    void begin_print(const std::vector<double>& values);
    /// False with the reason on the screen when @p values cannot print now.
    [[nodiscard]] bool can_print(const std::vector<double>& values);
    /// Reads the printer's acceleration limit, shows what it makes of the range, then @p done.
    void refresh_limit(std::function<void()> done);
    void on_start_failed(const std::string& reason);
    void on_ended(PrintJobState state);
    /// The print has moved on, or one of the printer's factors has.
    void check_print();
    void check_factors();
    /// The print is what waits for a pick now.
    void keep_print();
    /// Forgets what another printer printed once the app has switched to a new one. False when it
    /// just did.
    bool same_printer();
    /// Whether run_ may be judged: not while a newer part prints over it.
    [[nodiscard]] bool has_pick() const;
    void load_run();
    void take_stored(const nlohmann::json& doc);
    /// Watches the print to its end.
    void follow(Print print);
    /// Decides on @p print, which ended while nothing watched, by the printer's @p jobs.
    void settle(const Print& print, const std::vector<PrintHistoryJob>& jobs);
    void store_run();
    void publish_if_visible();

    /// The print under way, from the user's yes on.
    std::optional<Print> print_;
    std::string printer_id_; ///< whose run_ and print_ are
    uint64_t confirm_gen_ = 0;

    ObserverGuard lanes_observer_;
    ObserverGuard lifecycle_observer_;
    ObserverGuard duration_observer_;
    ObserverGuard progress_observer_;
    ObserverGuard speed_observer_;
    ObserverGuard flow_observer_;

    helix::Subject stage_subject_{};
    helix::Subject busy_{};
    helix::Subject refusal_{};
    helix::Subject has_error_{};
    helix::Subject preset_{};
    helix::Subject has_lanes_{};
    helix::Subject lane_color_{};
    helix::Subject has_run_{};
    helix::Subject lane_text_{};
    helix::Subject message_{};
    helix::Subject low_{};
    helix::Subject high_{};
    helix::Subject source_{};
    helix::Subject time_{};
    helix::Subject filament_{};
    helix::Subject primary_{};
    char lane_buf_[96]{};
    char message_buf_[256]{};
    char low_buf_[24]{};
    char high_buf_[24]{};
    char source_buf_[96]{};
    char time_buf_[48]{};
    char filament_buf_[48]{};
    char primary_buf_[48]{};
};

/// Where @p db_key holds a print of an earlier run of the app, @p overlay takes it up. For the
/// start of the printer's session. The screen is only made when there is one.
void resume_labeled_print(IMoonrakerAPI& api, const char* db_key,
                          std::function<LabeledTestOverlay&()> overlay);

} // namespace helix::ui
