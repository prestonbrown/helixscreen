# Modal System (Developer Guide)

How the modal dialog system works internally and how to create new modals.

**Key files**: `include/ui_modal.h`, `src/ui/ui_modal.cpp`, `src/ui/components/ui_dialog.cpp`, `ui_xml/components/dialog_frame.xml`, `ui_xml/modal_dialog.xml`

---

## Architecture Overview

The modal system has four layers:

```
Modal class (C++ RAII lifecycle, show/hide, button wiring)
  |
  +-> ModalStack (singleton, z-order tracking, entrance/exit animations)
  |
  +-> ui_dialog (XML custom widget, theme-aware card background)
  |
  +-> dialog_frame (the titled card every dialog extends: header, scrolling body, footer)
  |
  +-> Reusable XML components:
        modal_button_row  (divider + 2-button footer, optional 3rd action)
        modal_header      (icon + title row, optional close button; dialog_frame's header)
        modal_dialog      (generic title/message dialog, a dialog_frame)
```

### How It Works

1. **C++ calls `modal.show(parent)`, `Modal::show_owned(...)` or `ComponentModal::show_owned("component")`**
2. A full-screen **backdrop** is created programmatically (semi-transparent overlay)
3. The XML component is instantiated via `lv_xml_create()` inside the backdrop
4. The dialog gets an **entrance animation** (scale + fade)
5. The **ModalStack** tracks the backdrop/dialog pair for z-ordering
6. On hide, an **exit animation** plays, then both backdrop and dialog are destroyed

**An open modal covers the navbar, E-stop included.** `ModalStack` holds the screen chrome under
its backdrops (`helix::ui::set_chrome_covered()`), so a tap meant to dismiss the modal cannot land
on a navbar button. The one exception is the E-stop's own confirmation, which calls
`Modal::set_covers_chrome(dialog, false)` so a second press on the E-stop reaches the button.

Backdrops are always created in C++, never in XML, so a dialog never ends up with two.

**On a 32-bit build a backdrop is a picture of the screen, taken without closing modals.** Where blur is on,
`helix::ui::create_fullscreen_backdrop()` snapshots the screen (`lv_snapshot_take()` in
`src/ui/effects/backdrop_blur.cpp#create_blurred_backdrop`) and shows it blurred and dimmed; the
image does not follow later changes by itself. A modal still in its exit animation when the next one opens would
stay in that image long after it is gone, so `Modal::show()` and `Modal::create_and_show()` take
the backdrop through `create_modal_backdrop()` (`src/ui/ui_modal.cpp#create_modal_backdrop`): it
hides every backdrop `ModalStack::exiting_backdrops()` lists for the one snapshot, then restores
them so their exit animation finishes. A caller replacing one dialog with another (the runout
dialog closing as a recovery dialog opens) needs no delay between `hide()` and the next show.

On 16-bit builds (CC1, AD5M, K1, Creator 5, ESP32...), whatever format their framebuffer
runs, on any display that renders RGB565, and once blur has failed, the backdrop is a plain
translucent dim layer instead (`create_dim_layer()`, decided by
`src/ui/effects/backdrop_blur.cpp#backdrop_uses_dim_layer`): what the dialog covers
(temperatures, position) stays live behind it, and it holds no frame. On a CC1 (armv7, 480x272)
it costs about 3 ms per redraw and no measurable CPU, and saves about 0.5 MB against a
picture. A dim layer has nothing to re-take. A picture does not track what
changes beneath it, so `NavigationManager` asks
`ModalStack::schedule_backdrop_refresh()` to re-take every visible modal's picture after a panel
switch, an overlay push or pop, a theme or light/dark switch, and the printer switcher appearing
in or leaving the navbar. The re-take waits a fixed 250ms (`kModalBackdropSettleMs`), long
enough for the 200ms overlay slide and the navbar's 180ms crossfade to finish; content a panel
fills in later than that is not in the picture until the next re-take. `ModalStack::refresh_backdrops()` re-takes them
lowest first, each into the buffer it already owns, with itself and every modal above it hidden.
A change beneath an open modal that navigation does not cover calls it directly.

---

## When to Use What

### Dialog or panel

**A dialog is for a confirmation or a one-word answer, with maybe an option or two.
Everything else is a slide-in panel, on every screen size.** On a 480x320 screen a dialog
leaves about 336x170 pixels for its content, so anything longer hides part of itself below
the edge.

| Mechanism | Use Case | Examples |
|-----------|----------|---------|
| **Dialog** (`Modal`) | A confirmation, a message with up to four answers, or one value to enter | Print cancel, Z-offset save, a filament fault, rename, WiFi password, a macro with one or two parameters |
| **Slide-in panel** (`OverlayBase`) | Settings, a list to pick from, a form, anything with a picture | Camera settings, network settings, print tune |
| **Panel** | Main navigation content | Home, controls, settings, print select |

- Settings in a slide-in panel apply right away, with no Save or Cancel. A form that composes
  one thing (a new filament, a spool) keeps its Save button.
- The page's own actions sit at its foot, with their words, at every size:
  `<page_action>` in `<overlay_panel-footer_actions>` (`UI_CONTRIBUTOR_GUIDE.md` § "page_action").
- Never answer "it does not fit" by letting a dialog scroll: that is the sign it is a panel.
- The `dialog-content` rule of `scripts/check_xml_rules.py` refuses a new dialog that holds a
  list, a scroll area of its own, more than one text field or more than two settings. Dialogs
  older than the rule are named in `scripts/dialog_content_baseline.txt`, which only shrinks:
  convert one, delete its line. A deliberate exception says `DIALOG_OK: <reason>` in the file.

**A question that is a dialog only while it is short** has one content builder and two forms.
An action prompt is a dialog unless its card would scroll (`prompt_opens_as_panel()`); the
pre-print filament check is a dialog for one problem and a panel for several
(`show_preflight_check()`). Their panels derive from `PendingQuestionOverlay`
(`include/ui_pending_question_overlay.h`): the user leaving by Back, Home or a navbar tab answers
as dismissing the dialog does, the owner closing it (`withdraw()`) answers nothing, and a panel
the app sweeps off the screen (a lost connection) or covers unasked comes back on top.

