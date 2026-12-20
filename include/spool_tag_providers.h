// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Spool tag sources HelixScreen talks to natively: a reader on the printer host that
// decodes a tapped tag, offers the scan for a lane and takes the screen's pick. The ONLY
// place that names a source's Klipper object, endpoints or lease client id: generic code
// asks these functions. Adding a source is one row in spool_tag_providers.cpp.
//
// Everything a source publishes comes off a sticker anyone can write, so every text,
// color, temperature and id is checked here, before it reaches a subject or a lane record.

#include "ams_tag_reading.h"
#include "json_fwd.h"
#include "lane_tags.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace helix {
class PrinterDiscovery;
} // namespace helix

namespace helix::spool_tags {

/// The longest text kept from a scan, in bytes, cut at a character boundary.
inline constexpr std::size_t kMaxTextBytes = 64;

/// What a decoded tag says about the filament. An unset field is one the tag did not state
/// or stated out of range.
struct ScanFilament {
    std::string brand;
    /// The product or color name the tag carries.
    std::string name;
    /// "Silk", "Matte", "HF", ...
    std::vector<std::string> modifiers;
    /// Further colors of a multi-color spool, 0xRRGGBB.
    std::vector<uint32_t> extra_colors;
    std::optional<int> nozzle_min_c;
    std::optional<int> nozzle_max_c;
    std::optional<int> bed_c;
    /// Net filament on a full spool, grams.
    std::optional<float> weight_g;

    bool operator==(const ScanFilament& o) const {
        return brand == o.brand && name == o.name && modifiers == o.modifiers &&
               extra_colors == o.extra_colors && nozzle_min_c == o.nozzle_min_c &&
               nozzle_max_c == o.nozzle_max_c && bed_c == o.bed_c && weight_g == o.weight_g;
    }
};

/// The last tag the source read.
struct Scan {
    /// Upper-case hex, no separators; empty when the source sent none that reads.
    std::string uid;
    /// The tag chip family as the source names it ("ntag215", ...).
    std::string tag_kind;
    /// The decoder that read it ("OpenSpool", "Bambu", ...), empty when none did.
    std::string format;
    /// A short name for prompts: brand, material, modifiers.
    std::string title;
    std::string material;
    std::optional<uint32_t> color_rgb;
    /// The Spoolman spool the source found for the tag.
    std::optional<int> spoolman_id;
    /// The spool in any tracker the tag is linked to (`last.spool_ref`, contract 1.1);
    /// unset when the tag has none or the source does not say.
    std::optional<lane_tags::SpoolRef> spool_ref;
    /// The source's clock when the tag was read, seconds.
    double time = 0.0;
    /// Set when a decoder understood the tag.
    std::optional<ScanFilament> filament;

    bool operator==(const Scan& o) const {
        return uid == o.uid && tag_kind == o.tag_kind && format == o.format && title == o.title &&
               material == o.material && color_rgb == o.color_rgb && spoolman_id == o.spoolman_id &&
               spool_ref == o.spool_ref && time == o.time && filament == o.filament;
    }
};

/// One lane the source offers a pending scan to.
struct Choice {
    /// The source's slot number, what an assign call names.
    int slot = 0;
    /// The producer's lane name (lane_status / lane_data); empty when the source gave none
    /// that the spec allows, and then it never matches a backend lane.
    std::string lane;
    std::string label;
    std::string material;
    std::optional<uint32_t> color_rgb;
    bool loaded = false;

    bool operator==(const Choice& o) const {
        return slot == o.slot && lane == o.lane && label == o.label && material == o.material &&
               color_rgb == o.color_rgb && loaded == o.loaded;
    }
};

/// What the source offers while a scan is pending.
struct Choices {
    std::string hint;
    /// The scan names no spool and the source can create one.
    bool create_spool = false;
    std::vector<Choice> slots;

    bool operator==(const Choices& o) const {
        return hint == o.hint && create_spool == o.create_spool && slots == o.slots;
    }
};

enum class WriteState { Waiting, Done, Failed };

/// A tag write in progress or just finished.
struct WriteJob {
    WriteState state = WriteState::Waiting;
    std::string title;
    std::string format;
    std::string message;

