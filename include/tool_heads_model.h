// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/observer_guard.h"
#include "core/subject.h"
#include "display_numbering.h"
#include "helix/xml/indexed_subject_pool.h"
#include "subject_managed_panel.h"
#include "tool_state.h"

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace helix {
class PrinterState;
}

namespace helix::ui {

/// What a head is loaded with, as far as the filament system knows.
struct HeadFilament {
    bool empty = false; ///< known to hold nothing; false while that is unknown
    bool has_color = false;
    uint32_t color_rgb = 0;
    std::string colors; ///< SlotInfo::multi_color_hexes
    std::string finish; ///< the finish by name, for the band
    std::string material;

    /// What the band says: the material, "Empty", or nothing while unknown.
    [[nodiscard]] std::string label() const;
};

/**
 * @brief The per-head data every tool chooser draws, published whatever
 *        surface is on screen.
 *
 * One `tool_switcher_segment` (ui_xml/components/tool_switcher_segment.xml)
 * draws a head in the Home tool switcher, its picker, the Filament panel's tool
 * row and the temperature graph's tool row. This model publishes what they
 * share, per physical head (ToolState::physical_heads()), as the
 * `tool_switcher_seg_<i>_*` pools:
 *  - the filament band: `_color`, `_has_color`, `_colors`, `_finish`,
 *    `_material`, `_band_text`, `_empty`;
 *  - `_temp`, the head's temperature, and `_heat`, its HeatState;
 *  - `_state`, the cell look with the mounted head highlighted, and
 *    `_target_state`, the same with the target tool's head highlighted
 *    (ToolSwitcherCellState);
 *  - `_row`, `_row_graph` and `_row_cold_pull`, the labels the Filament panel's, the
 *    temperature graph's and the cold pull's target rows show, in the display numbering so
 *    they agree with "Nozzle 2" beside them (fit_row_labels());
 *  - `_strip_sub`, the Filament panel head strip's second line;
 *  - `_label`/`_sub` and `_pick`/`_pick_sub`/`_pick_state`, which the Home
 *    widget and the picker fill for their own cells.
 * and `tool_switcher_heads`, the head count. `tool_row_cell_w`/`_h`,
 * `tool_row_band_h` and `tool_row_off` (constantly 0) size a row's cells; the width is
 * their minimum (what the widest badge needs), above which the row's flex shares its width.
 * `tool_strip_*` size the head strip's tabs (filament_head_strip.xml) the same way, taller where
 * the screen has the height.
 *
 * Main thread only.
 */
class ToolHeadsModel {
  public:
    /// The heads the pools hold before any XML binds them; they grow past it
    /// before a count that needs more is published.
    static constexpr int kPoolSize = 16;

    static ToolHeadsModel& instance();

    void init_subjects();
    void deinit_subjects();

    /// Follow ToolState, the filament system, the target tool and
    /// @p printer_state's temperatures. Resubscribes every call, so a surface
    /// attaches the PrinterState it reads.
    void attach(PrinterState& printer_state);

    /// Republish every head.
    void publish();

    [[nodiscard]] int head_count() const;
    /// Head @p i as its labels name it (ToolState::head_identity()).
    [[nodiscard]] HeadIdentity head_identity(int i) const;
    /// The mounted head; -1 with the carriage empty, head_count() where the
    /// active tool is one the heads do not hold.
    [[nodiscard]] int mounted_head() const;
    [[nodiscard]] const HeadFilament& filament(int i) const;
    /// Head @p i's temperature, empty while unknown.
    [[nodiscard]] std::string head_temp_text(int i) const;
    /// Head @p i's temperature for a small-font line @p room px wide: the
    /// reading over its target ("165/250°") while its heater is on and the
    /// widest such pair fits, else head_temp_text(). Fitting the widest pair
    /// keeps the form from flipping as the reading climbs.
    [[nodiscard]] std::string head_temp_fit(int i, int room) const;
    /// Whether a changer whose heads dock reports a fault.
    [[nodiscard]] static bool changer_fault();

