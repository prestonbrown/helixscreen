# 13 - Peripherals & remote control

This chapter is the catch-all for everything that talks to the world outside the Moonraker WebSocket: a
runtime-loaded Bluetooth plugin, thermal label printers, the webcam pipeline, barcode scanners, USB drives, mDNS
printer discovery, the built-in screen server behind Screen Sharing and Web Setup, and the helixctl remote-control server that drives the UI from a shell. The shared shape is *plugin
or peripheral owns a background thread, app-side code only ever touches a small facade, and every result crosses
back to LVGL through `helix::ui::queue_update()`*. Each subsystem is also gated by something different: a dlopen, a
`HELIX_HAS_CAMERA` define, an `ENABLE_REMOTE_CONTROL` build flag. So "why isn't this working" often starts with
"is it even compiled in". Bluetooth, label printing, USB and helixctl have deep-dive docs; the camera, scanners
and mDNS live only in code, so this chapter is their map.

```mermaid
flowchart LR
    subgraph ext["Outside the process"]
        BLUEZ["BlueZ daemon (D-Bus)"]
        PRN["Label printers<br/>USB · TCP 9100 · RFCOMM · BLE"]
        CAM["Webcam<br/>MJPEG stream / snapshot URL"]
        MRK["Moonraker instances (mDNS)"]
        CLI["helix-screen ctl / repl"]
    end

    subgraph bt["libhelix-bluetooth.so (dlopen)"]
        LOAD["BluetoothLoader ::instance()"]
        BUS["BusThread - sole owner of sd_bus*"]
    end

    subgraph bg["Background threads"]
        LP["print_spool_label() dispatch"]
        CS["CameraStream decode thread"]
        SNAP["SnapshotQrScanner poll"]
        USB["UsbScannerMonitor evdev"]
        UDRV["UsbBackendLinux mount monitor"]
        MDNS["MdnsDiscovery (3s re-query)"]
        SRV["RemoteControlServer accept loop"]
    end

    subgraph main["Main thread"]
        W["Settings panels · Spoolman · AMS edit<br/>QrScannerOverlay · CameraWidget"]
        DISP["RPC handlers<br/>queue_update + promise"]
        UQ["queue_update()"]
    end

    W --> LP --> LOAD --> BUS --> BLUEZ --> PRN
    W --> CS --> CAM
    W --> SNAP --> CAM
    W --> USB
    W --> UDRV
    W --> MDNS --> MRK
    SRV <--> CLI
    SRV --> DISP --> UQ --> W
    LP -.-> UQ
    CS -.-> UQ
    SNAP -.-> UQ
    USB -.-> UQ
    UDRV -.-> UQ
    MDNS -.-> UQ
```

## Key files

