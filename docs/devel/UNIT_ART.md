# Unit Art

HelixScreen draws filament units (AMS, ACE, CFS, Box Turtle, ERCF, Tradrack and the rest), dryers and toolheads from real proportions instead of flat logos. One short Python definition per unit produces baked image layers and a generated C++ shape table. The app tints the layers with live filament colours and draws the same unit as a live tray for the AMS detail screen. The recipe for drawing a unit is in `.claude/skills/unit-art/SKILL.md`; this page explains how the pieces fit.

## Key files

| Path | What it is |
|------|------------|
| `scripts/unit_art/kit.py` | Camera, lighting, SVG scene, `UnitDef`, `TrayShellDef`, shared parts (rollers, lids, fronts) |
| `scripts/unit_art/spool.py` | `draw_spool`: the spool drawn the way the live `spool_canvas` draws it |
| `scripts/unit_art/units/<id>.py` | One unit's definition |
| `scripts/unit_art/head.py`, `scripts/unit_art/heads/` | Toolhead definitions, baked by the same kit |
| `scripts/unit_art/build.py` | Bakes every unit and head, writes the two generated tables and a contact sheet |
| `scripts/unit_art/png.py` | Cuts a layer to at most 256 colors and writes it as the smallest PNG |
| `assets/images/units/<id>/`, `assets/images/toolheads/<id>/` | Baked layers and `manifest.json`, committed |
| `src/generated/ams_unit_shells_gen.cpp` | Generated tray shapes, carriage tracks and rail faces |
| `src/rendering/toolhead_art_gen.cpp` | Generated toolhead frames (`kToolheadArt`) |
| `include/ams_unit_shell.h`, `src/ui/filament/ams_unit_shell.cpp` | `UnitShell` and the one lookup (`kShellRows`) that maps hardware to a unit |
| `include/ui_unit_art.h`, `src/ui/filament/ui_unit_art.cpp` | The `<unit_art tier="full\|thumb">` widget |
| `include/ams_tray_shell_draw.h`, `src/ui/filament/ams_tray_shell_draw.cpp` | Draws a unit's shell on the live tray |
| `include/toolhead_art.h` | Placement of baked heads on the filament path |
| `tests/python/test_unit_art_kit.py`, tag `[unit-art]` | Kit and runtime tests |

`make unit-art` runs the kit. It is a development step: the output is committed and devices, cross builds and CI never run Python for it. ESP32 firmware compiles none of it and keeps logos.

## One definition, two outputs

| | Art view | Live tray view |
|---|---|---|
| Used for | Dryer page, AMS overview tiles and cards, selector thumbnails, the path screen | AMS detail screen |
| Camera | `kit.ART_CAMERA`, a three-quarter view (yaw 27, pitch 20) shared by every unit | The tray's flat camera, `include/ams_tray_projection.h` |
| Made by | Baked at build time into PNG layers | Drawn at runtime for N lanes |
| Spools | Baked with a tintable region per lane | The real `spool_canvas` widgets |

A true isometric view was rejected: the near flange hides most of the filament, which carries the live colour.

Every drawing comes from real photos and proportions. A drawing that looks plausible but is wrong is a failure, so detail is never invented to fill a gap: the unit keeps its logo until it can be drawn properly.

The kit is the single source. Parts a unit needs are written once in its definition, and nothing per unit is hand-written in C++. A unit with no definition keeps its logo and the generic tray, and hardware that cannot be told apart (a Happy Hare setup that reports only firmware) gets no row in the lookup, so it is never given a guessed drawing. Art contains no wordmarks and one set serves the light and dark themes. A DIY system gets one representative drawing.

## Baked layers

Each unit bakes at two tiers: `full` (320 px wide) and `thumb` (40 px wide, bolder and without fine detail such as air holes). A tier has these layers, listed in `manifest.json`:

