# Submodule Patches

Local patches applied to git submodules. Managed by `mk/patches.mk` — run `make reapply-patches` to reset and reapply all.

## Base Version

**LVGL**: upstream tag `v9.6.1` (commit `a57f5f688`)

## Upstream PR Status

Several patches have been submitted upstream to [lvgl/lvgl](https://github.com/lvgl/lvgl), from the fork at [prestonbrown/lvgl-fork](https://github.com/prestonbrown/lvgl-fork) (the LVGL PR fork — not to be confused with `lib/helix-xml`). **Do not delete that fork while any PR below is open; deleting it closes them.**

A patch here is droppable only when its PR is *merged*. **Closed does not mean merged** — read the status cell before dropping anything on a version bump.

| PR | Title | Patches Included | Status |
|----|-------|-----------------|--------|
| [#9827](https://github.com/lvgl/lvgl/pull/9827) | fix(string): NULL guard for lv_strdup | `lvgl-strdup-null-guard` | **Closed, rejected.** LVGL keeps POSIX semantics (NULL to `strdup` is UB). Never droppable — keep permanently |
| [#9828](https://github.com/lvgl/lvgl/pull/9828) | fix(slider): block perpendicular scroll chain while dragging | `lvgl_slider_scroll_chain` | **Closed, withdrawn.** Still required at v9.6.0: upstream's 95421b26c fixes the knob updating during a scroll, not the scroll chain |
| [#9829](https://github.com/lvgl/lvgl/pull/9829) | fix(evdev): Protocol-A multitouch release handling | `lvgl-evdev-protocol-a` | **Merged** as fccb46a1f (v9.6.0); the patch still carries what the merge lacks |
| [#9830](https://github.com/lvgl/lvgl/pull/9830) | fix(arc): guard against negative inner radius | `lvgl_arc_draw_guard` | **Merged** as e9d81b3a9, in v9.6.0; patch retired |
| [#9831](https://github.com/lvgl/lvgl/pull/9831) | fix(draw): comprehensive NULL safety for SW draw pipeline | `lvgl_blend_null_guard`, `lvgl_blend_buf_bounds_clip`, `lvgl_blend_color_null_guard`, `lvgl-fix-signed-unsigned-draw-coords`, `lvgl_draw_sw_label_null_guard`, `lvgl_refr_reshape_null_guard`, `lvgl_img_null_guard`, `lvgl_blur_null_guard`, `lvgl_draw_buf_oom_guard` | Open. Only the draw-coords clip reached v9.6.0 (2efe79d92), so `lvgl-fix-signed-unsigned-draw-coords` is retired; the other eight stay |
| [#9832](https://github.com/lvgl/lvgl/pull/9832) | fix(fbdev): stride-based bpp, BGR auto-detect, buffer alignment, skip-unblank | none (all four retired) | **Merged** as 508dfc7e5 (v9.6.0) |

## LVGL Patches

Applied in order by `mk/patches.mk`. Grouped by subsystem.

### Display Drivers

| Patch | File(s) | Purpose | Upstream |
|-------|---------|---------|----------|
| `lvgl-drm-flush-rotation.patch` | `lv_linux_drm.c`, `include/lvgl/drivers/display/lv_linux_drm.h` | DRM plane rotation API + 180deg software rotation via shadow buffer + legacy drmModeSetCrtc fallback | Project-specific |
| `lvgl-drm-mmap64.patch` | `lv_linux_drm.c` | `_FILE_OFFSET_BITS 64` so the dumb-buffer `mmap()` keeps DRM's >4 GiB map offset on 32-bit targets (pi32), widen `drm_buffer_t::offset` to 64 bits, fix the `%u`/`%lu` log formats | Upstream bug, not yet submitted |
| `lvgl-drm-egl-getters.patch` | `lv_linux_drm_egl.c` | EGL implementation of `lv_linux_drm_get_fd()` (declared by drm-flush-rotation) | Project-specific |
| `lvgl-drm-preferred-mode.patch` | `lv_linux_drm.c`, `include/lvgl/drivers/display/lv_linux_drm.h` | `lv_linux_drm_set_preferred_mode()`: the dumb-buffer driver picks the connector mode matching a requested hdisplay x vdisplay before `set_file` (#766) | Project-specific |
| `lvgl-drm-set-master.patch` | `lv_linux_drm.c` | The dumb-buffer driver retries `drmSetMaster()` for about 1 s before modesetting, and logs a clear cause if another process keeps master | Project-specific |
| `lvgl-egl-vsync.patch` | `lv_opengles_egl.c`, `.h`, `lv_linux_drm_egl.c`, `include/lvgl/drivers/display/lv_linux_drm.h` | `lv_opengles_egl_set_vsync()` and the display-level `lv_linux_drm_egl_set_vsync()`: the EGL context hardcodes `vsync = false`, so a frame finished while a flip is in flight is replaced unshown. `HELIX_EGL_VSYNC=1` turns the wait on (`src/platform/display/display_backend_drm.cpp`) | Project-specific |
| `lvgl-fbdev-vsync-runtime.patch` | `lv_linux_fbdev.c`, `include/lvgl/drivers/display/lv_linux_fbdev.h` | `lv_linux_fbdev_set_vsync()`: the `FBIO_WAITFORVSYNC` wait before each frame's first flush is a per-display flag that starts at `LV_LINUX_FBDEV_VSYNC` (0 in `lv_conf.h`) instead of the compile-time constant alone. `HELIX_FBDEV_VSYNC=1` turns it on (`src/platform/display/display_backend_fbdev.cpp`) (#2111) | Project-specific |
| `lvgl-fbdev-render-scale.patch` | `lv_linux_fbdev.c`, `include/lvgl/drivers/display/lv_linux_fbdev.h` (after `lvgl-fbdev-vsync-runtime.patch`) | `lv_linux_fbdev_set_render_scale()`: LVGL lays out at a logical size below the framebuffer's, and each partial flush is rotated and upscaled into the framebuffer in one pass by `helix_render_blit()` (`src/platform/render_scale.cpp`). `/display/render_scale` or `HELIX_RENDER_SCALE` (`src/platform/display/display_backend_fbdev.cpp`) | Project-specific |
| `lvgl-drm-render-scale.patch` | `lv_linux_drm.c`, `include/lvgl/drivers/display/lv_linux_drm.h` (after `lvgl-drm-mmap64.patch`) | `lv_linux_drm_set_render_scale()`: the dumb-buffer driver gives LVGL one logical canvas (direct mode), and each frame upscales its areas and the previous frame's into the dumb buffer it flips, with `helix_render_blit()` | Project-specific |
| `lvgl-drm-vt-switch.patch` | `lv_linux_drm.c`, `lv_linux_drm_egl.c`, `include/lvgl/drivers/display/lv_linux_drm.h` (after `lvgl-egl-partial-upload.patch`) | `lv_linux_drm_wait_flip()` waits out the page flip in flight before DRM master is dropped, and `lv_linux_drm_request_modeset()` makes the next commit set the mode again after the kernel console drove the CRTC. Both drivers: the dumb-buffer one re-adds ALLOW_MODESET to its next atomic commit; the EGL one clears `crtc_isset`, so its next frame runs `drmModeSetCrtc` with the current buffer. Used by the VT switch in `src/platform/display/display_backend_drm.cpp` (#955) | Project-specific |
| `lvgl-egl-partial-upload.patch` | `lv_linux_drm_egl.c`, `lv_linux_drm_egl_private.h`, `include/lvgl/drivers/display/lv_linux_drm.h`, `lv_opengles_texture.c`, `lv_opengles_texture_private.h`; creates `lv_linux_drm_egl_upload.h` | `lv_linux_drm_egl_set_partial_upload()` and `lv_linux_drm_egl_request_full_upload()`: the flush sends the display texture only the flushed areas (`glTexSubImage2D`), and the whole buffer on the first frame, into a new texture or size, and after a request. The decision is `lv_linux_drm_egl_upload_plan()`, a pure header the unit tests include. `HELIX_EGL_PARTIAL_UPLOAD=1` turns it on (`src/platform/display/display_backend_drm.cpp`). 9.6 presents through the shared `lv_opengles_texture_render_display()`; the patch splits its software branch so `lv_opengles_texture_present_display()` presents without re-uploading, and the DRM flush uploads per flush (full via the stock function, sub-areas via `glTexSubImage2D` in the display's color format) | Project-specific |
| `lvgl-egl-xrgb-shader.patch` | `lv_opengles_driver.c`, `include/lvgl/drivers/opengles/lv_opengles_driver.h`, `assets/lv_opengles_shader.c` | `lv_opengles_render_display()` sets `u_ColorDepth` 24 for an `XRGB8888` display (9.6 uses the format's bpp, 32), and both display shaders (GLSL 100 and 300 es) then ignore the texture's fourth byte. `lv_opengles_driver.h` gains `HELIX_LV_OPENGLES_XRGB_IGNORES_X`, and `display_backend_drm.cpp` refuses to compile the EGL backend without it. `HELIX_EGL_XRGB=1` keeps the display `XRGB8888` | Project-specific |
| `lvgl-egl-upload-in-place-rotation.patch` | `lv_linux_drm_egl.c`, `lv_linux_drm_egl_upload.h` (after `lvgl-egl-partial-upload.patch`) | `lv_linux_drm_egl_upload_in_place()` takes `matrix_rotation` instead of the angle: direct mode draws at the rotated resolution the texture is reshaped to, so a GPU-rotated display keeps sending only flushed areas | Project-specific |
| `lvgl-opengles-quarter-turn-direction.patch` | `lv_opengles_driver.c` | `lv_opengles_render_display()` exchanges the 90 and 270 quarter turns (LVGL turns counter-clockwise, the vertex table clockwise), so touch on a GPU-rotated display matches the picture. Correct for the DRM path (`v_flip=false`); SDL-EGL and Wayland pass `v_flip=true` and need the opposite direction, so only DRM software rendering is verified | Project-specific |
| `lvgl-opengles-texture-align.patch` | `lv_opengles_texture.c`, `lv_opengles_texture_private.h` | The software-rendered texture draw buffer `fb1` is aligned to `LV_DRAW_BUF_ALIGN` inside an over-allocated block (`fb1_alloc` is what gets freed); reshape allocates the new buffer before freeing the old, since 32-bit malloc alignment fails `lv_display_set_buffers()` | Project-specific |

### Draw Pipeline

| Patch | File(s) | Purpose | Upstream |
|-------|---------|---------|----------|
| `lvgl_blend_null_guard.patch` | `lv_draw_sw_blend.c` | NULL check for layer/draw_buf at blend entry | PR #9831 |
| `lvgl_blend_buf_bounds_clip.patch` | `lv_draw_sw_blend.c` | Clip blend_area to layer->buf_area | PR #9831 |
| `lvgl_blend_color_null_guard.patch` | `lv_draw_sw_blend_to_*.c` (16 files) | NULL dest_buf checks in all per-format blend functions | PR #9831 |
| `lvgl_draw_sw_label_null_guard.patch` | `lv_draw_sw_letter.c` | NULL check for font/glyph before all glyph format rendering | PR #9831 |
| `lvgl_draw_buf_oom_guard.patch` | `lv_draw_buf.c` | Remove redundant LV_ASSERT_MALLOC before NULL check | PR #9831 |
| `lvgl_refr_reshape_null_guard.patch` | `lv_refr.c` | NULL guard on draw_buf reshape failure, skip render gracefully | PR #9831 |
| `lvgl_style_invalidate_drawn_only.patch` | `lv_obj_style.c` | A style change invalidates a widget's old area only once the widget has been rendered; LVGL 9.6 otherwise invalidates a 1x1 area for every widget it constructs |
| `lvgl_style_report_refreshes_every_part.patch` | `lv_obj_style.c` | `lv_obj_report_style_change()` rebuilds both of a widget's style cache masks (MAIN and the other parts), not only the part of the first matching style; with `LV_OBJ_STYLE_CACHE` on, a property added to a knob or indicator style otherwise reads as its default | Upstream bug, not yet submitted |
| `lvgl_display_matrix_rotation_getter.patch` | `lv_display.c` | `lv_display_get_matrix_rotation()` answers false without `LV_DRAW_TRANSFORM_USE_MATRIX` instead of failing an argument check; the DRM/EGL flush asks once per area, and the logged failures halved a Pi 3B's frame rate |
| `lvgl_img_null_guard.patch` | `lv_draw_sw_img.c` | NULL guard after go_to_xy in image mask path | PR #9831 |
| `lvgl_blur_null_guard.patch` | `lv_draw_sw_blur.c` | NULL checks after all ~15 lv_draw_buf_goto_xy() calls | PR #9831 |
| `lvgl_draw_render_thread_acquire.patch` | `lv_draw.c`, `lv_draw_private.h` | Make `lv_draw_task_t.state` a real atomic handshake (`LV_DRAW_TASK_STATE_GET`/`SET`) instead of trusting `volatile`, and wait for the draw units to finish before destroying a layer's `draw_buf` | Project-specific (the `volatile == atomic` assumption is upstream's; candidate to submit) |
| `lvgl-sw-draw-wait-for-finish.patch` | `lv_draw_sw.c` | Acquire/release accessors on the SW unit's `task_act` and `exit_status`, publishing task completion with the release store above, and skip a task whose `draw_dsc` is NULL rather than dereferencing it. The wait itself is upstream (fee343d59) | Project-specific |

### Widgets & Input

| Patch | File(s) | Purpose | Upstream |
|-------|---------|---------|----------|
| `lvgl_libinput_rescan_null_context.patch` | `lv_libinput.c` | `_rescan_devices()` returns false when `libinput_path_create_context()` fails (out of descriptors or memory), so the device search finds nothing this time instead of passing NULL to `libinput_path_add_device()` (#2284) | Project-specific: upstream `_rescan_devices` has no check either |
| `lvgl_defer_layout_until_sized.patch` | `lv_textarea.c`, `lv_textarea_private.h`, `lv_image.c` (after `lvgl_img_warn_obj_name.patch`) | A text area or image no layout has sized yet forces no layout of the screen. The text area's scroll to its cursor waits for the layout that sizes it and its label; the image's inner align and invalidation wait for its `LV_EVENT_SIZE_CHANGED`. Without it every text area forces two layouts, at construction and at each set_text: most of the first-open layouts of Material Temperatures and the AMS Slot Editor (#2374). Unchanged once sized | Project-specific (candidate to submit) |
| `lvgl_slider_scroll_chain.patch` | `lv_slider.c` | Block perpendicular scroll chain during drag (touchscreen UX) | PR #9828 closed — still needed at v9.6.0 |
| `lvgl-evdev-protocol-a.patch` | `lv_evdev.c`, `include/lvgl/drivers/indev/lv_evdev.h` | What 9.6's Protocol-A fix (fccb46a1f) lacks: released slots keep their last coordinates (9.6 zeroes them, causing phantom edge taps on Holtek 04d9:8030 / BTT-HDMI5) plus a per-slot trust gate for never-reported slots, `lv_evdev_get_last_raw()` (pre-swap, pre-scale reading for three-point calibration, #1259, #1276), the `HELIX_DEBUG_TOUCH` range log, and the `ABS_MT_POSITION` range fallback | Project-specific (Protocol-A release synthesis merged upstream as fccb46a1f) |
| `lvgl_scroll_throw_time_based.patch` | `lv_indev.c`, `lv_indev_private.h`, `lv_indev_scroll.c`, `include/lvgl/indev/lv_indev.h`, `lv_obj_private.h` | Scroll momentum by elapsed time: the throw vector is sampled in pixels per `LV_DEF_REFR_PERIOD` however slowly the device reads, and each throw step decays and moves by the ms since the last one, so a 300 ms frame glides like ten 33 ms frames. For a device with `arrival_reads` set (`src/application/sleep_input_wait.cpp`), reads faster than the period add up into period-long samples and a swipe's minimum speed is judged over a period; a device without it takes the stock path, SDL's per-event reads included. When animations run faster each frame shows its share of the throw step under way, so the feel is the same at a 14 ms refresh. `hold_release` lets a read leave a lift for a later one (`src/application/sleep_input_wait.cpp`). A touch on a list that is gliding stops it, can scroll it on, and presses nothing under it (`stops_glide`), except an object marked with `lv_obj_set_first_touch()`, which takes it as a press too. Apart from that, identical to stock at the nominal period | Project-specific |
| `lvgl_indev_active_cleared.patch` | `lv_indev.c` (after `lvgl_indev_delete_cancels_anim.patch` and `lvgl_scroll_throw_time_based.patch`) | `lv_indev_active()` names a device only during its read. `lv_indev_read()` marks the device active only after its early returns (no display, disabled, screen animation running), which skip the reset at the end of a read; stock leaves a disabled device's read timer naming it between reads. `lv_indev_delete()` clears the active object along with the active device, which upstream clears, when the device it frees is the active one. Without it a caller outside any read, such as `GridEditMode::enter()`, takes a disabled or freed device for a live gesture (#2177) | Project-specific |
| `lvgl_indev_disabled_tap.patch` | `lv_indev.c` (after `lvgl_indev_active_cleared.patch`) | A short tap on a disabled widget sends `LV_EVENT_CLICKED` to the input device alone, with the widget as its parameter; the widget still hears nothing. A scroll, a long press, a swipe or a touch that stops a glide reports nothing. Stock tells nobody, so the app could not say why a control is locked (`src/ui/ui_lock_reason.cpp`). An indev listener for `CLICKED` must check the disabled state before treating it as a click | Project-specific |
| `lvgl_label_pct_max_width_wrap.patch` | `lv_label.c` | A content-width wrapping label with a percentage max width wraps its text at that width (other long modes unchanged). Stock measures the text against the encoded style value, which never limits it, so the box clamps narrower while the label keeps one line's height and clips the rest | Project-specific (candidate to submit) |

### Core & Stdlib

| Patch | File(s) | Purpose | Upstream |
|-------|---------|---------|----------|
| `lvgl-strdup-null-guard.patch` | `lv_string_builtin.c`, `lv_string_clib.c` | NULL input guard for lv_strdup | PR #9827 rejected — permanent |
| `lvgl_observer_debug.patch` | `lv_observer.c` | Enhanced error logging with pointer/type info | Project-specific |
| `lvgl_observer_remove_null_guard.patch` | `lv_observer.c` | NULL guard for observer removal | Project-specific |
| `lvgl_subject_deinit_refuses_observers.patch` | `lv_observer.c`, `include/lvgl/core/lv_observer.h`, `lv_obj_style.c`, `lv_span.c` | `lv_subject_deinit()` marks the subject `deinitialized` and both `lv_subject_add_observer*` entry points refuse it with a warning until the next init, which would otherwise drop the observer list and orphan anything attached in between; the style and span binders release their user data instead of dereferencing a refused (NULL) observer (#1279) | Project-specific |
| `lvgl_thread_check_hook.patch` | `lv_observer.c`, `lv_timer.c`, `lv_obj_tree.c`; creates `lv_helix_thread_check.h` | Calls the weak `helix_lvgl_thread_check()` hook at every subject set/notify, `lv_timer_create`/`lv_timer_delete` and `lv_obj_delete`/`lv_obj_clean`, so `--test` and the unit binary catch LVGL calls made off the LVGL thread (`src/core/lvgl_thread_check.cpp`). Compiled out unless `lv_conf.h` sets `LV_HELIX_THREAD_CHECK`, which release builds and the firmware do not. `lv_subject_notify` checks its external callers only: the set functions reach the body through a static `subject_notify()` so one call reports once (#1942) | Project-specific |
| `lvgl_subject_string_dedup.patch` | `lv_observer.c` | `lv_subject_set_string()` compares exact strings (`lv_strcmp`) and returns early without copying or notifying when `!prev_value.pointer` and the text is unchanged; a truncating write still notifies so bound `text_input` widgets clip back to buffer capacity, and in-place callers passing `buf == value.pointer` skip the overlapping copy and always notify | Project-specific |
| `lvgl_obj_delete_null_guards.patch` | `lv_obj.c` | NULL guard at the top of `lv_obj_destructor` reporting `obj_destructor_null` through the helix telemetry hook | Project-specific |
| `lvgl_obj_flag_screen_parent_null_guard.patch` | `lv_obj.c`, `include/lvgl/core/lv_obj.h` | NULL-parent guards on the layout-dirty calls in `lv_obj_add_flag`/`lv_obj_remove_flag`, so a screen (no parent) can be hidden and unhidden; `ScreenHideHold` unhides the active screen after a screensaver or software sleep. `lv_obj.h` gains `HELIX_LV_OBJ_FLAG_SCREEN_PARENT_GUARD`, and `display_manager.cpp` refuses to compile without it | Upstream bug, not yet submitted |
| `lvgl_event_crash_hook.patch` | `lv_obj_event.c` | Weak-linked `helix_crash_note_event()` call at top of `event_send_core` — records innermost dispatch target+code for crash diagnostic reports | Project-specific |

### Guards, Crash Diagnostics and Memory

All project-specific.

| Patch | File(s) | Purpose |
|-------|---------|---------|
| `lvgl_async_del_crumb.patch` | `lv_obj_tree.c` | Records sync and async widget deletes in the crash breadcrumb ring (#840, #906) |
| `lvgl_obj_delete_async_dedup.patch` | `lv_obj_tree.c` | A second async delete of one object is reported and ignored |
| `lvgl_obj_get_screen_cycle_guard.patch` | `lv_obj_tree.c` | Caps the parent walk at 128, so a cyclic parent chain cannot hang it |
| `lvgl_obj_event_null_guards.patch` | `lv_obj_event.c` | A NULL object bails and is reported to telemetry |
| `lvgl_obj_pos_null_guards.patch` | `lv_obj_pos.c`, `lv_obj_style.c` | NULL guards in the blur walk and layout update |
| `lvgl_style_null_guards.patch` | `lv_obj.c`, `lv_obj_style.c` | NULL style pointers in transitions and the style cache |
| `lvgl_observer_null_guards.patch` | `lv_observer.c` | NULL subject guards; a string subject without a buffer is safe to read |
| `lvgl_grid_update_guard.patch` | `lv_grid.c` | Validates grid track descriptors before the update walks them (#983) |
| `lvgl_event_dispatch_cb_guard.patch` | `lv_obj_event.c`, `lv_event.c` | Checks an event callback pointer against the binary's text bounds and names the widget |
| `lvgl_event_dispatch_depth_guard.patch` | `lv_event.c` | Pairs a depth counter with the event chain and corrects a stale head (#906) |
| `lvgl_event_mark_deleted_defensive.patch` | `lv_event.c` | Bails on a corrupt event chain in `lv_event_mark_deleted()` |
| `lvgl_event_pop_unwind_safe.patch` | `lv_obj_event.c`, `lv_event.c`, `lv_event_private.h` | Pops the event on every scope exit, C++ unwinding included |
| `lvgl_event_stack_array.patch` | `lv_global.h`, `lv_event.c`, `lv_event_private.h` | An array-backed event stack in place of the linked list (#907) |
| `lvgl_lodepng_variable_sniff_guard.patch` | `lv_lodepng.c` | Only a source that declares itself encoded is sniffed as PNG (#1673) |
| `lvgl_lodepng_inflate_slack.patch` | `lodepng.c` | A PNG decode does not end with a 1.5x reallocation |
| `lvgl-image-cache-oversize-uncached.patch` | `lv_bin_decoder.c`, `lv_lodepng.c` | An image larger than the whole image cache draws uncached instead of vanishing |
| `lvgl_observer_obj_hold.patch` | `lv_observer.c`, `lv_observer.h`, `lv_observer_private.h` | Holds a widget's observers, so a sleeping display updates nothing (#2037) |
| `lvgl_layout_dirty_refr_request_once.patch` | `lv_obj_pos.c` | One refresh request per layout pass |
| `lvgl_translation_warn_once.patch` | `lv_translation.c` | A missing language pack warns once per language |

### Project-Specific (not submitted upstream)

| Patch | File(s) | Purpose |
|-------|---------|---------|
| `lvgl_label_text_transform.patch` | `lv_label.c`, `include/lvgl/widgets/lv_label.h`, `lv_label_private.h` | text_transform_upper flag for i18n-safe uppercase at text-set time |
| `lvgl_label_wrap_at_spaces.patch` | `lv_text.c`, `include/lvgl/font/lv_text.h`, `lv_label.c`, `include/lvgl/widgets/lv_label.h`, `lv_label_private.h` (after `lvgl_label_pct_max_width_wrap.patch`) | `LV_TEXT_FLAG_BREAK_SPACES_ONLY` and `lv_label_set_wrap_at_spaces()`: a label wraps only at spaces and new lines, so `[save_variables]` never splits at its `_`. The label adds the flag to both its size calculation and its draw descriptor. `LV_LABEL_WRAP_AT_SPACES` tells helix-xml the setter exists |
| `lvgl_translation_tail_packs.patch` | `lv_translation.c`, `include/lvgl/core/lv_translation.h` (after `lvgl_translation_threadsafe.patch`) | `lv_translation_set_new_packs_at_tail()`: while set, dynamic packs are appended to the END of the lookup order, so plugin packs only supply tags the app does not translate | Project-specific |
| `lvgl_check_arg_site_logger.patch` | `include/lvgl/config/lv_conf_internal.h`, `include/lvgl/debugging/lv_check_arg.h`, `lv_log.c` | `LV_CHECK_ARG_LOG_MODE_SITE`: every failed check logs through one cold `lv_check_arg_failed_at(file, line)`, so a check site costs a call instead of its strings. The ESP32 firmware selects it; the desktop stays VERBOSE, whose text `lvgl_log_handler.cpp` matches |
| `lvgl_sdl_window.patch` | `lv_sdl_window.c`, `lv_sdl_private.h` | Resizable desktop window (272x272 minimum), multi-display positioning, Android support (LVGL draws at the native surface size; the UI scale supplies the density's layout scale), macOS crash fix, a new renderer on `SDL_RENDER_DEVICE_RESET` (the backend's `reset_renderer`) |
| `lvgl_draw_sdl_stride_fix.patch` | `lv_draw_sdl.c` | Four `lv_draw_sdl` fixes: real stride for `SDL_UpdateTexture`, zero the full aligned buffer, normalize polyline points, decline canvas targets in evaluate |
| `lvgl_sdl_sw.patch` | `lv_sdl_sw.c` | Uploads only the flushed rows to the texture, times the upload, copy and present (`lv_sdl_sw_update_times`), `SDL_BLENDMODE_NONE` for the framebuffer texture (Android GLES promotes RGB888 to RGBA), `posix_memalign` draw buffers on Android, `reset_renderer` for a lost GL context, and a NULL guard in `deinit_display` for a failed init |
| `lvgl_sdl_keyboard_select.patch` | `lv_sdl_keyboard.c` | Maps `SDLK_SELECT`, a TV remote's OK (Android `DPAD_CENTER`), to `LV_KEY_ENTER`, and finds its keyboard by a registry rather than its read callback, which the key navigator wraps; without it every SDL key is dropped (#1871) |
| `lvgl_theme_breakpoints.patch` | `lv_theme_default.c` | Custom breakpoint tuning for 480-800px |

## Dropped Patches (v9.5.0)

LVGL 9.5 removed the entire XML system from core. These patches are now in `lib/helix-xml/`:

- `lv_xml.c` / `.h` -- `lv_xml_get_const_silent()` addition
- `lv_xml_style.c` -- `translate_x`/`translate_y` using `lv_xml_to_size()`
- `lv_xml_image_parser.c` -- image "contain"/"cover" alignment enums

## Retired at v9.6.0

v9.6.0 does what these did, so they were deleted at the bump:

| Patch | Upstream |
|-------|----------|
| `lvgl_display_sync_cb.patch` | 4170bcb1e: `lv_display_set_sync_cb()` and the sync events |
| `lvgl_check_arg_backport.patch` | 78f2b5139, 0043765ad: `LV_CHECK_ARG` in `include/lvgl/debugging/lv_check_arg.h` |
| `lvgl-fix-signed-unsigned-draw-coords.patch` | 2efe79d92 clips the mask-rect `draw_area` to `buf_area`; the out-of-range `goto_xy` log is now an `LV_CHECK_ARG` |
| `lvgl_arc_draw_guard.patch` | e9d81b3a9 (#9830) |
| `lvgl_arc_subject_null_guard.patch` | Unreachable: `lv_arc_bind_value()`, the callback's only registrant, refuses a NULL subject (ccdda9149, needs `LV_USE_CHECK_ARG`) |
| `lvgl_draw_sw_img_buf_height_guard.patch` | ca1840333 (#9776) clamps `buf_h` at all four sites |
| `lvgl_lodepng_bpp_guard.patch` | Unreachable: ff65e702e (#9882) rejects bit depths above 8 in `lodepng_inspect()` before the decode allocates |
| `lvgl_flex_hidden_grow_gap.patch` | 171196b95, which it backported |
| `lvgl_fbdev_stride_bpp.patch` | 508dfc7e5: bpp from `line_length / xres_virtual` (xres when 0), standard depths only |
| `lvgl_fbdev_skip_unblank.patch` | 508dfc7e5 |
| `lvgl-fbdev-bgr-swap.patch` | 508dfc7e5 |
| `lvgl-fbdev-buffer-align.patch` | 508dfc7e5 |
| `lvgl_fbdev_arg_guards.patch` | ed6ebda9f (`LV_CHECK_ARG` in the fbdev setters) and 508dfc7e5 (bpp logged after correction) |
| `lvgl_drm_egl_render_mode_fix.patch` | ce112eba1 (#9806), which it was |
| `lvgl_texture_cache_null_guard.patch` | ec053a0d9 (#9770), which it was |

## Retired at release/v9.6

The `release/v9.6` backports do what these did:

| Patch | Upstream |
|-------|----------|
| `lvgl_dropdown_list_label_options.patch` | ab49eae0e (#11156), the backport of 99b1296ab it carried |
| `lvgl_canvas_destructor_cache_drop.patch` | bb1ff0af4 (#10916): the destructor drops only the canvas's own static buffer |

## libhv Patches

| Patch | Purpose |
|-------|---------|
| `libhv-chunk-size.patch` | `Http1Parser.cpp`'s `on_chunk_header` keeps the peer's chunk size as a `uint64_t` and clamps it before the body reserve, and hands `http_cb` the size saturated to `size_t`; in an `int`, a size of 2^31 or more went negative and the reserve threw `std::length_error` out of http_parser's C callback. A message with an `http_cb` reserves no body at either the chunk header or a Content-Length, since its body goes to the callback |
| `libhv-dns-resolver-fallback.patch` | Direct UDP DNS resolution fallback for statically-linked builds where `getaddrinfo()` fails |
| `libhv-eventloop-stop-race.patch` | `EventLoop::stop()` asks the loop to stop and leaves `loop_` set: the loop thread may still be in a callback that reads it, and `hloop_tid()` does not check for NULL, so a loop thread stopped from another thread takes a SIGSEGV when a callback posts. The loop thread clears the loop in `run()` under the loop's mutex, which `postEvent()` holds across its check, then frees it outside that mutex, so nothing is posted to a freed loop; a stop asked for before the loop is running is honored by a timer one millisecond in, and `pause()` and `resume()` use the loop under the same mutex (nightly TSAN via `LoopBatchSource`, prestonbrown/helixscreen#1293) |
| `libhv-eventloopthread-join.patch` | `EventLoopThread::join()` recognizes the loop thread by the id it stored at its start, not by `EventLoop::tid()`, which returns the caller's own id once `run()` has cleared the loop; and `stop(true)` waits whether or not this call is the one that asked the loop to stop; two threads that both ask to wait take turns at the join, and `is_loop_thread()` says whether the caller is that thread, inside the teardown too. Before it, `stop(true)` could return without joining while `hloop_free()` was still running close callbacks, and `~TcpClientTmpl` then destroyed the channel and the callbacks those close callbacks use (tests/unit/test_event_loop_stop_race.cpp forces both windows) |
| `libhv-hlog-fsync-flag-lock.patch` | `logger_enable_fsync()` sets the flag under the logger's `mutex_`, which `logfile_write()` already holds when it reads it: `HttpServer`'s loop thread turns fsync off at start while other threads log (ThreadSanitizer, a libhv server and client in one process) |
| `libhv-hlog-thread-safe-localtime.patch` | `_POSIX_C_SOURCE` define before the headers so `localtime_r()` is declared under `-std=c99` (libhv's default off Linux); the implicit-int return becomes a garbage pointer and the first `tm` dereference segfaults. `logger_create()` calls `tzset()` once, before any logging thread reaches `localtime_r()`, which otherwise races on glibc's TZ string (ThreadSanitizer, `logger_print`) |
| `libhv-hthreadpool-wait-lock.patch` | `hthreadpool` `stop()` publishes `STOP` under `task_mutex`, so a worker cannot miss the wakeup and stall `join()` for the 60 s idle time; `commit()` reads the queue size through the locked `taskNum()` (ThreadSanitizer via `ThumbnailProcessor`); and `createThread()` reserves the worker slot under `thread_mutex` before spawning, so concurrent commits cannot both pass the cap check and run live workers past `max_thread_num` (#1585) |
| `libhv-http-request-cancel-atomic.patch` | Dedicated `std::atomic` for `HttpRequest::Cancel()` — as a bitfield it shared a word with the redirect/proxy bits, so a cross-thread cancel raced `ParseUrl()`'s read-modify-write |
| `libhv-http-request-hook.patch` | `hv_set_http_request_hook()`: one hook sees every client request in `http_client_make_request`, after its URL is parsed, so `moonraker_auth` attaches `X-Api-Key` to the requests bound for the configured Moonraker without every call site doing it |
| `libhv-openssl-static-link.patch` | Build hooks: `LIBHV_TARGET_TYPE` forces the library's output types (empty leaves upstream's `BUILD_SHARED`/`BUILD_STATIC` in charge), `OPENSSL_LIBS` replaces `-lssl -lcrypto`, and `OBJDIR`/`LIBDIR` build objects and the archive out of tree per architecture |
| `libhv-openssl3-old-peers.patch` | `hssl_ctx_new()` gives a context that does not verify its peer (every connection except those to our own servers) the reach of an OpenSSL 1.1.1 default client: security level 0, TLS 1.0 and up, servers without RFC 5746, and the classic key-exchange groups without ML-KEM. Compiled only against OpenSSL 3 |
| `libhv-accept-cloexec.patch` | `nio_accept()` takes each connection with `accept4(SOCK_CLOEXEC)` (`accept()` then `FD_CLOEXEC` off Linux), so a child the app execs holds no client connection of a libhv server |
| `libhv-own-list-header.patch` | Adds `base/hv_list.h`, a BSD-3-Clause list holding the names libhv uses (`list_init`, `list_empty`, `list_add`, `list_del`, which leaves NULL links, `list_entry`, `list_for_each`, `list_for_each_safe`), and points `hevent.h`, `hdns.c` and `nlog.c` at it. `base/list.h`, a copy of the Linux kernel's GPL-2.0-only list header, is left in the submodule and nothing compiled includes it |
| `libhv-tcpclient-reconnect-resilience.patch` | `TcpClient` reconnect hardening: every dial, first and retry, resolves the host synchronously through `ResolveAddr()` instead of upstream's `hdns`, which reads only `/etc/resolv.conf` and `/etc/hosts` (no mDNS `.local` names, and on Android, with no `resolv.conf`, it asks 8.8.8.8); a host whose IP changed is no longer dialed at its stale address, and a failed re-resolve keeps the last known one. It also locks `reconn_setting` against the caller's thread, guards the reconnect timer against a stopped event loop, defers old-channel destruction to the loop thread (the onclose closure was freed while still running), and reschedules instead of dropping the retry chain on transient `::socket()` failures |
| `libhv-websocket-backoff-on-upgrade.patch` | Undo `open()`'s premature backoff reset when the upgrade handshake never reached WS_OPENED — a failing upgrade used to restart the reconnect delay from scratch on every attempt |
| `libhv-websocket-open-install-once.patch` | Install the TcpClient-level channel callbacks exactly once in the constructor — `open()` reassigned those `std::function` members from the caller's thread, freeing the closure's heap storage under a concurrently running callback |
| `libhv-websocket-dial-on-loop-thread.patch` | `WebSocketClient::open()` resolves the host on the caller's thread and posts the dial to the loop thread, so `createsocket()` (the socket, the io slot, the channel pointer, the remote address) never runs while the loop thread's own `startConnect()` reads them (#1293); the dial replaces the previous session without touching the reconnect setting, and a channel closed on request re-arms no retry of its own, so the caller's `setReconnect()` calls around a close stand; every `send()` queues its message on the loop thread, which alone frames and writes it, on a counted copy of the channel; `reconn_setting` reads in the handshake take `reconn_mtx`, and `connect_timeout` / `ping_interval` are atomic |
| `libhv-websocket-upgrade-deadline.patch` | The upgrade reply gets the connect timeout, floored at 10 s, as a read deadline, cleared once the socket opens, so a peer that accepts TCP and never answers closes the channel and the normal reconnect and backoff run |
| `libhv-http-truncated-body-error.patch` | A connection that closes before the body reaches its Content-Length or final chunk is an error, not a success with a cut-off body |
| `libhv-recv-idle-timeout.patch` | A sync request can set an idle timeout on receive, and a cancel lands within one wait slice |
| `libhv-outbound-socket-hook.patch` | One hook sees every outbound TCP socket before `connect()`, so the Android app can route LAN sockets over a Wi-Fi with no internet |

## libnl Patches

| Patch | Purpose |
|-------|---------|
| `libnl-socket-time-include.patch` | `lib/socket.c` includes `<time.h>` (GCC 14+). `libnl-build` in `mk/deps.mk` applies it, not `mk/patches.mk` |

## Retired at libhv 7ed167ce83

Upstream master now does what these did:

| Patch | Upstream |
|-------|----------|
| `libhv-streaming-upload.patch` | 99d5a6d (ithewei/libhv#795): `uploadLargeFormFile()`, byte-identical |
| `libhv-connect-timeout-poll.patch` | ada9e70 (ithewei/libhv#800): `ConnectFDTimeout` waits in `poll()` on every Unix |
| `libhv-hloop-preallocate-ios.patch` | f7b8cd2 (ithewei/libhv#900): `hloop_init()` allocates `loop->ios` |
| `libhv-hloop-status-atomic.patch` | 7ed167c (ithewei/libhv#942): the loop's status and thread id are `hatomic_t` |

## spdlog Patches

`lib/spdlog` is one checkout for every worktree, so it is never patched in place: the build copies
the header into `build/generated/spdlog-overlay/`, patches the copy and finds it first
(`SPDLOG_OVERLAY` in the `Makefile`, the rule in `mk/patches.mk`).

| Patch | Purpose |
|-------|---------|
| `spdlog-shared-formatter.patch` | `logger::log_()` is compiled once per combination of argument types; formatting, building the message and catching errors move into one shared function, about 800 KB less program on x86 |

## Lua Patches

Base: Lua v5.4.9 (`lib/lua`). Lua is compiled as C++ for the plugin runtime (`src/plugin/`).

| Patch | Purpose |
|-------|---------|
| `lua-pattern-step-budget.patch` | Every 16384 calls to `lstrlib.c`'s `match()`, run the state's count hook with a NULL `lua_Debug`. The count hook counts VM instructions, so it never fires inside a C function, and a backtracking pattern such as `("a"):rep(1e4):find(".-.-.-.-x")` would freeze the UI past the plugin time budget. `LuaRuntime::budget_hook` is that hook |

A worktree set up before `lib/lua` joined the private checkouts still has it as a symlink into the main tree, so its build patches the shared copy. Convert it with `scripts/setup-worktree.sh <branch> --setup-only` from the main tree; `test -L lib/lua` in the worktree then reports false.

## Usage

```bash
# Automatic (preferred) — applies all patches if needed
make apply-patches

# Force reset and reapply all
make reapply-patches

# Regenerate a patch after manual edits in lib/lvgl/ (or lib/libhv/, lib/lua/) — SEE THE WARNING BELOW FIRST
git -C lib/lvgl diff src/path/to/file.c > patches/patch_name.patch
```

### Regenerating a patch whose file is shared

That `git diff` recipe is only safe when exactly one patch touches the file. **A dozen-plus files
are touched by more than one patch**, so for those it silently folds every other patch's hunks
into the one being regenerated. `src/misc/lv_event.c` has seven patches; `lv_obj_event.c` and
`lv_obj_tree.c` have four each.

Check before regenerating:

```bash
# how many patches claim this file?
grep -l "diff --git a/src/path/to/file.c" patches/*.patch
```

If more than one, do not use `git diff`. Take the pristine file, apply only this patch's own
changes to it, and diff that:

```bash
git -C lib/lvgl show v9.6.0:src/path/to/file.c > /tmp/pristine.c
cp /tmp/pristine.c /tmp/patched.c
# edit /tmp/patched.c with only this patch's changes
diff -u --label a/src/path/to/file.c --label b/src/path/to/file.c /tmp/pristine.c /tmp/patched.c \
  | sed '1i\
diff --git a/src/path/to/file.c b/src/path/to/file.c' > patches/patch_name.patch
```

Then `make reapply-patches` from clean and confirm every patch still reports as applied. A
folded patch usually still applies on a clean tree, so the duplication only surfaces later as
a conflict or a doubled hunk.

### A patch superseded by a later patch

A from-clean fatal on a patch that regenerating does not fix is usually this: a later patch
now owns every file the failing one touches — its guards were rewritten, its data structures
replaced — so the old patch's hunks describe a tree that no longer exists anywhere. Because
`git apply` is atomic, even one dead file kills the live hunks in the others.

Distinguish it from ordinary drift before regenerating: for each file the failing patch
touches, ask which patches also touch it and whether a later one now carries the same guard.

```bash
# which patches touch a file, in apply order (the order in mk/patches.mk)?
grep -l "diff --git a/src/path/to/file.c" patches/*.patch
```

A wholly superseded patch is deleted — from `patches/`, from its `mk/patches.mk` stanza, and
from `mk/patch-markers.tsv` (`make regen-patch-markers` after the first two) — not
regenerated: regenerating it against the current tree just folds the later patch's hunks in.
Keep the filename out of the graveyard debate entirely; a partially superseded patch (some
files live, some dead) is reduced to its live sections and regenerated the shared-file way
above, per file.

**Apply verdicts:** each patch's block in `mk/patches.mk` calls
`scripts/apply_submodule_patch.sh <submodule-dir> <patch> <label> [note]`, which decides three ways:
apply it, recognize it as already applied (reverse check), or refuse. A bare `apply --check`
cannot tell "already applied" from "drifted and will never apply" — both exit non-zero — and a
file-dirty test breaks when a patch stops touching X or when another patch dirties it first.
Patches that share a file can fail both checks on a correctly patched tree, so in-place runs
warn and `make reapply-patches` is the run that judges: from clean, a patch that will not take
its apply branch is fatal. The optional note (libhv patches carry one) names the runtime
consequence of building without the patch, appended to the two verdicts that mean "this
patch may be missing".

The flag is a claim about the tree — "this run started from pristine submodules" — and the
claim is verified, not assumed. `mk/patches.mk` settles it once at recipe start (before any
stanza has dirtied a shared file) by asking git whether the patched files are pristine, and
writes the answer where the helper reads it. A checkout that is not pristine — the state
`make clean` leaves behind, stamp gone but submodules still patched — downgrades the fatal to
the in-place warn with the remedy named, instead of failing a healthy tree and telling you to
regenerate correct patches. CI runners are fresh clones, so every workflow sets
`HELIX_PATCHES_FROM_CLEAN=1` at the workflow level, reaching applies inside plain `make -j`
build steps — `scripts/check_workflow_submodules.py` fails a workflow that drops it.

**Patch markers:** presence is checked separately from applicability. `mk/patch-markers.tsv`
names, for every file each wired patch touches, one line it adds (or removes) there that
upstream never contained, and
`scripts/check_patch_markers.py` greps the checkout for each on every build, failing with the
patch's name and its consequence when one is missing. The marker is a plain text search: it
needs no git, so it holds in a docker build rsynced from a worktree where the submodules are
not repositories at all, and a sibling patch moving shared context cannot make a healthy tree
fail it the way an apply-check can. Three states fail loudly rather than pass vacuously: a
wired stanza with no row (new patch), a patch file whose hash no longer matches the table
(changed patch), and a missing or reintroduced marker (missing patch). `make
regen-patch-markers` reapplies from clean and rederives the table; run it whenever a patch
changes. Per file, not per patch: a patch whose other files were reverted would otherwise
pass on the one file that kept its change. Each file qualifies with one added or removed line
of at least 12 characters that upstream does not contain and no other patch introduces —
every file of every wired patch has one, and the generator refuses rather than leave a silent
gap.
