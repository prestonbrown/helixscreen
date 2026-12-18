// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "translation_loader.h" // TR_NOOP

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string_view>
#include <vector>

/**
 * @file screensaver_registry.h
 * @brief The screensavers the app knows, as data
 *
 * Always compiled, including in builds without screensavers, so settings code can clamp a
 * stored type without the saver sources. The saver implementations are created in
 * src/ui/screensaver/screensaver_manager.cpp.
 */

/**
 * @brief Available screensaver types
 *
 * In-app identity only. Config, HELIX_SCREENSAVER_NOW, ctl and the level store name a saver
 * by its stable kScreensavers name instead, so reordering or compiling out a saver never
 * changes what a stored value means.
 */
enum class ScreensaverType : int {
    OFF = 0,
    FLYING_TOASTERS = 1,
    STARFIELD = 2,
    PIPES_3D = 3,
    BOUNCING_PRINTER = 4,
    FIREWORKS = 5,
    BOUNCING_LOGO = 6,
    MAZE_3D = 7,
    HYPERSPACE = 8,
    FLIP_CLOCK = 9,
    FIREFLIES = 10,
    AQUA = 11,
    HIGHFLY = 12,
    NIXIE_CLOCK = 13,
    ANALOG_CLOCK = 14,
    EYES = 15,
    /// Not a saver: each run starts a different registered saver the board can run. Kept clear
    /// of the row range, so savers added later never collide with it.
    RANDOM = 100,
};