| File | Role |
|------|------|
| [`src/bluetooth/bt_bus_thread.h`](../../../src/bluetooth/bt_bus_thread.h) | `BusThread` - the single-threaded owner of the BlueZ `sd_bus*` connection |
| [`src/bluetooth/bt_plugin.cpp`](../../../src/bluetooth/bt_plugin.cpp) | Plugin core: C-ABI init/deinit, pairing-agent registration, teardown ordering |
| [`src/bluetooth/bt_discovery.cpp`](../../../src/bluetooth/bt_discovery.cpp) / [`bt_pairing.cpp`](../../../src/bluetooth/bt_pairing.cpp) / [`bt_agent.cpp`](../../../src/bluetooth/bt_agent.cpp) | BlueZ device discovery, pairing/trust, and the agent that makes bonds stick |
| [`src/bluetooth/bt_ble.cpp`](../../../src/bluetooth/bt_ble.cpp) / [`bt_rfcomm.cpp`](../../../src/bluetooth/bt_rfcomm.cpp) / [`bt_sdp.cpp`](../../../src/bluetooth/bt_sdp.cpp) | The two BT data paths (GATT, RFCOMM socket) and SDP channel lookup |
| [`include/bluetooth_loader.h`](../../../include/bluetooth_loader.h) | `BluetoothLoader` - dlopen wrapper exposing the resolved C function-pointer table |
| [`include/ui_bt_device_list.h`](../../../include/ui_bt_device_list.h) | `DeviceList` and the pair and forget flows behind both Bluetooth settings screens |
| [`include/bt_discovery_run.h`](../../../include/bt_discovery_run.h) | `SharedContext` and `DiscoveryRun`: the context a settings screen owns and the scan worker it reports through |
| [`src/label_printer/label_printer_utils.cpp`](../../../src/label_printer/label_printer_utils.cpp) | `print_spool_label()` - transport routing and printer dispatch, the one entry point |
| [`include/label_printer.h`](../../../include/label_printer.h) | `ILabelPrinter` - the interface every backend implements (`LabelSize`, `PrintCallback`) |
| [`src/label_printer/label_renderer.cpp`](../../../src/label_printer/label_renderer.cpp) | `LabelRenderer::render()` - spool data to a 1bpp `LabelBitmap` shared by all backends |
| [`include/label_printer_settings.h`](../../../include/label_printer_settings.h) | `LabelPrinterSettingsManager` - persisted printers, sizes, media choices |
| [`src/label_printer/ipp_protocol.cpp`](../../../src/label_printer/ipp_protocol.cpp) / [`sheet_label_layout.cpp`](../../../src/label_printer/sheet_label_layout.cpp) | IPP 2.0 encoding + PWG Raster and the 10 Avery sheet templates (A4/Letter) |
| [`include/bt_discovery_utils.h`](../../../include/bt_discovery_utils.h) | Brand-detection table (name prefix → protocol family) + BLE UUID matching |
| [`include/camera_stream.h`](../../../include/camera_stream.h) / [`src/camera/camera_stream.cpp`](../../../src/camera/camera_stream.cpp) | `CameraStream` - MJPEG decode thread, turbojpeg dlopen, snapshot fallback |
| [`include/camera_view.h`](../../../include/camera_view.h) / [`src/ui/home/camera_view.cpp`](../../../src/ui/home/camera_view.cpp) | `CameraView` - one displayed feed: owns the stream, marshals frames to the UI thread, safe stop |
| [`include/usb_scanner_monitor.h`](../../../include/usb_scanner_monitor.h) / [`src/camera/usb_scanner_monitor.cpp`](../../../src/camera/usb_scanner_monitor.cpp) | `UsbScannerMonitor` - evdev reader for HID keyboard-wedge scanners |
| [`include/snapshot_qr_scanner.h`](../../../include/snapshot_qr_scanner.h) / [`src/camera/snapshot_qr_scanner.cpp`](../../../src/camera/snapshot_qr_scanner.cpp) | `SnapshotQrScanner` - snapshot-polling viewfinder + QUIRC QR decode |
| [`src/ui/settings/ui_settings_label_printer.cpp`](../../../src/ui/settings/ui_settings_label_printer.cpp) | Integration site: BT discovery/pairing UI, printer selection, test prints |
| [`src/ui/components/ui_overlay_qr_scanner.cpp`](../../../src/ui/components/ui_overlay_qr_scanner.cpp) | The scan overlay: races all three scanner paths, converges on `on_spool_id_detected()` |
| [`include/usb_manager.h`](../../../include/usb_manager.h) / [`src/platform/usb/usb_backend_linux.cpp`](../../../src/platform/usb/usb_backend_linux.cpp) | `UsbManager` and its Linux backend: removable-drive detection from the mount table |
| [`include/mdns_discovery.h`](../../../include/mdns_discovery.h) / [`src/network/mdns_discovery.cpp`](../../../src/network/mdns_discovery.cpp) | `MdnsDiscovery` - LAN discovery of Moonraker servers (PIMPL + own thread) |
| [`include/lan_sweep.h`](../../../include/lan_sweep.h) / [`src/klipper/lan_sweep.cpp`](../../../src/klipper/lan_sweep.cpp) | `LanSweepDiscovery` (asks every address of our /24 for `/server/info`) and `MoonrakerDiscovery` (it plus mDNS, merged); the platform pieces are [`src/network/lan_sweep_posix.cpp`](../../../src/network/lan_sweep_posix.cpp) and the firmware's `components/helixapp/lan_sweep_esp.cpp` |
| [`include/printer_discovery_list.h`](../../../include/printer_discovery_list.h) / [`src/klipper/printer_discovery_list.cpp`](../../../src/klipper/printer_discovery_list.cpp) | The discovery source the wizard and host modal ask, the mDNS/sweep merge, and the dropdown rows |
| [`include/remote_control_server.h`](../../../include/remote_control_server.h) / [`src/remote/remote_control_server.cpp`](../../../src/remote/remote_control_server.cpp) | JSON-RPC 2.0 server over Unix socket (or HTTP), auto-started in `--test` |
| [`src/remote/unix_socket_transport.cpp`](../../../src/remote/unix_socket_transport.cpp) / [`http_transport.cpp`](../../../src/remote/http_transport.cpp) | The two `IRemoteTransport`s the server listens through |
| [`src/remote/widget_resolution.cpp`](../../../src/remote/widget_resolution.cpp) | Widget-by-name lookup and value-control classification (`is_value_control`) |
| [`src/application/remote_pointer.cpp`](../../../src/application/remote_pointer.cpp) | `RemotePointer` - synthetic LVGL input device for gesture RPCs and the screen server's remote touch; built into every build |
| [`src/remote/mock_scenarios.cpp`](../../../src/remote/mock_scenarios.cpp) | Named subject presets behind `ctl scenario` (sample-data screens) |
| [`src/remote/remote_client.cpp`](../../../src/remote/remote_client.cpp) | The `ctl`/`repl` client, folded into the same binary |

Boundary of the chapter: the *threading contract* these subsystems ride (`BusThread`, `HttpExecutor` lanes,
`helix::ui::queue_update`) is chapter 03's; the Moonraker webcam config and HTTP endpoint story is chapter 04's; how
`CameraWidget` recycles a live stream across home-panel rebuilds is chapter 09's. What stays here is each
peripheral's own machinery.

## How it works

The roster, verified against the tree - one facade per subsystem, and note how differently each is gated:

