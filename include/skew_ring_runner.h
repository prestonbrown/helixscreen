// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The guided skew and shrinkage calibration: print the ring, wait for it to cool, measure
// it, show what it says. App-lifetime, owned by SubjectInitializer, so closing the screen
// loses nothing: the print is watched here, and the readings are kept in the printer's
// Moonraker database after each one. helix::skew_ring decides the measuring; this class
// feeds it, starts the print and publishes the skew_ring_* subjects that
// skew_ring_overlay.xml binds.

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "filament_mapper.h"
#include "json_fwd.h"
#include "skew_ring_print.h"
#include "skew_ring_session.h"
#include "skew_save_runner.h"
#include "subject_managed_panel.h"
#include "tuning_test_print.h"

#include <array>
#include <ctime>
#include <functional>
#include <lvgl.h>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace helix {
class IMoonrakerAPI;
class PrinterState;
enum class PrintJobState;
} // namespace helix

namespace helix::ui {

/// The page the screen shows; the values are the XML's ref_values.
enum class SkewRingStage : int {
    Setup = 0,
    Preparing = 1, ///< writing, uploading and starting the print file
    Printing = 2,
    Cooling = 3,
    Measuring = 4,
    Result = 5,
    Failed = 6, ///< the print could not be started
    Save = 7,   ///< saving or removing the skew; SkewSaveRunner says which page
};

/// Why printing the ring is refused, or Ok.
enum class SkewRingRefusal : int {
    Ok = 0,
    NoRing,     ///< no shipped ring fits the bed
    NoToolpath, ///< no ring was sliced for this nozzle
    Filament,   ///< not 1.75 mm
    JobHoldsMachine,
    NotReady,
};

/// What a footer button does.
enum class SkewRingAct {
    None, ///< the button is hidden
    Leave,
    RingGood,   ///< the printed ring is flat and whole
    PrintAgain, ///< it is not
    SkipCooling,
    EnterReading,
    Next,
    Back,
    Clear,
    SaveSkew,
    MeasureAgain,
    ToSetup,
    SaveConfirm,
    SaveClose,
};

struct SkewRingButton {
    SkewRingAct act = SkewRingAct::None;
    std::string label;
};

struct SkewRingButtons {
    SkewRingButton back;
    SkewRingButton skip;
    SkewRingButton primary;
};

/// One ring's measuring, as it is stored.
struct SkewRingRecord {
    std::string material;
    std::time_t time = 0;
    skew_ring::Session session{skew_ring::kRingSizesMm[0]};
};

inline constexpr const char* kSkewRingDbNamespace = "helix-screen";
inline constexpr const char* kSkewRingDbKey = "skew_ring";

/// What a refused reading of @p side on a ring of @p ring_mm is told; empty for Ok.
[[nodiscard]] std::string skew_ring_reading_refusal(skew_ring::ReadingCheck check, int ring_mm,
                                                    skew_ring::Side side, double reading_mm);

/// The result page's words.
struct SkewRingWords {
    std::string skew;        ///< "0.15 mm per 100 mm"
    std::string skew_detail; ///< which way it leans, or that it is too small to tell
    std::string size;        ///< "99.52%"
    std::string size_detail; ///< the filament_shrink value for OrcaSlicer
    std::string walls;       ///< empty when the wall offset does not matter
    std::string walls_detail;
    std::string note; ///< empty unless the print is uneven or the skew is large
};
[[nodiscard]] SkewRingWords skew_ring_words(const skew_ring::Result& result, bool uneven);

class SkewRingRunner {
  public:
    /// The bed temperature under which the ring comes off without bending.
    static constexpr int kCoolBedC = 40;

    explicit SkewRingRunner(PrinterState& state);
    ~SkewRingRunner();
    SkewRingRunner(const SkewRingRunner&) = delete;
    SkewRingRunner& operator=(const SkewRingRunner&) = delete;

    /// Registers the skew_ring_* subjects. Once.
    void init_subjects();

    /// Read this printer's stored readings and last result. Readings typed since the call
    /// outrank the stored ones.
    void load(IMoonrakerAPI& api);

    /// The shipped rings that fit the bed, largest first.
    [[nodiscard]] std::vector<int> rings_that_fit() const;
    [[nodiscard]] SkewRingRefusal can_print() const;

