// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Telling the dryer page what sits in each of a standalone dryer's spool places. No
// dryer reports it: a place follows a filament-system lane, holds a spool the user
// picked, or stays unassigned (dryer_spool_positions.h).

#include "ui_ams_edit_overlay.h"
#include "ui_context_menu.h"
#include "ui_unit_art.h"

#include "async_lifetime_guard.h"
#include "dryer_spool_positions.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace helix::ui {

/// One row of a dryer spool list: a place, or a lane a place can follow.
struct DryerSpoolRow {
    std::string name;
    std::string detail;
    std::optional<SlotInfo> spool; ///< nullopt: a bare reel
};

/// The two menus the dryer page raises from its drawing: a list of spools to pick one
/// from, and what one place can do.
class DryerSpoolMenu : public ContextMenu {
    HELIX_CONTEXT_MENU_KIND(DryerSpoolMenu)

  public:
    enum class PlaceAction { Choose, Edit, Link, Clear };

    /// What the place menu offers.
    struct PlaceOffer {
        bool own_spool = false; ///< Edit Spool
        bool assigned = false;  ///< Clear
        bool can_link = false;  ///< the link row, which reads @p link_text
        std::string link_text;
    };

    /// Register the menus' subjects and callbacks; a no-op once they exist.
    static void init();

    /// Raise a list titled @p title under @p anchor; @p on_pick gets the row tapped.
    bool show_list(lv_obj_t* parent, lv_obj_t* anchor, std::string title,
                   std::vector<DryerSpoolRow> rows, std::function<void(int row)> on_pick);

    /// Raise the menu for one place, titled @p title.
    bool show_place(lv_obj_t* parent, lv_obj_t* anchor, std::string title, const PlaceOffer& offer,
                    std::function<void(PlaceAction)> on_action);

    /// A row or button tap: close, then hand the choice on.
    void pick_row(int row);
    void pick_action(PlaceAction action);

  protected:
    const char* xml_component_name() const override;
    void on_created(lv_obj_t* backdrop) override;
    CardWidth card_width() const override {
        return {45, 220, 380, false, 90};
    }

  private:
    enum class Kind { List, Place };
    bool raise(lv_obj_t* parent, lv_obj_t* anchor);

    Kind kind_ = Kind::List;
    std::string title_;
    std::vector<DryerSpoolRow> rows_;
    std::function<void(int)> on_pick_;
    std::function<void(PlaceAction)> on_action_;
};

/// The spool places of the standalone dryer the dryer page shows, kept in Moonraker's
/// database, and the menus that set them. Main thread.
class DryerSpoolPlaces {
  public:
    /// Follow dryer @p dryer_id, whose drawing has @p bays places, reading its places
    /// unless they are already read. @p on_changed runs whenever what they show changes.
    void open(const std::string& dryer_id, int bays, std::function<void()> on_changed);

    /// Stop calling on_changed; a read in flight lands for the next open().
    void close();

    /// The drawing's bays (dryer_drawn_lanes()): empty while nothing is assigned.
    [[nodiscard]] std::vector<UnitArtLane> drawn_lanes() const;

    /// A tap on the drawing of zone @p zone_index (of @p zone_count, named @p zone_label)
    /// at @p point. On a spool drawn at least a touch target wide it opens that place;
    /// anywhere else, the zone's places to pick one from.
    void handle_tap(lv_obj_t* art, lv_point_t point, int zone_index, int zone_count,
                    const std::string& zone_label);

    /// The spool editor's target for place @p place, named @p place_label: it reads and
    /// sets the place, and its Undo puts back what the place held before, a lane link
    /// included.
    [[nodiscard]] AmsEditOverlay::SpoolTarget editor_target(int place,
                                                            const std::string& place_label);

    /// Set what place @p place holds, redraw, and save the dryer's places.
    void set_place(int place, standalone_dryer::SpoolPosition position);

    /// The places as last read or set (tests).
    [[nodiscard]] const standalone_dryer::SpoolPositions& positions() const {
        return positions_;
    }

  private:
    void open_place(lv_obj_t* anchor, int place, const std::string& place_label);
    void open_link_list(lv_obj_t* anchor, int place, const std::string& place_label);
    void open_editor(int place, const std::string& place_label, bool open_on_picker);
    [[nodiscard]] std::string place_detail(const standalone_dryer::SpoolPosition& p) const;

    std::string dryer_id_;
    int bays_ = 0;
    bool loaded_ = false;
    standalone_dryer::SpoolPositions positions_;
    std::function<void()> on_changed_;
    DryerSpoolMenu menu_;
    AsyncLifetimeGuard lifetime_;
};

/// The name of place @p index_in_zone of @p places_in_zone: Left and Right for a pair,
/// else "Spool N".
[[nodiscard]] std::string dryer_place_name(int index_in_zone, int places_in_zone);

/// The place of @p count from @p first whose spool @p art shows at screen @p point, where
/// the part of that spool left in view is at least @p min_target wide; -1 elsewhere.
[[nodiscard]] int dryer_spool_at(lv_obj_t* art, lv_point_t point, int first, int count,
                                 int32_t min_target);

/// What filament-system lane @p lane holds now, or nullopt when there is no such lane.
[[nodiscard]] std::optional<SlotInfo> read_filament_lane(int lane);

} // namespace helix::ui