namespace helix::ui {

/// Color depths a saver draws at, as bits of ScreensaverInfo::depths.
enum SaverDepth : uint8_t {
    SAVER_DEPTH_16 = 1u << 0,
    SAVER_DEPTH_32 = 1u << 1,
};

/// Where a saver shows a print: in its own scene, or on the shared progress card.
enum class PrintDisplay : uint8_t { SCENE, CARD };

/// One registered screensaver.
struct ScreensaverInfo {
    ScreensaverType type;
    /// Stable name: the level store key and a HELIX_SCREENSAVER_NOW value.
    const char* name;
    /// Translation key, which is also the English label in the settings dropdown.
    const char* label_key;
    /// SaverDepth bits the saver draws at.
    uint8_t depths;
    PrintDisplay print_display;
};

/// Every screensaver, in type order starting at 1: row i has type i + 1. The labels are
/// the translation keys the settings dropdown's list is built from.
inline constexpr ScreensaverInfo kScreensavers[] = {
    {ScreensaverType::FLYING_TOASTERS, "toasters", TR_NOOP("Flying Toasters"),
     SAVER_DEPTH_16 | SAVER_DEPTH_32, PrintDisplay::CARD},
    {ScreensaverType::STARFIELD, "starfield", TR_NOOP("Starfield"), SAVER_DEPTH_16 | SAVER_DEPTH_32,
     PrintDisplay::CARD},
    {ScreensaverType::PIPES_3D, "pipes", TR_NOOP("3D Pipes"), SAVER_DEPTH_16 | SAVER_DEPTH_32,
     PrintDisplay::CARD},
    {ScreensaverType::BOUNCING_PRINTER, "bounce", TR_NOOP("Bouncing Printer"),
     SAVER_DEPTH_16 | SAVER_DEPTH_32, PrintDisplay::CARD},
    {ScreensaverType::FIREWORKS, "fireworks", TR_NOOP("Fireworks"), SAVER_DEPTH_16 | SAVER_DEPTH_32,
     PrintDisplay::CARD},
    {ScreensaverType::BOUNCING_LOGO, "logo", TR_NOOP("Bouncing Logo"),
     SAVER_DEPTH_16 | SAVER_DEPTH_32, PrintDisplay::CARD},
    {ScreensaverType::MAZE_3D, "maze", TR_NOOP("3D Maze"), SAVER_DEPTH_16 | SAVER_DEPTH_32,
     PrintDisplay::CARD},
    {ScreensaverType::HYPERSPACE, "hyperspace", TR_NOOP("Hyperspace"),
     SAVER_DEPTH_16 | SAVER_DEPTH_32, PrintDisplay::CARD},
    {ScreensaverType::FLIP_CLOCK, "flipclock", TR_NOOP("Flip Clock"),
     SAVER_DEPTH_16 | SAVER_DEPTH_32, PrintDisplay::SCENE},
    {ScreensaverType::FIREFLIES, "fireflies", TR_NOOP("Fireflies"), SAVER_DEPTH_16 | SAVER_DEPTH_32,
     PrintDisplay::CARD},
    {ScreensaverType::AQUA, "aqua", TR_NOOP("Aqua Surface"), SAVER_DEPTH_16 | SAVER_DEPTH_32,
     PrintDisplay::SCENE},
    {ScreensaverType::HIGHFLY, "highfly", TR_NOOP("High Fly"), SAVER_DEPTH_16 | SAVER_DEPTH_32,
     PrintDisplay::SCENE},
    {ScreensaverType::NIXIE_CLOCK, "nixie", TR_NOOP("Nixie Clock"), SAVER_DEPTH_16 | SAVER_DEPTH_32,
     PrintDisplay::SCENE},
    {ScreensaverType::ANALOG_CLOCK, "analog", TR_NOOP("Analog Clock"),
     SAVER_DEPTH_16 | SAVER_DEPTH_32, PrintDisplay::SCENE},
    {ScreensaverType::EYES, "eyes", TR_NOOP("Eyes"), SAVER_DEPTH_16 | SAVER_DEPTH_32,
     PrintDisplay::SCENE},
};

inline constexpr size_t kScreensaverCount = std::size(kScreensavers);

/// Translation key and English label of the dropdown's first option.
inline constexpr const char* kScreensaverOffLabelKey = TR_NOOP("Off");

/// Stable name of OFF, the persisted value of a screensaver turned off.
inline constexpr const char* kScreensaverOffName = "off";

/// Translation key and English label of the dropdown's last option.
inline constexpr const char* kScreensaverRandomLabelKey = TR_NOOP("Random");

/// Stable name of RANDOM.
inline constexpr const char* kScreensaverRandomName = "random";

/// What each integer /display/screensaver_type value meant, indexed by that number. Frozen:
/// these numbers live on in old configs and backups, so the table never reorders or grows,
/// whatever happens to ScreensaverType or kScreensavers.
inline constexpr const char* kLegacyScreensaverTypeNames[] = {
    "off",       "toasters", "starfield", "pipes",      "bounce",
    "fireworks", "logo",     "maze",      "hyperspace", "flipclock",
};

/// Type a fresh install prefers, when this build can draw it. The screensaver gate measures it
/// and steps it down, or runs a lighter saver in its place, when it costs too much.
inline constexpr ScreensaverType kDefaultScreensaverType = ScreensaverType::FLIP_CLOCK;

/// Highest valid type value.
constexpr int screensaver_last_type() {
    return static_cast<int>(kScreensavers[kScreensaverCount - 1].type);
}

/// A stored type made valid: below OFF reads as OFF, past the last type as the last type, and
/// RANDOM stays RANDOM.
constexpr int clamp_screensaver_type(int value) {
    if (value == static_cast<int>(ScreensaverType::RANDOM)) {
        return value;
    }
    if (value < 0) {
        return 0;
    }
    if (value > screensaver_last_type()) {
        return screensaver_last_type();
    }
    return value;
}

/// The row for `type`, or nullptr for OFF and unregistered values.
constexpr const ScreensaverInfo* find_screensaver(ScreensaverType type) {
    for (const ScreensaverInfo& info : kScreensavers) {
        if (info.type == type) {
            return &info;
        }
    }
    return nullptr;
}

/// Type a fresh install runs at `build_depth` (a SaverDepth bit): the preferred default when it
/// draws at that depth, otherwise the first registered saver that does, and OFF if none do.
/// A 16 bpp build excludes the 32 bpp-only savers, so a default naming one would start nothing.
constexpr ScreensaverType default_screensaver_type(uint8_t build_depth) {
    const ScreensaverInfo* preferred = find_screensaver(kDefaultScreensaverType);
    if (preferred != nullptr && (preferred->depths & build_depth) != 0U) {
        return kDefaultScreensaverType;
    }
    for (const ScreensaverInfo& row : kScreensavers) {
        if ((row.depths & build_depth) != 0U) {
            return row.type;
        }
    }
    return ScreensaverType::OFF;
}

/// The row whose stable name is `name`, or nullptr.
constexpr const ScreensaverInfo* find_screensaver_by_name(std::string_view name) {
    for (const ScreensaverInfo& info : kScreensavers) {
        if (name == info.name) {
            return &info;
        }
    }
    return nullptr;
}

/// Persisted name of `type`: its row's stable name, "random" for RANDOM, or "off" for OFF and
/// unregistered values.
constexpr const char* screensaver_name(ScreensaverType type) {
    if (type == ScreensaverType::RANDOM) {
        return kScreensaverRandomName;
    }
    const ScreensaverInfo* info = find_screensaver(type);
    return info != nullptr ? info->name : kScreensaverOffName;
}

/// Translation key of `type`'s dropdown option: its row's label, Random, or Off.
constexpr const char* screensaver_label_key(ScreensaverType type) {
    if (type == ScreensaverType::RANDOM) {
        return kScreensaverRandomLabelKey;
    }
    const ScreensaverInfo* info = find_screensaver(type);
    return info != nullptr ? info->label_key : kScreensaverOffLabelKey;
}

/// ASCII case-insensitive equality.
constexpr bool equals_ignoring_case(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); i++) {
        const char x = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] - 'A' + 'a') : a[i];
        const char y = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] - 'A' + 'a') : b[i];
        if (x != y) {
            return false;
        }
    }
    return true;
}

