# Declarative `<subjects>` for Presentational State

Design-prep for prestonbrown/helixscreen#1316, for Preston's review.

**Date:** 2026-11-28
**Status:** DRAFT. Scope decision OPEN (see "Decisions for review"). Nothing here is built.
**Issue text:** "purely presentational state (accordion expand, tab index, toggle visibility)
declared in XML without a backing C++ class; C++ only for real printer/system data."

## The starting point: most of this already exists

The issue was written as if helix-xml had no `<subjects>` block. It has one, and it has had
it since the fork:

| Piece | State | Where |
|---|---|---|
| `<subjects>` with `<subject name= type= value= min_value= max_value=>`, types `int`, `string`, `float`, `color` | Shipped, tested (`test_subject_decl.c`, `test_subject_provenance.c`) | `lib/helix-xml/src/xml/lv_xml_component.c#process_subject_element` |
| `<subject_expr name= expr=>` derived subjects | Shipped, used in 9 components | same file, `process_subject_expr_element` |
| XML events that WRITE a subject: `<subject_toggle_event>`, `<subject_set_int_event>`, `<subject_set_float_event>`, `<subject_set_string_event>`, `<subject_increment_event>` (`subject=`, `trigger=`, `value=`) | In the engine, **never used, undocumented, untested** | `lib/helix-xml/src/xml/lv_xml.c` (registered as `lv_obj-subject_*_event`), `lib/helix-xml/src/xml/parsers/lv_xml_obj_parser.c` |
| Owned-subject teardown: a parser-created subject is `lv_subject_delete()`d with its scope, which detaches every widget observer first | Shipped | `lib/helix-xml/src/xml/lv_xml_component.c#lv_xml_subject_record_release` (the OWNED/BORROWED comment) |

So "declare a subject in XML" and "flip it from a tap in XML" are both possible today. What
is missing is narrower:

1. **Nobody uses the write events**, so every toggle, tab and reveal in `ui_xml/` still round-trips
   through a C++ callback that writes a C++ subject.
2. **XML subjects live per component *type*, not per instance.** A `<subject>` is created once
   when the component is registered (boot, phase 8c) and freed when it is unregistered (hot
   reload, `lv_xml_deinit`). Every instance of the component shares it. Lookup is the
   component's own scope, then `globals` (`lib/helix-xml/src/xml/lv_xml.c#lv_xml_find_subject`); a nested child
   component never sees its parent's subjects.
3. **C++ has no supported way to find or observe an XML-owned subject**, and no lifetime
   signal for one.

## The problem in today's code, with counts

Counts are from `origin/main` at 2026-11-28; the scripts that produced them are scratch, not
committed.

| What | Count |
|---|---|
| `UI_MANAGED_SUBJECT_*` call sites in `src/` | 1,621 in 162 files (INT 898, STRING 677, STRING_N 30, COLOR 8, POINTER 8). A site inside a loop registers several subjects, so the subject count is higher |
| Other C++ registration paths (`INIT_SUBJECT_*`, bare `register_subject_in_current_scope`, `lv_xml_register_subject`) | ~550 more mentions (PrinterState-style state objects, plugins, globals) |
| `ui_xml/` files with a `<subjects>` block | 13 of 627 |
| `<subject_expr>` declarations | 14 |
| plain `<subject>` declarations | 6, of which **4 are dead** (`hidden_ssid`, `hidden_password`, `hidden_error`, `hidden_show_password` in `hidden_network_modal.xml` are bound nowhere) |
| `<subject_*_event>` uses in `ui_xml/` | **0** |

By call site, the per-panel split (calibration 416, filament 304, print 195, panel widgets 190,
settings 178, controls 92) follows the screens that show printer data, not the ones with UI
chrome.

### A random sample of 20 managed subjects

Drawn with a fixed seed from the 1,621 sites, then read by hand: who writes each one, and
whether C++ reads it back.

