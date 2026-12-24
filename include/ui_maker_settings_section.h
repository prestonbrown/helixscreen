// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "async_lifetime_guard.h"
#include "core/subject.h"
#include "lvgl/lvgl.h"
#include "maker_settings.h"
#include "subject_managed_panel.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace helix::settings {

/**
 * @brief The settings group for what this machine's maker offers (maker_settings.h)
 *
 * Draws one row per setting and runs the taps: refuse with the setting's reason, ask
 * its question, apply it on a worker, then show what the machine reads afterwards. A
 * switch follows its read, never the tap, so a failed change shows as not changed.
 *
 * Main thread only. The object must outlive the rows build() makes.
 */
class MakerSettingsSection {
  public:
    /// What the machine offers, its texts in the language of the moment it is asked.
    using Source = std::function<std::optional<maker_settings::Section>()>;

    /// Take what @p source offers and publish its switches' subjects. Once, before build().
    /// Every tap asks @p source again; it must offer the same settings each time.
    void init(Source source);

    /// Register the rows' event callbacks. Before build().
    static void register_callbacks();

    /// Draw the group into @p container; nothing when there is nothing to offer.
    void build(lv_obj_t* container);

    /// Read every switch from the machine again.
    void refresh();

  private:
    static void on_row_event(lv_event_t* e);

    void tapped(std::size_t index, bool on);
    void start(std::size_t index, bool on);
    /// Whether setting @p index may change now; when not, the reason has been shown.
    bool may_change(std::size_t index);
    /// Put the switch back on the value it had before the tap.
    void restore_switch(std::size_t index);

    Source source_;
    std::optional<maker_settings::Section> section_;

    SubjectManager subjects_;
    /// 1 while a change runs: greys the switches.
    helix::Subject busy_{};
    /// One per setting, 1 while a switch is on; its XML name beside it. A button's stays 0.
    std::vector<std::unique_ptr<helix::Subject>> on_;
    std::vector<std::string> on_names_;

    helix::AsyncLifetimeGuard lifetime_;
};

} // namespace helix::settings
