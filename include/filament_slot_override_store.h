// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_types.h"
#include "filament_slot_override.h"
#include "helix_shared_callback.h"
#include "lane_source_store.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "hv/json.hpp" // JSON_HPP_OK: LaneDataRecord holds the wire json by value

namespace helix {
class IMoonrakerAPI;
}

namespace helix::ams {

// Outer Moonraker DB key convention for per-slot lane_data records. The two
// styles carry the SAME 0-based inner "lane" field but different outer keys:
//   - Lane: "laneN" (1-based, AFC/Happy Hare convention) — filament systems.
//   - Tool: "T<n>"  (0-based, Orca/Mainsail tool convention) — tool changers.
// A tool changer converging on the T<n> key style makes HelixScreen writes
// overwrite Mainsail #2510's records instead of duplicating them. See
// docs/specs/filament_slots.md § "Interoperating readers and writers".
enum class LaneKeyStyle { Lane, Tool };

// Maps an AmsType to its lane_data key style: tool changers use T<n> keys,
// every filament-switching system laneN.
inline LaneKeyStyle lane_key_style_for(AmsType t) {
    return is_tool_changer(t) ? LaneKeyStyle::Tool : LaneKeyStyle::Lane;
}

/// The `lane_name` a record HelixScreen writes for @p slot_index carries.
[[nodiscard]] std::string record_lane_name(int slot_index, LaneKeyStyle style);

/// The Lane Status Surface version and writer name HelixScreen's records carry
/// (Lane Status Surface §5).
inline constexpr const char* kLaneDataLssVersion = "0.1";
inline constexpr const char* kLaneDataWriter = "helixscreen";

/// The namespace every lane_data writer shares. A store on any other name holds
/// HelixScreen's extras for a backend whose firmware owns lane_data.
inline constexpr const char* kLaneDataNamespace = "lane_data";

/// The Lane Status Surface §5 record HelixScreen writes for @p slot_index. Every spec key
/// is present; an unknown value is null, never a placeholder. Keys only
/// HelixScreen reads carry the helix_ prefix.
[[nodiscard]] nlohmann::json to_lane_data_record(int slot_index, const FilamentSlotOverride& o,
                                                 LaneKeyStyle style = LaneKeyStyle::Lane);

/// The OrcaSlicer filament preset id a record for @p o names, and the
/// helix_filament_id_source marker beside it (nullptr for a catalog pick's own
/// id). The linked spool's own Orca id first, because the tracker wins on
/// identity (Lane Status Surface §6); then an id the catalog records for this
/// one product, picked or named by the spool's brand and name; failing both, the family's Generic
/// preset, a material claim rather than a product one. Empty when none applies.
struct OrcaFilamentId {
    std::string id;
    const char* source = nullptr;
    /// The id is the family's Generic preset, a material claim only.
    bool generic = false;
};
[[nodiscard]] OrcaFilamentId orca_filament_id_for(const FilamentSlotOverride& o);

/// Parse a lane record, ours or another writer's, back into its slot index and
/// fields. Reads the RFC spellings first and the legacy ones (`vendor`,
/// `spool_name`, `helix_material`) after. nullopt for a record with no valid
/// "lane" field.
[[nodiscard]] std::optional<std::pair<int, FilamentSlotOverride>>
from_lane_data_record(const nlohmann::json& j);

/// Which of the fields a firmware may or may not hold an extras record keeps.
/// The defaults are AFC's: its lane holds the weight, not the brand or name.
struct ExtrasFields {
    bool remaining_weight = false;
    bool total_weight = true;
    bool brand = true;
    bool spool_name = true;
    /// The Spoolman spool, and what Spoolman says it is: for a firmware that
    /// has no field for the link.
    bool spoolman_link = false;
};

/// The record an extras namespace stores: only what the firmware cannot hold
/// (colour name, catalog pick, the link to a spool of the printer's registry,
/// and whichever of @p fields the firmware does not hold) and HelixScreen's
/// bookkeeping. A material or colour in it, and a Spoolman id unless @p fields
/// keeps it, is ignored on read and never written: the firmware's value is the
/// lane's.
[[nodiscard]] FilamentSlotOverride extras_only(const FilamentSlotOverride& o,
                                               ExtrasFields fields = {});

/// True when @p wire names a writer other than HelixScreen (Lane Status Surface S2). A
/// record with no writer is legacy and replaceable.
[[nodiscard]] bool written_by_another_producer(const nlohmann::json& wire);

/// True when HelixScreen wrote @p wire: signed by it, or carrying its keys
/// under another writer's signature.
[[nodiscard]] bool written_by_helixscreen(const nlohmann::json& wire);

/// The namespace HelixScreen's own plain keys live in (save_key_async()).
inline constexpr const char* kHelixKeysNamespace = "helix-screen";

/// One parsed record plus the JSON it came from.
struct LaneDataRecord {
    FilamentSlotOverride record;
    nlohmann::json wire;
    std::string key{}; ///< The database key it was read under; empty for the style's own
    /// In a store that knows its lanes by name: the numbered keys the lane's record is or was
    /// under. The next write or clear of the lane deletes them.
    std::vector<std::string> numbered_keys{};
    /// The record has yet to move to its lane's name, or its old copy to be deleted.
    bool move_due = false;
};

/// For a namespace whose records belong to a lane's NAME, since the slot a lane has changes with
/// the units present: which lane is which slot now, and which lane a record that carries only a
/// number is about.
struct NamedLanes {
    std::vector<std::string> by_slot;
    std::vector<std::string> by_number;
};

/// Where the bypass record sits among the slots of a store with NamedLanes, clear of any lane.
/// Its key there is kBypassLaneName.
inline constexpr int kNamedBypassIndex = kLanesPerBackend - 1;

/// Why a lane record is written.
enum class WriteCause {
    User,
    /// The firmware's reading. Every HelixScreen on the printer sees the same reading, one of them
    /// perhaps as the echo of its own edit, so the record is read first and left alone when it is
    /// no longer the one the store knows, or when a newer write of ours began. Dropped that way,
    /// the write still calls back with success and on_written.
    Reading,
};

/// Raw firmware copies (is_firmware_copy()) by slot.
using FirmwareCopies = std::unordered_map<int, nlohmann::json>;

/// Whether the raw record @p record is HelixScreen's copy of a firmware reading
/// (`helix_firmware_copy`, signed by HelixScreen): published so a slicer sees the
/// lane, stating nothing a user chose. No reader may take it for the lane's
/// record. Another client's rewrite can carry the key through; without
/// HelixScreen's signature it is that client's record.
[[nodiscard]] bool is_firmware_copy(const nlohmann::json& record);

/// The copy HelixScreen publishes for a lane nobody edited: the firmware's
/// @p material and @p color, in a lane that holds a spool.
[[nodiscard]] FilamentSlotOverride firmware_copy_record(const std::string& material,
                                                        std::optional<uint32_t> color);

/// Whether @p wire, which parsed to @p record, is a record HelixScreen signed that
/// states nothing about a spool: what an eject leaves when the lane does not
/// keep its spool.
[[nodiscard]] bool is_blank_own_record(const nlohmann::json& wire,
                                       const FilamentSlotOverride& record);

/// Parse a whole namespace document, one record per slot. Records are matched
/// by their inner `lane` field, never the key (Lane Status Surface S3); when two records
/// name one slot, the one under our canonical key wins. Non-object siblings
/// (`seated`) are skipped, and a record that does not parse costs its slot
/// only. Firmware copies are never among the records; @p copies, when given,
/// receives them.
[[nodiscard]] std::unordered_map<int, LaneDataRecord>
parse_namespace_document(const nlohmann::json& namespace_doc, LaneKeyStyle key_style,
                         const std::string& log_tag = "shared", FirmwareCopies* copies = nullptr);

/// The same for a store with NamedLanes. A record under a lane's name is that lane's; one under a
/// number is lanes.by_number's, and wins over the named one only when it was written later, by an
/// older HelixScreen. A numbered record equal to a named one is what a move cut short left behind,
/// so it is that lane's whatever its number says now. A record no slot answers for is left out and
/// never touched.
[[nodiscard]] std::unordered_map<int, LaneDataRecord>
parse_named_records(const nlohmann::json& namespace_doc, const NamedLanes& lanes,
                    const std::string& log_tag);

/// Reads and writes one backend's lane records in Moonraker's database. There
/// is no local copy: what the last read returned is all it holds, and a write
/// that fails is reported, never queued.
class FilamentSlotOverrideStore {
  public:
    /// @param load_timeout How long a blocking read waits for its database
    ///        answer before it gives up and reports nothing.
    FilamentSlotOverrideStore(
        IMoonrakerAPI* api, std::string backend_id, LaneKeyStyle key_style = LaneKeyStyle::Lane,
        std::string ns = kLaneDataNamespace,
        std::chrono::milliseconds load_timeout = std::chrono::milliseconds(5000));

