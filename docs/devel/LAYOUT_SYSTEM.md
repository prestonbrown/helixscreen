# Layout System

> Screen-shape classes, and how one XML file per panel adapts to each of them.

> **For contributors:** If you want to create or fix layouts, start with the **[UI Contributor Guide](UI_CONTRIBUTOR_GUIDE.md)** instead. This document covers the LayoutManager C++ API and auto-detection internals.

## Overview

HelixScreen's UI is built from XML files that define the layout and structure of each panel.
The same files serve every screen: standard landscape displays (4:3 to 16:9, like 800x480 or
1024x600), ultrawide screens (1920x480), portrait-mounted displays and very small screens.
Where a shape needs a different arrangement, not just scaling, the panel branches in place on
the layout subjects described below. There is one file per panel and nothing to keep in step
by hand.

**Key distinction:** Themes control *colors*. Layouts control *structure*. They're independent -
any theme works with any layout.

## Adapting a Panel

Every panel is a single file. Pick the lightest mechanism that expresses the difference:

| Mechanism | Use when | Examples in the tree |
|-----------|----------|----------------------|
| `<if cond="ui_is_portrait eq 1">…<else/>…</if>` | An entire subtree differs, and building both would be wasteful | `ui_xml/motion_panel.xml#motion_panel`, `ui_xml/bed_mesh_panel.xml#bed_mesh_panel`, `ui_xml/print_tune_panel.xml#print_tune_panel` (z-offset controls, Reset label), `temp_graph_overlay.xml` (3 sites), `ui_xml/print_status_panel.xml#print_status_panel` (`ui_is_ultrawide`: the ultrawide columns) |
| `<bind_style_if cond="ui_is_portrait"/>` | Only the styling differs - flex direction, padding, button shape | `ui_xml/app_layout.xml` and `ui_xml/navigation_bar.xml` (the app shell and nav bar switch axis and position), `ui_xml/advanced_panel.xml#advanced_panel` (the E-stop bar goes column instead of row), `ui_xml/print_tune_panel.xml#print_tune_panel` (speed over flow) |
| `<bind_flag_if_eq subject="ui_is_portrait"/>` | Both variants are cheap to build and you want to show one | `ui_xml/components/bed_mesh_current_mesh_card.xml#mesh_max_coord_inline` |
| A state-selected style | A local attribute has to change, which a bound style cannot outrank | `ui_xml/controls_panel.xml#controls_panel` at 480x272 (below) |

**Overriding a local attribute.** An attribute written on the element (`style_pad_all="…"`),
or one a widget sets on itself at creation (`ui_card` pads itself), is a local style, and a
style bound by `bind_style_if` never outranks it. A style whose selector names a state does:
LVGL resolves a property by state specificity before it looks at where the style came from.
`ui_xml/controls_panel.xml` uses this for its dense 480x272 dashboard. A `<subject_expr
name="controls_micro">` names the case once, each widget that differs carries
`<bind_state_if cond="controls_micro eq 1" state="user_3"/>`, and a `<style name="…_micro"
selector="user_3"/>` beside it holds the 480x272 values. Bind colours that a button also
styles per state (pressed, disabled) by exclusive conditions instead, since a `user_3` style
would outrank those too. Text that differs (`Z-Offset:` against `Z-Off:`) is two labels with
opposite hide conditions; structure that differs (the Quick Actions rows) is an `<if>`.

Orientation is also composable with the breakpoint rather than separate from it:
`ui_xml/components/bed_mesh_current_mesh_card.xml` hides a block on
`ui_breakpoint eq 0 or (ui_is_portrait eq 1 and ui_breakpoint_v lt 5)` - the portrait clause
is guarded because a 1024x600 landscape panel and a 480x640 portrait one land on the same
breakpoint while only the portrait one is actually short of room.

`ui_is_ultrawide` is the same kind of subject for the `ultrawide` class (wider than 2.5:1,
the test `is_ultrawide_aspect()` in `src/layout/layout_manager.cpp` owns). It shares
`ui_is_portrait`'s sources: `theme_manager_init` seeds both from `detect_layout_type()`, and
`theme_manager_refresh_orientation()` republishes both from `LayoutManager::type()` once a
`--layout` override is known, and on every resize. A tier cannot stand in for it: 1920x440
reads `ui_breakpoint` small and 1920x480 medium, the same tiers as ordinary screens.
`ui_xml/panel_belt_tension.xml#panel_belt_tension` branches on it in place (chart left,
sidebar right).

C++ that needs the layout class asks `app_layout_type(width, height)` (`include/layout_manager.h`): `LayoutManager::type()` once it is initialized, so a `--layout` override is respected, and the physical `detect_layout_type()` before that. `app_layout_is_portrait()` is built on it. Code that sizes things from raw dimensions before `LayoutManager` exists (`src/ui/overlay_geometry.cpp#nav_width_suffix`) calls `is_ultrawide_aspect(width, height)` rather than restating the threshold.

The app shell, the navigation bar, Motion, Bed Mesh, Print Tune, the temperature graph
overlay, the Advanced panel's E-stop bar and the bed mesh cards all adapt to portrait from
inside their one file; Controls adapts to 480x272 the same way.

The home panel's widget grid is a different case: it adapts to ultrawide and portrait
geometry in C++ from the measured content box - see [Home Widget Grid](#home-widget-grid).

## How It Works

When HelixScreen starts up, it detects your screen's aspect ratio and picks a layout:

| Layout | When It's Chosen | Example Screens |
|--------|-----------------|-----------------|
| `standard` | Normal landscape (4:3 to 16:9) | 800x480, 1024x600, 1280x720 |
| `ultrawide` | Very wide (ratio > 2.5:1) | 1920x480, 1920x400 |
| `portrait` | Tall/narrow (ratio < 0.8:1) | 480x800, 600x1024 |
| `micro` | Very small landscape (max dimension ≤ 480 and min dimension ≤ 272) | 480x272, 320x240 |
| `micro_portrait` | Very small portrait (max dimension ≤ 480 and min dimension ≤ 272) | 272x480 |
| `tiny` | Small landscape (max dimension ≤ 480, min dimension > 272) | 480x320, 480x400 |
| `tiny_portrait` | Small portrait (max dimension ≤ 480, min dimension > 272) | 320x480, 400x480 |

You can also force a layout manually:
- **CLI flag:** `--layout ultrawide`. Valid values are `auto`, `standard`, `ultrawide`,
  `portrait`, `micro`, `micro-portrait`, `tiny` and `tiny-portrait`; the command line
  spells the portrait classes with a hyphen, the config file with an underscore.
- **Config file:** Set `display.layout` to `"ultrawide"` in `settings.json`

The layout class reaches XML as the `ui_is_portrait` and `ui_is_ultrawide` subjects, and
the screen size as `ui_breakpoint` (the cramped axis) and `ui_breakpoint_v` (the height).
Every panel reads those from its one file. A change of layout class or tier at runtime
rebuilds the views, so a branch decided at creation stays correct. The ordered layout chain
(`variant_chain()`, under the Developer Reference below) still picks which per-layout table
of `default_layout.json` the home grid uses.

### Content width cap on ultrawide screens

Panels and overlays fill the space beside the navigation bar, which on an ultrawide panel is
three or four screen-heights across. A page with no side band takes all of it up to
`kUncappedWidth` (1920 px, `helix::panel_content_width()`): below that the 2.4 x height cap
(`content_max_width`) would only leave an empty strip. On a host wider than 1920 px the
content stops at the larger of the cap and 1920, kept against the navigation bar, while an
overlay's header still spans the screen. Beside Controls and Filament, [the side
band](#the-side-band) takes the room instead.

| Screen | Cap | Page without a band |
|--------|-----|---------------------|
| 1280x400 | 960 | whole host |
| 1480x320 | 768 | whole host |
| 1920x440, 1920x480 | 1056, 1152 | whole host |
| 2560x720 | 1728 | held at 1920 |
| 800x480, 1024x600 | 1152, 1440 | whole host: the cap is wider than the screen |
| Any portrait screen | above its width | whole host |

The ratio lives in `include/content_width_cap.h`. `theme_manager_register_responsive_spacing()`
registers the result as the `content_max_width` const next to `overlay_width_*`, and the
resize path refreshes it.

One function writes the cap, `helix::apply_content_cap(root, base_pad_right, capped)`. The
root keeps its full width and takes the overflow as extra right padding on top of the padding
it was built with (`helix::content_cap_base_pad()`, recorded by the caller so a resize can
shrink or remove the overflow). Its callers:

- **Overlays:** each overlay root, on every push and resize. `NavigationManager` records the
  built padding per overlay. The root keeps the opaque width its class gives it, so the
  backdrop stays covered.
- **Main panels:** the container the panels share, when a panel is shown, when its instance
  registers, when a rebuilt widget replaces it and on every resize, capped or not by the
  shown panel's declaration (`PanelRegistry`).
- **The wizard:** `wizard_container`, when it is created and from a layout refresh hook on
  every resize.

**Chrome spans, content caps.** A header or footer declares the chrome role with
`<style name="styles.cap_chrome"/>` (a property-less marker in `ui_xml/styles.xml`).
`header_bar` and the setup wizard's header and footer (`wizard_container`) carry it. A direct child of a capped
root that carries the role keeps the root's full width: a back button and title stay at the
left, while right-side items (Motion's position readout, the gear, the wizard's Next button)
sit at the screen's right edge. It gets a pixel width reaching into the cap's padding and a
matching negative right margin, so the root gains no horizontal scroll. Chrome nested inside
the content caps with it: the print file detail's header sits in its left column, so it stays
there.

- **Modals** are untouched and stay centered on the full screen.

A view opts out by overriding `IPanelLifecycle::uses_full_content_width()` to return true.
These do, because their content is built to fill the width:

| View | Why it keeps the full width |
|------|-----------------------------|
| `home_panel` | The widget grid turns more width into more columns |
| `print_select_panel` | The file card grid reflows into more columns |
| `print_status_panel` | The G-code and thumbnail viewer and the printer image use the width |
| `bed_mesh_panel` | The 3D mesh viewer uses all the room it is given |
| `ams_panel` | The unit canvas and filament path drawing scale to the width |
| `ams_overview_panel` | The overview lays units out across the width |

Overlays already exempt from width management through
`NavigationManager::set_overlay_width_unmanaged()` (camera fullscreen, keypad, widget
catalog, image tagger) are never capped either.


#### The side band

Two main panels fill the space the cap leaves with an overlay's content: Controls shows the
Motion panel there, and Filament shows the AMS view. `helix::ui::SideBand`
(`include/ui_side_band.h`) is the one mechanism both use; each host owns one instance and
forwards its `setup()`, activation and deactivation to it.

**When it shows.** `helix::ui::side_band_shows()`
(`src/ui/ui_side_band.cpp#side_band_shows`) is the gate, and it is true only on the ultrawide
layout (`ui_is_ultrawide`, from `is_ultrawide_aspect()`: `width * 2 > height * 5`, wider than
2.5:1), and only when the host can hold a band of `side_band_pref_width()` (1.3 x the screen
height) beside a main column of at least `kMainColumnFloor` (680 px), or the whole cap where
the cap is smaller (`helix::side_band_layout()`, `include/content_width_cap.h`). The column
stops at the cap and the band takes the rest, so 1920x480 gives 1152 + 692, 1480x320 gives
768 + 658 and 1280x400 gives 684 + 520. A narrower screen shows no band: 1100x400 and
1280x480 cannot spare the width, so their hosts take the whole width with their own Motion
and Manage buttons. A wider screen never gets a narrower band (2560x720: 1548 + 936).
Motion needs nothing more. The AMS view needs a lane tray, `helix::ui::has_lane_tray()`
(`include/ui_ams_mini_status.h`): a filament system or several heads
(`has_filament_system_or_multi_tool`, published by `TargetTool`) and at least one lane in a
present unit to draw. Print Status's lane tray asks the same question, so the two never
disagree. Without it the band stays empty and Filament's main column takes the whole host. The band
re-reads the gate from observers on `ui_is_ultrawide`, the lane-tray inputs and the theme, so
a resize, a `--layout` override, a unit appearing or a theme change moves it without a
navigation. A resize between two ultrawide sizes reaches it through the host's size change.

**The host's XML.** The host's root is a row: its own content in a `side_band_main` column,
then the `<side_band shown_subject="..."/>` component (`ui_xml/components/side_band.xml`),
which shows while that subject is 1. On ultrawide the host keeps the full width
(`uses_full_content_width()` answers `SideBand::uses_full_width()`) and the band sizes
`side_band_main` itself: `side_band_layout()`'s width while the band shows, the whole host
(`panel_content_width()`) while it does not.

**Guests.** The band holds a `SideBandGuest` (`make_motion_side_band_guest()`,
`make_ams_side_band_guest()`), the hosted view's tree and lifecycle behind one interface:
`attach()` builds the tree in the band or moves the existing one there, `detach()` frees it,
`lifecycle()` is the view's `IPanelLifecycle`, `on_host_left()` drops any place the view was
holding, and `stale()` reports a tree that no longer matches the printer. The AMS guest hosts
the view the overlay path would open (`helix::ui::ams_view_for()`): the overview for several
units, the AMS panel for one, and it reports itself stale when the unit count crosses that
line.

**One tree, two paths.** Motion and the AMS views are singletons with one widget tree, which
the band and the overlay path share:

- The band attaches the tree when its host activates and the gate is true, and forwards the
  host's activation to the guest's lifecycle.
- An overlay open request goes through `SideBand::take_open_request()` first. With the host on
  screen and the content already in its band, the request is a no-op. Opened from anywhere
  else, the band hands the tree back and the overlay builds its own, so there is never a
  second tree. The band builds it again on the host's next activation, or as soon as the
  overlay's tree is freed (`SideBand::notify_released()`, drained on the next `UpdateQueue`
  pass).