| Subsystem | App-side facade | Owns a thread? | Compiled / loaded when | Deep dive |
|-----------|-----------------|----------------|------------------------|-----------|
| Bluetooth | `BluetoothLoader` (`::instance()`) | BusThread, inside the plugin | `libhelix-bluetooth.so` built only if libsystemd + libbluetooth exist; not loaded under `--test` unless `HELIX_BLUETOOTH=1` | [`../BLUETOOTH_SYSTEM.md`](../BLUETOOTH_SYSTEM.md) |
| Label printers | `print_spool_label()` free function | per-print operation | always | [`../LABEL_PRINTER_SYSTEM.md`](../LABEL_PRINTER_SYSTEM.md) |
| Camera stream | `CameraStream` (widget-owned) | decode thread | `HELIX_HAS_CAMERA` builds only (set per platform in `lv_conf.h`; off on AD5M, the `cc1` target, the MIPS targets, K2 and U1; the `yocto` target keeps it on) | none |
| USB/HID scanners | `UsbScannerMonitor` (overlay-owned) | monitor thread | always | none |
| Camera QR scanning | `SnapshotQrScanner` (overlay-owned) | poll thread | always | none |
| USB drives | `UsbManager` (owned by `SubjectInitializer`) | mount-table monitor thread | always; `--test` swaps in a mock drive | [`../USB_MANAGEMENT.md`](../USB_MANAGEMENT.md) |
| mDNS discovery | `MdnsDiscovery` (PIMPL, `IMdnsDiscovery`) | query thread | always | none |
| LAN sweep | `LanSweepDiscovery` (`IMdnsDiscovery`, screen-owned) | per sweep: an `HttpExecutor` of 12 workers, or 3 PSRAM-stack pthreads on the ESP32 | outside `--test` | none |
| Screen server | `RemoteScreenService` | HTTP server thread | only where the firmware ships no screen server of its own | [`../REMOTE_SCREEN.md`](../REMOTE_SCREEN.md) |
| Remote control | `RemoteControlServer` (`Application` member) | accept thread | `ENABLE_REMOTE_CONTROL=yes` builds; server runs in `--test`/`--remote` | [`../HELIXCTL.md`](../HELIXCTL.md) |

### Bluetooth: a runtime-loaded plugin on one bus thread

Bluetooth support is a separate shared library, `libhelix-bluetooth.so`, built from `src/bluetooth/*.cpp` by
[`mk/bluetooth.mk`](../../../mk/bluetooth.mk) (the main build filters those files out, `Makefile#"filter-out $(wildcard $(SRC_DIR)/bluetooth/*.cpp)"`) and linked against libsystemd
(sd-bus) and libbluetooth (RFCOMM). It is silently skipped when either library is missing, and `BluetoothLoader`
([`include/bluetooth_loader.h#BluetoothLoader`](../../../include/bluetooth_loader.h)) makes absence a non-event: `is_available()` returns false and every operation
is a no-op, so a BT-less device loads no library and starts no threads. A `--test` run skips the plugin too
unless `HELIX_BLUETOOTH=1`, so a dev run never registers a BlueZ agent on the developer's machine
(`src/label_printer/bluetooth_loader.cpp#bluetooth_enabled`). The loader resolves a C-ABI
function-pointer table (discover, pair, trust, RFCOMM connect, BLE GATT read/write, SDP, LZO compress) and offers
a shared context via `get_or_create_context()`, used by the print paths. The label-printer and barcode-scanner
settings screens each own a `SharedContext` (`include/bt_discovery_run.h#SharedContext`) that their scan workers
keep alive, and the Phomemo BLE and Niimbot transports call `init()` for a context of their own; each context has
its own bus thread and BlueZ agent ([`../BLUETOOTH_SYSTEM.md`](../BLUETOOTH_SYSTEM.md) has the ownership table). Before any of that, `helix_bt_get_info()` reports an `api_version` ([`src/bluetooth/bt_plugin.cpp`](../../../src/bluetooth/bt_plugin.cpp)) the loader
checks, so a plugin built against a different function-table generation refuses politely instead of crashing on
a stale pointer.

Inside the plugin, `BusThread` ([`src/bluetooth/bt_bus_thread.h#"class BusThread {"`](../../../src/bluetooth/bt_bus_thread.h)) is the pattern chapter 03 describes: sd-bus
is not thread-safe, so one worker thread exclusively owns the `sd_bus*` connection and every call goes through
`submit()`/`run_sync()`, woken by a pipe when work is queued. `helix_bt_init()` (`src/bluetooth/bt_plugin.cpp#"helix_bt_init("`) sets a
5-second D-Bus method timeout, since sd-bus's 25s default would freeze the UI on a synchronous `is_paired` check, and registers a
pairing agent, without which "Just Works" pairing completes at the protocol level but never bonds.

Teardown is ordered, and the order is load-bearing (`src/bluetooth/bt_plugin.cpp#"void helix_bt_deinit("`): the pairing
agent is unregistered, slot unrefs are routed through the bus thread *before* `stop()` joins it, then acquired BLE
fds and tracked RFCOMM fds are closed, and only then does the bus itself flush and close.

