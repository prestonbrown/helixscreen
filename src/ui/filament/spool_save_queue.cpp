// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_save_queue.h"

#include "ui_ams_detail.h"
#include "ui_error_reporting.h"
#include "ui_modal.h"
#include "ui_toast_manager.h"

#include "ams_backend.h"
#include "ams_lane_nouns.h"
#include "ams_one_lane_per_spool.h"
#include "ams_state.h"
#include "app_globals.h"
#include "color_recents.h"
#include "color_utils.h"
#include "core/text_io.h"
#include "display_numbering.h"
#include "external_spool_slot.h"
#include "filament_op_slot_resolver.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "lane_spool_history.h"
#include "lane_translation.h"
#include "lvgl.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "spool_assign.h"
#include "spool_assigned_notice.h"
#include "spool_place.h"
#include "spool_source_registry.h"
#include "spool_tag_controller.h"
#include "spoolman_manager.h"
#include "system/usage_actions.h"
#if HELIX_HAS_LABEL_PRINTER
#include "label_printer_settings.h"
#endif

#include <spdlog/spdlog.h>

#include <algorithm>
#include <optional>
#include <set>
#include <utility>

namespace helix::ui {

using helix::ams::PendingOutcome;

namespace {

std::optional<SlotInfo> read_place(const SpoolChange& change) {
    return spool_change::read_place(change.slot_index, change.read_target);
}

using spool_change::adds_same_spool;
using spool_change::same_filament;

std::string about_lane(const std::string& lane, const std::string& message) {
    return fmt::format(fmt::runtime(lv_tr("{}: {}")), lane, message);
}

/// How a write to a place ended.
struct Written {
    PendingOutcome outcome = PendingOutcome::Echoed;
    std::string reason;     ///< why it did not land
    std::string suggestion; ///< what helps
    AmsError left_out;      ///< a landed write's part that was not taken; success for none
};
using WrittenDone = std::function<void(const Written&)>;

/// Write @p slot through @p write and call @p done once with how it ended: refused at once, or
/// as its echo says. @p done may run on another thread.
void write_and_await(int slot, const std::function<AmsError()>& write, const WrittenDone& done) {
    const AmsBackend* backend = AmsState::instance().get_backend();
    const helix::ams::LaneId lane = slot == kExternalSpoolSlot ? helix::ams::kBypassLaneId
                                    : backend && slot >= 0     ? backend->lane_id(slot)
                                                               : helix::ams::kInvalidLaneId;
    const std::uint64_t filed_before = helix::ams::pending_filings(lane);
    // A commit refused before it files anything (no connection, records not read yet) leaves
    // only this result: nothing is pending, which reads as echoed.
    const AmsError err = write();
    if (!err.success() && !err.partially_applied) {
        done({PendingOutcome::Failed, err.user_msg, err.suggestion, {}});
        return;
    }
    // A write that fails at once has ended before this waits; filed_before lets the store
    // report it.
    helix::ams::await_pending(lane, filed_before,
                              [done, err](PendingOutcome outcome, const std::string& reason) {
                                  done({outcome, reason.empty() ? err.user_msg : reason, {}, err});
                              });
}

std::string without_period(std::string text) {
    if (!text.empty() && text.back() == '.') {
        text.pop_back();
    }
    return text;
}

/// @p text and @p next as two sentences, when there are two.
std::string sentences(const std::string& text, const std::string& next) {
    return next.empty() ? text : without_period(text) + ". " + next;
}

/// The spool ids a tracker lists grow with each spool added.
int newest_id(const std::vector<SpoolInfo>& spools) {
    int newest = 0;
    for (const SpoolInfo& spool : spools) {
        newest = std::max(newest, spool.id);
    }
    return newest;
}

/// Whether @p spool reads as the record @p draft asks for.
bool made_from(const SpoolInfo& spool, const SpoolInfo& draft) {
    // Both spellings drop an opaque alpha, so a translucent color stays its own.
    const auto hex = [](const std::string& color) {
        return helix::spoolman::normalize_color_hex(color);
    };
    return helix::text_io::equals_ignore_case(spool.material, draft.material) &&
           helix::text_io::equals_ignore_case(spool.vendor, draft.vendor) &&
           hex(spool.color_hex) == hex(draft.color_hex) &&
           helix::spoolman::normalize_color_list(spool.multi_color_hexes) ==
               helix::spoolman::normalize_color_list(draft.multi_color_hexes) &&
           (draft.multi_color_hexes.empty() ||
            spool.multi_color_direction == draft.multi_color_direction);
}

/// Whether @p spool holds what the try to add @p sent, with the More fields @p details, sent.
bool holds_what_was_sent(const SpoolInfo& spool, const SlotInfo& sent,
                         const nlohmann::json& details, bool spoolman) {
    const auto differs = [](double a, double b) {
        return std::abs(a - b) > SpoolmanSlotSaver::kWeightThreshold;
    };
    // Spoolman is sent a 1 kg spool when the form states no size.
    const double size = sent.total_weight_g > 0.0f ? sent.total_weight_g
                        : spoolman                 ? spool_assign::kDefaultSpoolGrams
                                                   : 0.0;
    if ((size > 0.0 && differs(spool.initial_weight_g, size)) ||
        (sent.remaining_weight_g > 0.0f &&
         differs(spool.remaining_weight_g, sent.remaining_weight_g))) {
        return false;
    }
    if (const auto lot = json_util::safe_string(details, "lot_nr", "");
        !lot.empty() && spool.lot_nr != lot) {
        return false;
    }
    const float empty = json_util::safe_float(details, "spool_weight", 0.0f);
    return empty <= 0.0f || !differs(spool.spool_weight_g, empty);
}

/// The spool of @p spools an earlier try of @p change added, unless a lane holds it by now.
std::optional<SpoolInfo> added_already(const SpoolChange& change,
                                       const std::vector<SpoolInfo>& spools) {
    if (!change.already_added.any()) {
        return std::nullopt;
    }
    for (const SpoolInfo& spool : spools) {
        if (spool.link() == change.already_added &&
            spool_change::lane_holding_spool(spool.link(), change.slot_index) < 0) {
            return spool;
        }
    }
    return std::nullopt;
}

/// Whether a lane that held @p was and gave its spool up still reads that way: nothing is
/// linked there, and any filament it describes is what the spool left behind. A color alone
/// names no filament: firmware reads an emptied lane as black.
bool still_let_go(const SlotInfo& now, const SlotInfo& was) {
    if (has_tracked_spool(now)) {
        return false;
    }
    SlotInfo left = now; // filament pulled with its spool is no other spool
    left.status = was.status;
    const bool own_color =
        !helix::ams::is_declarable_color(now.color_rgb) || now.color_rgb == was.color_rgb;
    const bool unnamed = now.brand.empty() && now.spool_name.empty();
    return (now.material.empty() && (unnamed || own_color)) || same_filament(left, was);
}

/// Give the place @p from, which a move emptied, the spool in @p held again. False, with nothing
/// written, when the lane holds something else by now.
bool put_spool_back(int from, const SlotInfo& held, const WrittenDone& done) {
    if (!AmsState::instance().get_backend()) {
        return false;
    }
    const SlotInfo now = spool_change::read_place(from, {}).value_or(SlotInfo{});
    if (!still_let_go(now, held)) {
        return false;
    }
    write_and_await(
        from,
        [from, &now, restored = held]() mutable {
            if (from == kExternalSpoolSlot) {
                AmsState::instance().commit_external_spool_edit(restored);
                return AmsErrorHelper::success();
            }
            // The spool goes back; the tool the lane serves stays as it is now.
            restored.mapped_tool = now.mapped_tool;
            return AmsState::instance().commit_slot_edit(from, now, restored);
        },
        done);
    return true;
}

/// Clear @p slot and call @p done once the printer confirms or refuses it.
void clear_and_await(int slot, const helix::LifetimeToken& owner, const WrittenDone& done) {
    if (slot == kExternalSpoolSlot) {
        AmsState::instance().clear_external_spool(
            [owner, done](PendingOutcome outcome, const std::string& reason) {
                owner.defer("SpoolSaveQueue::external_cleared", [done, outcome, reason] {
                    if (outcome == PendingOutcome::Echoed) {
                        NOTIFY_INFO(lv_tr("External spool cleared"));
                    }
                    done({outcome, reason, {}, {}});
                });
            });
        return;
    }
    auto clear = std::make_shared<SlotClear>();
    write_and_await(
        slot, [slot, &clear] { return start_slot_clear(slot, *clear); },
        [owner, clear, done](const Written& written) {
            owner.defer("SpoolSaveQueue::cleared", [clear, done, written] {
                if (written.outcome == PendingOutcome::Echoed) {
                    finish_slot_clear(*clear);
                }
                done(written);
            });
        });
}

/// The printer @p change was confirmed on is the one connected now.
bool same_printer(const SpoolChange& change) {
    return change.backend_generation == AmsState::instance().backend_generation();
}

/// Commit @p info to the change's place and return what the filament system said of it.
AmsError commit_change(const SpoolChange& change, const SlotInfo& info) {
    auto& ams = AmsState::instance();
    // Only a result this write leaves is its own: one an earlier caller left on the slot and
    // never took says nothing about it.
    (void)ams.take_slot_edit_result(change.slot_index);
    if (change.commit && !change.commit(info)) {
        return AmsError(AmsResult::INVALID_SLOT, "the place is gone",
                        lv_tr("that place is no longer there"));
    }
    return ams.take_slot_edit_result(change.slot_index).value_or(AmsErrorHelper::success());
}

/// Put the spool a Clear took out of its lane away in its tracker.
void archive_spool(const SpoolChange& change) {
    const auto failed = [](const std::string& message) {
        spdlog::error("[SpoolSaveQueue] Archiving the cleared spool failed: {}", message);
        queue_update("SpoolSaveQueue::archive_failed", [] {
            ToastManager::instance().show(ToastSeverity::WARNING,
                                          lv_tr("Couldn't archive the spool"), 3000);
        });
    };
    if (const int id = change.archive.spoolman_id; id > 0 && change.api) {
        spdlog::info("[SpoolSaveQueue] Archiving Spoolman spool {}", id);
        nlohmann::json patch;
        patch["archived"] = true;
        change.api->spoolman().update_spoolman_spool(
            id, patch, [] {}, [failed](const MoonrakerError& err) { failed(err.message); });
        return;
    }
#if !defined(HELIX_PLATFORM_ESP32) // the K-Touch image has no spool registry
    if (const int id = change.archive.local_spool_id; id > 0) {
        if (const std::shared_ptr<helix::ISpoolSource> source = helix::registry_spool_source()) {
            spdlog::info("[SpoolSaveQueue] Archiving registry spool {}", id);
            source->archive(id, [] {}, failed);
        }
    }
#endif
}

/// The user's answer to "Spoolman already has a spool like this one".
enum class ExistingSpoolChoice {
    Use,      ///< Take that spool into the lane
    NewSpool, ///< Add a new spool anyway
    Cancel,   ///< Stop the save; nothing is written
};

/// The Spoolman spool ids a lane or the external holder carries.
std::set<int> held_spool_ids() {
    std::set<int> held;
    const auto note = [&held](const SlotInfo& slot) {
        if (const LinkedSpool link = spool_link_of(slot); link.spoolman_id > 0) {
            held.insert(link.spoolman_id);
        }
    };
    if (const AmsBackend* backend = AmsState::instance().get_backend()) {
        const AmsSystemInfo info = backend->get_system_info();
        for (int i = 0; i < info.total_slots; ++i) {
            if (const SlotInfo* lane = info.get_slot_global(i)) {
                note(*lane);
            }
        }
    }
    if (const std::optional<SlotInfo> external = AmsState::instance().get_external_spool_info()) {
        note(*external);
    }
    return held;
}

/// "full", or what is left of @p spool.
std::string left_text(const SpoolInfo& spool) {
    if (spool.initial_weight_g > 0 && spool.remaining_weight_g >= spool.initial_weight_g - 0.5) {
        return lv_tr("full");
    }
    return spool.remaining_known()
               ? fmt::format(fmt::runtime(lv_tr("{:.0f} g left")), spool.remaining_weight_g)
               : std::string(lv_tr("unknown weight"));
}

/// Ask whether the new spool for @p slot_index should be @p spool, one Spoolman already has.
/// @p answer gets the reply exactly once.
void offer_existing_spool(const SpoolInfo& spool, int slot_index, const helix::LifetimeToken& owner,
                          std::function<void(ExistingSpoolChoice)> answer) {
    auto reply = std::make_shared<std::function<void(ExistingSpoolChoice)>>(std::move(answer));
    auto send = [reply](ExistingSpoolChoice choice) {
        if (auto once = std::exchange(*reply, nullptr)) {
            once(choice);
        }
    };
    ConfirmOptions opts;
    opts.cancel_text = lv_tr("New spool");
    opts.on_cancel = [send] { send(ExistingSpoolChoice::NewSpool); };
    opts.on_dismiss = [send] { send(ExistingSpoolChoice::Cancel); };
    opts.owner_token = owner;
    // Named by place: the editor may have closed, and the dialog then stands over
    // whatever screen is up.
    const std::string message = fmt::format(
        fmt::runtime(lv_tr("Spoolman already has #{} {} ({}). Use it for {}?")), spool.id,
        spool.display_name(), left_text(spool), helix::ui::active_place_label(slot_index));
    const std::string use =
        fmt::format(fmt::runtime(lv_tr("Use {}")), fmt::format("#{}", spool.id));
    if (!modal_confirm(
            lv_tr("Use an existing spool?"), message.c_str(), ModalSeverity::Info, use.c_str(),
            [send] { send(ExistingSpoolChoice::Use); }, opts)) {
        spdlog::warn("[SpoolSaveQueue] The existing-spool offer did not show; adding a new one");
        send(ExistingSpoolChoice::NewSpool);
    }
}

} // namespace

/// Why a write did not take, for a sentence; the printer's own words when it gave any.
static std::string why_not(PendingOutcome outcome, const std::string& reason) {
    std::string why = without_period(reason);
    if (!why.empty()) {
        return why;
    }
    return outcome == PendingOutcome::TimedOut ? lv_tr("the printer did not confirm it")
                                               : lv_tr("the printer refused it");
}

std::string not_saved_message(PendingOutcome outcome, const std::string& reason,
                              const std::string& suggestion, SavedPart saved) {
    const bool unanswered = outcome == PendingOutcome::TimedOut;
    const std::string why = why_not(outcome, reason);
    const char* head =
        saved == SavedPart::Spool ? lv_tr("The spool was added, but the lane didn't take it: {}.")
        : saved == SavedPart::Record ? lv_tr("The spool's record was saved, but not the lane: {}.")
                                     : lv_tr("Not saved: {}.");
    return sentences(fmt::format(fmt::runtime(head), why),
                     suggestion.empty() && unanswered ? lv_tr("Try again.") : suggestion);
}

struct SpoolSaveQueue::Run {
    SpoolChange change;
    SpoolSaveReport report;
    /// The record the spool was repointed at, filed on the lane with the lane write.
    std::optional<SpoolInfo> repointed;
    bool spoolman_written = false;
    bool settled = false;
    SlotInfo before; ///< the place just before it was written
    /// The lane a spool being taken comes from, and what it held; -1 for none.
    int from = -1;
    SlotInfo from_held;
    std::string from_name;
    bool from_cleared = false; ///< emptied before the spool's new lane has it
    int newest_before = 0;     ///< the newest spool in the tracker before this one is added

