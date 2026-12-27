// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_types.h"
#include "spool_change.h"
#include "spool_form.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

/**
 * @file spool_editor.h
 * @brief The spool editor's states and the one function that moves between them
 *
 * A holder (a lane, the external spool, a dryer place) is Empty or holds a spool, read from the
 * printer, never from the screen. The draft is the SpoolForm. The screen is derived:
 *
 *     SAVING   while one change is in flight (the only stored state)
 *     EDITING  the draft is a new spool, or differs from what is stored
 *     SHOWING  the holder holds a spool and the draft is what is stored
 *     EMPTY    otherwise
 *
 * The holder's last read is SpoolForm::lane_baseline. A sub-screen (the spool list or a form
 * page) sits over the state. step() is the only writer of
 * EditorState; field edits call SpoolForm directly and the state follows. No widgets, subjects or
 * LVGL: the overlay (AmsEditOverlay) carries out the effects step() returns and renders the
 * screen.
 */

namespace helix::ui {

enum class EditorScreen { Empty, Showing, Editing, Saving };

/// What sits over the state: nothing (the summary or the empty screen), the spool list, or a page
/// of the form.
enum class SubScreen { None, List, Filament, Lane, Details };

/// The question the editor has open.
enum class EditorQuestion { None, Discard, DifferentFilament, Remove };

/// What the change in flight is: a Save or a list pick (or a scan) closes the editor once it
/// holds; a Remove and a one-tap fix on the summary leave it open.
enum class SaveKind { Save, Pick, Remove, Fix };

/// Why Save is disabled: the draft names no filament, no color, or no material; or (LeftLane) it
/// edits the record of a linked spool its holder no longer records, and putting that spool back
/// writes the holder alone.
enum class SaveBlock { None, Filament, Color, Material, LeftLane };

struct EditorState {
    bool is_new = false; ///< the draft is a spool going in
    bool saving = false; ///< one change in flight
    SaveKind saving_kind = SaveKind::Save;
    SubScreen sub = SubScreen::None;
    EditorQuestion question = EditorQuestion::None;
    /// Where a confirmed Discard goes: nothing closes the editor, else the holder chosen.
    std::optional<int> discard_switch_to;
    std::string error; ///< why the last change did not hold
    /// The filament backend the holder was read from; a read from another one means the printer
    /// switched under the editor.
    uint64_t generation = 0;
};

struct SpoolEditor {
    EditorState state;
    SpoolForm form;
};

struct EditorEvent {
    enum class Kind {
        Open,       ///< read: the holder; entry: where it opens; generation
        OpenList,   ///< Choose (EMPTY) or Change Spool (SHOWING)
        New,        ///< New, or the list's New Spool row: a blank new spool
        SameAsLast, ///< last: a new spool filled from it, unlinked
        OpenPage,   ///< page: a form page from the summary
        Back,
        Remove,    ///< asks first
        Confirm,   ///< the open question's yes: Discard, or Remove
        Dismiss,   ///< the open question closed without a yes
        Update,    ///< "Different filament?": update the spool
        Unlink,    ///< "Different filament?": unlink it, keep it on this holder
        Save,      ///< op: what a new spool is filed as; asks_identity: it changes a linked spool's
                   ///< filament
        ListPick,  ///< a spool picked from the list or scanned; tracked: it has a record
        Fix,       ///< op: a one-tap fix of the spool on the summary
        Problem,   ///< reason: why the form cannot be saved as it is; empty clears it
        Saved,     ///< read: the holder after the change held
        Failed,    ///< read: the holder now; reason
        LaneStrip, ///< slot: another holder chosen (the strip, or an opener over the editor)
        Read,      ///< read: the printer reports the holder; generation: from which backend
        Left,      ///< home, a disconnect or a printer switch took the editor away
    };
    enum class Entry { Holder, List, New };

    Kind kind = Kind::Back;
    SlotInfo read;
    Entry entry = Entry::Holder;
    bool busy = false; ///< LaneStrip: a save for the holder chosen is still running
    SubScreen page = SubScreen::None;
    SlotInfo last;
    SpoolOp op = SpoolOp::Untracked;
    bool asks_identity = false;
    bool tracked = false;
    int slot = -1;
    std::string reason;
    bool other_spool = false; ///< Failed: what the change was for is not in the holder now
    uint64_t generation = 0;  ///< Open, Read: the backend that read the holder
};

struct EditorEffect {
    enum class Kind {
        Close,
        Ask, ///< question
        LoadList,
        FetchRecord,  ///< the draft's linked spool
        Submit,       ///< op, update_record
        Toast,        ///< toast; dropped names the draft a different spool replaced
        SwitchHolder, ///< slot: open the editor on that holder
    };
    enum class ToastKind { StillSaving, DraftDropped, NotSaved };

    Kind kind = Kind::Close;
    EditorQuestion question = EditorQuestion::None;
    SpoolOp op = SpoolOp::Edit;
    bool update_record = false;
    ToastKind toast = ToastKind::StillSaving;
    SlotInfo dropped;
    int slot = -1;
};

/// Whether @p read holds a spool: one is assigned to it (a link or a material), whatever its
/// sensor reads. An assigned spool the sensor reads empty is not loaded.
[[nodiscard]] bool holder_holds(const SlotInfo& read);
/// Whether @p now is the spool @p seen was: one link, or with no link the same filament.
[[nodiscard]] bool same_spool(const SlotInfo& seen, const SlotInfo& now);

[[nodiscard]] EditorScreen screen(const SpoolEditor& editor);
[[nodiscard]] SaveBlock save_block(const SpoolEditor& editor);
/// What Save writes for a draft of an existing spool, from what the holder reads now: an edit
/// while it still records that spool, else the spool put back in.
[[nodiscard]] SpoolOp save_op(const SpoolEditor& editor);

/// The draft, whole, on @p read: nothing staged, the record's fields reseeded.
void reset_draft(SpoolForm& form, const SlotInfo& read);
/// The draft as a new spool for the holder @p read: @p from's filament, unlinked and full, or
/// blank. It is full, of the spool size the holder records or 1 kg, except filament already in
/// an undescribed holder, which weighs what the holder reads. The lane's settings stay.
void start_new_draft(SpoolForm& form, const SlotInfo& read, const SlotInfo* from);

/// Apply @p event; the only writer of EditorState.
std::vector<EditorEffect> step(SpoolEditor& editor, const EditorEvent& event);

} // namespace helix::ui