    [[nodiscard]] const std::string& namespace_name() const {
        return namespace_;
    }

    /// True on an extras namespace (AFC, Happy Hare): records hold only what
    /// extras_only() keeps.
    [[nodiscard]] bool holds_extras_only() const {
        return namespace_ != kLaneDataNamespace;
    }

    /// On an extras namespace, which firmware-holdable fields the records
    /// keep. A read already out is narrowed by the fields it was sent with.
    void set_extras_fields(ExtrasFields fields) {
        std::lock_guard<std::mutex> lock(mutex_);
        extras_fields_ = fields;
    }

    /// Refuse every write until the first read has been adopted: a record
    /// nobody has seen would be replaced by one built from nothing. Set by a
    /// backend that opens the store; a store a test builds writes at once.
    void require_read_before_write() {
        std::lock_guard<std::mutex> lock(mutex_);
        read_required_ = true;
    }

    /// Key the records by lane name from here on. Call again whenever a slot's lane changes: a
    /// read already out no longer counts as current.
    void name_lanes(NamedLanes lanes);

    /// Move each numbered record the last read placed on a lane to that lane's name: written
    /// there first, deleted under its number once that landed, and finish a move cut short. Each
    /// lane is tried once in a store's life, so a database that refuses is not asked over and over.
    void migrate_numbered_records();