- The gate turning false, a host rebuild (`DeactivateReason::Rebuild`) and the deletion of the
  host's tree all hand the tree back. A theme or mode change and a guest reporting `stale()`
  rebuild it, the same way the overlay path rebuilds a cached tree built under an older theme
  generation. A tree a cache has pulled out of the band no longer counts as hosted, so the band
  rebuilds that too.
- While the band owns the AMS tree it unregisters that tree's overlay record, so the overlay
  bookkeeping never holds a tree that is not on the stack.

**Cover versus switch.** An overlay pushed over the host (and a screensaver) deactivates the
host without taking the guest's place away: the AMS overview stays on the unit the user was
looking at. A switch to another main panel calls `on_host_left()`, which returns the overview to
its unit list. A switch made from under the overlay counts as a switch: the band remembers the
active panel at cover time and resets when `nav::active_panel_subject()` moves away from it.

**Subjects.** Each host registers two 0/1 subjects through its band. `controls_side_band` and
`filament_side_band` are 1 while the band holds and shows its content: Controls hides its
**Motion** button and its Motors Off tile, and shows a wide **Motors Off** button across the
Position card's action row in their place (`btn_motors_wide` in `ui_xml/controls_panel.xml`);
the Filament spool card hides **Manage**. `motion_in_side_band` and `ams_in_side_band` are 1
while the guest's tree sits in the band, and the guest's header binds them to hide its back
arrow.

**Builds without it.** `HELIX_HAS_SIDE_BAND` (`include/helix_features.h`, default 1) is 0 in
the ESP32 firmware, whose K-Touch panel is never ultrawide. `ui_side_band.cpp` is left out and
the firmware links no-op definitions from its `excluded_subsystems_stub.cpp`: the band never
shows, `take_open_request()` is false so Motion and the AMS views always open as overlays, and
the hosts' subjects still register at 0 for the XML that binds them. The band reaches
navigation only through `include/ui_nav.h` (`nav::active_panel_subject()`,
`nav::main_panel_covered()`), never through `NavigationManager` directly. [ESP32_PORT.md](ESP32_PORT.md)
lists the gate with the firmware's others.

## Directory Structure

```
ui_xml/
  globals.xml              ← Shared by ALL layouts (design tokens, never override this)
  app_layout.xml           ← App chrome (navbar + content area), both orientations
  home_panel.xml           ← Home panel
  controls_panel.xml       ← Controls panel, including its 480x272 arrangement
  settings_panel.xml       ← ...and ~200 more XML files
  components/              ← Reusable components
  translations/            ← Translation tables
```

There are no per-layout directories: a panel adapts inside its own file.

---

## Contributing a Layout

This section is for anyone who wants to help create or improve layouts. You don't need to
know C++ - all layout work is pure XML.

### What You Need

1. A clone of the HelixScreen repo
2. A working build (see the project README)
3. Familiarity with the XML layout system (see `LVGL9_XML_GUIDE.md`)

### Step-by-Step: Adapting a Panel to a Screen Shape

Let's say the controls panel needs a different arrangement on ultrawide screens.

**1. Look at it at that size first**

```bash
HELIX_SCREENSHOT_DISPLAY=0 ./scripts/screenshot.sh helix-screen ultrawide-controls controls --test --layout ultrawide -s 1920x480
```

Screenshots are saved to `/tmp/ui-screenshot-<name>.png`.

**2. Branch in place**

