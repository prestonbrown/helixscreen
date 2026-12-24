// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_filament_catalog_selector.h"

#include "overlay_base.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace helix::ui {

/// Offline branded-filament picker as a slide-in panel. Thin OverlayBase wrapper
/// around the shared FilamentCatalogSelector fragment; emits one EffectiveFilament
/// by value. Knows nothing about slots or presets: callers decide what to do with
/// the result. A tap on a product row is the pick and closes the panel; Back picks
/// nothing.
class FilamentCatalogPickerOverlay : public OverlayBase {
  public:
    using SelectCallback = std::function<void(const helix::printer::EffectiveFilament&)>;
    /// Opens the preset material's macro setting, on the screen the picker is on.
    using MacroOpenCallback = std::function<void(lv_obj_t* screen)>;

    FilamentCatalogPickerOverlay() = default;
    FilamentCatalogPickerOverlay(const FilamentCatalogPickerOverlay&) = delete;
    FilamentCatalogPickerOverlay& operator=(const FilamentCatalogPickerOverlay&) = delete;

    /// seed_type: pre-select the Type dropdown (preset path); nullopt = free (AMS path).
    void open(lv_obj_t* parent, std::optional<std::string> seed_type, SelectCallback on_select);
    /// allowed_types: restrict the Type dropdown to this set (AMS backend whitelist).
    void open(lv_obj_t* parent, std::optional<std::string> seed_type,
              std::optional<std::vector<std::string>> allowed_types, SelectCallback on_select);

    /// Set before calling open() to reveal a "Reset to defaults" action (preset-editing
    /// context only).
    void set_reset_callback(std::function<void()> cb);

    /// Set before calling open() to offer the row that opens the preset material's
    /// macro setting (preset-editing context only). @p cb gets the screen the picker
    /// is on when the row is tapped. @p macro_name is the macro the material runs,
    /// empty for none; @p macro_heats says whether the macro handles the heating,
    /// which picks the row's label.
    void set_macro_callback(MacroOpenCallback cb, std::string macro_name, bool macro_heats);

    /// Set before calling open() to open on this vendor (case-insensitive), or
    /// on the Favorites view with FilamentCatalogSelector::favorites_vendor();
    /// nullopt opens on Generic.
    void set_seed_vendor(std::optional<std::string> vendor);

    [[nodiscard]] const char* get_name() const override {
        return "Filament Catalog Picker";
    }
    [[nodiscard]] const char* xml_component() const override {
        return "filament_catalog_picker";
    }
    /// The catalog and the dropdowns are seeded for each open.
    bool keep_tree_when_closed() const override {
        return false;
    }
    void register_callbacks() override;
    HELIX_KIND_TAG(FilamentCatalogPickerOverlay)

  protected:
    void before_show() override;
    void reset_and_close();
    void on_dismissed() override;
    void on_ui_destroyed() override;

  private:
    /// A product row tapped: hand it to the caller and close.
    void commit_pick(const helix::printer::EffectiveFilament& ef);

    friend struct FilamentPickerTestAccess;

    FilamentCatalogSelector selector_;
    std::optional<std::string> seed_type_;
    std::optional<std::vector<std::string>> allowed_types_;
    SelectCallback on_select_;
    /// Set by the first pick or Reset; a tap during the slide-out is ignored.
    bool closing_ = false;
    std::function<void()> reset_callback_; // set -> show the "Reset to defaults" action
    MacroOpenCallback macro_callback_;     // set -> show the preset material's macro row
    std::string macro_name_;
    bool macro_heats_ = true;
    std::optional<std::string> seed_vendor_;
};

} // namespace helix::ui
