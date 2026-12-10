# Runtime portrait/landscape flipping (#1261): plan

Branch `feat/1261-runtime-rotation`. Phases 1-2 are built on this branch; 3-6 are planned.
This file is deleted in the change that ships the last phase; durable parts move to
`docs/devel/LAYOUT_SYSTEM.md` and `docs/devel/UI_CONTRIBUTOR_GUIDE.md`.

**Headline: the issue body is out of date, and most of its gaps are already closed.** It was
written before #1214, #1878, #1215/#1216 and #1255 landed. `ui_xml/portrait/` no longer exists
(71416e10b3, 7885ccbab6, cbda6e425b: every component serves both orientations from one file),
`resolve_xml_path` is gone, and a resize that changes the layout type already re-registers the
components and rebuilds the views. On desktop SDL a window dragged from 800x480 to 480x800
already flips today, **provided nothing is open**. The remaining work is three things:
1. rebuild what is *open* (overlays, the chrome) when the canvas itself has turned;
2. let Android hand us a portrait surface at all;
3. a setting for the policy.

## 1. How it works today

**Classification.** `include/layout_manager.h`: `detect_layout_type(w,h)` (free function,
shared with pre-init callers), `LayoutManager::init(w,h)` (re-callable), `type()`,
`variant_chain()` (home grid anchor tables only). `is_portrait_layout()` covers PORTRAIT,
MICRO_PORTRAIT, TINY_PORTRAIT. `ui_is_portrait` / `ui_is_ultrawide` are published by
`src/ui/theme/theme_manager.cpp` (`publish_int_subject`, from `LayoutManager::type()`).

**Tokens.** `src/ui/theme/theme_responsive.cpp#theme_manager_resolve_px_tables`: two ladders.
The *cramped* suffix comes from min(w,h), so **a pure rotation keeps the font tier and most
tokens**; the *vertical* ladder (`theme_manager_token_uses_vertical_axis`) and `nav_width`
(its own ladder over both axes) do move. Fonts and px tokens are baked into widgets at parse
time (UI_CONTRIBUTOR_GUIDE.md, "Built widgets keep their tokens"); the engine re-resolves only
color tokens in a style.

**XML registration.** `src/xml_registration.cpp`: components register on first use
(`register_xml_on_first_use`). `unregister_idle_xml_components()` drops components no live
widget uses; `reregister_xml_components_for_rebuild()` drops live ones too and re-registers
`styles.xml`. Components with C++ subjects, C++-pushed constants or borrowed styles keep their
registration and old geometry (`scope_holds_cpp_state`).

**The resize chain (already end to end).** `LV_EVENT_SIZE_CHANGED` ->
`DisplayManager` resize handler (250 ms debounce) -> the callback in
`src/application/application_display.cpp#init_display`: `decide_display_scale`,
`LayoutManager::init`, `theme_manager_refresh_layout_constants` (returns tokens_moved),
`refresh_cjk_filename_glyphs`; then if tokens, scale or layout type moved:
`reregister_xml_components_for_rebuild()` + `NavigationManager::rebuild_for_layout_change()`;
always `reapply_overlay_widths()`.

**Rebuild.** `src/ui/ui_nav_manager.cpp#rebuild_for_layout_change` marks every built root panel
stale (`set_active()` rebuilds a stale panel before showing it) and calls
`try_layout_rebuild`, which waits (250 ms retry timer) until `layout_rebuild_is_safe()`: not
suspended, **panel_stack_ size 1 (no overlay open)**, no pending pushes, no modal, keyboard
hidden, no overlay mid-animation. It then runs `rebuild_views(panel, false)`: the active panel
plus every *closed* cached overlay. `PanelBase::rebuild` (`src/ui/ui_panel_base.cpp`) and
`OverlayBase::rebuild` (`src/ui/overlay_base.cpp`): `on_deactivate(DeactivateReason::Rebuild)`,
observers cleaned, `safe_delete_subtree(old)` *before* create (old styles are freed by the
unregister), create, `setup()` / `create()`, `replace_panel_widget` / `rekey_overlay_widget`,
`repopulate()`, `on_activate()` if visible. Tests: `tests/unit/test_resize_rebuild.cpp` (waits
for modal, overlay, keyboard; rebuilds closed overlays).

**Hot reload uses the same machinery.** `src/application/xml_hot_reloader.cpp` ->
after-reload callback in `src/application/application_startup.cpp` ->
`NavigationManager::rebuild_active_views()` = `rebuild_views(true, true)`: active panel, **all
overlays including open ones**, re-stacking `panel_stack_` in order, and `Modal::rebuild_top()`.
It ignores the safety gate because it is dev-only. So the "rebuild the open stack" code path
exists and is exercised daily; it is just not safe enough for users.