| Layer | Content |
|-------|---------|
| `back` | Everything behind the spools |
| `lane<N>` | White alpha mask of lane N's filament region, tinted at runtime with the lane's colour |
| `lane<N>_shade` | The shading drawn over that tint, so the colour reads as a rounded spool |
| `front` | Everything in front of the spools (`scene.layer = "front"`) |
| `lane<N>_face`, `lane<N>_far_face` | Full tier: lane N's near flange and hub, and its far flange, without their vents; the near one cut by the lane stacks in front of it, the far one also by its own core and near flange (its filament covers it at runtime, by the fill drawn) |
| `vents`, `vents_lit`, `far_vents` | Full tier, once per drawing: a flange's vents alone, centered on the flange; `vents_lit` is the filament seen through the near ones, drawn white for tinting. The far flange's inner face carries the same vents, open to the dark behind the spool |
| carriage | For a unit with a sliding selector: the moving part, baked at gate 0 and shifted per gate |

`<unit_art>` stacks them back to front, tints each lane that holds or still names a spool, and hides the tint of an empty one. A translucent filament's lane also gets the swatch checkerboard over its tint and under its shade (`laneN_checks`): an image cropped to the tint's own bounds, fill mask included, rebuilt only when that outline, the widget's size or the check tones move. A panel showing art is rebuilt on its next open after a theme switch, and any later lane update rebuilds the checks under the new tones (`docs/devel/COLOR_SWATCHES.md` § "Translucent filament"). A unit with no matching art hides the widget. Variants:

- A unit built in several lane counts sets `lane_variants` and bakes each count to `assets/images/units/<id>/<n>/`. A lane count without baked art keeps the live tray shell and loses only the picture.
- `stub_art` bakes a second drawing, the body alone with a tube per lane, under `stubs/`. Units that hold no spools (BMCU, MMX, 3MS, AD5X IFS) can show either look, chosen by `HELIX_UNIT_ART_FEEDER` (`docs/devel/ENVIRONMENT_VARIABLES.md#helix_unit_art_feeder`).
- A selector that stands in front of the spools (ERCF, Tradrack, HTLF, HTLF 2 Claymore) draws no spools, only its body and a filament stub per gate.
- `face_art` bakes a selector rail head-on for the path screen (ERCF and Tradrack), with a `RailFaceArt` row per gate count. A unit with face art and no carriage, the HTLF, passes each lane through to its own outlet below its inlet: its cam turns in place. Its art is baked at its one lane count, and on a HUB or MIXED path it stands between the spools and the hub or the lane sensors, with each lane bending in to its inlet and leaving its own outlet (`src/ui/filament/ui_filament_path_plan.cpp#through_art_rect`).
- The drying glow is a runtime image over the drawing, limited to the chamber around the spools by `unit_art_chamber_mask`. It runs only while the unit dries, and `unit_art_glow_for` turns it off on reduced-effects boards and stops it pulsing when animations are off.

### Unit colors

