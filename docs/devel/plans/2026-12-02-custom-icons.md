# Custom icons: the user's own pictures on icon-bearing home tiles

Goal (1.2, prestonbrown/helixscreen#939): a user drops PNG, JPG or BMP files into one
folder, and every home tile that lets them pick an icon offers those pictures beside the
built-in set. Mono pictures take the tile's color and follow the theme like a built-in
glyph. Unit text, the other half of the issue, is on main already (9231cbd063, 4fc2fc3dd0).

Agreed in the issue thread (2026-05-13): global per device, not per printer; PNG, JPG and
BMP in, converted on import so drawing is cheap; no SVG; tint only for mono-mask icons,
a full-color icon ignores the color setting; folder drop first, an upload UI after.

## What is there today

| Piece | Where | What it gives this feature |
|---|---|---|
| `<icon>` widget | `src/ui/components/ui_icon.cpp#apply_source` | Draws MDI glyphs from `include/ui_icon_codepoints.h`. Before the codepoint lookup it asks the image-icon registry, so a registered name draws as an image through the same label, size and variant. Gated by `HELIX_HAS_PLUGINS` |
| Image icons | `include/ui_icon_image.h`, `src/ui/components/ui_icon_image.cpp` | A PNG's alpha channel becomes an A8 glyph font per MDI size, painted with the icon's variant or color, redrawn on theme change. A missing or bad file draws a fallback glyph. Limits 64 KB and 256 x 256. Used by plugins only (`<id>__<name>`) |
| Icon picker | `include/ui_icon_picker.h`, `ui_xml/components/icon_picker_cell.xml` | One shared grid of fixed 36 px cells with a 24 px face. Four callers, each with its own curated list: favorite macro, fan stack, power device, thermistor. These are the only four widgets that persist an `icon` field |
| Macro button config | `src/ui/modals/favorite_macro_config_modal.cpp`, `ui_xml/favorite_macro_config_modal.xml` | Appearance tab: icon grid (25 icons) beside the color grid. Stores `icon` (empty = `play`) and `color` in the widget's config JSON |
| Widget-side check | `src/ui/widgets/favorite_macro_widget.cpp#set_config` | Rejects any `icon` without a codepoint, so a custom name would be dropped today |
| Image import | `src/content/printer_image_manager.cpp#import_image` | Custom printer pictures: `stb_image` decode (PNG, JPEG, BMP and more), caps before decode (5 MB, 2048 px), resize with `stb_image_resize`, `write_lvgl_bin` to `<stem>-<size>.bin`, auto-import of raw files on scan, an invalid-files list |
| User folders | `scripts/lib/installer/platform.sh` `HELIX_USER_CONFIG_DIRS` | `custom_images themes printer_database.d sounds` live in `printer_data/config/helixscreen/` (Mainsail and Fluidd file managers see them) and survive updates; `helix::writable_path(<dir>)` finds them |
| Web Setup uploads | `include/web_setup_sounds.h#FileUpload`, `docs/devel/WEB_SETUP.md` § "Sound themes" | Streamed upload to `<name>.part`, validate, `rename_no_replace`; pairing, cross-site and PIN gates; name `[a-z0-9_-]{1,32}`; one upload at a time |
| LVGL decoders | `lv_conf.h` | LodePNG and TJPGD on, BMP off. Not used for import: `stb_image` already covers all three |

**ESP32 (K-Touch):** `ui_icon_image.cpp`, the plugin host and the dir watcher are in
`app_srcs_excluded.txt`, the asset partition is read-only frogfs and `cfg` is a small
littlefs. Custom icons are not supported there, and this plan does not change that (§ ESP32).

## Design

### Where icons live and how a user adds them

- Folder: `helix::writable_path("icons")`, added to `HELIX_USER_CONFIG_DIRS`, so on a Klipper
  host it is `printer_data/config/helixscreen/icons/`: visible and uploadable from the
  Mainsail or Fluidd file manager, kept across updates, and `scp`-able. One flat folder; the
  scan ignores subfolders, dotfiles, symlinks and anything not `.png`, `.jpg`, `.jpeg`, `.bmp`.
- A file's icon name is its stem, lowercased, with anything outside `[a-z0-9_-]` turned into
  `_`, at most 32 characters: `Flux Capacitor.png` is `flux_capacitor`. Two files that map to
  one name: the first by extension order (png, jpg, jpeg, bmp) wins, the other is listed as a
  duplicate.
- The scan runs at startup and each time a picker opens. It costs a `stat` per file; only a
  file whose size or mtime differs from its cache entry is decoded. No timer and no watcher:
  a file dropped while no picker is open is picked up the next time one opens. A file
  replaced under the same name re-imports, and every tile showing it redraws
  (`register_image_icon` already does that).
- Upload UI later (phase 3): a Web Setup "Icons" section on the Files tab, the sound-theme
  upload with a different validator (§ Threat check).

### Formats, conversion and limits

Convert once, cache, decode never at draw time:

1. `stat` first: a file over **512 KB** is refused unread. `stbi_info` next: a side over
   **512 px** is refused undecoded. That bounds the one transient buffer at 1 MB RGBA.
2. Decode with `stb_image` (4 channels), the decoder `PrinterImageManager` already ships.
   Format by magic bytes (`\x89PNG`, `FF D8 FF`, `BM`), never by extension.
3. Classify. **Mono** when the picture carries alpha that varies, or is grayscale (no pixel's
   chroma above a small threshold). **Color** otherwise. Mono mask: the alpha channel, or,
   for an opaque picture (every JPG and BMP, many PNGs), the inverted luminance, so dark ink
   on a white background reads as the glyph.
4. Normalize to **128 px** on the long side (the largest MDI face, `mdi_icons_128`), aspect
   kept, and write `get_helix_cache_dir("icons")/<name>.bin`: LVGL bin, `A8` for mono
   (16 KB), `ARGB8888` for color (64 KB). The cache key is the source's size and mtime;
   the user's file is never modified.
5. **At most 64 icons**; files past that are listed, not imported.

Draw path: a custom icon's name is `custom:<name>` (the prefix `PrinterImageManager` already
uses for user pictures; a colon can never be a plugin id). Registration is lazy: the first
`<icon>` asked for a `custom:` name registers it from the cache file through a resolver hook
in `ui_icon_image`, so `ui_icon.cpp` gains no dependency on the store. `decode_alpha` learns
to read an `A8` bin as well as an `ARGB8888` one.