    /// Where the store's writes stood when a read was sent. A read whose
    /// reply arrives after a write was in flight or landed may predate it.
    struct ReadTicket {
        std::uint64_t writes_landed = 0;
        bool no_write_in_flight = true;
        std::uint64_t lanes_named = 0;
    };
    [[nodiscard]] ReadTicket read_ticket() const;
    /// True when no write was in flight when @p ticket was taken, none is in
    /// flight now, and none has landed since.
    [[nodiscard]] bool read_still_current(const ReadTicket& ticket) const;
    [[nodiscard]] bool write_in_flight() const;
    /// One database get for the whole namespace. @p cb receives the parsed
    /// records (narrowed by extras_only() on an extras namespace) and, apart
    /// from them, the firmware copies, on the
    /// requesting thread's callback; an absent namespace is an empty read. A
    /// failed read calls @p on_failure. Callbacks capture nothing of the store.
    using ReloadCallback =
        helix::SharedCallback<void(std::unordered_map<int, LaneDataRecord>, FirmwareCopies)>;
    void reload_async(ReloadCallback cb, helix::SharedCallback<void()> on_failure = nullptr);

    /// Called, on whatever thread the reply lands on, after each write or clear
    /// the database accepted: the owner re-reads so the lane shows the echo.
    void set_on_written(std::function<void()> on_written) {
        on_written_ = std::move(on_written);
    }

    /// Called with the slot, after the save's own callback, whenever a save
    /// fails or is refused: the owner repaints the lane from what is left.
    void set_on_write_failed(std::function<void(int slot_index)> on_failed) {
        on_write_failed_ = std::move(on_failed);
    }

