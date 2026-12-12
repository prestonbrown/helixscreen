// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/// Direct feed (bypass) on an AD5X running stock Z-Mod, without the
/// lessWaste/bambufy plugin.
///
/// Stock Z-Mod has no bypass switch. It has three settings, written through its
/// SAVE_ZMOD_DATA macro and kept in Klipper's [save_variables]:
///   - SILENT: 2 starts every print with the IFS off (`_IFS_OFF`), so the
///     job's T<n> lines change nothing; 0 shows the colour dialog, 1 prints
///     through the IFS.
///   - AUTOINSERT: 1 loads a lane when a spool is pushed into its port.
///   - USE_TRASH_ON_PRINT: how a colour change purges into the chute.
/// Direct feed is AUTOINSERT=0 SILENT=2 USE_TRASH_ON_PRINT=0, and SILENT=2 is
/// what makes a feed direct. Turning it off puts back the values the user had.

#include "json_fwd.h"

#include <optional>
#include <string>

namespace helix::zmod_direct_feed {

/// The three settings as Z-Mod reads them. A missing, non-integer or
/// out-of-range variable reads as Z-Mod's own default, as GET_ZMOD_DATA does.
struct Settings {
    int autoinsert = 1;
    int silent = 0;
    int use_trash_on_print = 1;

    bool operator==(const Settings& o) const {
        return autoinsert == o.autoinsert && silent == o.silent &&
               use_trash_on_print == o.use_trash_on_print;
    }
};

/// The SILENT value that prints without the IFS.
constexpr int kSilentWithoutIfs = 2;

/// The macro the settings are written through; its presence marks stock Z-Mod.
constexpr const char* kSaveMacro = "SAVE_ZMOD_DATA";

/// Read from the `save_variables.variables` dict.
[[nodiscard]] Settings read_settings(const nlohmann::json& variables);

/// The firmware prints without the IFS.
[[nodiscard]] constexpr bool feeds_direct(const Settings& s) {
    return s.silent == kSilentWithoutIfs;
}

/// One SAVE_ZMOD_DATA call switching direct feed on.
[[nodiscard]] std::string enable_gcode();

/// One SAVE_ZMOD_DATA call switching it off: the saved values when there are
/// some, else SILENT=0 alone, the only one of the three that decides direct feed.
[[nodiscard]] std::string restore_gcode(const std::optional<Settings>& saved);

/// The values a user had before direct feed went on, kept across restarts.
class SavedSettingsStore {
  public:
    virtual ~SavedSettingsStore() = default;
    [[nodiscard]] virtual std::optional<Settings> load() const = 0;
    virtual void save(const Settings& settings) = 0;
    virtual void clear() = 0;
};

/// The store in the active printer's section of the app config.
class ConfigSavedSettingsStore : public SavedSettingsStore {
  public:
    [[nodiscard]] std::optional<Settings> load() const override;
    void save(const Settings& settings) override;
    void clear() override;
};

} // namespace helix::zmod_direct_feed
