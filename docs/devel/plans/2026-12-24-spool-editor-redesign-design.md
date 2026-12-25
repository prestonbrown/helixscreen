# Spool editor redesign

Status: design, for Preston's review. Branch `feature/spool-editor-redesign`.

## Why

A real swap on the CC1's external spool (12-24, beta.2) went wrong at every step:

- "Edit Filament" on an empty holder opened a blank form for a spool Spoolman does not track.
  Nothing was edited, and the last spool was not carried over.
- Each pick saved on its own (product, then color); nothing asked for a color.
- "Add to Spoolman" (a chevron row that acts in one tap) asked "Use existing filament? … Use it
  for lane -1". "Existing" meant Spoolman's product record, not a spool. Answering yes made a
  new spool and replaced the white he picked with the record's "Clear".
- The new spool printed a label unasked. The label printer was off; the toast said "Already
  connecting — wait a moment and try again".
- Clear PETG cannot be marked clear: Translucent and Coaxial show only for spools already in
  Spoolman. Print Label is hidden on "Spoolman Details". Every control is 26 px tall on a
  480x272 screen with ~90 px of the page empty.
- The external spool is called a lane throughout ("Clear Lane", "lane -1").

The editor serves every lane (filament systems and the external spool), so the redesign does too.
Lane settings (tool, runout backup, pressure advance) are unchanged.

## Decisions (Preston, 12-24)

1. **One Save at the end**, when the user is finished. No field saves on its own.
2. **Spoolman tracking is off by default** on a new spool.
3. **Labels: a checkbox** on the form, plus a **Print Label button** for a spool already present.
4. **Translucent and multicolor for every spool**, tracked or not.

## The model

A lane (or the external holder) is in one of three states, and each has one screen:

| State | Screen | Actions |
|---|---|---|
| Empty | Empty holder | Choose Spool, New Spool, "Same as last: Sunlu ASA Black" |
| Holds a spool | The summary, which is also the form | Tap a field to change it; Change Spool, Print Label, Remove |
| Editing (a change made, or a new spool) | The same screen with **Save** in the header | Fields, checkboxes, Save; Back asks to discard |

Every route that makes or changes a spool goes through that one screen and ends at its Save. There
is no other path that writes: "Same Filament, New Spool", "Edit Filament", "Not Listed? Add New
Spool" and the one-tap "Add to Spoolman" row all go away.

## Screens

Sizes measured with `ctl geom`: at 480x272 (CC1) the editor page is 426x~220 below its header;
at 800x480 it is 704x402. Rows below are 40 px at micro and tiny (a new editor token, not
`button_height_micro`, which stays 26 for the rest of the app), and 52 px from small up.

### The summary is the form

One screen shows the spool and edits it, keeping today's side-by-side fields (Preston, 12-24:
"made good use of horizontal space"). There is no separate Edit screen.

```
< External Spool                               [scan]
                (space)
 Filament                  Color         Remaining
 [ Polymaker PolyLite PETG >] [(o) Clear >] [ 1000 g of 1 kg >]
 Nozzle 245 °C · Bed 80 °C · Spoolman #156
 [ Spoolman Details  Price, location, lot, notes   > ]
                (space)
 [ Change Spool ] [ Print Label ]               Remove
```

