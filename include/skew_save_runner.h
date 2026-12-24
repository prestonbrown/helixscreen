// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Saving a measured skew, or taking a saved one out, from the screen: read the config, show
// every change, apply it once the user agrees. helix::skew_save works out the changes and
// SettingApplier writes them. Owned by SkewRingRunner, whose screen shows these pages, so
// closing it never cancels a restart under way. Publishes the skew_ring_save_* and
// skew_ring_*saved* subjects.

#include "async_lifetime_guard.h"
#include "core/subject.h"
#include "setting_apply.h"
#include "skew_save.h"
#include "subject_managed_panel.h"

#include <cstdint>
#include <functional>
#include <lvgl.h>
#include <optional>
#include <string>

namespace helix {
class PrinterState;
} // namespace helix

namespace helix::ui {

enum class SkewSavePage {
    Closed,
    Reading,  ///< the config is being read
    Preview,  ///< every change listed, nothing written
    Refused,  ///< nothing can be saved; says why
    Applying, ///< writing and restarting
    Finished, ///< says what happened
};

/// What a plan that needs a restart changes, line by line.
[[nodiscard]] std::string skew_save_preview_text(const skew_save::Plan& plan);

/// Why @p outcome holds no plan and what to do, with the lines to add by hand where there are
/// any. @p skew is the measured one, unused when @p removing.
[[nodiscard]] std::string skew_save_refusal_text(const skew_save::Outcome& outcome, double skew,
                                                 bool removing);

class SkewSaveRunner {
  public:
    /// @p on_change is called whenever page(), heading() or saved() changes.
    SkewSaveRunner(PrinterState& state, std::function<void()> on_change);
    ~SkewSaveRunner();
    SkewSaveRunner(const SkewSaveRunner&) = delete;
    SkewSaveRunner& operator=(const SkewSaveRunner&) = delete;

    void init_subjects();

    void begin_save(double skew);
    void begin_remove();
    /// Apply what the preview lists.
    void confirm();
    /// Leave the pages; a read under way is dropped. No effect while applying.
    void close();

    /// Read whether this printer's config holds a saved skew.
    void refresh_saved();
    /// Drop what was read of another printer's config.
    void forget_saved();
    /// The skew the config holds, as last read; nullopt for none or not read.
    [[nodiscard]] std::optional<double> saved() const {
        return saved_;
    }

    [[nodiscard]] SkewSavePage page() const {
        return page_;
    }
    [[nodiscard]] bool removing() const {
        return removing_;
    }
    [[nodiscard]] std::string heading() const {
        return heading_;
    }

    [[nodiscard]] settings_apply::SettingApplier& applier() {
        return applier_;
    }

  private:
    /// nullopt when the config could not be read.
    using Reader = std::function<void(std::optional<skew_save::PrinterConfig>)>;

    void read(Reader done);
    void begin(bool removing, double skew);
    void on_config(const skew_save::PrinterConfig& config);
    void apply();
    void on_applied(const settings_apply::Result& result);
    void show(SkewSavePage page, const std::string& heading, const std::string& body);

    PrinterState& state_;
    std::function<void()> on_change_;
    SkewSavePage page_ = SkewSavePage::Closed;
    bool removing_ = false;
    double skew_ = 0.0;
    std::string heading_;
    std::optional<skew_save::Plan> plan_;
    std::optional<double> saved_;
    /// A newer read or a close drops the one under way.
    uint64_t flow_gen_ = 0;
    uint64_t saved_gen_ = 0;
    settings_apply::SettingApplier applier_;
    AsyncLifetimeGuard lifetime_;

    SubjectManager subjects_;
    bool subjects_initialized_ = false;
    helix::Subject busy_{};
    helix::Subject has_saved_{};
    helix::Subject body_{};
    helix::Subject saved_text_{};
    /// Holds a whole preview: every line of it is shown before anything is written.
    char body_buf_[4096] = {};
    char saved_buf_[128] = {};
};

} // namespace helix::ui