    /// Remember what a read returned, for the writer rule. Main thread.
    void adopt_read(const std::unordered_map<int, LaneDataRecord>& records);

    using SaveCallback = helix::SharedCallback<void(bool success, std::string error)>;

    /// Write @p override as slot @p slot_index's record. Refused, with an
    /// error, when the record last read for the slot names another writer.
    void save_async(int slot_index, const FilamentSlotOverride& override, SaveCallback cb,
                    WriteCause cause = WriteCause::User);

    /// Whether the record last read for @p slot_index names another writer, so
    /// a save would be refused (Lane Status Surface S2).
    [[nodiscard]] bool written_by_another(int slot_index) const {
        return !writer_refusal(slot_index).empty();
    }

    /// Delete slot @p slot_index's record, under the same writer rule.
    void clear_async(int slot_index, SaveCallback cb, WriteCause cause = WriteCause::User);

    /// Write @p key in kHelixKeysNamespace: one plain value of HelixScreen's
    /// own (not a lane record), shared by every client on the printer. Kept out
    /// of the lane namespace, whose every value other readers (OrcaSlicer)
    /// take for a record.
    void save_key_async(const std::string& key, nlohmann::json value, SaveCallback cb);
    /// Delete @p key (see save_key_async()); a key already gone is success.
    void clear_key_async(const std::string& key, SaveCallback cb);
    /// Read @p key (see save_key_async()). @p cb receives the value, or null
    /// when the key is absent; a failed read calls @p on_failure.
    void load_key_async(const std::string& key, std::function<void(nlohmann::json)> cb,
                        helix::SharedCallback<void()> on_failure = nullptr);

    // The seated key, `<backend_id>_seated` (save_key_async()): the 0-based
    // index of the lane loaded to the toolhead (AD5X IFS). A seated index a
    // build kept in the lane namespace as `seated` moves there on load.
    void save_seated_slot_async(int slot_index, SaveCallback cb);
    void clear_seated_slot_async(SaveCallback cb);
    std::optional<int> load_seated_slot_blocking();

    const std::string& backend_id() const {
        return backend_id_;
    }

  private:
    /// One database get, waited for up to load_timeout_. nullopt when the key
    /// is absent or the read failed.
    std::optional<nlohmann::json> get_item_blocking(const std::string& ns, const std::string& key);

    /// Why a write to @p slot_index is refused, or empty when it may go.
    [[nodiscard]] std::string writer_refusal(int slot_index) const;

    /// save_async() and clear_async(): a null @p record deletes.
    void write_record(int slot_index, nlohmann::json record, WriteCause cause, SaveCallback cb);

    IMoonrakerAPI* api_;
    std::string backend_id_;
    LaneKeyStyle key_style_;
    std::string namespace_;
    std::chrono::milliseconds load_timeout_;

    std::function<void()> on_written_;
    std::function<void(int)> on_write_failed_;

    mutable std::mutex mutex_;
    bool read_required_ = false;
    bool read_adopted_ = false;
    ExtrasFields extras_fields_;
    std::shared_ptr<const NamedLanes> lanes_; ///< null: records are keyed by slot number
    std::uint64_t lanes_named_ = 0;           ///< name_lanes() calls
    std::unordered_set<int> migrated_;        ///< slots migrate_numbered_records() has tried

    /// Shared with the write callbacks, which may outlive the store.
    struct WriteClock {
        std::atomic<int> in_flight{0};
        std::atomic<std::uint64_t> landed{0};
        std::mutex mutex; ///< Guards what follows
        /// Each slot's record as last read, or as our last write left it.
        std::unordered_map<int, nlohmann::json> held;
        /// The key each held record was read under. A write goes there: under another key it would
        /// be a second record for the slot, and a clear would leave the first one standing.
        std::unordered_map<int, std::string> keys;
        std::unordered_map<int, std::vector<std::string>> numbered; ///< numbered_keys, by slot
        std::unordered_set<int> move_due;                           ///< LaneDataRecord::move_due
        std::unordered_map<int, std::uint64_t> turns;               ///< Writes begun per slot
        /// Orders the sends themselves. No callback of a write takes it; recursive for one that
        /// answers at once and starts another.
        std::recursive_mutex send_order;
    };
    std::shared_ptr<WriteClock> clock_ = std::make_shared<WriteClock>();

