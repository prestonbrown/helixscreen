// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Tip forming values and the decisions the tip forming tuner makes from them:
// suggestions from a hotend's measurements, the change a judged tip implies, and
// the command and config lines that carry the values. Pure: no LVGL, no network.
//
// The values are the SuperSlicer tip forming model that AFC's [AFC_form_tip] and
// Happy Hare's _MMU_FORM_TIP both run: a fast pull out of the melt zone, a slower
// pull to the top of the cooling span, then strokes up and down inside that span.

#include "json_fwd.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace helix::tip {

/// One tip forming setup, in the firmware's units (mm, mm/s, mm^3, C, s). Defaults are
/// the ones the firmware uses for a key its config leaves out.
struct TipFormValues {
    float ramming_volume = 0.0f;
    float toolchange_temp = 0.0f; ///< 0: no temperature change
    float unloading_speed_start = 80.0f;
    float unloading_speed = 18.0f;
    float cooling_tube_position = 35.0f;
    float cooling_tube_length = 10.0f;
    float initial_cooling_speed = 10.0f;
    float final_cooling_speed = 50.0f;
    int cooling_moves = 4;
    bool use_skinnydip = false;
    float skinnydip_distance = 4.0f;
    float dip_insertion_speed = 4.0f;
    float dip_extraction_speed = 4.0f;
    float melt_zone_pause = 4.0f;
    float cooling_zone_pause = 4.0f;
};

[[nodiscard]] bool same_values(const TipFormValues& a, const TipFormValues& b);

/// A hotend's side view, measured along the filament path.
struct HotendGeometry {
    float nozzle_to_block_top_mm = 0.0f;   ///< nozzle tip to heater block top
    float block_top_to_sink_top_mm = 0.0f; ///< heater block top to heatsink top
    float heatsink_mm = 0.0f;              ///< the heatsink's own height
};

struct HotendProfile {
    const char* id;   ///< stable key, stored in settings
    const char* name; ///< untranslated; the UI passes it through lv_tr()
    HotendGeometry geometry;
};

/// The id of the geometry the user measured.
inline constexpr const char* kCustomHotendId = "custom";

/// The shipped profiles, TZ V6 2.0 first.
[[nodiscard]] const std::vector<HotendProfile>& hotend_profiles();
[[nodiscard]] std::optional<HotendProfile> find_hotend_profile(std::string_view id);

/// Heights above the nozzle tip, for the side view and the suggestion.
struct HotendZones {
    float block_top_mm = 0.0f;
    float sink_bottom_mm = 0.0f;
    float sink_top_mm = 0.0f;
};
/// nullopt when a measurement is not positive or the heatsink is taller than the
/// span above the block.
[[nodiscard]] std::optional<HotendZones> hotend_zones(const HotendGeometry& g);

/// Where the strand's end travels during the cooling moves: it is pulled to
/// position + length, then strokes between the two depths.
struct CoolingSpan {
    float low_mm = 0.0f;
    float high_mm = 0.0f;
};
[[nodiscard]] CoolingSpan cooling_span(const TipFormValues& v);

/// How far under the print temperature the suggested cool-down sits.
inline constexpr int kToolchangeDropC = 30;

/// The starting values for @p zones at @p print_temp_c: the cooling span inside the
/// heatsink, a cool-down kToolchangeDropC under the print temperature, no ramming,
/// 80/40 mm/s pulls and 8 cooling moves. Keys it does not decide keep @p current.
[[nodiscard]] TipFormValues suggest(const HotendZones& zones, int print_temp_c,
                                    const TipFormValues& current);

/// What the end of the strand looked like.
enum class TipShape : int { CleanTaper = 0, LongHair = 1, FatRibbed = 2, Blob = 3 };
[[nodiscard]] bool tip_shape_valid(int value);

/// A value the tuner changes between passes.
enum class TipKey : int {
    RammingVolume = 0,
    ToolchangeTemp,
    CoolingTubePosition,
    CoolingMoves,
    UseSkinnydip,
    SkinnydipDistance,
};

struct TipChange {
    TipKey key = TipKey::RammingVolume;
    float from = 0.0f;
    float to = 0.0f;
};

struct TipAdjustment {
    TipFormValues next;
    std::vector<TipChange> changes; ///< empty: keep these values
    bool at_limit = false;          ///< the shape asks for a change no value has room for
};

/// The most cooling moves the tuner asks for.
inline constexpr int kMaxCoolingMoves = 12;

/// The next pass's values after a tip judged @p shape. Every change stays inside
/// @p zones and above the material's printable floor @p min_temp_c.
[[nodiscard]] TipAdjustment adjust(const TipFormValues& v, TipShape shape, const HotendZones& zones,
                                   int print_temp_c, int min_temp_c);

/// The runtime command carrying every value, e.g. "SET_TIP_FORMING RAMMING_VOLUME=0 ...".
[[nodiscard]] std::string set_command(const TipFormValues& v);

/// The config lines for the values that differ from @p loaded, key then text, in the
/// firmware's spelling ("cooling_moves", "8").
[[nodiscard]] std::vector<std::pair<std::string, std::string>>
config_lines(const TipFormValues& v, const TipFormValues& loaded);

/// @p key's value in @p v as the config file spells it ("8", "True"); empty for a key
/// the tip forming section does not have.
[[nodiscard]] std::string config_text(const TipFormValues& v, std::string_view key);

/// The values Klipper started with, from the section's object in configfile.settings;
/// keys it leaves out keep the firmware defaults.
[[nodiscard]] TipFormValues values_from_settings(const nlohmann::json& section);

} // namespace helix::tip