What BT serves, concretely: all Bluetooth label-printer transports (below), plus discovery/pairing/trust for
both printers and HID barcode scanners - [`bt_scanner_discovery_utils.h`](../../../include/bt_scanner_discovery_utils.h) classifies discovered UUIDs as classic
HID (`0x1124`) or HID-over-GATT (`0x1812`) the same way [`bt_discovery_utils.h`](../../../include/bt_discovery_utils.h) classifies printer brands. The
plugin's own files split cleanly by concern: [`bt_discovery.cpp`](../../../src/bluetooth/bt_discovery.cpp) and [`bt_pairing.cpp`](../../../src/bluetooth/bt_pairing.cpp)/[`bt_agent.cpp`](../../../src/bluetooth/bt_agent.cpp) speak D-Bus
to BlueZ, [`bt_ble.cpp`](../../../src/bluetooth/bt_ble.cpp) and [`bt_rfcomm.cpp`](../../../src/bluetooth/bt_rfcomm.cpp) are the two data paths, [`bt_sdp.cpp`](../../../src/bluetooth/bt_sdp.cpp) resolves RFCOMM channels, and
[`bt_lzo.cpp`](../../../src/bluetooth/bt_lzo.cpp) wraps miniLZO (public domain, compiled into the plugin only) for the MakeID protocol. The
plugin is a standalone `.so` and logs with `fprintf(stderr)`, never spdlog, so its lines reach stderr but not the
app's log sinks.

### Label printing: one interface, six protocol families, three transports

Every spool label goes through one function: `print_spool_label(spool, callback)`
([`src/label_printer/label_printer_utils.cpp#print_spool_label`](../../../src/label_printer/label_printer_utils.cpp)), called from the Spoolman panel, the Spoolman edit modal, and the AMS
edit overlay. It renders once - `LabelRenderer::render()` produces a 1bpp `LabelBitmap`
([`include/label_renderer.h#render`](../../../include/label_renderer.h)) - then dispatches on the configured printer's protocol family:

| Family | Wire protocol | Transport | Native DPI |
|--------|---------------|-----------|------------|
| Brother QL | ESC/P raster | TCP 9100 or RFCOMM | 300 |
| Brother PT | PT command stream | RFCOMM | 180 |
| Phomemo | ESC/POS raster | USB (kernel `usblp` node; libusb only detects), RFCOMM, or BLE GATT | 203 |
| Niimbot | Custom BLE packets (`0x55 0x55 …`) | BLE GATT only | 203 |
| MakeID/Wewin | `0x66` frames, LZO1X-compressed | RFCOMM | 203 |
| IPP | IPP 2.0 + PWG Raster | HTTP POST (inkjet/laser sheet labels) | printer's |

Each backend implements `ILabelPrinter` ([`include/label_printer.h#ILabelPrinter`](../../../include/label_printer.h)); protocol encoding is kept in pure
functions (`*_protocol.cpp`) separate from transport. Classic-BT printers share one send helper -
`rfcomm_send()` owns the whole lifecycle (init context, connect, chunked write, 5s drain, disconnect) behind a
single mutex that serializes all RFCOMM prints ([`src/label_printer/bt_print_utils.cpp#rfcomm_send`](../../../src/label_printer/bt_print_utils.cpp)). Which printers exist, which
is default, and the selected label size live in `LabelPrinterSettingsManager`
([`include/label_printer_settings.h`](../../../include/label_printer_settings.h)); the dispatch also reads detected media length at print time and falls back
to the user-selected size when the printer reports none (`src/label_printer/label_printer_utils.cpp#print_spool_label`). Device-name
prefixes map to protocol families through the `kKnownBrands` table ([`include/bt_discovery_utils.h`](../../../include/bt_discovery_utils.h)), which is
also how discovery decides whether a new printer needs BLE or RFCOMM. The two facts most likely to bite: RFCOMM
channel resolution caches SDP results per MAC (`resolve_label_printer_channel`, [`include/bt_print_utils.h#resolve_label_printer_channel`](../../../include/bt_print_utils.h)),
and BLE connections are deliberately *persistent* - Niimbot printers print blank if reconnected without
repeating the full init sequence (1s settle + `Connect` handshake), which is why the connection outlives each
print. The IPP family is the odd one out: it targets ordinary network inkjet/laser printers, converting the same
bitmap to PWG Raster and tiling it onto Avery-style sheet templates ([`src/label_printer/sheet_label_layout.cpp`](../../../src/label_printer/sheet_label_layout.cpp), 10
A4/Letter layouts).

### Camera and scanners: image in, image out

**`CameraStream`** ([`include/camera_stream.h#CameraStream`](../../../include/camera_stream.h), compiled only with `HELIX_HAS_CAMERA`) is the MJPEG pipeline
behind the home-panel camera widget. One background thread connects to the webcam's stream URL, chosen on the
main thread by `resolve_from_printer()` (`include/camera_stream.h#CameraStream/resolve_from_printer`): it runs
`webcam::select_webcam()` ([`include/webcam_selection.h`](../../../include/webcam_selection.h)) over the printer's
webcam list, honouring a view's named camera when it is usable and auto-picking otherwise, and resolves relative
URLs through `IMoonrakerAPI`. The thread then parses multipart boundaries and decodes JPEG frames through
libturbojpeg, dlopen'd at runtime ([`src/camera/camera_stream.cpp#"for (const char* soname : {\"libturbojpeg.so.0\", \"libturbojpeg.so\"}) {"`](../../../src/camera/camera_stream.cpp), so Android ships only `libturbojpeg.so` in
the APK) with stb_image as fallback. Three load-bearing details:

- **Decode-time downscaling** (`set_target_size()`): turbojpeg decodes at the smallest scaling factor that still covers the widget, so a 1920x1080 camera feeding an 800x480 tile never decodes full resolution.
- **Buffer discipline**: draw buffers use system malloc, not `lv_draw_buf_create` (lv_malloc is not thread-safe, [`include/camera_stream.h#CameraStream`](../../../include/camera_stream.h)), frames double-buffer through front/back swap, and retired front buffers are kept until the widget stops referencing them via `lv_image_set_src`.
- **The detach contract**: if `stop()`'s timed join fails (network read wedged), the thread is detached and `was_detached()` returns true - the caller must then intentionally leak the object (`unique_ptr::release()`) because the thread still holds `this` (#624).

Views do not drive a `CameraStream` directly. `CameraView` ([`include/camera_view.h#CameraView`](../../../include/camera_view.h)) is one view of a camera:
`start()` resolves the feed and hands every frame to the owner on the UI thread; `stop()` clears the owner's images
and waits for the render thread before leaving. Most streamers serve one client, so every view of one camera shares
one stream, refcounted by its views: a view of a camera another view streams joins that stream, and the last view to
leave stops it and joins its thread on `HttpExecutor::fast()` (a wedged join would freeze the UI), honouring the
detach contract there. A `start()` over a worker that gave up leaves that stream and starts a fresh one.

`CameraFanOut` ([`include/camera_fan_out.h#CameraFanOut`](../../../include/camera_fan_out.h)) hands each decoded frame to every view
of the stream:

