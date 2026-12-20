// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_modal.h"

#include "spool_tag_providers.h"

#include <functional>
#include <vector>

namespace helix::ui {

/**
 * @brief A spool tag was read: shows the spool as its tag describes it and the
 * lanes it can go into, each drawn as the AMS strip draws it.
 *
 * Tapping a lane answers the pick; "Add to Spoolman" (offered when the reader
 * can create a spool) and Cancel are the footer. Any other close (backdrop, ESC,
 * a programmatic hide) answers as a dismissal.
 */
class SpoolTagPickModal : public Modal {
  public:
    HELIX_KIND_TAG(SpoolTagPickModal)

    struct Handlers {
        /// A lane was tapped: the backend's slot, or the reader's slot index
        /// when the printer has no filament system here.
        std::function<void(int)> on_pick;
        std::function<void()> on_create;
        /// Cancel, or a close that answered nothing.
        std::function<void()> on_dismiss;
        /// The modal is going away, whatever closed it.
        std::function<void()> on_closed;
    };

    /// @p slots are the backend's lanes; with none, the reader's own @p choices
    /// are offered instead.
    SpoolTagPickModal(spool_tags::Scan scan, std::vector<int> slots, spool_tags::Choices choices,
                      Handlers handlers);

    const char* get_name() const override {
        return "Spool Tag Pick";
    }
    const char* component_name() const override {
        return "spool_tag_pick_modal";
    }

    /// Close without answering: the read it offered was settled elsewhere or
    /// replaced, so nothing is cancelled at the reader.
    void withdraw();

    /// The details line under the spool's name: weight, nozzle range, bed.
    static std::string details_text(const spool_tags::Scan& scan);

  protected:
    void on_show() override;
    void on_hide() override;
    void on_ok() override;
    void on_cancel() override;
    void on_dismissed() override;

  private:
    static void lane_picked_cb(lv_event_t* e);
    static void center_if_fits_cb(lv_event_t* e);
    static void center_if_fits(lv_obj_t* list);
    void on_lane_picked(int index);
    void add_lane_choices(lv_obj_t* list);
    void add_source_choices(lv_obj_t* list);

    spool_tags::Scan scan_;
    std::vector<int> slots_;
    spool_tags::Choices choices_;
    Handlers handlers_;
};

} // namespace helix::ui