A printed (DIY) unit can be drawn in the colors its owner printed it in (#2127). The user picks a main, an accent and a panels color per unit, saved per printer under `ams/unit_colors` by unit identity (`SettingsManager::get_ams_unit_colors`), with named presets beside the free picker (`include/unit_colors.h`). A drawing that opts in bakes, per region and depth, a white tint mask and its shading: `<tier>_back_<region>.png` and `<tier>_back_<region>_shade.png` stand just over `back`, and `<tier>_front_<region>.png` and its shade just over `front`. `UnitShell::color_regions` names the masks a drawing bakes (`unit_color_mask_bit`). `<unit_art>` recolors each region the user colored inside the drawing's own back or front layer (`unit_color_layers`, `baked_art_fill_regions` in `include/baked_art.h`): the layer's color mixes toward the pick by the mask, then toward black by the shade, and the layer keeps its own alpha, so a recolored part keeps the drawing's outline. A region left unset, and every unit whose drawing bakes no masks, keeps its baked colors and its layers as baked.

A drawing opts in by drawing each recolorable part inside `scene.painted(region)`. A region is one printed color: its color is its brightest part's, every other part in it must be a shade of that hue (the kit refuses a part of another hue), and the user's color takes the brightest part's place, every other part keeping its lightness against it. The bake renders, per depth, the region's parts in white wherever the layer does not draw a solid part over them (glass lets them through), grown a pixel (half a pixel on a thumbnail) past their outlines and inside the layer's own outline, so the tint covers the edges the baked layer blends; the shade is each part's lightness against the region's color. A mask is the region's share of what the layer draws at each pixel, so the recolor reaches a part's antialiased edge whole. The bake rewrites rsvg's coverage masks into shares (`own_region_pixels` in `scripts/unit_art/build.py`): a pixel the regions share goes to the one region with the most of it, a pixel where the regions make up at least half of what the layer draws is that region's whole, any other keeps its coverage over the layer's, and a pixel the layer leaves empty takes no fill. A pixel mostly of a part in front of the region keeps a little of the baked color where that part's own edges let the region through (the Jabberwocky's motor in front of its cable plate). `UnitShell::color_regions` and `UnitShell::color_defaults` (each region's color, what a swatch shows for a region the user left unset) are generated from the drawing, and the bake refuses a drawing whose regions differ between its lane counts or tiers. A drawing's own art does not change when it opts in. The Box Turtle (open and enclosed) opts in, as its parts are printed: main is the gold frame, posts and rails; accent the drive blocks and trim lines; panels the green corner blocks, honeycomb panels and the trays under the spools. The Night Owl opts in with main the navy base, pods, rear rollers and drum flanges; accent the side plates; panels the inset panels on the base. The Quattro Box opts in with main the shell, inside and out, and accent the purple feeder blocks, roller ends and latch; it paints no panels. A drum whose ends are printed passes `flange_region` to `kit.roller`, which paints its flanges, end faces and hubs and leaves the barrel. A unit whose housings stand in front of each lane's spool (the EMU) draws them into the lanes' stacks, which bake no region masks, so it cannot opt in yet. The user picks them in **Colors**, under Unit Type in Multi-Filament System Management (`src/ui/filament/ui_ams_device_operations_overlay.cpp#update_unit_colors`): shown only when the unit's drawing bakes masks, it offers Original (the drawing's own colors), each preset and Custom, and a swatch per region the drawing paints (Frame, Accents, Panels and Corners; `unit_color_region_drawn`) that opens the color picker; Custom and a swatch's unchanged color save nothing, and a swatch pick saves only its region. A long press on the unit's drawing, on its overview tile or its unit page (spools included), opens the same overlay on that unit with the Colors rows in view (`src/ui/filament/ui_ams_device_operations_overlay.cpp#open_unit_colors`); for a unit whose drawing bakes no masks the hold ends in the usual tap. The drawn tray follows the same colors (see § "The live tray"). Its masks add about 310 KB over all 14 baked sets (a 4-lane set: 16.9 KB at the full tier, 1.9 KB at the thumbnail), the Night Owl's 25 KB and the Quattro Box's 44 KB; the ESP32 firmware stages no unit art, so its image does not grow.

The bake also records each lane's geometry, in shares of the drawing's width (`manifest.json` `geometry` and `drawn`, and a `UnitArtGeom` row in `src/generated/ams_unit_shells_gen.cpp`): the two flange centers and the flange's radius vectors, so the spool is every flange disc between them; the full and bare-core radii of the wound filament; the flange cylinder's bounds; and the lane's outlet, where its filament leaves the unit (`kit.outlet`, else the front bottom edge under the spool). It records the unit's bottom edge the lanes leave from (`bottom_edge`, `art_bottom_edge()` in `scripts/unit_art/build.py`): the lower hull's edge along the row, leaving out the feet and corner posts at the unit's ends (parts narrower than `FOOT_WIDTH_SHARE` of the drawing standing past every outlet), so a unit on posts, the Box Turtle, has its lanes start at its rail. The runtime reads these and never measures the art's pixels (`include/unit_art_geometry.h`):

