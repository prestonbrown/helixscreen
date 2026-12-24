---
paths:
  - "src/ui/**/*"
  - "ui_xml/**/*"
  - "include/ui_*.h"
---
# Declarative UI

**DATA in C++, APPEARANCE in XML, Subjects connect them.**

**Absolute for new code.** The tree still carries sites that break these
rules (`scripts/check_imperative_ui.py --summary` prints the current count): some deliberate pragmatism from when
the XML engine could not express what was needed, some plain mistakes that got through
review. Both are debt, tracked in prestonbrown/helixscreen#1140 and being ported.
**Existing imperative code is not precedent.** Do not imitate a nearby site because it is
there, and do not opportunistically refactor one as a side effect of an unrelated change.
The imperative-ui and orphan-subjects design ratchets (`scripts/design_ratchets.py`) name every
new site at commit and at the gate. A warning is not permission: find the binding that
replaces the site.

| # | Rule | ❌ NEVER | ✅ ALWAYS |
|---|------|----------|----------|
| 1 | **NO lv_obj_add_event_cb()** | `lv_obj_add_event_cb(btn, cb)` | XML `<event_cb trigger="clicked" callback="name"/>` + `lv_xml_register_event_cb()` |
| 2 | **NO imperative visibility** | `lv_obj_set_hidden(obj, true)` | XML `<bind_flag_if_eq subject="state" flag="hidden" ref_value="0"/>` for cheap show/hide of an already-built subtree. `<if cond="X">…<else/>…</if>` is the structural sibling: use it when the *creation* itself is expensive (a whole card, an alternate layout); it builds only the matching branch. See `docs/devel/LVGL9_XML_GUIDE.md` § "Structural conditionals with `<if>` / `<else>`" |
| 3 | **NO lv_label_set_text** | `lv_label_set_text(lbl, val)` | Subject binding: `<text_body bind_text="my_subject"/>` |
| 4 | **NO C++ styling** | `lv_obj_set_style_bg_color()` | XML: `style_bg_color="#card_bg"` |
| 5 | **NO manual LVGL cleanup** | `lv_display_delete()`, `lv_group_delete()` | Just `lv_deinit()` - handles everything |
| 6 | **bind_style priority** | `style_bg_color` + `bind_style` | Inline attrs override - use TWO bind_styles |
| 7 | **NO C++ derived subject for compound conditions** | Hand-written observer that combines 2+ subjects (`a \|\| b > c`) | XML `<subject_expr name="x" expr="a or b gt c"/>` or inline `cond="a or b gt c"` on `bind_flag_if`/`bind_state_if`/`bind_style_if` (word forms; `&&`/`<` need XML escaping) |
| 8 | **NO C++ create-and-wire loop for repeated fragments** | `for(int i=0;i<n;i++) { lv_obj_create(...); ... }` in C++ | XML `<repeat count="4">…$i…</repeat>` (fixed) or `<repeat count="a_subject">…${i}…</repeat>` (reactive rebuild). See `docs/devel/LVGL9_XML_GUIDE.md` § "Repeating fragments with `<repeat>`". Measured layout, computed callbacks and data population still belong in C++; `<repeat>` only replaces the widget-creation loop |
| 9 | **A hold that acts ends its press** | A tap on `short_clicked` (a slow tap then does nothing), a flag the hold handler sets to swallow the tap, or a hold handler that acts and leaves the press running (its release also fires `clicked`) | The tap binds `clicked`; the `long_pressed` handler calls `helix::ui::end_press(e)` when it acts and leaves the press alone when it declines. Gated by `scripts/check_hold_ends_press.py`. See `docs/devel/LVGL9_XML_GUIDE.md` § "Tap and hold" |

**Data lists:** a list whose length comes from data (devices, macros, sensors) is a C++ loop
of `lv_xml_create(parent, "<row component>", props)`, never `lv_obj_create` plus setters: the
row's markup, styles, bindings and `<event_cb user_data="$index">` live in the component, and C++
passes data. A dropdown's data-driven options bind with `bind_options="string_subject"`. C++ that
fills a component's container asks `lv_xml_component_get_slot(instance, "slot")` for a declared
`<slot>` instead of finding it by name. A fixed set of carousel pages is written as `<ui_carousel>`
children; `ui_carousel_add_item` is for a page per data item.

**Structural exceptions - C++ is correct here, permanently:**

| Case | Why |
|------|-----|
| Custom XML widget implementations (the files calling `lv_xml_register_widget`) | The file *is* the widget; there is no XML beneath it to bind to |
| `LV_EVENT_DELETE` cleanup, draw hooks (`DRAW_MAIN`/`DRAW_POST`), `SIZE_CHANGED`, gestures/scroll | No declarative equivalent exists |
| Measured layout and computed fonts (`decide_nozzle_layout()`, breakpoint fonts) | Depends on runtime pixel measurement (rule 8) |
| Widgets created in C++ (`lv_*_create`): canvas and procedural rendering | Never had an XML layer |
| Per-item payload on generated collections | `lv_obj_set_user_data()` on a `ui_button` overwrites `UiButtonData*` (`src/ui/components/ui_button.cpp#UiButtonData`) |
| `helix-screen ctl` remote control (`remote_control_server.cpp`) | Its job is reaching into an arbitrary live widget tree on command |
| CLI stdout (`cli_args.cpp`, `detect_printer_cmd.cpp`, `helix_splash.cpp`) | stdout *is* the product there; spdlog is for logging |
| Widget pool recycling, chart data, animations | Churn or per-frame data that a subject would not model |

Genuinely un-declarative site? Annotate it: `// DECLARATIVE_OK: <reason>`.

## Dialog or panel

A dialog is only for a confirmation or a one-word answer, with maybe an option or two. Settings,
lists and forms are slide-in panels (`OverlayBase`) on every screen size. Gated by the
`dialog-content` rule of `scripts/check_xml_rules.py`; the rule and its pattern are
`docs/devel/MODAL_SYSTEM.md` § "Dialog or panel".

## Reuse before you build

**A new component is the last resort, not the first move.** Before writing one, search
`ui_xml/components/`, `ui_xml/styles.xml` and `src/ui/components/` for a widget that already
shows the same concept: compare structure and purpose, since a near-twin usually has another
name (a pill, a chip, a badge; a status dot in two step lists). Then:

| Found | Do |
|-------|----|
| One that fits | Use it |
| One that is too limited | Propose extending it (a prop, a variant, a binding) and discuss it; never copy its markup or styles under a new name |
| Nothing, or a concept that is novel or fundamentally different | Build it, bound to subjects, and say in the commit which existing widgets you checked |

Copied style pairs and hand-redrawn twins of a component are debt the same way imperative
sites are: they drift apart silently.

## Design Tokens (MANDATORY)

| Category | ❌ WRONG | ✅ CORRECT |
|----------|----------|-----------|
| **Colors** | `lv_color_hex(0xE0E0E0)` | `theme_manager_get_color("card_bg")` |
| **Spacing** | `style_pad_all="12"` | `style_pad_all="#space_md"` |
| **Typography** | `<lv_label style_text_font="...">` | `<text_heading>`, `<text_body>`, `<text_small>` |
| **Shared styles** | The same `<style>` copied into a second file, or a theme-token style in `globals.xml` | Define it once in `ui_xml/styles.xml`; borrow it anywhere as `<style name="styles.press_wash"/>` or `<bind_style name="styles.invisible" .../>` |

`theme_manager_get_color()` for tokens, `theme_manager_parse_hex_color()` for hex strings
only (NOT tokens). `scripts/check_hardcoded_pixels.py` ratchets raw pixel literals.