    /// Shows Setup unless a print or the cooling after it is under way.
    void prepare_setup();
    void select_preset(int slot);

    /// The lanes the ring can print from: loaded, reachable by a tool, and with known
    /// temperatures. Empty without a filament system, while it is bypassed, and on a tool
    /// changer, where the ring prints from the mounted head: the presets apply there.
    [[nodiscard]] std::vector<helix::AvailableSlot> lanes() const;
    /// The other lanes whose filament prints and bonds like the ring's.
    [[nodiscard]] std::vector<helix::AvailableSlot> marks_lanes() const;
    void select_lane(int slot);
    /// The lane for the letters and dots; nullopt prints them with the ring's filament.
    void select_marks_lane(std::optional<int> slot);
    /// The ring's lane: the one picked, else the loaded one, else the first.
    [[nodiscard]] std::optional<helix::AvailableSlot> lane() const;
    [[nodiscard]] std::optional<helix::AvailableSlot> marks_lane() const;
    /// "Print the ring": asks first, then begin_print().
    void print_ring();
    /// Writes the print file, uploads it and starts it.
    void begin_print();
    /// "I have a ring": on to measuring, asking which ring where two fit, and first
    /// asking whether to drop the readings already typed.
    void have_ring();
    /// The same without the question.
    void new_ring();
    void choose_ring(int ring_mm);
    void continue_measuring();
    void show_last();

    /// The answers to "did the ring come out flat and in one piece?".
    void ring_good();
    void print_again();
    void skip_cooling();
    /// A caliper reading of the current spot.
    /// Filling the spot keeps its readings on screen until next().
    void enter(double mm);
    void back();
    /// On to the spot that wants a reading, or to the result once every spot is full.
    void next();
    void clear();
    /// From the result: the same ring, from the first spot.
    void measure_again();

    /// From the result: list what saving its skew changes. Only where can_save().
    void save_skew();
    /// From setup: list what removing the saved skew changes.
    void remove_skew();
    /// Back to the page the save pages were opened from.
    void close_save();
    [[nodiscard]] SkewSaveRunner& saver() {
        return save_;
    }

    [[nodiscard]] SkewRingStage stage() const {
        return stage_;
    }
    [[nodiscard]] SkewRingButtons buttons() const;
    /// The ring being measured; null outside a measuring session.
    [[nodiscard]] const SkewRingRecord* current() const {
        return current_ ? &*current_ : nullptr;
    }
    [[nodiscard]] const SkewRingRecord* last() const {
        return last_ ? &*last_ : nullptr;
    }

    /// Called when a printed ring's job ends well. Defaults to opening the screen.
    void set_on_printed(std::function<void()> hook) {
        on_printed_ = std::move(hook);
    }

  private:
    void set_stage(SkewRingStage stage);
    void write_print(const skew_ring::PrintJob& job, int ring, const std::string& dir);
    void upload(const std::string& local_path);
    void start_uploaded_print();
    void fail_print(const std::string& reason);
    void delete_uploaded_file();
    /// The print file puts the limit back at its end, which a print cut short never reaches.
    void put_back_max_accel();
    void watch_job();
    /// The start can end without an answer: its job retired before the printer ran it.
    void watch_start(std::function<void(const std::string&)> on_failed);
    /// Follow the ring print an earlier run of the app started.
    void resume_print(const nlohmann::json& doc);
    void on_print_state(PrintJobState state);
    void begin_cooling();
    void watch_bed(bool on);
    void start_session(int ring_mm, const std::string& material);
    /// Asks @p title / @p message, plus what the ring does to a skew correction; @p on_yes on a
    /// yes.
    void confirm_print(const char* title, const char* message, std::function<void()> on_yes);
    [[nodiscard]] bool can_save() const;
    /// The printer's config already holds the last result's skew.
    [[nodiscard]] bool result_saved() const;
    void finish();
    void store();
    [[nodiscard]] tuning::MachineSetup machine_setup() const;
    [[nodiscard]] float nozzle_mm() const;
    [[nodiscard]] int bed_c() const;
    [[nodiscard]] bool job_holds() const;

    void publish();
    void publish_setup();
    void publish_lanes();
    /// What the ring prints in: the lane's material, else the preset's.
    [[nodiscard]] std::string ring_material() const;
    void publish_measure();
    void publish_result();
    void publish_cooling();
    void publish_buttons();

