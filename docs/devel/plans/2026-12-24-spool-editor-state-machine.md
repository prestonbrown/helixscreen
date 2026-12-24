# Spool editor state machine: design

Built on the drawing `state-machine.png` (EMPTY / SHOWING / EDITING / SAVING). Read from
committed code at 48fd929655. Functions are named `file#function`; "the overlay" is
`AmsEditOverlay` (`src/ui/filament/ui_ams_edit_overlay.cpp`).

Settled by Preston: picking from the spool list puts the spool in at once, with Undo in the toast
(the one write without Save); the form is locked while a save runs; a spool pulled while
EDITING keeps the draft, and Save puts it back in.

## 1. The model

**Holder** (a lane, the external spool, or a dryer place): *Empty* or *Holds a spool*, always read
from the printer or the record, never from the screen. One rule for every holder:

    holds(read) = status != EMPTY && (linked to a spool || material set)

A lane that reads filament but has no description is Empty for the editor, titled "Lane 3 has no
filament type set" instead of "Lane 3 is empty".

**Draft**: what the form shows (`SpoolForm`, unchanged). *New* when it is a spool going in.

**States**, all derived except SAVING:

| State | Is | Screen |
|---|---|---|
| EMPTY | holder empty, no draft | Choose · New · Same as last (· Remove for a ran-out record) |
| SHOWING | holder holds a spool, draft == stored | the summary, no Save, Back closes |
| EDITING | draft != stored, or a New draft | the summary, Save in the header, Back asks "Discard changes?" |
| SAVING | one change in flight | the summary locked, spinner line |

    state = saving        ? SAVING
          : draft is New  ? EDITING
          : draft != stored ? EDITING
          : holds(read)   ? SHOWING : EMPTY

**Sub-screens** (Spool list, and the form pages: Filament, Color, Weight, Details, Lane
settings) sit over the state. A form page edits the draft and Back returns to the summary; the
state then reads whatever the draft became. The list fills a New draft or picks a spool.

**Stored state** is therefore small: the holder and its last read, `is_new`, `saving` (with the
session that submitted), the open sub-screen, an open question, and the last error line.

### Transition table

