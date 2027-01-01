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

#include <functional>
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

    /// The printer is ready, for the first time or again: settle() what is stored with it.
    void on_printer_ready();

  protected:
    /// What makes a test this one. The functions run off the main thread as well.
    struct Test {
        const char* log_tag; ///< "[MaxFlowTest]"
        const char* prefix;  ///< of its subjects
        const char* db_key;  ///< of the record of its last print
        const char* db_values;
        size_t min_values;
        size_t max_values;
        bool (*plausible)(double value);
        std::string filename;
        /// Starts the file's comment before each labeled piece; its number and a slash follow.
        const char* piece;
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
        /// When its job started by the printer's history, Unix seconds; 0: not known. With the
        /// file name it is what tells the job from every other one.
        double job_start = 0.0;
        /// The nozzle heater it prints with.
        std::string extruder;
        /// That extruder's pressure advance from before the test, for a test that sets one: owed
        /// back until its job ends well.
        std::optional<double> own_pressure_advance;
        double nozzle_mm = 0.0; ///< 0: not known
        /// The filament system's lane it printed from; -1: none.
        int slot = -1;
        /// The Spoolman spool it printed from; 0: not known.
        int spool_id = 0;
    };
    /// What the keypad takes for one end of the range.
    struct Typing {
        double min = 0.0;
        double max = 0.0;
        int decimals = 0;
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
    /// Adds what only this test's print needs to @p p, which has everything else.
    virtual void complete(tuning::GeneratedPrint& p) const {
        (void)p;
    }
    /// Why plan() has no print for the range.
    [[nodiscard]] virtual std::string no_plan_text() const;
    /// The print ended too soon to judge.
    [[nodiscard]] virtual std::string cut_short_text() const = 0;
    /// Also registers deinit_subjects() with StaticSubjectRegistry, which only the test's own type
    /// can: it may run after StaticPanelRegistry has destroyed the overlay.
    virtual void init_test_subjects() = 0;
    /// run_ is another print now, or none: nothing is picked.
    virtual void on_new_run() = 0;
    virtual void publish_test() = 0;

    // For the test

    void deinit_subjects();
    [[nodiscard]] tuning::ValueRange range() const;
    /// The filament's flow limit on the head that prints the test.
    [[nodiscard]] max_flow::Limit flow_limit() const;
    /// run_ printed with the head and nozzle size that would print now.
    [[nodiscard]] bool run_is_this_hotend() const;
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
    /// The part offered for judging: that of a judgeable record, else none.
    Run run_;
    std::string error_text_;

    /// The user made @p k the extruder's pressure advance: a test's value still being put back
    /// gives way to it, and so does what the record puts back. Returns the value it replaced.
    std::optional<double> owns_pressure_advance(const std::string& extruder, double k);

  private:
    /// The test's last print, as the printer's database holds it. That record says which part is
    /// offered; settle() is what brings it up to date.
    struct Record {
        Run run;
        /// Its job completed, or laid the first piece of a test that allows `partial`.
        bool judgeable = false;
        /// Never to be judged. Kept while its job lasts, for the pressure advance it owes.
        bool spoiled = false;
        /// The first piece is laid after both: the time extruding, and the file read.
        struct Partial {
            int seconds = 0;
            int percent = 0;
        };
        std::optional<Partial> partial;
        /// Where the file lays its labeled pieces, in percent.
        int pieces_from = 0;
        int pieces_to = 100;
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
    /// The printer took the job: next_ is the record now.
    void on_printing();
    void on_job_state(PrintJobState state);
    void on_connection(int state);
    /// The job being followed is over.
    void finish(bool completed);
    /// The print has moved on, or one of the printer's factors has.
    void check_print();
    /// Forgets what another printer printed once the app has switched to a new one. False when it
    /// just did.
    bool same_printer();
    /// Brings the record up to date with the printer's database and its job history: on every open,
    /// job end and reconnect. A read that fails changes nothing.
    void settle();
    void look_up_job();
    /// The record's job ended early: its file never reached the line that puts the pressure
    /// advance back.
    void put_back_pressure_advance();
    void send_put_back();
    /// The printer's own pressure advance while it still reports a test's value that is being put
    /// back.
    [[nodiscard]] std::optional<double> own_while_putting_back(const std::string& extruder) const;
    /// What the newest job of the test's file says about the record. @p jobs: newest first.
    void judge(const std::vector<PrintHistoryJob>& jobs);
    [[nodiscard]] std::optional<Record> parse(const nlohmann::json& doc) const;
    void store();
    /// Makes run_ what the record offers.
    void offer();
    void publish_if_visible();

    std::optional<Record> record_;
    /// The print the user said yes to, until the printer reports its job.
    std::optional<Record> next_;
    /// A pressure advance sent back to the printer. Kept for settle() to send again if it failed.
    struct PutBack {
        std::string extruder;
        double own = 0.0;
        std::vector<double> values; ///< the test's, one of which the printer was left with
        bool failed = false;
        std::optional<uint32_t> done_at; ///< the tick at which the printer had run it
    };
    std::optional<PutBack> putting_back_;
    /// The connection has held since the printer was asked to print next_.
    bool start_seen_ = false;
    /// The running job is the record's: seen from its start, or found in the printer's history, on
    /// a connection that has held since. Only then do its progress and its end count for it.
    bool live_ = false;
    /// Answers asked for under an older one are out of date.
    uint64_t settle_gen_ = 0;
    std::string printer_id_; ///< whose record_ and next_ are
    uint64_t confirm_gen_ = 0;

    ObserverGuard lanes_observer_;
    ObserverGuard lifecycle_observer_;
    ObserverGuard job_observer_;
    ObserverGuard connection_observer_;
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

/// The printer is ready: @p existing settles its record. Without a screen yet, @p make makes one
/// when @p db_key holds a print to follow or to look up.
void resume_labeled_print(IMoonrakerAPI& api, const char* db_key, LabeledTestOverlay* existing,
                          std::function<LabeledTestOverlay&()> make);

} // namespace helix::ui