    bool operator==(const WriteJob& o) const {
        return state == o.state && title == o.title && format == o.format && message == o.message;
    }
};

/// What the source's local spool registry allows (contract 1.1 `registry`).
enum class RegistryState {
    Off,         ///< Not published: no registry, or a source that has none
    Active,      ///< The source owns it: spools can be read and edited
    Spoolman,    ///< Spoolman is configured: read-only, can export
    OtherOwner,  ///< Another program owns it: readable, never written
    Unavailable, ///< Not read yet, or in a format this source does not know
};

/// Progress of the registry's copy to Spoolman (`registry_export`).
struct RegistryExport {
    enum class Phase { Running, Done, Failed };
    Phase phase = Phase::Running;
    int done = 0;
    int total = 0;
    /// The source's words for a failure; cleaned like any tag text. Never shown as is.
    std::string message;

    bool operator==(const RegistryExport& o) const {
        return phase == o.phase && done == o.done && total == o.total && message == o.message;
    }
};

/// A source's state, folded frame by frame. A field the source has not sent reads as its
/// empty value.
struct ScanState {
    /// The row whose object the frames name; -1 until a frame names one.
    int provider = -1;
    /// The contract version as published, "" when none was.
    std::string contract;
    bool enabled = false;
    /// The reader's name, its state ("connected" when it answers) and its last error.
    std::string reader;
    std::string reader_state;
    std::string reader_error;
    /// A scan waits for a lane.
    bool pending = false;
    std::optional<Scan> last;
    /// The client holding the screen lease, "" for none.
    std::string screen;
    std::optional<Choices> choices;
    std::optional<WriteJob> write;
    /// Readers sit in the slots and read each spool as it loads.
    bool slot_reader = false;
    /// The source sets pressure advance for the loaded spool itself.
    bool pa_override = false;
    /// A string this build does not know reads as Unavailable, an absent field as Off.
    RegistryState registry = RegistryState::Off;
    /// `meta.revision` of the registry: it changes whenever a record or the lane map does.
    /// Unset until the source has read the registry.
    std::optional<int> registry_revision;
    /// The last copy to Spoolman; unset before the first one.
    std::optional<RegistryExport> registry_export;
};

/// The calls a screen makes. Each source names them its own way.
enum class Call {
    Lease,       ///< Claim or end this screen's lease on the prompt
    Assign,      ///< The source applies the pending scan to one of its slots
    Consumed,    ///< The screen applied the pending scan to a lane itself
    Cancel,      ///< Close the pending scan
    Rescan,      ///< Read the reader again
    Prompt,      ///< Offer the last scan again
    CreateSpool, ///< Create a spool for the pending scan
    // The local spool registry (contract 1.1)
    Spools,         ///< Read spool records, all or those changed since a revision
    Spool,          ///< Read one record
    SpoolSet,       ///< Edit a record, or make one
    SpoolLane,      ///< Tell the registry which spool a lane holds
    SpoolArchive,   ///< Archive or restore a record
    SpoolDelete,    ///< Remove a record
    ExportSpoolman, ///< Copy the records into Spoolman
};

/// Whether a source publishing @p contract ("<major>.<minor>") speaks a contract this
/// build reads: major 1.
[[nodiscard]] bool contract_supported(std::string_view contract);

/// Whether @p state comes from a source this build talks to: a frame named its object and
/// the contract it publishes is supported. Anything else leaves the source to its own UI.
[[nodiscard]] bool active(const ScanState& state);

/// Whether @p object is the Klipper object of the source @p state is active for: this
/// screen then does that source's job, and a plugin for it stands down.
[[nodiscard]] bool handles_object(const ScanState& state, std::string_view object);

/// {object: null} for every row this printer's object list matches; empty on the rest.
[[nodiscard]] nlohmann::json required_status_objects(const PrinterDiscovery& hw);

/// Whether any row's object is in this printer's object list. Says nothing about the
/// contract, which arrives with the first status.
[[nodiscard]] bool present(const PrinterDiscovery& hw);

/// Fold one status frame (object name to changed fields) into @p state. A field the frame
/// carries replaces the last value, null clearing it; one it leaves out keeps its value.
/// Returns true when the frame named a row's object.
bool apply(ScanState& state, const nlohmann::json& status);

/// The JSON-RPC method for @p call on @p state's source, "" before a frame named one.
[[nodiscard]] std::string method(const ScanState& state, Call call);

/// The client id this build leases the prompt under, "" before a frame named a source.
[[nodiscard]] std::string lease_client(const ScanState& state);

/// Params for Call::Lease: hold the prompt for @p seconds; 0 ends this screen's lease.
[[nodiscard]] nlohmann::json lease_params(const ScanState& state, int seconds);

/// Params for Call::Assign: the source applies the pending scan to @p slot.
[[nodiscard]] nlohmann::json assign_params(int slot);

/// Params for Call::Consumed: this screen applied the scan with @p uid to @p lane itself,
/// linking @p spool, or nothing when nullopt.
[[nodiscard]] nlohmann::json consumed_params(const std::string& lane, const std::string& uid,
                                             const std::optional<lane_tags::SpoolRef>& spool);

/// Params for Call::Rescan; @p slot picks one of the per-slot readers.
[[nodiscard]] nlohmann::json rescan_params(std::optional<int> slot);

/// Params for Call::CreateSpool: make a spool from the tag with @p uid. The source refuses when
/// another tag is waiting by then, so no spool is made from a tag the person did not see. An
/// empty @p uid names none.
[[nodiscard]] nlohmann::json create_spool_params(const std::string& uid);

/// Params for the calls that take none (Cancel, Prompt).
[[nodiscard]] nlohmann::json empty_params();

/// Params for Call::Spools: every record, or with @p since (the revision of the last reply
/// held) only those changed after it. @p archived adds the archived records.
[[nodiscard]] nlohmann::json spools_params(std::optional<int> since, bool archived);

/// Params for Call::Spool, Call::SpoolDelete and the other calls that name one record.
[[nodiscard]] nlohmann::json spool_params(const std::string& id);

/// Params for Call::SpoolSet: @p set holds only the fields to change, nested as in the record,
/// plus `remaining_weight` or `gross_weight` to correct the weight. Without @p id a record
/// is made. `used_weight` is dropped from @p set: the owner works it out.
[[nodiscard]] nlohmann::json spool_set_params(const std::optional<std::string>& id,
                                              const nlohmann::json& set);

/// Params for Call::SpoolLane: @p lane holds the spool @p id now, or none when nullopt.
[[nodiscard]] nlohmann::json spool_lane_params(const std::string& lane,
                                               const std::optional<std::string>& id);

/// Params for Call::SpoolArchive.
[[nodiscard]] nlohmann::json spool_archive_params(const std::string& id, bool archived);

/// Params for Call::ExportSpoolman: every record that is not exported, or only @p ids.
[[nodiscard]] nlohmann::json export_params(const std::vector<std::string>& ids);

/// The `spool_ref` of a reply to create_spool or assign; nullopt for none or a malformed one.
[[nodiscard]] std::optional<lane_tags::SpoolRef> reply_spool_ref(const nlohmann::json& reply);

/// Who applies a pending scan to the lane a person picked.
struct PickPlan {
    /// The source assigns: it drives this filament system and offers the lane.
    bool source_assigns = false;
    /// The source's slot number to assign, when it does.
    int slot = 0;
};

/// The source assigns when its offer names @p lane (the lane name the backend's tag reader
/// uses for the picked slot); otherwise this screen commits the scan itself and reports it
/// consumed. A lane the source left unnamed never matches.
[[nodiscard]] PickPlan plan_pick(const ScanState& state, const std::string& lane);

/// What @p scan states about the spool, as a tag reading a slot can be reset to. The
/// Spoolman id is the source's lookup, not a field the slot shows.
[[nodiscard]] ams::TagReading tag_reading_from(const Scan& scan);

/// The tag reading a slot's editor shows for @p scan, the scan last assigned to it, while
/// the slot still holds that spool: nullopt when no scan went there, the slot is empty, or
/// it is linked to another spool than the scan's.
[[nodiscard]] std::optional<ams::TagReading> assigned_tag_reading(const SlotInfo& slot,
                                                                  const std::optional<Scan>& scan);

/// @p text as kept from a tag: cut to kMaxTextBytes at a character boundary, control
/// characters dropped, and empty when that kept part holds an ill-formed UTF-8 sequence
/// (bytes past the cut are not read).
[[nodiscard]] std::string clean_text(std::string_view text);

/// 0xRRGGBB for exactly six hex digits, else nullopt.
[[nodiscard]] std::optional<uint32_t> parse_rgb(std::string_view hex);

} // namespace helix::spool_tags
