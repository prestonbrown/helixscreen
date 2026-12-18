# VT Switching on the DRM Backend

Ctrl+Alt+Fn on a keyboard plugged into a DRM board hands the screen to a text console, and switching back returns the UI (#955). It is for service work at the printer with no network.

## Where it works

| Backend | Behavior |
|---------|----------|
| DRM dumb buffers (`drm`) and DRM EGL (`egl`) | Switches both ways |
| fbdev, SDL | Off |
| No VT (SSH session, container) or `VT_SETMODE` refused | Off; one `[VtSwitch] ... stays off` log line |

## How it works

- `DisplayBackendDRM::create_display()` reads the VT on screen with `VT_GETSTATE` once. Console suppression (`KD_GRAPHICS`) and the switch protocol both open that `/dev/ttyN`.
- The service user opens the VT through group `tty`. Device nodes default to `crw------- root:tty` on some boards (Pi OS), so a root `ExecStartPre` in `config/helixscreen.service` adds group write, and only that, to `/dev/tty0` and the VT `fgconsole` names (`tty1` when it cannot tell). It logs each node it changed; a failure there never stops the service.
- `DisplayManager::init()` turns on `VT_PROCESS` mode. The splash and the watchdog never do, because only the app's main loop answers the kernel.
- The release and acquire signals (`SIGRTMIN`, `SIGRTMIN+1`) only set a flag and write the main-loop wake pipe. `DisplayManager::service_vt_switch()` acts on them each loop pass, through `helix::VtSwitchController` (`include/vt_switch_controller.h`, tests tagged `[vt_switch]`).
- **Switching away:** invalidation goes off, queued areas are drawn, the page flip in flight lands (`lv_linux_drm_wait_flip()`), and input devices are turned off. Then DRM master is dropped and `VT_RELDISP 1` lets the switch go ahead. The panel is woken for the console and kept from dimming while it is away.
- **Switching back:** DRM master is taken (retried every few loop passes while another client holds it) and `VT_ACKACQ` sent. The next commit sets the mode again (`lv_linux_drm_request_modeset()`): the dumb-buffer driver adds `ALLOW_MODESET` to its atomic commit, the EGL driver calls `drmModeSetCrtc` with the current buffer. On EGL the whole texture is uploaded again. Events queued in the drivers while away are drained without reaching LVGL, and the whole screen repaints.
- Each step logs its duration at info: `[VtSwitch] Release: rendering stopped / page flip settled / DRM master dropped in N ms`, `[VtSwitch] Acquire: DRM master set / modeset and full redraw requested in N ms`, then `[VtSwitch] Acquire: first frame sent to the panel N ms after resume`, which measures the actual return.
- Clean exit returns the VT to `VT_AUTO` and `KD_TEXT`.
- A crash puts the VT back in `KD_TEXT` from the crash signal handler (`helix::restore_text_console_after_crash()`), so fbcon shows its console. The next Ctrl+Alt+Fn still works: the kernel resets a `VT_PROCESS` VT whose owner died.

## The kernel console (fbcon)

The console Ctrl+Alt+Fn switches to is drawn by fbcon, so a DRM board keeps it bound:

- `config/helixscreen.service` unbinds `vtcon*` on a board with no `/dev/dri/card*`, and on any board whose `HELIX_DISPLAY_BACKEND` is `fbdev` (from `helixscreen.env` or the unit's `Environment=`, read through `helix-launcher.sh --print-env`).
- `scripts/helix-launcher.sh` (`release_fbcon_for_backend`) unbinds it only for a non-DRM backend, including the crash step-down from `drm` to `fbdev`; it needs root, so as the service user it does nothing.
- With fbcon bound, the DRM backend sets `KD_GRAPHICS` on its VT before the first frame, which keeps kernel messages off the UI.
- The unit cannot foresee an fbdev UI the launcher or app picks at run time on a board with a DRM card: the EGL probe answering that libdrm does not load, the app passing over a `simpledrm` card or one with no connected display (a Pi without `vc4-kms-v3d`, an SPI panel on `/dev/fb1`), or the crash step-down from `drm`. Those run with fbcon bound, since the launcher's own unbind needs root. The fbdev backend's `KD_GRAPHICS` keeps most kernel text off, and its periodic full repaint clears the rest. Set `HELIX_DISPLAY_BACKEND=fbdev` in `helixscreen.env` on such a board to have the unit unbind fbcon.

## Device check

Needs a Pi and a USB keyboard. Run it once on the `egl` backend (the default on a Pi with a working GPU) and once with `HELIX_DISPLAY_BACKEND=drm`.

0. `journalctl -u helixscreen -b | grep 'group-writable'` names `/dev/tty0` and the app's VT; `ls -l /dev/tty0 /dev/tty1` shows `crw--w----` (other gets nothing).

1. Start with `-vv`: the log shows `[VtSwitch] Ctrl+Alt+Fn hands the screen to the console and back`.
2. No kernel text over the UI at boot.
3. Ctrl+Alt+F2 shows the text console, not black; the log shows `Screen handed to another VT`. Log in and type.
4. Tap the touchscreen a few times where a button would be.
5. Ctrl+Alt+F1 (or the app's VT) brings the UI back fully painted, at the right rotation and render scale, and none of the taps acted.
6. Wait past the dim timeout on the console: the backlight stays on.
7. Switch away and back quickly several times: no hang, and the UI responds.
8. Stop the service while on tty2, then switch back to tty1: the switch completes and shows the console.
9. Run a print to the end: no kernel text over the UI during or after it.
10. Over SSH with no VT, and on an fbdev board: one `stays off` log line and nothing else changes.
