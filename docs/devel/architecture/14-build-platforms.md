# 14 - Build & platforms

HelixScreen builds with a pure GNU Makefile (no CMake, no Ninja) split across a top-level `Makefile`
and the `mk/*.mk` modules it includes. One `PLATFORM_TARGET` variable selects everything about a build: the
cross-toolchain, the display backend, per-device asset and feature gates, and the output directory
(`build/bin/helix-screen` natively, `build/<target>/bin/` for cross builds). The same source tree produces a desktop SDL app, a static musl
binary for a MIPS Creality K1, and a DRM+GLES build for a Raspberry Pi; at runtime each binary
auto-detects its display (DRM, then fbdev, then SDL), which is why one Pi build also covers QIDI and
one armhf build covers the Sonic Pad. The one exception to all of this is the ESP32 firmware for the BTT
K-Touch, a separate ESP-IDF build that compiles a curated subset of the same sources. This chapter is the map and
the matrix; [`BUILD_SYSTEM.md`](../BUILD_SYSTEM.md) is the reference manual.

```mermaid
flowchart TB
    subgraph hosts["Where the build runs"]
        DEV["Dev workstation<br/>PLATFORM_TARGET=native (SDL)"]
        DOCKER["Per-target Docker images<br/>pi-docker, armv7-docker, k2-docker, ..."]
        REMOTE["Build host<br/>remote-pi / remote-test / pi-test"]
        THOST["Test host (Docker)<br/>scripts/test-host-run.sh"]
    end

    subgraph mk["Makefile + mk/*.mk"]
        CROSS["mk/cross.mk<br/>PLATFORM_TARGET to toolchain,<br/>flags, backend, feature gates"]
        PATCHES["mk/patches.mk<br/>patches/ onto lib/lvgl, lib/libhv, lib/lua"]
        kRules["mk/rules.mk<br/>all: apply-patches, fonts,<br/>splash, link, strip"]
        TESTS["mk/tests.mk<br/>helix-tests + Catch2 shards"]
    end

    BIN["build/TARGET/bin/helix-screen<br/>DRM / fbdev / SDL auto-detect at runtime"]
    TESTBIN["build/bin/helix-tests"]
    DEPLOY["deploy-pi / deploy-ad5m / deploy-cc1 / ..."]
    DEVICES["Ships on: K1 series, K2, AD5M, AD5X, Creator 5 Pro, CC1,<br/>Snapmaker U1, Pi, QIDI Q2/Max 4, Sonic Pad,<br/>x86 SBCs, Linux desktops; Yocto recipe; Android APK"]
    ESP["firmware/helixscreen-esp32<br/>ESP-IDF build, BTT K-Touch"]

    DEV --> CROSS
    DOCKER --> CROSS
    REMOTE --> CROSS
    CROSS --> kRules
    PATCHES --> kRules
    kRules --> BIN
    CROSS --> TESTS
    TESTS --> TESTBIN
    THOST --> TESTS
    BIN --> DEPLOY --> DEVICES
```

## Key files

| File | Role |
|------|------|
| `Makefile` | Top-level orchestrator: platform plumbing, feature gates (`ENABLE_REMOTE_CONTROL`, dev panels, sound), `JOBS`, the `.PHONY` index, `make help` |
| [`mk/cross.mk`](../../../mk/cross.mk) | The platform matrix: per-`PLATFORM_TARGET` toolchain, flags, display backend, font tiers, feature defines, plus Docker and `deploy-*` targets |
| [`mk/rules.mk`](../../../mk/rules.mk) | The `all` target: two-phase `-j` auto-fix, architecture-change auto-clean, every compile/link rule |
| [`mk/tests.mk`](../../../mk/tests.mk) | `helix-tests` build and the Catch2 sharded parallel runner |
| [`mk/patches.mk`](../../../mk/patches.mk) | Submodule patch stamp, both-directions wiring check, `mk/patch-markers.tsv` presence check, `reset-patches` / `reapply-patches` |
| [`mk/display-lib.mk`](../../../mk/display-lib.mk) | Which display backends compile per OS; builds `libhelix-display.a` shared by splash and app |
| [`patches/README.md`](../../../patches/README.md) | Per-patch purpose table, upstream PR status, patch-regeneration recipes |
| [`scripts/setup-worktree.sh`](../../../scripts/setup-worktree.sh) | Worktree one-shot: creates `.worktrees/<name>`, symlinks the shared `lib/` submodules and privately checks out the patched ones, configures ccache |
| [`scripts/helix-claim`](../../../scripts/helix-claim) | `helix-claim jobs` is the default `-j` for make, the test sweep and the commit hook; the rest of the script is the cross-session claim registry |
| [`scripts/test-host-run.sh`](../../../scripts/test-host-run.sh) | Runs mutation, ASAN/TSan and the unit sweep in a Docker container on the test host named in `~/.config/helixscreen/build-hosts.env` |
| [`scripts/quality-checks.sh`](../../../scripts/quality-checks.sh) / [`scripts/qc/`](../../../scripts/qc/) | The commit and CI gate: one `scripts/qc/<gate>.sh` file per check |
| [`src/platform/display/display_backend.cpp`](../../../src/platform/display/display_backend.cpp) | `DisplayBackend` factory and the runtime DRM→fbdev→SDL auto-detect |
| `firmware/helixscreen-esp32/` | ESP-IDF port for the BTT K-Touch (ESP32-S3); `size_budget.json` holds its image and internal-DRAM ceilings |
| [`scripts/check_esp32_app_srcs.py`](../../../scripts/check_esp32_app_srcs.py) / [`check_esp32_xml_bindings.py`](../../../scripts/check_esp32_xml_bindings.py) / [`check_esp32_size.py`](../../../scripts/check_esp32_size.py) | The three gates that keep a desktop change from breaking the firmware |

