// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "json_fwd.h"
#include "lvgl.h"
#include "tips_manager.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace helix::featured_tip {

/// One Moonraker database item another program on the printer host writes to
/// put a line on the tips widget: the joke a chat bot just posted, say.
/// Value: {"id", "title", "details", "source", "posted_at"}. `title` is what
/// the tile shows, `details` what a tap opens. `id` names one event, so a
/// rewrite of the same event shows once.
inline constexpr const char* kNamespace = "helix-screen";
inline constexpr const char* kKey = "featured_tip";

/// Mixed with tips: a featured line older than this when first seen is
/// skipped, so a screen that boots after the chat has moved on does not
/// replay it, and a shown line holds the tile for one rotation.
inline constexpr double kMaxAgeSeconds = 600.0;

/// Featured lines replacing tips (opt-in): the latest line holds the tile
/// until a newer one arrives or it is this old, so a writer that stopped
/// posting does not pin one line to the screen forever.
inline constexpr double kReplaceMaxAgeSeconds = 7.0 * 24 * 3600;

/// How long the tips widget waits before asking for the record again, after
/// @p misses consecutive answers that the key does not exist. No writer is the
/// normal state, and each miss is a line in Moonraker's log, so the wait doubles
/// from kPollIntervalMs up to kMaxPollIntervalMs. A record that appears is shown
/// at the next poll, so the cap is also the longest a new line waits; it stays
/// well inside kMaxAgeSeconds, so a line found late is still fresh.
inline constexpr uint32_t kPollIntervalMs = 15000;
inline constexpr uint32_t kMaxPollIntervalMs = 300000;
uint32_t poll_interval_ms(int misses);

/// Tips-widget config key: true lets featured lines replace the tips while one
/// is current; false (or absent) mixes each one in for a single rotation.
inline constexpr const char* kConfigFeaturedOnly = "featured_only";

struct FeaturedTip {
    std::string id;
    std::string title;
    std::string details;
    std::string source;
    double posted_at = 0.0; ///< Unix seconds; 0 when the writer gave none
};

/// The record, or nullopt when it has no id or no title. Never throws.
std::optional<FeaturedTip> parse_record(const nlohmann::json& value);

/// Whether featured lines replace the tips under this widget @p config. Default false.
bool featured_only(const nlohmann::json& config);

/// The oldest a line may be and still show: kReplaceMaxAgeSeconds when
/// @p featured_only, else kMaxAgeSeconds.
double max_age_seconds(bool featured_only);

/// Whether @p tip is still worth showing at @p now_s (Unix seconds) under
/// @p max_age_s. A record without a time is fresh; one from the future (clock
/// skew) is too.
bool is_fresh(const FeaturedTip& tip, double now_s, double max_age_s = kMaxAgeSeconds);

/// PrintingTip::category of a featured line, which the tile shows without the
/// "Tip:" label and in the largest font that holds all of it.
inline constexpr const char* kCategory = "featured";

/// The tips widget's tip for @p tip: the line as the title, and for the tap,
/// the line again above its details under the writer's name.
PrintingTip to_printing_tip(const FeaturedTip& tip);

/// Whether @p tip came from to_printing_tip().
bool is_featured(const PrintingTip& tip);

/// The face a featured line shows in: the first of @p faces (largest first) in
/// which all of @p text, wrapped at @p max_w with the label's @p letter_space
/// and @p line_space, is at most @p max_h tall, since a joke cut off before its
/// punchline is no joke. The last face when none is, which then ends in the
/// ellipsis; nullptr only for an empty list.
const lv_font_t* fit_font(const std::string& text, const std::vector<const lv_font_t*>& faces,
                          int32_t max_w, int32_t max_h, int32_t letter_space, int32_t line_space);

} // namespace helix::featured_tip
