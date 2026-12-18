// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The most a hotend can melt of a material, in mm³/s, and the one rule that
// decides it. A material carries a limit (the user's, a picked catalog
// product's, its type's, or its family's) and each head may carry a cap of
// its own; the effective limit is the lower of the two. Consumers ask
// limit_for() and never read the sources themselves. docs/devel/MAX_VOLUMETRIC_FLOW.md.

#include <optional>
#include <string>
#include <string_view>

namespace helix::max_flow {

/// Where a material's limit came from, most specific first.
enum class Source {
    None,    ///< nothing states one
    User,    ///< the user's value for the material (Material Temperatures)
    Product, ///< the picked catalog product's own (OrcaSlicer's profile)
    Type,    ///< the material type's (OrcaSlicer's generic profile)
    Family,  ///< the type's family: the first shipped type of its compat group
    Hotend,  ///< the head's cap, lower than the material's or the only one
};

/// Every source of a material's limit, mm³/s; 0 where a source states none.
struct MaterialInputs {
    float user = 0.0f;
    float product = 0.0f;
    float type = 0.0f;
    float family = 0.0f;
};

/// The effective limit and where it came from.
struct Limit {
    float mm3_s = 0.0f;
    Source source = Source::None;
    [[nodiscard]] bool known() const {
        return mm3_s > 0.0f;
    }
};

/// The material's limit: the first source that states one, in the order
/// user, product, type, family. Pure.
[[nodiscard]] Limit material_limit(const MaterialInputs& m);

/// The effective limit: the material's, lowered to @p hotend_cap when the
/// head's cap (0 = none) is lower or the material states none. Pure.
[[nodiscard]] Limit resolve(const MaterialInputs& m, float hotend_cap);

/// Volumetric flow of a line @p line_width_mm wide and @p layer_height_mm tall
/// printed at @p speed_mm_s: speed x layer height x line width, mm³/s. Treats the
/// line as a rectangle, the model OrcaSlicer's volumetric limit and Kalico's
/// pa_test extrusion both use.
[[nodiscard]] float volumetric_flow(float speed_mm_s, float layer_height_mm, float line_width_mm);

/// The fastest speed (mm/s) whose flow stays within @p limit_mm3_s; 0 when
/// the line has no area.
[[nodiscard]] float speed_for_flow(float limit_mm3_s, float layer_height_mm, float line_width_mm);

/// speed_for_flow() in whole mm/s, rounded down; a speed within float error of
/// a whole number is that number (3.2 mm³/s at 0.2 x 0.4 is 40, not 39).
[[nodiscard]] float whole_speed_for_flow(float limit_mm3_s, float layer_height_mm,
                                         float line_width_mm);

/// The fastest speed (mm/s of filament) a feed through a @p filament_diameter_mm
/// strand may run while its flow stays within @p limit_mm3_s; 0 when the strand
/// has no area. For extrusions that lay no line (a purge, a load), where
/// volumetric_flow()'s rectangle does not apply: the flow is the strand's
/// cross-section times its speed.
[[nodiscard]] float feed_speed_for_flow(float limit_mm3_s, float filament_diameter_mm);

/// @p requested_mm_min lowered to the feed rate (mm/min, whole) that keeps a
/// @p filament_diameter_mm strand within @p limit_mm3_s. Unchanged when the
/// limit is unknown (<= 0), the strand has no area, or the request is already
/// within it; never below 1 mm/min. Pure.
[[nodiscard]] int hold_feed_rate_mm_min(int requested_mm_min, float limit_mm3_s,
                                        float filament_diameter_mm);

/// The range a limit or cap may be set to, mm³/s.
inline constexpr float kMinSettableMm3S = 0.5f;
inline constexpr float kMaxSettableMm3S = 100.0f;

/// A limit inside the settable range. Outside it a typed or stored limit is no limit. Pure.
[[nodiscard]] constexpr bool is_settable(double mm3_s) {
    return mm3_s >= kMinSettableMm3S && mm3_s <= kMaxSettableMm3S;
}

/// A typed limit: nullopt for an empty field (use the default), 0 for text
/// that is no number or lies outside the settable range, else the value
/// rounded to 0.1. Pure.
[[nodiscard]] std::optional<float> parse_field(std::string_view text);

/// A limit as a field shows it: "12", "3.2"; "" for 0. Pure.
[[nodiscard]] std::string text_for_field(float mm3_s);

/// "3.2 mm³/s": a flow with its unit, joined by a no-break space so a label
/// that wraps at spaces never parts them. Pure.
[[nodiscard]] std::string flow_label(float mm3_s);

/// "40 mm/s", joined the same way. Pure.
[[nodiscard]] std::string speed_label(float mm_s);

/// The sources for @p material as the running app knows them. @p catalog_id is
/// the picked catalog product ("" for none); a product of another material is
/// ignored.
[[nodiscard]] MaterialInputs material_inputs(const std::string& material,
                                             const std::string& catalog_id);

/// The cap the user set for extruder @p extruder_index on the current printer,
/// mm³/s; 0 when none.
[[nodiscard]] float hotend_cap(int extruder_index);

/// Set (or with 0, clear) extruder @p extruder_index's cap on the current printer.
void set_hotend_cap(int extruder_index, float mm3_s);

/// The effective limit for @p material on extruder @p extruder_index.
[[nodiscard]] Limit limit_for(const std::string& material, const std::string& catalog_id,
                              int extruder_index);

} // namespace helix::max_flow
