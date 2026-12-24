// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "bed_drying.h"
#include "core/static_panel_registry.h"
#include "helix_shared_callback.h"
#include "overlay_base.h"

#include <functional>
#include <string>

namespace helix {
class BedDryingController;
}

namespace helix::ui {

/// Starts drying filament on the heated bed (prestonbrown/helixscreen#1730), as a
/// slide-in panel: a material from the heated-bed table, capped for this printer, an
/// optional chamber dryer alongside, and an acknowledgement before Start. The
/// rest of the flow (unload offer, clearance move, place prompt) follows from
/// the Start tap through BedDryingController. Back or Home starts nothing.
class BedDryingOverlay : public OverlayBase {
  public:
    const char* get_name() const override {
        return "Bed Drying";
    }
    const char* xml_component() const override {
        return "bed_drying_overlay";
    }
    /// The choices and the acknowledgement are fresh for each open.
    bool keep_tree_when_closed() const override {
        return false;
    }
    void register_callbacks() override;
    HELIX_KIND_TAG(BedDryingOverlay)

    /// Open the panel over the active screen. False without a controller.
    static bool show_owned();

    /// "PLA  70°C  12h": the material as this printer will run it.
    static std::string material_label(const bed_drying::Material& m, int bed_c);

  protected:
    void before_show() override;
    /// An XML hot reload rebuilds the tree: fill it as a fresh open does.
    void repopulate() override {
        before_show();
    }

  private:
    /// The Start tap: closes the panel, then runs the flow for the chosen material.
    void on_start();

    bool answered_ = false; ///< Start was tapped for this open: a second tap is a repeat
};

/// The one bed drying panel every opener shares.
inline BedDryingOverlay& get_bed_drying_overlay() {
    return lazy_global<BedDryingOverlay>("BedDryingOverlay");
}

/// Unload through the shared filament ladder, then @p then once the toolhead
/// is clear. A failed unload, or a filament-system one that never starts, stops
/// the flow; "nothing loaded" goes straight on.
void unload_before_drying(BedDryingController& ctrl, helix::SharedCallback<void()> then);

/// The unload offer, then the clearance move, then the place prompt.
void start_bed_drying_flow(const bed_drying::Material& material, bool with_appliance);

/// What tapping the banner does in each run state: stop, remove early, remove.
void on_bed_drying_banner_clicked();

/// The cooled-bed "remove the spools" prompt; wired to the controller at startup.
void show_bed_drying_remove_prompt();

/// The alarm for a print taking hold of the machine while spools are latched
/// on the bed; wired to the controller at startup.
void show_spools_on_bed_print_alarm();

/// Registers the XML callbacks the banner and the entry rows use.
void register_bed_drying_callbacks();

} // namespace helix::ui