**Chrome.** `app_layout.xml` / `navigation_bar.xml` flip axes through complementary
`bind_style_if_eq` on `ui_is_portrait` (live), but their px values (`#nav_width`,
`#button_height_lg`, E-stop size) are baked in styles and are not rebuilt by any path
(UI_CONTRIBUTOR_GUIDE.md line 178). `create_app_layout` (`src/application/session_wiring.cpp`)
runs once per `PrinterSession::init_ui`; `PrinterSession::rebuild`
(`src/application/printer_session.cpp`) is the only full-UI teardown, and it also tears down
printer state (printer switch).

**Reactive XML.** 46 XML files reference `ui_is_portrait`; a subject-referencing `<if cond>`
rebuilds its branch live on a flip (LVGL9_XML_GUIDE.md "Structural conditionals"). 83 files bind
`ui_breakpoint`/layout subjects. 10 C++ files decide placement from
`app_layout_is_portrait` / `LayoutManager::type()` at build time;
`BedMeshPanel::rewire_after_orientation_flip` is the one that re-wires itself.

**Home grid.** Re-resolves an unedited layout for a new grid on rebuild; ports during an open
Edit Mode session (LAYOUT_SYSTEM.md "A grid change (rotation, UI scale)").

**Display rotation (embedded).** `/display/rotate` is a restart-required setting
(`src/settings/display_settings_manager.cpp#set_display_rotation`), shown in
`ui_xml/settings_display_overlay.xml` `row_display_rotation`, hidden on SDL unless
`HELIX_SHOW_ROTATION_SETTING`. Applied once by `DisplayManager::apply_startup_rotation` through
`DisplayBackend::set_display_rotation` (`include/display_backend.h`); DRM may pick plane rotation
or fall back to fbdev (`try_drm_to_fbdev_fallback`). On SDL `lv_display_set_rotation` is a no-op
(DIRECT render mode), so desktop testing is by window size (`ctl resize`, `remote_control_server`
`handle_resize` -> `lv_display_set_resolution`), not by rotation.