Memory, the 1.2 RAM rule (unload what is not in use):

| Item | Cost | When resident |
|---|---|---|
| Mask per size in use | side^2 bytes: 24 px 576 B, 64 px 4 KB, 96 px 9 KB | while any label uses that size |
| Normalized A8 plane | 16 KB | read from the cache file to build a new size, then dropped. Today `Entry::alpha` keeps it for the process; dropping it helps plugin icons too |
| Import transient | at most 1 MB RGBA + 64 KB | during one import, freed before the next |
| Picker open, N custom icons | N x 576 B (24 px cells) | masks of icons no tile references are dropped when the picker closes |
| Color icon (phase 2) | side^2 x 4 per size: 64 px 16 KB | same rule as masks |

A home screen with four custom 64 px tiles holds about 16 KB on any board, Pi or AD5M/K1. The
worst case, all 64 icons on tiles at 96 px, is 576 KB mono; that needs 64 tiles, which no
layout has.

### Settings and rendering: one widget, not a fork

- Stored in the widget's existing `icon` field: `"icon": "custom:flux_capacitor"`. No new
  key, no config migration.
- One shared rule replaces the per-widget codepoint checks: `icon::is_pickable(name)` is
  true for a codepoint, or for a `custom:` name on a build with image icons. The four widgets
  and their modals call it instead of `lookup_codepoint`.
- A tile whose custom file is gone keeps the setting and draws its own default icon (`play`
  for a macro), so restoring the file restores the tile. A broken-image glyph on a home tile
  reads as a bug, not as "your file is missing".
- Nothing else changes: the tile's `<icon>` is the same object with the same size, variant
  and color calls (`src/ui/widgets/favorite_macro_widget.cpp#update_display`).

### Tinting

A mono icon is an A8 mask through the glyph font, so it already takes the variant
(`secondary` on a macro tile) or the tile's custom color exactly like a built-in glyph, and
redraws on a theme or dark-mode change. Nothing new.

A color icon (phase 2) draws through the same glyph font with
`LV_FONT_GLYPH_FORMAT_IMAGE` (the mechanism `lv_imgfont` uses; LVGL's software label renderer
draws image glyphs as images), one pre-scaled image per size. Text color does not touch it.
While a color icon is selected, the configure card's Color column is disabled with one line
under it: "This icon keeps its own colors." The tile's background tint still applies.