**A panel that opens by itself returns true from `opens_unasked()`.** The view it covers is told
`Suspended`, not `NavigateAway`, so a running calibration goes on and an edit is kept. The user
leaving from that panel still sends `NavigateAway`. `RecoveryFaultOverlay` is the example: a fault
is a dialog at any number of answers, and a panel only with the hub card. A dialog covers no
view, so it tells every open one with `IPanelLifecycle::on_fault_raised()`, where a view drops
what would otherwise finish by itself behind the fault. Code in
a view that can finish while covered closes its own root with `close()`: `go_back()` would pop
the panel on top.

**A page a screen opens from its own control, and resumes when the page closes, returns true from
`keeps_covered_view_running()`** (it is `opens_unasked()` by default). The screen under it is told
`Suspended` and wakes with `take_wake()`: Belt Tension's "Which belt is which?" page leaves a tuning
session running.

### A home tile's settings panel

`CameraSettingsOverlay` (`src/ui/home/camera_settings_overlay.cpp`, `ui_xml/camera_settings_overlay.xml`)
is the pattern for a tile's settings, opened by the gear while the user arranges the home screen:

- The tile returns the overlay from `PanelWidget::edit_settings_overlay()` in place of
  `on_edit_configure()`. `GridEditMode` shows it and holds the edit session, its page and the
  selected tile until the home screen is back in front. Leaving for another screen ends the
  session as it always does.
- The overlay saves each change as it is made
  (`PanelWidgetManager::save_widget_config()`), so no way out can lose one. It knows the tile
  by its ids only: the tile is rebuilt when the panel closes, and may be gone before.
- `HomePanel::on_activate()` hands the tile the saved config and builds it again on the next
  tick (`HomePanel::recreate_tile()`), so a tile needs no code of its own to show a change.

### How to convert the next one

1. Write the overlay: an `OverlayBase` subclass with `xml_component()`, a view extending
   `overlay_panel`, and `edit(panel_id, widget_id)` (or the thing being edited) called before
   `show()`. Load the values in `before_show()`, which runs on every open. The tree may be kept
   between opens, so nothing per-open belongs in `create()`.
2. Build it from what exists: `setting_*_row`, `choice_button`, `picker_option_row`. Rows a
   finger picks are `#touch_target_min` high where the screen has the room.
3. Save in the callback of each control. No Save or Cancel, unless the form composes one new
   thing.
4. For a home tile, override `edit_settings_overlay()` and `has_edit_configure()`, and drop
   `on_edit_configure()`. Anything else opens the overlay with `show()`.
5. Anything the panel runs (a camera, polling, a timer) stops in `on_deactivating()`, which also
   runs when another screen covers the panel or the display sleeps, and starts again in
   `on_activate()`. A print can start while the panel is open.
6. Measure with `ctl geom` at 480x272, 480x320, 800x480, 1024x600 and one portrait size: no
   scrolling with ordinary content, and no control that moves under the finger.
7. Delete the dialog's class and XML, its line in `scripts/dialog_content_baseline.txt`, and its
   rows in `scripts/toolhead_census.txt`, `scripts/esp32_xml_exempt_screens.txt` and
   `app_srcs.txt`. Move its tests to the panel.
8. A tile whose settings show on the tile itself (the temperature graph, the favorite macro)
   draws it beside the settings with `TilePreview` (`include/tile_preview.h`): the tile's own
   widget, inert, paused with the panel in `on_deactivating()`.

---

## Three Ways to Create Modals

The system supports three approaches, from simplest to most flexible.

### 1. Confirmation/Alert Helpers (no subclass, no custom XML)

For standard "title + message + buttons" dialogs, use the helper functions. These use the built-in `modal_dialog.xml` component.

> **Namespace:** every modal helper below lives in `namespace helix::ui` (declared in
> `include/ui_modal.h`). There is no `ui_modal_*` prefix. Snippets fully-qualify
> the calls; add a `using namespace helix::ui;` if you prefer the short form.

```cpp
#include "ui_modal.h"

// Confirmation dialog (two buttons: confirm + cancel). The callbacks are
// std::function, the dialog closes itself on a press, and owner_token gates
// all three callbacks.
helix::ui::ConfirmOptions opts;
opts.on_cancel = [this] { cancel_the_thing(); };
opts.owner_token = lifetime_.token();
dialog_ = helix::ui::modal_confirm(
    lv_tr("Delete File?"),
    lv_tr("This cannot be undone."),
    ModalSeverity::Warning,
    lv_tr("Delete"),
    [this] { delete_the_file(); },
    opts);

// Alert dialog (single OK button).
helix::ui::modal_alert(
    lv_tr("Tip of the Day"),
    lv_tr("You can long-press the home button..."),
    ModalSeverity::Info);
```

`helix::ui::modal_confirm()` returns the dialog widget pointer for callers that dismiss it programmatically. Hold it in a `helix::ui::WidgetRef`, which reads `nullptr` once the dialog is deleted, whoever deleted it:

```cpp
#include "ui_widget_ref.h"

class MyPanel {
    helix::ui::WidgetRef delete_dialog_;  // nullptr once the dialog is gone

    void show_delete() {
        delete_dialog_ = helix::ui::modal_confirm(...);
    }
};
```

> **Pass `on_dismiss` whenever the caller holds state the buttons are meant to resolve.**
> Backdrop click, ESC and `Modal::rebuild_top()` (XML hot reload, dev builds only) close
> the dialog without either button being pressed, so `on_confirm`/`on_cancel` never run. A
> re-entry guard, a pending-request flag, a stored dialog pointer or a queue entry left
> behind by that leaks, and the feature silently stops working with no log line to say why.
>
> The helpers are backed by an internal `ConfirmationModal` instance, so `on_hide()` is the
> always-fires resolve point and `on_dismiss` is called from it - deferred to the next tick,
> so a callback that closes another dialog cannot re-enter the teardown it was called from.
>
> `on_dismiss` means "closed by something other than you": every close that is not the
> caller's own `Modal::hide()` reports - a backdrop tap, ESC, a hot-reload rebuild, even a
> button press whose side carries no callback. The caller's own programmatic `hide()` does
> NOT fire it (each `hide()` entry point defaults to `Programmatic`, which `on_hide()` gates
> on), so closing the dialog from teardown cannot arm a deferred callback against a
> destructor that has already run. Nulling the stored handle first is still good hygiene,
> but it is not the only thing standing between a close and a use-after-free.
>
> **If the capture can die before the dialog, pass a lifetime token too.** The dialog
> outlives its exit animation, and a `std::function` capturing a panel that has since been
> destroyed is a use-after-free. Hand it a token from the owner's `AsyncLifetimeGuard`
> (`lifetime_.token()`) and the call is skipped once the owner is gone.
>
> **New code should prefer `modal_confirm()` / `modal_alert()`.** They take `std::function`
> throughout, attach nothing of the caller's to a widget, and close the dialog themselves -
> so a callback never has to guess at `Modal::get_top()` to dismiss the dialog it was fired
> from. Their `owner_token` also gates **all three** callbacks, not just the dismissal.

