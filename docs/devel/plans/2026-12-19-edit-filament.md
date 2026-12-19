# Edit Filament: one full-width screen that saves as you go

Approved by Preston on 2026-12-19 from mockups at 800x480 and 480x320, modeled on the Bambu H3C's
Edit Filament screen. This plan is deleted in the change that ships it.

## Rules

- `AmsEditOverlay` opens as `OverlayClass::Destination`: full width, never a modal.
- No Save button. Each side panel's Confirm writes to the printer at once; Back on a panel drops
  that panel's pick only. With no unsaved state, the "Unsaved changes" prompt goes.
- A single choice saves at once app-wide. An explicit button stays where values only make sense
  together, where a mistake can disconnect the user or restart Klipper, or where the user is
  accepting a result. This goes in `UI_CONTRIBUTOR_GUIDE.md`.

## Main screen

- Lane strip: number and color dot per lane, the edited one outlined, scrolling sideways when the
  lanes do not fit. Hidden for a spool in no lane (`show_for_target()`: dryer, external, Add).
- One row: filament (brand and product), color, remaining. At tiny and micro the color box shows
  only the swatch.
- Nozzle and bed temperatures, read-only, from the product.
- Slot Settings (tool, runout). Clear. My Spools. Scan Label in the header; no New Spool action.
- A lane nobody has described reads "Not set", never Generic PLA.

## Side panels

They cover the full height, the header included. Confirm is the primary button.

| Panel | Contents |
|---|---|
| Filament | Brands left, recent ones first; that brand's products right, "Other" last. Nothing is preselected on an unset lane, and Confirm is disabled until a product is picked. |
| Color | The shared `ColorPickerView`, never a second picker. Its strip shows the colors in the printer, in lane order, then the recents. Multi-color stays where a lane can store it. |
| Remaining | Keypad, with 250 / 500 / 750 / 1000 g buttons. Works with no Spoolman. |

A refused save keeps its panel open and says why. A save still waiting (`refused_only_for_now()`,
or a link change kept to resend) says so on the main screen.

## Recent colors

A color already in `ColorRecents` keeps its place when it is saved again; only a new one joins, at
the front. Swatches never move because of a pick.

## Kept behavior

- Sources and links: `select_spool_source`, `set_spool_link`; a `local_spool_id` is never sent as a
  `spoolman_id`.
- The spool disagreement note, the unknown-material note, tag temperatures, the Clear block while
  a print draws from the lane.

## The save path

Every confirmed change is one `SpoolChange` (`include/spool_change.h`), handed to `SpoolSaveQueue`
(`include/spool_save_queue.h`).

**The object.** Filled when the user confirms, and never read from the screen again: the lane,
external slot or target and its label; the backend generation; the lane as it read when the form
was filled (`seen`), what the form showed (`base`) and what was confirmed (`wanted`); the
operation (`SpoolOp`: Edit, Unlink, Take, Untracked, CreateSpoolman, CreateRegistry, Clear); the
patch of the record's own fields; and the closures that write the lane and show the outcome.

**The states**, one change at a time per lane:
`waiting -> link as seen? -> details -> record -> link as seen? -> lane write -> echo
-> clear the lane the spool was in -> settled`. AFC refuses a spool another lane holds, so there the
old lane is cleared before the write and gets its spool back when the write fails. A swapped link or another printer settles at either check.
`settle()` is the only end. It rebases the next waiting change on the lane as it settled; a failure
drops the waiting ones, each with a message.

**Who owns what.**

| Part | Owns |
|---|---|
| `spool_change` (pure) | what differs, rebasing, what a lane write contains, the record's view of an edit, when to ask "Different filament?", the offline lock |
| `SpoolSaveQueue` (process, no widgets) | order, trackers, lane write, clear and archive, echo, recents, usage count, the history entry and label of a spool that went in, messages when no editor shows the outcome |
| `spool_assigned_notice` | the toast with Undo, and a new spool's label |
| `AmsEditOverlay` | the form; filling the object; asking the question before it submits; showing the outcome; following a clean lane |
| `PrinterSwitchFlow` | `abandon_all()` at teardown, `show_abandoned()` once the next screen is up |

The editor treats a confirmed change as its new starting point, so a second confirm holds only its
own difference. A failure puts the lane, as it reads by then, back as the starting point: an edit stays staged
over it, a link operation returns the form to the lane.

**Deleted from the overlay:** `SaveCapture`, the queued, parked and orphaned edits and their resume
and settle functions, the per-slot counter, `save_in_flight_`, `deliver_commit`,
`commit_then_await`, `finish_awaited_save`, `commit_capture`, the registry and Spoolman runners,
and the rules now in `spool_change`.