    PrinterState& state_;
    SkewRingStage stage_ = SkewRingStage::Setup;
    int preset_ = 0;
    std::optional<int> lane_;
    std::optional<int> marks_lane_;
    /// Measuring, with no ring picked yet.
    bool choosing_ = false;
    /// Cooling, with the printed ring not yet said to be good.
    bool inspecting_ = false;
    /// The page the save pages return to.
    SkewRingStage save_from_ = SkewRingStage::Setup;
    std::optional<SkewRingRecord> current_;
    /// The spot next() goes to while the one just filled is still shown.
    std::optional<size_t> next_spot_;
    std::optional<SkewRingRecord> last_;
    /// Why the last print did not end in a ring, shown on Setup and Failed.
    std::string error_text_;
    /// The sentence about the reading just typed, or about the side to redo.
    std::string message_text_;
    /// The tools the print file uses and the lane each one feeds from, for its start.
    std::map<int, int> print_routing_;
    /// The ring and material of the print under way.
    int printing_ring_ = skew_ring::kRingSizesMm[0];
    std::string printing_material_;
    /// The printer's own acceleration limit, read before the print; 0 when unknown.
    double printing_max_accel_ = 0.0;
    /// A ring print was started and has not ended: stored, so a restart finds it again.
    bool printing_ = false;
    bool saw_printing_ = false;
    /// The record changed since the last load() was asked for.
    bool changed_ = false;
    /// The database did not take the last write, so memory outranks what it holds.
    bool unsaved_ = false;
    uint64_t load_gen_ = 0;
    uint64_t print_gen_ = 0;
    std::function<void()> on_printed_;

    ObserverGuard print_state_observer_;
    ObserverGuard start_observer_;
    ObserverGuard bed_observer_;
    ObserverGuard lanes_observer_;
    AsyncLifetimeGuard lifetime_;
    SkewSaveRunner save_;

    /// A string subject with its buffer.
    template <size_t N> struct Text {
        helix::Subject subject{};
        char buf[N] = {};
        void set(const std::string& s) {
            lv_subject_set_string(&subject, s.c_str());
        }
    };

    SubjectManager subjects_;
    bool subjects_initialized_ = false;
    helix::Subject stage_subject_{};
    helix::Subject refusal_{};
    helix::Subject preset_subject_{};
    helix::Subject has_lanes_{};
    helix::Subject has_marks_lanes_{};
    helix::Subject has_marks_{};
    helix::Subject lane_color_{};
    helix::Subject marks_color_{};
    helix::Subject has_session_{};
    helix::Subject has_last_{};
    helix::Subject has_error_{};
    helix::Subject choosing_subject_{};
    helix::Subject direction_{};
    helix::Subject side_{};
    helix::Subject ring_subject_{};
    helix::Subject has_walls_{};
    helix::Subject has_note_{};
    helix::Subject has_message_{};
    helix::Subject result_saved_{};
    helix::Subject slot_{};
    helix::Subject slots_{};
    helix::Subject back_hidden_{};
    helix::Subject skip_hidden_{};
    helix::Subject primary_hidden_{};
    Text<160> refusal_text_;
    Text<64> ring_text_;
    Text<96> lane_text_;
    Text<96> marks_text_;
    Text<64> heat_badge_;
    Text<96> last_text_;
    Text<64> continue_text_;
    Text<192> error_;
    Text<96> title_;
    Text<192> detail_;
    Text<64> spot_;
    Text<48> nominal_;
    std::array<Text<48>, skew_ring::kMostReadings> readings_;
    Text<160> why_;
    Text<192> message_;
    Text<48> skew_;
    Text<128> skew_detail_;
    Text<24> size_;
    Text<96> size_detail_;
    Text<24> walls_;
    Text<64> walls_detail_;
    Text<160> note_;
    Text<48> back_;
    Text<48> skip_;
    Text<48> primary_;
};

/// The app's runner, or nullptr before it exists.
[[nodiscard]] SkewRingRunner* get_skew_ring_runner();

/// Opens the skew and shrinkage screen.
void open_skew_ring_overlay();

/// Puts the screen back on top once a printed ring's job has ended.
void return_to_skew_ring_overlay();

} // namespace helix::ui
