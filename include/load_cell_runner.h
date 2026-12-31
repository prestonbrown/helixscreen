// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Runs one load cell calibration against the printer. App-lifetime, owned by
// SubjectInitializer, so a save and its restart finish whether or not the screen is open.
// load_cell::Flow decides; this class sends what it returns, saves through SaveConfigWatch
// (ACCEPT) or SettingApplier (a direct write), and publishes the load_cell_* subjects that
// load_cell_overlay.xml binds.

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "load_cell_calibration.h"
#include "save_config_restart.h"
#include "setting_apply.h"
#include "subject_managed_panel.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace helix {
class IMoonrakerAPI;
class PrinterState;
} // namespace helix

namespace helix::ui {

/// Why a start or a save is refused, or Ok.
enum class LoadCellRefusal : int { Ok = 0, JobHoldsMachine, NotReady };

class LoadCellRunner {
  public:
    explicit LoadCellRunner(PrinterState& state);
    ~LoadCellRunner();
    LoadCellRunner(const LoadCellRunner&) = delete;
    LoadCellRunner& operator=(const LoadCellRunner&) = delete;

    /// Registers the load_cell_* subjects. Once.
    void init_subjects();

    /// Closes an open session while the client can still send.
    void before_disconnect();

    [[nodiscard]] LoadCellRefusal can_start() const;
    /// Shows Setup again, unless a save is under way.
    void prepare_setup();

    // User events.
    LoadCellRefusal start();
    void bed_is_empty();
    void weigh(int grams);
    void save();
    /// The screen is gone: ABORT an open session.
    void leave();

    /// The live or last run; null before the first start.
    [[nodiscard]] const load_cell::Flow* flow() const {
        return flow_ ? &*flow_ : nullptr;
    }
    [[nodiscard]] settings_apply::SettingApplier& applier() {
        return applier_;
    }

  private:
    void step(const load_cell::Actions& a);
    void send(const std::string& command);
    void send_abort();
    void save_config();
    void write_config(const load_cell::DirectWrite& write);
    /// Asks what reference_tare_counts the config and Klipper hold.
    void read_tare_config();
    /// After a save: whether Klipper now calls the load cell calibrated.
    void verify();
    void record_history() const;
    void listen();
    void stop_listening();
    void watch(bool on);
    [[nodiscard]] bool job_holds() const;
    void publish();

    PrinterState& state_;
    std::optional<load_cell::Flow> flow_;
    /// Counts flows, so a reply that lands after a new start is ignored.
    uint32_t flow_gen_ = 0;
    IMoonrakerAPI* listening_on_ = nullptr;
    settings_apply::SettingApplier applier_;
    SaveConfigWatch save_watch_;
    ObserverGuard lifecycle_observer_;
    ObserverGuard connection_observer_;
    ObserverGuard klippy_observer_;
    AsyncLifetimeGuard lifetime_;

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
    helix::Subject stage_{};
    helix::Subject busy_{};
    helix::Subject has_problem_{};
    helix::Subject has_refusal_{};
    helix::Subject primary_hidden_{};
    helix::Subject back_hidden_{};
    Text<64> now_;
    Text<160> refusal_text_;
    Text<64> title_;
    Text<256> detail_;
    Text<256> problem_text_;
    Text<32> back_;
    Text<32> primary_;
};

/// The app's runner, or nullptr before it exists.
[[nodiscard]] LoadCellRunner* get_load_cell_runner();

/// Opens the load cell screen on its setup page.
void open_load_cell_overlay();

} // namespace helix::ui