Edit `ui_xml/controls_panel.xml` itself, with the lightest mechanism from
[Adapting a Panel](#adapting-a-panel) that expresses the difference: a bound style for
spacing and direction, a flag for a block that comes and goes, `<if>` for a different
subtree. The rules below still apply inside every branch.

**3. Check every other size is unchanged**

```bash
HELIX_SCREENSHOT_DISPLAY=0 ./scripts/screenshot.sh helix-screen standard-controls controls --test
```

Compare the standard shot, and the other shapes the panel serves, against the same shots
from before your change.

### Rules for Layout Work

These rules **must** be followed whenever you restructure a panel, including each branch of
an `<if>`. The C++ code is shared between all layouts - only the XML structure changes.

**1. Keep all named widgets that C++ looks up**

The C++ code for each panel uses `lv_obj_find_by_name()` to find specific widgets. If a
branch is missing a named widget, the panel will break at that size.

`home_panel.xml` itself carries only `carousel_host`; its tiles are `panel_widget_*.xml`
components whose names the widget classes look up (`printer_image` in
`components/panel_widget_printer_image.xml`, `status_text_label` in
`components/panel_widget_tips.xml`, `print_card_thumb` in
`components/panel_widget_print_status.xml`).

**How to find required names:** search the corresponding `.cpp` file for
`lv_obj_find_by_name`. Any name referenced there must exist in every branch.

**2. Keep all subject bindings**

Subject bindings (`bind_text`, `bind_value`, `bind_flag_if_eq`, `bind_style`, etc.) connect
the XML to live data from the C++ code. Every branch must bind to the same subjects. You
can rearrange *where* the bound widgets appear, but the bindings themselves must stay.

For example, the temperature display must still bind to `extruder_temp` and `extruder_target`:
```xml
<temp_display bind_current="extruder_temp" bind_target="extruder_target" .../>
```

**3. Keep all event callbacks**

Event callbacks (`<event_cb trigger="clicked" callback="..."/>`) connect buttons to C++ code.
Every callback must appear in every branch, attached to the appropriate widget.

**4. Don't change existing values in `globals.xml`**

Design tokens (colors, spacing, typography) are defined in `globals.xml` and shared across
all layouts, so retuning an existing token changes every layout at once. *Adding* a new
suffixed responsive token there is a different matter: it is correct, and it is the only
place the declaration can live. Token discovery is top-level-only, so a `<px name="foo_small">`
declared in `ui_xml/components/` is never registered and every `#foo` referencing it silently
resolves to nothing. Declare in `globals.xml` (or another top-level file), reference it from
anywhere. See
[UI Contributor Guide](UI_CONTRIBUTOR_GUIDE.md) §2 and the `responsive-token-scope` rule of
`scripts/check_xml_rules.py`.

Layout XML should use these tokens - not hardcoded values:

```xml
<!-- Good: uses design tokens -->
<lv_obj style_pad_all="#space_md" style_pad_gap="#space_sm">
<text_body style_text_color="#text"/>

<!-- Bad: hardcoded values -->
<lv_obj style_pad_all="16" style_pad_gap="8">
<lv_label style_text_color="0xE0E0E0"/>
```

**5. Use typography components, not raw labels**

```xml
<!-- Good -->
<text_heading text="Status"/>
<text_body bind_text="temperature"/>
<text_small text="Details"/>

<!-- Bad -->
<lv_label style_text_font="..." text="Status"/>
```

### Design Guidelines by Layout Type

**Ultrawide (1920x480):**
- You have tons of horizontal space but very little vertical space (480px minus the navbar)
- Prefer horizontal `flex_flow="row"` layouts - avoid vertical scrolling
- Aim for all content visible at once, no scrolling needed
- Think "dashboard" - information spread across columns

**Portrait (480x800, 600x1024):**
- Lots of vertical space, narrow width
- The navigation bar and app shell already move to the bottom automatically (`ui_is_portrait`)
- Content stacks vertically naturally
- Consider which elements can be stacked vs. side-by-side
- Portrait is where narrow-axis breakpoint selection bites hardest: the tier comes from
  `min(width, height)`, so a 320x1480 panel resolves to the Tiny tier from its 320px width,
  not from its 1480px of height. Prefer height tokens over hardcoded pixels so vertical
  sizes scale with the tier you actually land in.

**Micro (480x272):**
- Extremely height-constrained - only 272px vertical space
- Use `#space_xs` padding everywhere (vs `#space_sm`/`#space_md`)
- Header bar reduced to 40px, setting rows use compact padding
- Action buttons should be pinned outside scroll areas (not inside)
- Hide secondary information aggressively (status text, descriptions)

**Tiny (480x320, 480x400):**
- Very limited space in both directions
- Reduce information density - show less, make touch targets bigger
- Consider hiding optional elements (sensor indicators, etc.)
- Larger icons, fewer text labels

### Panels Worth Adapting

Not every panel needs a layout-specific arrangement. Start with the ones that matter most:

| Priority | Panel | Why |
|----------|-------|-----|
| High | `home_panel.xml` | First thing users see, lots of information to arrange |
| Medium | `controls_panel.xml` | Common panel with multiple cards to rearrange |
| Medium | `print_status_panel.xml` | Important during prints |
| Medium | `settings_panel.xml` | Grouped list of 13-14 rows in three sections; sub-panels may benefit from multi-column |
| Low | Overlays (`*_overlay.xml`) | Usually modal dialogs that work OK at any size |
| Low | Simple panels | Panels with minimal content adapt naturally |

`app_layout.xml` and `navigation_bar.xml` are not in this table: both already adapt their
chrome and nav position to `ui_is_portrait` in place.

### XML Tips for Layout Work

- **No rebuild needed for XML changes.** A native dev build hot-reloads `ui_xml/` within about 500ms of a save.
- **`flex_flow="row"`** = horizontal layout, **`flex_flow="column"`** = vertical layout.
- **`flex_grow="1"`** makes an element stretch to fill available space.
- **`width="50%"` / `height="100%"`** for fixed proportions.
- **`scrollable="false"`** is **required** on any container that is not a real scroll region. LVGL's scrollable default is ON and our `lv_obj` theme does not override it, so a plain layout wrapper absorbs drags and qualifies for a page-scroll gutter - which is how chevrons end up drawn over content. See `CONTRIBUTOR_GOTCHAS.md` and `PAGE_SCROLL_BUTTONS.md`.
- **`hidden="true"`** + `bind_flag_if_*` = conditional visibility (driven by data).
- See `LVGL9_XML_GUIDE.md` for the full XML reference.

### Testing Your Layout

```bash
# Standard (800x480) - should be unchanged
./build/bin/helix-screen --test -vv

# Ultrawide
./build/bin/helix-screen --test -vv --layout ultrawide -s 1920x480

# Portrait
./build/bin/helix-screen --test -vv --layout portrait -s 480x800

# Tiny
./build/bin/helix-screen --test -vv --layout tiny -s 480x320

# Force any layout on any resolution (for testing)
./build/bin/helix-screen --test -vv --layout ultrawide -s 800x480
```

Use `-vv` for debug logging - it shows which layout was detected.

---

## Home Widget Grid

Everything above is about `ui_xml/`. The home panel's dashboard is a *second* layout system
that keys its tables by the layout chain and does not live in XML at all: the grid
is computed in C++ (`include/grid_layout.h`, `src/ui/home/grid_layout.cpp`) and the shipped
default placements live in `assets/config/default_layout.json`. If you are adding a home
widget or wondering why yours vanished on a portrait screen, this is the section.

Rearranging the grid in edit mode (selecting, dragging and resizing widgets, moving them
between pages, and how pages are created and removed) is [HOME_EDIT_MODE.md](HOME_EDIT_MODE.md).
This section is the grid those gestures land on.

### How the grid is sized

The grid is square-cell: both axes are divided by the same per-breakpoint cell edge, so a
rotated panel gets (near enough) the transpose of its landscape grid and a widget's colspan
and rowspan mean the same physical thing.

```cpp
// include/grid_layout.h
TRACKS_PER_CELL = 2                                         // a track is HALF a cell
GRID_CELL[kNumBreakpoints] = {34, 40, 40, 60, 60, 72, 72}   // target track edge, px
```

`GRID_CELL` carries one entry per `UiBreakpoint`, XXLarge included - a `static_assert` ties
its length to `UiBreakpoint::XXLarge + 1` so adding a tier without a track edge fails the
build. XXLarge shares XLarge's 72px edge, so a 1920x1080 panel resolves to a 12x7-cell
(24x14-track) grid. `theme_manager`'s `nav_width_suffix()` and `ui_xml/navigation_bar.xml`
carry the matching `_xlarge` / `_xxlarge` nav widths.

`GridLayout::get_dimensions(bp, content_w, content_h)` divides the container's **content
box** - not the panel resolution - by `TRACKS_PER_CELL * GRID_CELL[bp]`, rounds each axis
to the **nearest** whole cell, and multiplies back up to tracks:

```
cells  = round(content / (TRACKS_PER_CELL * GRID_CELL[bp]))
tracks = TRACKS_PER_CELL * clamp(cells, kMinTracks/2, kMaxTracks/2)
```

Two details do the work here:

- **The content box, not the panel.** Panel chrome takes a different bite out of each axis
  and out of each orientation - 480x272 insets to 430x264, but 272x480 insets to 264x394 -
  so dividing the panel extent sizes every track against a rectangle the grid never
  occupies, and delivers tracks 8-23% narrower than `GRID_CELL`. `PanelWidgetManager`
  measures the container (with an explicit `lv_obj_update_layout` first, because a
  freshly-created container reports a zero content box) and passes it in.
- **Nearest, not largest-that-fits.** Flooring discards up to a full cell and LVGL spreads
  the remainder across the tracks that survive, inflating every one of them - micro's 264px
  height is 3.88 cells, and taking 3 leaves 60px of a 68px cell to redistribute. Rounding
  keeps each track within half a cell of its target.

Because the count is always a whole number of cells, the track count is always even: no
trailing half-cell that a whole-cell widget could never occupy, and edit mode's `TRACKS_PER_CELL`
snap step can always restore a size the user dragged past.

`kMinTracks` (4) and `kMaxTracks` (64) are both whole cells, so clamping cannot produce an
odd count either. Neither is reached by any measured geometry; `kMinTracks` exists for a
container that has not been laid out yet.

The breakpoint comes from the **narrow** axis (`min(width, height)`), so a tall portrait
panel is classified by its width and keeps the same cell edge after rotation. See
`include/core/breakpoint.h`.

**Gutter.** The gap between tracks is the per-breakpoint `home_grid_gap` token
(`ui_xml/globals.xml`, read by `GridLayout::gutter_px()`): the same as `space_xs` up to
medium (2/4/5px), wider from large up (10px at large and xlarge, 12px at xxlarge). It is grid
spacing, so a user's own layout gets it too. It does not change the track count, which comes
from the content box alone.

**Measured grids.** Content boxes read off a live instance
(`HELIX_SCREEN_SIZE=<WxH> helix-screen --test -vv`, then the `[PanelWidgetManager] Grid
layout:` / `Track geometry:` lines); pinned in `tests/unit/test_grid_layout.cpp`.

| Panel | Tier | Content box | Gutter | Grid | Track (w x h) | Aspect |
|-------|------|-------------|--------|------|---------------|--------|
| 480x272 | MICRO | 430x264 | 2 | **12x8** | 34.00 x 31.25 | 1.09 |
| 320x240 | MICRO | 270x232 | 2 | **8x6** | 32.00 x 37.00 | 0.86 |
| 272x480 | MICRO | 264x394 | 2 | **8x12** | 31.25 x 31.00 | 1.01 |
| 480x320 | TINY | 418x312 | 2 | **10x8** | 40.00 x 37.25 | 1.07 |
| 320x480 | TINY | 312x394 | 2 | **8x10** | 37.25 x 37.60 | 0.99 |
| 480x400 | SMALL | 414x388 | 4 | **10x10** | 37.80 x 35.20 | 1.07 |
| 800x480 | MEDIUM | 710x466 | 5 | **12x8** | 54.58 x 53.88 | 1.01 |
| 480x800 | MEDIUM | 466x664 | 5 | **8x12** | 53.88 x 50.75 | 1.06 |
| 1024x600 | LARGE | 904x584 | 10 | **16x10** | 47.12 x 49.40 | 0.95 |
| 1280x720 | XLARGE | 1128x700 | 10 | **16x10** | 61.12 x 61.00 | 1.00 |
| 1920x1080 | XXLARGE | 1720x1056 | 12 | **24x14** | 60.17 x 64.29 | 0.94 |
| 1920x440 | SMALL | 1832x428 | 4 | **46x10** | 35.91 x 39.20 | 0.92 |
| 320x1480 | TINY | 312x1332 | 2 | **8x34** | 37.25 x 37.24 | 1.00 |

**Rotation is a transpose to within one cell, not exactly.** The sizing rule transposes
exactly - feed it a transposed content box and you get a transposed grid. Real panels do
not, because the chrome is not symmetric: 1024x600 insets to 904x584 but 600x1024 insets to
584x**868**, and 868 falls just below the cell boundary 904 clears, giving 14 rows against
16 columns. Every measured rotation pair agrees within `TRACKS_PER_CELL`.

Tracks are equal `LV_GRID_FR(1)` entries (`make_col_dsc(ncols)` / `make_row_dsc(nrows)`), so
the track sizes above are what the fractions work out to after gutters, not fixed pixels.
`grid_cell_metrics(content_w, content_h, cols, rows, gutter)` is the single helper that
converts a content box into track pixels - the gutters sit *between* tracks and are not part
of any track, so dividing content by the track count overstates every one of them.

### `assets/config/default_layout.json`

The shipped default arrangement, resolved against what the connected printer can do.
The file is **two-dimensional** - layout variant, then breakpoint - and every span in it
is in **tracks**, not cells. The resolver is a pure function
(`resolve_default_layout()` in `include/default_layout_resolver.h`): a table, an optional preset
overlay, a tier and grid, and a `CapabilitySnapshot` of subject values go in; placements,
the ids to switch off and a signature come out. It reads no LVGL subject and no file, so
the same inputs always give the same layout and `tests/unit/test_default_layout_resolver.cpp`
drives it with hand-built tables.

The table has two kinds of entry in `anchors`.

**Fixed anchors** are `{"id", "placements"}`: one widget, one rectangle per tier.

```json
{ "id": "print_status",
  "placements": {
    "medium": { "col": 0, "row": 2, "colspan": 8, "rowspan": 4 }
  } }
```

**Slots** are a region per tier and an ordered list of alternatives that fill it. They
exist so a cell can hold whichever widget this printer can use:

```json
{ "slot": "spool_env_rl",
  "placements": { "medium": { "col": 4, "row": 2, "colspan": 4, "rowspan": 2 } },
  "alternatives": [
    { "cells": [ { "candidates": ["ams"], "at": [0, 0, 4, 2] } ] },
    { "cells": [ { "candidates": "ENV_FIL", "at": [2, 0, 2, 2] },
                 { "candidates": "ENV_FIL", "at": [0, 0, 2, 2] } ] }
  ] }
```

- `at` is `[col, row, colspan, rowspan]` in tracks, relative to the slot's region. An odd
  span is allowed only for a widget whose registry def has `supports_half_col` /
  `supports_half_row`.
- `candidates` is an inline array or the name of a top-level `candidate_lists` entry. A
  candidate is an id or `{"id", "requires": ["subject", ...]}`. The shipped table has one
  list, `ENV_FIL`: filament, led, dryer, chamber_temperature requiring `printer_is_enclosed` (a
  chamber sensor on an open frame reads the room), and active_spool requiring
  `printer_has_spoolman`. The bed mesh and the AMS are inline single-candidate lists, and so is
  the tool switcher, which requires `ams_is_tool_changer`: below large it is the first
  alternative of the spool slot, so a tool changer gets it in place of the AMS tile; from large
  up it has a `tool_strip` slot of its own, the 8x2-track strip in the upper half of the planned
  block, whose lower half stays the declared gap. A printer that is not a tool changer resolves
  exactly as it would with no switcher in the table (the "not a tool changer" case in
  `test_default_layout.cpp`), though its signature names `ams_is_tool_changer=0`.
- **A candidate qualifies** when its registry gate subject is open, every subject in its
  `requires` is non-zero, and no earlier cell placed it. A gate subject that is not registered
  reads open; a `requires` subject that is not registered reads 0.
- **Resolution order:** fixed anchors first, then slots in file order. Within a slot, the first
  alternative that fits the region and whose lead cell (its first cell) has a qualifying
  candidate wins; the last alternative has no lead requirement. Each cell takes its first
  qualifying candidate, so cells that share a list fill in the order they are written, across
  slots too, and the cells left over stay empty. Authoring order is how a table decides where
  a printer with fewer readouts shows its empty cells: the cell beside a declared gap or at an
  edge is written last. With a measured grid, an alternative whose cells run off it gives way
  to a later one that stays on it.
- **No stand-ins:** every candidate is gated on hardware or a capability. A printer without
  the hardware gets an empty cell, never a generic widget (clock, network, macros, motion,
  z-offset and the like) filling space, and never a dimmed gated tile. A fixed anchor is
  either an ungated widget or one whose gate is open on every printer that reaches that tier;
  anything else is a slot.
- **Planned gaps:** a table's `gaps` map lists, per placement key, the `[col, row, colspan,
  rowspan]` blocks left empty on purpose. The resolver does not read it; the coverage test
  does (below). Gaps are whole cells, grouped into one calm block where the tier allows, and a
  neighbour is never grown into one. The card behind merging tiles covers the bounding box of
  each connected group, so a gap that sits inside such a box is painted as card: keep a
  tier's planned gap outside its readout band (large keeps one band of readouts on top for
  that reason).
- **Losers are switched off:** every widget a candidate list of the active table names and the
  resolver did not place comes back in `ResolvedDefault::disabled` and is written
  `enabled: false`, so auto-placement never tries to seat it into a full grid. That includes the
  candidates of a slot with no region at this tier.
- `placements` keys inherit through the tier fallback chain (see below), so a slot's last
  alternative has to fit every region it can inherit; the table test enforces it.

`default_layout.json` also carries tier `disabled` maps, `config` seeds and variants.

```json
{
  "disabled": {
    "micro": ["tips"],
    "medium": ["tips"]
  },
  "gaps": {
    "large": [[4, 2, 4, 2], [8, 2, 8, 4]]
  },
  "variants": {
    "portrait": {
      "anchors": [ ... ],
      "disabled": { "tiny": ["tips"] }
    }
  }
}
```

A variant is either a bare anchor array or an object carrying `anchors`, `disabled` and `gaps`; the
resolver uses the first variant in `LayoutManager::variant_chain()` with a non-empty `anchors`
and falls back to the top-level table. A `disabled` map takes grid-qualified keys
(`"micro@8x6"`) as well as tier names; see [Grid-qualified keys](#grid-qualified-keys).

**`disabled` is not optional bookkeeping.** Omitting a widget from a tier does *not* switch
it off - `parse_widget_array()` appends every absent registry widget at its
`default_enabled` and the engine seats it wherever it fits. Worse, an omitted widget
inherits the first key in its tier's fallback chain that *does* have a placement, lands off
a grid of a different size, collides, and is evicted as "grid full" - taking whatever would
have auto-placed after it. Leaving a widget out of a tier therefore **requires** naming it
in that table's `disabled` map, unless a candidate list names it (the resolver switches
losers off itself). The guard is the "no shipped table mixes authored and inherited
placements" case in `test_default_layout.cpp`.

**`config` on an anchor** seeds that widget's per-instance settings, so a layout can ship a
widget preconfigured without a C++ branch. Anchor-level config is merged
*under* placement-level config.

**No default places `toolhead`, `host_health` or `exclude_map`.** They stay in the catalog.

`PanelWidgetConfig::build_default_grid()` (`src/layout/panel_widget_config.cpp`) is snapshot
plus resolve: `snapshot_capabilities()` reads every gate and `requires` subject the table names
from the live XML subject registry, `resolve_default_layout()` does the rest. The shared parse of
the file is kept by `load_default_table()` until its mtime or size changes, so the
runtime-editable table still takes effect without a per-call read.

The three shipped tables are the base (landscape), `variants.ultrawide` (1480x320,
1920x440, 1920x480, 2560x720) and `variants.portrait`. The base and portrait tables author all seven tiers; see
the fallback warning above for why leaving one out is dangerous rather than merely terse.
`variants.ultrawide` authors `tiny`, `small`, `medium` (1920x480 on a 30x8 grid) and
`xlarge` (2560x720 on 34x10);
`micro` inherits `tiny`. A table that authors nothing for the resolved tier, even through
its fallback chain, or whose tier does not fit the measured grid, resolves as a whole at the
nearest tier it does author that fits (the smaller tier on a tie). A tier fits when every fixed
anchor it places stays on the grid and every slot has an alternative that does, leaving out
the anchors that tier disables: a 14x12 grid with no table of its own cannot hold xlarge's
16 columns and resolves at medium. A tier that fits nowhere
resolves at its own placements when it has any; only when the table authors none that fit does
the caller fall back to `build_default_grid`'s hardcoded printer image, print status and tips. The xxlarge landscape table is authored on the 12x7-cell grid
(portrait xxlarge is 14 tracks wide). Grids that carry grid-qualified tables of their own:

- the 320x240 micro panel (`micro@8x6`)
- the two ultratall portrait strips, 320x1480 (`tiny@8x34`) and 440x1920 (`small@10x44`)
- the 1080x2400 portrait panel (`xxlarge@14x32`), whose eight rows past the 14x24 table hold a
  taller temperature graph and a declared empty block
- the iOS app's landscape grids, by the canvas the device gives it:
  - `tiny@14x10`: iPhone SE
  - `medium@14x8`: iPhone 16
  - `medium@16x8`: iPhone 16 Pro, 17, 17 Pro and Air
  - `large@16x12`: iPad mini with its status bar showing
  - `xlarge@14x10`: iPad mini, iPad 11 and Air 11, iPad Pro 11
  - `xlarge@16x14`: iPad Air 13
  - `xlarge@18x14`: iPad Pro 13 (1376x988)
  - `xxlarge@16x14`: iPad Pro 13 with the status bar hidden (1376x1007)

  The SE, iPhone 16, mini and 11-inch tables widen the printer image to 6 columns with the
  temperature tiles, fans and notifications along the top beside it and the temperature graph
  in the right-hand column. The Air 13 and Pro 13 (988) tables give the image 8x8 tracks over
  the bed mesh, with the temperature graph under Print Status. `xlarge@14x12` matches no
  Apple device. The Pro 13 (988) strip is five tracks wide, which holds four lanes.
- the iOS app's portrait grids: `tiny@10x14` (SE), `medium@8x14` (iPhone 16), `large@10x16`
  (16 Pro, 17, Air, Plus), `large@10x18` (Pro Max), `xlarge@10x12` and `xlarge@10x14` (mini),
  `xlarge@12x14` (11-inch iPads) and `xxlarge@14x16` (13-inch iPads). A wider tier takes a
  `large@` key when it has none of its own, so each `large@` grid an iOS table adds repeats
  the bare large values under `xlarge@` for the panels that share that grid.
- the 16x10 grid (`large@16x10` and `xlarge@16x10`): 1024x600 and 1280x720 panels and the
  iPhone 16 Plus and Pro Max in landscape. A 6x6 printer image with one readout band beside it,
  the print status filling the rest of the image's height, and under the image the bed mesh
  and a tall fan stack beside a full-width temperature graph. A tool changer's strip takes the
  temperature tiles' place in the band. Tips are off.
- the printer panels under a UI Scale setting, whose grid is not the one their scaled tier is
  authored on. Each repeats the table of the tier that owns the grid: `tiny@12x8` (800x480 at
  150%, 1024x600 at 175%) is medium's, `small@14x10` (1024x600 at 150%) is `tiny@14x10`'s,
  `tiny@14x8` (1280x720 at 200%) is `medium@14x8`'s and `small@16x10` (1280x720 at 175%) is
  `large@16x10`'s. In portrait, `tiny@8x12` is medium's, `tiny@10x14` and `small@10x14` are
  large's, and `tiny@8x14` (720x1280 at 200%) is medium's with two more rows of print status

What every table shares: notifications in the top-right corner; temperatures, fans and the
spool slot (the AMS tile, or a pair of `ENV_FIL` readouts) beside the printer image;
print_status always placed. Micro (480x272) puts print_status (4x2 cells) beside the
temperature graph (2x2); medium keeps the graph and leaves tips off; the ultrawide strips
are two bands, the image, an empty span and the readout cluster on top, print_status and
the graph sharing the bottom half and half.

Inside a table, breakpoint keys are named rather than indexed - `micro`, `tiny`, `small`,
`medium`, `large`, `xlarge`, `xxlarge` (seven, matching `UiBreakpoint`). A missing tier
resolves by fallback (`micro`->`tiny`->`small`, `xlarge`->`large`, `xxlarge`->`xlarge`->`large`).
If no tier in the chain matches, the anchor is dropped and that widget is auto-placed instead.

#### A default stays live until the user edits it

Each page that came from the default table or a template stores a `default` record inside
the page, in the `serialize_pages()` payload, so a parked per-grid copy carries its own:

```json
"pages": [ { "id": "main", "widgets": [ ... ],
             "default": { "template": "glance",
                          "signature": "<tier>|<cols>|<rows>|<variant chain>|<preset>|<subject>=<value>,...|table=<version>|template=glance@2",
                          "hash": "<arrangement hash>" } } ]