    /// Why no write may go yet, or empty. Takes mutex_.
    [[nodiscard]] std::string write_gate(int slot_index) const;
};

// Shared persist tail

/// Schedule @p store's save of @p record for @p slot_index. A failure is
/// logged (naming @p noun) and withdraws @p lane's pending edit, so the lane
/// falls back to what Moonraker holds.
void save_override_async(FilamentSlotOverrideStore* store, int slot_index,
                         const FilamentSlotOverride& record, const std::string& tag,
                         const char* noun, LaneId lane = kInvalidLaneId,
                         WriteCause cause = WriteCause::User);

/// Schedule @p store's deletion of @p slot_index's record. How it ends is how @p lane's pending
/// edit ends, unless a later edit has been filed since: acknowledged, or withdrawn with the
/// reason.
void clear_override_async(FilamentSlotOverrideStore* store, int slot_index, const std::string& tag,
                          const char* noun, LaneId lane);

/// Snapshot @p overrides' record for @p slot_index under @p mutex and persist
/// it through save_override_async(). A slot with no staged record saves
/// nothing.
void persist_staged_override(FilamentSlotOverrideStore* store, std::mutex& mutex,
                             std::unordered_map<int, FilamentSlotOverride>& overrides,
                             int slot_index, const std::string& tag, const char* noun,
                             LaneId lane = kInvalidLaneId);

// Shared firmware -> lane_data mirror helper
//
// AFC and Happy Hare publish lane_data themselves (their Klipper plugins write
// directly to the Moonraker DB), so OrcaSlicer's MoonrakerPrinterAgent can
// read filament state without HelixScreen's involvement.
//
// CFS, AD5X IFS, and Snapmaker firmware do NOT publish lane_data. HelixScreen
// has to mirror firmware-detected color/material into the lane_data namespace
// so OrcaSlicer's "Sync filaments from Printer" works. This helper centralizes
// that mirror so the three backends share one implementation.
//
// Why a policy enum: backends differ in whether user UI edits propagate back
// to firmware:
//
//   - IFS: apply_user_edit writes to Adventurer5M.json — firmware re-reads it
//     and reports the user's chosen color on the next status poll. The mirror
//     can safely overwrite the override with firmware values because
//     firmware-truth and user-truth converge.
//
//   - CFS: apply_user_edit writes the colour to the box, but the material
//     only when the box already reports a material code for it, and a linked
//     spool's material never reaches the box. If the mirror overwrote the
//     record with what the box reports, a poll would erase a material the box
//     cannot hold. So this backend uses FillUnsetOnly: only fill fields the
//     record does not state. clear_slot_override resets the entry, after
//     which auto-mirror takes over again.
enum class MirrorPolicy {
    /// Overwrite ovr.color_rgb / ovr.material with firmware values. Use when
    /// user edits propagate back to firmware so the two views stay in sync
    /// (AD5X IFS, Snapmaker paxx12).
    OverwriteAlways,
    /// Only fill ovr.color_rgb / ovr.material when they're currently UNSET.
    /// Use when the record can hold a value firmware cannot restate (CFS).
    FillUnsetOnly,
};

/// Mirror firmware-detected color/material into `overrides[slot_index]` and
/// save the resulting record. Caller MUST hold the backend's mutex protecting
/// `overrides`. No-op (false) for an empty slot or when the policy leaves
/// nothing to change. Pure black is a colour, not "no signal". `store` may be
/// null, leaving only the in-memory record to move. @p keeps_color_list: this
/// color is the echo of an edit, so the record's color list is that edit's and
/// stays. Returns true iff the record changed.
bool mirror_firmware_to_lane_data(FilamentSlotOverrideStore* store,
                                  std::unordered_map<int, FilamentSlotOverride>& overrides,
                                  int slot_index, uint32_t firmware_color,
                                  const std::string& firmware_material, bool slot_has_filament,
                                  MirrorPolicy policy, const std::string& log_tag,
                                  std::optional<bool> firmware_translucent = std::nullopt,
                                  bool keeps_color_list = false);

/// Discard a slot's stored record, in memory and on the printer. No-op when
/// the slot has no entry. Caller MUST hold the backend's mutex protecting
/// `overrides`. Returns true iff an entry was erased.
bool clear_persisted_override(FilamentSlotOverrideStore* store,
                              std::unordered_map<int, FilamentSlotOverride>& overrides,
                              int slot_index, const std::string& log_tag);

/// Put a metered weight on a slot's stored record, in memory and on the
/// printer. Caller MUST hold the backend's mutex protecting `overrides`.
void persist_override_weight(FilamentSlotOverrideStore* store,
                             std::unordered_map<int, FilamentSlotOverride>& overrides,
                             int slot_index, float remaining_weight_g, float total_weight_g,
                             const std::string& log_tag);

/// Amend a linked slot's stored record with what its tracker now states for the
/// spool it links. Caller MUST hold the backend's mutex protecting
/// `overrides`. Returns true when a field moved, which is also when the record
/// is saved.
bool persist_override_external_identity(FilamentSlotOverrideStore* store,
                                        std::unordered_map<int, FilamentSlotOverride>& overrides,
                                        int slot_index, const Observation& spoolman,
                                        const std::string& log_tag);

// The bypass spool's record
//
// The bypass (external) spool is a lane record like any other, told apart by
// its lane_name rather than by its index: the index is the lane one past the
// backend's own (AmsSubscriptionBackend::bypass_lane_index_locked()), which
// moves when the backend's lane count does.

/// The lane_name of the bypass spool's record.
inline constexpr const char* kBypassLaneName = "bypass";

/// Whether the raw record @p record (one value of a lane namespace) is the
/// bypass spool's, not a lane's. Every reader of a lane namespace asks this
/// before matching a record to a lane: with no filament system AmsState keeps
/// the bypass record at `lane1`, which is also the name of a real lane on
/// firmware that names its lanes from 0.
[[nodiscard]] bool is_bypass_record(const nlohmann::json& record);

/// The record HelixScreen writes for the bypass spool @p spool.
[[nodiscard]] FilamentSlotOverride external_lane_record(const SlotInfo& spool);

/// external_lane_record() run backwards: the bypass spool a record describes.
[[nodiscard]] SlotInfo external_spool_from_record(const FilamentSlotOverride& record);

/// Whether @p a and @p b describe the same bypass spool: the same link,
/// material, color, brand and name.
[[nodiscard]] bool same_bypass_spool(const FilamentSlotOverride& a, const FilamentSlotOverride& b);

/// Whether @p record already describes a machine reading of @p material and @p color. A brand
/// either side leaves out says nothing.
[[nodiscard]] bool record_states_reading(const FilamentSlotOverride& record,
                                         const std::string& material, std::optional<uint32_t> color,
                                         const std::string& brand = {});

/// The bypass spool's record in one namespace read, with the index it sits at.
[[nodiscard]] std::optional<std::pair<int, FilamentSlotOverride>>
find_bypass_record(const std::unordered_map<int, LaneDataRecord>& records);

/// File @p record as the bypass lane's Record source, or drop that source when
/// the read found none. Main thread.
void file_bypass_record(const FilamentSlotOverride* record);

// Shared per-slot firmware-observation baseline tracker

/// Classification of one firmware observation against the per-slot baseline.
enum class FingerprintEvent {
    /// Empty observation: no tag, unread reader, or the slot wasn't included in
    /// this (incremental) status update. Baseline is left untouched — otherwise
    /// a tag-less poll would overwrite a real prior value and mask a genuine
    /// change on the next good read.
    NoSignal,
    /// First real observation for this slot. Establishes the baseline; NEVER an
    /// event, even when a previously-loaded override disagrees with it.
    Baseline,
    /// Identical to the baseline — the same physical spool re-observed.
    Unchanged,
    /// Different from the baseline. Whether that is a physical spool swap or
    /// the echo of a write of ours is the caller's call: a lane with an edit
    /// of ours in flight (a Pending record) is hearing its own write.
    Changed,
};

/// Per-slot "what did firmware last report for this slot?" tracker, shared by
/// the RFID-fingerprint backends (CFS, QIDI, Snapmaker). It owns only the
/// bookkeeping — deciding what a given event *means* (clear the override, sync
/// lane_data, log) stays in each backend, so their policies can differ.
class SlotFingerprintTracker {
  public:
    /// Feed one observation. When the result is Changed and `previous` is
    /// non-null, it receives the superseded baseline value (for logging). The
    /// baseline is advanced BEFORE returning a change event so a caller whose
    /// follow-up action fails doesn't re-fire on every poll.
    FingerprintEvent observe(int slot_index, const std::string& observed,
                             std::string* previous = nullptr);

