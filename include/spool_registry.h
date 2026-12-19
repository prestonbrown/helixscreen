// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The printer's local spool registry as a client sees it (lane-status-spec SPEC.md §6.1 and
// §6.2): local spool records read into the SpoolInfo the spool views draw, and the list a
// `spools` reply keeps up to date. Nothing here names a program that owns a registry; the
// endpoints a screen calls are in spool_tag_providers.h.
//
// Any client of the printer's database can write the namespace, so every field of a record
// is checked before a view sees it. A record that fails is skipped, never repaired.

#include "json_fwd.h"
#include "lane_tags.h"
#include "local_spool_ref.h"
#include "spoolman_types.h"

#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace helix::spool_registry {

/// The longest string a record may hold, in bytes (`comment`: kMaxCommentBytes).
inline constexpr std::size_t kMaxTextBytes = 256;
inline constexpr std::size_t kMaxCommentBytes = 1024;

/// The most records a list keeps: 200 that are not archived and 100 archived.
inline constexpr std::size_t kMaxSpools = 300;

/// One tag stuck to a spool.
struct Tag {
    /// Upper-case hex, no separators.
    std::string uid;
    /// The decoder's name, as in a lane record's `tag`.
    std::string format;

    bool operator==(const Tag& o) const {
        return uid == o.uid && format == o.format;
    }
};

/// A local spool record: what the spool views draw, and what they do not.
struct Record {
    /// The id is the record's number. `filament_id` and `vendor_id` stay 0: a record
    /// has no catalog entries. `remaining_weight_g` is SpoolInfo::kRemainingUnknown when
    /// neither the record nor its filament states a full weight.
    SpoolInfo info;
    bool archived = false;
    std::vector<Tag> tags;
    /// The lane that last held the spool, "" for none. History only.
    std::string last_lane;
    /// The spool this record became in another tracker, once exported.
    std::optional<lane_tags::SpoolRef> exported;
    std::string updated;

    /// The ref a lane record carries for this spool.
    [[nodiscard]] lane_tags::SpoolRef ref() const {
        return local_ref(info.id);
    }
};

/// The grams of filament left: the full weight (@p initial, else @p filament_weight) minus
/// @p used, never below 0; nullopt when neither weight is stated.
[[nodiscard]] std::optional<double>
remaining_weight(std::optional<double> initial, std::optional<double> filament_weight, double used);

/// @p record as a Record, or nullopt when it breaks the registry's rules: a required field
/// missing or of the wrong type, a number that is not finite or is negative (`density` and
/// `diameter` must be above 0), a string over its limit or with a control character or ill-formed
/// UTF-8, a tag that is not hex, or an id that is not a record number. A color that is not
/// hex reads as unstated.
[[nodiscard]] std::optional<Record> parse_record(const nlohmann::json& record);

/// The spool records a screen holds, folded from `spools` replies.
class SpoolList {
  public:
    /// Fold one reply (`revision`, `full`, `spools`, `removed`, `lanes`). A full reply
    /// replaces everything held; a partial one adds or replaces the records it carries and
    /// drops those it lists as removed. A record that fails parse_record() is skipped, and
    /// a held spool whose update fails is dropped rather than shown out of date. Returns
    /// false, changing nothing, when the reply is not one.
    bool apply(const nlohmann::json& reply);

    /// Forget everything: the next since() asks for all records.
    void clear();

    /// The revision to send as `since`, nullopt before the first reply: ask for everything.
    /// A caller that changes which records it asks for (`archived`) calls clear() first.
    [[nodiscard]] std::optional<int> since() const {
        return revision_;
    }

    [[nodiscard]] const std::map<int, Record>& spools() const {
        return spools_;
    }

    [[nodiscard]] const Record* find(int id) const;

    /// Whether what is held proves the registry no longer offers spool @p id: it is
    /// archived, the registry listed it as removed, or a whole list arrived without it. An
    /// empty list, a list with a record that could not be read, and no list at all prove
    /// nothing.
    [[nodiscard]] bool proves_gone(int id) const;

    /// Each lane the registry was told about, to the id of the spool in it.
    [[nodiscard]] const std::map<std::string, int>& lanes() const {
        return lanes_;
    }

  private:
    std::optional<int> revision_;
    std::map<int, Record> spools_;
    std::map<std::string, int> lanes_;
    /// Held spools the registry has since listed as removed.
    std::set<int> removed_;
    /// Spools whose record is there and breaks the rules.
    std::set<int> unreadable_;
    /// The list held is not known to name every spool.
    bool incomplete_ = true;
};

} // namespace helix::spool_registry
