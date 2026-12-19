// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What the screen shows when a spool tag is read: the lane picker on the screen that holds
// the source's prompt, a toast that opens it everywhere else. Follows the spool tag
// controller's state; main thread only.

#include "core/observer_guard.h"
#include "lvgl.h"

#include <string>

namespace helix::ui {

/// What a tag read calls for, given the controller's view of it.
enum class TagPromptAction {
    Close, ///< nothing waits (or a pick already went out): close an open picker
    Keep,  ///< the read on offer is unchanged
    Picker,
    Toast,
};

/// @p key is spool_tags::scan_key() of the waiting read ("" for none); @p offered the key
/// last offered, @p offered_picker whether it went out as the picker. A read already
/// picked closes; a new one opens the picker where this screen holds the prompt, else a
/// toast; a read offered as a toast moves to the picker once this screen holds it.
[[nodiscard]] TagPromptAction tag_prompt_action(const std::string& key, const std::string& offered,
                                                bool offered_picker, bool available, bool picked,
                                                bool draws_picker);

/// Start following the controller, which bumps @p version on each change. Idempotent.
void start_spool_tag_prompt(lv_subject_t* version, const SubjectLifetime& lifetime);

/// Open the lane picker for the read waiting now, if there is one.
void open_spool_tag_picker();

} // namespace helix::ui