    /// Head @p i's two lines in a picker cell in @p form: the head over its
    /// G-code name, or in Short (its number, as row_label() spells it) over its
    /// temperature. A head of several lanes shows its lane's G-code name in the
    /// second line, beside the temperature.
    [[nodiscard]] std::pair<std::string, std::string> picker_lines(int i, ToolLabelForm form) const;

    /// Head @p i as a target surface names it: "Tool 2" (or a configured
    /// name) with @p names, else "2", in the display numbering that "Nozzle 2"
    /// uses.
    [[nodiscard]] std::string row_label(int i, bool names) const;
    /// Head @p i's two lines in a Target-mode picker cell: row_label() over
    /// its temperature.
    [[nodiscard]] std::pair<std::string, std::string> target_lines(int i, bool names) const;

    /// Label every head in the row pool @p key ("_row", "_row_graph", ...) for a row
    /// @p row_w wide that its cells share: "Tool 2" (or a configured name)
    /// where every head's fits its cell, else "2". A row calls it as it resizes.
    void fit_row_labels(const std::string& key, int row_w);

    /// The pools a surface writes for its own cells.
    xml::IndexedSubjectPool& pick_pool();
    xml::IndexedSubjectPool& pick_sub_pool();
    xml::IndexedSubjectPool& pick_state_pool();
    xml::IndexedSubjectPool& state_pool();
    xml::IndexedSubjectPool& target_state_pool();

    /// Called after a republish of the heads, and with the head index after
    /// one head's temperature changed. Returns an id for remove_listener().
    int add_listener(std::function<void()> on_heads, std::function<void(int)> on_temp);
    void remove_listener(int id);

  private:
    ToolHeadsModel() = default;

    struct HeadTemp {
        // Declared before the observer, so the observer goes first.
        SubjectLifetime lifetime;
        ObserverGuard observer;
        SubjectLifetime target_lifetime;
        ObserverGuard target_observer;
        int deci = 0;
        int target_deci = 0;
        bool known = false;
    };
    struct Listener {
        int id;
        std::function<void()> on_heads;
        std::function<void(int)> on_temp;
    };

    void rebuild_head_temps();
    void publish_head_temp(int i);
    void publish_states();
    void publish_heat(int i);
    /// Size the head strip's tabs and fit their second lines and bands to the
    /// width they have.
    void fit_strip();
    /// Refresh head @p i's second line in the strip after a reading.
    void refit_strip_sub(int i);
    [[nodiscard]] int strip_text_room() const;
    void notify_heads();
    void fit_row_pool(size_t r);
    /// The width row @p r's cells get, 0 before the row is laid out.
    [[nodiscard]] int row_cell_w(size_t r) const;
    /// The row cells' minimum width: what the widest badge needs. See the definition.
    void publish_row_cell_floor(int heads);
    static void on_row_resized(lv_event_t* e);

    PrinterState* printer_state_ = nullptr;
    SubjectLifetime printer_lifetime_;
    bool subjects_initialized_ = false;
    /// Each row's last width; the first is the head strip's.
    int row_w_[3] = {0, 0, 0};
    /// The head strip's least tab width.
    int strip_floor_ = 0;

    SubjectManager subjects_;
    helix::Subject heads_subject_{};
    helix::Subject row_band_h_subject_{};
    helix::Subject row_off_subject_{};
    helix::Subject row_cell_w_subject_{};
    helix::Subject row_cell_h_subject_{};
    helix::Subject row_compact_cell_w_subject_{};
    helix::Subject row_compact_cell_h_subject_{};
    helix::Subject strip_cell_w_subject_{};
    helix::Subject strip_cell_h_subject_{};
    helix::Subject strip_band_h_subject_{};
    helix::Subject strip_band_labelled_subject_{};
    helix::Subject strip_two_line_subject_{};

    std::vector<HeadTemp> head_temps_;
    std::vector<HeadFilament> filament_;
    std::vector<Listener> listeners_;
    int next_listener_ = 1;

    ObserverGuard active_tool_observer_;
    ObserverGuard tools_observer_;
    ObserverGuard slots_observer_;
    ObserverGuard extruders_observer_;
    ObserverGuard ams_action_observer_;
    ObserverGuard target_observer_;
    ObserverGuard numbering_observer_;
    ObserverGuard temp_unit_observer_;
};

} // namespace helix::ui
