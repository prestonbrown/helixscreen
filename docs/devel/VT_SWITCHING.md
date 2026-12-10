# VT Switching on the DRM Backend

Ctrl+Alt+Fn on a keyboard plugged into a DRM board hands the screen to a text console, and switching back returns the UI (#955). It is for service work at the printer with no network.

## Where it works

| Backend | Behavior |
|---------|----------|
| DRM dumb buffers (`drm`) | Switches both ways |
| DRM EGL (`egl`) | Off: the VT stays in `VT_AUTO`, and a switch shows black until you switch back |
| fbdev, SDL | Off |
| No VT (SSH session, container) or `VT_SETMODE` refused | Off; one `[VtSwitch] ... stays off` log line |

## How it works

- `DisplayBackendDRM::create_display()` reads the VT on screen with `VT_GETSTATE` once. Console suppression (`KD_GRAPHICS`) and the switch protocol both open that `/dev/ttyN`.
- `DisplayManager::init()` turns on `VT_PROCESS` mode. The splash and the watchdog never do, because only the app's main loop answers the kernel.
- The release and acquire signals (`SIGRTMIN`, `SIGRTMIN+1`) only set a flag and write the main-loop wake pipe. `DisplayManager::service_vt_switch()` acts on them each loop pass, through `helix::VtSwitchController` (`include/vt_switch_controller.h`, tests tagged `[vt_switch]`).
- **Switching away:** invalidation goes off, queued areas are drawn, the page flip in flight lands (`lv_linux_drm_wait_flip()`), and input devices are turned off. Then DRM master is dropped and `VT_RELDISP 1` lets the switch go ahead. The panel is woken for the console and kept from dimming while it is away.
- **Switching back:** DRM master is taken (retried every few loop passes while another client holds it) and `VT_ACKACQ` sent. The next commit sets the mode again (`lv_linux_drm_request_modeset()`). Events queued in the drivers while away are drained without reaching LVGL, and the whole screen repaints.
- Clean exit returns the VT to `VT_AUTO` and `KD_TEXT`.
- A crash leaves the VT in `KD_GRAPHICS`, so its own console stays blank until the watchdog's restart or crash dialog takes the screen. The next Ctrl+Alt+Fn still works: the kernel resets a `VT_PROCESS` VT whose owner died, `KD_TEXT` included.

## The kernel console (fbcon)

The console Ctrl+Alt+Fn switches to is drawn by fbcon, so a DRM board keeps it bound:

- `config/helixscreen.service` unbinds `vtcon*` only on a board with no `/dev/dri/card*`.
- `scripts/helix-launcher.sh` (`release_fbcon_for_backend`) unbinds it only for a non-DRM backend, including the crash step-down from `drm` to `fbdev`; it needs root, so as the service user it does nothing.
- With fbcon bound, the DRM backend sets `KD_GRAPHICS` on its VT before the first frame, which keeps kernel messages off the UI.
- An fbdev UI on a board that has a DRM card (forced `fbdev`, or the crash step-down) runs with fbcon bound under the service unit, and relies on the fbdev backend's own `KD_GRAPHICS` and the periodic full repaint.

## Device check

Needs a Pi on the `drm` backend (`HELIX_DISPLAY_BACKEND=drm`) and a USB keyboard.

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