Boundary of this chapter: the deep mechanics - Dockerfile architecture, deploy-host setup, ccache
configuration, per-patch regeneration - live in [`BUILD_SYSTEM.md`](../BUILD_SYSTEM.md) and [`patches/README.md`](../../../patches/README.md). What stays
here is which platforms exist, what differs between them, and the workflow rules a contributor
actually trips on.

## How it works

### One Makefile, three build verbs

`make -j` and `make test` build disjoint artifacts. `make -j` (the default `all`
target, [`mk/rules.mk#"all: apply-patches generate-fonts $(TRANS_XML) translation-packs splash watchdog $(TARGET) strip"`](../../../mk/rules.mk)) builds **only** `helix-screen`: patches, generated fonts, translations and their compact packs,
splash, watchdog, the binary, stripping, and the optional Bluetooth plugin. `make test`
([`mk/tests.mk#test`](../../../mk/tests.mk)) builds **only** `helix-tests`; `make unit-sweep` builds it and
runs it as Catch2 shards, three per slot of `helix-claim jobs`, with the `~[.] ~[slow]` filter, and `make full-test-run`
adds the bats shell suite as the completion gate. `make test-run` runs nothing by design: it prints
which of these fits the question you are asking and exits non-zero. The split is a
speed feature and a trap: after a C++ change, rebuild the artifact you are about to use - running a
stale `helix-tests` against new code, or a stale `helix-screen` against new XML, silently verifies
nothing. XML-only changes need no rebuild at all (`ui_xml/` loads at runtime); relaunch the binary.
`make dev` builds the same program at `-O0` (libraries stay `-O2`) for roughly 2x faster compilation
during iteration, and `.DELETE_ON_ERROR` (`Makefile#".DELETE_ON_ERROR"`) deletes a half-written target on failure so
a failed link can never leave a truncated binary that later looks up-to-date.

The `all` target also gates on generated assets - compiled fonts, the translations XML, the splash
binary - so a fresh clone produces a runnable binary from `make -j` alone. The generators have their
own entry points for when you change the sources: `make regen-fonts` after adding icon codepoints
([`mk/fonts.mk#regen-fonts`](../../../mk/fonts.mk)), `make translations` / `make translation-sync` for the YAML string pipeline
([`mk/translations.mk#translations`](../../../mk/translations.mk)). Hand-editing a generated artifact is wasted work; the next build
regenerates it.

Two guards in [`mk/rules.mk`](../../../mk/rules.mk) make bare `make` safe. A two-phase `all` (`mk/rules.mk#"Auto-parallelize"`) runs its
dependency-free first phase alone, then re-invokes itself: as it is when a jobserver is already handing out jobs
(an explicit `-jN`, or the jobpool shim), otherwise with the `-j` from `scripts/helix-claim jobs`, which is also
what a bare unlimited `-j` is rewritten to. So parallelism never crushes the machine. And a `build/.build-target` marker auto-cleans when the architecture or the compiler changes
([`mk/rules.mk#TOOLCHAIN_MARKER`](../../../mk/rules.mk)), so you cannot mix ARM and x86 objects in the one shared native `build/` dir -
cross builds are already isolated (`build/pi/`, `build/armv7/`, ... via `BUILD_SUBDIR`,
[`mk/cross.mk`](../../../mk/cross.mk)). `make help` prints the target menu; `make help-all` adds the test, cross, and
remote groups.

### The platform matrix

Every target below is one `ifeq` block in [`mk/cross.mk`](../../../mk/cross.mk) that sets a toolchain triple, `TARGET_CFLAGS`
(size-tuned `-Os -flto` on the memory-constrained targets, `-O2` on roomier ones), a display backend,
font tiers, and `-DHELIX_HAS_*` / `-DHELIX_PLATFORM_*` gates that code checks at compile time.

