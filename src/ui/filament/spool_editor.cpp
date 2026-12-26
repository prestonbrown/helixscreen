// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "spool_editor.h"

#include "lane_translation.h"
#include "linked_spool.h"
#include "spool_assign.h"

#include <utility>

namespace helix::ui {

namespace {

using Kind = EditorEvent::Kind;
using Effect = EditorEffect;

Effect effect(Effect::Kind kind) {
    Effect e;
    e.kind = kind;
    return e;
}

Effect ask(EditorQuestion question) {
    Effect e = effect(Effect::Kind::Ask);
    e.question = question;
    return e;
}

Effect toast(Effect::ToastKind kind) {
    Effect e = effect(Effect::Kind::Toast);
    e.toast = kind;
    return e;
}

Effect submit(SpoolOp op, bool update_record = false) {
    Effect e = effect(Effect::Kind::Submit);
    e.op = op;
    e.update_record = update_record;
    return e;
}

Effect switch_holder(int slot) {
    Effect e = effect(Effect::Kind::SwitchHolder);
    e.slot = slot;
    return e;
}

void begin_saving(EditorState& state, SaveKind kind) {
    state.saving = true;
    state.saving_kind = kind;
    state.sub = SubScreen::None;
    state.question = EditorQuestion::None;
    state.error.clear();
}

/// The draft dropped: the editor shows the holder as it reads, and no question about the draft
/// stays open. Remove asks about the holder: its answer is checked against the holder then.
void drop_draft(SpoolEditor& editor) {
    editor.state.is_new = false;
    if (editor.state.question != EditorQuestion::Remove) {
        editor.state.question = EditorQuestion::None;
    }
    editor.state.discard_switch_to.reset();
    reset_draft(editor.form, editor.form.lane_baseline);
    editor.form.lane_working = editor.form.lane_original;
}

std::vector<Effect> fetch_if_linked(const SpoolForm& form) {
    if (has_tracked_spool(form.working)) {
        return {effect(Effect::Kind::FetchRecord)};
    }
    return {};
}

std::vector<Effect> open(SpoolEditor& editor, const EditorEvent& event) {
    editor.state = EditorState{};
    editor.state.generation = event.generation;
    reset_draft(editor.form, event.read);
    std::vector<Effect> effects = fetch_if_linked(editor.form);
    if (event.entry == EditorEvent::Entry::List) {
        editor.state.sub = SubScreen::List;
        effects.insert(effects.begin(), effect(Effect::Kind::LoadList));
    } else if (event.entry == EditorEvent::Entry::New) {
        editor.state.is_new = true;
        start_new_draft(editor.form, event.read, nullptr);
    }
    return effects;
}

/// The editor taken away (home, a disconnect, a printer switch): a draft is lost, and says so.
std::vector<Effect> leave(const SpoolEditor& editor) {
    if (screen(editor) == EditorScreen::Editing) {
        return {toast(Effect::ToastKind::NotSaved), effect(Effect::Kind::Close)};
    }
    return {effect(Effect::Kind::Close)}; // a save in flight: the queue reports it
}

/// The printer reports the holder.
std::vector<Effect> read(SpoolEditor& editor, const SlotInfo& now, uint64_t generation) {
    EditorState& state = editor.state;
    SpoolForm& form = editor.form;
    if (generation != state.generation) {
        return leave(editor); // another printer, or the same one rebuilt: not this holder
    }
    const EditorScreen was = screen(editor);
    form.lane_baseline = now;
    if (was == EditorScreen::Saving) {
        return {}; // the queue follows the holder; the outcome brings the read
    }
    if (state.is_new) {
        return {}; // a spool going in goes in over whatever is there
    }
    if (was == EditorScreen::Editing) {
        if (holder_holds(now) && !same_spool(form.original, now)) {
            // Another spool: Save would put the old one's identity on it.
            Effect dropped = toast(Effect::ToastKind::DraftDropped);
            dropped.dropped = form.working;
            drop_draft(editor);
            state.sub = SubScreen::None;
            std::vector<Effect> effects{dropped};
            for (const Effect& e : fetch_if_linked(form)) {
                effects.push_back(e);
            }
            return effects;
        }
        if (holder_holds(now)) {
            // The same spool, changed elsewhere: untouched fields follow the record.
            form.working = spool_change::rebase_edits(form.original, form.working, now);
            form.original = now;
        }
        // Pulled or run out: the draft stays, and Save puts that spool back in.
        return {};
    }
    if (spool_change::only_weight_differs(now, form.original)) {
        // The same spool, used, loaded or pulled: the record's details stay on screen.
        for (SlotInfo* info : {&form.original, &form.working}) {
            info->remaining_weight_g = now.remaining_weight_g;
            info->total_weight_g = now.total_weight_g;
            info->status = now.status;
        }
        return {};
    }
    // Dropping the draft blanks the record's details: they come back from the tracker.
    drop_draft(editor);
    return fetch_if_linked(form);
}

std::vector<Effect> settle(SpoolEditor& editor, const EditorEvent& event) {
    EditorState& state = editor.state;
    if (!state.saving) {
        return {};
    }
    state.saving = false;
    editor.form.lane_baseline = event.read;
    if (event.kind == Kind::Failed) {
        state.error = event.reason;
        SpoolForm& form = editor.form;
        // A pick, a Remove or a fix had no draft to keep; another spool in the holder makes the
        // draft the old one's.
        if (state.saving_kind != SaveKind::Save || event.other_spool ||
            (!state.is_new && holder_holds(event.read) && !same_spool(form.original, event.read))) {
            drop_draft(editor);
            return fetch_if_linked(form);
        }
        if (!state.is_new) {
            // The user's changes stay, over the holder as it reads now.
            form.working = spool_change::rebase_edits(form.original, form.working, event.read);
            form.original = event.read;
        }
        return {};
    }
    state.error.clear();
    const bool closes = state.saving_kind == SaveKind::Save || state.saving_kind == SaveKind::Pick;
    drop_draft(editor);
    if (closes) {
        return {effect(Effect::Kind::Close)};
    }
    return fetch_if_linked(editor.form);
}

std::vector<Effect> back(SpoolEditor& editor) {
    EditorState& state = editor.state;
    if (state.sub != SubScreen::None) {
        // A page's edits stay on the draft; the list returns to the state it was opened over.
        state.sub = SubScreen::None;
        return {};
    }
    if (screen(editor) == EditorScreen::Editing) {
        state.question = EditorQuestion::Discard;
        state.discard_switch_to.reset();
        return {ask(EditorQuestion::Discard)};
    }
    return {effect(Effect::Kind::Close)};
}

std::vector<Effect> save(SpoolEditor& editor, const EditorEvent& event) {
    EditorState& state = editor.state;
    if (screen(editor) != EditorScreen::Editing || save_block(editor) != SaveBlock::None) {
        return {};
    }
    if (event.asks_identity) {
        state.question = EditorQuestion::DifferentFilament;
        return {ask(EditorQuestion::DifferentFilament)};
    }
    const SpoolOp op = state.is_new ? event.op : save_op(editor);
    begin_saving(state, SaveKind::Save);
    return {submit(op)};
}

std::vector<Effect> confirm(SpoolEditor& editor) {
    EditorState& state = editor.state;
    const EditorQuestion question = std::exchange(state.question, EditorQuestion::None);
    if (question == EditorQuestion::Discard) {
        const std::optional<int> to = state.discard_switch_to;
        drop_draft(editor);
        if (to) {
            return {switch_holder(*to)};
        }
        return {effect(Effect::Kind::Close)};
    }
    if (question == EditorQuestion::Remove) {
        begin_saving(state, SaveKind::Remove);
        return {submit(SpoolOp::Clear)};
    }
    return {};
}

} // namespace

bool holder_holds(const SlotInfo& read) {
    return has_tracked_spool(read) || !read.material.empty();
}

bool same_spool(const SlotInfo& seen, const SlotInfo& now) {
    const LinkedSpool link = spool_link_of(seen);
    // Pulled, run out or loaded, the holder still records the spool.
    return spool_link_of(now) == link && (link.any() || spool_change::same_description(seen, now));
}

EditorScreen screen(const SpoolEditor& editor) {
    if (editor.state.saving) {
        return EditorScreen::Saving;
    }
    if (editor.state.is_new || editor.form.is_dirty()) {
        return EditorScreen::Editing;
    }
    return holder_holds(editor.form.lane_baseline) ? EditorScreen::Showing : EditorScreen::Empty;
}

SaveBlock save_block(const SpoolEditor& editor) {
    const SpoolForm& form = editor.form;
    if (editor.state.is_new) {
        if (!form.selection_moved && form.working.material.empty()) {
            return SaveBlock::Filament;
        }
        const bool has_color = form.details_color_set || form.multi_set ||
                               helix::ams::is_declarable_color(form.working.color_rgb);
        return has_color ? SaveBlock::None : SaveBlock::Color;
    }
    if (form.sel.family.empty()) {
        return SaveBlock::Material;
    }
    if (save_op(editor) == SpoolOp::Take) {
        const SpoolForm::ChangedFields fields = form.changed_fields();
        if (fields.filament || fields.color || fields.remaining || form.details_changed()) {
            return SaveBlock::LeftLane;
        }
    }
    return SaveBlock::None;
}

SpoolOp save_op(const SpoolEditor& editor) {
    // The holder still records the draft's spool, loaded or not: an edit of it.
    const SpoolForm& form = editor.form;
    const SlotInfo& holder = form.lane_baseline;
    if (holder_holds(holder) && spool_link_of(holder) == spool_link_of(form.working)) {
        return SpoolOp::Edit;
    }
    return has_tracked_spool(form.working) ? SpoolOp::Take : SpoolOp::Untracked;
}

void reset_draft(SpoolForm& form, const SlotInfo& read) {
    form.original = read;
    form.working = read;
    form.lane_baseline = read;
    form.rest_selection(false);
    form.selection_moved = false;
    form.reset_color_draft();
    form.reseed_details();
}

void start_new_draft(SpoolForm& form, const SlotInfo& read, const SlotInfo* from) {
    SlotInfo fresh;
    if (from) {
        fresh = *from;
        fresh.clear_spoolman_link();
        fresh.spool_name.clear();
    } else {
        fresh.color_rgb = kAmsDefaultSlotColor;
    }
    fresh.slot_index = read.slot_index;
    fresh.global_index = read.global_index;
    fresh.status = read.status;
    // A new spool is full, of the size the holder records (else 1 kg). Filament already in a
    // holder nobody described weighs what the holder reads.
    float total = spool_assign::kDefaultSpoolGrams;
    float remaining = total;
    if (!from && read.status != SlotStatus::EMPTY && !holder_holds(read)) {
        const spool_assign::SpoolSize size =
            spool_assign::size_for_reading(read.remaining_weight_g, read.total_weight_g);
        total = size.total_g;
        remaining = size.remaining_g;
    } else if (!from && read.total_weight_g > 0) {
        total = remaining = read.total_weight_g;
    }
    fresh.remaining_weight_g = remaining;
    fresh.total_weight_g = total;
    form.working = fresh;
    form.rest_selection(true);
    form.selection_moved = false;
    form.reset_color_draft();
    form.reseed_details();
}

std::vector<EditorEffect> step(SpoolEditor& editor, const EditorEvent& event) {
    EditorState& state = editor.state;
    if (event.kind == Kind::Open) {
        return open(editor, event);
    }
    if (event.kind == Kind::Problem) {
        state.error = event.reason;
        return {};
    }
    if (event.kind == Kind::LaneStrip && event.busy) {
        // Nothing is asked, and no draft dropped, for a holder that cannot open yet.
        return {toast(Effect::ToastKind::StillSaving)};
    }
    const EditorScreen now = screen(editor);
    if (now == EditorScreen::Saving) {
        switch (event.kind) {
        case Kind::Back:
        case Kind::Left:
            return leave(editor); // the queue reports the outcome
        case Kind::LaneStrip:
            return {switch_holder(event.slot)};
        case Kind::Saved:
        case Kind::Failed:
            return settle(editor, event);
        case Kind::Read:
            return read(editor, event.read, event.generation);
        default:
            return {}; // the form is locked
        }
    }
    switch (event.kind) {
    case Kind::OpenList:
        if (state.sub != SubScreen::None ||
            (now != EditorScreen::Empty && now != EditorScreen::Showing)) {
            return {};
        }
        state.sub = SubScreen::List;
        return {effect(Effect::Kind::LoadList)};
    case Kind::New:
    case Kind::SameAsLast:
        if (now != EditorScreen::Empty && state.sub != SubScreen::List) {
            return {};
        }
        state.sub = SubScreen::None;
        state.is_new = true;
        start_new_draft(editor.form, editor.form.lane_baseline,
                        event.kind == Kind::SameAsLast ? &event.last : nullptr);
        return {};
    case Kind::OpenPage:
        if (now == EditorScreen::Empty || state.sub != SubScreen::None) {
            return {};
        }
        state.sub = event.page;
        return {};
    case Kind::Back:
        return back(editor);
    case Kind::Remove:
        if (state.sub != SubScreen::None || now == EditorScreen::Editing ||
            !holder_holds(editor.form.lane_baseline)) {
            return {};
        }
        state.question = EditorQuestion::Remove;
        return {ask(EditorQuestion::Remove)};
    case Kind::Confirm:
        return confirm(editor);
    case Kind::Dismiss:
        state.question = EditorQuestion::None;
        state.discard_switch_to.reset();
        return {};
    case Kind::Update:
    case Kind::Unlink:
        if (state.question != EditorQuestion::DifferentFilament) {
            return {};
        }
        begin_saving(state, SaveKind::Save);
        return {event.kind == Kind::Update ? submit(SpoolOp::Edit, true) : submit(SpoolOp::Unlink)};
    case Kind::Save:
        return save(editor, event);
    case Kind::ListPick:
        // From the list, or a scan over the holder; never over a draft.
        if (now == EditorScreen::Editing) {
            return {};
        }
        begin_saving(state, SaveKind::Pick);
        return {submit(event.tracked ? SpoolOp::Take : SpoolOp::Untracked)};
    case Kind::Fix:
        // A one-tap fix of the spool as it is stored; a draft would ride along unsaved.
        if (state.sub != SubScreen::None || now != EditorScreen::Showing) {
            return {};
        }
        begin_saving(state, SaveKind::Fix);
        return {submit(event.op)};
    case Kind::LaneStrip:
        if (now == EditorScreen::Editing) {
            state.question = EditorQuestion::Discard;
            state.discard_switch_to = event.slot;
            return {ask(EditorQuestion::Discard)};
        }
        return {switch_holder(event.slot)};
    case Kind::Read:
        return read(editor, event.read, event.generation);
    case Kind::Left:
        return leave(editor);
    case Kind::Saved:
    case Kind::Failed:
    case Kind::Open:
    case Kind::Problem:
        return {};
    }
    return {};
}

} // namespace helix::ui