- Fill level masks each lane's tint and shade to the filament wound at its weight, by the one rule the drawn spool uses (`tray::wound_radius`).
- `unit_art_set_lane_marks` draws, per lane, a thin rim just outside the spool's outline (the current lane in the accent color, a lane in error in its severity's) and a dim over a bay that is not there.

Spools follow the app. The kit reads the flange colours, vent pattern and sizes from the C++ spool values (`spool_constants`), so art cannot drift from the live widget. Every unit draws its spools at one real spool proportion in a common frame (`kSpoolWidth` is 0.294 of the spool size).

## On the AMS overview

Each unit on the overview row (`src/ui/filament/ui_panel_ams_overview_cards.cpp`) is one of three things:

| The unit | It draws as |
|----------|-------------|
| Has art for its lane count | `ams_unit_tile`: the full art with no card chrome, the name under it and the climate readout over its lower right corner |
| Has no art, beside a unit that has | `ams_unit_tile` holding one lane bar per lane at a fixed compact width |
| Has no art, in a row where no unit has | `ams_unit_card`, the logo card with lane bars and a lane count |

Each unit resolves on its own, so a rig of mixed units mixes tiles. A unit that gains or loses art, such as after a lane count change, rebuilds the row. The readout is hidden at the two smallest breakpoints. A row that overflows sizes every tile to one width chosen so the next tile stands partly past the right edge (`overview_peek_card_width`); a bars tile's compact width counts as its floor there, so art is never narrower than a bars tile beside it. A disconnected unit's art takes the `unit_offline` fade, and an absent one shows disabled with "Not connected".

## The unit view

A unit with art and lane geometry for its lane count is drawn from its art in the AMS unit view too (`src/ui/filament/ui_ams_detail.cpp#place_unit_view_art`). The art is scaled so its first and last spools stand over the first and last slots, which stay as tap targets with their own spool drawing transparent. Each lane's tube starts at the drawing's foot, in its baked outlet's column, so no tube runs over the unit. Labels and their dotted leaders end at each spool's top, the readout tucks over the drawing's right end, and a tool badge stands beside its label, off the drawing. Any other unit keeps the drawn tray below.

The drawing's size comes from the view scale (`include/path_view_scale.h`): it takes the width its row allows and the height the path below leaves (`src/ui/filament/ui_ams_detail_labels.cpp#UnitSizer`).

Each lane's number stands alone, in one row, on the unit's face over its outlet, shrunk to the outlets' pitch where it is wider. A lane with no spool draws none in its bay, and its number is outlined: the badges' dark fill with a ring round it. A ghost lane (a spool taken out with its identity kept) draws its spool see-through and grayed, with dashed rims on both flanges (`laneN_rim`, in the lane's own place in the depth). A lane a finger is down on is outlined whole: solid bright rims on both its flanges (the same `laneN_rim` layer) and a ring on its number. Where the outlets stand closer than a finger's width (28 px), the lanes are not each a tap target: a tap anywhere on the drawing opens a picker of the unit's lanes (`FilamentSlotPicker`), and a chosen row opens that lane's menu as a tap on it would.

A unit def declares where each lane's prep sensor stands with `kit.sensor_region(scene, lane, "prep", points)`; the build bakes its outline into `ArtLaneGeom::prep`, and the art tints it the lane's filament color while the lane holds filament and red when that sensor reports a fault (`sensor_faults`, over the front layer). Box Turtle (its drive blocks), QuattroBox (its feeder blocks), Night Owl (its pods), QIDI Box (each bay's feeder eyelet in the plate in front of its spool) and EMU (the front of each box's base, over the drive unit whose entry sensors it hides) declare one. `HELIX_MOCK_AMS_FILL=100,prepfault` faults the second lane's prep sensor on the mock (`HELIX_MOCK_AMS=afc`, `quattro_box`, `hh_night_owl`, `hh_qidi`, `hh_emu`). A unit declares a region only where a reference shows its per-lane prep or entry sensor on the unit: HTLF has none (AFC's HTLF lanes name only a load sensor), a 3MS's optional pre-gate sensors stand outside the unit, and no reference places an MMX's or a BMCU's, so those four declare none. KMS and BTT ViViD carry one, but no reference found yet shows where it sits on the unit, so they declare none (#2141).

