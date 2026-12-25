// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "core/timer_guard.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"

#include <cstdint>
#include <string>
#include <vector>

namespace helix::settings {

/**
 * @brief Settings > Sound > Preview Sounds
 *
 * Lists the sound themes (a tap makes one current) and the current theme's
 * sounds as tiles. The tile whose sound is playing is lit; "Play all" walks
 * every tile in on-screen order.
 */
class SoundPreviewOverlay : public OverlayBase {
  public:
    ~SoundPreviewOverlay() override;

    const char* get_name() const override {
        return "Preview Sounds";
    }
    const char* xml_component() const override {
        return "sound_preview_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }

    void init_subjects() override;
    void register_callbacks() override;
    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;

    /// Make the theme at @p index of the list current and play its greeting.
    void pick_theme(int index);
    /// Play the sound on tile @p index, ending any "Play all".
    void pick_tile(int index);
    void play_all();
    void stop_preview();

  private:
    static constexpr uint32_t kPollMs = 50;
    static constexpr uint32_t kMinLitMs = 200; ///< a tile stays lit at least this long
    static constexpr uint32_t kGapMs = 250;    ///< silence between two sounds of "Play all"

    void populate_themes();
    void populate_sounds();
    void play_tile(int index);
    void set_lit(int index);
    void set_playing_all(bool playing);
    void tick();

    std::vector<std::string> themes_;
    std::vector<std::string> tiles_;  ///< sound names, in on-screen order
    helix::ui::LvglTimerGuard timer_; ///< runs only while previewing
    uint32_t since_ = 0;              ///< when the lit tile, or the gap, began
    uint32_t ticket_ = 0;             ///< the playback behind the last tile played
    int next_ = 0;                    ///< the tile "Play all" plays next

    SubjectManager subjects_;
    helix::Subject theme_subject_{};
    helix::Subject lit_subject_{};
    helix::Subject playing_all_subject_{};
    helix::Subject printing_count_subject_{};
    helix::Subject alerts_count_subject_{};
    helix::Subject touch_count_subject_{};
    helix::Subject other_count_subject_{};
    helix::Subject description_subject_{};
    char description_buf_[384] = {};
};

inline SoundPreviewOverlay& get_sound_preview_overlay() {
    return lazy_global<SoundPreviewOverlay>("SoundPreviewOverlay");
}

} // namespace helix::settings