- Labels sit above the tiles, never inside them (the app's pattern). Each tile holds one line of
  data and opens its page: product picker, color page, weight page.
- The fields are centered vertically; empty space is fine as long as rows are comfortable.
  Tiles, rows and buttons are 40 px at micro (`ams_edit_row_h`, this page only), the app's
  button height above.
- **A change brings Save.** Once anything differs from the stored spool, Save appears in the
  header, the subtitle reads "Changes not saved", the changed tile's label says "· changed" and
  the tile gets an accent ring, and the bottom row becomes the "Print label" checkbox. Back
  asks "Discard changes?". Nothing writes before Save.
- **A new spool uses the same screen**, titled "New Spool" with "Not saved until you tap Save";
  the bottom row holds "Add to Spoolman" (where Spoolman is set up, unchecked) and "Print label"
  (unchecked, not remembered). Save stays disabled until product and color are set.
- Spoolman Details shows for a tracked spool; its page edits price, location, lot and notes
  into the same draft.
- Print Label shows when a label printer is set up, for any spool. Lane Settings stays a row on
  a real lane; the external holder has none.
- Mockups: canvas row "Option B" (HTML) and the real XML in this branch's
  `ui_xml/ams_edit_overlay.xml` summary page.

### Product picker

- A search field over brand and product ("polylite petg" finds it in one step).
- A material filter row (PLA, PETG, ABS, ASA, TPU, More) narrows both columns.
- Brands keep favorites and recents first. The picked row fills with the accent color, not a thin
  outline. One tap on a product picks it and returns to the form: no second confirm.

### Color page

- Mode (Single / Gradient / Coaxial, 2 to 4 colors) and Translucent show for every spool.
  The external spool's record already persists `colors`, `color_mode` and `helix_translucent`;
  `AmsEditOverlay::multi_color_capable()` only has to ask the lane's record store as well.
- When Spoolman has filament records for the picked product, their colors lead the page as named
  chips ("Clear", "White", "Galaxy Black"). Picking one makes the save match that record exactly.
- The grid and sliders stay below.

### Empty holder

```
< External Spool
 Nothing on the external spool
 [ Choose Spool                           > ]
 [ New Spool                              > ]
 [ Same as last: Sunlu ASA Black          > ]
```

"Same as last" opens the form filled with the last spool's product and color as a new spool. It
never creates anything by itself.

### Change Spool (the spool list)

- "New Spool" is the list's first row, not a footer.
- A tap on a row selects it and returns to the summary with the new spool shown and an Undo toast.
  The editor stays open. The separate Use button goes.
- The current spool is marked Current, as now.

### Remove

```
 Remove spool?
 HelixScreen stops tracking Sunlu ASA Black #154 on the external spool.
 The filament is not moved.
 [ ] Spool is empty, archive it in Spoolman
            [Cancel]  [Remove]
```

Info severity, not danger. The button on the summary is quiet text, not a red outline.

### Save, and the Spoolman match

When "Add to Spoolman" is checked, Save looks for a spool before it makes one:

1. **An unused or partly used Spoolman spool of the same product and color** that no lane holds:
   "Spoolman already has #156 PolyLite PETG Clear (full). Use it?" [Use #156] [New spool].
2. Otherwise the save files under the exact filament record (product, material, color) if one
   exists, else creates one. There is no "close color" question about filament records: the color
   page's named chips are how a user lands on an existing record.

The dialog names the place the way the editor does ("the external spool", "Lane 3"), through
`editor_lane_label()`, never `lane_number()`.

## Labels

- The form's checkbox prints after a successful Save; the summary's Print Label prints on demand.
  A new spool no longer prints by itself.
- A connect that hits the 10 s send timeout reports a timeout. Linux returns `EINPROGRESS` there,
  and `friendly_label_printer_error()` maps "in progress" to the Bluetooth "Already connecting"
  text. The TCP printers report it as "The label printer didn't answer. Is it on?"
- The outcome toast names the label ("Label didn't print: …"), so it never reads like a 3D print
  failure.

## Scanning a spool label

The header's scan button reads a label from the best source the printer has, in this order:

1. **A Bluetooth or USB barcode scanner**, when one is set up and attached. This already works
   (`UsbScannerMonitor::configured_scanner_present()`): the camera and the bed move are skipped.
2. **A camera chosen for scanning**: a new setting, "Camera for scanning labels", listing
   Moonraker's webcams with the home camera tile's picker (`webcam::select_webcam`). An external
   webcam registered with Moonraker is picked here. A camera other than the printer's own skips
   the bed move.
3. **The chamber camera**, when it is the only one. This is today's behavior: Auto resolves to
   Moonraker's default webcam, and the bed moves so the spool can be held in view.

A webcam plugged straight into the screen's own board, with no streamer serving it to Moonraker,
is not read: the app has no V4L2 path. Out of scope unless Preston wants it.

## Wording

- The external holder is "External Spool" everywhere: titles, the Remove dialog, toasts. No
  "lane", no number.
- Every action says what it does: "New Spool", "Change Spool", "Edit", "Remove", "Print Label".
  No chevron on a row that acts instead of opening a page.

## Phases

1. **Fixes that stand alone** (one commit each): "lane -1" in the match dialog; the label
   timeout message; no unasked label on a new spool.
2. **The form**: one draft, one Save on the summary itself, Back asks to discard; New opens it blank; the three old
   new-spool routes go. Product picker search and filter. Editor row height token.
3. **Colors for every spool**: mode and Translucent on untracked spools; Spoolman's colors for the
   product as chips.
4. **Spool match at Save**, replacing the filament-record question.
5. **Empty holder, Change Spool and Remove screens** as above.
6. **Insert opens the editor** after a busy guard clears.
7. **Scan source**: the "Camera for scanning labels" setting and no bed move for another camera.

`src/ui/filament/ui_ams_edit_overlay.cpp` is 4,889 lines with six pages, two modes and an
"adding" flag. Phase 2 moves the draft and its commit into their own class (the form's model),
so the overlay shows pages and the model decides what Save writes. That split lands first, in its
own commit, with no behavior change.

## Checks

- `make t F='[ams_edit],[spool_save]'` while building; the tags each phase touches.
- At the finish: one review, screenshots of every changed screen at 480x272 and 800x480, one
  `land-gate`, then the swap Preston did, repeated on the CC1 through `ctl`.

## Opening on insert

The editor opens on its own after an insert only under the existing "Edit filament on insert"
setting (`filament/auto_open_editor`, on by default; `FilamentInsertWatcher`). On a real swap it
did not open: the CC1's unload macro was still waiting on its "Unload completed" prompt when the
filament went in, `operation_busy()` read true, and the insert edge was dropped. An insert a busy
guard blocks is held instead, and opens the editor when the guard clears if the filament is still
there.

## Settled (12-24)

- Edit and Change Spool stay two buttons on the summary.
- Mockups first: an HTML page to settle the flow, then real XML screens at 480x272 and 800x480 for
  the ones kept. No implementation before Preston signs off on them.
- No direct V4L2 webcam path for now.

## Settled (12-24, afternoon)

- The editor has four states (EMPTY, SHOWING, EDITING, SAVING); the drawing and the transition
  table are in `2026-12-24-spool-editor-state-machine.md`, which phase 2d builds.
- Picking a spool from the list, or scanning one, puts it in at once with Undo in the toast: the
  writes outside Save are a pick, Remove, Re-apply and Unlink.
- The form is locked while a save runs.
- Save closes the editor once the save holds; a pick and Remove stay open.
- A spool pulled or run out under a draft keeps the draft; a different spool appearing drops it,
  with a notice naming both.
- Leaving other than Back: the lane strip asks; home, a disconnect and a printer switch show
  "changes not saved". No drafts are kept for later.
- A loaded but undescribed lane, and a ran-out record, open on the empty-holder screen.
- The Color tile drops the color's name when it does not fit whole.