## The live tray

The tray draws real spool widgets between `tray_back_draw_cb` and `tray_front_draw_cb` (`src/ui/filament/ui_ams_detail_tray.cpp`). Depth barely shows in its flat camera, so the unit's shape is carried by the end caps. The layout is a left cap, N lane segments and a right cap. A lane segment holds that lane's rail section, tick, tab and badge. The lid spans the row and is stretched, never tiled, and features centred on the row are placed after layout. The caps clear only the outer flange (half a spool width plus the wall and a gap), with no dead space at the ends.

A printed unit's tray takes the user's colors too. `TrayShellDef.regions` names the region each of its colors is printed in, as the art paints it (the Box Turtle: body and rail main, the lane tabs accent, the panel and corner blocks panels); the bake refuses a tag for a region the art does not paint or in another hue than the art's color for it, and writes the tags as `FrontPart::region`, `UnitShell::body_region` and `UnitShell::corner_region`. The tray reads the unit's colors from the same setting the art does (`unit_art_colors`) on every layout and slot refresh, and draws each tagged color through `unit_color_part`: the region's pick at the part's lightness against the region's art color, the rule the bake's shade masks follow, so a darker part stays darker in any color. An untagged color, and a region left unset, keeps the shell's own.

`build.py` turns each unit's `TrayShellDef` into a `UnitShell` row:

| Field | Meaning |
|-------|---------|
| `cheek` | The body's side profile: depth 0 (front) to 1 (back) against height above the front wall, as `ProfilePoint`s at the 110 px reference spool |
| `dome` | The lid's profile; empty for an open unit |
| `back_extra_px`, `front_wall_px`, `cap_clearance_px` | Back wall height, front wall height, cap spacing |
| `lid_spans_row`, `lid_color` | Whether one lid covers every lane, or a box per lane with a solid top around its glass |
| `combiner`, `port_block` | Where the lanes merge into one output (§ "Combiner"), and whether the unit's on-head selector is a fixed block with a port per lane |
| `corner`, `body`, `front` | Rear corner block colour, body colour and the front parts (`FrontPart` rectangles) |
| `spool_lift_px` | How far the base reaches below the spools |
| `carriage`, `face_art` | Per gate count tracks for a moving selector |

One side profile feeds both outputs: the art draws it directly and `kit.tray_profile` converts it for the tray, so match it to the real unit's lid whatever the spool shape suggests. The tray shell's colours come from theme tokens; the baked art carries its own shading.

A unit whose shell sets `lid_color` is a row of separate boxes, such as the EMU. The tray draws them left to right with solid sides in the shell's body and lid colours around the glass, then draws the unit's front as one dock band across every box after them (`src/ui/filament/ams_tray_shell_draw.cpp#fill_box_side`, `src/ui/filament/ui_ams_detail_tray.cpp`), instead of drawing the front before the spools as other shells do.

On the path screen a selector rail (ERCF, Tradrack) carries its buffer's tension control on the final drop below the jog from its outlet to the center; the rail rises toward the lanes to make the room. Only where there is no room does its sync sensor show as a band on the outlet tube. The band takes its colour from the sensor's state: the accent colour when active, the error colour on error, the lane's filament colour when loaded or in sync, and the idle wall colour when empty (`src/ui/filament/ui_filament_path_plan.cpp#band_color`).

Selecting a unit's shell is the only place that names hardware. `unit_shell_for` walks `kShellRows` in order (backend slug, a part of the unit's name when one backend covers several kinds of unit, the shell id, an enclosed variant used when the unit has climate control, an optional lane count and a selector-rail flag), so a more specific row goes above a general one. Everything else in the UI asks for a shell and never names a vendor.

