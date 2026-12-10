# Every home widget is multi-instance

Branch `feature/widget-multi-instance`, prestonbrown/helixscreen#2306.

## Goal

Any home widget can be placed more than once, on one page or several, at different sizes,
and every copy draws and behaves for its own box and its own config. The `multi_instance`
flag goes away. The per-copy pattern becomes the only one, with one mechanism in the
`PanelWidget` base instead of a hand-rolled variant in each widget.

User-visible result: the catalog never greys out a placed widget, so a trial page can be
built as a copy of the main one (#2304), and layouts like a stock printer screen with two
views of the same data become possible.

## What breaks a second copy today

Audited 2026-12-10, every single-instance widget (49 defs, 37 single-instance).

| Cause | Where |
|---|---|
| `id()` returns the type string, not the instance id; the manager matches copies by `id()` (populate, relayout, reuse map), so a second copy collides with the first | 44 overrides of the pure virtual `PanelWidget::id()` |
| The factory drops the instance id it is handed; constructors pass a type literal to `TiledPanelWidget`/`TileSizing`, which then registers the same `<id>_tile_*` subject names twice | shutdown, led_controls, bypass, active_spool, macros, gcode_console, filament, network, preheat, nozzle_temps, tips, filament_buffer, clog_detection, and the 12 below |
| `get_component_name()` defaults to `"panel_widget_" + id()`, wrong once `id()` is `x:2` | every widget whose `id()` is fixed |
| Presentation subjects (a verdict for THIS box or config: rung, show flags, column mode, texts composed for the rung) are module-level and registered by a fixed name | 11 `LiveTileOwner` widgets, tool_switcher, nozzle_temps, printer_image, filament, filament_buffer, tips, active_spool, preheat, gcode_console, display_message, maintenance |
| `LiveTileOwner`: only the newest copy publishes; callbacks act on `s_tile.owner()`, the wrong copy | print_stats, display_message, bed_mesh_tile, z_offset, speed_flow, dryer, host_health, maintenance, toolhead, exclude_map, job_queue |
| Per-copy config written into process-wide state | clog_detection (`AmsState` source/threshold overrides), filament (`filament_tile_state` mux) |
| Work a second copy repeats | job_queue fetch, print_stats `get_history_totals`, tips featured poll, network status poll, camera stream (one per source), printer_image cache generation, bed_mesh calibrate guard |
| String compares against the bare type id | `src/ui/home/panel_widget_manager.cpp#announce_tile_size` (`"ams"`) |

Safe as they stand: lock, firmware_restart, notifications, files, humidity, width_sensor, ams
(after the id compares).

## The rule every widget follows afterwards

- **Identity lives in the base.** `PanelWidget` is constructed with its instance id. `id()`
  is non-virtual and returns it; `type_id()` returns the registry id (`fan` for `fan:2`).
  `get_component_name()` defaults to `"panel_widget_" + type_id()`.
- **DATA is shared, PRESENTATION is per copy.** A subject every copy shows identically (a
  temperature, the dryer's humidity, a maintenance meter) has one writer: a model or an
  existing printer subject. A subject that depends on this copy's box or config (rung, show
  flags, layout ints, text composed for the rung, a config-selected source) belongs to the
  copy. A text formatted per rung is PRESENTATION even though it looks like data.
- **Per-copy subjects come from one bag.** `PanelWidget::instance_subjects()` is an
  `InstanceSubjects` (`include/instance_subjects.h`, the class the exclude-map view and two
  modals already use) built with an exact prefix: the instance id made safe for the XML
  expression tokenizer, which accepts only `[A-Za-z0-9_]` and truncates at 63 characters
  (`lib/helix-xml/src/xml/lv_xml_expr.c#is_ident_char`), so `fan:2` becomes `fan_2`.
  `add_int()`/`add_string()` create subjects the bag owns, published as `<prefix>_<suffix>`.
  Once a widget adds any, the manager passes `inst=<prefix>` with its attrs, so the
  component declares `<prop name="inst">` and binds `${inst}_rung`, also inside `cond`
  (`${...}` substitution runs on every attribute: `lib/helix-xml/src/xml/lv_xml.c#resolve_params`, as
  `tool_switcher_segment.xml` already does). TileSizing's `publish_instance_subject` folds
  onto it.
- **Callbacks find their copy** with `panel_widget_from_event<T>(e)`. No static owner
  pointers; `LiveTileOwner` is deleted.
- **Repeated work has one owner**: a shared model or a once-guard, never one per copy.

## Batches

Each batch is one or more commits on this branch, built and tag-tested once on the merged
tree (root CLAUDE.md § Verification Cadence). print_status is excluded throughout: the "Print
status widget modes" session is rebuilding it multi-instance on this pattern.

1. **Base and registry.** Identity in `PanelWidget`; `instance_subjects()` and the `inst`
   attr; `find_widget_def` strips `:N` for every id; the catalog always mints and stops
   dimming placed widgets; `"ams"` compares by type; web setup export drops the flag. Every
   factory forwards the instance id, every `id()` override and fixed component-name override
   is deleted. A registry-driven test builds two copies of every multi-instance widget and
   fails when a subject a widget's own code publishes is bound by both or re-registered by
   the second, so a widget flipped too early fails without anyone listing it. Widgets
   already safe flip here.
2. **Small subject moves.** gcode_console, preheat, active_spool, filament, filament_buffer,
   tips (featured poll to one shared poller), network (one poller).
3. **The `LiveTileOwner` widgets.** Each one's module-level subjects move to
   `instance_subjects()` under the suffix past its type id, so the first copy keeps today's
   names (`host_health` + `rung` is `host_health_rung`) and the XML swaps
   `host_health_rung` for `${inst}_rung` behind an `inst` prop that defaults to the type id.
   The owner stack, the `is_owner` gates and the module subject hook go. host_health is the
   exemplar. A shared `SizedPanelWidget` base was planned here and dropped: once the subjects
   are per copy, what is left in each widget (its measure, its verdict type, its fit rule) is
   its own, and a base would only forward three calls. Repeated work gets one owner where a
   copy would redo it: job_queue's fetch, print_stats' history totals, bed_mesh's calibrate
   guard. display_message and maintenance join this batch. `LiveTileOwner` is deleted.
4. **The rest.** tool_switcher (label pools per copy; picker owner from the event),
   nozzle_temps (layout subjects and row pools per copy), clog_detection (source and threshold
   per meter, not `AmsState` globals), printer_image (callout subjects per copy; a
   process-wide in-flight set for cache generation), camera (one stream per source: the
   largest visible copy streams, the others say where it is shown).
5. **Remove the flag.** `multi_instance` and `is_placed` dimming deleted; docs:
   `PANEL_WIDGET_GUIDE.md` (the rule above replaces the LiveTileOwner and sized-widget
   sections), `docs/devel/architecture` chapter 09, `LED_CONTROL.md`, user guide
   `home-panel.md`. This file is deleted.

## Tests

- The registry-wide two-copies test (batch 1) is the guard for the whole series.
- Each converted widget: one case that builds two copies at different sizes and checks each
  shows its own verdict. Existing `test_widget_size_*` cases that look up fixed names move to
  the instance names.
- `scripts/scan_double_binds.py` learns `${inst}_` bindings, or the double-bind coverage of
  converted XML silently drops.
- One review and one `land-gate` when the series is done; `mutate-diff` over the series.

## Risks

- XML conversions are wide (toolhead about 30 names, printer_image about 35, about 20 of them
  `cond` expressions). A missed name binds nothing and fails silently: the two-copies test and
  `qc_xml_linter`'s unknown-subject check are what catch it.
- Memory: a second copy of a canvas widget (bed mesh, exclude map, camera) doubles its buffers
  on small boards. Allowed, not prevented; the cost is the user's choice.
- Saved layouts: unchanged. A first copy keeps its bare id (`printer_image`); later copies are
  minted `printer_image:2`.