| From | Event | Guard | To | Does |
|---|---|---|---|---|
| — | open | holder busy saving | — | toast "Still saving this spool…" |
| — | open | | EMPTY or SHOWING by `holds` | read the holder, fetch its record |
| — | open from the list entry | | (that state) + Spool list | load the list |
| — | open from Filament Management "Add" | | EDITING (New, blank) | |
| EMPTY | Choose | | EMPTY + Spool list | load the list |
| EMPTY | New | | EDITING (New, blank) | nothing written |
| EMPTY | Same as last | a last spool is known | EDITING (New, from it, unlinked) | nothing written |
| EMPTY | Remove (ran-out record) → confirmed | | SAVING (Clear) | submit |
| EMPTY / SHOWING | Back | | closed | |
| SHOWING | tap a tile → page | | SHOWING + page | |
| SHOWING + page | change a field | | EDITING + page | |
| EDITING + page | change it back | existing spool | SHOWING + page | |
| any + page | Back (Color: Back drops the page's pick, Confirm keeps it) | | the state the draft now gives | |
| SHOWING | Change Spool | | SHOWING + Spool list | load the list |
| list | tap a spool | | SAVING (Take or Untracked), list closed | submit; the queue's toast offers Undo |
| list | New Spool (first row) | | EDITING (New, blank) | |
| list | Back | | the state it was opened over | |
| SHOWING | Remove → confirmed | | SAVING (Clear, as the dialog saw it) | submit |
| EDITING | Save | Save blocked (no product, color or material) | EDITING | button disabled, subtitle says why |
| EDITING | Save | linked spool's filament changed | EDITING + "Different filament?" | ask |
| EDITING + question | Update / Unlink | | SAVING | submit with the answer |
| EDITING + question | dismiss | | EDITING, draft kept | |
| EDITING | Save | New + Add to Spoolman (phase 4) | EDITING + checking | look for a matching spool |
| EDITING + checking | no match / "New spool" / "Use #156" | | SAVING | submit Create / Take |
| EDITING | Save | | SAVING | submit; the op follows the holder (see §2.2) |
| EDITING | Back | | EDITING + "Discard changes?" | ask |
| EDITING + discard | Discard | | EMPTY or SHOWING by `holds` | draft dropped |
| EDITING + discard | Keep editing / dismiss | | EDITING | |
| SAVING | anything on the form | | SAVING | locked |
| SAVING | saved | | SHOWING (the spool now stored) | label prints if ticked |
| SAVING | removed | | EMPTY | |
| SAVING | failed, Save | | EDITING, draft kept, reason shown | rebased onto the read |
| SAVING | failed, list pick or Remove | | the state before, reason shown | |
| SAVING | Back | | closed | the queue toasts the outcome |
| any | lane strip chip | EDITING | + "Discard changes?", then the other holder | |
| any | lane strip chip | otherwise | the other holder | a running save finishes in the queue |

### Printer events, in any state

| Event | SHOWING / EMPTY | EDITING | SAVING |
|---|---|---|---|
| Record changed elsewhere (same spool) | refresh | draft kept, untouched fields follow; Save writes only the fields changed | read noted; the queue follows the lane |
| Filament used (weight) | weight follows | weight follows unless the user edited it | noted |
| Spool pulled or ran out | SHOWING → EMPTY | draft kept; Save puts that spool back in | noted |
| Another spool goes in | EMPTY/SHOWING → that spool (SHOWING, or EMPTY if undescribed) | see Q1 | noted |
| Spool inserted, editor closed | — opens the editor at its state (EMPTY → New per the drawing; a tagged spool → SHOWING) | | |
| Printer switched or retargeted | closes | closes, toast "changes not saved" | closes; the queue reports |
| Connection lost / klippy shutdown (overlay stack cleared) | closes | closes, toast "changes not saved" | closes; the queue reports |
| Save answers after the editor left | queue toast with the outcome, Undo for a spool put in | | |

## 2. Changes to the drawing

1. **EMPTY has no exit.** Back on EMPTY closes the editor, as on SHOWING.
2. **A ran-out lane still recording its spool** needs Remove on the EMPTY screen (today's Clear
   Lane on the empty page): EMPTY → SAVING → EMPTY.
3. **The spool list's arrows are missing**: its first row New Spool → EDITING (New); its Back →
   the state it was opened over.
4. **SAVING has two more exits**: a failed list pick or Remove returns to the state before with
   the reason (there is no draft to keep); Back while saving closes the editor and the queue
   reports (the footnote "Save answers after you left" implies it; the arrow is absent).
5. **Discard's target.** "Back asks Discard changes?" has no arrow. Proposed: Discard → EMPTY or
   SHOWING by the holder, so one more Back closes. A New draft opened from EMPTY returns there.
6. **Save sometimes asks first.** Changing a linked spool's material or brand asks "Different
   filament?" (update the spool, or unlink and keep it on this lane) before SAVING; dismissing it
   stays in EDITING with the draft (today it drops the draft, bug B9). Phase 4's match question
   sits in the same place.
7. **"Spool pulled: Save puts that spool in" needs a different save.** After a pull the lane may
   have dropped its link; the queue refuses an Edit on a lane that no longer holds the spool the
   user saw (`spool_change::still_holds`). Save in EDITING picks its op from the holder: still
   holds the draft's spool → Edit; empty → Take (linked spool) or Untracked (described only). A
   pulled linked spool whose record was also edited is two changes, Take then Edit; the queue
   already chains a waiting change onto the one before (`spool_change::follow`).
8. **"Another spool goes in while EDITING" is not drawn.** Saving the draft would write the old
   spool's identity onto the spool now in the lane. See Q1.
9. **Insert into EMPTY with a tag** lands on SHOWING (the holder now holds a described spool), not
   New. An untagged insert is a holder with filament and no description: EMPTY titled "has no
   filament type set", or New as drawn; the drawing's New is fine for the insert path.
10. **The lane strip is a second exit** from EDITING and needs the same Discard question.
11. **SAVING → SHOWING means the editor stays open after Save.** Today an assignment closes. With
    the drawing, it stays; one rule for every Save.

## 3. Today's variables, placed on the model

| Today | Becomes |
|---|---|
| `mode_subject_` (Assign/Edit; bound in no XML) | `is_new`, and "the list is open" for the readers that meant that (`repopulate`, `on_activate`) |
| `adding_subject_` | derived `ams_edit_adding = is_new` |
| `page_subject_` | derived: EMPTY/SHOWING/EDITING/SAVING pick Empty or Summary; the open sub-screen picks the rest. Only `render()` writes it |
| `view_mode_subject_` | deleted: it has one value |
| `list_return_page_` | deleted: the list returns to the state; its `kPageList` fallthrough is unreachable |
| `held_form_`, `FormSnapshot`, `begin_fresh_assign`, `handle_different_spool`, `back_to_edit_spool` | deleted: opening the list no longer wipes the draft |
| `material_wait_page_`, `material_wait_subject_`, `ask_for_material`, `drop_for_no_material` | deleted: Save is disabled with the reason in the subtitle |
| `save_state_subject_` + `save_error_subject_` | derived from SAVING and the last error line |
| `completion_fired_`, `fire_completion`, `completion_callback_`, `EditResult` | deleted; openers pass a holder with its own write (see §5) |
| `session_` | kept: a late outcome belongs to the session that submitted it |
| `lane_baseline` | kept: the holder's last read |
| `lane_screen_seen_`, `described_under_empty_page`, `show_lane_if_clean`, `spool_assign::page_after_lane_change` | deleted: the state is derived from the read on every render |
| `color_page_open_`, `color_snapshot_`, `color_page_confirmed_`, `brand_panel_open_`, `brand_panel_confirmed_`, `panel_undo_` | the open sub-screen; Color keeps its scratch copy |
| `pending_clear_` | the open Remove question, carrying the change it asked about |
| size fields in `SpoolForm` (no widget left sets them) | deleted: a New draft writes its weights into `working` |
| `added_spool_`, `identity_reset_`, `last_held_` | kept as draft data; `last_held_` seeded from the lane history (Q3) |
| `editor_entered_` | kept in the overlay: a widget-tree fact, not editor state |

## 4. Edge cases and bugs the model removes

Bugs found by reading at 48fd929655, each with where the model puts it:

- **B1** `#handle_back` (Summary branch) returns to the empty page in Edit mode after
  `#handle_edit_filament`; the next list then never restarts a load a scanner cover dropped
  (`#on_activate` checks Assign) and hot reload skips its refresh (`#repopulate`). Mode is gone.
- **B2** `#switch_lane` drops a draft without asking. Lane strip: Discard question (change 10).
- **B3** `#show_for_slot` on an open editor drops the draft. Treated as the lane strip.
- **B4** `#follow_lane` sends the external spool only to `#show_lane_if_clean`: cleared
  elsewhere, it shows a blank "Not set" summary, never the empty page. One rule for all holders.
- **B5** An undescribed lane with filament opens on the summary (`#open_lane_page`), but after
  Remove (`#show_cleared`) the same lane shows the empty page. `holds()` decides once.
- **B6** `CompletionCallback` is called once per save through `#change_from_form`'s commit and
  again with saved=false at close; nobody reads saved=false and `fire_completion(true)` is never
  called. Deleted.
- **B7** Back from Change Spool loses a Translucent toggle and typed Spoolman details
  (`FormSnapshot` lacks them; `#begin_fresh_assign` cleared them); Details shows blank until a
  refetch. The list no longer touches the draft.
- **B8** Likely: after a refused list pick with `other_spool`, `#show_outcome` set the form's
  stored side to the new lane read, and Back from the list (`#restore_form`) shows the old spool
  as a change over it; one Save would write it onto the other spool. Gone with `held_form_`.
- **B9** `#confirm`: dismissing "Different filament?" calls `#restore_original_values` and drops
  the draft. Dismiss keeps it.
- **B10** The editor never notices a printer retarget (`printer_retarget.cpp` keeps the screen
  up); the queue's generation check then refuses a save for a printer the user did not touch.
  The lane read carries the backend generation; a new one closes the editor.
- **B11** `#on_dismissed` drops a draft silently (connection loss, home). Toast "changes not saved".
- **B12** `src/ui/filament/spool_save_queue.cpp#offer_similar_filament` asks "Use existing filament?" mid-save,
  possibly over another screen. Every question is asked in EDITING before SAVING; the spec drops
  this one in phase 4.
- **D1** (DRY) the external-spool opener exists three times
  (`src/ui/filament/ui_external_spool_menu.cpp#open_external_spool_editor`,
  `src/ui/filament/ui_panel_filament.cpp#show_external_spool_edit_modal`,
  `src/ui/panel_widgets/active_spool_widget.cpp#open_external_spool_edit`).

## 5. Code shape

- **`include/spool_editor.h`**, no LVGL, beside `spool_form.h`: `struct SpoolEditor { State
  state; SpoolForm form; }`, `State` holding the fields in §1, `Screen screen(const SpoolEditor&)`
  returning EMPTY/SHOWING/EDITING/SAVING, and `std::vector<Effect> step(SpoolEditor&, const
  Event&)`, the only writer of `State`. Effects: close, ask (Discard, DifferentFilament, Remove,
  UseMatch), push/pop a page, load the list, fetch the record, submit (op), toast. Field edits keep
  calling `SpoolForm` directly: they change the draft, and the state follows.
- **Binding**: after every step the overlay calls `render()`, which writes `ams_edit_page`,
  `ams_edit_adding`, `ams_edit_dirty`, `ams_edit_save_ready`, `ams_edit_save_state` and the
  subtitle from the model. Subject names and values stay, so the XML's bindings do not move; the
  form's tiles get `bind_state_if cond="ams_edit_save_state eq 1" state="disabled"` for the lock.
  `ams_edit_mode`, `ams_edit_view` and `ams_edit_material_wait` are deleted.
- **Holder**: openers pass one `SpoolPlace { slot_index, label, read, commit, undo }` from
  `lane_place(slot)` / `external_place()`; it replaces `SpoolTarget`, the completion callback and
  `EditResult`, and folds D1.
- **SpoolSaveQueue keeps** per-holder ordering, the still-as-seen check, record and lane writes,
  moves between lanes, lost-add recovery, `abandon_all`, its fallback toasts and the Undo toast.
  It loses `offer_similar_filament` (phase 4). The editor never queues a second change (the form
  is locked), so `show_outcome`'s `dropped`/`more_waiting` branches, `send()`'s form advance and
  `AfterSave::details_before` go; `AfterSave` shrinks to the session.

Estimate: 600 to 800 lines out of the overlay, about 250 into `spool_editor.cpp`.

## 6. Later phases on the model

| Phase | Lands as | New state |
|---|---|---|
| 4 Spool match at Save | EDITING + checking → question → SAVING | none beyond the question |
| 5 Change Spool + Undo | the list pick row; Undo rewrites the lane, a printer event | none |
| 5 Empty-holder screen | EMPTY's screen | none |
| 6 Insert opens the editor | the "spool inserted" printer event | none |
| 7 Scan | a scan result is a list pick | none |

## 7. Migration

After the one-Save commit in progress lands. Each commit runs `make t
F='[ams_edit_overlay],[live_save],[spool_tags],[label_outcome],[external_spool]'` once; the new
test file is tagged `[ams_edit_overlay][editor_state]`.

1. **The model alone** (+~250 src, +~150 test): `spool_editor.h/.cpp`,
   `tests/unit/test_spool_editor.cpp`, no LVGL. Two table-driven cases: "each event lands where
   the table says" (rows of start state, event, expected state, first effect) and "a printer
   read under each state" (rows of state, read kind, expected state, draft kept, weight shown).
   Red proof: make Back in EDITING close, and flip the pulled-spool row; each case goes red.
2. **Derived screen** (−~350/+~150 src): `render()`; delete mode, view, `list_return_page_`,
   `held_form_`, the size fields, the list's draft wipe (B1, B7, B8). Tests: 34 `access.mode()` /
   `adding()` sites become `access.is_new()`. Delete pages "each page's Back returns to the page
   that opened it", "an empty lane's New Spool pages lead back to it" and views "pick-a-spool entry
   then Back builds Edit Spool from this slot alone" (−~100 test): table rows.
3. **SAVING, questions, Discard** (−~250/+~120): save state derived, locked form, Discard on Back
   and the strip (B2, B3), dismiss keeps the draft (B9), Save picks its op from the holder
   (change 7), Save blocker replaces the material wait. Delete save_path "a change to filament
   with no material waits for one" and "a brand picked on the form asks for its material at once"
   (−~100 test); keep "filament put in an empty lane under the editor can be described" as the LVGL
   proof that a blocked Save says why.
4. **Printer events** (−~150/+~60): the observer feeds reads with the backend generation;
   delete the lane-following helpers and `page_after_lane_change` (B4, B5, B10). Delete pages "the
   editor follows its lane as a spool goes in and runs out" and "a lane change never moves an edit
   in progress or the spools list" (−~55 test); keep "the external spool's editor follows
   filament used from it".
5. **Holders** (−~150/+~70): `SpoolPlace`, the openers, D1, B6.
6. **With phase 4**: delete `offer_similar_filament` and its queue tests.

Net test lines through commit 4: about −105.

## 8. Open questions

**Q1. Another spool goes in while EDITING.** Settled: a pull keeps the draft. A different spool
arriving is not a pull: Save would put the old spool's identity on the new one, and the queue
refuses an Edit there anyway. *Recommend: drop the draft and show the new spool, with a toast
naming both ("Lane 3 now holds Sunlu ASA Black; your changes to PolyLite PETG were not saved").*
A New draft is kept: it was going in over whatever is there.

**Q2. Where Discard lands.** *Recommend: the holder's state (SHOWING or EMPTY), so Back undoes one
step and a second Back closes.* The alternative is Discard closing the editor, as Back on the
summary does today.

**Q3. "Same as last" from this session or from stored history.** Today it is whatever the editor
read when it opened. *Recommend: the lane history (and the external spool's stored record)*, so
it survives a restart; with phase 4, a last spool still partly full in Spoolman is then offered by
the match at Save.

**Q4. Inserts while the editor is open on another lane** are dropped
(`FilamentInsertWatcher` checks `editor_open()`), and with one Save the editor stays open longer.
*Recommend: phase 6 holds them like a busy-guard insert and offers them when the editor closes;
an open editor never switches on an insert.*

## 9. Decisions (Preston, 12-24 13:20 and 13:35)

- A spool picked from the list (or scanned) goes in at once, with Undo in the toast.
- The form is locked while a save runs.
- A spool pulled or run out under a draft keeps the draft; Save puts it back in.
- Q1: Save closes the editor once the save holds; a list pick and Remove stay open.
- Q3: leaving other than Back: the lane strip asks; home, disconnect and a printer switch toast "changes not saved". No parked drafts.
- Q4: a different spool appearing under a draft drops it, with a notice naming both spools.
- Q5: an undescribed present lane, and a ran-out record, open on the empty-holder screen (Remove offered for the record).
- Q6, Q7 as recommended (inserts held while the editor is open elsewhere; Same as last from stored history).
- Discard after Back closes the editor (the user pressed Back to leave); Discard after a lane-strip switch or a pick lands on that new place or spool. Not adopted: Discard landing on SHOWING/EMPTY.
- A spool with a tag inserted into an empty holder lands on SHOWING (the tag describes it), not New.
- "Same Filament, New Spool" stays for now as a draft-only route (opens New filled from the last spool); phase 5 renames it "Same as last: <spool>".

## 10. Found on the mock after phase 2b (671141c1dd)

- The Escape key (ctl `key back`, a keyboard, a remote) leaves the editor without the Discard question; it must be the same Back event.
- A lane's title reads "Edit Filament"; it names the place ("Lane 1", "External Spool"), as the spec's header does.
- The Discard dialog's message repeats its title ("Changes not saved"); it says what is lost ("Your changes to Lane 1 won't be saved.").
- B3 reproduced: `ctl open spool-editor external` over a pending lane draft dropped it without asking.

## 11. Decision (Preston, 14:24): a spool assigned but not loaded

Supersedes the ran-out half of Q5. A holder with a spool assigned (linked, or with a material set)
shows its summary whatever the sensor reads; when the sensor reads empty the summary says "Not
loaded" and keeps Remove. Only a holder with nothing assigned shows the empty-holder screen. This
covers picking a spool before loading it and a spool that ran out alike.
