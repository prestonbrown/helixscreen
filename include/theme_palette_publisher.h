// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Keeps the active theme palette in Moonraker's database (helixscreen / theme)
// so a companion display on the same printer, such as helix-knomi, can match
// HelixScreen's colors. Moonraker sends no notification when an item changes,
// so readers poll the entry.

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "json_fwd.h"
#include "theme_manager.h"

#include <functional>
#include <string>

namespace helix {

enum class ConnectionState;
class IMoonrakerAPI;

inline constexpr const char* kThemeRecordNamespace = "helixscreen";
inline constexpr const char* kThemeRecordKey = "theme";
inline constexpr int kThemeRecordVersion = 1;

/// The record a companion display reads: version, mode ("dark" or "light")
/// and eight colors from @p palette as uppercase "#RRGGBB", and "tz", the
/// host's POSIX TZ string, when @p tz is not empty.
nlohmann::json theme_palette_record(const ThemePalette& palette, bool dark,
                                    const std::string& tz = {});

/// The record for the applied palette and mode on screen now, with the host's
/// time zone when /etc/localtime gives one; null while the screen shows a
/// theme preview, which a companion display does not follow.
nlohmann::json applied_theme_palette_record();

/// Writes the theme record once per Moonraker connection and again whenever
/// the palette or mode on screen changes. Owned per printer connection: a
/// printer switch destroys it with its API and builds a new one for the next.
/// Runs on the main thread; database replies arrive on the client thread and
/// reach its state only through a deferred hop.
class ThemePalettePublisher {
  public:
    using RecordSource = std::function<nlohmann::json()>;

    /// @p source gives the record to publish, null for none; empty means
    /// applied_theme_palette_record().
    explicit ThemePalettePublisher(IMoonrakerAPI* api, RecordSource source = {});
    ~ThemePalettePublisher();

    ThemePalettePublisher(const ThemePalettePublisher&) = delete;
    ThemePalettePublisher& operator=(const ThemePalettePublisher&) = delete;

    /// Observe the theme and the printer connection.
    void start();

    /// A new connection gets the current record even when it matches the last
    /// one written: the database it reaches may hold another printer's, or none.
    void on_connection_state(ConnectionState state);

    /// Write the current record if connected, not null, and different from the last one written.
    void on_theme_changed();

  private:
    void publish(const nlohmann::json& record);

    IMoonrakerAPI* api_;
    RecordSource source_;
    bool connected_ = false;
    /// The last record sent on this connection, serialized; empty when none.
    std::string written_;
    ObserverGuard theme_observer_;
    ObserverGuard timezone_observer_;
    ObserverGuard connection_observer_;
    AsyncLifetimeGuard lifetime_;
};

} // namespace helix