- The stream decodes untransformed, at the largest size any unpaused view asks for (a quarter-turned view's box turned back).
- A sole active untransformed view gets the stream's own buffer, no copy. Otherwise each view draws from a double buffer of its own: the frame copied, or turned its way. A view that pauses freezes on a copy of its last frame, so it holds no stream buffer.
- A buffer stops being used on a resize or a switch between those modes. It travels with the next frame of the view that may show it and is freed once the owner shows that frame and the render thread is done. A stream buffer no view may show is freed at once.
- Each view keeps its own fps cap; the stream decodes at the fastest one, and a slower view skips frames.
- A view's settings are atomics, so retuning never waits on a frame being turned.

The home `CameraWidget` (any number of copies), the Print Status preview card, the fullscreen view and
the multi-printer dashboard tiles all sit on it; each keeps its own target image and fps policy. Rotation and flips
belong to the camera, saved per printer by webcam name
([`include/camera_view_settings.h`](../../../include/camera_view_settings.h)), and every view reads them.

The fullscreen view (`CameraFullscreen`, [`include/camera_fullscreen.h#CameraFullscreen`](../../../include/camera_fullscreen.h))
serves a Camera tile's tap, Settings -> Devices -> Camera and Print Status. It has a `CameraView` of its own, sharing
the stream of the card or tile showing the same camera, so switching cameras there moves no other view. Closing the
overlay, or a screen teardown deleting it, stops that view the same way the others stop. One is open at a time.

The widget also throttles: `set_max_fps(0)` when an overlay covers it, `2` in edit mode, the configured cap
otherwise (`src/ui/panel_widgets/camera_widget.cpp#update_stream_fps`). Flip, rotation, target size, and fps cap are all
atomics, so the widget can retune a running stream without touching the decode thread. After 3 stream failures
(`kMaxStreamFailures`) the streamer falls back to polling the snapshot URL every 2 seconds
(`kSnapshotIntervalMs`) and reconnects the stream opportunistically; libhv callbacks carry `AsyncLifetimeGuard`
tokens so a late HTTP event after destruction bails out before touching members.

**Scanners** come in two hardware shapes, and `QrScannerOverlay` runs both simultaneously - whichever fires
first wins. `UsbScannerMonitor` ([`include/usb_scanner_monitor.h#UsbScannerMonitor`](../../../include/usb_scanner_monitor.h)) reads HID keyboard-wedge scanners from
evdev: USB scanners are read passively (so their caps-lock LED workflow keeps working), BT scanners paired
through the app are grabbed exclusively with `EVIOCGRAB`. Keycodes become ASCII according to a *hardware* keymap
(QWERTY/QWERTZ/AZERTY) that the user must configure - it cannot be inferred from anything the app knows.
`SnapshotQrScanner` ([`include/snapshot_qr_scanner.h#SnapshotQrScanner`](../../../include/snapshot_qr_scanner.h)) is the camera-based path when no stream
is available, either because the webcam has no stream URL or because the build has no `HELIX_HAS_CAMERA`, in which
case the overlay reads the snapshot URL from `capabilities_state()` directly. It polls the webcam snapshot URL (~2.8MB steady state), decodes with stb_image, and runs QUIRC
([`src/camera/qr_decoder.cpp`](../../../src/camera/qr_decoder.cpp)) on a subsampled grayscale buffer; the UI signals `frame_consumed()` after drawing,
which is the backpressure handshake pacing the next fetch.

All three paths converge on one handler: each callback defers to the main thread with a lifetime token and lands
in `on_spool_id_detected()` ([`src/ui/components/ui_overlay_qr_scanner.cpp#start_scanning`](../../../src/ui/components/ui_overlay_qr_scanner.cpp), `src/ui/components/ui_overlay_qr_scanner.cpp#on_camera_frame`, `src/ui/components/ui_overlay_qr_scanner.cpp#"Snapshot QR scanner started (no stream)"`, `src/ui/components/ui_overlay_qr_scanner.cpp#"tok_usb.defer("`) - the same
bg-callback-to-defer pattern chapter 03 prescribes.

### mDNS discovery and the remote-control server

**`MdnsDiscovery`** ([`include/mdns_discovery.h#"class MdnsDiscovery : public IMdnsDiscovery {"`](../../../include/mdns_discovery.h)) finds Moonraker servers on the LAN: a PIMPL class with its
own thread, re-querying every 3 seconds, results marshaled back through `helix::ui::queue_update()`. Consumers
hold the `IMdnsDiscovery` interface (`include/mdns_discovery.h#IMdnsDiscovery`), not the concrete. Its consumers are the first-run connection
wizard ([`src/ui/wizard/ui_wizard_connection.cpp`](../../../src/ui/wizard/ui_wizard_connection.cpp)), the label-printer settings screen (network Brother printers), and
the connection-failed prompt, which browses for the printer at a new address through a factory
`MoonrakerManager` installs (`src/application/moonraker_manager.cpp#"set_printer_rediscovery_source("`; not installed for a mock printer or on the ESP32 firmware). A
socket failure on a network-less box is expected and handled gracefully - discovery just returns nothing.

Moonraker answers mDNS only with `[zeroconf]` enabled, which most installs leave off, so the setup wizard's
connection step and the Change Host / Add Printer modal list printers from **`MoonrakerDiscovery`**
(`include/lan_sweep.h#MoonrakerDiscovery`): mDNS and a **LAN sweep** side by side, merged into one dropdown by
`merge_discovered_printers()` (one row per ip:port, mDNS's name kept). Both screens get it from
`make_printer_discovery()`, whose factory `MoonrakerManager` installs beside the rediscovery one (`set_printer_discovery_source`);
unset (tests, `--test`, the firmware) the dropdown stays hidden. The sweep (`LanSweepDiscovery`) takes this
machine's routed IPv4 address and netmask (`active_local_ipv4()`), asks every address of that /24, its own included (a
private network only, a wider mask narrowed to the /24; `lan_sweep_hosts()`) on the ports
`moonraker_ports_to_try()` gives an untouched default, 7125 then 80, and stops at the first that answers. Its
check is `probe_moonraker_http()`: one plain HTTP/1.0 `GET /server/info` on a non-blocking socket, 400ms to
connect and 1.5s in all, counted only when `is_moonraker_server_info_response()` sees Moonraker's `result`
fields (or Moonraker's own 401/403 error object), so a router's page on port 80 is not a printer. The same
check is **Test Connection** on both screens: `MoonrakerConnectionTest` (`include/lan_sweep.h`) asks it on one
worker over `moonraker_ports_to_try()`'s ports (an untouched 7125 default, then 80) and reports the port that
answered and Klipper's state. It never touches the app's live client, so the screen behind the Change Host
modal keeps its printer; only Save moves the client. The wizard step then connects the client to the one address
that answered, because its later steps need that printer's hardware discovery. Only the platform pieces differ, declared at the foot of `lan_sweep.h`: where our address comes from
(`getifaddrs` or `esp_netif`), the limits (`lan_sweep_default_limits()`) and how workers start
(`start_lan_sweep_workers()`). On Linux and macOS 12 probes run at once on a sweep-owned `HttpExecutor`. On the
ESP32 firmware, where that pool never starts, three detached pthreads with 12KB PSRAM stacks run them, with a
300ms connect, 1.2s per probe and a 50ms rest after each, so a /24 takes a minute or two and the radio stays
with the UI. Results reach the screen through `tok.defer`; closing the screen invalidates the token, cancels
what has not started and lets a running probe finish on its own. HTTP
*workers* are not here: all HTTP-shaped work leaves through the `HttpExecutor::fast()`/`slow()` pools that
chapters 03 and 04 own.

**`RemoteControlServer`** ([`include/remote_control_server.h#RemoteControlServer`](../../../include/remote_control_server.h)) is a JSON-RPC 2.0 server that drives the live
UI: `navigate`, `click`, `ls`/`describe_screen`, `text`, `geom`, `set_value`, `scroll`, `long_press`,
`screenshot`, `demo`, `scenario`, and more, registered in `register_builtin_handlers()`
([`src/remote/remote_control_server.cpp#register_builtin_handlers`](../../../src/remote/remote_control_server.cpp)). It auto-starts at boot phase 14c under `--test` (opt-in with `--remote`
elsewhere, which a device's launcher passes when `helixscreen.env` sets `HELIX_REMOTE_CONTROL=1`;
`src/application/application.cpp#"Phase 14c"`), is compiled in only when `ENABLE_REMOTE_CONTROL=yes`, the default for every
developer build, native and cross, and off only for production packaging builds (`Makefile#"ENABLE_REMOTE_CONTROL ?= no"`). A failed start logs an error and the app runs on. The default
transport is a Unix socket; `RemoteConfig::Transport::Http` switches to a TCP listener bound to loopback by default
(port 7130), and an off-box bind is refused unless `HELIX_REMOTE_HTTP_TOKEN` holds a token of at least 16 bytes. The accept loop runs on its own thread; every UI-affecting handler posts a lambda
through `helix::ui::queue_update()` and blocks on a `std::promise` until the main thread executes it
([`src/remote/remote_control_server.cpp#promise`](../../../src/remote/remote_control_server.cpp)). Name-based targeting resolves through [`widget_resolution.cpp`](../../../src/remote/widget_resolution.cpp), which also
decides which widget classes accept `set_value` (`is_value_control`); synthetic gestures come from
`RemotePointer` ([`src/application/remote_pointer.cpp`](../../../src/application/remote_pointer.cpp)), an LVGL input device whose read callback publishes atomics
set by RPC; and [`mock_scenarios.cpp`](../../../src/remote/mock_scenarios.cpp) holds the named subject presets behind `ctl scenario`. The client is the
same binary: `helix-screen ctl` / `repl` subcommands dispatch before any app init ([`src/main.cpp#main`](../../../src/main.cpp)) into
[`remote_client.cpp`](../../../src/remote/remote_client.cpp).

Socket discipline: the first instance owns `$XDG_RUNTIME_DIR/helixscreen-control.sock` (falling back to `/tmp`),
later instances take a pid-suffixed path rather than stealing it, and sockets left by crashed instances are
swept before the decision ([`src/remote/remote_control_server.cpp#resolve_socket_path`](../../../src/remote/remote_control_server.cpp)). The client mirrors this: it checks
*liveness*, not existence, refuses to guess between live instances, and exits listing them
([`src/remote/remote_client.cpp#resolve_socket_path`](../../../src/remote/remote_client.cpp)) - but it still targets the well-known path by default, so **always pin both sides**
(`--remote-socket` + `ctl -s`) when running parallel instances.

### Screen Sharing and Web Setup

`RemoteScreenService` ([`include/remote_screen_service.h`](../../../include/remote_screen_service.h)) owns the built-in
screen server. It serves the screen to a browser (also as a Mainsail/Fluidd webcam) and takes taps back through
`RemotePointer`. Turning on Screen Sharing also serves Web Setup, the browser page for the home layout, settings and
files. [`../REMOTE_SCREEN.md`](../REMOTE_SCREEN.md) covers capture, routes and the security model;
[`../WEB_SETUP.md`](../WEB_SETUP.md) covers every Web Setup area and the rules each keeps.

## Patterns & gotchas

- **All sd-bus calls happen on the BusThread** - app code reaches Bluetooth only through `BluetoothLoader`'s function table, and never waits on a `submit()` future from inside a work item (self-deadlock; same rule as `HttpExecutor::run_sync` on a single-worker lane).
- **BT absence is a designed no-op, not an error.** Gate on `is_available()`; don't add fallbacks that pretend a printer is reachable. The one built-in degradation is intentional: MakeID falls back to uncompressed frames when the plugin (and thus LZO) is unavailable.
- **Persistent BLE connections are a correctness requirement, not an optimization** - Niimbot reconnect-without-reinit produces blank labels (D110); MakeID keeps static globals + mutex with a handshake heartbeat. Don't "clean these up".
- **Camera frame callbacks fire on the stream thread.** Touching any LVGL object there violates chapter 03; route through `helix::ui::queue_update()`. And never destroy a `CameraStream` whose `was_detached()` is true - the leak is the fix (#624).
- **`retired_bufs_` exist because LVGL may still hold a pointer** to an old front buffer via `lv_image_set_src`; freeing eagerly is a use-after-free on the next draw.
- **Scanner keymap is user configuration.** The layout lives in the scanner's firmware; inferring it from app language mis-maps keys (AZERTY 'a' arrives as `KEY_Q`). `set_active_layout()` is UI-thread-only by contract ([`include/usb_scanner_monitor.h#UsbScannerMonitor`](../../../include/usb_scanner_monitor.h)), and only one scanner runs at a time - the `s_live_instance_` static assumes it.
- **Label-print errors surface as callback text, not exceptions.** `print_spool_label()` reports through its `PrintCallback` with already-translated strings (e.g. the "No Bluetooth printer selected" message, [`src/label_printer/label_printer_utils.cpp#friendly_label_printer_error`](../../../src/label_printer/label_printer_utils.cpp)) - the UI layers just show it; don't add a parallel error channel.
- **[`remote_control_server.cpp`](../../../src/remote/remote_control_server.cpp) is imperative by charter** - it is on the declarative-UI exception list precisely because its job is reaching into an arbitrary live widget tree on command. Don't copy its patterns into feature code.
- **BT callbacks arrive on background threads - the settings screens show the pattern.** Discovery results and pairing state are marshaled with `helix::ui::queue_update()` plus a lifetime token at every consumer site ([`src/ui/settings/ui_settings_label_printer.cpp#init_bt_printer_dropdown`](../../../src/ui/settings/ui_settings_label_printer.cpp), `src/ui/settings/ui_settings_label_printer.cpp#start_bt_discovery`); a new BT-adjacent UI that skips the token is an L081-shaped bug.
- **mDNS must tolerate a dead network silently** - the wizard runs on boxes with no network stack configured yet; a hard failure there reads as "the wizard is broken".
- **The remote-control server can be compiled out entirely** - code that assumes it exists (e.g. screenshot tooling) must check `HELIX_ENABLE_REMOTE_CONTROL` or degrade gracefully, the same way `--test`-only features do. That happens on the production packaging path, which sets `HELIX_PACKAGING=1`; a device dev image gets the server without asking (`Makefile#"ENABLE_REMOTE_CONTROL ?= yes"`).

## Going deeper

- [`../BLUETOOTH_SYSTEM.md`](../BLUETOOTH_SYSTEM.md) - the Bluetooth plugin in full: C ABI and versioning, which consumer owns which context, the thread each call runs on, discovery filtering, the pairing and bonding sequence, RFCOMM/BLE data paths, failure modes, and how to extend the ABI.
- [`../LABEL_PRINTER_SYSTEM.md`](../LABEL_PRINTER_SYSTEM.md) - per-protocol packet formats and print sequences in full, label-size tables, brand-detection helpers, and the checklist for adding a new printer family.
- [`../HELIXCTL.md`](../HELIXCTL.md) - the complete helixctl command reference: transports, `--json` output, headless/CI recipes, synthetic pointer gestures, and the isolated-second-instance workflow.
- [`03-threading-lifetime.md`](03-threading-lifetime.md) - owns the `BusThread`/`HttpExecutor` submit/run_sync contract and the detached-thread rules this chapter's peripherals follow.
- [`04-moonraker.md`](04-moonraker.md) - where webcam URLs come from, and the `HttpExecutor` lane discipline every fetch here rides.
- [`09-home-widgets.md`](09-home-widgets.md) - how `CameraWidget` recycles a live stream across home-panel rebuilds instead of restarting it.
- [`11-startup-shutdown.md`](11-startup-shutdown.md) - where phase 14c sits in the boot ladder and how the server stops during shutdown.
- [`../MOONRAKER_ARCHITECTURE.md`](../MOONRAKER_ARCHITECTURE.md) - § "HTTP Work Execution": the full HttpExecutor lane rationale.

## Guided code tour

Read in this order; about 30 minutes total.

1. [`src/bluetooth/bt_bus_thread.h#helix::bluetooth`](../../../src/bluetooth/bt_bus_thread.h) - `BusWork` and the single-thread sd-bus ownership contract, including the null-bus idle-worker defense.
2. [`src/bluetooth/bt_plugin.cpp`](../../../src/bluetooth/bt_plugin.cpp) - `helix_bt_init()`: the 5s method timeout, BusThread start, and why the pairing agent must exist before any `Pair()`.
3. [`include/bluetooth_loader.h#BluetoothLoader`](../../../include/bluetooth_loader.h) - the C function-pointer table and `get_or_create_context()`; the whole app-side surface of Bluetooth.
4. [`src/label_printer/label_printer_utils.cpp#print_spool_label`](../../../src/label_printer/label_printer_utils.cpp) - `print_spool_label()`: media detection, size fallback, and the transport/protocol dispatch.
5. [`include/label_printer.h#ILabelPrinter`](../../../include/label_printer.h) - `ILabelPrinter`: what every backend must provide.
6. [`include/bt_print_utils.h#helix::bluetooth`](../../../include/bt_print_utils.h) - `rfcomm_send()`'s full lifecycle (connect → chunked write → drain → disconnect) and the shared mutex; then `include/bt_print_utils.h#resolve_label_printer_channel` for SDP channel caching.
7. [`include/camera_stream.h#helix`](../../../include/camera_stream.h) - the class doc: threading contract, snapshot fallback, downscaling, and the `was_detached()` leak rule.
8. [`src/camera/camera_stream.cpp#"for (const char* soname : {\"libturbojpeg.so.0\", \"libturbojpeg.so\"}) {"`](../../../src/camera/camera_stream.cpp) - turbojpeg runtime loading; then `src/camera/camera_stream.cpp#stop` for `stop()`'s timed-join-or-detach path.
9. [`src/ui/panel_widgets/camera_widget.cpp#update_stream_fps`](../../../src/ui/panel_widgets/camera_widget.cpp) - the fps ladder: paused under overlays, 2fps in edit mode, configured cap otherwise.
10. [`include/usb_scanner_monitor.h#ScannerKeymap`](../../../include/usb_scanner_monitor.h) - `ScannerKeymap` rationale and the `ScannerSource` grab-vs-passive split.
11. [`src/ui/components/ui_overlay_qr_scanner.cpp#start_scanning`](../../../src/ui/components/ui_overlay_qr_scanner.cpp) - the overlay racing both scanner paths (`src/ui/components/ui_overlay_qr_scanner.cpp#on_snapshot_frame` for the snapshot viewfinder, `src/ui/components/ui_overlay_qr_scanner.cpp#"usb_monitor_.start("` for the evdev wedge).
12. [`include/mdns_discovery.h#helix`](../../../include/mdns_discovery.h) - the class doc: PIMPL, threading, and callback contract.
13. [`include/remote_control_server.h`](../../../include/remote_control_server.h) - the file doc: thread model, transports, and the `RemoteConfig` options.
14. [`src/remote/remote_control_server.cpp#promise`](../../../src/remote/remote_control_server.cpp) - the promise/`helix::ui::queue_update` dispatch every UI command rides; then `src/remote/remote_control_server.cpp#resolve_socket_path` for socket-path resolution and the pid-suffix rule.
15. [`src/remote/remote_client.cpp#resolve_socket_path`](../../../src/remote/remote_client.cpp) - the client's mirror-image resolution and its refusal to guess among live instances.
16. [`docs/devel/HELIXCTL.md`](../HELIXCTL.md) - skim the command tables; this is the doc you'll actually use daily.