| # | Subject (file) | Written by | Verdict |
|---|---|---|---|
| 1 | `extrude_length_index_subject_` (`ui_panel_filament.cpp`) | `handle_extrude_length_select`, seeded from settings | UI selection C++ reads when it extrudes |
| 2 | `progress_` (`ui_panel_motor_ripple.cpp`) | run progress | data |
| 3 | `entry_detail_[i]` (`ui_settings_firmware_update.cpp`) | update scan | data |
| 4 | `timezone_subject_` (`display_settings_manager.cpp`) | `set_timezone_by_index`, read by `get_timezone` | persisted setting |
| 5 | `subj_pid_progress_` (`ui_panel_calibration_pid.cpp`) | PID/MPC progress callbacks | data |
| 6 | `s.any_eligible` (`ui_runout_other_head_modal.cpp`) | computed from tool heads | data |
| 7 | `tool_row_visible_subject_` (`ui_ams_edit_overlay.cpp`) | computed from lane settings, read back | data |
| 8 | `detail_gcode_progress_` (`ui_print_select_detail_view.cpp`) | load poll | data |
| 9 | `s_subj.day_label[i]` (`print_stats_widget.cpp`) | history | data |
| 10 | `settings_status_connection_subject_` (`ui_panel_settings.cpp`) | connection state | data |
| 11 | `z_tag_subject_[0]` (`ui_panel_motion.cpp`) | computed labels | data |
| 12 | `s_scale_high_text_subject` (`bed_mesh_tile_widget.cpp`) | mesh stats | data |
| 13 | `is_measuring_has_progress_` (`ui_panel_input_shaper.cpp`) | calibration state machine | state machine |
| 14 | `tags_name_spools_subject_` (`ui_ams_device_operations_overlay.cpp`) | backend | data |
| 15 | `currency_subject_` (`ui_settings_print_cost.cpp`) | settings refresh | persisted setting |
| 16 | `settings_status_appearance_subject_` (`ui_panel_settings.cpp`) | computed from settings | data |
| 17 | `subj_pid_progress_text_` (`ui_panel_calibration_pid.cpp`) | progress callbacks | data |
| 18 | `subject_empty_hint_` (`ui_panel_history_list.cpp`) | filter state | data |
| 19 | `card_subject_` (`ui_timelapse_macro_card.cpp`) | `show(card)`, read by `card()` | state machine |
| 20 | `prompt_subject_` (`ui_overlay_printer_image_tagger.cpp`) | computed | data |

**Tally: 0 of 20 purely presentational.** 17 carry data, computed state or a state machine;
2 are persisted settings; 1 is a UI selection that C++ consumes at action time.

### A targeted search for the presentational ones

175 subject names look presentational (`expand`, `tab`, `show_`, `visible`, `selected`,
`mode`, `toggle`). Read one by one, nearly all are computed from data or layout
(`s_show_map_subject`, `dryer_visible_subject_`, `show_error_overlay_subject_`). The genuinely
presentational ones, set only by a tap and never read back by logic, number **about a dozen**.
The clean exemplar:

```cpp
// src/ui/print/ui_panel_history_list.cpp
UI_MANAGED_SUBJECT_INT(subject_filters_expanded_, 0, "history_filters_expanded", subjects_);
// ... plus a member, a registered "history_filters_toggle" callback, and:
void HistoryListPanel::toggle_filters() {
    int expanded = lv_subject_get_int(&subject_filters_expanded_) ? 0 : 1;
    lv_subject_set_int(&subject_filters_expanded_, expanded);
}
```

which today's engine could already express as:

```xml
<subjects>
  <subject name="history_filters_expanded" type="int" value="0"/>
</subjects>
...
<ui_button name="filter_toggle" ...>
  <subject_toggle_event subject="history_filters_expanded" trigger="clicked"/>
</ui_button>
```

Close cousins are mixed: `motion_tab` is a tab index, but selecting tab 2 also lays out the
bed map in C++ (`MotionPanel::set_motion_tab`); `led_focused_tab` and the theme editor's
`role_selected` drive what the editor edits. Those keep a C++ handler whatever we build.

One live case already works without C++: `hidden_security` in `hidden_network_modal.xml` is
declared in XML, two-way bound by the dropdown's `bind_value`, and hides the password row
through `bind_flag_if_eq`. Because it is per type, it keeps the last choice across modal
opens; C++ reads the dropdown widget, not the subject.