    /// Current baseline for a slot, or nullopt when none observed yet.
    [[nodiscard]] std::optional<std::string> baseline(int slot_index) const;

    /// Seed a baseline for a slot from a persisted fingerprint. No-op when the
    /// slot already has a baseline (a live observation always outranks a
    /// stored one) or the value is empty (a record without a fingerprint
    /// starts as a first-observation baseline, as it did before persistence
    /// existed).
    void seed_baseline(int slot_index, const std::string& value) {
        if (!value.empty())
            baseline_.try_emplace(slot_index, value);
    }

    /// Notified on every observation that establishes or confirms a baseline:
    /// Baseline and Unchanged. Not NoSignal (nothing was observed) and not
    /// Changed: the caller may be about to erase the record the fingerprint
    /// travels in, and a save racing that erase would resurrect it.
    /// Unchanged firing is load-bearing: a record can come into existence
    /// after the Baseline event (the auto-mirror, a user edit), and the next
    /// confirming poll is what heals the fingerprint into it.
    ///
    /// The sink runs inline in observe(), under whatever lock the caller
    /// already holds there, so it may touch the caller's override map without
    /// taking its own.
    using BaselineSink = helix::SharedCallback<void(int, const std::string&)>;
    void set_baseline_sink(BaselineSink sink) {
        baseline_sink_ = std::move(sink);
    }