**The user's pick comes first.** Some setups report nothing that names their hardware (Happy Hare on a QIDI Box running a community config reports "MMU" from vendor "Other"), so the user can pick a unit's drawing: **Unit Type** in Multi-Filament System Management. The pick is one more input to the resolver, `tray::ShellChoices` (a shell id per unit, by position in `AmsSystemInfo::units`; empty for Automatic), passed to `unit_shell_for` and `device_shell_for`. A pick wins only when the unit is offered it (below), so a stale pick after a lane-count change falls back to detection; a picked unit is drawn alone, never as a slice of a device. Every UI caller takes the picks from `helix::ui::unit_art_choices()` (`include/ui_unit_art.h`), which reads `SettingsManager::get_ams_unit_drawing(ams_unit_identity(unit))`, saved per printer at `ams/unit_drawings` as `{unit identity: shell id}`; units of one name share a pick, and a renamed unit starts again from Automatic. The pick decides the drawing only: no backend reads it. The picker lists `tray::unit_shell_choices(unit)`: each row of `kShellChoices` (beside `kShellRows`, with the product name the picker shows) whose shell has art for the unit's bays, a sliding selector rail (a shell with a carriage) only for a `LINEAR` unit, after Automatic. The halves of a device drawn whole (`yammu_upper`, `yammu_lower`) have no row, and the resolver accepts only a pick the unit is offered. A screen that lays its spools over the drawing (`AmsPanel`, the overview's unit page) remembers `unit_art_effective_picks()` from its last layout and lays out again when they change, so units coming or going with no pick in play rebuild nothing.

## Combiner

Every unit with more than one lane merges its lanes into one output that feeds a single extruder. Where that merge happens is Preston's call per unit, recorded as `TrayShellDef.combiner` in the unit's own file and generated into `UnitShell::combiner`:

- **internal**: the unit merges its lanes itself, and one path leaves it.
- **external**: a separate hub or combiner below the unit, with each lane leaving by its own outlet into it.

The unit view draws both the same way, Preston's call: the lanes leave the unit and meet in a hub box below it, with the unit's head-on art above it when the unit has one. The field records the hardware for the docs, the unit art and the overview; it does not change the drawing.
- **none**: one lane, so nothing to merge.

| Combiner | Units |
|----------|-------|
| internal | Box Turtle (1.0 open and enclosed, and 1.1), Bambu AMS 2 Pro, original Bambu AMS, OpenAMS, YAMMU, Creality CFS, Night Owl, ERCF and Tradrack (selectors) |
| external | ACE Pro and ACE Pro 2 (each ACE under multiACE too), QIDI Box, HTLF, HTLF 2 (Claymore), AD5X IFS, Elegoo Canvas, EMU, BTT ViViD, BMCU, MMX, 3MS, KMS, Quattro Box, Bambu AMS Lite |
| none | AMS HT (one lane), Flashforge VDS (a standalone dryer: each chamber feeds on its own) |
| no combiner at all | Toolchangers, the Snapmaker U1's SnapSwap, INDX, MedusaHC: every lane runs to its own head |

**A unit not in this table: ask Preston, don't guess.** `build.py` refuses a unit that leaves `combiner` unset.

The combiner's presence sensor is optional. The hub box draws its sensor band only when the backend reports a hub sensor for that unit (`AmsUnit::has_hub_sensor`); the AD5X IFS has none, only the toolhead sensor. Lanes bound for separate extruders never meet a combiner: a PARALLEL path draws none, and on a MIXED path only the lanes that share an extruder converge. A unit whose selector slides (ERCF, Tradrack) keeps its rail in the selector's place whatever its combiner. The combiner shows only in the unit view. On the AMS overview a unit's own combiner is implicit, since the unit card stands for the merge of its lanes, and a hub box appears only where two or more routes meet (`nozzle_feed` in `src/ui/filament/ui_system_path_plan.h`). The rule is `helix::ui::fpath::combined_topology` (`src/ui/filament/ui_filament_path_plan.h`); `docs/devel/FILAMENT_PATH_CANVAS.md` § "Topology Renderers" says how the canvas draws each case.

