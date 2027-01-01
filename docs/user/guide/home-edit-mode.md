# Home Panel: Edit Mode

Edit Mode is how you customize the dashboard. While you are in it, widgets stop responding to taps, so you can touch anything without triggering it. Everything you change saves automatically.

> **Edit Mode is on by default.** If it starts by accident, for example when a finger rests on a tablet lying flat, you have two options. Turn it off entirely with **Settings > Touch & Input > Allow Home Screen Editing**, or raise **Settings > Touch & Input > Long Press Time** (500 ms by default, adjustable from 300 to 1500) so a longer hold is needed. Both take effect immediately.

> With **Screen Sharing** on, you can also arrange the home screen from a computer's browser, with a mouse: see [Web Setup: Layout](web-setup/layout.md).

**Swiping between pages** works in Edit Mode as it does outside it: between your pages, plus the Add page tile past your last one, and never further. Swiping pauses from the moment your finger lands on the selected widget until you lift it, while you drag or resize a widget, and while the Widget Catalog is open. To take a widget to another page, drag it across the page border (see [Moving a Widget to Another Page](#moving-a-widget-to-another-page)).

## Entering Edit Mode

**Long-press** (press and hold for the Long Press Time, half a second by default) **anywhere on the widget grid**. You will see:

- A faint **grid of dots** showing the grid. **Every dot you can see is somewhere the selected widget may land** (see [Snapping and half cells](#snapping-and-half-cells)).
- Normal widget taps are disabled, and the navigation bar shows the **+** and **Done** buttons in place of the usual ones.

Nothing is selected yet, however long you keep holding. To select a widget, lift your finger and tap it; to move one, press it and drag.

A long press on a control you drag does not start Edit Mode: the arc on a Fan Speeds carousel, and the plate of a homed [Toolhead widget](home-widgets-controls.md#toolhead-widget). Long-press another part of that widget, or another widget, instead.

![Edit Mode with the Fan Speeds widget's menu open, showing Configure and Remove](../../images/user/home-edit-mode.png)

![The navigation bar in Edit Mode, with Add widget, Layout and Done in place of the usual buttons](../../images/user/home-edit-nav-buttons.png)

1. Add widget, which opens the widget catalog.
2. Layout, which replaces this page with a ready-made layout (see [Choosing a Page Layout](#choosing-a-page-layout)).
3. Done, which leaves Edit Mode.

## Selecting a Widget

- **Tap a widget** to select it. Animated corner brackets pulse at its edges.
- **Tap empty space** to deselect it.
- Only one widget is selected at a time.
- **Tap the selected widget again**, or **press and hold any widget**, to open its menu. A held menu appears while your finger is still down: lift without moving to keep it open, or keep moving to drag the widget instead. The menu sits beside the widget, which stays outlined, and lists what you can do to it: **Configure** for widgets that have settings, and **Remove**. Tap outside the menu to close it without doing anything.
- A quick flick across the grid swipes pages, even when it starts on a widget: the page turns when your finger lifts. Pressing a widget and keeping your finger down as you move picks it up instead (see [Moving a Widget](#moving-a-widget)).

## Moving a Widget

1. **Press the widget and drag it.** It does not need to be selected first: the widget is selected and picked up as your finger keeps moving, and catches up to it. Keep your finger down; a quick flick that lifts right away swipes pages instead of moving the widget. You can also **press and hold** the widget for the Long Press Time until its menu appears, then keep your finger down and drag: the menu closes and the widget moves, however quickly you go.
2. While you drag, a **snap preview** shows where the widget will land. A **blue (accent) preview** is a valid drop and a **red preview** is invalid, because it would overlap another widget. Carrying a widget past the edge of the grid does not make it invalid: the preview stays at the nearest position inside the grid.
3. **Release** to drop it where the preview showed.
4. If the position is invalid, the widget returns to its original spot and stays selected.

## Moving a Widget to Another Page

1. Start dragging a widget.
2. Carry it past the left or right edge of the page until most of the widget is over the border, or hold your finger near the edge of the widget area for a moment. In landscape, the left edge is the one beside the navigation bar.
3. The neighboring page slides in with the widget still under your finger. At the left edge of your first page no page slides in: letting go there creates a new page in front (see [Adding a Page](home-panel.md#adding-a-page)).
4. Drop the widget where you want it.

**Creating a page by dropping.** Drag a widget past your last page and an empty page slides in. Drop the widget on it and the page is created with the widget on it. Drag back instead and no page is created. At the 8-page limit neither edge creates a page.

**Empty pages remove themselves.** When a page's last widget is moved to another page or removed, the empty page is deleted from your layout. The main page is never removed this way. A page that still holds widgets grayed out because their hardware is not detected is not empty, and stays.

## Resizing a Widget

Almost every widget can be resized, within the smallest and largest sizes in the [Widget Catalog](home-widgets.md) tables.

1. **Press just inside an edge** of the widget and drag with your finger down, toward the direction you want it to grow or shrink. The widget does not need to be selected first, and a quick flick that lifts right away swipes pages instead, as it does anywhere on the grid. A selected widget shows **thin edge lines** along its sides where the resize handles are. A widget whose size cannot change has none, and dragging from its edge moves it.
2. While you drag, a thin border follows your finger exactly, and a grid-snapped preview shows the size you will get.
3. Resizing stops at the grid boundary and stops where it would overlap another widget. A widget refuses a size it cannot draw legibly, and Edit Mode shows that size in red.
4. **Release** to apply the new size. The widget rebuilds at its new dimensions.

Some widgets change what they show with their size. The Digital Clock, for example, shows only the time when the date does not fit, adds the date as soon as it does (1.5x1 is usually enough), and adds the uptime at 2x2 or larger.

If the Widget Catalog says a widget "Needs 2x1 free: remove or shrink a widget first", there is no room for it at its smallest size.

## Snapping and half cells

Widgets move and resize in **half-cell steps**, with these exceptions:

- **Preheat** moves and resizes in half cells across and whole cells up and down.
- **Print Controls** and **Filament Buffer** snap to whole cells in both directions.
- On the smallest panels (480x272 and 480x320), a widget that shows a reading snaps to whole cells, because half a cell cannot hold an icon and a reading side by side. Icon-only tiles such as LED Light, Notifications, Lock Screen and Firmware Restart still go down to half a cell and drop their caption to fit.

Each widget has its own smallest size, listed in the Widget Catalog. Several of the larger widgets need two cells of width at least: Preheat, Print Status, Clog Detection and Tips.

You do not have to remember any of this, because the dot grid shows it. **Whole-cell dots are always drawn. The smaller, fainter half-cell dots between them appear only while a widget that can use them is selected, and only on the axis it can use them on.** If you see the extra dots, you can snap to them.

Half-cell sizes are also why the Widget Catalog sometimes shows a size such as "1.5x1" on a badge.

## Adding a Widget

There are two ways to open the Widget Catalog in Edit Mode:

- Tap the **+** button in the navigation bar (it runs along the bottom of the screen in portrait).
- **Long-press an empty area** of the grid. This also tells HelixScreen where you want the widget to go.

The catalog, titled **Add Widget**, opens on a list of categories: **Print & Status**, **Temperature & Cooling**, **Filament**, **Controls** and **System**, each with its widget count. A sixth **Plugins** row appears only when a plugin has added a home screen tile. Tap a category to see its widgets, and use the **back button** in the header to return to the list without closing the catalog.

A **Search widgets...** box at the top matches widget names and descriptions. Typing switches the list to the matching widgets from every category, and clearing the box brings the category list back.

Widgets this printer cannot use (missing hardware or an unsupported platform) are in their own **Unavailable on this printer** section at the bottom of the category list, each with the reason in parentheses after its name. In search results they appear inline, dimmed, with the same reason. A category whose widgets are all unavailable is hidden.

Inside a category, each entry shows the widget's name and description and a size badge in cells (for example "2x1" is two cells wide and one tall). A widget already on your dashboard shows how many copies are placed, such as **(2 Placed)**, and tapping it adds another. A plugin widget goes on once, so once it is placed it is dimmed and labeled **Placed**.

Tap an available widget to add it. HelixScreen places it near where you long-pressed, or in the best free spot if that area is taken. If there is no room at the widget's usual size, it tries smaller sizes down to the widget's minimum before telling you there is not enough room.

The **Reset** button in the catalog header resets the whole dashboard (see [Resetting to Defaults](#resetting-to-defaults)), and the **From Printer** button copies a printer's own layout (see [Copying the Layout From a Printer's Own Screen](#copying-the-layout-from-a-printers-own-screen)).

![Widget Catalog: the category rows, each with its widget count](../../images/user/home-widget-catalog.png)

![Inside a category: widget rows with size badges and dimmed "Placed" entries](../../images/user/home-widget-catalog-category.png)

## Removing a Widget

1. **Tap** the widget you want to remove to select it, then tap it again to open its menu. You can also press and hold the widget, then lift your finger without moving it.
2. Tap **Remove** in the menu.
3. The widget is removed, and a **Widget removed** message appears for a few seconds with an **Undo** button. Tap **Undo** to put the widget back where it was, with its settings. If something has taken its spot, it goes to a free space on its page, and if there is no room it stays removed and says so. Opening the Widget Catalog, deleting a page or tapping **Done** ends the chance to undo.

Removing the first copy of a widget keeps its settings, so adding that widget back from the catalog brings them back. Extra copies are deleted along with their settings.

![The Temperature Graph widget's menu, with Configure and Remove](../../images/user/home-widget-trash.png)

## Configuring a Widget

Some widgets have settings you change from Edit Mode. The menu of one of these widgets has a **Configure** row above **Remove**. Widgets without settings show only **Remove**.

| Widget | What Configure does |
|--------|--------------------|
| **Temperatures** | Switches between Stack and Carousel display modes |
| **Fan Speeds** | Switches between Stack and Carousel display modes |
| **Temperature Sensors** | Opens the sensor list: tick one sensor for the single view or several for the Carousel, and pick an icon |
| **Fan** | Opens the fan picker, where you choose which fan to show |
| **Temperature Graph** | Opens a window where you turn sensors on and off and choose each series color |
| **Macro Button** | Opens a window with three tabs: **Macro** (pick the macro), **Appearance** (icon and color) and **Options** (**Require Confirmation?**, see [Macro Button confirmation](home-widgets.md#macro-button-confirmation)) |
| **Print Status** | Hides or shows the tips on the idle tile |
| **Tips** | Chooses whether lines sent by other programs on the printer replace the tips or mix in with them |
| **Printer Image** | Chooses which lights the light chip controls |
| **Humidity** and **Width Sensor** | Opens a card where you change the unit text after the number, or set it back to the default |
| **Filament Sensor** | Opens the sensor source picker: Auto, Runout, Toolhead or Entry |
| **Power** | Opens the device picker, where you choose the power device, its icon and its color |
| **LED Light** | Chooses which light the button controls, or **All lights** |
| **Toolhead** | Opens the Toolhead Presets page for the three preset buttons (see [Toolhead widget](home-widgets-controls.md#toolhead-widget)) |
| **Camera** | Opens the camera window: which webcam to show, rotation and flip (see [Camera widget](home-widgets-print.md#camera-widget)) |
| **Clog Detection** | Opens the Clog Detection settings: detection source, mode and thresholds |
| **Digital Clock** | Opens the **Clock Face** list: the text clock, analog dials, flip cards or nixie tubes, each with a preview (see [Clock faces](home-widgets.md#clock-faces)) |

The Z-Offset widget has no Configure row: its offset, baby steps and **Save** are on the widget itself (see [Z-Offset widget](home-widgets-print.md#z-offset-widget)).

### Your own icons

Every icon picker (Macro Button, Power, Temperature Sensors and the fan picker) lists your own pictures under **Your icons**, after the built-in icons. To add one:

- **From a computer:** upload it on the **Files** tab of [Web Setup](web-setup/files.md#custom-icons), or
- **From Mainsail or Fluidd:** put the file in the `helixscreen/icons` folder of the printer's configuration files, or copy it there over SSH (`~/printer_data/config/helixscreen/icons/` on most printers).

A picture is a PNG, JPG or BMP of at most 512 KB and 512 x 512 pixels; HelixScreen offers up to 64. The file name becomes the icon's name. A black-and-white or gray picture takes the tile's color like a built-in icon, and follows the theme and dark mode: transparent pixels are the background, and in a picture with no transparency, light pixels are the background and dark ones are the icon. A picture in color keeps its own colors in every theme; while one is selected, the color choice under it is turned off and says "This icon keeps its own colors." A square picture with the drawing filling most of it looks best.

If you delete a file a tile uses, the tile shows its usual icon again and keeps your choice, so putting the file back brings your icon back.

To configure a widget:

1. Enter Edit Mode and tap the widget to select it, then tap it again to open its menu.
2. Tap **Configure**.
3. For Temperatures, Print Status and Tips the setting switches at once, and choosing Configure again switches it back. Every other widget opens its picker or window, and your choice applies as soon as you make it.

![The macro picker, listing the printer's Klipper macros](../../images/user/home-macro-picker.png)

## Choosing a Page Layout

Each page can start from one of three ready-made layouts:

- **Glance**: a large Print Status card, the printer picture, temperatures, alerts and filament. Easy to read from across the room.
- **Balanced**: the standard home screen.
- **Pro**: everything at hand, with the temperature graph, bed mesh, fans, macros, console and Z offset. Only on screens 800x480 and larger.

To change the page you are editing, tap the **Layout** button in the navigation bar. Each card shows where that layout puts its widgets on your screen. Tap one to use it.

- If you arranged the page yourself, a **Replace this page?** dialog asks first. Widget settings, like the fan a Fan widget watches, stay.
- A page you have not changed keeps up with the layout. When an update improves the layout, or your printer gains hardware such as a filament system, the page updates itself. Once you move, resize, add or remove a widget on it, the page is yours and stays as you left it.
- The BigTreeTech K-Touch has only the Balanced layout, and no Layout button.

## Resetting to Defaults

Open the Widget Catalog (the **+** button) and tap **Reset** in its header. A **Reset Home Screen?** dialog asks you to confirm. This is a full reset:

- **All pages** collapse to a single page, and any extra pages you created are removed.
- Widget positions, sizes and the set of enabled widgets all return to the defaults.
- **Per-widget settings go too**: display modes, the fan each Fan widget watches, the macro on each Macro Button. The layout is rebuilt from scratch, not adjusted.

The default is made for your screen and your printer rather than being one arrangement stretched to fit. On a typical 800x480 landscape screen you get the **Printer Image** at top left, a row of nozzle and bed temperatures, fans and **Notifications** (in the corner) to its right, your filament system or humidity readout below that, the **Temperature Graph** down the right side and **Print Status** as a wide band across the bottom. Bigger screens get the same shape with more room and add **Tips** as a footer band. On a tool changer the nozzle and bed temperature tiles are left out of that row, because the **Tool Switcher** and the chips on the printer image already show each tool's temperature, and a gap is left beside the image. On a printer with five or more tools the **Tool Switcher** is wide enough for a button per tool, with its number, temperature and material, and the bed temperature and the chamber or filament readout sit beside it; the smallest screens (320x240 and 320x480) have no room for that. Portrait, ultrawide and very small screens have their own layouts: the 320x240 panel on the Creality Hi drops the printer image to make room for a taller Print Status card. Widgets your printer has no hardware for are left out, and cells nothing fits are left empty. Anything the default does not place is still in the Widget Catalog.

## Copying the Layout From a Printer's Own Screen

If a printer runs HelixScreen on its own display, that screen shares its home layout with the other screens that connect to it. When you add such a printer on another screen (a phone, a desktop, a second panel), its home screen starts as a copy of the printer's own layout instead of the default, and a message tells you so. Your widget settings come along: macros, LED, fan, sensor and camera choices. Widgets that only make sense for one screen (Network, Digital Clock, Lock Screen, Tips, Notifications and Shutdown/Reboot) are not copied, and the screen keeps its own. Screens differ in size, so tiles are fitted to your grid and may land a little differently.

This happens once, for a printer whose home screen you have never arranged on that screen. After that the layout is yours: changes on either screen never carry over to the other, and **Reset** gives you the default layout, not the printer's.

To copy it again later, open the Widget Catalog, tap **From Printer** and confirm **Copy Layout From Printer?**. This replaces the home layout on that screen, whether or not you changed it. If the printer's screen has not shared a layout, a message says "This printer's screen has not shared a layout". The button does not appear on the printer's own screen.

## Leaving Edit Mode

Tap **Done** in the navigation bar. The other navigation buttons are disabled while you edit. If something else takes you off the Home panel, Edit Mode exits automatically and saves your changes.

---

**Back to:** [Home Panel](home-panel.md) | [Widget Catalog](home-widgets.md)