```

- `template` names the layout template the page follows; it is absent for Balanced, the
  default table itself.
- `signature` is what the resolver consulted: tier, grid, variant chain, preset, every
  consulted subject's value, sorted, the table's `version` when it has one, and
  `template=<name>@<version>` when a template applies.
- `hash` is `helix::layout::arrangement_hash()` of that page alone: the id, column, row and
  spans of each enabled, positioned entry. Per-widget `config` is not in it, so choosing an LED
  strip or a print_status style does not make a page the user's.
- **Unedited** means the page still hashes to its record's `hash`
  (`PanelWidgetConfig::page_is_unedited()`); a page with no record is the user's.
  `is_unedited_default()` is every page unedited. No write path needs to know about this: Edit
  Mode, the catalog, `ctl home`, plugin RPCs and an older build that keeps unknown keys all
  change the arrangement, and any of them makes that page the user's. Adding or removing a
  page leaves the other pages' records alone.
- A layout saved with one panel-level `default` block moves it onto page 0 when that block's
  hash still matches the whole layout; otherwise the layout loads as the user's.
- **When it re-resolves:** at the top of `PanelWidgetManager::populate_widgets`
  (`refresh_live_default`), before enabled ids are collected and before the "Widget list
  unchanged" early return. Only while the printer is connected, Klippy is READY and a discovery
  pass has completed (`printer_hardware_discovered`; a teardown or retarget zeroes subjects such
  as `ams_slot_count`, and Klippy can report READY while they all still read 0), only
  for an unedited page, only when its signature differs, and not while home Edit Mode is open
  (`PanelWidgetConfig::set_edit_session_open`). The signature is compared before any entries
  are built. A changed signature saves once; an unchanged one writes nothing.
- **Offline** (not CONNECTED, or READY before discovery completed): a pending block, or an unedited default whose grid changed, is
  resolved in memory so the panel has something to show, but the block stays pending (empty
  signature) and nothing is saved, since the subjects may still hold a previous printer's
  capabilities. A default that has already resolved is left as it is. The first READY populate
  resolves the pending block from the printer's own values and writes once. An edit made before
  that makes the page the user's: its hash no longer matches, so the pending block is left
  unapplied, on this run and after a restart. While Klippy is
  starting on a connected printer nothing resolves at all. The gate observers `setup_gate_observers()` registers cover every `requires`
  subject the table names as well as the registry gates, so a capability arriving late (an AMS
  backend coming up after connect) re-resolves the panel.
- A grid change (rotation, UI scale) on an unedited layout re-resolves for the new grid instead
  of parking and porting. During an open Edit Mode session it is ported so the session keeps
  its arrangement, but its block stays pending and resolves when the session closes. A parked
  unedited default that a grid change restores is re-resolved before it is shown.
- A re-resolve carries each surviving widget's `config` across, merged over the table's
  `config` for the new placement, so a key the widget never set keeps the table's value.
- Reset to defaults (`reset_to_defaults()`) stamps page 0 pending, which the next measured
  populate resolves. Crash-loop safe mode shows defaults and writes nothing.

#### Layout templates

A page can follow one of three arrangements: **Balanced** is the default table, **Glance**
(a tall Print Status, the printer picture, temperatures, alerts and filament) and **Pro** (graph,
mesh, fans, macros, console, z-offset) are overlays on it in
`assets/config/layout_templates/<name>.json`. A template sets the arrangement only.

- Each overlay is generated by `scripts/gen_layout_templates.py` from hand-written per-grid
  layouts and carries `"whole": true`: its anchors, `disabled`, `gaps` and variants replace the
  table's outright, and only `candidate_lists` merge, so the table's grid-qualified keys never
  leak into a template. Edit the script, never the JSON; `tests/python/test_gen_layout_templates.py`
  fails a stale file.
- `build_default_grid()` applies the vendor preset overlay, then the template, then resolves
  as usual, so templates adapt to hardware through the same slots.
- **Pro is offered from medium (800x480) up** (`PanelWidgetConfig::template_offered()`). Below
  that a Pro page resolves as Balanced, and the shipped-table test holds every template at or
  below Balanced's tile count on micro, tiny and small screens. Glance places no filler
  widgets; Pro is exempt from that rule.
- A template file loads through the per-name table cache that `release_cached_tables()` drops,
  so it is parsed only while a page resolves. The K-Touch builds with
  `HELIX_HAS_LAYOUT_TEMPLATES=0`: no template loads or applies, `template_available()` is
  false for all but Balanced, and the picker compiles out, so it shows Balanced only.
- `apply_template(page, name, cols, rows)` replaces one page and stamps its record;
  `add_page_from_template()` appends one; `template_preview()` returns the tiles a template
  would place without changing anything. Page 0 holds the registry's full list and takes the
  template as Reset would; any other page takes only the placed tiles, as copies where a
  `multi_instance` widget already sits elsewhere.
- In the UI, home Edit Mode's Layout button and the add-page + open the picker
  (`home_layout_picker_overlay.xml`, a slide-in panel): a card per template, each with a map of its tiles on the
  current grid. Replacing a page the user arranged asks first.

#### Preset overlays

A preset can adjust the table without forking it: `assets/config/panel_widgets/<preset>/home.json`
is an overlay `load_preset_overlay()` reads (cached by mtime and size, like the table) and
`build_default_grid()` applies over the table. It replaces a base anchor or slot by `id` /
`slot`, adds ones the table lacks, or removes one with `{"id": "tips", "remove": true}`; the
same resolver handles it and the preset is part of the signature. No preset ships an overlay today: the base tables cover every packaged printer.

#### Grid-qualified keys

A breakpoint names a *panel*, not a *grid*. The high-DPI UI scale multiplies the cell edge
(see `include/display_metrics.h`), so one panel at one tier can have a different track count per
scale - 1080x2400 is xxlarge portrait at **14x32** tracks unscaled, and the scale also moves the
tier itself (the tier is chosen from the panel size divided by the scale): at its 405 DPI auto
scale of 180% the same phone is large portrait at **10x20** (`large@10x20`). A table authored for
one of those does not describe the others. A scaled panel is pinned in `kMeasuredGrids` in layout
pixels, its measured size divided by the scale.

A placement key may therefore name its grid: `"xxlarge@6x14"`. Within a tier the qualified
key wins over the bare one, and the tier chain still dominates - this tier on some other
grid beats a coarser tier on this exact grid, because the tier is what decides how much text
has to fit. A bare key remains the catch-all for every grid with no entry of its own.

```json
"placements": {
  "xxlarge":      { "col": 8, "row": 0, "colspan": 2, "rowspan": 2 },
  "xxlarge@6x14": { "col": 4, "row": 0, "colspan": 2, "rowspan": 2 }
}
```

`disabled` maps take the same keys. A grid-qualified list replaces the bare tier's list on
that grid, so a grid too small for some of the tier's anchors switches them off there and
nowhere else. The Creality Hi's 320x240 panel is micro on an 8x6 grid: `"micro@8x6"`
switches off printer_image and fan_stack so print_status can be two cells tall (one cell has
no room for its progress ring) under a top row of nozzle, bed, one `ENV_FIL` readout and
notifications in the corner; 480x272 keeps both. Every entry with a bare key for the tier
needs a grid-qualified placement or a place in that list, or it inherits the bare key's
coordinates off the smaller grid. A slot has no place in `disabled`: a grid with no room for
one gives it a `null` placement (`"xlarge@14x10": null`), which leaves it off that grid and
stops the bare key's region applying there. The "every measured grid is covered or declared empty" case
in `test_default_layout.cpp` resolves each measured grid with every gate open, every gate
open but no AMS, few heads or no tool changer, and every gate closed. With gates open
the empty tracks must be exactly the grid's declared `gaps`; with no tool changer or gates
closed an empty track must be a declared gap or a slot cell nothing qualified for. An
undeclared hole fails, and so does an overlap.

#### Capability-qualified keys

A key may also name a capability subject: `"medium+ams_is_tool_changer"` or
`"micro@8x6+ams_is_tool_changer"`. While that subject is non-zero the qualified key wins over
the same key without it; at each rung of the fallback chain the order is
`<tier>@<grid>+<subject>`, `<tier>@<grid>`, `<tier>+<subject>`, `<tier>`, so a grid's own key
still beats an arrangement written for the tier's usual grid. Placements, slot regions,
`disabled` and `gaps` all take the form. A key may join subjects (`"medium+a+b"`): it holds
while every one is non-zero, and of the keys that hold at one rung the one naming the most
subjects wins. The form lets one tier carry a second arrangement for a
class of printer without a variant. The subject is consulted through the snapshot like a
`requires` subject, so it is part of the signature and a change re-resolves an unedited default.

The shipped tables use it for tool changers. The tool switcher shows each tool's temperature
and the printer image's chips show the bed, so `+ams_is_tool_changer` switches off
`temperature` and `bed_temperature` and leaves a declared gap in their place: on the 12x8
grids (medium and micro) the image widens to 6x4 tracks with a 2x4 gap beside it, fan_stack
and notifications across the top right and the switcher under them; tiny and small keep a 4x4
image with the 2x4 gap; large and xlarge widen the image to 6x4 beside a 2x4 gap; xxlarge,
where print_status sits beside the image, leaves the 4x2 block left of the fans empty. The
portrait and ultrawide tables carry no tool switcher, so they keep their temperature tiles,
and `micro@8x6` keeps its own arrangement.

**More than four heads** (`+ams_is_tool_changer+tool_heads_many`): the narrow 4x2 strip holds
four touch-sized segments at 800x480, so `ToolState` publishes `tool_heads_many` (1 above
`ToolState::kNarrowStripHeads` physical heads) and these keys place `tool_switcher` as a fixed
anchor sized for a segment per head, on the portrait and ultrawide tables too. Beside it go
`bed_temperature` and the `many_tools_env` slot, whose first cell reads `CHAMBER_FIRST`: the
chamber on an enclosed printer, else the first `ENV_FIL` readout the printer has. Seven heads
need 348 px of rail in one row and 198x98 px in two. From medium up the strip is one row under
a band of readouts; micro, tiny and small give it 6x4 or 8x4 tracks beside a 4x4 image, two
rows, and move the readouts to the bottom; the 16x10 grids drop the bed mesh so the strip can
be three tracks tall with the graph under the image. Two grids have no room and keep the
arrangement they have for any tool changer: `micro@8x6` (320x240) and portrait `tiny` (320x480).

A preset overlay meets these keys in two ways. Its `disabled` lists merge key by key, so the
base table's `"<tier>+ams_is_tool_changer"` list survives an overlay's bare `"<tier>"` list and
wins over it on a tool changer. Its anchors and slots replace the base entry with the same id or
slot whole, so the base's qualified placements go with it and the overlay's bare key then
applies to tool changers too. Either way an overlay meant for a tool changer carries its own
`+ams_is_tool_changer` keys for every placement and `disabled` list it changes.

Two consequences of the subject being in the signature:

- The qualified keys by themselves leave the signature as it is: every tier that offers the
  tool switcher already consults `ams_is_tool_changer` in that slot. What carries a table
  change to stored defaults is the table's top-level `version`, which the signature ends with
  (`|table=<version>`). Raising it re-resolves every unedited default once, at the first READY
  populate, and saves it; a printer whose arrangement did not change gets the same tiles back
  under the new signature. An edited layout no longer hashes to its `default.hash`, so it is
  the user's and stays as it is.
- On an unedited default, a change of primary filament backend that flips
  `ams_is_tool_changer` (a tool changer's backend replaced by an AMS, or the reverse)
  re-resolves the panel into the other arrangement. An edited layout is the user's and never
  moves.

**An anchor that does not fit the measured grid is dropped, not clamped.**
`build_default_grid(grid_cols, grid_rows)` checks each anchor against the grid it is being
placed on and auto-places the ones that do not fit, naming them in a warning. Widgets the
tier switches off are exempt - whether a disabled widget's anchor fits is not a fact about
anything.

#### One saved layout per grid

A saved layout is coordinates in **tracks**, and a track means nothing without the grid it
counts against. That grid is no longer a fixed property of the device: the UI scale
multiplies the cell edge, so the same panel yields a different track count per scale, and
restoring a config onto other hardware moves it too.

A single stored layout rewritten on each grid change would lose the arrangement: the
write-back at the end of `populate_widgets()` persists computed positions, so the first
populate on a new grid would replace the user's coordinates with that grid's clamped and
auto-placed fallback, leaving nothing to restore on the way back (spans have the same rule,
#1216). So each grid keeps its own arrangement:

```json
"panel_widgets": { "home": {
  "pages": [ ... ],          // the ACTIVE grid's layout, shape unchanged
  "grid": "6x14",            // which grid those tracks count against
  "parked_grids": {          // arrangements for grids that are not active
    "12x24": { "pages": [ ... ], "main_page_index": 0, "next_page_id": 1 }
  }
}}
```

The active layout stays exactly where it always was, so every existing reader is untouched,
and both keys are omitted while empty, so a single-grid config carries neither.

`PanelWidgetConfig::switch_to_grid(cols, rows)` parks the outgoing arrangement, then either
restores this grid's saved one or seeds it by remapping the outgoing one through
`port_legacy_layout()` (`include/layout_port.h`) - the same remapper the pre-v22 port uses.
Seeding from the layout being left, rather than from the shipped defaults, is deliberate: it
is the arrangement the user was last looking at, so it is the closest thing to their intent
that exists. A layout with no recorded grid is **stamped and otherwise left alone**; which
grid it was arranged on is unrecoverable, and reseating a real arrangement on a guess is the
failure this exists to prevent.

Neither this nor the pending-anchor pass runs while Klipper is not READY. A transient
`firmware_restart` widget occupies a cell then, so the arrangement is not the user's, and
both passes persist - freezing either from a transient layout is the mistake the write-back
already refuses to make.

This is also why defaults are not built at config load. `load()` runs before the
widget container exists, and the panel extent it could have guessed from is not what the
track count divides - the *content box* is, and the two disagree enough to pick a different
grid (1042x2141 against 1080x2400 is 6x14 tracks against 8x16). So `build_defaults()` tags
the layout `"anchors": "pending"`, which reads as a `default` block with an empty signature,
and `PanelWidgetManager::populate_widgets()` resolves it at the first measured populate. The
tag is positive and written only by the defaults path, so a layout a user has arranged is
never overwritten.

The file is runtime-editable and read via `find_readable()`, so a malformed or missing file
degrades to a small hardcoded fallback rather than an empty dashboard.

**A bad hand-edit fails the build.** `tests/unit/test_default_layout.cpp` parses the
*shipped* file and runs every table through one `check_anchor_table()` helper carrying a
per-tier `{cols, rows}` track budget. It checks **both** axes plus pairwise overlap, and
rejects a table that mixes authored and inherited placements for the same widget.

Running off an axis is not cosmetic. `panel_widget_manager` clamps the span, pushes the
origin back to fit, that lands on top of the neighbour the widget was authored beside,
`grid.place()` fails, and the widget silently auto-places somewhere else at its registry
span - so the anchor becomes decoration and the tier you carefully authored is not what
ships.

**Author a table in cells, then convert to tracks**, and check tiling, registry maxima, the
even-span invariant and overlap for the whole tier rather than editing one span in place: an
edit that keeps the test green can still leave a tier 40% empty, and the test cannot see
that. Judge the result by rendering the tier, never by the arithmetic: clipped or nested
cards, a missing background, a wrapped axis or a track count other than the arithmetic's
show up only in a screenshot.

### Widget span authoring

`PanelWidgetDef` (`include/panel_widget_registry.h`, table in
`src/layout/panel_widget_registry.cpp`) carries six span fields, **all in tracks** - so the
smallest whole-cell widget is `2`, not `1`:

| Field | Meaning |
|-------|---------|
| `colspan` / `rowspan` | **Authored default** - the size the widget was designed at |
| `min_colspan` / `min_rowspan` | Smallest size the widget is still usable at (0 = fall back to the authored span) |
| `max_colspan` / `max_rowspan` | Largest size the user may resize it to (0 = not scalable) |

Plus three flags that decide how the widget sits in the grid rather than how big it is:

| Flag | Meaning |
|------|---------|
| `supports_half_col` / `supports_half_row` | May be placed and sized at an *odd* track count. Everything else snaps to even boundaries, so a whole-cell widget can never straddle two cells. |
| `merges_into_card` | Wants the shared fused card background drawn behind it. |

**Odd spans are illegal unless the widget opts in.** `snap_step_for()` steps a whole-cell
widget by `TRACKS_PER_CELL` and the edit-mode lattice only draws targets there, so an odd
authored span is a size the user can never restore after one drag. A registry-wide test
asserts this.

**`snap_step_for()` is the single source for that rule, and every placement path reads it**
(#1126): edit mode, `find_available()` / `find_available_bottom()`, `grow_once()` and
`clamp_to_grid()` all take a per-axis step, defaulted to `TRACKS_PER_CELL` so a caller that
has not thought about it cannot opt into one-track steps by omission. Without it, an
odd-aligned gap left by a half-cell neighbour, a growth that stops halfway into a two-track
gap, or a saved odd origin would each seat a whole-cell widget off a cell boundary. A whole-cell widget with only an
odd-aligned gap left is reported as `GridFull` and disabled with a toast, which is the honest
answer - there is no position in that grid it is allowed to occupy.
`tests/unit/test_grid_layout.cpp` covers the search, the growth and the load
path.

**Which widgets opt in.** Set the flag on an axis when half a cell of extra room buys
something there. Two shapes buy something. The content is *continuous* along the axis - a
chart, an aspect-fit frame, wrapping text, a scrolling strip, stacked readout rows, or a
layout picked by measurement (`active_spool`'s compact/wide switch,
`decide_nozzle_layout()`): half a cell shows more content. Or the widget is a centred-icon
tile whose glyph scales with its box (`decide_tile_layout()`,
`src/ui/panel_widgets/tile_layout.h`): half a cell is a larger icon rung. The
centred-icon tiles - the three heater tiles, `network`, `led`, `filament`, `fan`,
`thermistor`, `bypass`, `notifications`, `macros`, `motion`, `gcode_console`,
`power_device`, `favorite_macro` and the four action tiles - carry both flags
(prestonbrown/helixscreen#1559). Leave it off for a widget authored around a fixed number
of cells - `humidity`, `width_sensor`, `control_buttons` - where the intermediate size
buys whitespace and nothing else, and costs a drag snap twice as fussy on a 34px track.

**A tile's floor is half a cell on both axes.** A tile that measures itself can be smaller
than a cell, because it can refuse a box it cannot draw. It says so through
`PanelWidget::fits_at()`, and `helix::grow_span_to_fit()` (`include/grid_layout.h`) lifts
the span back above the floor - the same refusal path the resize clamp and the anchored
load path both take, so those two cannot disagree. A box too short to stack the glyph over
its reading and label lays them side by side instead (`decide_tile_layout()` answers
`TileDirection::Row`, and the tile binds `styles.tile_row`), so a whole cell wide by half a
cell tall is a real size, not a clipped one. Auto-placement seats a widget at its authored
default without asking, which is safe only because every definition holds that default at
or above its own minimum. A widget authored around whole cells keeps a whole-cell floor on
both axes.

At the micro and tiny tiers, where a track is 31-40px, a tile that shows a reading declines
half a cell outright: no rung carries a glyph and a value there. An icon-only tile is left to
`decide()`, which drops the caption and measures its own glyph against the box, so most take
half a cell on both axes and a tile whose caption is its identity (which fan, which sensor)
still refuses. A tile of one cell or less is capped to the authored face
there so those screens keep the proportions they were designed with. A tile given more
than a cell on both axes grows on every tier. A glyph that sits in a disc
(`power_device`, `favorite_macro`) uses `ui_xml/components/tile_badge.xml`, whose disc
follows the same rung as the glyph, and TileSizing measures the disc's edge
(`Content::icon_box`), so a badged tile scales like any other.

`tests/unit/test_grid_layout.cpp` classifies every registry id and pins the rule that a
sub-cell floor belongs only to a widget that can decline one;
`tests/unit/test_widget_content_fits.cpp` sweeps every tile at every shipping geometry, at
the smallest span it is actually offered rather than its registry floor. A new widget
cannot be added without deciding this.

**Almost no widget paints its own background.** Most home widgets extend `lv_obj`, which
inherits the fully transparent `StyleRole::ObjBase`, so a widget excluded from the card
merge renders on the bare panel. `merges_into_card` defaults to true; the six that turn it
off - `printer_image`, `print_status`, `nozzle_temps`, `temp_graph`, `tips`, `camera` -
either bring their own surface or are large enough that being folded into a neighbour's
card looks wrong. `ams` stays a participant but drops its own inner card when the host is
already painting one (`card="false"`), because a card inside a card reads as a box in a box.

The merge itself is a BFS flood fill over adjacent participants, decomposed into maximal
rectangles so the result is always rectangular rather than a stepped L. It runs in **track**
coordinates, the same units the grid is addressed in, so a widget on an odd track or with an
odd span is backed like any other.

Auto-placement (`PanelWidgetManager`, `src/ui/home/panel_widget_manager.cpp`) runs two passes:

1. **Authored** - every widget asks for its `colspan` x `rowspan`. If everyone fits, this
   is the layout the dashboard was designed around, and a roomy grid ends up exactly where
   it always did.
2. **Minimum-first** - used only when pass 1 cannot seat everyone. Every widget is placed at
   `effective_min_colspan()` x `effective_min_rowspan()`, maximising how many widgets
   survive, and the leftover cells are handed back out by `GridLayout::grow_to_targets()`,
   which grows each widget one step at a time, round-robin, toward its authored span.

**This makes `min_colspan` the field that decides whether your widget survives on a narrow
grid.** A portrait grid can be 2 columns wide. A widget that leaves `min_colspan` at 0 is
declaring that its authored span is also its minimum, so a 4-wide widget on a 2-wide grid
does not fit *at any size* - the manager classifies that as `TooLargeForGrid`, gives up,
disables it, and persists that disable to `settings.json`, so the widget does not come back
on its own and the user has to re-add it from the catalog (#1216). (A widget that would fit
but finds every cell taken is the *other* failure and is handled differently - see below.)

So when adding a home widget:

- Set `min_colspan` / `min_rowspan` to the smallest layout your XML actually degrades to.
- Set `max_colspan` / `max_rowspan` if the widget can usefully grow; leaving them at 0 marks
  it fixed-size and `is_scalable()` returns false.
- If the widget genuinely cannot render below N tracks, say so - being dropped on a narrow
  grid is then correct behaviour, not a bug. `tips` is the honest example: authored 8 tracks
  wide with a 4-track minimum, and switched off through the `disabled` map on the tiers
  where even that minimum costs a third to a half of a row for rotating hints.
- If the widget can draw at some sizes and not others, override `PanelWidget::fits_at()`,
  monotonically: fits at a size means fits at every larger size. Edit mode's resize clamp
  and the load path both honour it through `helix::grow_span_to_fit()`
  (`include/grid_layout.h`), with the registry min/max as the walk's bounds.
- Mark every non-scrolling container in the widget's XML `scrollable="false"`. A tile is
  scrolled by dragging it, not by a chevron gutter, so `PageScrollAutoInject` stops its walk
  at the tile root (`src/ui/home/page_scroll_auto_inject.cpp#walk_and_attach`) - but a scrollable container
  inside a tile still absorbs the drags the grid wants, and LVGL's scrollable default is ON
  unless you say otherwise.