## Rendering on small boards

The shell is static between state changes, so it is drawn once and kept, and only spools repaint on data changes. The bar for the full tier is no visible frame drop while a spool repaints and no more than 2 points of added idle CPU on MIPS; on the AD5X the ACE shell measured 2.50% idle against 2.48% for the generic tray. A theme change repaints the shell from the new tokens without leaving the screen. Boards where `helix::ui::reduced_effects()` is true skip the drying glow and spool rotation. A spool turns only while filament moves through it, only with animations on, and one rule paces the tray's spools and the art's (`decide_spool_spin` and `spool_spin_step_ms` in `include/spool_spin.h`): the real spool's turn rate times `kSpoolSpinVisualMultiplier`, never slower than one turn in `kSpoolSpinFloorTurnS` and never faster than one in `kSpoolSpinCapTurnS`, so a print's slow feed still reads as turning and a fast load does not strobe. Paying out turns the side of the spool that faces its outlet toward the outlet, and winding back turns it away (`spool_payout_turn`): on the tray the outlets lie in front of and below every spool, and in the art each lane's turn comes from its baked outlet against its flange. On the tray the vents step through cached phases, so a step is a buffer copy. The spool render cache holding those phases is bounded by bytes, 2 MiB where spools turn and 256 KiB where they never do (`spool_render_cache_budget`; [PERFORMANCE.md](PERFORMANCE.md) § "What the AMS views keep after closing"). In the art, the feeding lane's flanges are redrawn over the flat image with their vents rotated together in each flange's plane (`unit_art_set_lane_spin`), the front layer laid back over them, at most every 66 ms and only for a lane that turns.

## Toolheads

Toolheads use the same kit. `scripts/unit_art/heads/<id>.py` defines a head with its nozzle tip and filament entry, and `build.py` bakes a body, a tint mask and a shade mask at two heights (`full` 160 px and `path` 72 px) into `assets/images/toolheads/<id>/`. `src/rendering/toolhead_art_gen.cpp` records each head's aspect, tip, entry and height share, so heads keep their real relative sizes and the filament enters at the head's fitting. `toolhead_art_for(style)` returns the art, or nullptr when a style keeps its vector renderer. Styles are named in `include/toolhead_style.h`, and vendor names for them live in that module.