**Severity levels** control the header icon:
- `ModalSeverity::Info` -- blue info icon
- `ModalSeverity::Warning` -- yellow alert icon
- `ModalSeverity::Error` -- red octagon icon

### 2. `ComponentModal` (no subclass, custom XML)

For a modal with its own XML layout whose buttons are XML event callbacks, and no C++
hooks of its own:

```cpp
// Show a custom XML modal; ModalStack owns the instance
dialog_ = helix::ui::ComponentModal::show_owned("my_custom_modal");

// Find inputs, register keyboards...
lv_obj_t* input = lv_obj_find_by_name(dialog_, "name_input");

// Later, hide it
Modal::hide(dialog_);
```

The dialog has an owner, like every other modal: `Modal::hide(dialog)` runs the instance
teardown and `Modal::from_event()` resolves it. ESC closes it without pressing a button,
the same as a backdrop tap. A dialog whose buttons are wired in C++ to do more than close
it gets its own subclass instead (approach 3), with the wiring in `on_show()`:
`TelemetryInfoModal` (`include/ui_telemetry_info_modal.h`) is the smallest one.

The bare static `Modal::show("component")` factory, which leaves the dialog with no owner,
is for tests only: `scripts/check_growth_ratchets.py` refuses it, and the
`helix::ui::modal_show()` wrapper around it, anywhere under `src/` or `include/`.

### 3. Modal Subclass (custom XML + C++ logic)

For modals with complex behavior, subclass `Modal`:

```cpp
// ui_print_cancel_modal.h
class PrintCancelModal : public Modal {
public:
    using ConfirmCallback = std::function<void()>;

    const char* get_name() const override { return "Print Cancel"; }
    const char* component_name() const override { return "print_cancel_confirm_modal"; }

    void set_on_confirm(ConfirmCallback cb) { on_confirm_cb_ = std::move(cb); }

protected:
    void on_show() override {
        wire_ok_button("btn_primary");       // "Stop" button
        wire_cancel_button("btn_secondary"); // "Keep Printing" button
    }

    void on_ok() override {
        if (on_confirm_cb_) on_confirm_cb_();
        hide();
    }

private:
    ConfirmCallback on_confirm_cb_;
};
```

Usage:

```cpp
// In the panel that owns the modal
PrintCancelModal cancel_modal_;

void show_cancel_dialog() {
    cancel_modal_.set_on_confirm([this]() { execute_cancel(); });
    cancel_modal_.show(lv_screen_active());
}
```

The Modal destructor auto-hides if visible, so storing a `Modal` subclass as a member provides RAII cleanup for free.

---

## Modal Subclass API Reference

### Pure Virtuals (must implement)

| Method | Purpose |
|--------|---------|
| `get_name()` | Human-readable name for log messages |
| `component_name()` | XML component name passed to `lv_xml_create()` |

### Lifecycle Hooks (optional overrides)

| Hook | Default | When Called |
|------|---------|------------|
| `on_show()` | no-op | After modal is created and visible |
| `on_hide()` | no-op | Before modal is destroyed |
| `on_dismissed()` | no-op | After `on_hide()`, when the close was not a button's answer: backdrop tap, hot reload, a system sweep, or a programmatic `hide()` |
| `on_ok()` | `hide(ButtonPress)` | When primary button is clicked |
| `on_cancel()` | `hide(ButtonPress)` | When secondary button is clicked |
| `on_backdrop_tap()` | `hide(BackdropTap)` | On a tap on the backdrop. Override to ignore it while something in progress must stay up |
| `on_escape()` | `on_cancel()` | On ESC. Override it to close without acting (`hide(EscKey)`) when Cancel commits something: Abort, Resume, a saved preference |
| `on_tertiary()` | `hide(ButtonPress)` | Third button clicked |
| `on_quaternary()` | `hide(ButtonPress)` | Fourth button clicked |
| `on_quinary()` | `hide(ButtonPress)` | Fifth button clicked |
| `on_senary()` | `hide(ButtonPress)` | Sixth button clicked |

**`on_dismissed()` is where a subclass resolves state its buttons were meant to resolve.**
A button's answer closes with `hide(ModalCloseReason::ButtonPress)`; every other close reaches
`on_dismissed()` once. Override it when the caller holds a pending guard or the dialog previews a
change it must revert: `ExcludeObjectModal` reports a cancel, `LanAuthPromptModal` drops the
request. Cleanup that must run on every close, answered or not, belongs in `on_hide()`. A button handler that closes the dialog passes `ButtonPress`, or its close reads as a
dismissal.

### Button Wiring Helpers

Call these in `on_show()` to connect XML buttons to the hook methods:

```cpp
void on_show() override {
    wire_ok_button("btn_primary");         // -> on_ok()
    wire_cancel_button("btn_secondary");   // -> on_cancel()
    wire_tertiary_button("btn_tertiary");  // -> on_tertiary()
    // ...etc
}
```

The button names must match `name="..."` attributes in your XML. These use `lv_obj_find_by_name()` internally.

**`wire_*_button()` is self-sufficient.** Each call:
1. Sets `user_data` on the button to `this` (the Modal instance)
2. Adds a direct `LV_EVENT_CLICKED` handler that routes to the corresponding virtual method

This means **no XML callback attribute is needed** on the button. `modal_button_row` can omit `primary_callback` / `secondary_callback` entirely when using a Modal subclass:

```xml
<!-- Preferred for Modal subclasses - no callback attributes needed -->
<modal_button_row primary_text="Save" secondary_text="Cancel"/>
```

The generic XML callbacks (`on_modal_ok_clicked`, `on_modal_cancel_clicked`) are retained for XML that names them on a dialog shown without `wire_*_button()`.

If both an XML callback and `wire_*_button()` are present on the same button, the handler may fire twice - this is safe because `hide()` guards against double-execution.

### Finding the instance from an XML callback