    /// Drop a slot's baseline, so its next observation is a first one.
    void forget_baseline(int slot_index) {
        baseline_.erase(slot_index);
    }

    void clear();

  private:
    std::unordered_map<int, std::string> baseline_;
    BaselineSink baseline_sink_;
};

/// Give a tracker's baselines the lifetime of the records they guard: seed
/// each slot's baseline from the loaded override's persisted fingerprint, and
/// install the sink that keeps that fingerprint current as the tracker
/// observes the slot.
///
/// The sink no-ops for a slot with no override entry (a fingerprint only
/// matters while there is a user edit for a swap to clear) and when the
/// record already carries the observed value, so steady-state polls save
/// nothing.
///
/// `store` is the owner's own pointer to its lane record store, read on every
/// call rather than captured: a restart replaces the store while the tracker
/// lives on, and a sink holding the store itself would write through one
/// already freed. `store` and `overrides` must outlive the binding (the sink
/// holds references to both); a backend passes its own members, so that is
/// their lifetime. Call with the same lock discipline the backend uses around
/// observe(): the seeding is synchronous here, the sink later runs inline
/// under that lock, which is the one that guards the store pointer.
///
/// `holds_writes`, asked under the same lock, keeps the sink off a slot whose
/// record no reading may write for now.
void bind_fingerprint_persistence(SlotFingerprintTracker& tracker,
                                  std::unique_ptr<FilamentSlotOverrideStore>& store,
                                  std::unordered_map<int, FilamentSlotOverride>& overrides,
                                  helix::SharedCallback<bool(int)> holds_writes = nullptr);

} // namespace helix::ams