A printed (DIY) head can be drawn in the colors its owner printed it in (#2127), on the units' model (§ "Unit colors"): a main, an accent and a panels color per head, saved per printer under `appearance/toolhead_colors` by the extruder that heats it (`SettingsManager::get_toolhead_colors`). A head opts in by drawing each printed part inside `scene.painted(region)`, under the units' one-color-per-region rule; a head is one layer, so the bake writes `<tier>_back_<region>.png` and its `_shade.png` at both tiers and records `ToolheadArt::color_regions` and `color_defaults` (`head_color_regions` in `build.py`, which refuses tiers that differ). The runtime recolors the regions inside the head's body as a unit's are (`baked_art_fill_regions`), under the tip (`draw_toolhead_art`); `toolhead_colors_for` reads the colors only for a head that bakes masks, by the extruder that heats the head drawn (on the overview's tool row each nozzle's `compute_tool_extruders`, on the unit view each lane's `active_slot_head_extruder`, elsewhere the active tool's), so stock heads (Bambu, Creality, Snapmaker, Flashforge, QIDI, Elegoo, Sovol, Artillery, Anycubic, Ender 3) keep their real colors. The user picks them in **Colors** on each head's card in the Toolhead settings (Settings, Printing, Toolhead; `src/ui/settings/ui_settings_toolhead.cpp#on_colors_picked`), shown only when the configured style's art bakes masks: Original, each preset and Custom, and a swatch per region the head paints (Body, Accents, Panels and Clips) that opens the color picker, with the units' save rules (`unit_colors_with_pick`). A long press on a drawn head opens that page with the head's Colors row in view (`src/ui/settings/ui_settings_toolhead.cpp#show_head_colors`): on the Filament panel's head (the active tool's), on a path canvas's head (a tool changer's or mixed layout's direct heads each by their lane's extruder, a shared or single head by the active tool's) and on the overview's tool row or single nozzle; for a stock head, or one whose extruder is unknown, the hold ends in the usual tap. Every printed head opts in, each region one printed color of its own:

| Head | Main | Accent | Panels |
|------|------|--------|--------|
| Stealthburner | Rear cowl and extruder lever (Voron's primary color) | The [a] front shell and its fan well | None |
| Mini Stealthburner | None | The shell and its pocket rim | None |
| Dragon Burner | The dark extruder mount and Galileo 2 body | The red cowl, ducts, mounts and extruder plates | None |
| A4T | The black body, upper block and extruder housing | The gold band, hexes and lever | None |
| XOL | The black box, neck, frame and ducts | The yellow fan frame and lever | None |
| Jabberwocky | The orange fan box and cable plate | The grey core | The blue tab, idler arm and fan ring |
| AntHead | The purple legs, fan frame, cap and extruder body | The grey lever arm and hex knob | The grey fan panel |
| EVA | The green shroud, frame, duct, cable guide fingers and belt spool | None | None |
| RatRig EVA 3 | The green front shroud and carriage core | None | None |
| RatRig V-Core 4 | The green edge line, guard bars and belt latch | None | None |
| MedusaHC | The navy cowl and ducts | The light grey tool plate, fin, filament block, idler arm and foot bar | The darker grey feeder plates, lever and motor plate |

Their masks add 125 KB over the eleven heads (from 10 KB for the XOL to 17 KB for the A4T).

A head whose outline fades into the dark theme (more than a quarter of it under 1.25:1 against the panel) has its darks lifted slightly and its outline held at a minimum gray as it bakes (`scripts/unit_art/build.py#lift_faint_head`); a head that stands off the panel already bakes as drawn.

## Adding a unit

Follow `.claude/skills/unit-art/SKILL.md`. In outline:

1. Collect photos for the proportions. Keep them out of git.
2. Write `scripts/unit_art/units/<id>.py` with a `UnitDef` and a `TrayShellDef`, set its `combiner` from § "Combiner" (ask Preston for a unit not in the table), and add it to `UNITS` in `build.py`.
3. Add a row to `kShellRows` in `src/ui/filament/ams_unit_shell.cpp`, and one to `kShellChoices` there with the product name the Unit Type picker shows (`[unit-type]` fails on a baked unit the picker does not offer).
4. Run `make unit-art` and commit the baked layers and the regenerated `src/generated/ams_unit_shells_gen.cpp`.
5. Run `python3 -m pytest tests/python/test_unit_art_kit.py -q` and `make t F='[ams][tray],[unit-art]'`, then check `build/unit-art/contact_sheet.png` on dark and light at real size.
6. Look at it in the mock with the unit's `HELIX_MOCK_AMS` value (`docs/devel/MOCK_ENVIRONMENT_VARIABLES.md`).

A standalone dryer is drawn the same way but connected differently: it gets no `kShellRows` or `kShellChoices` row, since no filament unit is one. Its row in `src/printer/standalone_dryer_providers.cpp` names the drawing (`DryerSpec::drawing`), the registry hands it to each of the dryer's zones (`EnvironmentZone::drawing`), and the dryer page shows it with `unit_art_set_drawing`, a bare reel in every chamber since nothing reports what the dryer holds. The Flashforge VDS (`ff_vds`) is the first.

The baked layers add to install size (7.0 MB across all units), so a new unit's `full` and `thumb` sizes are worth checking before it is committed. Once a drawing is whole, the build cuts each layer to at most 256 colors, keeping the color of any flat area exact, and stores it as the smallest PNG, gray with alpha or a palette (`scripts/unit_art/png.py`); it decodes in about half the time of a four-channel PNG. `manifest.json` records the bake for the tests and is not shipped.