    /// Part of the change is already in a tracker.
    [[nodiscard]] bool record_written() const {
        return report.details_saved || report.record_edited || report.created.any();
    }
    [[nodiscard]] std::string still_on_old_lane() const {
        return fmt::format(fmt::runtime(lv_tr("Saved, but {} could not be cleared and still "
                                              "shows this spool.")),
                           from_name);
    }
    /// Why the lane did not take the change, after what of it was saved.
    [[nodiscard]] std::string refused(const Written& written) const {
        return not_saved_message(written.outcome, written.reason, written.suggestion,
                                 report.created.any() ? SavedPart::Spool
                                 : record_written()   ? SavedPart::Record
                                                      : SavedPart::None);
    }
};

SpoolSaveQueue& SpoolSaveQueue::instance() {
    static SpoolSaveQueue queue;
    return queue;
}

bool SpoolSaveQueue::busy(int slot_index) const {
    const auto it = lanes_.find(slot_index);
    return it != lanes_.end() &&
           (it->second.run || it->second.gives_spool || !it->second.waiting.empty());
}

void SpoolSaveQueue::submit(SpoolChange change) {
    const int slot = change.slot_index;
    lanes_[slot].waiting.push_back(std::move(change));
    start_next(slot);
}

template <typename F> auto SpoolSaveQueue::reply(const char* tag, F fn) {
    return [token = lifetime_.token(), tag, fn](const auto&... args) {
        token.defer(tag, [fn, args...]() { fn(args...); });
    };
}

void SpoolSaveQueue::start_next(int slot_index) {
    Lane& lane = lanes_[slot_index];
    if (lane.run || lane.gives_spool || lane.waiting.empty()) {
        return;
    }
    auto run = std::make_shared<Run>();
    run->change = std::move(lane.waiting.front());
    lane.waiting.pop_front();
    lane.run = run;

    SpoolChange& change = run->change;
    if (!link_still_as_seen(run)) {
        return;
    }
    if (change.op == SpoolOp::Clear) {
        clear_lane(run);
        return;
    }
    if (spool_change::identity_locked(change, get_printer_state().is_spoolman_available())) {
        fail(run, lv_tr("Spoolman is offline, so brand and material can't be saved."));
        return;
    }
    // An answered identity question writes the record first: the More fields then belong to
    // the spool it settled on.
    if (change.op == SpoolOp::Edit && !change.details_patch.empty() && !change.update_record) {
        patch_details(run);
        return;
    }
    write_record(run);
}

std::string SpoolSaveQueue::other_spool_refusal(const std::shared_ptr<Run>& run) {
    const SpoolChange& change = run->change;
    const std::optional<SlotInfo> now = read_place(change);
    const bool here = same_printer(change);
    if (here && (!now || spool_change::still_holds(change, *now))) {
        return {};
    }
    spdlog::warn("[SpoolSaveQueue] Slot {} no longer holds the spool this change was made for",
                 change.slot_index);
    run->report.other_spool = here;
    if (!here) {
        return lv_tr("Not saved: the printer changed.");
    }
    return run->record_written()
               ? lv_tr("The spool's record was saved, but a different spool is here now.")
               : lv_tr("Not saved: a different spool is here now.");
}

bool SpoolSaveQueue::link_still_as_seen(const std::shared_ptr<Run>& run) {
    const std::string refusal = other_spool_refusal(run);
    if (!refusal.empty()) {
        fail(run, refusal);
    }
    return refusal.empty();
}

void SpoolSaveQueue::patch_details(const std::shared_ptr<Run>& run) {
    const int spool_id = run->change.wanted.spoolman_id;
    run->change.api->spoolman().update_spoolman_spool(
        spool_id, run->change.details_patch,
        reply("SpoolSaveQueue::details_saved",
              [this, run]() {
                  run->report.details_saved = true;
                  if (link_still_as_seen(run)) {
                      write_record(run);
                  }
              }),
        reply("SpoolSaveQueue::details_failed", [this, run, spool_id](const MoonrakerError& err) {
            spdlog::error("[SpoolSaveQueue] Saving the details of spool {} failed: {}", spool_id,
                          err.message);
            fail(run, lv_tr("Failed to save spool"));
        }));
}

void SpoolSaveQueue::write_record(const std::shared_ptr<Run>& run) {
    SpoolChange& change = run->change;
    const bool spoolman = change.api && get_printer_state().is_spoolman_available();
    switch (change.op) {
    case SpoolOp::CreateSpoolman:
        if (change.api) {
            add_to_spoolman(run);
        } else {
            fail(run, lv_tr("Couldn't save to Spoolman. Nothing changed on this printer."));
        }
        return;
#if !defined(HELIX_PLATFORM_ESP32) // the K-Touch image has no spool registry
    case SpoolOp::CreateRegistry:
        create_registry_record(run);
        return;
#endif
    case SpoolOp::Edit:
        break;
    default:
        write_lane(run);
        return;
    }
#if !defined(HELIX_PLATFORM_ESP32)
    if (change.update_record && spool_link_of(change.wanted).local_spool_id > 0) {
        edit_registry_record(run);
        return;
    }
#endif
    // Another filament's identity reaches the record only on the user's answer.
    const spool_change::RecordEdit edit = spool_change::record_edit(change);
    if (spoolman && change.wanted.spoolman_id > 0 &&
        !spool_change::must_ask_identity(change, spoolman) &&
        SpoolmanSlotSaver::detect_changes(edit.from, edit.to).any()) {
        save_to_spoolman(run, SpoolmanSlotSaver::LinkIntent::UpdateLinked);
        return;
    }
    write_lane(run);
}

std::optional<SpoolInfo> SpoolSaveQueue::lost_spool(const std::shared_ptr<Run>& run,
                                                    const std::vector<SpoolInfo>& spools) {
    run->newest_before = newest_id(spools);
    const SpoolChange& change = run->change;
    const std::optional<LostAdd>& lost = lanes_[change.slot_index].lost_add;
    if (!lost || !adds_same_spool(lost->wanted, change.wanted)) {
        return std::nullopt; // nothing was lost, or another spool is being added now
    }
    const SpoolInfo draft = spool_assign::spool_drafted_from_lane(lost->wanted);
    for (const SpoolInfo& spool : spools) {
        const bool same = lost->filament_id > 0 ? spool.filament_id == lost->filament_id
                                                : made_from(spool, draft);
        if (spool.id > lost->newest_before && same &&
            holds_what_was_sent(spool, lost->wanted, lost->details, lost->filament_id > 0) &&
            spool_change::lane_holding_spool(spool.link(), change.slot_index) < 0) {
            spdlog::info("[SpoolSaveQueue] Spool {} was made by the try that got no answer",
                         spool.id);
            return spool;
        }
    }
    return std::nullopt;
}

void SpoolSaveQueue::note_lost_add(const Run& run, int filament_id) {
    lanes_[run.change.slot_index].lost_add =
        LostAdd{run.change.wanted, run.change.details_patch, filament_id, run.newest_before};
}

void SpoolSaveQueue::add_to_spoolman(const std::shared_ptr<Run>& run) {
    run->change.api->spoolman().get_spoolman_spools(
        reply("SpoolSaveQueue::spools_before_add",
              [this, run](const std::vector<SpoolInfo>& spools) {
                  std::optional<SpoolInfo> made = added_already(run->change, spools);
                  if (!made) {
                      made = lost_spool(run, spools);
                  }
                  if (!made) {
                      offer_existing_or_create(run, spools);
                      return;
                  }
                  SaveResult found;
                  found.success = true;
                  found.created_new_spool = true;
                  found.new_spool_id = made->id;
                  found.new_filament_id = made->filament_id;
                  found.new_vendor_id = made->vendor_id;
                  // Made by an earlier try, it has that try's weight left, size and More
                  // fields: what this try says otherwise is written to it.
                  const float left = run->change.wanted.remaining_weight_g;
                  const float size = run->change.wanted.total_weight_g;
                  nlohmann::json patch = run->change.details_patch.is_object()
                                             ? run->change.details_patch
                                             : nlohmann::json::object();
                  if (left >= 0.0f && std::abs(made->remaining_weight_g - left) > 0.1) {
                      patch["remaining_weight"] = left;
                  }
                  if (size > 0.0f && std::abs(made->initial_weight_g - size) > 0.1) {
                      patch["initial_weight"] = size;
                      if (left >= 0.0f) {
                          patch["remaining_weight"] = left;
                      }
                  }
                  if (patch.empty()) {
                      spoolman_answered(run, found);
                      return;
                  }
                  run->change.api->spoolman().update_spoolman_spool(
                      made->id, patch,
                      reply("SpoolSaveQueue::found_spool_weighed",
                            [this, run, found]() { spoolman_answered(run, found); }),
                      reply("SpoolSaveQueue::found_spool_not_weighed",
                            [this, run](const MoonrakerError& err) {
                                spdlog::error(
                                    "[SpoolSaveQueue] Weighing the spool found failed: {}",
                                    err.message);
                                fail(run, lv_tr("Couldn't save to Spoolman. Nothing changed on "
                                                "this printer."));
                            }));
              }),
        reply("SpoolSaveQueue::no_spools_before_add", [this, run](const MoonrakerError& err) {
            spdlog::error("[SpoolSaveQueue] Spoolman did not list its spools: {}", err.message);
            fail(run, lv_tr("Couldn't save to Spoolman. Nothing changed on this printer."));
        }));
}

void SpoolSaveQueue::offer_existing_or_create(const std::shared_ptr<Run>& run,
                                              const std::vector<SpoolInfo>& spools) {
    const SpoolChange& change = run->change;
    const spool_change::RecordEdit edit = spool_change::record_edit(change);
    // With no place to put it in, a new spool is one more spool, not one Spoolman has.
    const SpoolInfo* match =
        change.commit
            ? SpoolmanSlotSaver::find_unheld_spool(
                  spools, held_spool_ids(), edit.to.brand,
                  SpoolmanSlotSaver::new_filament_for(edit.from, edit.to, change.record_name),
                  change.chosen_filament_id)
            : nullptr;
    if (!match) {
        save_to_spoolman(run, SpoolmanSlotSaver::LinkIntent::CreateAndRebind);
        return;
    }
    spdlog::info("[SpoolSaveQueue] Offering spool {} before adding a new one", match->id);
    offer_existing_spool(
        *match, change.slot_index, lifetime_.token(),
        [this, run, spool = *match](ExistingSpoolChoice choice) {
            switch (choice) {
            case ExistingSpoolChoice::Use:
                // The dialog can stay up while another lane takes the spool.
                if (held_spool_ids().count(spool.id) > 0) {
                    fail(run, fmt::format(fmt::runtime(lv_tr("Not saved: {}.")),
                                          lv_tr("that spool is on another lane now")));
                    return;
                }
                use_existing_spool(run, spool);
                return;
            case ExistingSpoolChoice::NewSpool:
                save_to_spoolman(run, SpoolmanSlotSaver::LinkIntent::CreateAndRebind);
                return;
            case ExistingSpoolChoice::Cancel:
                break;
            }
            spdlog::info("[SpoolSaveQueue] Save declined at the existing-spool offer");
            SaveResult declined;
            declined.cancelled = true;
            spoolman_answered(run, declined);
        });
}

void SpoolSaveQueue::use_existing_spool(const std::shared_ptr<Run>& run, const SpoolInfo& spool) {
    SpoolChange& change = run->change;
    // The spool goes in as one picked from the list does: its record states the identity.
    change.op = SpoolOp::Take;
    change.listed = spool;
    apply_spool_to_slot(change.wanted, spool);
    write_lane(run);
}

void SpoolSaveQueue::save_to_spoolman(const std::shared_ptr<Run>& run,
                                      SpoolmanSlotSaver::LinkIntent intent) {
    const SpoolChange& change = run->change;
    auto saver = std::make_shared<SpoolmanSlotSaver>(
        change.api, get_printer_state().get_discovery().filament_diameter_mm());
    saver->set_chosen_filament_id(change.chosen_filament_id);
    saver->set_record(change.record_name, change.record_density);
    if (change.op == SpoolOp::CreateSpoolman && !change.details_patch.empty()) {
        saver->set_new_spool_fields(change.details_patch);
    }
    const spool_change::RecordEdit edit = spool_change::record_edit(change);
    saver->save(
        edit.from, edit.to, intent,
        reply("SpoolSaveQueue::spoolman_answered",
              [this, run, saver](const SaveResult& result) { spoolman_answered(run, result); }));
}

void SpoolSaveQueue::spoolman_answered(const std::shared_ptr<Run>& run, const SaveResult& result) {
    if (result.missing.any()) {
        spdlog::info("[SpoolSaveQueue] Spoolman save stopped: the filament is missing a field it "
                     "is identified by");
        fail(run, spool_change::missing_filament_message(result.missing));
        return;
    }
    if (!result.success) {
        if (run->change.op == SpoolOp::CreateSpoolman && result.new_filament_id > 0) {
            note_lost_add(*run, result.new_filament_id);
        }
        run->report.declined = result.cancelled;
        if (!result.cancelled) {
            spdlog::error("[SpoolSaveQueue] Spoolman save failed; nothing written");
        }
        std::string why =
            run->report.details_saved
                ? lv_tr("Spoolman saved the price, location, lot and notes, but not the "
                        "rest. Nothing else changed on this printer.")
                : lv_tr("Couldn't save to Spoolman. Nothing changed on this printer.");
        // What a new spool needs is made before it, and stays when the spool is not.
        if (result.made_filament) {
            why = sentences(why, lv_tr("Spoolman kept the new filament; a retry reuses it."));
        } else if (result.made_vendor) {
            why = sentences(why, lv_tr("Spoolman kept the new brand; a retry reuses it."));
        }
        fail(run, why);
        return;
    }
    SpoolChange& change = run->change;
    SlotInfo spool_now = spool_change::record_edit(change).to;
    const bool contradicts = change.contradicting_record.has_value();
    const SlotInfo confirmed = change.wanted;
    SpoolmanSlotSaver::apply_save_result_identity(change.wanted, result);
    SpoolmanSlotSaver::apply_save_result_identity(spool_now, result);
    if (contradicts) {
        // What Spoolman now holds never rewrites a lane it disagrees with.
        change.wanted.material = confirmed.material;
        change.wanted.brand = confirmed.brand;
        change.wanted.color_rgb = confirmed.color_rgb;
    }
    if (result.created_new_spool) {
        run->report.created = LinkedSpool::spoolman(change.wanted.spoolman_id);
    } else {
        run->report.record_edited = true;
    }
    run->spoolman_written = true;
    if (result.repointed_filament) {
        SpoolInfo repointed;
        repointed.id = change.wanted.spoolman_id;
        repointed.filament_id = result.new_filament_id;
        repointed.vendor_id = result.new_vendor_id;
        repointed.vendor = spool_now.brand;
        repointed.material = spool_now.material;
        repointed.filament_name = spool_now.spool_name;
        repointed.color_hex =
            "#" + helix::spoolman::color_hex_for(spool_now.color_rgb, spool_now.translucent);
        run->repointed = repointed;
    }
    if (change.update_record && !change.details_patch.empty()) {
        patch_details_after_record(run);
        return;
    }
    write_lane(run);
}

void SpoolSaveQueue::patch_details_after_record(const std::shared_ptr<Run>& run) {
    // Best effort: the identity save already landed, so a failure says what did not save and
    // the lane is written anyway.
    run->change.api->spoolman().update_spoolman_spool(
        run->change.wanted.spoolman_id, run->change.details_patch,
        reply("SpoolSaveQueue::chained_details_saved",
              [this, run]() {
                  run->report.details_saved = true;
                  write_lane(run);
              }),
        reply("SpoolSaveQueue::chained_details_failed", [this, run](const MoonrakerError& err) {
            spdlog::error("[SpoolSaveQueue] Saving the spool's details failed: {}", err.message);
            run->report.message = lv_tr("Saved to Spoolman, but the spool's price, location, lot "
                                        "and notes didn't save.");
            write_lane(run);
        }));
}

#if !defined(HELIX_PLATFORM_ESP32)
void SpoolSaveQueue::edit_registry_record(const std::shared_ptr<Run>& run) {
    const int id = spool_link_of(run->change.wanted).local_spool_id;
    const std::shared_ptr<helix::ISpoolSource> source = helix::registry_spool_source();
    const std::optional<SpoolInfo> held = helix::held_registry_spool(id);
    if (!held || !source) {
        fail(run, lv_tr("That spool is no longer in the registry."));
        return;
    }
    source->edit(
        *held, spool_assign::spool_edited_by_lane(*held, run->change.wanted),
        reply("SpoolSaveQueue::registry_edited",
              [this, run]() {
                  run->report.record_edited = true;
                  // The record states the new identity and the lane shows it from the
                  // record. Describing the lane again here would unlink it from a spool
                  // the edit just made match.
                  SpoolChange& change = run->change;
                  change.wanted.material = change.base.material;
                  change.wanted.brand = change.base.brand;
                  change.wanted.spool_name = change.base.spool_name;
                  write_lane(run);
              }),
        reply("SpoolSaveQueue::registry_edit_failed", [this, run](const std::string& message) {
            spdlog::warn("[SpoolSaveQueue] The registry did not save the spool: {}", message);
            fail(run, lv_tr("Couldn't save the spool. Nothing changed on this printer."));
        }));
}

void SpoolSaveQueue::create_registry_record(const std::shared_ptr<Run>& run) {
    const std::shared_ptr<helix::ISpoolSource> source =
        helix::spool_tags::spool_source_kind() == helix::SpoolSourceKind::Registry
            ? helix::current_spool_source()
            : nullptr;
    if (!source || !source->caps().create) {
        fail(run, lv_tr("Couldn't add the spool."));
        return;
    }
    const auto failed = [this, run](const std::string& message) {
        spdlog::warn("[SpoolSaveQueue] The registry did not add the spool: {}", message);
        fail(run, lv_tr("Couldn't add the spool. Nothing changed on this "
                        "printer."));
    };
    source->list(
        reply("SpoolSaveQueue::registry_before_add",
              [this, run, source, failed](const helix::SpoolListing& listing) {
                  if (auto added = added_already(run->change, listing.spools)) {
                      SpoolInfo edited =
                          spool_assign::spool_edited_by_lane(*added, run->change.wanted);
                      const SpoolInfo draft =
                          spool_assign::spool_drafted_from_lane(run->change.wanted);
                      edited.initial_weight_g = draft.initial_weight_g;
                      edited.remaining_weight_g = draft.remaining_weight_g;
                      source->edit(*added, edited,
                                   reply("SpoolSaveQueue::added_spool_edited",
                                         [this, run, edited]() { registry_created(run, edited); }),
                                   reply("SpoolSaveQueue::added_spool_not_edited", failed));
                      return;
                  }
                  if (auto made = lost_spool(run, listing.spools)) {
                      // Made by the earlier try, it has that try's weight.
                      if (run->change.wanted.remaining_weight_g >= 0.0f) {
                          made->remaining_weight_g = run->change.wanted.remaining_weight_g;
                      }
                      registry_created(run, *made);
                      return;
                  }
                  source->create(
                      spool_assign::spool_drafted_from_lane(run->change.wanted),
                      reply("SpoolSaveQueue::registry_created",
                            [this, run](const SpoolInfo& made) { registry_created(run, made); }),
                      reply("SpoolSaveQueue::registry_create_failed",
                            [this, run, failed](const std::string& message) {
                                note_lost_add(*run, 0);
                                failed(message);
                            }));
              }),
        reply("SpoolSaveQueue::registry_not_listed", failed));
}

void SpoolSaveQueue::registry_created(const std::shared_ptr<Run>& run, const SpoolInfo& made) {
    // The spool as the registry holds it is linked whole, as a pick is.
    apply_spool_to_slot(run->change.wanted, made);
    run->report.created = spool_link_of(run->change.wanted);
    write_lane(run);
}
#endif

void SpoolSaveQueue::clear_lane(const std::shared_ptr<Run>& run) {
    clear_and_await(run->change.slot_index, lifetime_.token(), [this, run](const Written& cleared) {
        if (cleared.outcome != PendingOutcome::Echoed) {
            fail(run, run->refused(cleared));
            return;
        }
        run->report.saved = true;
        archive_spool(run->change);
        settle(run);
    });
}

void SpoolSaveQueue::write_lane(const std::shared_ptr<Run>& run) {
    if (!link_still_as_seen(run)) {
        return;
    }
    // A target holds no lane's spool, so it takes nothing away from one.
    if (run->change.op == SpoolOp::Take && run->change.slot_index >= kExternalSpoolSlot &&
        !start_move(run)) {
        return;
    }
    put_in_lane(run);
}

void SpoolSaveQueue::put_in_lane(const std::shared_ptr<Run>& run) {
    SpoolChange& change = run->change;
    const int slot = change.slot_index;
    run->before = read_place(change).value_or(change.seen);
    SlotInfo write = spool_change::lane_write(change, run->before);
    // A lane that cannot store several colors is sent the first. A linked spool's record holds
    // them all, and the external spool's record is whole wherever it lives.
    if (const AmsBackend* backend = AmsState::instance().get_backend();
        slot >= 0 && backend && !backend->stores_multi_color() && !spool_link_of(write).any()) {
        write.multi_color_hexes.clear();
        write.color_mode.clear();
    }
#if !defined(HELIX_PLATFORM_ESP32) // spoolman_manager.cpp is scoped out of the K-Touch image
    if (AmsBackend* backend = AmsState::instance().get_backend();
        run->repointed && backend && slot >= 0) {
        // Filed before the write: the commit keeps a linked spool's own identity, and the
        // record it would otherwise read is the one from before the repoint.
        SpoolmanManager::apply_fetched_spool(*backend, slot, *run->repointed);
    }
#endif
    helix::usage::count(helix::usage::Action::SlotEditSaved);
    run->report.wanted = write;
    write_and_await(
        slot, [&change, &write] { return commit_change(change, write); },
        reply("SpoolSaveQueue::lane_settled", [this, run](const Written& written) {
            if (written.outcome == PendingOutcome::Echoed) {
                // A lane keeping what its spool states is no loss once the spool's own record
                // has the change.
                const AmsError& left = written.left_out;
                if (!left.success() &&
                    !(run->record_written() && left.result == AmsResult::WRONG_STATE)) {
                    run->report.message =
                        sentences(fmt::format(fmt::runtime(lv_tr("Not all of it was saved: {}")),
                                              left.user_msg),
                                  left.suggestion);
                }
                finish_move(run);
            } else {
                // Until it is repainted the lane shows the edit that did not land.
                if (AmsBackend* backend = AmsState::instance().get_backend();
                    backend && run->change.slot_index >= 0 && same_printer(run->change)) {
                    backend->repaint_slot_from_lane(run->change.slot_index);
                }
                undo_move(run, run->refused(written));
            }
        }));
    if (run->spoolman_written) {
        SpoolmanManager::refresh_spool(change.wanted.spoolman_id);
    }
}

bool SpoolSaveQueue::start_move(const std::shared_ptr<Run>& run) {
    const SpoolChange& change = run->change;
    const AmsBackend* backend = AmsState::instance().get_backend();
    const LinkedSpool link = spool_link_of(change.wanted);
    const int from = spool_holder(link, change.slot_index);
    if (from == -1 || !backend) {
        return true;
    }
    if (busy(from)) {
        // Two spools trading lanes would each wait for the other.
        fail(run, fmt::format(fmt::runtime(lv_tr("Not saved: {} is still saving. Try again.")),
                              active_place_label(from)));
        return false;
    }
    std::string refusal = clear_slot_refusal(from);
    if (from == kExternalSpoolSlot && holder_feeds_print(from)) {
        refusal = not_saved_message(
            PendingOutcome::Failed,
            fmt::format(fmt::runtime(lv_tr("in {}, feeding the print")), active_place_label(from)));
    }
    if (!refusal.empty()) {
        fail(run, refusal);
        return false;
    }
    // Firmware that refuses a spool another lane holds needs that lane empty first, so a link
    // that cannot work is found out before it is emptied.
    const auto* one_lane = from >= 0 && change.slot_index >= 0 && link.spoolman_id > 0
                               ? backend->as<helix::IOneLanePerSpool>()
                               : nullptr;
    if (const std::string unlinkable = one_lane ? one_lane->link_spool_refusal() : "";
        !unlinkable.empty()) {
        fail(run, not_saved_message(PendingOutcome::Failed, unlinkable));
        return false;
    }
    run->from = from;
    run->from_held = spool_change::read_place(from, {}).value_or(SlotInfo{});
    run->from_name = active_place_label(from);
    if (run->from_held.remaining_weight_g >= 0.0f) {
        // What is left on the spool is what its lane says now, not what the list said.
        run->change.wanted.remaining_weight_g = run->from_held.remaining_weight_g;
    }
    lanes_[from].gives_spool = true;
    spdlog::info("[SpoolSaveQueue] Moving a spool from slot {} to slot {}", from,
                 change.slot_index);
    if (!one_lane) {
        return true;
    }
    clear_and_await(from, lifetime_.token(), [this, run](const Written& cleared) {
        if (cleared.outcome != PendingOutcome::Echoed) {
            fail(run, run->refused(cleared));
            return;
        }
        run->from_cleared = true;
        // Another screen can have put a spool in the new lane while the old one was cleared.
        if (const std::string refusal = other_spool_refusal(run); !refusal.empty()) {
            undo_move(run, refusal);
            return;
        }
        put_in_lane(run);
    });
    return false;
}

void SpoolSaveQueue::finish_move(const std::shared_ptr<Run>& run) {
    run->report.saved = true;
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (run->from == -1 || run->from_cleared || !backend || !same_printer(run->change)) {
        settle(run);
        return;
    }
    // Firmware or the registry may have dropped the link already, leaving the filament
    // described. Anything else there is another spool's.
    const SlotInfo now = spool_change::read_place(run->from, {}).value_or(SlotInfo{});
    const bool still_there = spool_link_of(now) == spool_link_of(run->from_held);
    const bool described = !now.material.empty() && still_let_go(now, run->from_held);
    if (!still_there && !described) {
        settle(run);
        return;
    }
    clear_and_await(run->from, lifetime_.token(), [this, run](const Written& cleared) {
        if (cleared.outcome != PendingOutcome::Echoed) {
            run->report.message = run->still_on_old_lane();
        }
        // Clearing the old lane forgets what is known of the spool, which the new one shows.
        SpoolmanManager::refresh_spool(spool_link_of(run->from_held).spoolman_id);
        settle(run);
    });
}

void SpoolSaveQueue::undo_move(const std::shared_ptr<Run>& run, const std::string& message) {
    if (!run->from_cleared || !AmsState::instance().get_backend() || !same_printer(run->change)) {
        fail(run, message);
        return;
    }
    const std::string not_put_back =
        message + " " +
        fmt::format(fmt::runtime(lv_tr("The spool could not be put back on {}.")), run->from_name);
    if (!put_spool_back(
            run->from, run->from_held,
            reply("SpoolSaveQueue::spool_put_back",
                  [this, run, message, not_put_back](const Written& written) {
                      fail(run, written.outcome == PendingOutcome::Echoed ? message : not_put_back);
                  }))) {
        fail(run, not_put_back); // the lane holds something else by now
    }
}

void SpoolSaveQueue::release(int slot_index, int from) {
    lanes_[slot_index].gives_spool = false;
    lanes_[from].gives_spool = false;
    start_next(slot_index);
    start_next(from);
}

void SpoolSaveQueue::undo_assignment(int slot_index, const std::function<AmsError()>& restore,
                                     const MovedFrom& from) {
    const auto warn = [](const std::string& message) {
        ToastManager::instance().show(ToastSeverity::WARNING, message.c_str(), 4000);
    };
    if (busy(slot_index) || busy(from.slot)) {
        warn(lv_tr("Not undone: the lane changed since that save."));
        return;
    }
    // Both places go back or neither does, so the old lane is judged before the first write.
    if (AmsState::instance().get_backend()) {
        const SlotInfo now = spool_change::read_place(from.slot, {}).value_or(SlotInfo{});
        if (spool_link_of(now) != spool_link_of(from.held) && !still_let_go(now, from.held)) {
            warn(fmt::format(fmt::runtime(lv_tr("Not undone: {} changed since that save.")),
                             from.name));
            return;
        }
    }
    // Neither place takes another change until both writes are answered.
    lanes_[slot_index].gives_spool = true;
    lanes_[from.slot].gives_spool = true;
    // The place goes first: firmware that keeps a spool on one lane only refuses the old lane
    // its spool while the new one still has it.
    write_and_await(
        slot_index, restore,
        reply("SpoolSaveQueue::undo_restored",
              [this, warn, slot_index, from](const Written& restored) {
                  // The place has its old spool back by then; only the moved one is left over.
                  const auto not_put_back = [warn, name = from.name] {
                      warn(fmt::format(
                          fmt::runtime(lv_tr("The spool could not be put back on {}.")), name));
                  };
                  if (restored.outcome != PendingOutcome::Echoed) {
                      warn(fmt::format(fmt::runtime(lv_tr("Not undone: {}")),
                                       why_not(restored.outcome, restored.reason)));
                      release(slot_index, from.slot);
                      return;
                  }
                  // The old place still names the spool where clearing it did not take.
                  if (const auto now = spool_change::read_place(from.slot, {});
                      now && spool_link_of(*now) == spool_link_of(from.held)) {
                      release(slot_index, from.slot);
                      return;
                  }
                  if (!put_spool_back(
                          from.slot, from.held,
                          reply("SpoolSaveQueue::undo_put_back",
                                [this, not_put_back, slot_index, from](const Written& written) {
                                    if (written.outcome != PendingOutcome::Echoed) {
                                        not_put_back();
                                    }
                                    release(slot_index, from.slot);
                                }))) {
                      not_put_back();
                      release(slot_index, from.slot);
                  }
              }));
}

void SpoolSaveQueue::fail(const std::shared_ptr<Run>& run, const std::string& message) {
    spdlog::warn("[SpoolSaveQueue] Slot {}: change not saved: {}", run->change.slot_index, message);
    run->report.saved = false;
    run->report.message = message;
    settle(run);
}

void SpoolSaveQueue::settle(const std::shared_ptr<Run>& run) {
    if (std::exchange(run->settled, true)) {
        return;
    }
    SpoolChange& change = run->change;
    SpoolSaveReport& report = run->report;
    const int slot = change.slot_index;
    if (!report.saved) {
        report.wanted = change.wanted;
    }
    if (report.saved) {
        lanes_[slot].lost_add.reset();
    }
    report.base = change.base;
    report.lane = read_place(change).value_or(report.saved ? report.wanted : change.base);

    Lane& lane = lanes_[slot];
    lane.run.reset();
    std::deque<SpoolChange> dropped;
    if (!report.saved) {
        dropped.swap(lane.waiting);
    } else {
        // A lane that holds another spool by now is left for the next change to find.
        if (!lane.waiting.empty() && spool_link_of(report.lane) == spool_link_of(report.wanted)) {
            spool_change::follow(lane.waiting.front(), report.lane);
        }
        helix::ColorRecents::remember_all(helix::ColorRecents::Kind::Filament,
                                          change.picked_colors);
        report.details_held_back = change.details_held_back;
        const bool spoolman_missed =
            change.op == SpoolOp::Edit && change.wanted.spoolman_id > 0 &&
            !get_printer_state().is_spoolman_available() &&
            SpoolmanSlotSaver::detect_changes(change.base, change.wanted).any();
        if (spoolman_missed && report.message.empty()) {
            report.message = lv_tr("Saved on this printer only: Spoolman is offline.");
        } else if (change.details_held_back) {
            report.message = lv_tr("Saved, but Spoolman is offline, so price, location, lot and "
                                   "notes weren't.");
        }
    }
    report.more_waiting = !lane.waiting.empty();
    if (run->from != -1) {
        lanes_[run->from].gives_spool = false;
    }
    tell(change, report);
    announce(*run);
    for (const SpoolChange& waited : dropped) {
        SpoolSaveReport never_ran;
        never_ran.dropped = true;
        never_ran.wanted = waited.wanted;
        never_ran.lane = report.lane;
        tell(waited, never_ran);
    }
    start_next(slot);
    if (run->from != -1) {
        start_next(run->from);
    }
}

void SpoolSaveQueue::announce(const Run& run) {
    const SpoolChange& change = run.change;
    const SpoolSaveReport& report = run.report;
    const SpoolInfo label = change.listed ? *change.listed : label_spool(report.wanted);
    std::shared_ptr<helix::LabelOutcomeHold> printed;
#if HELIX_HAS_LABEL_PRINTER
    // The label the user asked for prints once the spool is saved, and for a spool new to
    // Spoolman also when its lane refused it.
    if (change.print_label && (report.saved || report.created.spoolman_id > 0) &&
        helix::LabelPrinterSettingsManager::instance().is_configured()) {
        printed = print_new_spool_label(label_spool(report.wanted));
    }
    if (!report.saved || !change.announce) {
        report_label_alone(printed);
    }
#endif
    if (!report.saved || !change.announce) {
        return;
    }
    // Every assignment joins the printer's lane history, what My Spools offers
    // without Spoolman.
    if (change.api) {
        lane_spool_history::record(*change.api, report.wanted);
    }
    AssignedSpool in;
    in.slot_index = change.slot_index;
    in.place = change.lane_label;
    in.before = run.before;
    in.after = report.lane;
    in.label = label;
    in.label_is_record = change.listed.has_value();
    in.created = report.created.spoolman_id > 0;
    // Undo reverts the lane: a save that changed nothing on it, or rewrote a Spoolman record,
    // has nothing it can put back.
    in.undoable = !report.record_edited && spool_assign::save_changed_lane(run.before, report.lane);
    in.read_target = change.read_target;
    in.undo_target = change.undo_target;
    if (run.from != -1) {
        in.moved = MovedFrom{run.from, run.from_held, run.from_name};
    }
    show_assigned_toast(in, printed);
}

void SpoolSaveQueue::tell(const SpoolChange& change, const SpoolSaveReport& report) {
    if (change.on_settled && change.on_settled(report)) {
        return;
    }
    auto& toasts = ToastManager::instance();
    if (report.dropped) {
        toasts.show(ToastSeverity::WARNING,
                    fmt::format(fmt::runtime(lv_tr("{}: the second change was not saved")),
                                change.lane_label)
                        .c_str(),
                    5000);
        return;
    }
    if (report.created.spoolman_id > 0 && !(report.saved && change.announce)) {
        toasts.show(ToastSeverity::INFO, lv_tr("Added to Spoolman"), 2500);
    }
    if (!report.message.empty()) {
        toasts.show(report.saved ? ToastSeverity::WARNING : ToastSeverity::ERROR,
                    about_lane(change.lane_label, report.message).c_str(), 5000);
    }
}

void SpoolSaveQueue::abandon_all() {
    lifetime_.invalidate(); // a late reply belongs to the printer that is going away
    const auto keep = [this](const SpoolChange& change, const std::string& message) {
        spdlog::warn("[SpoolSaveQueue] Abandoned: {}", about_lane(change.lane_label, message));
        SpoolSaveReport report;
        report.message = message;
        report.base = change.base;
        report.wanted = change.wanted;
        // Nothing of it is for the spool the next printer holds there.
        report.other_spool = true;
        abandoned_.push_back({change, report});
    };
    for (auto& [slot, lane] : lanes_) {
        if (lane.run) {
            const Run& run = *lane.run;
            lane.run->settled = true;
            if (run.report.saved) {
                keep(run.change, run.still_on_old_lane()); // the old lane's clear is still out
            } else {
                const std::string why =
                    run.refused({PendingOutcome::Failed, lv_tr("the printer changed"), {}, {}});
                keep(run.change,
                     run.from_cleared
                         ? why + " " +
                               fmt::format(fmt::runtime(lv_tr("{} was left without its spool.")),
                                           run.from_name)
                         : why);
            }
        }
        for (const SpoolChange& waiting : lane.waiting) {
            keep(waiting, lv_tr("Not saved: the printer changed."));
        }
    }
    lanes_.clear();
}

void SpoolSaveQueue::show_abandoned() {
    for (auto& [change, report] : std::exchange(abandoned_, {})) {
        report.lane = read_place(change).value_or(change.base);
        tell(change, report);
    }
}

lv_obj_t* ask_different_filament(bool registry, std::function<void()> on_update,
                                 std::function<void()> on_unlink, std::function<void()> on_dismiss,
                                 std::optional<helix::LifetimeToken> owner_token) {
    ConfirmOptions opts;
    opts.cancel_text = lv_tr("Unlink, keep on this slot");
    opts.on_cancel = std::move(on_unlink);
    opts.on_dismiss = std::move(on_dismiss);
    opts.owner_token = std::move(owner_token);
    return modal_confirm(
        lv_tr("Different filament?"),
        registry ? lv_tr("This doesn't match the linked spool. Update it, or unlink and "
                         "keep it on this slot?")
                 : lv_tr("This doesn't match the linked Spoolman spool. Update it in "
                         "Spoolman, or unlink and keep it on this slot?"),
        ModalSeverity::Warning, registry ? lv_tr("Update spool") : lv_tr("Update in Spoolman"),
        std::move(on_update), opts);
}

} // namespace helix::ui
