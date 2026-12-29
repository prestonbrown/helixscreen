// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Live tag-reader state as the Lane Status Surface publishes it (SPEC.md §2.4):
// the `tags` key of `lane_status`, and the same object published by a reader
// that is not the producer as a Klipper object named `lane_tags <name>`. Pure
// parsing plus a board that folds every source's frames, so each field's
// reading is testable without a backend.

#pragma once

#include "json_fwd.h"

#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace helix::lane_tags {

/// The prefix of a tag reader's own Klipper object (`lane_tags <name>`).
inline constexpr std::string_view kObjectPrefix = "lane_tags ";

/// The key of `lane_status` a producer's own readers publish under.
inline constexpr const char* kLaneStatusKey = "tags";

/// The key of `lane_status` and of a reader object that says its publisher switches
/// Moonraker's active spool (SPEC.md §6.3).
inline constexpr const char* kSwitchesActiveSpoolKey = "switches_active_spool";

/// One reader, `tags.readers.<name>`.
struct Reader {
    /// The chip (`rc522`, `pn532`, ...), empty when unstated.
    std::string type;
    bool alive = false;
    /// The lanes it serves; empty for a shared reader the user holds tags up to.
    std::vector<std::string> lanes;

    bool operator==(const Reader& o) const {
        return type == o.type && alive == o.alive && lanes == o.lanes;
    }
};

/// One lane's reading, `tags.lanes.<lane>`.
struct LaneTag {
    /// A tag is on the lane's reader now.
    bool present = false;
    /// The UID last read on the lane, empty when none was.
    std::string uid;
    /// The lane's reader serves other lanes too, which all report what it sees
    /// (SPEC.md §2.4), so the tag may sit on any of them. Set by Board::lane().
    bool shared_reader = false;

    bool operator==(const LaneTag& o) const {
        return present == o.present && uid == o.uid && shared_reader == o.shared_reader;
    }
};

/// A tracker spool reference (SPEC.md §6 `spool: {tracker, id}`).
struct SpoolRef {
    std::string tracker;
    std::string id;

    bool operator==(const SpoolRef& o) const {
        return tracker == o.tracker && id == o.id;
    }
};

/// A tag read on a shared reader and not yet assigned to a lane, `tags.pending`.
struct PendingTag {
    std::string uid;
    /// The spool the tag resolved to, nullopt when it resolved to none.
    std::optional<SpoolRef> spool;

    bool operator==(const PendingTag& o) const {
        return uid == o.uid && spool == o.spool;
    }
};

/// One source's whole `tags` object.
struct Tags {
    std::map<std::string, Reader> readers;
    std::map<std::string, LaneTag> lanes;
    std::optional<PendingTag> pending;

    bool operator==(const Tags& o) const {
        return readers == o.readers && lanes == o.lanes && pending == o.pending;
    }
};

/// Whether @p object_name is a tag reader's own object: the prefix and a
/// non-empty name after it.
[[nodiscard]] bool is_reader_object(std::string_view object_name);

/// The tag reader objects among a printer's Klipper objects, in list order.
[[nodiscard]] std::vector<std::string>
reader_objects(const std::vector<std::string>& printer_objects);

/// Read one `tags` object. A key that is absent, null or of the wrong type
/// reads as its empty value; a lane or reader lane whose name the spec does not
/// allow (`[A-Za-z0-9_]+`) is dropped, as is a pending entry with no UID.
[[nodiscard]] Tags parse_tags(const nlohmann::json& tags);

/// Every source's tags, folded frame by frame.
///
/// A source is `lane_status` (its `tags` key) or a `lane_tags <name>` object.
/// Klipper sends each changed top-level field of an object whole: a frame's
/// `lane_status.tags` replaces that source's tags, and a reader object's
/// `readers`, `lanes` or `pending` replaces that part, a part it leaves out
/// keeping its last value. Not thread-safe; the owner serializes access.
class Board {
  public:
    /// Fold one status frame (object name to changed fields). Returns true when
    /// any source's parsed tags or switches_active_spool() changed.
    bool apply(const nlohmann::json& status);

    /// What the readers say of @p lane: the first source by name that has a tag
    /// present there, else the first source that reports the lane at all;
    /// nullopt when no source reports it. shared_reader is set when that
    /// source lists a reader serving @p lane and another lane.
    [[nodiscard]] std::optional<LaneTag> lane(std::string_view lane) const;

    /// Each source's pending tag, by source name.
    [[nodiscard]] std::map<std::string, PendingTag> pending() const;

    /// Each source's parsed tags, by source name (`lane_status` or the object name).
    [[nodiscard]] const std::map<std::string, Tags>& sources() const {
        return parsed_;
    }

    /// Whether any source last reported that it switches the active spool.
    [[nodiscard]] bool switches_active_spool() const {
        return !switchers_.empty();
    }

    /// Forget what a source said about switching the active spool when its object is
    /// not among @p printer_objects. Returns true when switches_active_spool() changed.
    bool retain_switchers(const std::vector<std::string>& printer_objects);

    /// Forget a source whose object @p whole_status holds without the key. @p whole_status
    /// must carry every subscribed field of each object it names: a changes-only frame, or
    /// a snapshot stripped of newer fields, says nothing by leaving one out. Returns true
    /// when switches_active_spool() changed.
    bool drop_unstated_switchers(const nlohmann::json& whole_status);

    void clear();

  private:
    /// Fold @p fields into @p source's tags: each of `readers`, `lanes` and
    /// `pending` present replaces its part, and an absent one keeps it.
    bool fold(const std::string& source, const nlohmann::json& fields);

    /// Take @p source's switches_active_spool from @p fields. A frame without the key
    /// keeps the last value; anything but a JSON true reads false.
    void fold_switcher(const std::string& source, const nlohmann::json& fields);

    std::map<std::string, Tags> parsed_;
    std::set<std::string> switchers_;
};

} // namespace helix::lane_tags
