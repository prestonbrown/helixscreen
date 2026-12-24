// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/static_panel_registry.h"
#include "overlay_base.h"
#include "spool_tag_providers.h"

#include <functional>
#include <string>
#include <vector>

namespace helix::ui {

/**
 * @brief A spool tag was read: the slide-in panel that shows the spool as its tag
 * describes it and the lanes it can go into, each drawn as the AMS strip draws it.
 *
 * Tapping a lane answers the pick; "Add to Spoolman" (offered when the reader can
 * create a spool) is the header action. Back, or any other close that answered
 * nothing, answers as a dismissal. An answer runs once, after the panel has
 * started closing.
 *
 * The reader raises it, not the user, so the screen it covers is told Suspended:
 * a calibration there goes on and an edit is kept.
 */
class SpoolTagPickOverlay : public OverlayBase {
  public:
    HELIX_KIND_TAG(SpoolTagPickOverlay)

    struct Handlers {
        /// A lane was tapped: the backend's slot, or the reader's slot index
        /// when the printer has no filament system here.
        std::function<void(int)> on_pick;
        std::function<void()> on_create;
        /// Back, or a close that answered nothing.
        std::function<void()> on_dismiss;
    };

    const char* get_name() const override {
        return "Spool Tag Pick";
    }
    const char* xml_component() const override {
        return "spool_tag_pick_overlay";
    }
    /// The lanes are built from the read each open offers.
    bool keep_tree_when_closed() const override {
        return false;
    }
    bool opens_unasked() const override {
        return true;
    }
    void register_callbacks() override;

    /// Show @p scan with @p slots, the backend's lanes; with none, the reader's own
    /// @p choices are offered instead. Replaces a picker already open without
    /// answering it. False when the panel could not be built.
    bool open(spool_tags::Scan scan, std::vector<int> slots, spool_tags::Choices choices,
              Handlers handlers);

    /// Close without answering: the read it offered was settled elsewhere or
    /// replaced, so nothing is cancelled at the reader.
    void withdraw();

    /// The details line under the spool's name: weight, nozzle range, bed.
    static std::string details_text(const spool_tags::Scan& scan);

  protected:
    void before_show() override;
    /// An XML hot reload rebuilds the tree: fill it as a fresh open does.
    void repopulate() override {
        before_show();
    }
    void on_dismissed() override;

  private:
    static void center_if_fits_cb(lv_event_t* e);
    static void center_if_fits(lv_obj_t* list);
    void on_lane_picked(int index);
    void on_create_clicked();
    /// Runs @p answer once the panel has gone back to the screen it covered; a second tap
    /// while it slides out finds the handlers taken and does nothing.
    void answer_after_pop(std::function<void()> answer);
    void add_lane_choices(lv_obj_t* list);
    void add_source_choices(lv_obj_t* list);

    spool_tags::Scan scan_;
    std::vector<int> slots_;
    spool_tags::Choices choices_;
    Handlers handlers_;
};

/// The one picker the tag prompt shares.
inline SpoolTagPickOverlay& get_spool_tag_pick_overlay() {
    return lazy_global<SpoolTagPickOverlay>("SpoolTagPickOverlay");
}

} // namespace helix::ui