**What the counts say:** the C++ subject layer is overwhelmingly real data, which is what the
declarative-UI rule wants. The presentational slice the issue targets is real but small (on
the order of 10 to 20 subjects, roughly 10 lines of C++ each). The feature is worth doing for
the authoring rule it sets for new screens, more than for the migration it buys.

## Options

### A. Adopt what exists: per-type XML subjects plus the XML write events (minimal)

No new engine construct. Make the existing pieces a supported pattern.

- **Engine:** tests for the five `subject_*_event` children (none exist), a `BINDINGS.md`
  section, and one check that they work on our custom widgets (`ui_button` resolves
  `lv_obj-` children through the prefix fallback in `lib/helix-xml/src/xml/lv_xml_widget.c`, so it should).
- **Lifetime:** per component type. Created at registration (phase 8c, before every
  `init_subjects()`), freed at unregister. On hot reload the component is re-registered, the
  subject is recreated at its default, and `rebuild_active_views` recreates the widgets, so
  presentational state resets. That is acceptable for a dev-only path. State **survives
  close and reopen** of an overlay or modal, which is right for "filters expanded" and wrong
  for form input (see the `hidden_security` note).
- **Fits:** surfaces with one live instance at a time: panels, overlays, singleton modals.
  **Wrong** for a component instantiated several times (a row, a card in a list): every
  instance would expand together.
- **How C++ finds them:** it does not. The rule is "if C++ needs to read it, it is data and
  belongs in a C++ subject". `lv_xml_find_subject(lv_xml_component_get_scope("x"), "name")`
  works mechanically but stays undocumented for app code.
- **Threading:** created, written and freed on the main thread only (registration, input
  events, unregister). No path for a background thread to reach one, which is the point.
- **ESP32 cost:** per subject one `lv_subject_t` (tens of bytes) plus a scope record and its
  name copy, held for the app's life since components register at boot; a `string` subject
  adds two fixed 256-byte buffers. That is no worse than the C++ member it replaces, and the
  C++ it deletes (callback, member, macro) shrinks flash. XML-declared names need no
  firmware-compiled registration, so `check_esp32_xml_bindings.py` has nothing to flag.
- **Lints:** (1) a `check_xml_rules.py` rule refusing a plain `<subject>` in a component that
  `ui_xml/` instantiates more than once (`<subject_expr>` over globals stays fine, as
  `header_action` shows); (2) teach `check_orphan_subjects.py` about XML declarations, which
  would have caught the four dead ones; (3) a `subject_*_event` target must resolve to a
  declared or registered name.
- **Effort:** small. One engine test file, docs, two lint rules, then the migration below.

### B. Per-instance subjects

Add an instance lifetime: `<subject ... per="instance"/>` (attribute name open).

- **Engine:** at `lv_xml_create` time allocate the instance's subjects into a table hung off
  the view root; lookup becomes instance, then scope, then `globals`. Free them from the view
  root's `LV_EVENT_DELETE`, the same hook `xml_frag_instance_delete_cb` uses for observer
  records. LVGL sends `LV_EVENT_DELETE` to a parent **before** deleting its children
  (`obj_delete_core` in `lib/lvgl/src/core/lv_obj_tree.c`), and `lv_subject_delete()` detaches every child
  observer first, which is the rule the owned-scope teardown already relies on.
- **The hard part is scope plumbing, not storage.** The parse state copies `scope` by value
  and has no notion of "the instance being built". `<repeat>` and `<if>` replay their bodies
  later, inside an UpdateQueue drain, so the instance context must be captured in the
  fragment record (`r->scope` snapshot today). A child component that receives
  `subject="$expanded"` resolves the name in its own scope; reaching the parent instance's
  table needs a parent-instance chain through `parent_scope`/`parent_attrs`. Both touch the
  invariants listed in `HELIX_XML_FORK.md` § "Engine constraints".
- **Lifetime:** exactly the widget tree's. Closing an overlay frees its state; reopening
  starts from defaults. Hot reload recreates instances, so it resets too.
- **How C++ finds them:** `lv_xml_instance_get_subject(root, "name")` if we want it; same
  rule as A otherwise.