**Android.** `AndroidManifest.xml` line 41 `screenOrientation="sensorLandscape"`, line 42
`configChanges` includes `orientation|screenSize`, so a rotation is a surface resize, not an
activity restart. `HelixActivity.onConfigurationChanged` only re-applies system-bar state.
`lv_sdl_window.c` `SDL_WINDOWEVENT_RESIZED` -> `apply_android_logical_resolution` ->
`lv_display_set_resolution` -> the resize chain above (this is how #941 fold/unfold works).
**Trap:** `SDLActivity.setOrientationBis` runs when SDL creates the window and calls
`setRequestedOrientation`, overriding the manifest. Our window is not `SDL_WINDOW_RESIZABLE`
and we set no `SDL_HINT_ORIENTATIONS`, so SDL requests `SENSOR_LANDSCAPE` (w>h). Changing the
manifest alone would do nothing.

## 2. What must survive a rotation

| State | Lives in | After a rebuild today | Needed for rotation |
|---|---|---|---|
| Print, WebSocket, PrinterState, subjects | outside widgets | untouched | untouched (already) |
| Active panel | NavigationManager | rebuilt, re-activated | same |
| Open overlays + stack order | panel_stack_ | **not rebuilt; old geometry until closed** | rebuilt in place, stack kept |
| Print Status (an overlay, `PrintStatusPanel : OverlayBase`) | overlay | stale while open, i.e. for the whole print | rebuilt; this is the main case |
| Modal / confirm | ModalStack | rebuild waits | wait (lifetime token answers the confirm) |
| Keyboard + half-typed text | KeyboardManager | rebuild waits | wait |
| Text in a field with keyboard dismissed | textarea | **lost** (gate checks only keyboard) | captured or gate on dirty forms |
| Scroll position | widget | lost | restored generically (below) |
| Selected tab / carousel page / dropdown | widget | lost unless subject-bound | subject-bound or captured |
| Running measurement (belt, resonance, bed mesh probe) | overlay | rebuild waits only via modal/overlay gate | overlay reports busy, wait |
| Observers | ObserverGuard per view | cleaned, re-made by setup | same |
| Timers | per view | stopped in on_deactivate, restarted in on_activate | same |
| Camera stream | CameraView in overlay | stopped and restarted (a reconnect) | same; one reconnect per rotation |
| Async callbacks in flight | lifetime_ token | dropped (token expired) | dropped; on_activate refetches |
| Keynav focus | ui_key_nav | lost | restore by widget name |
| Home Edit Mode session | PanelWidgetManager | ported, block pending | same |

Imperative pointers a rebuild invalidates: 109 PanelBase/OverlayBase subclasses, 44 of them hold
`lv_obj_t*` members (122 members; most: print status 10, print select detail 6, history list 6,
filament 6, home 5, temp graph 5). They are re-found in `setup()`/`create()` already (hot reload
works), so they are a risk for content written *outside* setup/repopulate, not a blocker. Only
3 classes override `repopulate()`; auditing the other 41 for out-of-band population is the bulk
of the risk work.

## 3. Approaches

**A. Rebuild the open stack, gated on busy-ness instead of on openness (recommended).**
A rotation (layout type crosses the portrait boundary) relaxes the gate: overlays open is no
longer a reason to wait; modal, keyboard, animation, suspension and a view's own `busy` still are.
Then run the hot-reload path (`rebuild_views(true, false)` plus a chrome rebuild) bottom-up,
re-stacking `panel_stack_`. Add a small generic state carry: before teardown walk each open
root for named scrollable objects (scroll_y), named textareas with text, keynav focus name;
after create, re-find by name and restore. A virtual `bool IPanelLifecycle::rebuild_safe()` (opt-in, default false)
lets a measuring overlay say "not now".
Cost: moderate (gate change, state carry ~150 lines, chrome rebuild, audit 41 overlays).
Risk: lifetime/async ordering in overlays never rebuilt while open by users (hot reload proves
the mechanics but only in dev). Breaks: whatever a view writes outside setup/repopulate.

**B. Full UI teardown and rebuild with a navigation replay.** A UI-only scope of
`PrinterSession::rebuild` / `teardown_printer_scope`: destroy app_layout, panels, overlays;
recreate; replay the nav stack. Simple to reason about and fixes the chrome for free, but an
overlay cannot be reopened from an id (file detail needs its file, wizards their step), so
replay needs a per-overlay "reopen" factory across 109 classes, and every modal and edit is
lost. Slowest (app_layout create alone is ~0.6 s and +0.9 MB RSS on embedded per
`panel_factory.cpp`). Not recommended.

**C. Layouts that flex: live px tokens, no rebuild.** Teach `lib/helix-xml` (ours) to re-resolve
px tokens in registered styles in place, as it does colors, and lean on reactive
`<if ui_is_portrait>`. Then a rotation keeps every widget, scroll, edit and modal. But 6,245
inline token attributes (`attr="#token"`) become local styles per object; tracking them costs
RAM on ESP32/K1-class targets, and the 10 C++ placement sites plus imperative geometry still
need per-site observers. Large engine change; right long-term direction for foldables and
window drags, wrong first step for #1261.

## 4. Recommendation

**A**, in phases; C later as its own issue if live resize ever matters on embedded.

**Trigger sources.**
- Android: OS rotates the surface -> SDL resize -> existing chain. No JNI needed for the event.
- Android policy: override `setOrientationBis` in `HelixActivity` so SDL's window-creation call
  applies *our* policy, plus a JNI `setOrientationPolicy(int)` for runtime changes; map
  Auto (default) -> `SCREEN_ORIENTATION_FULL_USER` (respects the system rotation lock), Landscape ->
  `SENSOR_LANDSCAPE` (today's behavior), Portrait -> `SENSOR_PORTRAIT`. Manifest
  becomes `fullUser` or stays; the override is what decides.
- Desktop SDL: window resize / `ctl resize` (dev and tests only).
- Embedded DRM/fbdev: out of scope. `/display/rotate` stays restart-required; the rotation
  backend choice (plane vs fbdev fallback) is made at init and is not safe to flip live.

**Phases.**
1. *Rotation detection.* (done) In the resize callback, classify the change as `RotationFlip`
   (`is_portrait_layout` before != after) vs tier change; pass it to
   `rebuild_for_layout_change(LayoutChange)`. No behavior change yet.
2. *Rebuild the open stack.* (done; measuring overlays: belt tension, input shaper, PID) On `RotationFlip`, `layout_rebuild_is_safe` drops the
   `panel_stack_.size() > 1` condition (still waits on modal, keyboard, pending pushes,
   animation, suspended, a busy view); `rebuild_views` rebuilds open overlays and
   re-stacks (the hot-reload loop). Add `ViewStateCarry` (scroll, textarea text, focus by name).
   Audit the 44 pointer-holding views for out-of-band population; move it into `repopulate()`.
   Measuring overlays (belt tension, resonance, calibration run, bed mesh probe) implement
   `rebuild_safe()`.
3. *Chrome.* (done: measured `nav_width` and the portrait bar height `button_height_lg` as the only chrome tokens that moved; helix-xml re-resolves style lengths in place) Rebuild `navigation_bar` and the E-stop in place on a flip (re-register, recreate
   under `app_layout`, `replace` nav button pointers in `ui_nav_navbar.cpp`), or move
   `nav_width` / `button_height_lg` onto a subject-driven style. Pick after measuring which
   chrome px tokens actually differ across 800x480 <-> 480x800 and 1280x800 <-> 800x1280.
4. *Android.* (done: `HelixActivity.setOrientationBis` override + `setOrientationPolicy` JNI, setting `/display/screen_orientation`, manifest `fullUser`) `setOrientationBis` override + JNI policy call; setting `/display/screen_orientation`
   (`auto|landscape|portrait`, default `auto`) read before window creation.
5. *Setting UI.* (done: Display > Screen Orientation, Android only) A dropdown row in `settings_display_overlay.xml` beside Screen Rotation,
   shown only where orientation is a runtime choice (Android); embedded keeps Screen Rotation.
   All locales.
6. *targetSdk 37* (with the Play declaration; deadline 2027-08-25). Install `platforms;android-37`
   and a matching AGP (local + CI). Three behavior changes land together:
   - Large screens (>= 600dp) ignore orientation locks: on tablets the lock setting is advisory,
     so phases 1-3 must hold at every size Android hands us (portrait, split screen, freeform).
   - `ACCESS_LOCAL_NETWORK` enforced: declare it and request it only when
     `targetSdkVersion >= 37 && SDK_INT >= 37` (reuse the Java request + denial dialog from
     bf4532e8ad on feat/1968-android-local-network, minus its target-36 manifest entry and
     unconditional request). Native holds the first LAN connect (Moonraker, mDNS, LAN sweep,
     camera, wizard probes) until the grant, via a JNI `isLocalNetworkAllowed()` plus a grant
     sequence counter like `sResumeSeq`; denial shows an LVGL notice.
   - Certificate transparency on by default (update check, telemetry over HTTPS); native libs
     loaded read-only (check `android_asset_extractor`).
   Tests: T11 `shouldRequest(target, api)` table: (36,37) no, (37,36) no, (37,37) yes.
   T12 native connect gate: not allowed -> no connect attempt, state "connecting"; grant bump ->
   connects once. Break: drop the gate. T13 denial -> notice shown once, retry on grant.
   Tablet check list (Fire HD 10, a phone, a Fold inner screen, each at API 37 where available):
   cold start with permission pending (no "connection failed" flash); deny then grant in settings;
   rotate with Print Status open mid print; lock landscape on a 600dp+ tablet and rotate (expect
   it rotates anyway, UI correct); split screen at 1/3 and 1/2; freeform window resize; update
   check over HTTPS; camera stream after rotation.

**Tests (each must go red under its named break).**
- T1 `[rotation]` flip with an overlay open rebuilds it in place: root pointer changes, stack
  order and `panel_stack_` size unchanged, it is still the visible view. Break: keep the
  openness gate.
- T2 flip with a modal open waits, then rebuilds after the modal closes (extend
  `test_resize_rebuild.cpp`). Break: drop the modal condition.
- T3 flip with keyboard visible waits; text survives. Break: drop the keyboard condition.
- T4 an open view that is not `rebuild_safe()` (or has no lifecycle) holds the rebuild; a safe one rebuilds. Break: ignore it.
- T5 scroll position of a named scrollable survives a flip (within 1 px). Break: skip restore.
- T6 tier-only resize (desktop drag) with an overlay open still waits (no regression). Break:
  apply the relaxed gate to every change.
- T7 Print Status open during a mock print: after a flip `ui_is_portrait`=1, the overlay is
  rebuilt, print subjects unchanged, no second `on_activate` without an `on_deactivate`.
- T8 navbar after flip: bar is bottom (geom: width == screen width), height == portrait token.
- T9 Android policy mapping: `auto|landscape|portrait` -> ActivityInfo constant (pure function,
  JVM unit test or C++ table test of the value passed over JNI).
- T10 settings: `/display/screen_orientation` defaults to Auto and clamps to 0-2 (test_persisted_setting row).
- Manual: `ctl resize 480 800` on the mock with Print Status, Settings > WiFi (typed password,
  keyboard dismissed), and a bed-mesh overlay open; screenshots before/after. Device: one
  Android phone + one tablet with auto-rotate on/off; Fold inner display in portrait.

## Decisions (Preston, 2026-12-10)
1. A modal or keyboard open at rotation: catch up on close. The screen behind rotates; the
   dialog keeps its layout until it closes. No `Modal::rebuild_top` work.
2. Embedded (Pi, DRM, fbdev): `/display/rotate` stays restart-to-apply. Live rotation is for
   window and Android surface resizes only.
3. Android default: Auto rotate (`FULL_USER`), with a setting to lock landscape or portrait.
4. targetSdk 37 ships with rotation (phase 6 below).

## Open items
- Whether Android delivers one or two resizes per rotation and whether the 250 ms debounce
  merges them.
- Which chrome tokens differ across a rotation (phase 3 starts by measuring).
- Camera reconnect cost on rotation; never test it on a printing U1.