A widget's *layout* generally keys off delivered pixels rather than span, through the bands
in `include/panel_widget_size.h` (`w_normal()`, `w_wide()`, `h_tall()`, `h_taller()`). Those
are per-tier ladders scaled by `font_body`, not flat constants: the same 2-cell widget is a
different number of pixels on Micro than on XXLarge, and a threshold that ignores the tier
either starves the small panels or refuses to use the large ones.

### The two placement failures have different outcomes

`GridLayout::PlacementFailure` distinguishes `GridFull` from `TooLargeForGrid`, and
`PanelWidgetManager::populate_widgets()` treats them differently on purpose. They are not
two spellings of "did not fit".

| Failure | What it means | What gets persisted | Toast |
|---------|---------------|---------------------|-------|
| `TooLargeForGrid` | The widget exceeds the whole grid even at its declared minimum span. No arrangement of the other widgets could ever seat it | `enabled = false` - back to the catalog as an available widget | Always |
| `GridFull` | The widget fits fine; this screen's cells are simply all taken | `col = -1`, `row = -1`, `enabled` untouched | Only when the widget actually **was** on screen and lost its cell |

**`GridFull` must never write `enabled = false`.** The layout is stored once per printer
(`/printers/<id>/panel_widgets/<panel>`) with **no breakpoint key**, so a disable forced by
one screen's occupancy would remove the widget at *every* size - the same mistake the span
write-back refuses to make (#1216).

Clearing the position is the honest record instead. The widget is configured, it just has
nowhere to go right now, so it re-places itself the moment a cell frees - remove another
widget, close a hardware gate, or lay the same config out on a taller grid. The cleared
position doubles as the memo that stops the nagging: a widget with **no** saved position was
never on the user's screen, so announcing a removal for it would be false, and a full grid
does not toast the same removal on every launch.

An eviction is its own reason to `save()`. It changes nothing about the widgets that *were*
placed, so the manager's `any_written` flag stays false and the cleared position would
otherwise never reach disk.

**The catalog must ask `is_placed()`, not `is_enabled()`.** An enabled widget at `(-1,-1)` is
on no dashboard, and the Widget Catalog is the only surface that can hand it a cell back.
Asking `PanelWidgetConfig::is_enabled()` would dim it as *"Placed"* and strip its click
handler, leaving it invisible on the grid, unselectable in edit mode (`remove_selected_widget`
needs an on-screen object) and unreachable in the catalog
(`PanelWidgetConfig::migrate_stuck_ams_filament_swap` rescues installs in that state).
`is_placed()` is `enabled && has_grid_position()`; `is_enabled()` keeps meaning "configured
on" for everyone else. The multi-instance `(N Placed)` count needs the same guard. Every
other consumer of `enabled` pairs it with `has_grid_position()`.

A clickable row routes into `GridEditMode::place_widget_from_catalog()`, which tries the
origin cell, then `find_available`, then shrinks toward `effective_min_colspan/rowspan`, and
only then refuses with *"Not enough room for this widget."* Because the catalog offers a
widget that holds no cell on **any** page, that function has to **move** an entry it finds on
another page rather than push a second one with the same ID - two entries would render the
widget on two pages, and `delete_entry()` only ever removes the first. Per-widget `config`
travels with the entry, since those settings belong to the widget and not to the page it sat
on.

A third case is neither: when placement failed only because the temporary `firmware_restart`
widget was injected, the widget is skipped and logged, with nothing written at all.

## Layouts shared by the printer's own screen

A printer's own HelixScreen (the one whose Moonraker runs on its host) publishes its home
layout to Moonraker. A screen that reaches that printer over the network seeds its own home
layout from it, and the widget catalog offers "Copy layout from printer" to pull it again.
There is no live sync: after a copy the layout belongs to the screen that took it.

**Payload.** Moonraker database namespace `helix-screen`, key `home_layout`
(`include/home_layout_share.h#kNamespace`, `kKey`). The value is
`{schema, grid: "<cols>x<rows>", pages, main_page_index, saved_at, app_version}`, built by
`build_payload` (`include/home_layout_share.h`) from `serialize_pages()` with
the `default` block and `next_page_id` left out. `parked_grids` and anchors are not
published. `parse_payload` accepts only the schema it knows (`kSchema`), a grid of
1 to 64 columns and rows, and at least one page that keeps an entry; anything else is
treated as "no published layout". `app_version` is informational and never a gate. Unknown
widget ids and unknown per-widget config keys are tolerated the way `settings.json` is.

**Which widgets travel.** Widgets are printer-scoped or screen-scoped
(`include/panel_widget_registry.h#WidgetScope`). Screen-scoped entries
(`network`, `clock`, `lock`, `tips`, `notifications`, `shutdown`) describe the device they
sit on, so `strip_screen_scoped` removes them from a payload before import, drops the pages
that leaves empty and re-points `main_page_index`. The importing screen keeps its own
defaults for those widgets.

**Who publishes, and when.** `include/home_layout_sync.h#HomeLayoutSync` publishes only
when the connection's locality verdict (the `moonraker_locality` subject,
`include/printer_network_state.h`) is `Local`. `Unknown`, which is what a connection reads
before its verdict is set, publishes nothing. It publishes once per connect and after each
home-layout save, skips a payload identical to the last one posted on the connection
(`saved_at` aside), and never publishes an unedited default.