### The picker

Reused, not new: `populate_icon_grid` gains a second list, the custom icons, laid out after
the built-ins under a "Your icons" heading in the same grid column. Every caller gets it from
the one helper. `icon_picker_cell` keeps its fixed 36 px square and draws its face through
`icon::set_source` on a 24 px base, so a custom icon looks in the cell as it does on the tile.
With no custom icons the heading stays, followed by one `text_small` muted line naming the
folder, so the feature can be found from the screen.

Measured on the mock (`ctl geom`, favorite macro configure card, Appearance tab):

| | 800x480 | 480x272 |
|---|---|---|
| Card | 600 x 408 at (100, 36) | 432 x 231 at (24, 21) |
| Appearance section | 600 x 298 at y 146, content 580 x 278, ~82 px free below the grid | 432 x 175 at y 77, content 420 x 163, **already scrolls 46 px** |
| Icon grid | 342 x 169, 8 cells a row, 41 px pitch, 4 rows | 248 x 192, 6 cells a row, 38 px pitch, 5 rows |
| Color grid | 228 x 174 | 166 x 162 |
| Tile icon (favorite macro) | 64 x 66 (xl) | 24 x 24 |

800x480: the free 82 px under the built-ins hold the heading (about 18 px) and one row of
eight custom cells without scrolling. A second row and beyond scroll the section, which is
already `scrollable="true"`.

```
800x480, card 600x408                                   (x 100..700)
+----------------------------------------------------------------------+
| [#] Customize Macro Button                                       [x] |  y 36..99
|     Macro          |  [Appearance]  |        Options                 |  y 99..146
|                                                                      |
| Icon (342 px, 8 per row)                  Color (228 px)             |  y 166
| [>][||][#][@][^][*][T][%]                  ( )( )( )( )( )           |  y 183
| [|][o][I][A][!][d][f][P]                   ( )( )( )( )( )           |
| [v][=][*][#][S][H][G][^]                   ( )( )( )( )( )           |
| [v]                                        (o)                       |  y 316..352
| Your icons                                                           |  y ~358
| [F][R][B][..][..][..][..][..]                                        |  y ~380..416
+----------------------------------------------------------------------+  y 444
  more than 8 custom icons: the section scrolls, built-ins scroll off first
```

```
480x272, card 432x231; the section scrolls today
+------------------------------------------+
| [#] Customize Macro Button           [x] |  y 21..49
|   Macro    |  [Appearance]  |  Options   |
| Icon (248 px, 6/row)    Color (166 px)   |  y 89
| [>][||][#][@][^][*]     ( )( )( )( )     |  y 100
| [T][%][|][o][I][A]      ( )( )( )( )     |
| [!][d][f][P][v][=]      ( )( )( )( )     |
| [*][#][S][H][G][^]      ( )( )( )( )     |  y 252: card bottom
|..........................................|  below the fold today:
| [v]                                      |  y 254 (built-in row 5)
| Your icons                               |
| [F][R][B][..][..][..]                    |
+------------------------------------------+
```

The alternative is a two-way switch over the grid ("Built-in" / "Yours"), which fits one
grid per view at 800x480 but adds a control and a choice the user has to notice (Decision 3).

### ESP32

Not supported. The image-icon code moves from `HELIX_HAS_PLUGINS` to a new
`HELIX_HAS_IMAGE_ICONS` (default 1, which plugins require; 0 on ESP32). With it off, the
picker shows no "Your icons" section, `is_pickable` refuses `custom:` names, and a settings
file carrying one (copied from a Pi) draws the tile's default. The K-Touch has no writable
place for user files that a browser or file manager reaches.

### Threat check (phase 3, the Web Setup upload)

Anything a browser can call is network-facing. The upload is the sound-theme upload with an
image validator; it adds no new kind of route.