- **Threading:** main thread only, as A.
- **ESP32 cost:** allocation at every instance create, frees at every delete. A `string`
  subject is 512 bytes of heap churn per open; add a `size=` attribute before shipping
  strings here. Memory is returned when the surface closes, which beats A for overlays.
- **Callers today:** none found. The search above turned up no accordion, per-row reveal or
  per-card expand driven by a shared subject that is wrong because it is shared. The issue's
  "accordion expand" is anticipated, not present.
- **Effort:** medium to large, in engine code on the critical path (XML processing is MAJOR
  work per `CLAUDE.md`).
- **Clean room:** if LVGL Pro's published docs describe instance-scoped subjects, read only
  those docs and record the URL and date in the commit (`HELIX_XML_FORK.md` § "Clean-room
  rule"). Nothing in this doc came from them.

### C. XML-owned state that C++ reads (largest)

Let XML declare UI selections (`extrude_length_index`, Z step size, the PID fan-mode radios)
and give C++ a typed handle to read them at action time.

- **Engine plus app:** a lookup API by (component, name) or (instance, name); a lifetime
  signal, because an XML subject is freed on hot reload while C++ may hold an observer. An
  `ObserverGuard` on a subject freed by `lv_subject_delete()` without a `SubjectLifetime`
  token calls `lv_observer_delete()` on a freed node, the exact crash `SubjectManager`'s
  token exists to stop (`include/subject_managed_panel.h#get_subjects_lifetime`). The engine
  would need a per-scope generation or delete callback that the app wraps as a
  `SubjectLifetime`.
- **Init order:** fine mechanically (components register at 8c, `init_subjects()` runs at
  9a, so a lookup there succeeds), but it inverts the mental model "C++ owns, XML binds".
- **Rule cost:** it splits "where does this value live" across two languages for exactly the
  subjects C++ acts on, and moves persisted defaults (sample #1 is seeded from settings) into
  XML. The declarative-UI rule ("DATA in C++, APPEARANCE in XML") argues against it.
- **Effort:** large, across the engine, the observer factory, and two lints.

## Migration path (for A, and for B if chosen)

1. Engine tests and `BINDINGS.md` section for the `subject_*_event` children; a doc row in
   `.claude/rules/declarative-ui.md`: presentational state on a single-instance surface is an
   XML `<subject>` written by an XML event, with no C++.
2. The two lints (multi-instance refusal, XML-aware orphan check). Delete the four dead
   `hidden_network_modal.xml` subjects in the same change.
3. Port `history_filters_expanded` as the exemplar (deletes a member, a macro call, a
   callback registration and `toggle_filters()`), then the remaining handful one PR each or
   in one sweep. Candidates are listed by hand at the start of that work, not guessed here;
   anything whose handler does more than write the subject (`motion_tab`) stays in C++.
4. New screens follow the rule; the `orphan-subjects` and `imperative-ui` ratchets need no
   change because the ported subjects leave C++ entirely.
5. B, if ever: only when a real multi-instance presentational case lands, built against
   that caller.

## Recommendation

**Do A now; defer B until a caller exists; do not do C.**

A is mostly tests, docs and two lint rules over engine code that already exists, and it gives
new screens a clear answer for a tap-driven toggle without a C++ round trip. Its one real
limitation, per-type sharing, is guarded by a lint rather than built around, because nothing
in the tree needs per-instance state today. B is sound engine design but medium-to-large work
on a critical path with no caller; build it against the first real accordion. C trades a
crash-class lifetime problem and a blurred ownership rule for saving a handful of C++
subjects that are data by the rule's own definition.

## Decisions for review

1. **Per-type sharing as the rule (A), lint-guarded?** Or is per-instance (B) wanted up
   front for the anticipated accordions?
2. **Close-and-reopen persistence.** With A, an overlay's XML state survives closing it until
   hot reload or restart. Fine for view chrome; is it acceptable as the documented behavior,
   or should A reset scope subjects on some event (which starts to become B)?
3. **`hidden_security`:** keep as XML (it remembers the last security type), or reset it on
   open from C++?
4. **String subjects:** add `size=` now (the fixed 256 bytes is wasteful for short labels),
   or only with B?