**Who fetches, and when it seeds.** A screen whose locality is `Remote` fetches on connect and
holds the result tagged with the active printer id. Automatic seeding only happens for a
printer that has never had a saved home layout
(`include/panel_widget_config.h#had_saved_layout`): it is derived from the
printer's settings at load, never persisted, and `mark_printer_changed` re-derives it on a
printer switch. A Reset counts as someone having had a say, so after a Reset the layout stays
the generator default. The seed is taken at the points where a default is resolved:
`HomeLayoutSync::seed_pending_default` when populate applies a pending default, and
`HomeLayoutSync::adopt_late_seed` for a reply that arrives after the default was applied but
while the layout is still an unedited default on a known grid. Both skip while edit mode is
open. No published layout, an unreadable payload or a newer schema falls back to the
generator default without a message; a successful seed toasts.

**`import_layout`.** `src/layout/panel_widget_config.cpp#import_layout` takes the
parsed payload and the importing screen's grid. The payload is checked in full first, so a
refused import (non-positive grid axis, or no page keeping a known widget) changes and saves
nothing. On success the layout is loaded as authored for its source grid and ported to the
local grid by the same path a first visit to a new grid uses
(`src/layout/layout_port.cpp#port_legacy_layout`). Every parked grid is discarded, since each is
a port of the layout being replaced. The result is the user's own layout with no default
marker, saved once.