| `PLATFORM_TARGET` | Device / arch | Backend | Notes |
|-------------------|---------------|---------|-------|
| `native` (default) | Desktop, macOS/Linux | SDL | Dev panels default ON (`Makefile#"ENABLE_DEV_PANELS ?= yes"`); `ENABLE_REMOTE_CONTROL` defaults ON everywhere except a packaging build (`Makefile#"ENABLE_REMOTE_CONTROL ?= no"`) |
| `pi`, `pi-fbdev`, `pi-both` | Raspberry Pi aarch64 | DRM / fbdev | `-both` compiles once, links DRM + fbdev ([`mk/pi-dual-link.mk`](../../../mk/pi-dual-link.mk)) |
| `pi32` (+`-fbdev`/`-both`) | Pi armhf, **Sonic Pad** | DRM / fbdev | Same binary serves any armhf Debian-ish box |
| `x86`, `x86-fbdev`, `x86-both` | x86_64 Debian SBCs | DRM / fbdev | Built in a Bullseye container for glibc 2.31 compat |
| `x86-desktop` | x86_64 Linux desktops | SDL | A window beside the user's desktop, released and installed per user; same Bullseye container, static SDL2 from `lib/sdl2`, its own compile since `LV_USE_SDL` changes every LVGL object ([`../BUILD_SYSTEM.md`](../BUILD_SYSTEM.md#x86_64-linux-desktop-x86-desktop)) |
| `armv7` (also spelled `ad5m`, `cc1`) | FlashForge AD5M and Elegoo Centauri Carbon (armv7) | fbdev | One fully static binary for both; the board is told apart at runtime; also the fallback binary for old-glibc armv7 boxes ([`printers/FLASHFORGE_AD5M_SUPPORT.md`](../printers/FLASHFORGE_AD5M_SUPPORT.md)) |
| `ad5m-br` | FlashForge AD5M (armv7) | fbdev | The buildroot variant built inside AD5M Klipper Mod |
| `mips` (also spelled `k1`, `ad5x`; `make creator5` builds it) | Creality K1 series, FlashForge AD5X, FlashForge Creator 5 Pro (Ingenic MIPS32) | fbdev | One static musl binary for all three boards, built at the shared `mips32r2` + `-mnan=2008 -mfp64` ABI; the board is told apart at runtime |
| `k2` | Creality K2 series (armv7, Tina Linux) | fbdev | Static musl on a glibc rootfs; tested on K2 Plus |
| `snapmaker-u1` | Snapmaker U1 (aarch64, Debian) | DRM | Tested; DRM keepalive holds the CRTC across stock-UI takeover |
| `yocto` | Any Yocto/BSP build (ships in OpenCentauri COSMOS) | fbdev | Bitbake supplies toolchain + all vendored libs |

What actually ships, device by device, is documented in `docs/devel/printers/*.md` (K1, K2, AD5X,
Creator 5 Pro, QIDI, Snapmaker U1, the AD5M in [`printers/FLASHFORGE_AD5M_SUPPORT.md`](../printers/FLASHFORGE_AD5M_SUPPORT.md) and the Centauri Carbon in
[`printers/ELEGOO_CENTAURI_CARBON_YOCTO.md`](../printers/ELEGOO_CENTAURI_CARBON_YOCTO.md)); QIDI on-device (Q2, Max 4) uses the plain `pi`
binary (the installer detects the SBC), and the Sonic Pad installs the `pi32` binary under
[SonicPad-Debian](../../user/INSTALL.md) (32-bit armhf userspace on an Allwinner H616). fbdev and
evdev are the shipping path for K1/K2/AD5M/AD5X/CC1 and the input path on every non-SDL target. Display-backend choice is compile-time *inclusion*
([`mk/display-lib.mk`](../../../mk/display-lib.mk): fbdev+DRM always on Linux, SDL when `ENABLE_SDL`) but runtime *selection*:
`DisplayBackend::create_auto()` probes DRM, then fbdev, then SDL ([`src/platform/display/display_backend.cpp#create_auto`](../../../src/platform/display/display_backend.cpp)),
which is what lets one binary cover a device family.