/// The type a stored name selects, ignoring case: "off", "random" or a registered name.
/// nullopt for anything else.
constexpr std::optional<ScreensaverType> screensaver_from_name(std::string_view name) {
    if (equals_ignoring_case(name, kScreensaverOffName)) {
        return ScreensaverType::OFF;
    }
    if (equals_ignoring_case(name, kScreensaverRandomName)) {
        return ScreensaverType::RANDOM;
    }
    for (const ScreensaverInfo& info : kScreensavers) {
        if (equals_ignoring_case(name, info.name)) {
            return info.type;
        }
    }
    return std::nullopt;
}

/// The name a legacy integer screensaver_type value stood for, or nullptr out of range.
constexpr const char* legacy_screensaver_name(long long value) {
    if (value < 0 || value >= static_cast<long long>(std::size(kLegacyScreensaverTypeNames))) {
        return nullptr;
    }
    return kLegacyScreensaverTypeNames[value];
}

/**
 * @brief Saver a HELIX_SCREENSAVER_NOW value asks for
 *
 * A registered name starts that saver and "random" a random one. Any other value starts the
 * configured saver, or flying toasters when the configured type is OFF.
 */
constexpr ScreensaverType resolve_screensaver_now(std::string_view value,
                                                  ScreensaverType configured) {
    if (const ScreensaverInfo* info = find_screensaver_by_name(value)) {
        return info->type;
    }
    if (value == kScreensaverRandomName) {
        return ScreensaverType::RANDOM;
    }
    return configured != ScreensaverType::OFF ? configured : ScreensaverType::FLYING_TOASTERS;
}

/**
 * @brief The saver that runs when `configured` is chosen
 *
 * `configured` itself unless `too_heavy(type)` rejects it; then `preferred`, then the first
 * registered saver it does not reject. When it rejects every saver, `configured`,
 * which the manager shows as a static black screen. OFF stays OFF. The stored choice is never
 * rewritten, so a config moved to a faster board runs the saver it names.
 */