**After the seed.** The copied layout is owned by the screen that took it. Edits on either
side never propagate, a later publish never replaces it automatically, and Reset in the
catalog gives the generator default, not the printer's layout.

**Manual copy.** `src/ui/home/ui_widget_catalog_overlay.cpp#on_catalog_copy_layout` fetches through
`HomeLayoutSync::fetch_now`, asks for confirmation, and replaces the current layout whether
or not it was edited. It is hidden on the printer's own screen. To try it under `--test`, see
`HELIX_MOCK_HOME_LAYOUT` in `MOCK_ENVIRONMENT_VARIABLES.md`.

---

## Technical Reference

This section is for developers working on the layout infrastructure itself (C++ code).

### LayoutManager API

```cpp
class LayoutManager {
public:
    static LayoutManager& instance();
    void init(int width, int height);
    void set_override(const std::string& name);

    LayoutType type() const;             // Enum value
    const std::string& name() const;     // "standard", "ultrawide", etc.
    bool is_standard() const;
    int width() const;
    int height() const;

    // Layout names to search for a per-layout table, most specific first
    std::vector<std::string> variant_chain() const;

private:
    LayoutType detect(int width, int height) const;      // aspect-ratio → LayoutType
};
```

`variant_chain()` is an ordered list of layout names, most specific first, with the base
table as the final fallback. The home grid's resolver walks it to pick a table in
`default_layout.json`. For portrait sub-classes the chain layers the shared `portrait`
entry before base:

```cpp
// LayoutManager::variant_chain(), src/layout/layout_manager.cpp
MICRO_PORTRAIT → {"micro_portrait", "portrait"}
TINY_PORTRAIT  → {"tiny_portrait", "portrait"}
PORTRAIT       → {"portrait"}
ULTRAWIDE      → {"ultrawide"}
MICRO          → {"micro"}
TINY           → {"tiny"}
STANDARD       → {}   // base table only
```

### How XML Registration Works

Components register on first use. When the engine cannot find a component name, the loader installed by `helix::register_xml_on_first_use()` (`src/xml_registration.cpp`) registers `ui_xml/<name>.xml`, or else `ui_xml/components/<name>.xml`. The eager `register_xml()` helper registers `styles.xml` from the same tree:

```cpp
register_xml("styles.xml");                     // eager
lv_xml_create(parent, "home_panel", nullptr);  // first use -> loader
```

The px tokens a component's `<styles>` use are fixed when it registers. On a runtime resize that stays inside one tier (`Application`'s resize callback), `helix::unregister_idle_xml_components()` drops every first-use component no live widget is built from, so its next use registers it at the new geometry. A resize that moves a token, the layout type or the UI scale calls `helix::reregister_xml_components_for_rebuild()` instead, which drops the live ones too and registers `styles.xml` again, before the views are rebuilt (UI_CONTRIBUTOR_GUIDE.md, "Built widgets keep their tokens"). Either way, components with a C++-registered subject, C++-pushed constants or a style another scope borrowed keep their registration and the old geometry. The idle unregister also runs once overlay closes settle (`NavigationManager::request_heap_trim()`, `kHeapTrimSettleMs` after the last close), so a closed screen's component definitions do not stay resident; its next open registers them again from their files.

### Config

```json
// settings.json
{
  "display": {
    "layout": "auto"
  }
}
```


CLI flag `--layout <name>` overrides the config file.

### Auto-Detection Logic

```
ratio = width / height

if (larger dimension <= 480 and smaller dimension <= 272)
    → micro (landscape) or micro_portrait (portrait)
else if (larger dimension <= 480)
    → tiny (landscape) or tiny_portrait (portrait)
else if (ratio > 2.5)
    → ultrawide
else if (ratio < 0.8)
    → portrait
else
    → standard
```

### Design Decisions

| Decision | Choice | Rationale |
|----------|--------|-----------|
| Naming | "Layouts" | Distinct from "themes" (colors) and "profiles" (print start) |
| Detection | Auto with override | Users shouldn't need to configure, but can |
| One file per panel | Branch in place on the layout subjects | Two copies of a panel drift unless someone keeps them in step by hand |
| globals.xml | Never overridden; new responsive tokens still go there | Design tokens are universal across all layouts, and discovery only reads the top level of `ui_xml/` |
| Runtime layout switching | Rebuilds the views | A resize that changes the layout type, a token or the scale calls `NavigationManager::rebuild_for_layout_change()`; a portrait/landscape crossing also rebuilds the open overlays in place (UI_CONTRIBUTOR_GUIDE.md, "Built widgets keep their tokens") |
| Runtime breakpoint/token refresh | Supported on resize | `theme_manager_refresh_layout_constants()` re-registers tokens and moves the `ui_breakpoint` subject; driven by the resize callback in `src/application/application_display.cpp` (desktop SDL, Android fold/unfold). On-device rotation is fixed at startup, so nothing fires there |