The per-target gates are where devices differ in features, not just flags: font tiers scale the
compiled font payload from trimmed sets on the 112MB-class targets to `all` (pi, x86); the CFS, IFS, ACE, QIDI and
Snapmaker backends are off on the armv7 build, and `ad5m-br` also drops the label printer
([`mk/cross.mk`](../../../mk/cross.mk)). Sound is gated in the top-level `Makefile`
(`Makefile#"HELIX_HAS_SOUND:   Pi"`): full, with the tracker player, on Pi, x86, x86-desktop, native and the unified MIPS build;
tone-only on the armv7 build (the AD5M's buzzer; the CC1 finds no backend); compiled out on K2, the Snapmaker U1 and Yocto. The camera gate,
`HELIX_HAS_CAMERA`, is derived from the platform defines in `lv_conf.h` rather than set in `mk/cross.mk`.

### Board identity

A platform key names a *build*; a board is the printer that build is running on. The unified
`mips` build serves the K1 series, the AD5X, the Creator 5 and the Creator 5 Pro, so the key
alone cannot answer a board question. [`include/board_identity.h`](../../../include/board_identity.h)
is the one place that does: `helix::board::current()` resolves the platform key plus, for `mips`
only, the FlashForge machine id and mod-tree probe, caches the answer, and `board::info(board)` returns
the row of per-board facts (camera probing, the jz_pwm piezo, reduced effects, backlight re-assert,
firmware-owned updates, legacy release asset). Capability modules that own large per-board data
key their own tables on `board::Board` the same way: touch fits
(`src/platform/input/touch_calibration.cpp#factory_touch_fit`), panel geometry
(`src/application/display_metrics.cpp`) and cache rungs
(`src/settings/helix_cache_dir.cpp#board_cache_candidates`). Generic code asks the board; it never
tests a `HELIX_PLATFORM_*` macro or probes the filesystem for a vendor. A new board is one enum
value and one row. `scripts/check_vendor_branches.py` is the ratchet that enforces it.

Tests set a board with `helix::test::ScopedBoard` (`tests/test_helpers/scoped_board.h`);
`HelixTestFixture::reset_all()` clears any override so it cannot leak into the next case.

### The ESP32 firmware: a curated subset with its own gates

`firmware/helixscreen-esp32/` is an ESP-IDF (CMake) build for the BTT K-Touch, an ESP32-S3 with PSRAM, and the
one target the Makefile never builds. It compiles LVGL and `lib/helix-xml` unmodified and ships all of `ui_xml/`,
but only the `src/` files `components/helixapp/app_srcs.txt` lists, with every other file recorded in
`app_srcs_excluded.txt`; whole subsystems compile out through its own `HELIX_HAS_*` set. The image builds
`-fno-exceptions -fno-rtti`, so a throw is an abort on the device, and internal SRAM rather than flash or CPU is
the budget every decision answers to, which is why a large static in shared code carries `HELIX_PSRAM_BSS`
([`include/helix_psram_attr.h`](../../../include/helix_psram_attr.h)). Nothing in the desktop build exercises the
firmware, so its boundary is held by its own gates: the manifest and XML-binding checks at commit time, an Xtensa
syntax check at push, and the size and internal-DRAM ceilings in `esp32-build.yml`. Its release zip is packaged by
`scripts/esp32_package_release.sh` from that workflow when `release.yml` calls it; the `release/1.0` line does not
build it. [Chapter 17](17-esp32-firmware.md) is the architecture; [`../ESP32_PORT.md`](../ESP32_PORT.md) is the
build, flash and debugging guide.

### The iOS app

The iPhone and iPad app is the other build the Makefile does not link: `ios/CMakeLists.txt` compiles it with CMake,
sharing the Android app's library list through `cmake/helix_app.cmake`. It is a remote screen for a printer's
Moonraker over the LAN. [`../IOS.md`](../IOS.md) has the build, signing and what it leaves out.

### Rendering: display backend vs draw unit

Two independent choices, easy to conflate:

- The **display backend** decides how finished pixels reach the panel: fbdev, DRM/KMS dumb buffers,
  DRM through EGL/GBM, SDL. Chosen at runtime by [`src/platform/display/display_backend.cpp#create_auto`](../../../src/platform/display/display_backend.cpp);
  on the Pi targets the DRM binary links the EGL presentation path beside dumb buffers and takes it for
  `HELIX_DISPLAY_BACKEND=egl` ([`mk/egl-link.mk`](../../../mk/egl-link.mk)).
- The **draw unit** decides what rasterizes widgets: `lv_draw_sw`, `lv_draw_opengles`,
  `lv_draw_nanovg`, `vg_lite`. Chosen at compile time by the `LV_USE_DRAW_*` switches in
  `lv_conf.h`.

**Every target draws with `lv_draw_sw`.** No GPU draw unit is compiled in on any platform, so
rasterization is CPU work everywhere, including the Pi. GLES on Pi and x86 belongs to the 3D
G-code viewer ([`src/rendering/gcode_gles_renderer.cpp`](../../../src/rendering/gcode_gles_renderer.cpp)),
which owns a private GL context (EGL on DRM builds, SDL's on SDL builds) and no part of the LVGL
pipeline. SDL builds resolve its GLES2 entry points at runtime
([`include/gles2_loader.h`](../../../include/gles2_loader.h)) rather than linking `libGLESv2`,
so a desktop without GLES still starts and the viewer draws in 2D. The EGL display backend accelerates
only *presentation*; drawing follows the draw unit, not the backend. [`../GPU_ACCELERATION.md`](../GPU_ACCELERATION.md) has the measured
numbers per board.

#### Widget transforms need a matrix-capable draw unit

`LV_DRAW_TRANSFORM_USE_MATRIX` tells LVGL to hand the draw unit a 3x3 matrix instead of
rasterizing a transformed widget into a layer and resampling that bitmap. Only `vg_lite` and
`nanovg` read that per-draw-task matrix; `lv_draw_sw` ignores it. Enabling it without one of
those units makes every `transform_scale` / `transform_rotation` render at 1:1 while still
receiving an inverse-scaled clip area, so scaling up crops the widget, scaling down does nothing,
and nothing warns.

The switch is therefore derived from the active draw unit rather than set by hand, and lives
beside the `LV_USE_DRAW_*` block it depends on - defining it earlier in `lv_conf.h` would read
those switches as unset. `LV_USE_MATRIX` stays on regardless; it is what
`lv_obj_set_transform()` needs.

`tests/unit/test_display_helpers.cpp` guards the behavior rather than the macro: it
asserts a 2x widget covers more pixels and a 0.5x widget fewer.

#### Rotation is a per-driver capability

LVGL does not rotate pixels centrally. Each display driver either calls `lv_draw_sw_rotate()`
itself or supports no software rotation at all:

| Backend | 180 | 90 / 270 | Mechanism |
|---|---|---|---|
| fbdev | yes | yes | driver calls `lv_draw_sw_rotate()` ([`lv_linux_fbdev.c`](../../../lib/lvgl/src/drivers/display/fb/lv_linux_fbdev.c)) |
| SDL | yes | yes | driver calls `lv_draw_sw_rotate()` |
| DRM dumb buffer | yes | **no** | hardware plane rotation, or the CPU reversal in `patches/lvgl-drm-flush-rotation.patch`, which covers 180 only |
| DRM through EGL | yes | yes | the OpenGL ES presentation pass turns the finished texture on the GPU; scanout stays at the panel's native mode |

The scanout plane carries 180 when its rotation mask advertises it (the Pi 3B's vc4 plane,
mask `0x35`). The plane rotates the picture but not the touch frame, since LVGL transforms
pointer input solely from its own display rotation and the plane path clears that, so
`DisplayBackendDRM` chains the transform onto the read callback of every panel-attached
absolute pointer it opens
([`include/drm_rotation_strategy.h#plane_may_own_rotation`](../../../include/drm_rotation_strategy.h)).

Whether a pointer device turns is decided by what the device is, read from its own evdev
capabilities with the same rule mouse auto-detection uses
([`include/input_device_scanner.h#PointerKind`](../../../include/input_device_scanner.h)),
never by which backend member holds it. Both the DRM and fbdev backends front every pointer
they open with one hook
([`include/pointer_frame_hook.h#pointer_transform_for`](../../../include/pointer_frame_hook.h)):

| Device | Its driver reports | Under a scanout plane | Under LVGL's rotation |
|---|---|---|---|
| touchscreen (ABS axes or `BTN_TOUCH`) | where on the panel it was touched | turned with the plane | turned by LVGL |
| mouse, trackpad (`REL_X` + `REL_Y`) | the position the user moves it to on the picture | never turned | handed to LVGL as the point LVGL's rotation carries back onto that position |

Cursor direction is judged with the picture upright, the way a rotated install is used.
lv_evdev bounds a relative position by the unrotated display, which at 90 and 270 is not the
picture, so the hook reads the position before that bound and bounds it by the picture instead.

On the EGL path every nonzero angle takes the GPU strategy. Otherwise 90 and 270 never go to the plane,
whatever its mask advertises: the plane is programmed at the panel's own width and height and LVGL keeps laying
out unrotated ([`src/platform/display/drm_rotation_strategy.cpp#choose_drm_rotation_strategy`](../../../src/platform/display/drm_rotation_strategy.cpp)).
A board whose plane cannot carry the angle falls to the fbdev backend.

**A panel needing 90 or 270 belongs on the EGL path where the board has a GPU, else on fbdev.** Pi and x86 targets ship
one `helix-screen` carrying all three rungs (EGL, DRM dumb buffers, fbdev), with no load-time dependency on the GPU
libraries ([`mk/implib.mk`](../../../mk/implib.mk)), and [`scripts/helix-launcher.sh`](../../../scripts/helix-launcher.sh)
choosing the rung (EGL only when `--probe-egl` finds a real GPU) and stepping down one rung on a crash. Forcing fbdev is
`HELIX_DISPLAY_BACKEND=fbdev`.

### Patches: forked fixes, stamp-applied

LVGL is pinned at v9.6.1 and libhv and Lua at fixed commits; the patches in `patches/` carry our
fixes on top (NULL guards, DRM rotation, fbdev BGR/stride handling, event-stack hardening; several are
submitted upstream, tracked in [`patches/README.md`](../../../patches/README.md)). [`mk/patches.mk`](../../../mk/patches.mk) applies them through a stamp
file, `build*/.patches-applied`, re-verified only when a patch file or submodule HEAD changes; every
compile rule depends on that stamp. The stamp recipe also runs a both-directions wiring check
([`mk/patches.mk`](../../../mk/patches.mk)): a `patches/*.patch` with no apply block in [`mk/patches.mk`](../../../mk/patches.mk), or an apply block
naming a missing patch, fails the build rather than silently linking unpatched code. Every build also
greps the checkout for one line per patch recorded in `mk/patch-markers.tsv`
(`scripts/check_patch_markers.py`), a presence test that works even in a Docker tree whose submodules are not
git repositories; `make regen-patch-markers` rederives the table after a patch changes. When a patch
conflicts after a submodule bump, `make reapply-patches` resets the patched files and re-applies.
The one exception is `lib/helix-xml/`: that submodule is ours (a MIT fork of the XML engine LVGL
removed in 9.5), so it is edited and committed directly - never patched.

### Sharing the machine: `-j`, jobpool, and the test host

Every default `-j` comes from one place, `scripts/helix-claim jobs`: the Makefile's `JOBS`
(`Makefile#"JOBS ?="`), the unit sweep's shard concurrency (`mk/tests.mk#SHARD_CONCURRENCY`) and the commit hook's
build. Without a pool it answers the cores capped at one job per GB of available memory. Where jobpool is
installed (a machine-wide GNU make jobserver; see [`BUILD_SYSTEM.md`](../BUILD_SYSTEM.md) § "Optional: one build pool per
machine (jobpool)"), `make` on `PATH` is its shim, every build on the box draws from one pool, and `helix-claim
jobs` answers the pool's size. That number is make's `-j` only: work that takes its own `-j` (ninja, docker,
parallel) runs under `scripts/helix-claim hold`, and containers go through `scripts/pool-docker.sh`.

The expensive non-interactive runs (mutation testing, ASAN and TSan, a full sweep) belong on a test host rather
than the desk: `scripts/test-host-run.sh` rsyncs the working tree, uncommitted edits included, into a per-tree
mirror on the host named in `~/.config/helixscreen/build-hosts.env` and runs it in a CI-matching container
(setup: `scripts/test-host-setup.sh`; [`BUILD_SYSTEM.md`](../BUILD_SYSTEM.md) § "Using your own build/test host"). The
bats suite stays local.

### The commit gate: one file per check

`.githooks/pre-commit` runs `scripts/quality-checks.sh --staged-only --auto-fix`, and CI runs the same script.
Each check is one file, `scripts/qc/<gate>.sh`, defining a `qc_<gate>` function and a `QC_TRIGGER_qc_<gate>`
regex naming the paths that wake it, so a commit runs only the gates its staged files can affect; shared helpers
live in `scripts/qc/_lib.sh`. A new lint is a new file there plus its name in the `QC_ALL` list
(`scripts/quality-checks.sh#"QC_ALL="`), and gates not marked serial run in parallel. The hook also verifies an incremental app build at a
bounded `-j`, and `scripts/qc_timing.py` prints where the gate's time went.

### Worktrees, deployment, and packaging

For any major work, `scripts/setup-worktree.sh feature/my-branch` creates `.worktrees/my-branch` (named
after the branch's last segment) with the shared `lib/` submodules symlinked from the main tree and the patched
ones (`lvgl`, `libhv`, `lua`, `helix-xml`) given a private checkout, so no re-clone and ccache stays hot while this
branch's `patches/` reach no other tree - BUILD_SYSTEM.md § "Git Worktrees" covers the
`--unlink`/`--relink` dance git needs around the remaining symlinks, plus the typical
create / iterate / merge / tear-down workflow. The rule of thumb:
anything bigger than a one-file fix gets a worktree - parallel sessions each get their own branch,
build dir, and ccache view instead of fighting over one `build/`. Deployment is per-device make targets: `deploy-pi` / `deploy-ad5m` / `deploy-cc1` /
`deploy-k1` / `deploy-k2` / `deploy-snapmaker-u1` (plus `-fg` foreground and `-bin` binaries-only
variants), with `pi-test` doing the full build + deploy + run cycle and `remote-pi` /
`remote-native` / `remote-test` ([`mk/remote.mk`](../../../mk/remote.mk)) building on a fast remote host, which
clones from GitHub and receives only a patch of your local delta, and fetching the binaries back;
Docker wrappers
(`pi-docker`, `armv7-docker`, ...) remove the local-toolchain requirement. Beyond the Makefile three
packaging pipelines exist: a Yocto recipe in OpenCentauri COSMOS ([`printers/ELEGOO_CENTAURI_CARBON_YOCTO.md`](../printers/ELEGOO_CENTAURI_CARBON_YOCTO.md)), an Android build
whose CI job attaches signed APKs and an AAB to every release ([`ANDROID_PLAY_STORE.md`](../ANDROID_PLAY_STORE.md)), and the
end-user installer - modular POSIX shell with KIAUH and Moonraker-updater integration
([`INSTALLER.md`](../INSTALLER.md)).

## Patterns & gotchas

- **`make -j` and `make test` build different binaries.** Decide which one you are about to run and build exactly that; "works in the app, fails in tests" after skipping a rebuild is a stale-artifact artifact, not a bug.
- **Switching `PLATFORM_TARGET` or compilers auto-cleans the native build dir** ([`mk/rules.mk#TOOLCHAIN_MARKER`](../../../mk/rules.mk)). Don't be surprised by a full rebuild after toggling between `native` and a cross target, or the first build after a toolchain upgrade; cross targets are isolated in `build/<target>/` and unaffected. The compiler is in the marker because a mixed build dir fails quietly: GCC and clang mangle a function-local `std::string` static differently, so the linker keeps both copies and one translation unit's write is invisible to another.
- **Dev panels are native-only by default; remote control is not.** Every developer build carries the helixctl server, cross included, so a test rig is drivable from your desk. Only the production packaging path drops it: `make package-*` sets `HELIX_PACKAGING=1` ([`mk/cross.mk`](../../../mk/cross.mk)), CI's release workflow passes it, and `make release-*` refuses a binary whose `.build-features` stamp says otherwise. Opt a dev build out with `make PLATFORM_TARGET=pi ENABLE_REMOTE_CONTROL=no` (`Makefile#"ENABLE_REMOTE_CONTROL ?= no"`).
- **A new patch file must be wired into [`mk/patches.mk`](../../../mk/patches.mk)** - an apply block plus, if it touches new files, an entry in `LVGL_PATCHED_FILES`/`LIBHV_PATCHED_FILES`. The stamp's wiring check fails the build if you forget, which is the polite outcome; before that check existed, unwired patches silently never applied.
- **Test builds reach the patch stamp only through each object's prerequisites** ([`mk/rules.mk`](../../../mk/rules.mk), [`mk/tests.mk`](../../../mk/tests.mk)); the `test` target does not itself gate on `apply-patches`. After a patch red-line or submodule bump, run `make -j` or `make reapply-patches` - don't assume `make unit-sweep` re-verified the tree (#1212).
- **A new `src/` file needs an ESP32 decision.** Add it to `app_srcs.txt` or `app_srcs_excluded.txt` in `firmware/helixscreen-esp32/components/helixapp/`, or the manifest gate fails the commit; a new XML binding registered only in an excluded file fails the bindings gate.
- **Never hand-edit `lib/lvgl/`, `lib/libhv/` or `lib/lua/` sources directly** - changes there belong in `patches/*.patch`, because the next `git submodule update` wipes direct edits. `lib/helix-xml` is the deliberate exception: it is our own submodule, edited and committed in place, never patched.
- **Generated assets regenerate; don't hand-edit them.** New icons mean [`include/ui_icon_codepoints.h`](../../../include/ui_icon_codepoints.h) plus `make regen-fonts` plus a rebuild; user-facing strings flow through `make translation-sync` / `make translations`. If a font or translation "won't update", you are probably editing the generated file.
- **There is no `sonicpad` target.** The Sonic Pad runs the `pi32` binary on SonicPad-Debian; QIDI runs the `pi` binary. Device support is often a release-artifact question, not a new-platform question - check what the installer auto-detects before adding a target.
- **Feature availability differs per target by design.** Before debugging "missing" sound, label printing, or a dev panel on a device build, check the target's gates in [`mk/cross.mk`](../../../mk/cross.mk) and the top-level `Makefile` (sound, dev panels, remote control); `HELIX_HAS_SOUND`, `HELIX_HAS_LABEL_PRINTER`, `ENABLE_DEV_PANELS` and friends are compile-time, not runtime settings.
- **Embedded-only code paths are invisible on the desktop build.** `LV_USE_EVDEV` is 1 only when the display backend is fbdev or DRM (`lv_conf.h#"#define LV_USE_EVDEV 1"`), so an evdev (or other embedded-driver) change is never exercised by `native` - a non-SDL build such as `PLATFORM_TARGET=x86-fbdev` is the cheapest way to exercise it on a dev box.

## Going deeper

- [`../BUILD_SYSTEM.md`](../BUILD_SYSTEM.md) - the reference manual: full target specifications, Docker image architecture, deploy and logging-on-target recipes, worktree and ccache detail.
- [`patches/README.md`](../../../patches/README.md) - every patch's purpose and files, upstream PR status (a patch is droppable only when its PR is *merged*), and the pristine-file method for regenerating a patch whose file is shared.
- [`../printers/CREALITY_K1_SUPPORT.md`](../printers/CREALITY_K1_SUPPORT.md) (and the K2, AD5X, QIDI, Snapmaker U1 siblings) - per-device hardware notes, firmware requirements, tested models.
- [`../printers/FLASHFORGE_AD5M_SUPPORT.md`](../printers/FLASHFORGE_AD5M_SUPPORT.md) - the AD5M targets, including the native package built inside the AD5M Klipper Mod firmware.
- [`../printers/ELEGOO_CENTAURI_CARBON_YOCTO.md`](../printers/ELEGOO_CENTAURI_CARBON_YOCTO.md), [`../ANDROID_PLAY_STORE.md`](../ANDROID_PLAY_STORE.md), [`../INSTALLER.md`](../INSTALLER.md) - the three packaging pipelines.
- [`17-esp32-firmware.md`](17-esp32-firmware.md) - the K-Touch firmware's architecture: the source subset, memory model, tasks, boot order, rendering and storage. [`../ESP32_PORT.md`](../ESP32_PORT.md) is how to build, flash and debug it.
- [`../DEVELOPMENT.md`](../DEVELOPMENT.md) - fresh-checkout setup: `make check-deps` / `make install-deps`, dev environment, contributing basics.
- [`../ENVIRONMENT_VARIABLES.md`](../ENVIRONMENT_VARIABLES.md) - runtime and build-time environment variables.

## Guided code tour

Read in this order; about 25 minutes total.

1. `Makefile#"CRITICAL: Always use 'make'"` - the header contract: always `make`, never invoke the compiler directly, and what the build system handles for you.
2. `mk/rules.mk#"Phase 1: Check for unlimited -j"` - the two-phase `all` target: toolchain check, then re-invocation under a bounded `-j`; then `mk/rules.mk#"$(TARGET) $(FBDEV_TARGET)"` for what a build actually gates on (`apply-patches` first).
3. [`mk/rules.mk#TOOLCHAIN_MARKER`](../../../mk/rules.mk) - the `.build-target` target-and-compiler marker and auto-clean.
4. [`mk/tests.mk#test`](../../../mk/tests.mk) - the `test` (build-only) vs `unit-sweep` (parallel shards) split, and the `~[.] ~[slow]` filter convention.
5. [`mk/cross.mk`](../../../mk/cross.mk) - the commented platform menu; then `mk/cross.mk#"$(PLATFORM_TARGET),pi)"` (pi: DRM+GLES, all font tiers) against `mk/cross.mk#"else ifneq ($(filter armv7 ad5m cc1"` (armv7: `-Os -flto -static`, vendor backends off, trimmed fonts) to see how far the knobs turn.
6. [`mk/cross.mk`](../../../mk/cross.mk) - the `native` block: SDL backend, and why dev conveniences live here rather than in cross builds.
7. `Makefile#"ENABLE_REMOTE_CONTROL ?= no"` - `ENABLE_REMOTE_CONTROL`'s developer-on / packaging-off wiring, keyed on `HELIX_PACKAGING`; `Makefile#"ENABLE_DEV_PANELS ?= yes"` shows the simpler native-only shape for dev panels.
8. [`mk/display-lib.mk`](../../../mk/display-lib.mk) - compile-time backend inclusion per OS (Darwin gets SDL only; Linux always gets fbdev+DRM).
9. [`src/platform/display/display_backend.cpp#create_auto`](../../../src/platform/display/display_backend.cpp) - `create_auto()`'s DRM→fbdev→SDL probe: the runtime half of the backend story.
10. [`mk/patches.mk`](../../../mk/patches.mk) - the stamp recipe: wiring check both directions, then apply-if-needed; skim a few apply blocks to see the sentinel patterns.
11. `patches/lvgl-evdev-protocol-a.patch` - a small, real patch that ships on every evdev device and is upstream as PR #9829.
12. [`mk/cross.mk`](../../../mk/cross.mk) - the `.PHONY` roster of convenience, Docker, and deploy targets; then `mk/cross.mk#help-cross` is the help text that renders the same menu for humans.
13. [`scripts/setup-worktree.sh`](../../../scripts/setup-worktree.sh) - the worktree one-shot: what is symlinked vs privately checked out, ccache setup, and the `--unlink`/`--relink` options.
