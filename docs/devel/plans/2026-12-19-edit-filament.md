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