template <typename TooHeavy>
constexpr ScreensaverType
runnable_screensaver(ScreensaverType configured, TooHeavy&& too_heavy,
                     ScreensaverType preferred = kDefaultScreensaverType) {
    if (configured == ScreensaverType::OFF || !too_heavy(configured)) {
        return configured;
    }
    if (!too_heavy(preferred)) {
        return preferred;
    }
    for (const ScreensaverInfo& row : kScreensavers) {
        if (!too_heavy(row.type)) {
            return row.type;
        }
    }
    return configured;
}

/// Whether this board can run a saver, as the dropdown and the fallbacks read it.
enum class SaverFit : uint8_t {
    RUNS,      ///< runnable here
    TOO_SLOW,  ///< marked too heavy by the CPU gate; choosing it again clears the mark
    NOT_BUILT, ///< this build has no instance of it
};

/// One option of the settings dropdown.
struct ScreensaverChoice {
    ScreensaverType type = ScreensaverType::OFF;
    /// Listed, but the gate marked it too heavy here, so another saver runs in its place.
    bool too_slow = false;

    bool operator==(const ScreensaverChoice& o) const {
        return type == o.type && too_slow == o.too_slow;
    }
};

/// What the settings dropdown lists, and the option it selects.
struct ScreensaverDropdown {
    std::vector<ScreensaverChoice> choices;
    size_t selected = 0;
};

/**
 * @brief The settings dropdown with `configured` stored
 *
 * In order: OFF, every registered saver this build has (one the gate marked too heavy is
 * marked too_slow), then RANDOM while any saver runs here or RANDOM is the stored choice. The
 * stored choice is selected, so the dropdown shows what is stored even while a fallback runs;
 * a stored saver this build lacks selects the saver that runs instead.
 */
template <typename Fit>
ScreensaverDropdown screensaver_dropdown(Fit&& fit, ScreensaverType configured) {
    const auto not_runnable = [&fit](ScreensaverType t) { return fit(t) != SaverFit::RUNS; };
    ScreensaverDropdown out;
    out.choices.push_back({ScreensaverType::OFF, false});
    bool any_runnable = false;
    for (const ScreensaverInfo& row : kScreensavers) {
        const SaverFit f = fit(row.type);
        any_runnable = any_runnable || f == SaverFit::RUNS;
        if (f != SaverFit::NOT_BUILT) {
            out.choices.push_back({row.type, f == SaverFit::TOO_SLOW});
        }
    }
    if (any_runnable || configured == ScreensaverType::RANDOM) {
        out.choices.push_back({ScreensaverType::RANDOM, false});
    }
    const auto index_of = [&out](ScreensaverType type) -> std::optional<size_t> {
        for (size_t i = 0; i < out.choices.size(); i++) {
            if (out.choices[i].type == type) {
                return i;
            }
        }
        return std::nullopt;
    };
    out.selected =
        index_of(configured)
            .value_or(index_of(runnable_screensaver(configured, not_runnable)).value_or(0));
    return out;
}

/**
 * @brief The saver a Random run starts
 *
 * One of the registered savers `too_heavy(type)` does not reject, chosen by `roll`, leaving out
 * `previous` while any other is runnable so consecutive runs differ. With every saver too heavy,
 * the default, which the manager then shows as its black screen.
 */
template <typename TooHeavy>
ScreensaverType random_screensaver(TooHeavy&& too_heavy, uint32_t roll, ScreensaverType previous) {
    std::vector<ScreensaverType> candidates;
    for (const ScreensaverInfo& row : kScreensavers) {
        if (row.type != previous && !too_heavy(row.type)) {
            candidates.push_back(row.type);
        }
    }
    if (candidates.empty()) {
        return find_screensaver(previous) != nullptr && !too_heavy(previous)
                   ? previous
                   : kDefaultScreensaverType;
    }
    return candidates[roll % candidates.size()];
}

} // namespace helix::ui