An XML `<event_cb callback="...">` handler is registered once per process with
`lv_xml_register_event_cb()` and arrives with no `this`. The one sanctioned way for it to
reach its instance is `Modal::from_event<T>(e)`: the widget that fired is walked up to the
dialog `ModalStack` tracks, and that entry's owner is returned when it is a `T`. A widget a
modal parents outside its dialog (a dropdown's list, the keyboard) resolves to the modal on
top. Two instances of one class can be open at once, each answering for its own widgets.

```cpp
class ExampleModal : public Modal {
  public:
    const char* component_name() const override { return "example_modal"; }
    HELIX_KIND_TAG(ExampleModal) // what from_event<ExampleModal>() compares; no RTTI
    // ...
};

lv_xml_register_event_cb(nullptr, "on_example_modal_close", [](lv_event_t* e) {
    if (auto* self = Modal::from_event<ExampleModal>(e)) {
        self->hide();
    }
});
```

`HELIX_KIND_TAG(Self)` (`include/helix_type_tag.h`) is required: a subclass without it keeps
`helix::kUndeclaredKind`, so `from_event<T>()` returns nullptr for every `T` and logs the
mismatch. The untyped `Modal::from_event(e)` returns the owner without the check. A dialog
from the bare static `Modal::show()` factory (tests only) has no owner and resolves to nothing, as does a
modal that is already closing.

Overlays have the same shape: `OverlayBase::from_event<T>(e)` answers the open overlay whose
tree holds the widget, on top of the stack or buried under another, from the create inside
`show()` until `destroy_overlay_ui()` or `cleanup()`.

A `static Foo* active_instance_` pointing at "the current instance" is the pattern this
replaces: it cannot tell two open instances apart, and it goes stale when an owner destroys
a modal without `hide()`. `scripts/check_growth_ratchets.py` refuses new ones.

### Protected Members

| Member | Type | Purpose |
|--------|------|---------|
| `backdrop_` | `helix::ui::WidgetRef` | The full-screen backdrop overlay (reads `nullptr` once deleted) |
| `dialog_` | `helix::ui::WidgetRef` | The dialog card widget |
| `parent_` | `lv_obj_t*` | Parent passed to `show()` |

### Helper: `find_widget(name)`

Convenience wrapper for `lv_obj_find_by_name(dialog_, name)`. Use in `on_show()` for custom widget access.

---

## XML Components

### `ui_dialog` (Custom Widget)

The base container for all modal dialog cards. Registered as a custom LVGL XML widget that provides:

- Theme-aware background color (adapts to light/dark mode via `ThemeManager`)
- Zero padding, zero border, zero shadow by default
- Rounded corner clipping (for full-bleed bottom buttons)
- Disabled state at 50% opacity

Inputs need no dialog-specific styling: fields are unfilled and outlined, so they read on the
dialog's `elevated_bg` the same way they read on a card or the screen.

Usage in XML:

```xml
<view name="my_modal"
      extends="ui_dialog" width="70%" height="content" align="center"
      flex_flow="column" style_flex_main_place="start" style_pad_gap="0">
  <!-- content here -->
</view>
```

### `dialog_frame`

The titled card a dialog extends (`ui_xml/components/dialog_frame.xml`). It wraps `ui_dialog`
and owns everything a dialog repeated by hand: the card (`width`, default `70%`;
`style_max_height="85%"`; a column with no gap), the header (a `modal_header`: the icon, then
the title, left-aligned), a body column padded `#space_lg` on the sides and bottom with a
`#space_md` gap and capped at `#dialog_content_max` (it scrolls past that), and a footer for
the button rows. A dialog supplies its content and its buttons, nothing else.

**Props:**

| Prop | Default | Meaning |
|------|---------|---------|
| `title`, `title_tag` | "" | The title, and its translation key when the key differs from the text |
| `title_subject` | unset | A string subject that retitles the dialog live; unset binds nothing |
| `icon`, `icon_variant` | "", `primary` | An icon name shown before the title (empty shows none) and its color variant (`primary`, `warning`, `danger`, `success`, `accent`...) |
| `width` | `70%` | The card's width |
| `hide_close`, `close_callback` | `true`, "" | Pass `hide_close="false"` and a registered callback for an X after the title |

**Slots** (declared in its `<api>`, see [LVGL9_XML_GUIDE.md](LVGL9_XML_GUIDE.md#slots-filling-a-component-from-outside)):

| Slot | Host | What goes there |
|------|------|-----------------|
| `body` (default) | `dialog_body` | Every widget child of the view. Restyle the body on its slot tag: `<dialog_frame-body style_flex_cross_place="center">` |
| `footer` | `dialog_footer` | The `<modal_button_row>`(s), in `<dialog_frame-footer>`. Hidden while empty |
| `header_extra` | `header_extra` | Widgets between the title and the X, in `<dialog_frame-header_extra>`. Hidden while empty |

The frame names its own parts `dialog_header`, `dialog_icon`, `dialog_title`, `dialog_body` and
`dialog_footer`; names inside the body and footer belong to the dialog and keep working.
`dialog_title` is `kModalTitleWidgetName`, the widget code and tests read as the modal's
title. C++ that fills the body at runtime asks `lv_xml_component_get_slot(dialog, nullptr)`
for it rather than finding a container by name.

```xml
<view name="bed_mesh_rename_modal" extends="dialog_frame" title="Rename Mesh Profile" icon="pencil">
  <dialog_frame-body>
    <text_input name="rename_new_name_input" width="100%" height="#input_height"
                placeholder_text="New profile name"/>
  </dialog_frame-body>
  <dialog_frame-footer>
    <modal_button_row primary_text="Rename" secondary_text="Cancel"
                      primary_callback="on_bed_mesh_rename_confirm"
                      secondary_callback="on_bed_mesh_rename_cancel"/>
  </dialog_frame-footer>
</view>
```

**Severity icons are props.** A dialog whose icon depends on a severity takes it as `icon` and
`icon_variant`, which the caller sets when it creates the dialog, as
`helix::ui::ModalDialogAttrs` does for `modal_dialog`. There are no hidden per-severity icons
to toggle. A test that needs the icon checks the shown glyph (`visible_glyphs()` in
`tests/unit/test_dialog_frame.cpp`), not a named `icon_*` widget.

**When a dialog stays on `ui_dialog`.** Only when it is not a titled card with a body and
buttons: `pin_entry_modal`, whose card changes width and puts its keypad beside the dots on the
smallest screens, and whose keys would not show on the dialog color. It still takes `modal_header`. Such a dialog says why in its XML.

### `modal_button_row`

Reusable button footer with divider. Provides the standard "secondary | primary" layout, plus an optional third (tertiary) leading action.

**API props:**

| Prop | Type | Default | Description |
|------|------|---------|-------------|
| `primary_text` | string | "OK" | Primary (right) button label |
| `secondary_text` | string | "Cancel" | Secondary (left) button label |
| `primary_callback` | string | -- | Registered XML callback name |
| `secondary_callback` | string | -- | Registered XML callback name |
| `primary_tag` / `secondary_tag` | string | "" | Translation tag for the label |
| `primary_icon` / `secondary_icon` | string | "" | Optional leading icon name |
| `primary_variant` / `secondary_variant` | string | "primary" / "secondary" | Button style variant (`primary`, `danger`, ...) |
| `primary_solid` | string | "true" | `"false"` with `primary_variant="secondary"` leaves no button standing out |
| `hide_secondary` | string | "false" | Pass `"true"` to hide the secondary button |
| `secondary_show_subject` | string | "" | Subject carrying 1 shows the secondary button and its divider |
| `primary_subject` / `secondary_subject` | string | "" | Subject-bound caption in place of the static text |
| `primary_moves_machine` / `secondary_moves_machine` | string | "false" | `"true"` installs the toolhead guard on that button (rows where it runs a filament op) |
| `primary_enable_subject` | string | "" | Subject carrying 1 enables the primary button, 0 disables it |
| `*_user_data` | string | "" | User data on each button's event |
| `tertiary_text` | string | "" | Optional third (leading) action label |
| `tertiary_callback` | string | "" | Registered XML callback for the tertiary button |
| `tertiary_tag` | string | "" | Translation tag for the tertiary label |
| `tertiary_icon` | string | "" | Optional icon for the tertiary button |
| `tertiary_variant` | string | "secondary" | Tertiary button style variant |
| `hide_tertiary` | string | "true" | Hidden by default; pass `"false"` to reveal it |
| `tertiary_show_subject` | string | "" | Subject carrying 0 hides the tertiary button and its divider |
| `quaternary_text` / `_tag` / `_callback` / `_icon` / `_variant` | string | "" / "secondary" | Optional fourth action, leftmost |
| `hide_quaternary` | string | "true" | Pass `"false"` to reveal the fourth action |
| `primary_name` / `secondary_name` / `tertiary_name` / `quaternary_name` | string | `btn_primary` ... | Widget names, for C++ lookups and `wire_*_button()`; set them when a dialog has several rows |
| `primary_hide_subject` | string | "" | Subject carrying 1 hides the primary button and the divider before it |
| `primary_disable_subject` / `secondary_disable_subject` | string | "" | Subject carrying 1 disables that button (the inverse of `primary_enable_subject`) |
| `primary_accent_subject` | string | "" | Subject carrying 1 rings the primary button with `styles.accent_outline` |

A dialog that shows different buttons per state uses one `modal_button_row` per state, each
with a `name` and a `bind_flag_if_*` child on the instance (`ui_xml/debug_bundle_modal.xml`).
Each row carries its own top divider, so there is no shared `divider_horizontal` above them.
Subject props resolve in `modal_button_row`'s scope plus globals, so a subject declared in
the calling component's own `<subjects>` cannot be passed in.

**Row height.** The row fixes every button at `#modal_button_height`, not `#button_height`.
The two match at every breakpoint except micro (480x272), where `#button_height` is 26px and
`#modal_button_height` is 44px: a dialog's confirm/cancel pair is the one control the user must
hit, so it stays a full touch target on the smallest screen. A hand-built footer shaped like the
row (`network_test_modal`, `update_download_modal`) and any action button standing in the
footer's place (the runout dialog's Load/Unload/Purge and Use Another Toolhead buttons,
`ui_xml/runout_guidance_modal.xml`) sets `height="#modal_button_height"` too. The chrome-budget
gate recognizes a hand-built row by either height token. `helix::ui::fit_dialog_to_screen()`
(`src/ui/ui_modal.cpp#fit_dialog_to_screen`) gives the taller row its room by shrinking the
content scroll area, and the measured content caps below already include the 44px row.

Use `primary_variant="danger"` (not a color override) for destructive primaries. The
tertiary button is hidden by default so existing two-button callers are unaffected; a
hidden flex child drops out of layout entirely.

Usage in XML:

```xml
<modal_button_row
    secondary_text="Cancel" secondary_callback="on_my_cancel"
    primary_text="Delete" primary_callback="on_my_confirm"
    primary_variant="danger"/>
```

The component renders as (tertiary revealed):

```
+--[divider_horizontal]-------------------+
| [Reset]  [Cancel]    |    [Delete]      |
+-----------------------------------------+
```

Buttons are edge-to-edge with zero radius, matching the `modal_dialog.xml` style.

### `modal_header`

Reusable icon + title row for modal headers, and the header `dialog_frame` builds. An empty
`icon_src` hides the icon as `hide_icon="true"` does. Its `extra` slot (`header_extra`, hidden
while empty) takes widgets between the title and the X: `<modal_header-extra>`, or
`<dialog_frame-header_extra>` through the frame.

**API props:**

| Prop | Type | Default | Description |
|------|------|---------|-------------|
| `icon_src` | string | "" | Icon name (e.g., "alert", "alert_octagon") |
| `icon_variant` | string | "accent" | Icon color variant |
| `hide_icon` | string | "false" | Title-only modals pass `"true"` to drop the leading icon |
| `title` | string | "" | Header text |
| `title_tag` | string | "" | Translation tag |
| `title_subject` | string | -- | Bind the title to a subject (attribute dropped when omitted) |
| `hide_close` | string | "true" | Pass `"false"` to show a close (X) button |
| `close_callback` / `close_user_data` | string | "" | Registered XML callback fired by the close button, and its user data |
| `icon_name` / `title_name` / `close_name` | string | `header_icon` / `header_title` / `btn_close` | Widget names for C++ lookups |

Usage in XML:

```xml
<modal_header icon_src="alert_octagon" icon_variant="danger"
              title="Factory Reset" title_tag="Factory Reset"/>
```

### `modal_dialog`

The generic title + message dialog used by `helix::ui::modal_confirm()` and `helix::ui::modal_alert()`: a `dialog_frame` with one wrapped `dialog_message` in its body and one `modal_button_row` in its footer. Severity and captions are per-dialog attrs (`icon`/`icon_variant`, mapped from the `ModalSeverity`, plus `primary_text`, `secondary_text`, `hide_secondary`, `primary_variant`), built by `helix::ui::ModalDialogAttrs`, so stacked dialogs never share caption state.

You rarely interact with `modal_dialog` directly. Use `helix::ui::modal_confirm()` or `helix::ui::modal_alert()` instead.

---

## Standard Modal XML Template

When creating a new modal with custom layout, follow this template:

```xml
<?xml version="1.0"?>
<!-- Copyright (C) 2025-2026 356C LLC -->
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- NOTE: Backdrop created programmatically by Modal system -->
<component>
  <view name="my_feature_modal" extends="dialog_frame" title="My Title" icon="alert" icon_variant="warning">
    <text_body name="my_feature_message" width="100%" text="Some message here" long_mode="wrap"/>
    <dialog_frame-footer>
      <modal_button_row secondary_text="Cancel" secondary_callback="on_my_cancel"
                        primary_text="Confirm" primary_callback="on_my_confirm"/>
    </dialog_frame-footer>
  </view>
</component>
```

Key rules:
- Always `extends="dialog_frame"`; `extends="ui_dialog"` only for the shapes listed under
  [`dialog_frame`](#dialog_frame), with the reason in a comment. Never plain `lv_obj` or `ui_card`
- Never include a backdrop in XML (comment: "Backdrop created programmatically by Modal system")
- The title, icon and close button are frame props, never a hand-built header row
- Content goes in the body; anything that must not scroll still belongs inside it (see the
  next section); button rows go in `<dialog_frame-footer>`
- Use `modal_button_row` for standard two-button footers
- Use design tokens for all spacing (`#space_lg`, `#space_md`, etc.)
- `title_tag` only when the translation key differs from `title`

### Height budget: the `#dialog_content_*` ladder family

The card cap and the content cap are ONE piece of arithmetic, shared by every
modal: the card is `height="content"` capped at **85% of the screen**, and the
scrollable body is capped at a token whose per-breakpoint values were measured
as (85% cap − that shape's chrome). There is no flex-shrink in LVGL, so a card
whose children total more than its cap clips its LAST child off the bottom -
the button row - and the modal cannot be dismissed.

Pick the token by the card's chrome shape (values in `ui_xml/globals.xml`):

| Token | Card shape | Measured on |
|-------|------------|-------------|
| `#dialog_content_max` | header + divider + scroll area + divider + ONE button row | `modal_dialog` |
| `#dialog_content_pinned_max` | …plus ONE pinned block below the scroll area (a diagram, a status row) | `ams_loading_error_modal` |
| `#dialog_content_recovery_max` | header + scroll area + ONE button row, on a card with a 2px border | `klipper_recovery_dialog`, set on its `dialog_frame-body` |

The micro values carry the 44px `#modal_button_height` row in their measured chrome:
`#dialog_content_pinned_max` is 103px there and `#dialog_content_recovery_max` 135px, with the
card cap still 85% of the screen. A change to the footer row's height at any breakpoint means
re-measuring these two ladders at that breakpoint (the comment above each in `globals.xml`
lists the measured chrome per breakpoint).

- `dialog_frame` is the `#dialog_content_max` shape: its body is the scroll area, capped at
  that token, and its footer holds the one button row. Content in the body is correct by
  construction.
- The scroll area is for a long message (a fault text, a shutdown reason), and pinning a block
  below it is the exception. Content that needs scrolling to fit is a panel, not a dialog
  ([Dialog or panel](#dialog-or-panel)).
- Never raise a card above 85% to fit extra chrome (#1277). The
  chrome-budget lint rule (`modal-chrome-budget` in `scripts/check_xml_rules.py`) flags
  both the raised cap and an unbudgeted block below a scroll area. It counts the container a
  component's `footer` slot targets (`dialog_footer`) as the button row, so a frame's footer
  passes, while a block placed between the body and the footer is still flagged.
- A shape beyond one extra block (action_prompt's diagram + wrapping rows +
  footer) fits no single ladder: measure it at every breakpoint with
  `ctl demo` + `ctl geom` and mark the file `MODAL_CHROME_OK`.

---

## Holding a dialog handle

A `ComponentModal::show_owned()` or `modal_confirm()` handle you keep is a `helix::ui::WidgetRef`
(`include/ui_widget_ref.h`), never a raw `lv_obj_t*`. The handle hooks the dialog's own
`LV_EVENT_DELETE`, so it reads `nullptr` once the dialog is gone by any route: a button, a
backdrop tap, ESC, a hot-reload rebuild, the screen being deleted out from under it, or
`ModalStack::clear()` at shutdown. A raw pointer keeps the dead address, and an `if
(dialog_) return;` re-entry guard then swallows every later press.

```cpp
#include "ui_widget_ref.h"

class ControlsPanel {
    helix::ui::WidgetRef motors_dialog_;

    void confirm_disable_motors() {
        if (motors_dialog_) {
            return; // still up; reads nullptr the moment the dialog is deleted
        }
        motors_dialog_ = helix::ui::modal_confirm(
            lv_tr("Disable Motors?"),
            lv_tr("Release all stepper motors."),
            ModalSeverity::Warning, lv_tr("Disable"), on_confirm, opts);
    }
};
```

> **A handle tells you the dialog is gone, not that it is closed.** `Modal::hide()` starts
> a 150ms exit animation, and the handle stays set until the tree is actually deleted at
> the end of it. A caller whose guard must open at the close itself clears the handle in
> `on_dismiss` (and `on_cancel`/`on_confirm` when it passes them), which is what
> `show_low_ram_resonance_warning()` and `show_motors_off_confirm()` do for their callers.
>
> `Modal::hide()` disarms the tree on the way out (`Modal::disarm_tree`), so a click can no
> longer reach hand-wired `wire_button_with()` callbacks. A teardown that never goes
> through `hide()` leaves the tree armed until it is deleted, so whatever those callbacks
> capture must outlive the dialog. The helper forms (`modal_confirm()`/`modal_alert()`)
> avoid the question entirely: their callbacks are std::function copies gated by
> `owner_token`, not pointers attached to widgets. If the callbacks capture something that
> dies with the owner, own a `Modal` subclass and let its teardown run instead.
>
> `WidgetRef` neither copies nor moves (the hook's user_data is its address): hold it as a
> member of an owner that does not move. A value-type record that is moved into a container
> holds a `helix::ui::WeakWidget` instead.

---

## ModalStack Internals

`ModalStack` is a singleton that tracks all active modals for:

- **Z-ordering**: Multiple stacked modals maintain correct visual order
- **Top-modal queries**: `Modal::get_top()` returns the topmost dialog
- **Animation state**: `mark_exiting()` prevents double-hide during exit animation; `exiting_backdrops()` lists the backdrops still fading out, which a new modal's blurred snapshot leaves out
- **Backdrop-to-dialog mapping**: Links each backdrop to its dialog
- **Owner tracking**: Records the `Modal*` that shows each dialog, so a dialog can be traced back to the C++ instance behind it

You should not interact with `ModalStack` directly. Use the `Modal` class API instead.

### Modals stay above overlays

Modals and overlays are both children of the active screen, so their order on screen is
the order they were created. `NavigationManager::push_overlay` therefore raises every
visible modal back above the overlay it just brought forward
(`ModalStack::raise_visible_to_foreground`), and closing a modal raises the ones still
visible. An overlay pushed while a dialog is up appears beneath it.

### Focus goes back where it was

With a keyboard attached the app has a default input group, and a tap focuses whatever it
lands on in it, so a tap on a dialog's control leaves the focus inside the dialog. Left to
LVGL, taking the dialog's controls out of the group on close would move that focus to the
group's previous member, often the last row of the screen behind, whose scroll-on-focus
scrolls that screen to its end. Every close path (`Modal::hide`, the owner-less hide, an
instance destroyed while it shows) calls `ModalStack::return_focus` first: the focus goes
back to what held it when the dialog opened, without scrolling to it. When that is gone,
hidden (an overlay that closed while the dialog showed), disabled, or a text field whose
keyboard is down (its focus would raise the keyboard again), nothing holds the focus until
the next key or tap. A dialog opened from another inherits where that one's focus goes back
to, so the dialogs can close in either order. The screen behind stays scrolled as the user
left it.

### Tags: app modals and plugin dialogs

Each stack entry may carry a tag: empty for the app's own modals, the plugin id for a
plugin dialog or confirm (`ModalStack::set_tag`). `has_visible_untagged()` answers "is an
app dialog up", and `top_visible_tag()` names the plugin whose dialog is on top. Plugin
surfaces wait while any app cover is up, which `include/ui_presentation_gate.h#app_blocked`
decides (untagged modals, the PIN pad's external cover, the lock screen, the abort and
busy screens). App code never waits: an app modal always opens on top. The plugin side is
`PLUGIN_DEVELOPMENT.md` §8, Presentation order.

### Why the stack records an owner

The two `hide` overloads do different amounts of work. Instance `Modal::hide()` runs the
full teardown - `lifetime_.invalidate()`, `user_data` clearing, `on_hide()`. Static
`Modal::hide(lv_obj_t*)` only animates the widgets away.

Most callers reach for the static one as `Modal::hide(Modal::get_top())` and cannot know
whether the dialog on top belongs to a `Modal` subclass. The static overload looks the
owner up and delegates, so both spellings tear a modal down identically **when the dialog
has an owner**; without that, the subclass's `on_hide()` would never run.

The confirmation and alert helpers are owned. Each one builds an internal
`ConfirmationModal` (`src/ui/ui_modal.cpp`), so `on_hide()` runs, `lifetime_` is
invalidated, and a dismissal is reported through `on_dismiss` - see "Three Ways to Create
Modals" above.

One-shot modals are owned by their stack entry. `Modal::show_owned()` (or the
`assume_ownership()` call inside a class's own show helper) hands the instance to
the entry that tracks its widgets; the entry frees it when it goes - one tick
after the exit animation on a normal close, immediately in `clear()`. So a
teardown that bypasses `hide()` (`ModalStack::clear()` at a soft restart,
`hide()`'s untracked-backdrop early return) still frees it (#1382); a modal must
never delete itself from `on_hide()`. A modal that is reshown stays owned by its
member or `unique_ptr` holder and uses plain `show()`.

The bare static `Modal::show()` factory, which only tests still call, is the shape with no owner: it pushes with
`owner = nullptr`, so there is nothing to delegate to and the static teardown is all that
runs. It never reaches `on_hide()`, and there is no `lifetime_` to invalidate because
there is no instance to own one. **A dialog shown that way cannot tell anyone it was
dismissed.**

`Modal::rebuild_top()` (the `HELIX_HOT_RELOAD=1` path) uses the owner differently - an
instance-backed modal is hidden rather than rebuilt, because re-creating it from XML alone
would skip `on_show()` and the subclass's button wiring and leave a dialog whose buttons do
nothing.

Instance `hide()` clears the owner before invoking `on_hide()`, so a hook that itself calls
the static overload is not delegated straight back into the same `hide()`. An owned
instance is not freed at that point - only when the entry leaves - so `on_hide()` bodies
must not assume destruction has begun.

### Animations

- **Entrance**: 250ms scale (85% to 100%) + fade in, with slight overshoot bounce
- **Exit**: 150ms scale down + fade out, then backdrop and dialog are destroyed
- Constants match `globals.xml` animation tokens (`anim_normal`, `anim_fast`)

---

## Advanced Patterns

### Modals with Dynamic Content

For modals that manage their own subjects and complex state:

```cpp
class DynamicContentModal : public Modal {
    SubjectManager subjects_;       // RAII subject lifecycle
    helix::Subject color_subject_;  // Bound to XML elements
    char color_buf_[32] = {0};      // String buffer for subject

    const char* get_name() const override { return "Dynamic Content Modal"; }
    const char* component_name() const override { return "dynamic_content_modal"; }

    void on_show() override {
        init_subjects();
        update_ui();
    }

    void on_hide() override {
        deinit_subjects();
    }
};
```

> **Note:** The AMS slot editor is not a modal: it is `AmsEditOverlay`, a
> NavigationManager overlay (`include/ui_ams_edit_overlay.h`) whose colors open
> the color page (`ColorPickerPage`), another overlay. The spool editor
> (`SpoolEditOverlay`) and the catalog picker (`FilamentCatalogPickerOverlay`) are
> overlays too: a form that composes one thing is a slide-in panel with a header
> Save (`FormPanelOverlay`), and Back with edits asks first. The color picker is
> a page too (`ColorPickerPage`, opened through `ColorPickerPanel` by hosts whose pick
> has a consequence).

### Modals with Many Buttons (RunoutGuidanceModal)

The hook system supports up to 6 buttons. Wire each to a named hook:

```cpp
void on_show() override {
    wire_ok_button("btn_load_filament");        // -> on_ok()
    wire_cancel_button("btn_resume");           // -> on_cancel()
    wire_tertiary_button("btn_cancel_print");   // -> on_tertiary()
    wire_quaternary_button("btn_unload");       // -> on_quaternary()
    wire_quinary_button("btn_purge");           // -> on_quinary()
    wire_senary_button("btn_ok");               // -> on_senary()
}
```

Some buttons can choose not to hide the modal (useful for "purge" that can be repeated):

```cpp
void on_quinary() override {
    if (on_purge_) on_purge_();
    // Don't call hide() - user may want to purge multiple times
}
```

**Subject-driven conditional sections.** The six button hooks are only half the story - which
buttons and rows are even visible is driven by XML bindings on C++-owned global subjects that
`RunoutGuidanceModal` sets before each `show()`, not by hiding/showing widgets from C++:

- `runout_autofeed_capable` (0/1) - set where `IRunoutReload::runout_reload()` (else `recovers_filament_on_resume()`) says Resume loads the head.
  When 1 (autofeed, e.g. Snapmaker U1), the manual Load/Unload/Purge row is hidden entirely and
  Resume reads "Load & Resume" (`runout_resume_text`), because Resume alone recovers the runout.
  The message is `runout_refill_message`, which names the head and the feeder to refill;
  `runout_refilled` is 1 once a feeder that read empty holds filament again. The handler sets it
  back to 0 when its dialog closes, so the home tile's dialog keeps the manual row.
- `runout_manual_reload` (0/1) - Resume cannot load this head (`RunoutReload::ByHand`, or `Load` on a
  backend whose other heads load on Resume): the message says how to, over the manual row, and Resume
  is never held back.
- `print_state_enum` - also hides the manual row while `== 1` (printing; Load/Unload/Purge mid-print
  destroys the print), and swaps the Close button row for a Cancel Print / Resume Print row while
  `== 2` (paused).
- `runout_is_advisory` (0/1) - swaps the warning icon (`alert`) for a neutral one (`filament`)
  when the dialog was opened by a deliberate user tap rather than an actual runout. Owned by
  `RunoutGuidanceModal`; every show site must call `set_advisory()` itself since the subject is
  static and outlives any one show - inheriting the previous call's value would latch it.

All three live in `ui_xml/runout_guidance_modal.xml` as `<bind_flag_if_eq>` /
`<bind_flag_if>` bindings, not `on_show()` visibility toggles - see rule 2 in the root
`CLAUDE.md`'s declarative-UI table.

### Modals with Keyboard Input (WiFi Password)

Use `helix::ui::modal_open_keyboard()` to focus a modal's text field and raise the keyboard for it:

```cpp
void on_show() override {
    lv_obj_t* textarea = find_widget("password_input");
    helix::ui::modal_open_keyboard(dialog(), textarea);
}
```

### Modals with Custom Button Styling

In XML, use `primary_variant` on `modal_button_row` for destructive actions:

```xml
<modal_button_row
    secondary_text="Keep Printing"
    secondary_callback="on_dismiss"
    primary_text="Stop"
    primary_callback="on_confirm"
    primary_variant="danger"/>
```

---

## Checklist: Adding a New Modal

1. **Choose approach**: Helper function, `ComponentModal`, or subclass? Pick a
   subclass when a dismissal has to be observable (the caller holds a guard, flag or
   pending entry that the buttons are supposed to clear), or when the callbacks capture
   something shorter-lived than the dialog. Helper otherwise. This is a lifetime question,
   not a question of how many buttons the dialog has.
2. **Create XML** in `ui_xml/` using `extends="dialog_frame"`, with a `modal_button_row` in `<dialog_frame-footer>`
3. **Register callbacks** via `lv_xml_register_event_cb()` in your C++ code (the XML itself registers on first use; no list to edit); a callback reaches its instance with `Modal::from_event<T>(e)`, so declare `HELIX_KIND_TAG(T)` in the class
4. **If subclass**: Create header in `include/`, implement `get_name()` and `component_name()`
5. **Wire buttons** in `on_show()` using `wire_ok_button()` / `wire_cancel_button()`
6. **Store the modal** as a member (subclass) or its dialog in a `helix::ui::WidgetRef` (`ComponentModal`, helpers)
7. **Test**: a backdrop-tap dismissal leaves the handle `nullptr` and the caller's guard open

---

## Async Callback Safety

Modal subclasses that make asynchronous API calls (WebSocket, HTTP, Moonraker) need protection against callbacks arriving after the modal is dismissed.

The `Modal` base class provides `lifetime_` (a `helix::AsyncLifetimeGuard`) that handles this automatically:

```cpp
void MyModal::start_operation() {
    auto token = lifetime_.token();
    api->fetch([this, token]() {
        if (token.expired()) return;       // Modal dismissed
        lifetime_.defer([this]() {         // Safe main-thread update
            lv_subject_set_int(&result_subject_, 1);
        });
    });
}
```

> Inside a subclass this is `lifetime_`, invalidated for you by `hide()`. The helpers take
> the *caller's* token instead - `owner_token`
> on `modal_confirm()` / `modal_alert()` - because the thing that can die early there is the
> caller, not the modal. Only the bare static `Modal::show()` factory has no protection at
> all, which is why app code may not call it.

`Modal::hide()` calls `lifetime_.invalidate()` before `on_hide()`, so all outstanding tokens expire automatically. Your `on_hide()` override does **not** need to manually invalidate - just handle observer cleanup and state reset.

For cancel-and-retry scenarios (e.g., user clicks "Test Connection" again while a test is in flight), call `lifetime_.invalidate()` explicitly before starting the new operation:

```cpp
void MyModal::handle_retry() {
    lifetime_.invalidate();               // Cancel previous callbacks
    auto token = lifetime_.token();       // Fresh token
    api->test([this, token]() { ... });
}
```

See `include/async_lifetime_guard.h` for the full API documentation.

---

## Free-function Wrappers

The `helix::ui::modal_*()` free functions are thin inline wrappers around the `Modal`
class, provided for convenience. All live in `include/ui_modal.h`, `namespace helix::ui`:

| Free function | Underlying |
|--------|---------|
| `helix::ui::modal_hide(dialog)` | `Modal::hide(dialog)` |
| `helix::ui::modal_get_top()` | `Modal::get_top()` |
| `Modal::any_visible()` | (static method; no free-function wrapper) |
| `helix::ui::modal_init_subjects()` | modal XML callback registration |

Use the `Modal::` class methods or the `helix::ui::modal_confirm()` / `helix::ui::modal_alert()` helpers. Subject to the rule in "Three Ways to Create Modals": if the dialog needs custom content rather than title + message + buttons, own a `Modal` subclass instead.