| Question | Answer |
|---|---|
| Who may call it | A paired browser (`X-Helix-Pair`), through the cross-site gate every state-changing route passes (Origin matches Host, `X-Helix-Touch`, the forced preflight), then the lock PIN when one is set. Unpaired: 401; cross-site: 403; locked: 401 `pin_required` |
| DNS rebinding | Covered by pairing: a rebound origin does not carry the page's pair token (WEB_SETUP.md § Requests) |
| Size | Content-Length at most 512 KB, refused at the headers (under the server's 1 MB upload ceiling), no chunked body; free space checked for the length plus 1 MB; one upload at a time; the existing 60 s upload deadline |
| Depth and dimensions | `stbi_info_from_memory` on the arrived bytes before decoding: a side over 512 px is 400 `too_large`, so a small file cannot claim a huge canvas. 64 icons at most: 409 `limit` |
| Name and path traversal | The name comes from the query (`?name=`), never from a filename in the body, and must match `[a-z0-9_-]{1,32}`, so it never forms a path. The extension is chosen by the sniffed magic bytes. The file is opened in `icons/` with `O_NOFOLLOW`; a symlink already there is refused |
| Validation before storing | Written to `<name>.part`, fully decoded, classified and converted to the cache in `finish()`; only then `rename_no_replace` puts it in place. A refusal or disconnect leaves nothing. An existing name is 409 `exists`: replace is delete then upload |
| Decoder exposure | `stb_image` runs in-process on untrusted bytes. The folder path is the wider door: Moonraker on a trusted LAN often takes uploads unauthenticated, and custom printer images have the same exposure today. Mitigations: the caps above run before any decode; define `STBI_ONLY_PNG`, `STBI_ONLY_JPEG`, `STBI_ONLY_BMP` (plus whatever thumbnails need) in the one stb implementation unit, so GIF, PSD, TGA, HDR, PIC and PNM decoders are not compiled in; a test corpus of truncated, zero-length, lying-header and wrong-magic files |
| Reads | `GET icons` lists names, kind, status and the tiles using each. `GET icons/file?name=` serves the user's source file with its sniffed type and `X-Content-Type-Options: nosniff`; names outside the list are 404 |
| Delete | `POST icons/delete {"name"}`: 409 `in_use` naming the tiles that show it, on any printer; otherwise the source and cache file go |
| Exact revert | An upload only adds a file, so its revert deletes it (refused once a tile uses it, 409 `in_use`). A delete keeps the source bytes in memory (at most 512 KB) as its one-deep revert, which puts the same bytes back under the same name; dropped when the server stops or browsers are forgotten. Nothing the device had is ever overwritten |

## Phases

Smallest useful first. Each phase lands on its own train.

1. **Folder, import, macro picker.** `icons/` in `HELIX_USER_CONFIG_DIRS`; `UserIconStore`
   (scan, import with the caps, A8 cache, lazy `custom:` registration, invalid list);
   `decode_alpha` reads A8 bins and stops keeping the plane resident; `is_pickable`; the shared
   picker's "Your icons" section; the favorite macro widget and modal accept `custom:` names;
   `HELIX_HAS_IMAGE_ICONS`. Tests: import (each format, each refusal, classification, the
   luminance mask), the name rule, lazy registration and fallback, the picker section and
   selection round trip, a tile with a missing file drawing its default. User doc: the
   folder, formats, limits, and how mono icons take the tile color.
2. **Every icon widget, and color icons.** Fan stack, power device and thermistor take
   `is_pickable` (their pickers already show the section through the shared helper). Color
   icons through image glyphs, and the configure cards' disabled Color column.
3. **Web Setup Icons section.** List with previews, upload, delete, revert, per § Threat
   check; the `STBI_ONLY_*` trim and the malformed-file corpus land here at the latest.

## Decisions for Preston

1. **Full-color icons.** Recommend: mono in phase 1, with the mask taken from alpha or, for an
   opaque picture, from dark ink; full color in phase 2 as promised in the thread, the Color
   column disabled while one is picked.
2. **Phase 1 scope.** Recommend all four icon widgets in phase 1, not macro buttons alone:
   the picker is one shared helper, so the other three cost one validation call each plus
   their tests.
3. **Picker layout.** Recommend the "Your icons" section after the built-ins in the same
   grid: no new control, one row fits unscrolled at 800x480, and 480x272 already scrolls this
   section. Alternative: a Built-in / Yours switch over the grid.
4. **Limits.** Recommend 64 icons, 512 KB and 512 x 512 per source file, normalized to 128 px.
5. **The upload UI.** Recommend building it (phase 3) even though the Mainsail and Fluidd
   file managers already reach the folder: it is the only path on an install without
   `printer_data`, and the upload machinery exists. Deleting an icon a tile uses is refused
   there; a file removed by hand leaves the tile on its default until the file returns.
