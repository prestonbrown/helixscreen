# Build System Documentation

This document describes the HelixScreen build system, including automatic patch application, multi-display support, and development workflows.

**For common development tasks**, see **[DEVELOPMENT.md](DEVELOPMENT.md)** - this document covers advanced build system internals.

## Cross-Compilation (Embedded Targets)

HelixScreen supports cross-compilation for embedded ARM targets using Docker-based toolchains. This allows building binaries for Raspberry Pi and other embedded displays directly from macOS or Linux development machines.

### Quick Start

```bash
# Build for Raspberry Pi 64-bit (aarch64/ARM64)
make pi-docker

# Build for Raspberry Pi 32-bit (armhf/armv7l)
make pi32-docker

# Build the unified armv7 binary (armv7-a/ARM32, static glibc): the Flashforge
# Adventurer 5M and the Elegoo Centauri Carbon 1 both run this one binary
make armv7-docker         # Aliases: ad5m-docker, cc1-docker

# Build the unified MIPS binary (MIPS32r2, static/musl): Creality K1 series,
# FlashForge AD5X and FlashForge Creator 5 Pro all run this one binary
make mips-docker          # Aliases: k1-docker, ad5x-docker, creator5-docker

# Build for Creality K2 series (ARM, tested on K2 Plus)
make k2-docker

# Build for the Snapmaker U1 (aarch64)
make snapmaker-u1-docker

# Verify the binaries
file build/pi/bin/helix-screen     # ELF 64-bit LSB, ARM aarch64
file build/pi32/bin/helix-screen   # ELF 32-bit LSB, ARM, EABI5
file build/armv7/bin/helix-screen  # ELF 32-bit LSB, ARM, EABI5 (static)
file build/mips/bin/helix-screen   # ELF 32-bit LSB, MIPS32 rel2 (static)
file build/k2/bin/helix-screen     # ELF 32-bit LSB, ARM, EABI5
```

Docker images are **automatically built** on first use - no manual setup required!

### Supported Targets

| Target | Command | Architecture | Display | Output Directory |
|--------|---------|--------------|---------|------------------|
| **Raspberry Pi (64-bit)** | `make pi-docker` | aarch64 (ARM64) | DRM/fbdev | `build/pi/` |
| **Raspberry Pi (32-bit)** | `make pi32-docker` | armv7-a (armhf) | DRM/fbdev | `build/pi32/` |
| **Adventurer 5M, Centauri Carbon 1** | `make armv7-docker` (aliases `ad5m-docker`, `cc1-docker`) | armv7-a (hard-float, static glibc) | fbdev | `build/armv7/` |
| **Creality K1 series, FlashForge AD5X, FlashForge Creator 5 Pro** | `make mips-docker` (aliases `k1-docker`, `ad5x-docker`, `creator5-docker`) | MIPS32r2, nan2008 (static musl) | fbdev | `build/mips/` |
| **Creality K2** | `make k2-docker` | armv7-a (musl) | fbdev | `build/k2/` |
| **Snapmaker U1** | `make snapmaker-u1-docker` | aarch64 | DRM | `build/snapmaker-u1/` |
| **x86_64 SBC / mini PC (kiosk)** | `make x86-all-docker` | x86_64 (glibc 2.31) | DRM/fbdev | `build/x86/`, `build/x86-fbdev/` |
| **x86_64 Linux desktop (window)** | `make x86-desktop-docker` | x86_64 (glibc 2.31) | SDL2 | `build/x86-desktop/` |
| **Native (SDL)** | `make` | Host architecture | SDL2 | `build/` |

Three apps and firmware build outside this table: Android (`android/`, Gradle and CMake,
[ANDROID_PLAY_STORE.md](ANDROID_PLAY_STORE.md)), iOS (`ios/`, CMake, [IOS.md](IOS.md)) and the
K-Touch firmware (`firmware/helixscreen-esp32/`, ESP-IDF, [ESP32_PORT.md](ESP32_PORT.md)).

### How It Works

1. **Docker Toolchains**: Each target has a Dockerfile (`docker/Dockerfile.pi`, `docker/Dockerfile.pi32`, `docker/Dockerfile.armv7`, etc.) that contains the cross-compiler, sysroot libraries, and build tools.

2. **Auto-Build Images**: When you run `make pi-docker`, `make pi32-docker`, or `make armv7-docker`, the build system automatically:
   - Checks if the Docker image exists
   - Builds the image if missing (takes 2-5 minutes first time)
   - Runs the cross-compilation inside the container

   **CI toolchain cache**: CI builds the same images through `scripts/ci/toolchain_image.sh`,
   which reads their layer cache from the public registry package
   `ghcr.io/prestonbrown/helixscreen-toolchain-cache` (one tag per image, buildx
   `type=registry`, `mode=max`). Only a scheduled or manual run of `main`
   (`toolchain-warm.yml`, `ccache-warm.yml`) writes it; a release, a branch, a pull request
   and a fork only read it. A tag that is missing or unreachable is logged
   (`registry cache ... is missing or unreachable`) and the image builds from its Dockerfile.
   The Actions cache holds ccaches only, so toolchain layers no longer count against the
   10 GB per-repo budget. Warm the package after a Dockerfile change with
   `gh workflow run toolchain-warm.yml --ref main` and `gh workflow run ccache-warm.yml --ref main`.

3. **Volume Mounting**: Your source code is mounted into the container, so compiled binaries appear directly in your `build/` directory.

   The mount is `-v "$(CURDIR)":/src`, and it must stay `$(CURDIR)` — never `$(PWD)`.
   `$(PWD)` is inherited from the invoking *shell*; `$(CURDIR)` is make's own working
   directory and is the one that follows `-C`. They agree for a plain `make`, so the
   difference is invisible until someone runs a cross build with `-C`:

   ```bash
   cd /anywhere
   make -C .worktrees/my-branch snapmaker-u1-docker   # with $(PWD): mounts /anywhere
   ```

   With `$(PWD)` that bind-mounted whatever directory the shell happened to be in, compiled
   *that* tree, and left the worktree's artifact untouched — while exiting 0 and printing
   "✓ Build complete!". The binary you then deployed was built from the wrong commit, and
   nothing in the log said so; the failure mode is a stale artifact, so neither mtime nor
   size changes to give it away. `tests/shell/test_build_provenance.bats` now fails the
   build if any `docker run` mounts `$(PWD)`.

   Everything else the container needs from the host rides on `$(DOCKER_HOST_CONTEXT)`
   (`mk/cross.mk`), which every `docker run` that mounts the tree must pass —
   `tests/shell/test_build_provenance.bats` fails the build if one does not. It carries two
   things, both of which exist because a **git worktree** is not self-contained:

   - `DOCKER_WORKTREE_MOUNT` — `scripts/setup-worktree.sh` symlinks the shared
     `lib/<submodule>` entries to the main checkout by absolute path, so those links dangle
     inside a container that mounts only `$(CURDIR)`. The real submodule tree is bind-mounted
     at its own absolute path so every `lib/*` link resolves identically inside and out. The
     detection asks every `lib/` entry where it really lives rather than probing one of them:
     `lib/lvgl` is a private checkout under `$(CURDIR)`, so a single-entry probe would read a
     worktree full of symlinks as a normal checkout and mount nothing.
   - `DOCKER_GIT_HASH_ENV` — a worktree's `.git` is a *file* reading
     `gitdir: $(MAIN)/.git/worktrees/<name>`, a path outside the mount, so git cannot resolve
     `HEAD` in the container and `scripts/gen-git-hash.sh` used to stamp
     `HELIX_GIT_HASH "unknown"` — silently, since the build still succeeded, leaving any
     evidence gathered on a printer unattributable. The hash is resolved on the host and
     passed in as `HELIX_GIT_HASH`, which the script prefers over its own lookup.

4. **Build Features Stamp**: The link rule writes `build/<platform>/bin/.build-features`
   recording which optional subsystems the binary actually contains (currently
   `remote_control` and `diag_uploads`). `make deploy-*` runs as a separate make invocation
   with no `PLATFORM_TARGET` and so cannot re-derive what the cross build chose; the stamp carries it
   across, and the deploy turns on the matching runtime switch on the device. See
   `docs/devel/HELIXCTL.md` and `docs/devel/ENVIRONMENT_VARIABLES.md` § `HELIX_DIAGNOSTIC_UPLOADS`
   for the upload gate, which rides the same mechanism: `ENABLE_DIAGNOSTIC_UPLOADS` defaults
   to `yes` only under `HELIX_PACKAGING=1`, and `sync-device-features` stamps
   `HELIX_DIAGNOSTIC_UPLOADS=1` on rigs at deploy time so dev devices keep uploading.

5. **Display Backend Selection**: Cross-compilation automatically selects the appropriate display backend:
   - **Pi / Pi32**: DRM (preferred) with fbdev fallback
   - **AD5M / CC1**: fbdev (framebuffer)
   - **x86**: DRM with fbdev fallback (`x86-both` links both from one compile)
   - **x86-desktop**: SDL2. A separate compile, never a relink of `x86-both`:
     `HELIX_DISPLAY_SDL` selects `LV_USE_SDL` in `lv_conf.h`, so every LVGL object differs

### Build Targets

```bash
# Docker-based builds (recommended - no toolchain installation needed)
make pi-docker           # Raspberry Pi 64-bit via Docker (DRM only)
make pi-all-docker       # Raspberry Pi 64-bit — both DRM + fbdev (single pass)
make pi32-docker         # Raspberry Pi 32-bit via Docker (DRM only)
make pi32-all-docker     # Raspberry Pi 32-bit — both DRM + fbdev (single pass)
make armv7-docker        # Adventurer 5M + Centauri Carbon 1 via Docker (one binary)
make k1-docker           # Creality K1 series via Docker (static/musl)
make k2-docker           # Creality K2 series via Docker (tested on K2 Plus)
make x86-all-docker      # x86_64 kiosk — both DRM + fbdev (single pass)
make x86-desktop-docker  # x86_64 Linux desktop — SDL window, no service
make docker-toolchains   # Pre-build all Docker images

# Direct cross-compilation (requires toolchain installed on host)
make pi                  # Raspberry Pi 64-bit (needs aarch64-linux-gnu-gcc)
make pi32                # Raspberry Pi 32-bit (needs arm-linux-gnueabihf-gcc)
make armv7               # Adventurer 5M + Centauri Carbon 1 (needs arm-none-linux-gnueabihf-gcc;
                         # ad5m and cc1 are spellings of it)
make mips                # Unified MIPS: K1, AD5X, Creator 5 Pro (needs the ct-ng mipsel-k1-linux-musl toolchain; aliases k1, ad5x, creator5)
make k2                  # Creality K2 (needs Bootlin armv7-eabihf-musl toolchain)

# Information
make cross-info          # Show cross-compilation help
```

### Target Specifications

#### Raspberry Pi 64-bit (Mainsail OS)
- **CPU**: Cortex-A72/A76 (64-bit ARM)
- **Toolchain**: `aarch64-linux-gnu-gcc` (GCC 10+)
- **Display**: DRM preferred, fbdev fallback
- **Input**: libinput for touch
- **Docker Image**: `helixscreen/toolchain-pi` (Debian Bullseye)

#### Raspberry Pi 32-bit (Mainsail OS)
- **CPU**: Cortex-A7/A53/A72 in 32-bit mode (armv7-a, hard-float + NEON)
- **Toolchain**: `arm-linux-gnueabihf-gcc` (GCC 10+)
- **Display**: DRM preferred, fbdev fallback
- **Input**: libinput for touch
- **Docker Image**: `helixscreen/toolchain-pi32` (Debian Bullseye)
- **Coverage**: Pi 2, 3, 4, 5 running 32-bit Raspberry Pi OS / MainsailOS

#### Unified armv7: Flashforge Adventurer 5M and Elegoo Centauri Carbon 1
One binary, `make armv7` / `make armv7-docker` (`ad5m` and `cc1` are spellings of
the same target), built into `build/armv7/` with `-DHELIX_PLATFORM_ARMV7`. Both boards
are Cortex-A7, armv7-a hard-float, so the build is ARM GCC 10.3
(`arm-none-linux-gnueabihf-gcc`), `-Os`, LTO and section GC, linked fully `-static`
against glibc: the boards' own glibc 2.25 and 2.23 never matter. It reports the platform
key `armv7`, and `helix::board::resolve` tells the boards apart at runtime: a host with
an executable `/usr/bin/update-cosmos` (OpenCentauri COSMOS) is the Centauri Carbon,
every other host the AD5M, the same rule the installer's `detect_platform()` applies.
Anything that differs per board asks `helix::board::current_info()`: the panel, touch
calibration, cache paths, and whether the sysfs PWM controller carries a buzzer (the
AD5M's does; the Centauri Carbon's drives its backlight and is never probed).

The build links all four font tiers (`micro tiny medium large`), the label printer and
gesture recognition. The AD5M's own two tiers already link the same font objects, so
the CC1's tiers cost it nothing: measured at 16,793,512 bytes stripped either way, and
16,949,160 with the label printer (+152 KiB). A release publishes the binary as two
packages, `helixscreen-ad5m.zip` and `helixscreen-cc1.zip` (`make release-armv7`), each
pruned to its own board's splash classes and printer renders and carrying its own
preset. There is no `helixscreen-armv7.zip`: a deployed binary asks for its platform
key's asset first and its board's second (`helix::platform::release_asset_keys`), so it
lands on its own board's package. Docker image: `helixscreen/toolchain-armv7`
(`docker/Dockerfile.armv7`, Debian Bookworm).

- **Adventurer 5M**: 800×480 framebuffer (`/dev/fb0`), evdev touch (`/dev/input/event4`),
  110MB RAM (~36MB available with Klipper running)
- **Centauri Carbon 1**: Allwinner R528 / sun8iw20 (dual-core), 480×272 framebuffer
  (`/dev/fb0`, 32bpp ARGB8888), Goodix gt9xxnew_ts touch on `/dev/input/event1`, 112MB
  RAM (~34MB available with Klipper running)
- **ad5m-br** (Klipper Mod's buildroot) stays its own target: buildroot's toolchain,
  dynamic linking, the AD5M's tiers only. It defines `-DHELIX_PLATFORM_AD5M` and keeps the
  compile-time `ad5m` key and board, with no runtime probe: Klipper Mod runs it in a chroot
  whose view need not show the probe's markers.
- An `armv7` host that shows neither board's evidence takes the board its package is for
  (the install's release_info.json `asset_name`, `helixscreen-ad5m.zip` or `helixscreen-cc1.zip`),
  with a warning; a package never overrides a board's own markers. With no package either,
  it runs as `Generic` (no buzzer probe, no board panel table, no rollback, no update
  package) and logs a warning naming the probes it tried.

#### Creality K1 Series — Static (K1C, K1 Max)
- **CPU**: Ingenic X2000E (MIPS32r2 dual-core @ 1.2 GHz)
- **Build**: the unified `mips` target (`make k1` / `make mips-docker`), shared with the AD5X and Creator 5 Pro: ct-ng `mipsel-k1-linux-musl-` (GCC 13.2, musl 1.2.4), `-march=mips32r2 -mnan=2008 -mfp64`
- **Display**: 480×800 portrait framebuffer on the K1C and K1 Max, rotated to landscape
- **Input**: evdev for touch
- **C Library**: musl (fully static binary — no system library dependencies)
- **RAM**: 256MB
- **Docker Image**: `helixscreen/toolchain-mips` (`docker/Dockerfile.mips`), shared with the AD5X and Creator 5 Pro

#### FlashForge Creator 5 Pro
- **CPU**: Ingenic X2600 (XBurst2, MIPS32r2 dual-core; the device tree reports `ingenic,x2600`)
- **Build**: the unified `mips` target (`make creator5` / `make creator5-docker`) — same binary and toolchain as the K1 and AD5X (`mipsel-k1-linux-musl-`, GCC 13 + musl, NaN2008/FP64, fully static, LTO on)
- **Display**: 480×800 portrait framebuffer (`/dev/fb0`); the creator5 preset rotates 90
- **Input**: evdev for touch (`/dev/input/event2`)
- **NaN encoding**: the Creator 5 Pro kernel refuses legacy-NaN executables with `ENOEXEC`; the unified target's NaN2008 output is the encoding it execs
- See `docs/devel/printers/FLASHFORGE_CREATOR5_PRO_SUPPORT.md`

#### Creality K2 Series (K2, K2 Pro, K2 Plus) — Tested on K2 Plus
- **CPU**: Allwinner sun8iw20p1 (ARM Cortex-A7, dual-core, 57 BogoMIPS)
- **Toolchain**: Bootlin `armv7-eabihf-musl` (GCC 12, musl libc)
- **Display**: 480x800 fbdev (all K2 models; framebuffer is double-buffered → 480x1600 virtual)
- **Input**: evdev for touch
- **C Library**: musl (static linking)
- **RAM**: ~488 MB
- **Moonraker**: Port 7125 (direct), port 4408 (nginx proxy)
- **Docker Image**: `helixscreen/toolchain-k2` (Debian Bookworm)
- **OS**: OpenWrt 21.02-SNAPSHOT, Linux 5.4.61 armv7l, procd init (NOT systemd)
- See `docs/devel/printers/CREALITY_K2_SUPPORT.md` for full hardware details.

#### x86_64 Linux Desktop (`x86-desktop`)
- **What it is**: the app in an SDL window beside the user's own desktop, connected to a
  printer over the network. Released as `helixscreen-x86-desktop.zip`; the
  installer's `--desktop` flavour installs it per user (`docs/devel/INSTALLER.md`).
- **Toolchain**: the x86 Bullseye image (`helixscreen/toolchain-x86`), glibc 2.31, so the
  binary runs on Debian 11 / Ubuntu 20.04 and newer.
- **SDL2**: built statically from `lib/sdl2` (the image has no `libsdl2-dev`, so
  `sdl2-config` is absent and the Makefile takes the submodule path). SDL dlopens X11,
  Wayland, PulseAudio, ALSA and DBus at runtime, so none of them is a load-time
  dependency; the image carries their headers so SDL compiles that support in.
- **Runtime dependencies**: glibc, libstdc++, zlib and `libusb-1.0`. OpenSSL is static, as on
  `x86`; libsystemd is not linked.
- **3D G-code view**: GLES2 is resolved at runtime from the SDL context
  (`include/gles2_loader.h`), so a machine without GLES falls back to the 2D renderer
  instead of failing to start. Same for every SDL build, dev builds included.
- **No splash or watchdog**: both exist to own a framebuffer, so `all` builds neither and
  `strip` strips only what was built.
- **Platform key**: `x86-desktop` (`HELIX_PLATFORM_X86_DESKTOP`). Its Install Update opens the
  release page instead of running the tarball updater.

### Dockerfile Architecture

```
docker/
├── Dockerfile.pi          # Pi 64-bit toolchain (Debian Bullseye, GCC 10)
├── Dockerfile.pi32        # Pi 32-bit toolchain (Debian Bullseye, GCC 10)
├── Dockerfile.armv7       # Unified armv7 toolchain: AD5M, CC1 (Debian Bookworm, ARM GCC 10.3)
├── Dockerfile.mips        # Unified MIPS toolchain: K1, AD5X, Creator 5 Pro (ct-ng musl, GCC 13.2)
├── Dockerfile.k1          # Bootlin K1 toolchain; only `make docker-toolchain-k1` uses it
├── Dockerfile.dev         # A build-and-gate host in a container (not a toolchain)
├── Dockerfile.k2          # K2 toolchain (Bootlin armv7-eabihf-musl, GCC 12)
├── Dockerfile.snapmaker-u1 # Snapmaker U1 toolchain
├── Dockerfile.x86         # x86 native/container build
├── Dockerfile.sanitizer   # Sanitizer test builds
├── Dockerfile.homeserver  # The home-server image (runs the x86 desktop package; not a toolchain)
├── build-openssl.sh       # The OpenSSL every image but the U1's links: version, sha256, features
└── fetch.sh               # Download with retries
```

The Dockerfiles handle:
- Cross-compiler installation (`crossbuild-essential-*`)
- Target architecture libraries (`:arm64` / `:armhf` packages)
- SSL/crypto libraries for Moonraker WebSocket
- Environment variables for cross-compilation

**OpenSSL** is one pinned long-term release, built static by `docker/build-openssl.sh` in every
image except the U1's, whose binary loads the OpenSSL its firmware ships. To take a security
update, change `version` and `sha256` in that script and the version in
`third_party_licenses/openssl.txt`. CI rebuilds its images from that layer. A local image is only
built when it is missing, so run `make docker-toolchains` after such a change; compiling
`src/network/tls_trust.cpp` fails on an image older than OpenSSL 3.5. The script's header lists
what is compiled out and why. It reads no `openssl.cnf` and loads no provider from the printer's
disk. Our own servers are verified under OpenSSL's default security level
(`src/network/tls_trust.cpp`); every other connection (cameras, a remote Moonraker, proxies) is
unverified and also accepts TLS 1.0 and SHA-1 certificates
(`patches/libhv-openssl3-old-peers.patch`).

### Build System Integration

Cross-compilation is handled by `mk/cross.mk`, which defines:

```makefile
# Set target platform (native, pi, pi32, armv7, ad5m, cc1, mips, k1, ad5x, k2, ...)
PLATFORM_TARGET ?= native

# Cross-compiler configuration
CROSS_COMPILE := arm-linux-gnueabihf-  # For AD5M
CC := $(CROSS_COMPILE)gcc
CXX := $(CROSS_COMPILE)g++

# Target-specific flags
TARGET_CFLAGS := -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard
TARGET_LDFLAGS := -lstdc++fs  # GCC 8 requires this for std::filesystem

# Display backend selection
DISPLAY_BACKEND := fbdev  # or drm, sdl
```

### Troubleshooting

**Docker not installed:**
```bash
# macOS - Option 1: Docker Desktop (GUI)
brew install --cask docker

# macOS - Option 2: Colima (lightweight, CLI-only, recommended)
brew install colima docker
colima start --cpu 4 --memory 8  # Start VM with 4 cores, 8GB RAM

# Linux
sudo apt install docker.io
sudo usermod -aG docker $USER  # Logout/login after this
```

**Colima tips (macOS):**
```bash
colima start                    # Start with defaults
colima start --cpu 4 --memory 8 # Custom resources (faster builds)
colima stop                     # Stop VM when not needed
colima status                   # Check if running
```

**Docker image build fails:**
```bash
# Rebuild with no cache
docker build --no-cache -t helixscreen/toolchain-armv7 -f docker/Dockerfile.armv7 docker/
```

**"file format not recognized" linker error:**
This means a library was built for the wrong architecture. Clean and rebuild:
```bash
rm -rf build/armv7 lib/wpa_supplicant/wpa_supplicant/*.a
make armv7-docker
```

**std::filesystem undefined references (AD5M only):**
GCC 8 requires `-lstdc++fs` for std::filesystem. This is already configured in `mk/cross.mk` for AD5M target.

### Deploying to Target

**Using make targets (recommended for Pi):**
```bash
# Full cycle: build + deploy + run on Pi
make pi-test

# Deploy only (after building)
make deploy-pi                    # Deploy binaries + assets, restart in background
make deploy-pi-fg                 # Deploy and run in foreground (debug)

# Customize target (default PI_HOST is 192.168.1.113, NOT helixpi.local — which doesn't resolve)
make deploy-pi PI_HOST=192.168.1.50 PI_USER=pi
```

A `PI_DEPLOY_DIR` other than the printer's install puts a second copy beside it. That copy
leaves the printer's user config, the rolling settings backups, Moonraker's plugin link and the
Moonraker service to the install
the host's service starts: `docs/devel/HELIXCTL.md` § "Running a fully isolated second instance".

**Using make targets for AD5M:**
```bash
# Full cycle: remote build on REMOTE_HOST + deploy + run
make ad5m-test

# Remote build only (builds on REMOTE_HOST, fetches binaries)
make remote-ad5m

# Deploy only (after building)
make deploy-ad5m                  # Deploy binaries + assets, restart in background
make deploy-ad5m-fg               # Deploy and run in foreground (debug)
make deploy-ad5m-bin              # Deploy binaries only (fast iteration)

# Customize target (mDNS may not resolve - use IP instead)
make deploy-ad5m AD5M_HOST=192.168.1.67
```

**Note:** The AD5M's mDNS (`ad5m.local`) may not resolve reliably. Use the IP address directly:
```bash
# Find your AD5M's IP from your router or the printer's network settings
AD5M_HOST=192.168.1.67 make deploy-ad5m
```

**Using make targets for the K2 series:**
```bash
make deploy-k2 K2_HOST=192.168.x.x       # Full deploy, start in background
make deploy-k2-fg K2_HOST=192.168.x.x    # Deploy and run in foreground (debug)
make deploy-k2-bin K2_HOST=192.168.x.x   # Binaries only (fast iteration)
```

`K2_HOST` has no default. The K2 targets work on stock Creality firmware (OpenWrt, procd) and on Jacobean's K2 image (systemd). They decide on the device with `K2_SYSTEMD_TEST` (`mk/cross.mk#K2_SYSTEMD_TEST`), true when systemd is running and has a `helixscreen` unit:

- Every K2 target stops the app with the shared `deploy-stop-app` step (`scripts/deploy-stop-app-remote.sh`), as `deploy-common` does for the other targets. A systemd unit is stopped through `systemctl` before anything is synced, because killing a `Restart=always` unit's process makes systemd respawn it from a half-copied `bin/`; a unit that will not stop ends the deploy with instructions.
- The OpenWrt init script, procd shim and web-server carve-out install only where systemd does not run HelixScreen.
- `k2-start` starts the app through `systemctl start helixscreen` where there is a unit, and through the installed launcher (`<deploy dir>/bin/helix-launcher.sh`) otherwise.

Details: `docs/devel/printers/CREALITY_K2_SUPPORT.md` § "Stock firmware and Jacobean's systemd image".

**Manual deployment:**
```bash
# Raspberry Pi
scp build/pi/bin/helix-screen pi@mainsailos.local:~/

# Adventurer 5M (via SSH or SD card)
scp build/armv7/bin/helix-screen root@192.168.1.x:/usr/data/
```

### Logging on Target

HelixScreen automatically detects the best logging backend:

| Platform | Default Backend | View Logs |
|----------|----------------|-----------|
| Linux + systemd | journal | `journalctl -u helixscreen -f` |
| Linux (no systemd) | syslog | `tail -f /var/log/syslog \| grep helix` |
| File fallback | rotating file | `tail -f /var/log/helix-screen.log` |

**Override via CLI:**
```bash
./helix-screen --log-dest=journal   # Force systemd journal
./helix-screen --log-dest=file --log-file=/tmp/debug.log
```

**systemd service:** The included `config/helixscreen.service` automatically logs to journal. View with:
```bash
sudo journalctl -u helixscreen -f
```

### Display Backend Selection

The build system automatically selects display backends:

| Backend | Define | Libraries | Use Case |
|---------|--------|-----------|----------|
| **SDL** | `HELIX_DISPLAY_SDL` | SDL2 | Desktop development |
| **DRM** | `HELIX_DISPLAY_DRM` | libdrm, libinput | Pi with KMS |
| **fbdev** | `HELIX_DISPLAY_FBDEV` | (none) | Embedded framebuffer |

Display backend is selected via `DISPLAY_BACKEND` in `mk/cross.mk` and controls:
- LVGL driver compilation (`lv_conf.h` conditionals)
- Display initialization in `display_backend.cpp`
- Input driver selection (SDL mouse, evdev touch, libinput)

### Pi Dual-Link Build (Compile Once, Link Twice)

Pi release builds produce two binaries: DRM (vsynced page flips via dumb buffers) and fbdev (framebuffer fallback). Instead of compiling every source file twice, the **dual-link build** compiles everything once with DRM superset defines, then links two binaries with different display libraries and link flags.

**This cuts Pi CI build time roughly in half (~40 min instead of 80+).**

```bash
# Dual-link build (produces both DRM + fbdev in one pass)
make PLATFORM_TARGET=pi-both -j       # Direct (requires toolchain)
make pi-all-docker                     # Docker (recommended)

# Individual builds still work (for development/debugging)
make PLATFORM_TARGET=pi -j            # DRM only
make PLATFORM_TARGET=pi-fbdev -j      # fbdev only
```

#### How It Works

1. **Compile phase**: All source files compile once using DRM superset defines (`-DHELIX_DISPLAY_DRM -DHELIX_DISPLAY_FBDEV`). Objects go to `build/pi/obj/`.

2. **Variant-specific compilation**:
   - The display and input files in `FBDEV_DISPLAY_API_SRCS` (`mk/pi-dual-link.mk`: the display backends, `drm_rotation_strategy.cpp`, the touch calibration files and `input_device_scanner.cpp`) → compiled into `build/pi/display-fbdev/` without DRM defines, archived as `libhelix-display-fbdev.a`
   - `crash_reporter.cpp` → compiled into `build/pi/fbdev-variant/` with `-DHELIX_BINARY_VARIANT="fbdev"`

3. **DRM link**: All objects + LVGL DRM drivers + OpenGLES objects + `-ldrm -linput -lEGL -lGLESv2 -lgbm` → `build/pi/bin/helix-screen`

4. **fbdev link**: Common objects (minus DRM drivers, OpenGLES objects, DRM display backend) + `libhelix-display-fbdev.a` + fbdev crash_reporter.o → `build/pi-fbdev/bin/helix-screen`

5. **Verification**: `verify-fbdev` automatically checks the fbdev binary has no DRM/GLES undefined symbols.

#### Build Output Layout

```
build/
  pi/
    obj/                        # ALL objects (shared between both links)
    lib/
      libhelix-display.a        # DRM display library (used by splash/watchdog too)
      libhelix-display-fbdev.a  # fbdev display library
    display-fbdev/              # fbdev display backend objects
    fbdev-variant/              # fbdev crash_reporter.o
    bin/
      helix-screen              # DRM binary
      helix-splash              # Splash (DRM only)
      helix-watchdog            # Watchdog (DRM only)
  pi-fbdev/
    bin/
      helix-screen              # fbdev binary (linked from pi/ objects)
```

#### Important Caveats for Developers

- **`#ifdef HELIX_DISPLAY_DRM` in non-display files**: The shared objects are compiled with DRM defines enabled. If you add `#ifdef HELIX_DISPLAY_DRM` to a non-display source file, that code path will execute in the fbdev binary too. Only the files in `FBDEV_DISPLAY_API_SRCS` and `crash_reporter.cpp` are recompiled for fbdev. Use runtime detection (`DisplayBackend::get_type()`) instead of compile-time guards for behavior that should differ between DRM and fbdev.
- **Adding new DRM-only sources**: If you add a new source file that references DRM/GLES symbols (e.g., `drmModeGetResources`), you must add its object to `LVGL_DRM_DRIVER_OBJS` in `mk/pi-dual-link.mk` to exclude it from the fbdev link. The `verify-fbdev` target will catch this if you forget.
- **The `pi` and `pi-both` targets share `build/pi/`**: Switching between them doesn't trigger a clean rebuild — the arch-change detection maps both to the same build directory.

#### Files

| File | Purpose |
|------|---------|
| `mk/pi-dual-link.mk` | Fbdev display lib, crash reporter variant, fbdev link rule, verify/strip targets |
| `mk/cross.mk` | `pi-both` / `pi32-both` platform target definitions |
| `mk/rules.mk` | Conditional `all` target (uses `strip-both` in dual-link mode) |

### Hot-code ordering

The armv7 binary (CC1 and AD5M, 110-128 MB boards) and the unified mips binary (K1, AD5X, Creator 5) link the code they run at idle first, in one contiguous region. Behavior is unchanged; only the order of input sections in the link differs.

**Why it matters.** The idle loop on Home touches about 3.5 MB of code spread across a 17 MB text segment. The kernel's fault-around maps the 64 kB window around every touched page, so after reclaim about 10 MB of our text stays mapped and referenced every second, and those pages win the page cache from Klipper and Moonraker. With the touched code grouped, the same idle loop keeps about 5.7 MB mapped. Measured on a CC1, steady state after `MADV_PAGEOUT` of the text plus 120 s idle:

| | Text RSS | VmRSS |
|---|---:|---:|
| Default link | 9,768 kB | 14,684 kB |
| Hot code first | 5,688 kB | 10,944 kB |

The unified mips binary (2026-12-20, 4.6 MB touched of a 36 MB segment, Home plus the flip-clock saver):

| | K1C text RSS, refault +120 s | Creator 5 Pro at MemAvailable ~25 MB: major faults per hour, Klipper / Moonraker / us | RssFile |
|---|---:|---:|---:|
| Default link | 15,124 kB | 258 / 892 / 713 | 6,656 kB |
| Hot code first | 7,160 kB | 130 / 545 / 321 | 5,424 kB |

The Creator 5 Pro figures are three 17-minute windows per build, alternated, with a hog holding MemAvailable near 25 MB; Klipper's rate halved in each adjacent pair of windows. With 135 MB available neither build faults and both keep about 33 MB of text resident.

Fresh starts look the same either way: startup maps nearly all of the text. A board with free memory never reclaims it, so order does not matter there.

**How it works.**

| Piece | What it does |
|---|---|
| `mk/hotcode/armv7.list`, `mk/hotcode/mips.list` | The hot lists, one per platform (armv7 traced on a CC1; the unified mips binary on a K1C. The mips block serves `mips`, `k1` and `ad5x`, and `creator5` builds it too, so the AD5X gets the K1C-traced order unmeasured): one input section per line, `<.text or .rodata>`, the ld input pattern, the bytes it had when traced, in placement order. Lists do not carry across architectures: the armv7 list placed 62% of its bytes in a mips link (glibc against musl members, different GCC clones) |
| `scripts/hotcode.py` | `trace-to-list` makes a list from a device trace, `gen-ld` makes the linker script, `coverage` reports how much of the list a link placed. |
| `mk/hotcode.mk` | Generates `build/<platform>/hotcode/hotcode.ld` and passes `-Wl,-T,<it> -Wl,-Map,<map>` to the main binary's link only (splash and watchdog are untouched); `HOTCODE=0` keeps only the map. A link-flags stamp (`hotcode/.link-flags`) makes the main binary relink when `HOTCODE` flips over an existing build dir |
| `HOTCODE_LIST` in `mk/cross.mk` | The platform block that names a list turns the feature on |

- **The script uses `INSERT BEFORE .text` and `INSERT BEFORE .rodata`.** bfd keeps its built-in default script, and the listed sections land in `.text.helix_hot` and `.rodata.helix_hot` ahead of it, in the same read-execute segment. bfd 2.36 (the armv7 toolchain) has no `--section-ordering-file`; this works on it and on any later binutils.
- **A stale list never breaks the link.** A pattern that matches nothing is ignored by ld, and that function is placed as before. It costs part of the saving.
- **Exact names, not addresses.** Each line is a section name (`*(.text._ZN...)`) or an archive member (`*libc.a:memcpy.o(.text)`, or musl's `*libc.a:vfprintf.lo(.text.printf_core)`). GCC's clone counters (`.isra.0`, `.constprop.1`, `.lto_priv.2`) are counted per name and are almost always 0, so they rarely move. A section-name wildcard is refused: bfd 2.36 compares each one against every input section, and a wildcard per clone took the armv7 link from 13 to 27 minutes, where exact names are hash lookups.
- **Merged string sections and linker stubs stay where the default script puts them.** Splitting a merged section would stop ld merging its duplicates.
- **Crash symbolization is unchanged.** The `.sym` and `.debug` files are taken from the binary as linked, and the hot region lies inside `__executable_start` to `_etext`, the range the crash handler checks. `__helix_hot_text_start` and `__helix_hot_text_end` mark the region in the symbol map.

**Coverage.** Each link with a list writes `build/<platform>/hotcode/coverage.txt` and prints one line: the share of the listed bytes the link placed in the hot sections, and how many patterns matched. Under 85% (`HOTCODE_WARN_BELOW`) it prints a warning, a GitHub annotation in CI, and the 20 largest sections that no longer match. It never fails a build. The release workflow uploads the file with each platform's symbols.

**Turning it off.** `make PLATFORM_TARGET=armv7 HOTCODE=0` (or `PLATFORM_TARGET=mips`) links in the default order (it still writes the link map, for a trace). To drop it for good, remove `HOTCODE_LIST` from that platform's block in `mk/cross.mk`.

**Other targets and what is not built.** Only armv7 and mips have a list; Pi and K2 have no need. gold is not used on armv7 (a different linker changes relaxation, exidx handling and the static pthread `-u` extraction), and lld cannot read GCC's LTO output. Ideas not done, by expected saving: order the string literals in `.rodata.str*` (0.5-1.0 MB), a second trace on the grouped binary to trim cold functions that share a page with hot ones, a print-time trace unioned with the idle one, `MADV_COLD` on the cold range after startup, and `MADV_RANDOM` on it.

**Refreshing the list.** Refresh when the coverage warning appears, and at each `x.y.0` release candidate:

1. Build the candidate release-style (`make PLATFORM_TARGET=armv7 HELIX_PACKAGING=1`, or `mips`) and keep `build/<platform>/hotcode/helix-screen.map` (with `HOTCODE=0` for a trace free of the old order).
2. On a lab CC1 under `device:cc1` (armv7) or the K1C under `device:k1c` (mips; the Creator 5 Pro's kernel has no pagemap), with the printer idle, run the binary with `read_ahead_kb=0` on the boot device (`scripts/hotcode-device.sh ra-set 0` before starting it). After 3-4 minutes on Home, `scripts/hotcode-device.sh trace 180 <out>` drops its text from memory and page cache, idles 180 s and writes the segment's pagemap; it prints the segment start. Put `read_ahead_kb` back. With nothing cached, fault-around has no neighbors to map, so the present pages are the touched ones. The K1's 4.4 kernel has no `process_madvise`: with `HOTCODE_PTRACE=1` the helper stops every thread under ptrace, runs `madvise(MADV_DONTNEED)` inside the app and drops the page cache before letting them go. **Never during a print**: it refuses unless Moonraker reports a `print_stats` state other than printing or paused, and it ends with `kill -CONT` on the app however it exits. Idle runs into the screensaver after 10 minutes, so trace both and OR the pagemaps (same segment start) into one dump; the mips list is three traces: Home, Home into the default flip-clock saver, the saver. The helper runs on the printer: `ssh root@<printer> 'sh -s trace 180 /tmp/pm.bin' < scripts/hotcode-device.sh`.
3. `python3 scripts/hotcode.py trace-to-list <map> <pagemap dump> <segment start> --source "<what was traced>" > mk/hotcode/<platform>.list`, then commit the list on its own.
4. To check the saving, `scripts/hotcode-device.sh refault` on each binary after 5 minutes on Home: it pages the text out and reports text RSS at +1, +8 and +120 s. The +120 s figure is the steady state.

---

## Git Worktrees

Git worktrees allow parallel development on multiple branches without switching contexts. HelixScreen uses worktrees for feature development.

### Creating a Worktree

Use `setup-worktree.sh` to create and configure worktrees with fast builds:

```bash
# Create worktree with new branch (one command does everything)
./scripts/setup-worktree.sh feature/my-feature

# Creates at .worktrees/my-feature, builds automatically
cd .worktrees/my-feature
./build/bin/helix-screen --test -vv
```

### Script Options

```bash
# Create at custom path — the second argument is a PATH, not a base branch
./scripts/setup-worktree.sh feature/foo /tmp/helixscreen-foo

# Branch from something other than the current HEAD
./scripts/setup-worktree.sh --base feature/parent feature/child

# Set up existing worktree without creating
./scripts/setup-worktree.sh --setup-only feature/i18n

# Build right after setup (off by default: the first make in the worktree builds)
./scripts/setup-worktree.sh --build feature/quick-test
```

A new branch is cut from the HEAD of **whichever tree you run the script in**,
which is not necessarily `main` — the script prints the resolved base commit so
a stale or unexpected one is visible immediately. Use `--base <ref>` to pick it
explicitly. Passing a branch name as the second argument is rejected, as is any
path inside the repo outside `.worktrees/`.

### What setup-worktree.sh Does

The script optimizes for **fast builds** by sharing artifacts from the main tree:

1. **Symlinks the shared lib/ submodules, copies the rewritten ones** — the third-party
   submodules nothing edits are symlinked (no clone/configure time). The four in
   `LIB_PRIVATE_SUBMODULES` get a private per-worktree checkout instead: `lib/helix-xml`
   because it is **ours** and CLAUDE.md says to edit it directly rather than carry a patch,
   and `lib/lvgl`, `lib/libhv` and `lib/lua` because `patches/` rewrites them and `patches/` is
   per-branch. Sharing one checkout across branches that disagree about either is
   unsatisfiable — `make reapply-patches` in one tree redefines what every other tree
   compiles, and each tree's correct action invalidates the other's
   (prestonbrown/helixscreen#1471). Each private git dir lands under
   `.git/worktrees/<name>/modules/`, `origin` stays the public GitHub remote, and because a
   real checkout is what git already expects they need no `--unlink`/`--relink`.

   The checkout is **copied from the main tree**, not cloned fresh: a fresh checkout writes
   fresh mtimes, which invalidates every cloned object built against those headers and turns
   a warm worktree cold. `cp -Rc` (clonefile on APFS, `--reflink=auto` on btrfs/xfs, a plain
   copy elsewhere) keeps the mtimes; the git dir is a `git clone --local`, which hardlinks
   the object store, so no network and no second copy of ~500 MB of packs. The pin is then
   reconciled with a `git checkout` of the commit *this* branch names, which rewrites only
   the files that actually differ. Setup ends by asserting every `lib/` submodule sits at
   this branch's pin, and refuses to build when a private one does not.
2. **Adopts the main tree's mtimes** for every byte-identical file — without this, nothing below actually saves you anything (see next section)
3. **Clones compiled libraries** — `libhv.a`, `libwpa_client.a` from main tree
4. **Symlinks tools** — `node_modules/`, `.venv/`
5. **Clones build objects** — copies `build/obj/` and `build/generated/` from the main tree (APFS clonefile on macOS costs no disk; on ext4 and other filesystems without reflinks it is a full copy of `build/obj/`, which takes real disk and time per worktree)
6. **Configures ccache for cross-worktree reuse** — so the worktree builds against the *same* ccache the main tree populated, when ccache is installed (see below)
7. **Validates architecture** — wrong-arch `.o`/`.a` files (left by a prior cross-compile) are detected and cleared so `make` rebuilds them correctly
8. **Configures git** — `.git/info/exclude` + `--skip-worktree` keep `git status` clean despite the symlinks. `--skip-worktree` covers the symlinked submodules only: on a private checkout it would hide a real change of pinned revision from `git status`, `git add` and the revision check.
9. **Reconciles patches** — `make reapply-patches` runs in the new worktree when this branch's `patches/` differs from the main tree's, or when a private submodule landed somewhere the main tree's patches do not describe. Otherwise the copy already carries them, and reapplying is not free: `build/.patches-applied` is a prerequisite of every object.

**Trade-off**: `lib/lvgl`, `lib/libhv`, `lib/lua` and `lib/helix-xml` are yours to modify in place. For any other `lib/` entry, un-symlink that specific directory first (`rm lib/<name> && cp -a $MAIN/lib/<name> lib/`) or you are editing the main tree's copy.

> **Build outputs are cloned, never symlinked.** `libhv.a` is a build *output*, so make
> rewrites it, and `cp` (the tail of `make libhv-build`) follows a symlink, writing straight into
> the main tree. A worktree build that moves the main tree's `libhv.a` mtime forward puts every
> main-tree object back on its next build. On APFS `cp -c` is a clonefile, so a private copy
> costs nothing there; on ext4 it is a full copy.

### Why worktree builds are fast

A fresh `git worktree add` stamps **every** file with the checkout mtime, so make sees the whole
tree as newer than the cloned objects: the `.d` files list `include/*.h` per object, and every
C++ object force-includes `include/lvgl_pch.h`, so one fresh header invalidates all ~1970.

Measured on a fresh worktree of an up-to-date main tree: **1945 of 1967 cloned objects
recompiled**, 396s of wall clock, for a tree where nothing had changed.

`setup-worktree.sh` fixes this by walking the checkout and, **for each file whose content is
byte-identical to the main tree's file at the same path**, adopting that file's mtime
(`scripts/sync-worktree-mtimes.py`, ~1s for the 3900-file tree). The build markers
`build/.patches-applied` and `.fonts.stamp` get the same treatment — they are prerequisites of
every object, libhv, and all 46 font objects, so stamping them `now` was on its own worth ~560
recompiles *and* was what made every fresh worktree rebuild libhv over the main tree's copy.

This is deliberately **not** blanket mtime back-dating, which is how you ship a stale build. The
invariant is that for matching content the (source, object) mtime ordering in the worktree equals
the ordering in the main tree, so make reaches the same up-to-date decision here that it reached
there, against objects cloned from there. Anything that differs — a branch with real changes, an
edit made after setup — keeps its fresh mtime and rebuilds normally:

| Scenario | Objects rebuilt |
|----------|-----------------|
| Worktree at the same commit, clean | 0 (`make test -j` = 3.2s, link only) |
| Worktree at an older commit (1 source differs) | 1 — and the binary carries the *old* code |
| Source edited after setup | 1 |
| `lv_conf.h` edited | ~1888 |

What it inherits rather than fixes: if the main tree's own build is stale, the worktree
reproduces that staleness. The object clone always had that property.

> **If a fresh worktree still takes minutes, this is almost always inherited staleness.**
> A worktree copies the main tree's objects and mtimes, so it starts as up to date as the main
> tree is and no more. When the main tree's `build/.patches-applied` is newer than its objects —
> which any `make reapply-patches` there makes true — all ~2400 objects are
> already out of date at the moment they are cloned, and the new worktree recompiles them. The
> fix is to let one tree rebuild once. Measured on one such main tree, two worktrees off the
> same commit both recompiled ~1280 objects, the symlinked one and the private-checkout one
> alike: the staleness is the main tree's, not the worktree scheme's.
>
> `lib/libhv` and `lib/lvgl` no longer add to this. They are a private checkout per worktree,
> so rebuilding libhv in one tree regenerates only that tree's `lib/libhv/include/hv/json.hpp`
> — a prerequisite of every object — instead of putting every tree's objects out of date at once.

### The ccache config the script sets

ccache is optional (it is not installed on every dev box — check with `command -v ccache`), and
with the mtime sync in place it is no longer what makes a *clean* worktree fast. Where it matters
is every build that genuinely has to recompile — after touching `lv_conf.h`, or after another tree
rebuilds libhv and re-invalidates every object (see the box above). That is the difference
between ~400s and a few tens of seconds.

> **`sloppiness` is not optional — without it ccache caches nothing here.** Every native build
> compiles with `-include include/lvgl_pch.h`, and ccache refuses to cache *any* such
> compilation unless `sloppiness` permits it. Measured on a single `-include` compile:
> `Uncacheable calls: 1/1 (100%)` before, `Cacheable calls: 1/1 (100%)` after, with the repeat
> compile hitting. This was silently true for a long time — `base_dir` and `hash_dir` were being
> set while the cache stayed empty, which is why this doc used to credit ccache for a speedup it
> was never delivering. **Both** flags are required; `pch_defines` alone still measures 0%
> cacheable. If ccache has been installed on a machine for a while, check `ccache --get-config
> sloppiness` before assuming it has been doing anything.
>
> The cost of `time_macros` is that ccache stops hashing `__DATE__`/`__TIME__`. Exactly one site
> uses them — `ui_settings_about.cpp` reads `__DATE__ + 7` for the About screen's copyright year —
> so across a New Year that screen can show the previous year until the file is next recompiled.
> Cosmetic, and the only such site in `src/`, `include/`, `lib/helix-xml/`, or the build flags.

But it only helps across worktrees if it is configured for it. The native build compiles with `-g` (debug info), and ccache's default `hash_dir=true` folds the absolute working directory into the cache key — so an object cached while building in the main tree never matches the same source compiled under `.worktrees/<name>/`. Every worktree would start stone cold.

`setup-worktree.sh` fixes this once, by writing global ccache config through `scripts/ccache-shared-config.sh apply`, which keeps a `base_dir` that already covers `$HOME` and a larger `max_size`:

| ccache setting | Set to | Why |
|----------------|--------|-----|
| `base_dir` | `$HOME` | Rewrites absolute paths under `$HOME` to relative before hashing, so main-tree and worktree paths collapse to the same key |
| `hash_dir` | `false` | Stops folding the cwd (the `-g` debug-path component) into the key |
| `sloppiness` | `pch_defines,time_macros` | Without it ccache refuses to cache any `-include include/lvgl_pch.h` compile — i.e. all of them. See the box above for the `__DATE__` tradeoff |
| `max_size` | `25G` (raised, never lowered) | The default 5 GiB thrashes once several worktrees + cross-compile caches share it, re-causing cold misses |

For the initial build `--build` runs, it also exports `CCACHE_BASEDIR` (the longest common ancestor of the main tree and the worktree, so it works even for out-of-tree paths like `/tmp/foo`), `CCACHE_NOHASHDIR=1`, and `CCACHE_SLOPPINESS`.

These are global ccache settings, so they apply to normal main-tree builds too, not just worktrees — running `setup-worktree.sh` once is enough to fix a whole machine. Worth doing on every machine you build on, including remote build hosts: an existing ccache install with `base_dir`/`hash_dir` already set can still be caching nothing if `sloppiness` was never configured.

> **Caveat:** `hash_dir=false` is global, so cached objects carry whichever `DW_AT_comp_dir` (debug source path) compiled them first. For throwaway dev worktrees this is cosmetic, but gdb inside a worktree may point at the main-tree paths. If you do serious in-worktree debugging, build that target with `CCACHE_DISABLE=1`.

Verify the cache is actually being shared after a build:

```bash
ccache -s        # "Hits" should climb sharply on the 2nd+ worktree build
ccache -p | grep -E 'base_dir|hash_dir|max_size'
```

### The third-party header ABI stamp

Our objects reach the patched LVGL, libhv and Lua headers through `-isystem`, which `-MMD` leaves
out of the `.d` files, so a patch that moves a struct member would otherwise invalidate nothing.
`mk/patches.mk` hashes those headers plus `patches/*.patch` with `cksum` into
`build/.thirdparty-abi` (a prerequisite of every compile rule) and onto every compile line as
`-DHELIX_TP_ABI=<hash>`, so ccache keys on it too. The patch step re-records the stamp after it
rewrites the headers, and both links run `check_abi_unchanged`, which fails a link whose headers
moved under it after the stamp was recorded.

The hash reads libhv's **source** headers (`lib/libhv/evpp/TcpClient.h` and so on), never the
`lib/libhv/include/hv/` copies the compiler actually resolves. Those copies are gitignored and
only libhv's own build creates them, from those same sources, before any object that includes
them compiles. Hashing them would give a cold tree (fresh clone, new worktree, test-host mirror)
one hash on its first `make` and another on its second, and the second would recompile every
object with no ccache hit. In a tree whose patches are already applied (every `setup-worktree.sh` tree, every test-host mirror), a cold tree's second `make` compiles nothing. A fresh clone that runs `make` before `make apply-patches` still compiles twice, because the first parse hashes the unpatched headers; so does the build after any patch edit.

Editing any `patches/*.patch` still rebuilds every object: `build/.patches-applied` is a
prerequisite of all of them, independent of this hash.

### Typical worktree workflow

```bash
# 1. Spin up an isolated workspace for a feature (no build; add --build for one)
./scripts/setup-worktree.sh feature/my-feature
cd .worktrees/my-feature

# 2. Iterate — XML-only changes need no rebuild (loaded at runtime + hot reload is ON by default)
./build/bin/helix-screen --test -vv
# ...C++ changes:
make -j && ./build/bin/helix-screen --test -vv

# 3. Run the relevant tests before committing
make t F='[tag]'

# 4. Commit in the worktree (it's a normal checkout on its own branch)
git add -N <new files>
git commit -m "feat(scope): ..." -- <paths>

# 5. When done, merge/push from the worktree, then tear it down (see Cleanup)
```

If a worktree already exists but its symlinks/objects drifted (e.g. after a `git submodule update` in the main tree), re-run setup in place — it's idempotent:

```bash
cd .worktrees/my-feature && ../../scripts/setup-worktree.sh --setup-only --no-build .
# (or just `../../scripts/setup-worktree.sh` with no args from inside the worktree —
#  it auto-detects the branch and path)
```

### Managing Worktrees

```bash
# List existing worktrees
git worktree list

# Example output:
# /Users/you/code/helixscreen                    abc1234 [main]
# /Users/you/code/helixscreen/.worktrees/i18n    def5678 [feature/i18n]
```

### Cleanup

```bash
./scripts/teardown-worktree.sh my-feature      # remove the worktree + its merged branch
./scripts/teardown-worktree.sh my-feature -n   # print the plan, change nothing
```

`git worktree remove` refuses these trees because of the private submodule checkouts, so
teardown is a guarded `rm -rf` plus a prune.

Every worktree shares the main repo's `.git/modules/<name>/`, and each of those gitdirs has
one `core.worktree`. `--unlink` leaves empty submodule directories that git can initialize,
which aims that shared pointer into the worktree; once the worktree is gone, `git status`
fails with "cannot chdir" in the main tree and every other worktree. `--relink`, setup and
teardown all run `scripts/lib/worktree_lib.sh#restore_shared_module_pointers`, which aims any
shared pointer resolving inside the worktree back at the main tree's copy. Private checkouts
keep their gitdirs under `.git/worktrees/<name>/modules/` and are never touched
(prestonbrown/helixscreen#1621).

---

## Build System Overview

The project uses **GNU Make** with a modular architecture:
- **Modular design**: the top-level `Makefile` plus the `mk/*.mk` modules
- **Color-coded output** for easy visual parsing
- **Verbosity control** to show/hide full compiler commands
- **Automatic dependency checking** before builds with smart canvas detection
- **Interactive installation** of missing dependencies (`make install-deps`)
- **Automatic code formatting** for C/C++ and XML files
- **Fail-fast error handling** with clear diagnostics
- **Parallel build support** with output synchronization
- **Build timing** for performance tracking

**XML stays runtime-loaded — compile-time codegen was measured and declined.** A build-time
XML-to-C component compiler was designed and measured (2026-08-08; the design doc has since
been deleted) and declined: runtime-loaded XML with hot reload won on build complexity and
iteration speed. Revisit only if startup cost on SPI-flash platforms demands it.

### Modular Makefile Structure

The build system is organized into focused modules:

| File | Purpose |
|------|---------|
| `Makefile` | Configuration, variables, platform detection, module includes |
| `mk/cross.mk` | Cross-compilation, toolchain setup, display backends |
| `mk/tests.mk` | All test targets (unit, integration, by-feature) |
| `mk/deps.mk` | Dependency checking, installation, libhv/wpa_supplicant |
| `mk/patches.mk` | LVGL patch application |
| `mk/rules.mk` | Compilation rules, linking, main build targets |
| `mk/remote.mk` | Remote deployment (Pi, AD5M) |
| `mk/fonts.mk` | Font/icon generation, Material icons |
| `mk/images.mk` | Image conversion (PNG, SVG) |
| `mk/tools.mk` | Development tool targets |
| `mk/pi-dual-link.mk` | Pi dual-link build (compile once, link DRM + fbdev) |
| `mk/watchdog.mk` | Hardware watchdog support |
| `mk/splash.mk` | Splash screen generation |
| `mk/verify.mk` | `helix-verify`, install.sh's static manifest-signature checker (`make verify`) |
| `mk/translations.mk` | Translation string generation |
| `mk/format.mk` | Code and XML formatting |
| `mk/bluetooth.mk` | Bluetooth support |
| `mk/display-lib.mk` | Display library configuration |
| `mk/egl-link.mk` | EGL presentation path linked into the Pi/x86 DRM binary |
| `mk/enable-flags.mk` | Normalizes `ENABLE_*` values to `yes`/`no` |
| `mk/implib.mk` | Lazy-loading trampolines for the display and GPU libraries |
| `mk/filaments.mk` | Filament database generation |
| `mk/build-lock.mk` | The build lock (see § "The build lock") |
| `mk/depfiles.mk` | Which goals need the generated dependency files |
| `mk/hotcode.mk` | Hot-code ordering of the armv7 and mips links |

Each module is self-contained with GPL-3 copyright headers and clear separation of concerns.

### Quick Start

```bash
# Parallel build (auto-detects CPU cores)
make -j

# Fast development build (-O0, ~2x faster compilation)
make dev

# Clean parallel build with progress/timing
make build

# Verbose mode (shows full commands)
make V=1

# Code formatting (clang-format for C/C++, xmllint for XML)
make format              # Format all files
make format-staged       # Format only staged files

# Dependency checking (comprehensive)
make check-deps

# Auto-install missing dependencies (interactive)
make install-deps

# Help (shows all targets and options)
make help

# Apply patches manually (usually automatic)
make apply-patches

# IDE/LSP support (auto-generated after builds, or manually)
make compile_commands    # Merge existing fragments (~1-2s)
```

### Build Configuration Options

The build system supports several configuration flags to customize the build:

**Verbosity Control** (default: quiet)
```bash
# Quiet mode (default) - shows progress
make -j

# Verbose mode - shows full compiler commands
make -j V=1
```

**Debug info** (`DBGLEVEL`, default 2; `TEST_DBGLEVEL`, default 1)
```bash
make test-build               # app objects at -g2, the test binary's own objects at -g1
make test-build DBGLEVEL=2    # every object at -g2, for a gdb session on a test
DBGLEVEL=0 make test-build    # every object at -g0 (CI)
```
The test binary's own objects (`tests/`, its mocks and fixtures, Catch2) are about 70% of
its link's bytes, and two thirds of those are DWARF. `-g1` keeps function names and line
tables (clang reads it as `-gline-tables-only`), so a crash or a failed assertion still
resolves to file and line; locals and types are gone. The app objects it links are the
app's own and keep `DBGLEVEL`. A `DBGLEVEL` given on the command line or in the environment
sets every object's level. Both are in the flags stamp, so a change rebuilds the objects once.

## Dependency Management

The build system includes comprehensive dependency checking and automatic installation.

### Checking Dependencies

```bash
make check-deps
```

This checks for:
- **System tools**: C/C++ compiler, cmake, make, python3, npm
- **Code formatters**: clang-format (C/C++), xmllint (XML validation/formatting)
- **Libraries**: pkg-config, OpenSSL, libnl, libusb (required on Linux: the build links `-lusb-1.0` unconditionally; optional on macOS), ALSA (Linux, warns when the headers are missing because the sound backend is then compiled out)
- **Canvas dependencies**: cairo, pango, libpng, libjpeg, librsvg (for lv_img_conv)
- **npm packages**: lv_font_conv, lv_img_conv
- **Optional libraries**: SDL2, spdlog, libhv (uses system if available, otherwise builds from submodules)
- **Git submodules**: LVGL (always built from submodule)

The checker is **platform-aware** and shows the correct install commands for:
- **macOS** (Homebrew)
- **Debian/Ubuntu** (apt)
- **Fedora/RHEL** (dnf)

### Installing Dependencies

```bash
make install-deps
```

This **interactively installs** missing dependencies:
1. Detects your platform
2. Lists packages to be installed
3. Shows the command it will run
4. Asks for confirmation before proceeding
5. Installs system packages via brew/apt/dnf
6. Runs `npm install` for lv_font_conv/lv_img_conv
7. Initializes git submodules if needed

**Smart Canvas Detection**: Uses `pkg-config` to detect exactly which canvas libraries are missing and only installs what's needed.

**Automatic Builds**: Git submodules (libhv, wpa_supplicant, spdlog) are built automatically by the main build system when missing - no manual intervention needed.

### Library Clean Targets

Individual clean targets are available for forcing rebuilds of specific libraries without a full `make clean`. This is useful when:
- Switching between native and cross-compilation
- Build flags have changed
- Debugging library-specific issues

```bash
make libhv-clean    # Clean libhv WebSocket library artifacts
make sdl2-clean     # Clean SDL2 CMake build directory ($(BUILD_DIR)/sdl2)
make lvgl-clean     # Clean LVGL compiled objects
make libnl-clean    # Clean libnl artifacts
make wpa-clean      # Clean wpa_supplicant client artifacts
make libs-clean     # Clean all library artifacts at once
```

**Thread stacks on musl targets**: musl gives every thread a 128 KiB stack unless the binary's `PT_GNU_STACK` header asks for more (musl 1.1.21 and later). The Moonraker callbacks run on such a thread, so recursion that is harmless on glibc overflows there and dies with no crash file. The unified `mips` target (K1, AD5X, Creator 5 Pro) and `k2` link with `MUSL_THREAD_STACK_LDFLAGS` (`-Wl,-z,stack-size=1048576`, defined in `mk/cross.mk`), which raises the default to 1 MiB of address space; a thread commits only the pages it touches. glibc targets size thread stacks from `RLIMIT_STACK` and ignore the flag, so they do not carry it. Check a build with `readelf -lW build/k2/bin/helix-screen | grep GNU_STACK` (the memsz reads `0x100000`). `std::regex` is kept out of app code for the same reason: libstdc++'s matcher recurses once per input character.

**Cross-Compilation Note**: When cross-compiling (e.g., `make armv7-docker`), libhv is **automatically cleaned** before each build to prevent architecture mixing. This adds ~5 seconds but ensures correct builds.

### Test Binary Link

`helix-tests` links through a response file: make's `$(file ...)` function writes the object list to `$(OBJ_DIR)/<binary>.objs` (for the plain build, `build/obj/helix-tests.objs`) and the compiler reads it as `@<that file>`. Inline, the list passes Linux's 128 KiB per-argument limit once object paths grow, as the ASAN build's do, and bash refuses the recipe with "Argument list too long".

The link also compiles in `helix_build_tree_stamp`, the output of `scripts/tree_stamp.sh` taken when the test build's make starts, before anything compiles: the HEAD commit and a hash of every file the binary is built from whose content differs from it, tracked or untracked. "Built from" is the list `scripts/test_link_sources.py` derives from the link's objects and their `.d` files (`$(OBJ_DIR)/<binary>.stamp-paths`), so an app-only source such as `src/main.cpp` never marks the binary stale. At startup the binary runs `scripts/tree_stamp.sh --paths <that list> <that commit>` from its working directory and prints `WARNING: helix-tests is stale` when the answer differs, so running `./build/bin/helix-tests` after an edit without `make test` says so instead of quietly reporting the previous build's results. Measuring against the recorded commit keeps a commit of already-built edits from reading as stale. A source saved while the build ran leaves the binary stamped with the tree as the build started, and the link dates the binary back so the next `make test` relinks it. The stamp never forces a relink by itself, and `tree_stamp.sh` never writes the index (a refresh there would take `index.lock` in a shared tree). `HELIX_TESTS_NO_STALE_CHECK=1` skips the check, and `mk/tests.mk` exports it for every run make starts. `helix-screen` carries no stamp: its link rule is shared by every cross and packaging target, and `scripts/check_link_parity.py` requires the fbdev and EGL variant links to carry every object the main link has.

### The build lock

Two makes in one tree take turns where they would collide, through exclusive flock(1) locks on files beside the tree, `.build-lock.<path, / as _>` (gitignored; `mk/build-lock.mk`, `scripts/build-lock.sh`). A container that mounts the tree locks the same files.

| Lock | Held by |
|---|---|
| one per object directory (`build/obj`, `build/obj-asan`, `build/pi/obj`, ...) | the Phase 2 make that the Phase 1 re-exec of `all` (mk/rules.mk) or of `$(TEST_BIN)` (mk/tests.mk) starts; the re-execs of the goals that compile outside those (`moonraker-inspector`, `validate-xml-constants`, `validate-xml-attrs`, the `asan-app`/`tsan-app` builds); `clean` and `clean-tests`. A dual link (`pi-both`, `pi32-both`, `x86-both`) writes the fbdev build's binary, symbols and strip, so its Phase 2 also takes that build's object directory lock (`build/<platform>-fbdev/obj`), always after its own: two makes take the pair in one order |
| one per binary (`build/bin/helix-tests`, `build/bin/helix-screen`, ...) | its link (`atomic-link`) |

A run takes no lock. Every recipe that runs a test binary (the sweeps and their case selection, `t`, the tag targets, `suite-report`, `test-order-dependence`, the sanitizer runs, `cov-run`) runs a snapshot of it, a hard link beside it, `<bin dir>/.<name>.run-<pid namespace>_<shell pid>` (`scripts/bin-snapshot.sh`; a reflink copy where a hard link fails). It stays in the binary's directory because the binary finds its data root, `libhelix-bluetooth.so` and `moonraker-plugin/install.sh` from its own path (`/proc/self/exe`; for the data root, then the path it was started by, which still names a worktree whose `build/` is a symlink), so a snapshot anywhere else would see another layout. A link writes a new file and renames it into place, so the snapshot keeps the old binary whole: a relink in the middle of a sweep never hands its later shards a different binary, and no compile or link waits on a run. The run's shell drops its snapshot when it ends; the next snapshot, and `make clean-tests`, remove those of shells that no longer run, and any older than a day, judged by the owner's record `<bin dir>/.runs/<pid namespace>_<shell pid>/` since a hard link shares the binary's times. A test that starts the binary again (`/proc/self/exe`) starts the snapshot. The app runs (`test-ui-ci`, `test-ui-pytest`, `asan-app`, `tsan-app`, `make run`) use the binary directly, under its own name. `make run` builds through a sub-make (`make all`), which holds the lock for the build alone, and starts the app with the lock's descriptors (5-8) closed, so an app left open never holds up the next make, even when `make run` itself starts under a build that holds the lock.

`make all t` builds `all` under the lock, and its Phase 2 builds `all` alone; `t` runs in the outer make after the lock is gone. `make land-gate`'s lanes overlap as before: the app lane and the C++ lane already build one after the other, and the runs take no lock.

A lock is a descriptor (one of 5-8: the jobpool daemon closes 3-9 when it starts, and jobpool uses 9 for a lock of its own), so everything make starts under it inherits it and it lasts until the last of those exits: a make killed outright still holds it through the compilers it left running. Python's subprocess closes inherited descriptors by default, so what a Python harness starts (xdist workers, the tests/ui app, mutate_diff's suite runs) never holds a lock. A make that already inherits the lock, a sub-make reaching the exec point again, passes straight through. A Phase 1 recipe that is the make's only job runs in its implicit job slot, so a make waiting there holds no jobserver token. With two locking goals at once (`make all t`, compile_commands' `make all test-build`) the second one's Phase 1 waits holding one token until the first's Phase 2 lets the lock go. A dry run (`-n`, `-q`) never waits.

A wait prints one line naming the live holders (each process with the lock, by pid and command), repeated every `HELIX_BUILD_LOCK_REPEAT` seconds (300):

```
[22:36:18] make: make t waits for .build-lock.build_obj, held by 561631 (make), 561702 (clang++) and 14 more; HELIX_BUILD_LOCK_TIMEOUT=<s> gives up, HELIX_BUILD_LOCK=0 skips it
```

`HELIX_BUILD_LOCK_TIMEOUT=<seconds>` fails the wait, `HELIX_BUILD_LOCK=0` turns the lock off, and without flock(1), without `/proc/<pid>/fd` (macOS, bash 3.2), or with a lock file this user cannot open (left by a root build) a build warns once and runs unlocked.

What the lock covers, and what it does not:

| Covered | Not covered |
|---|---|
| the Phase 2 build of each object directory | `compile-prereqs` (the commit hook and the land gate's `no-mocks` step reach it; it builds libhv and writes stamps unlocked, as before) |
| every link | an object named as the goal (`make build/obj/src/x.o`) |
| the XML tools and the sanitizer app builds | anything started from Python, which never inherits the lock |
| `clean`, `clean-tests` | the order of `make all install`, `strip` or `symbols`, which is make's own as before |
| runs, through snapshots rather than the lock | `make clean` under a running sweep: it removes `build/` and the snapshots in it |

### What a landing gate runs

`make land-gate` runs what a change can reach (#2004). The full C++ suite and every bats
file run nightly, on every push to main and at a release, so a landing does not repeat
them. `scripts/gate_select.py plan` reads the paths that differ from the merge-base and
prints one verdict per step above the lanes: `run`, `select` (a narrower run), `full` (a
safety valve fired) or `skip`. A skipped step's row reads `SKIP` with its reason and counts
as a pass. `HELIX_GATE_FULL=1` and a `release/*` or `release-prep/*` branch run everything; the release
procedure sets it.

The C++ selection comes from the build's dependency files. After the test build, the sweep
(`make unit-sweep TEST_SELECT_CHANGED=<paths>`, and `make test-slow` the same way) asks
`gate_select.py cxx` which test units list a changed header or source in their `.d`, which
include a header a changed `.cpp` implements, which name a changed data file
(`ui_xml/`, `assets/`, `tests/fixtures/`), and which include the header of the code
that loads a changed data file (`printer_database.json` counts as a change to
`printer_detector.h`); it writes their cases as a Catch2 `--input-file`
under `build/test-select/` and shards them, one shard per case up to `NPROCS`. The rule,
its blind spot (a test that reaches a `.cpp` only through another class) and its valves
are in the script's header. The valves run the whole suite: a change to the build
(`Makefile`, `mk/`, `lv_conf.h`, `patches/`, `lib/`, the build steps the test link
compiles), the test harness (`tests/*.cpp`), more than 200 changed paths, or a selection
over half of the test units, which is where a core header most of them include lands. The
selector follows no callers, so a break a test reaches only through another class reds
main instead: build.yml runs the whole C++ suite on every push to main, the backstop.

`ui` runs when an app input changed, and then only some `tests/ui` files (`make test-ui-ci
UI_TESTS=<files>`): five smoke files always (boot, XML expressions, navigation, text,
state), a changed file, a file one of whose `UI_TRIGGERS` paths changed (the components,
sources and data behind its screens; a header counts as its same-stem sources), and a file
naming a changed component. Every file runs for a change to the ui harness
(`tests/ui/conftest.py`, `tests/ui/helix/`), `ui_xml/globals.xml`, the UI framework at the
top of `src/ui/` and the theme, the app's startup, navigation and ctl server, a mock
(`src/mock/`, any `*mock*` source or header), fonts, the build, a building block most
components use (`icon`, `header_bar`, `ui_button`), or a pick of more than three quarters of
the files. A new `tests/ui` file with screens of its own wants a `UI_TRIGGERS` row in
`scripts/gate_select.py`; without one it runs only when it changes, when the change names its
components, or under a valve. build.yml runs the whole slice on every push to main.

The other steps go by path: `runtime-cost` (`PERFORMANCE.md` § "The landing gate") and
`ui` run when the app, a screen or an asset changed, `package-size` (§ "Package size") runs when something a package
carries changed, `no-mocks` runs when an app input changed, `packaging-link` (the
release configuration's link, `HELIX_PACKAGING=1` in `build/packaging-link`, which drops
`src/remote/`; it then judges the size of the program it linked) when a source or build-system
path did, `plugin`
when `moonraker-plugin/` did, `python` whole for `scripts/` and the data it reads and only
its C++-reading files for a change to `src/` or `include/`. No step compiles the ESP32
firmware: CI's `esp32-build` job (`.github/workflows/esp32-build.yml`) is the ESP32 check.
bats runs with `BATS_GATE=1` (`scripts/bats_select.py --gate`): a change confined to the
app's C++ and XML, the C++ and pytest suites and docs runs a product file only when the
file names a changed path or drives the built app. A docs-only change builds nothing and
runs the quality gates whose `QC_TRIGGER` its paths match, plus the untriggered ones (`HELIX_QC_CHANGED_FROM`); a tests-only change runs its tests and the
quality sweep.

### Package size

`scripts/package_size.py` (#2464) keeps the packages from growing without anyone deciding to
accept it. The limits are one file, `scripts/package_size_limits.tsv`:

- **Growth.** One landing may add 64 KB to a package unremarked. Up to 256 KB is a warning. Past
  that it fails, unless commits since the last kept numbers allow it with
  `Package-size: +400 KB, <reason>`. The amounts add up, and growth above their sum still fails;
  the failure prints the line to paste. The ESP32 image's `Size:` line does not count here. The
  report names what grew, on which packages, and the largest files behind it.
- **No package, no pass.** A platform with a `files/` row and no zip is an error, and so is a
  GitHub run with no kept number to compare with. For the first run ever, set the repository
  variable `GROWTH_GATE_FIRST_RUN` to `true`; delete it once main has kept its numbers.
- **Ceilings**, one per package. No reason passes one. Only Preston raises or adds a row, in a commit with
  `Package-size-ceiling: approved by Preston, <reason>`. A row more than 3 MB above its package is
  reported. Lowering needs no approval.

| Where | What it judges |
|---|---|
| `make land-gate`, step `package-size` | Every Linux package without its program: `make package-files`, which is the release's own `release-package` with the compiled half left out. About 30 seconds; the first run after a picture changed renders them, about a minute more |
| `make land-gate`, step `packaging-link` | Code and data of the release-flag program it links, against this machine's own earlier number for the same compiler |
| `package-size.yml`, on `main` and `train/**` | The same packages plus the APK's assets, as Gradle stages them |
| `build.yml`, job `program-size`, on `main` | Code and data of the program Build links on Ubuntu |
| `release.yml` | The real zips, APKs and AAB, before the draft release and the R2 upload |

What each misses: neither program is a device's. Both are x86-64, and GitHub's has the mocks and
the ctl server in, so they show growth and not a board's size. `make armv7-docker` output can be
compared by hand (`size build/armv7/bin/helix-screen`). A device program is judged at a release,
inside its package.

A green run on `main` keeps its numbers in git notes on the commit (`refs/notes/package-size`),
which never expire. They are the next run's baseline and the trend:

```bash
scripts/package_size.py files                      # judge this tree
scripts/package_size.py trend                      # what each landing left the packages at
scripts/package_size.py trend files/pi "files/pi/unit pictures"
scripts/package_size.py release releases/          # judge finished packages
```

The weekly ratchet report prints the trend too.

**After a cleanup, lower every ceiling with one command** and commit the limits file:

```bash
ANDROID_HOME=<sdk> scripts/package_size.py lower   # name releases/ too when it holds real packages
```

It measures this tree and brings each row down to its size plus 1 MB. It never raises one.
Without `ANDROID_HOME` it leaves Android's rows alone and says so. A `package/` row with no
finished package named goes down by what its files lost, so it keeps the program size it was
set with; a `program/` row comes from the newest kept number.

`scripts/growth_gate.py` holds what this gate shares with the other growth gates: the kept
numbers, the search for the baseline, the limits file and the reason lines.

### Test Harness

The dependency system includes a comprehensive test suite:

```bash
./tests/test_deps.sh
```

It covers dependency detection, platform-specific commands, and auto-installation workflow.

### Build Options

- **`V=1`** - Verbose mode: shows full compiler commands instead of short `[CC]`/`[CXX]` tags
- **`OPT=0|1|2`** - Optimization level (default: 2). Use `OPT=0` for fastest compilation, `OPT=2` for release. `make dev` is shorthand for `OPT=0 -j`.
- **`JOBS=N`** - Set parallel job count (default: `scripts/helix-claim jobs`, see Parallel Compilation)
- **`NO_COLOR=1`** - Disable colored output (useful for CI/CD)
- **`-j<N>`** - Run N jobs; without it, plain `make` picks its own (see Parallel Compilation)

### Build Output

The build system uses color-coded tags:

- **`[CC]`** (cyan) - Compiling C sources (LVGL)
- **`[CXX]`** (blue) - Compiling C++ sources (app code)
- **`[FONT]`** (green) - Compiling font assets
- **`[ICON]`** (green) - Compiling icon assets
- **`[LD]`** (magenta) - Linking binary
- **`✓`** (green) - Success messages
- **`✗`** (red) - Error messages
- **`⚠`** (yellow) - Warning messages

### Error Handling

When compilation fails, the build system:
1. Shows the failed file with a red `✗` marker
2. Displays the full compiler command for debugging
3. Exits immediately (fail-fast behavior)

Example:
```
[CXX] src/ui_panel_home.cpp
✗ Compilation failed: src/ui_panel_home.cpp
Command: clang++ -std=c++17 -Wall -Wextra -O2 -g -I. -Iinclude ...
```

## Code Formatting

The build system includes automatic code formatting for C/C++ and XML files, integrated with pre-commit hooks.

### Formatters

- **clang-format** - Formats C, C++, and Objective-C files according to `.clang-format` config
- **xmllint** - Formats and validates XML layout files with consistent indentation

### Configuration

**`.clang-format`** (LLVM-based with project customizations):
- **Indentation**: 4 spaces, no tabs
- **Line length**: 100 characters
- **Braces**: K&R style (same line)
- **Pointers**: Left-aligned (`int* ptr`)
- **Includes**: Auto-sorted with grouping (project → external → system)

### Formatting Commands

```bash
# Format all C/C++ and XML files
make format

# Format only staged files (useful before commit)
make format-staged

# Check formatting without modifying files
./scripts/quality-checks.sh
```

### Pre-commit Integration

Formatting is automatically checked by the pre-commit hook (`.githooks/pre-commit`, enabled by `make setup`), which calls `scripts/quality-checks.sh --staged-only`:

1. **Resolves the pinned formatter**: the `clang-format` wheel pinned in `requirements.txt`, installed into `.venv` by `make venv-setup` (`scripts/qc/phase2.sh#qc_resolve_clang_format`). Nothing on `PATH` is consulted, and a tree without the wheel cannot commit C++ until it runs `make venv-setup` - one formatter everywhere is what keeps files from ping-ponging between machines
2. **Checks staged files** with it and auto-formats the ones that need it
3. **Prevents commit** if a formatted file could not be re-staged (partially staged hunks)
4. **Full sweeps (pre-push, CI) fail** on any unformatted file outside `CLANG_FORMAT_BASELINE`, the list of files that predate the gate; an entry leaves the list once the file is auto-formatted on its next staging

After the commit, `.githooks/post-commit` runs `.githooks/lib/sync-index-to-head.sh`.
`git commit -- <paths>` commits from a temporary index, so a file the hook
reformatted lands formatted in HEAD and on disk while the real index keeps the
pre-format blob, and `git status` reads `MM`. For each committed path whose working
tree equals HEAD but whose index entry does not, the step points the entry at HEAD's
own blob. It never hashes the working tree, so nothing that is not already committed
reaches the index.

To bypass (not recommended):
```bash
git commit --no-verify
```

### What a commit runs, and what waits for a full sweep

Every gate has a tier in `scripts/quality-checks.sh`, and the sweep refuses to start on a
gate without one:

| Tier | List | Runs |
|------|------|------|
| Per-file | `QC_PER_FILE` | at a commit (`--staged-only`), each on the staged content as the commit will hold it and behind its `QC_TRIGGER_qc_<gate>`; and in every full sweep |
| Whole-tree | `QC_WHOLE_TREE` | in every full sweep only: a push to `main`, `release/*` or a tag, `make land-gate`, CI |

A gate belongs in the per-file tier when it judges each staged file on its own: formatting,
copyright headers, whitespace, XML well-formedness, the pattern rules that read one file, the
XML rules. One that needs other files to decide, a tree walk, a generated list, a ratchet's
baseline or a built tool, is whole-tree. The whole-tree gates that used to run at a commit
when their inputs were staged (`qc_toolhead_census`,
`qc_xml_linter` with `qc_xml_tools`, the
translation gates, `qc_cjk_fonts` among them) now first run at a push to `main`. The design
ratchets stay at a commit: their warning has to meet the author while the commit body is
being written.

At a commit the driver writes the staged files' content from the index to a scratch directory
and the per-file gates read them there (`qc_read_path`, `scripts/qc/_lib.sh`), so a file edited
after staging, or partly staged, is judged as it will be committed. A repair (clang-format, the
XML formatter) formats that staged copy and makes it the index's version; the working file gets
the result only where it holds nothing unstaged.

A commit compiles nothing: whoever commits a source has just built or syntax-checked it,
and `make land-gate` builds everything once per batch. `HELIX_QC_ALL_AT_COMMIT=1` runs the
whole-tree gates at commit too, each still behind its path trigger, and
syntax-checks the staged sources and one includer per staged header; `HELIX_QC_FULL_BUILD=1`
builds the app instead.
`scripts/qc_timing.py --staged-only` shows where a commit's time went.

Three committed files are generated from files a commit can edit. A stale one found first
at the land gate costs a red gate and one more commit at the end of the batch, so the
commit that touches the inputs refreshes or judges each:

| Artifact | At a commit | Cost |
|---|---|---|
| `tools/xml-linter/schema/schema.json` | `qc_xml_schema` runs `make regen-xml-schema` and stages the snapshot when the staged diff adds or removes one of its inputs: a const definition in the XML, a C++ registration, or a path the extractor reads. The lint that reads the snapshot, `qc_xml_linter`, is the full sweep's | about 2 s, of which make's startup is 1.6 s, in parallel with the other gates, and only on a commit that touches an input |
| `src/generated/theme_token_table.cpp` | `qc_theme_artifacts` renders the table from the staged tokens and the hook stages it | 0.1 s |
| `tests/fixtures/theme_const_golden.txt` | judged, never written: only the test binary can produce it, so a change that provably invalidates it fails the commit with the command | the same 0.1 s |

Both gates stage through `qc_index_write` (`scripts/qc/_lib.sh`), which tries an index write again while git holds its `index.lock`, so a commit that wakes both, a token edit does, stages both.

A commit does not refresh the CJK font bake (`qc_cjk_fonts`: the rebake takes minutes) or
the translation packs (`qc_translation_packs_fresh`: a 3 s check). Both run in every full
sweep.

### Pre-push Integration

`.githooks/pre-push` runs the **full, ungated** sweep - every gate, not just the
per-file ones a commit ran - because a commit can pass `--staged-only` while
breaking a repo-wide invariant that mode never ran. A push that only updates work
branches runs no sweep: patch drift alone, the whole-tree gates left to
`make land-gate` and CI (`HELIX_PREPUSH_FULL=1` sweeps a work branch).

It sweeps **the commit being pushed, not the working tree.** `quality-checks.sh`
reads file content off disk (CI mode walks `src/` and `include/` with `find`), so
sweeping a dirty tree gives the wrong answer in both directions: in-flight edits
fail a push whose commits are fine, and an uncommitted fix turns the sweep green
over committed code that CI will then reject. With parallel sessions and
worktrees sharing one checkout, a dirty tree is the normal case.

- **Tree matches the pushed commit** - the sweep runs in place, as it always did.
- **Tree differs** - the commit is checked out into a throwaway worktree and swept
  there. `.venv`, `node_modules` and `build/bin` are shared by symlink, as are the
  `lib/` submodules (patch-drift and the doc-reference gate resolve against the
  filesystem, so an empty `lib/` reads as mass breakage).

`build/` is deliberately **not** shared wholesale: the throwaway checkout must never write
into the real tree's caches.

- **The pushed commit passed `make land-gate`** (its stamp, `.githooks/lib/land-gate-stamp.sh`)
  - the quality sweep and its clang/GCC divergence gate are skipped: the gate ran them on that
  commit, so only patch drift runs, in seconds, with no throwaway worktree. Patch drift
  always runs: it describes this tree's `lib/`, not the commit.
  `HELIX_PREPUSH_FULL=1` runs everything anyway.

No push compiles the ESP32 firmware: CI's `esp32-build` job is the ESP32 check.

Escape hatches: `HELIX_PREPUSH_IN_PLACE=1` forces the old in-place sweep, and
`git push --no-verify` skips the hook. Expect CI to find whatever you skipped.

### Count ratchets warn; the design ratchets ask for a better design

No count ratchet fails a commit, a push, `make land-gate` or CI (#2004), and a count under
its baseline passes at every stage (`ratchet.under_baseline`). There are two kinds.

**Bookkeeping:** C++ test lines, TestAccess and friend counts, C++ files over the line cap
(`check_growth_ratchets.FILE_CAP`), hardcoded pixels (`check_hardcoded_pixels.py`) and
unreferenced callbacks (`check_orphan_callbacks.py`). The first four print nothing at commit
or at the gate and need no grant line; the last two warn through `qc_ratchet_verdict`
(`scripts/qc/_lib.sh`, exit 3 = `ratchet.WARN_EXIT`).

**Design:** namespace, layering, vendor branches, hand-rolled swatches, imperative UI,
orphan subjects, overlay boilerplate, raw widget pointers, LVGL 9.6 names, work markers,
comment SHAs and the AmsBackend virtual count. `qc_design_ratchets` runs `scripts/design_ratchets.py` at commit (the staged
lines) and at every full sweep (the fork point onward). For each rule a change grows it
prints a block naming the rule, why it exists, its doc and each new `file:line`, and the
driver repeats the blocks beside the final verdict. A site counts only when it sits on a
line the change adds, so old debt in a touched file stays quiet. The warning asks for the
better design first; when there is none, the commit body says why with a line
`Ratchet: <rule>: <reason>`, which the next gate run shows beside the block.

`scripts/ratchet_report.py` prints every count against a week ago and its baseline, and
lists each new design site in the window with the commit that wrote it (`git blame` at HEAD)
and the reason that commit stated, weekly in `.github/workflows/ratchet-report.yml`.

Global access, active instance and the bans in `check_growth_ratchets.py`, and an
unregistered or duplicate callback, still fail.

### Generated files on a merge

`ui_xml/translations/*.xml` and `assets/fonts/cjk/**` are generated from
`translations/*.yml`, so `.gitattributes` merges them with the `helix-generated` driver,
which keeps this side's copy instead of conflicting (`make` and `make setup` configure it
in the clone). No hook regenerates or commits anything. Two gates hold the result to the
YAML instead:

- `qc_translation_packs_fresh` (`scripts/check_translation_packs_fresh.py`, about 2 s)
  regenerates the packs from the index's YAML and generator into a scratch directory, never
  the working tree, and fails a pack that differs, is missing or no locale generates. It
  runs at a push to `main`, `release/*` or a tag, in `make land-gate` and in CI,
  and `.githooks/pre-merge-commit` runs it on a clean merge, which then stops before its
  commit with the fix: `make translations && git add ui_xml/translations && git commit`. A
  rebase or cherry-pick that kept one side's packs fails it at the next push the
  same way.
- The compact translation packs (`ui_xml/translations/*.hxtr`) are not committed: `make`
  writes them from the XML, and packages carry them in place of the XML
  (`docs/devel/TRANSLATION_SYSTEM.md` § "Compact packs").
- `qc_cjk_fonts` fails a CJK bake that lacks a glyph the strings use: `make
  regen-text-fonts`, then commit `assets/fonts/cjk/`. A merge commit passes it with a
  warning, since the bake takes minutes; the push to main, `make land-gate` and CI fail
  it.

### Quality Checks

The `scripts/quality-checks.sh` script runs multiple checks:
- **Code formatting** (clang-format)
- **XML formatting** (xmllint)
- **XML validation** (xmllint --noout)
- **Copyright headers** (GPL v3 SPDX identifiers)
- **Merge conflict markers**
- **Trailing whitespace**
- **Build verification** (pre-commit only, under `HELIX_QC_ALL_AT_COMMIT=1` or `HELIX_QC_FULL_BUILD=1`)

Used by all three:
- **Pre-commit hook** (the per-file gates, on the staged content)
- **Pre-push hook** (every gate, against the commit being pushed; work branches: patch drift only)
- **CI/CD** (every gate, all files)

## Automatic Patch Application

The build system automatically applies patches to git submodules before compilation.

### How It Works

1. **Patch Storage**: All submodule patches are stored in `patches/` (in the repository root)
2. **Auto-Detection**: Makefile checks if patches are already applied before each build
3. **Idempotent**: Safe to run multiple times - patches are only applied once
4. **Transparent**: No manual intervention needed for normal development

### Patch: LVGL SDL Window Position

**File**: `patches/lvgl_sdl_window.patch`

**Purpose**: Adds multi-display support to LVGL 9's SDL driver by reading environment variables.

**Environment Variables**:
- `HELIX_SDL_DISPLAY` - Display number (0, 1, 2...) to center window on
- `HELIX_SDL_XPOS` - X coordinate for exact window position
- `HELIX_SDL_YPOS` - Y coordinate for exact window position

**Application Logic** (in `mk/patches.mk`):
```makefile
	$(Q)$(APPLY_PATCH) $(LVGL_DIR) $(PATCH_DIR)/lvgl_sdl_window.patch "LVGL SDL window patch"
```

`$(APPLY_PATCH)` is `scripts/apply_submodule_patch.sh`, which owns a three-way
verdict for every patch: apply it, recognize it as already applied (reverse
check), or report that it matches no reachable state of the submodule.

**Building from a source tarball.** A submodule that is not its own git checkout
(no `.git`, as a distribution package unpacks it) is patched too, with the same
verdict. `scripts/own_git_dir.sh` decides whether a directory is its own checkout;
when it is not, the helper runs `git apply` inside the directory with repository
discovery stopped there, so an enclosing repository cannot claim the paths and
skip them, and falls back to GNU `patch -p1 --fuzz=0` when git is not installed.
Such a tree has no drift stamp (there is no git dir to keep it in), never takes the
from-clean fatal, and `make reset-patches` leaves it alone with a warning:
re-extract the source to reset it.

**Status Messages**:
- `✓ <label> applied` - Patch was applied during this build
- `✓ <label> already applied` - Reverse check recognized it; the tree keeps it
- `✓ <label> already applied (marker present; sibling patches moved the context git compares)` - Neither check passes, but the marker table confirms the patch's effect is in the checkout; the routine case on shared files
- `⚠ <label>: its marker is absent from the checkout - the patch's effect is missing` - Neither check passes and the marker is gone; run `make reapply-patches`
- `⚠ <label> is not verifiable in place` - Neither check passes and the marker table has no row for the patch, so the verdict stays hedged; run `make reapply-patches` to judge from clean
- `⚠ <submodule> is not pristine, so this run cannot judge patches from clean` - `HELIX_PATCHES_FROM_CLEAN=1` was set but the submodule already carries changes (the state `make clean` leaves), so the fatal verdict is not available and every patch is judged in place; run `make reapply-patches` to reset and judge from clean
- `✗ <label> does not apply to a clean checkout` - The patch and the submodule disagree, on a run verified to have started from pristine submodules; regenerate the patch
- `✗ <patch> ... Its marker is missing from <file>` - One of the patch's distinctive lines (there is one per file it touches) is absent from the checkout, so the build stops before compiling against unpatched code; run `make reapply-patches`. The marker check is a text search that needs no git, so it also fires in docker builds rsynced from worktrees. Companion messages name a changed patch file (`make regen-patch-markers`) and a wired stanza with no marker row.

### Adding New Patches

To add a new submodule patch:

1. **Make changes** in the submodule directory
2. **Generate patch** — scope the diff to the files you touched, or you will capture every
   other patch that is currently applied:
   ```bash
   cd lib/lvgl
   git diff src/path/to/file.c > ../../patches/my-new-patch.patch
   ```
   If more than one patch touches that file, even a scoped diff folds the others in. Many
   files are shared. Check with
   `grep -l "diff --git a/<path>" patches/*.patch` and use the pristine-file method in
   `patches/README.md` § "Regenerating a patch whose file is shared".
3. **Update Makefile** to apply the patch in the `apply-patches` target, as one helper
   stanza beside the others:
   ```make
   $(Q)$(APPLY_PATCH) $(LVGL_DIR) $(PATCH_DIR)/my-new-patch.patch "My new patch" "Without it <consequence>"
   ```
   The note is optional and names the runtime consequence of building without the patch;
   the marker check prints it when the patch goes missing.
4. **Regenerate the marker table** with `make regen-patch-markers` (it reapplies from
   clean first, then rederives `mk/patch-markers.tsv`). Until you do, the build fails
   naming the new patch — a wired stanza without a marker row is a coverage gap, not a
   state the check tolerates.
5. **Document** in `patches/README.md`

### Patch Gotchas (hard-won)

The libhv DNS resolver fallback patch has three traps. The first two make the
patch silently miss the binary (on the AD5M, on-machine update checks fail with
"Connection failed"); the third breaks a pristine parallel build. All three are
regression-tested in `tests/shell/test_libhv_dns_resolver_patch.bats`.

1. **Guard on the actual change, not on a side effect.** A patch that adds NEW
   files *and* edits an existing one must not gate re-application on the new
   file's existence. A submodule reset reverts the tracked `base/hsocket.c`
   (the wiring) but leaves an untracked `dns_resolv.c` orphaned, so a
   file-existence guard declares "already applied" and never re-wires
   `hsocket.c` — the resolver compiles but is **never called**. Both layers in
   `mk/patches.mk` answer this now: every stanza routes through the
   `$(APPLY_PATCH)` verdict helper (which resets nothing and never assumes),
   and `mk/patch-markers.tsv` fails the build when a distinctive line the
   patch adds is absent from any file it edits — on every build, docker trees
   included.

2. **A patched file compiled into a static `.a` must invalidate that `.a`.**
   `$(LIBHV_LIB)` (build/<plat>/lib/libhv.a) originally had **no
   prerequisites** → built once, never rebuilt when a patch changed the libhv
   source. Because the resolver *call site* lives only in `hsocket.c` (→ inside
   `libhv.a`) while `dns_resolv.c` is compiled separately into the app, a stale
   archive kept a pristine `hsocket.o` (pure `getaddrinfo` → `EAI_SYSTEM` /
   `ret=-11` on static glibc) across every rebuild. **This is dev-only** — a
   fresh CI build has no `libhv.a` yet — but the fix is to depend on the stamp:
   ```make
   $(LIBHV_LIB): $(PATCHES_STAMP)
   ```
   When in doubt, `rm build/<plat>/lib/libhv.a` (`libhv-asan.a`/`libhv-tsan.a`
   for a native sanitizer build) to force a clean archive, and
   confirm a patch's marker actually made it in: `strings <binary> | grep <sym>`.

3. **A file a patch creates needs a producer rule in every build flavour.** The
   patch creates `base/dns_resolv.c`, which the cross app build and the native
   test build (`test_dns_resolver`) both compile. On a pristine tree the file
   does not exist when make reads the graph, so without
   ```make
   $(LIBHV_DIR)/base/dns_resolv.c: $(PATCHES_STAMP)
   ```
   a `-j` build fails with "No rule to make target 'lib/libhv/base/dns_resolv.c'".
   The rule sits in `mk/rules.mk` outside any cross-only conditional; the case
   "dns_resolv.c depends on the patch stamp in a native build" pins it by
   reading the make database with `CROSS_COMPILE` empty (#1411).

## Multi-Display Support (macOS)

The desktop (SDL) build can open its window on a chosen monitor or at a chosen position.

### Command Line Arguments

```bash
# Display-based positioning (centered)
./build/bin/helix-screen --display 0    # Main display
./build/bin/helix-screen --display 1    # Secondary display
./build/bin/helix-screen -d 2           # Third display (short form)

# Exact pixel coordinates
./build/bin/helix-screen --x-pos 100 --y-pos 200
./build/bin/helix-screen -x 1500 -y 500   # Both needed; each 0 to 10000

# Combined with other options
./build/bin/helix-screen -d 1 -s small --skip-splash
```

### Implementation Details

**Flow**:
1. `src/application/cli_args.cpp` parses the command line arguments
2. `src/application/application_display.cpp` sets environment variables before the display starts:
   ```cpp
   setenv("HELIX_SDL_DISPLAY", "1", 1);  // For --display 1
   // or
   setenv("HELIX_SDL_XPOS", "100", 1);   // For --x-pos 100
   setenv("HELIX_SDL_YPOS", "200", 1);   // For --y-pos 200
   ```
3. LVGL SDL driver reads environment variables during window creation
4. Uses `SDL_GetDisplayBounds()` to query display geometry
5. Calculates center position: `display_x + (display_w - window_w) / 2`
6. Calls `SDL_SetWindowPosition()` after window creation (fixes macOS quirks)

**Source Files**:
- `src/application/cli_args.cpp` - Argument parsing
- `src/application/application_display.cpp` - Environment setup
- `lvgl/src/drivers/sdl/lv_sdl_window.c` - Window positioning logic (patch)

### Screenshot Script Integration

The `scripts/screenshot.sh` script automatically uses display positioning:

```bash
# Default: display 0 under Wayland, otherwise display 1
./scripts/screenshot.sh helix-screen output-name panel

# Override display
HELIX_SCREENSHOT_DISPLAY=0 ./scripts/screenshot.sh helix-screen output panel
```

## Parallel Compilation

Plain `make` (or `make -j`) picks its own `-j`, so there is no need to pass one.
The answer comes from `scripts/helix-claim jobs`:

| Box | `-j` |
|-----|------|
| No jobpool (CI, a Mac, a fresh clone) | the cores (`nproc`, or `sysctl -n hw.ncpu` on macOS), capped at one job per GB of `MemAvailable` where `/proc/meminfo` exists, never below 2 |
| jobpool installed | the shared pool (below); the Makefile never reads `JOBS` |

The two-phase re-invoke that applies `JOBS` lives in `mk/rules.mk` `all:` and
`mk/tests.mk` `$(TEST_BIN)`; it is skipped whenever `MAKEFLAGS` already carries a
jobserver. An explicit `make -jN` or `make JOBS=N` passes through untouched.
`scripts/helix-claim jobs -v` prints the decision and what it was made from.

**`helix-claim jobs` is make's `-j` and nothing else's.** With a pool live it is
the whole pool, which is right for a make (it draws its jobs from the pool) and
wrong for anything else: `docker run --cpus $(scripts/helix-claim jobs)`,
`ninja -j$(...)` or `parallel -j$(...)` runs that many jobs on top of every build
on the box. Work outside make sizes itself with
`scripts/helix-claim hold [--min M] -- CMD`, which exports `JOBPOOL_SLOTS`, and a
container goes through `scripts/pool-docker.sh`. Called outside a make while a
pool is live, `jobs` says so on stderr (stdout stays the bare number), and the
resource advisor names a runner sized from it.

The same number sizes the unit sweep (3 shards per slot, `SHARD_CONCURRENCY`
overrides) and the commit hook's build under `HELIX_QC_FULL_BUILD=1` (`qc_build_jobs` in
`scripts/qc/_lib.sh`,
`HELIX_QC_JOBS` overrides). The build uses `--output-sync=target`, so parallel
output does not interleave.

### Optional: one build pool per machine (jobpool)

jobpool is a machine-wide GNU make jobserver: a small daemon owns a FIFO of
tokens sized from the cores and available memory, and every build that joins
draws its jobs from it. Two sessions building on one box then share the cores
instead of each taking all of them, and a tree that is linking or running tests
holds no tokens, so its share flows to whoever is compiling. It is not a
dependency: nothing in the build requires it, and without it everything above
holds as written.

This project's own build machines (the maintainer's desktop and its test host)
have it installed. The repo is `~/Code/Tools/jobpool` there; its README covers
install, configuration and macOS.

Where it is installed:

- `make` on `PATH` is jobpool's shim. Every top-level make joins the pool, and
  the shim strips any `-j` from the command line, because GNU make leaves an
  inherited jobserver when it sees one.
- `jobpool status` shows the target, free tokens and consumers.
- `JOBPOOL=0 make ...` bypasses the pool for one run. `helix-claim jobs` honours
  the same switch.
- `helix-claim jobs` reports the pool's size while the daemon is live, so the
  sweep, the commit hook and the resource advisor read the machine budget. It
  asks `jobpool target`, which takes no lock and moves no tokens; only
  `jobs -v` reads `jobpool status` for the free count.
- The unit sweep runs its shards three to a pool token (`jobpool with-token`
  around each batch of three), so every sweep on the box together stays within
  three shards per token.
- Runners that size themselves rather than join a jobserver hold their share
  through `scripts/helix-claim hold [-n N] -- CMD`, which exports
  `JOBPOOL_SLOTS` (`jobpool hold`; without jobpool, `-n` or the cores). The
  helix-xml test build runs its `cmake --build -j` from it. `make test-shell`
  asks for `--grow FILE` too, which a jobpool that has it keeps at the live slot
  count while the suite runs; bats is handed `scripts/parallel-jobs-file.sh` as
  its parallel, which gives GNU parallel that file (re-read about once a second)
  in place of the number bats insists on. Without it the suite runs at the
  start-time `JOBPOOL_SLOTS`. With no GNU parallel installed at all,
  `make test-shell` stops with the install line rather than run the files one
  after another, which takes most of an hour; `BATS_ALLOW_SERIAL=1` runs them
  serially anyway, except under `BATS_REQUIRED=1` (land-gate and CI).
  `make test-python` runs `tests/python` as that many pytest-xdist workers
  (`hold -n 8 --fallback 4`; `--fallback` is `JOBPOOL_SLOTS` with no pool or
  under `JOBPOOL=0`). Inside a recipe a hold never blocks: the recipe's own
  slot is the first and the rest are what is free. A grant of one slot runs the
  suite in one process; `PYTEST_JOBS=N` fixes the count and `PYTEST_JOBS=1`
  runs it serially.
- Container builds go through `scripts/pool-docker.sh`: a container's make
  joins the pool (state dir mounted, FIFO opened inside, `-j` dropped, kept as
  the fallback when the container cannot open the FIFO). An idf.py or ninja
  command joins too: ninja 1.13 is a jobserver client in the FIFO form, so
  `scripts/ninja-jobserver.sh` fetches the pinned upstream release once into
  `~/.cache/helixscreen/` (sha256-checked; offline after that), pool-docker.sh
  mounts it over the image's `/usr/bin/ninja`, names the FIFO in `MAKEFLAGS`
  and empties `IDF_PY_BUILD_JOBS`, since idf.py passes it as `-j` and any `-j`
  turns ninja's jobserver off. Any other container command (the ustreamer
  script), or idf.py with no ninja 1.13 to be had, holds tokens and gets
  `JOBPOOL_SLOTS` and `IDF_PY_BUILD_JOBS`. The native cross targets (`make pi`
  and siblings) give their sub-make no `-j` while a pool is live.
- `helix-claim resources` lists heavy runners (bats, GNU parallel, ninja,
  `docker run`) running outside the pool, and the resource advisor names one
  about to start.
- On a test host with jobpool installed, `scripts/test-host-run.sh` joins the
  container to the host's pool: the host's jobpool conf puts the state dir under
  the directory the test container already mounts, the host runs `docker exec`
  under `jobpool exec`, and the container opens the FIFO and exports `MAKEFLAGS`
  (`jobpool container-env`) with no `-j` on make. Without a pool there it sizes
  `-j` from `MemAvailable`, and runs of different trees take turns. A ZFS host
  should keep build headroom free with the `zfs_arc_sys_free` tunable; the run
  warns when it is under 32 GiB.

## Using your own build/test host

Two kinds of remote machine help here, and both are optional:

- a **test host** runs the expensive, non-interactive jobs (`sweep`, `asan`,
  `tsan`, `mutate`, or any command through `exec`) in a container: `scripts/test-host-run.sh`. It mirrors your
  working tree as it is on disk, uncommitted edits included, into a per-tree
  directory whose `build/` persists, so a warm run rebuilds only what changed.
  A tree's first run copies the nearest warm mirror first, so it starts warm
  too (below).
  With one configured, `make full-test-run` runs the C++ sweep there while bats
  runs locally whenever the link makes that pay (`TEST_HOST=1` forces it,
  `TEST_HOST=0` or `HELIX_TEST_HOST_AUTO=0` keeps both local). `make land-gate`
  makes the same choice for its two C++ sweeps (`scripts/lib/sweep_location.sh`
  holds it for both gates).
  Run ASAN there rather than on thelio: thelio's `/etc/ld.so.preload` makes
  ASAN's runtime load second, so the binary produces no test output and exits
  0, a pass that ran nothing. The container has no `ld.so.preload` and its
  image matches CI's. `test-host-run.sh test` with no arguments runs the
  suite in one process, where cross-test contamination fails cases no branch
  touched, so it is not a gate.
  An `asan` or `tsan` run writes its report to a file named for its job
  (`/tmp/tsan_output-<job tag>.txt` in the container) and brings it back beside
  the run's log as `<log>.reports.txt`. One file per job is what lets two
  sanitizer runs at once, one per tree, read their own verdict.
- a **remote build host** builds natively or for the cross targets:
  `make remote-native`, `make remote-test`, `make remote-pi` and siblings
  (`mk/remote.mk`, `scripts/remote-build.sh`).

Both are named in one file outside the tree, so every worktree and clone shares
it:

```
${XDG_CONFIG_HOME:-$HOME/.config}/helixscreen/build-hosts.env
```

One parser reads it, `scripts/lib/build_hosts.sh`: the scripts source it, and
make asks it for a value the first time a remote target needs one, so an
ordinary `make` never reads the file at all. Its rules:

- `KEY=VALUE` at the start of a line, no spaces around `=`; `#` starts a
  comment only at the start of a line.
- Only the keys in the table below; any other key is named and skipped.
- Values are literal: no `$` expansion, nothing runs, a CRLF line ending is
  fine. A value cannot hold whitespace or quotes, so a trailing comment or a
  quoted value is named and skipped rather than half-read.
- If a key appears twice, the last line wins.
- A variable set in the environment (or on the make command line) wins over
  the file. `HELIX_BUILD_HOSTS_FILE` names a different file.

A host key (`REMOTE_HOST`, `HELIX_TEST_HOST`; `BUILD_HOSTS_HOST_KEYS` in the
parser) may name several **candidates**, comma-separated, best first. Name
every host the same way, its mDNS name, then its router DNS name, then its IP:

```
REMOTE_HOST=thelio.local,thelio.lan,192.168.1.42
HELIX_TEST_HOST=zeus.local,zeus.lan,192.168.1.58
```

mDNS does not cross subnets, so a `.local` name can fail, or hang in the name
lookup for good, from another network, and ssh's `ConnectTimeout` does not
cover the lookup. Before the first ssh, `resolve_build_host` (run by
`require_build_host`, by `--make` for a host key, and by the gates' automatic
test-host choice) tries each candidate with `ssh -o BatchMode=yes true`, kills
one that has not answered in 5 seconds (`HELIX_HOST_PROBE_SECS`), and takes
the first that answers. One line on stderr names the pick and why each earlier
candidate lost (`no such name`, `timeout`, `refused`, `auth refused`):

```
→ REMOTE_HOST=thelio.lan (not answering: thelio.local: no such name)
```

None answering is a one-line failure listing every candidate tried. The pick
is exported, so the commands a script runs inherit it without probing again,
and it is never saved: the next command probes afresh, because the candidate
that answers depends on the network you are on. A single host is used as
written and never probed. `REMOTE_USER` applies to every `REMOTE_HOST`
candidate.

Nothing has a host default: a command that needs a host you have not
configured stops with one line naming the variable and this file, and nothing
ever connects to a host you did not name. `make full-test-run` with no test
host simply runs both suites locally, without a word.

| Variable | Used by | Meaning (default) |
|----------|---------|-------------------|
| `HELIX_TEST_HOST` | `test-host-run.sh`, `full-test-run`, `land-gate`, `helix-claim resources`, teardown | ssh name of the test host, or a candidate list (none) |
| `HELIX_TEST_CONTAINER` | same | container name (`helix-test`) |
| `HELIX_TEST_TREES_HOST` | same | mirror root on the host, relative to the ssh user's home unless absolute (`helix-test/trees`) |
| `HELIX_TEST_TREES` | same | the same directory inside the container (`/work/trees`) |
| `HELIX_TEST_CCACHE` | same | ccache dir inside the container (`/work/ccache`) |
| `HELIX_TEST_CCACHE_SIZE` | `test-host-run.sh`, `test-host-setup.sh` | `max_size` floor for that cache, never lowered (`200G`) |
| `HELIX_TEST_WORKDIR` | `test-host-run.sh --commit` | the shared git checkout inside the container (`/work/helixscreen`); mutate checkouts copy it |
| `HELIX_TEST_MAX_LOAD` | `test-host-run.sh` | a run waits until the host's one-minute load is under this, and refuses after `HELIX_TEST_LOAD_WAIT_SECS` (3600); default four fifths of the host's logical CPUs (57 on zeus's 72 threads), `0` never waits; beside a running jobpool a run with no ceiling named does not wait, since the pool shares the CPUs itself |
| `HELIX_TEST_GATE` | `land-gate.sh` sets it, `test-host-run.sh` reads it | `1` marks a test-host run as a gate's: it keeps the container's priority while every other run steps down to nice 19 (`HELIX_TEST_GATE_PRIORITY`) |
| `HELIX_TEST_GATE_PRIORITY` | `test-host-run.sh` | `1` (default): a run that is not a gate's (no `HELIX_TEST_GATE=1`, which `land-gate.sh` sets) renices its container shell to 19 before its command, so gates get the CPU first; `0` leaves every run at the container's own priority |
| `HELIX_TEST_KILL_GRACE_SECS` | `test-host-run.sh` | stopping a job sends each of its processes TERM (a make only once no process of the job is its child any more), then KILL after this many seconds (`15`) |
| `HELIX_TEST_CLIENT_GONE_SECS` / `HELIX_TEST_CLIENT_GRACE_SECS` | `test-host-run.sh` | the host-side watchdog stops a job this long after its run's connection closed (`30`), or after its last ping when the link went silent (`HELIX_TEST_RECONNECT_SECS` + 60) |
| `HELIX_TEST_SEED` | `test-host-run.sh` | `0` starts a new mirror cold instead of copying the nearest warm one (`1`) |
| `HELIX_TEST_PRUNE_DAYS` | `test-host-run.sh` | creating a mirror or mutate checkout removes those unused this many days; `0` never (`14`) |
| `HELIX_TEST_LOCK_DIR` | `test-host-run.sh` | lock directory on the host (`/tmp`) |
| `HELIX_TEST_HOST_AUTO` | `full-test-run`, `land-gate` | `0` keeps an unforced gate local even with a test host configured (`1`) |
| `HELIX_LAND_GATE_HOSTS` | pre-push | comma-separated hosts whose `make land-gate` passes count here: when no local stamp names the pushed commit, pre-push asks each in order over ssh (BatchMode, 8s each) for its shared record of that SHA and skips the quality sweep on the first yes. For a gate host with no push credentials, such as a build container (none: no lookup, no ssh) |
| `REMOTE_HOST`, `REMOTE_USER` | `mk/remote.mk`, `remote-build.sh` | remote build host (or a candidate list) and optional user (none) |
| `REMOTE_DIR` | `mk/remote.mk` | rsync target on the remote for the cross targets (none). `remote-sync` rsyncs `--delete` into it, so give it a directory of its own, never a checkout you work in |
| `REMOTE_BUILD_DIR` | `remote-build.sh` | its own clone on the remote (`~/helix-remote`), which it hard-resets and cleans every run. It works only in a directory it created (marked `.helix-remote-build`) and refuses any other |

An example file:

```
HELIX_TEST_HOST=buildbox.local
HELIX_TEST_CONTAINER=helix-test
HELIX_TEST_TREES_HOST=/srv/helix-test/trees
HELIX_TEST_TREES=/work/trees
REMOTE_HOST=buildbox.local
REMOTE_DIR=~/helix-remote-sync
```

**Setting up a test host.** Any Linux machine with Docker works, if you can ssh
to it with a key and run `sudo -n docker` there. Name it in the file, then run
from your own machine:

```bash
scripts/test-host-setup.sh                    # image, container, toolchain checks
scripts/test-host-setup.sh --commit-checkout  # also clone the checkout --commit and mutate use
scripts/test-host-run.sh test '[netd]'        # first run: syncs the tree and builds (minutes)
```

`test` hands every argument to `helix-tests` (`test -# '[#test_foo]'`, `test
--list-tags`); with none it runs the whole suite in one process. `exec --
COMMAND [ARG...]` runs any command in the synced mirror inside the container,
with the same sync, lock and jobpool handling, and `exec --build --` runs
`make test` first. Both quote each argument with `printf %q` before it crosses
ssh, so an argument holding a space, a quote or a `;` arrives as one word and is
never run as shell:

```bash
scripts/test-host-run.sh exec --build -- bash ./scripts/my_probe.sh 'two words'
```

The setup builds the image from `docker/Dockerfile.sanitizer` in your tree,
streamed over ssh, and starts the container with the parent of
`HELIX_TEST_TREES_HOST` mounted at the parent of `HELIX_TEST_TREES`. Re-run it
after the Dockerfile changes; `--recreate` swaps the container for one from the
new image.

**One cache for every tree.** The setup and every `test-host-run.sh` run apply
`scripts/ccache-shared-config.sh` to `HELIX_TEST_CCACHE` (`base_dir` = the
mounted work directory, `hash_dir=false`, `max_size` at least
`HELIX_TEST_CCACHE_SIZE`), so mirrors, mutate checkouts and the `--commit`
checkout reuse each other's compiles; a run whose build directory the effective
`base_dir` does not cover prints a `⚠ ccache base_dir` warning.

**Mirrors start warm.** A tree whose mirror has no `build/` yet (a new worktree)
is seeded before its first sync: the run copies the mirror whose recorded HEAD
is fewest commits away from yours (each run writes the HEAD it synced to
`.helix-mirror-head` in its mirror; a mirror qualifies once it has linked
`helix-tests`, records a HEAD, is not locked by a run, and has no orphaned
make in it), then syncs over it, and make rebuilds only what differs. A mirror
that predates the HEAD record rebuilds once on its next run (ccache serves most
of it), since its file times came from the local tree. A run that is killed
mid-copy leaves the copying shell running on the host; it holds a seed lock
that the tree's next run waits on. On zeus a fresh worktree's first `sweep` took 15 minutes cold and
2 minutes 20 seeded (a 28 s copy). The copy is `cp -a --reflink=auto`: on a ZFS (2.2 or later, with
`feature@block_cloning`) or btrfs host the copy shares blocks and takes
seconds, elsewhere it is a plain copy. A per-mirror ZFS dataset and `zfs clone`
would cost the same, but would tie each clone to its origin's snapshot, so the
seed could not be pruned while any clone lived. The build's own dependency
files and compile-command fragments name the mirror's absolute path; the copy
rewrites them to the new mirror's path. `HELIX_TEST_SEED=0` starts a mirror
cold.

The sync compares files by content (`rsync -c`) and writes a changed file with
the test host's clock rather than its local time. That is what makes a copied
`build/` trustworthy: an unchanged file keeps the time make last saw, and a
changed one is always newer than its object, even when its local time is older
(a seeded mirror, a checkout that restored an old time, two machines' clocks).
It costs a few seconds of checksumming a run.

**mutate gets a checkout per tree.** mutate needs git history, so it runs the
pushed HEAD as `--commit` does, but in `<parent of HELIX_TEST_TREES>/mutate/<tree>`
under that tree's own lock instead of the one shared `HELIX_TEST_WORKDIR`: two
trees mutate at once, one tree's second mutate waits for its first. The
checkout's first run copies the most recently used checkout (another tree's,
or the shared one), `build/` included, and refreshes git's index before the
reset, so only files that differ are rewritten and rebuilt. With every
checkout busy it waits for the newest. `--commit` with any other job still
runs in the shared checkout. The run passes `--workers auto`, so it mutates
several hunks at once (one per 12 cores, at most 6), each in a reflink copy of
the checkout beside it (`mutate/.<tree>.mutate-w<i>`) that the run removes when
it ends; a run killed with SIGKILL leaves them for its tree's next run to
replace. Its builds and test shards draw from the host's jobpool.

**Stopping a run stops its build.** `docker exec` never stops the process it
started when its own client dies, so killing the local run, its ssh, or the
host-side wrapper alone leaves the build compiling in the container. Under the
host's jobpool that orphan is worse than one stray build: once the wrapper's
`jobpool exec` is gone the daemon sees no consumer, takes the pool's tokens for
lost and refills it every five seconds, and the orphaned make takes every
refill. On 2026-11-07 one orphan reached about 900 concurrent compiles against
a pool of 70 and drove zeus's load to 700. So every process of a job carries
`HELIX_TEST_JOB=<job id>` in its environment, and one function
(`helix_job_kill`) stops a job: TERM to every process with that tag or with its
cwd in the job's directory or a mutate worker copy, KILL after
`HELIX_TEST_KILL_GRACE_SECS`, and it returns only once none is left. A make is
TERM'd only once no process of the job is its child any more. TERM'd, make
kills its children itself and returns each one's jobserver token as it reaps
it, but make 4.3 resets SIGTERM to its default at the top of that handler and
unblocks the fatal signals after every reap, so a second TERM arriving while it
waits (the parent make's own forward comes in the same pass as the loop's) kills
it holding the tokens of the children not reaped yet; under the host's pool a
stopped TSan build loses 69 of its 70 tokens that way about every second stop.
A make that gets no TERM leaves through `die(2)` once its children have died,
which returns every token. An INT,
TERM or HUP to the run calls it before killing the wrapper; the wrapper calls it
on its own exit; and a watchdog on the host calls it when the run is gone. The
run pings its log follow every two seconds; the watchdog stops the job 30s
after the run's end of that connection closes (a run killed with SIGKILL), or
`HELIX_TEST_RECONNECT_SECS` + 60 after the last ping when the link went silent,
by which time the run itself has stopped reconnecting. A pooled job's watchdog
also holds a jobpool consumer for as long as any process of the job lives, so
the pool never refills under it. A tree on an older branch runs that branch's
copy of the script, which may lack all of this.

**Cleanup.** `scripts/test-host-run.sh --prune [DAYS]` removes mirrors and
mutate checkouts nobody has run for DAYS (14); a run that creates either one
does the same pass with `HELIX_TEST_PRUNE_DAYS` (14, `0` never), so the copies
do not accumulate. One whose lock is held is in use and stays. `--drop TREE`
removes one tree's mirror and mutate checkout, and `teardown-worktree.sh` runs
it with the tree.

## Font Generation

The build system uses `lv_font_conv` to convert TrueType fonts into LVGL-compatible C arrays.

### Font Types

**Material Design Icons (MDI):**
- Source: `scripts/regen_mdi_fonts.sh`, fed the codepoint list by `scripts/mdi_icon_codepoints.py`
- Font: `assets/fonts/materialdesignicons-webfont.ttf`
- Output: `assets/fonts/mdi_icons_<size>.c`, one per size from 14 to 128
- Codepoint mapping: `include/ui_icon_codepoints.h` (name -> glyph) and the `ICON_*` macros in `include/ui_fonts.h` (glyphs C++ writes directly). Together they are the font's glyph list: nothing else names one

**Noto Sans Text Fonts:**
- Source: `scripts/regen_text_fonts.sh` (`make regen-text-fonts`)
- Font: `assets/fonts/NotoSans-Regular.ttf`, `NotoSans-Bold.ttf`, `NotoSans-Light.ttf`
- Output: `noto_sans_*.c`, `noto_sans_bold_*.c`

### How It Works

MDI icon fonts are regenerated when `scripts/regen_mdi_fonts.sh` changes. The build system uses Make's dependency tracking to only regenerate when needed.

**Automatic regeneration:**
```bash
make          # Checks fonts and regenerates if regen script is newer
```

**Manual regeneration:**
```bash
make regen-fonts       # Regenerate MDI icon fonts from regen script
make generate-fonts    # Explicit font regeneration
```

### Adding New Icon Glyphs

To add new Material Design Icons:

1. **Find the icon** at https://pictogrammers.com/library/mdi/
2. **Get the codepoint** (e.g., `wifi-strength-4` = `0xF0928`)
3. **Add to codepoints header** (`include/ui_icon_codepoints.h`, kept sorted by name):
   ```cpp
   {"wifi_strength_4",    "\xF3\xB0\xA4\xA8"},  // F0928 wifi-strength-4
   ```
   The comment's codepoint must match the bytes: `scripts/mdi_icon_codepoints.py`,
   which turns both headers into the font list, refuses a mismatch.
4. **Regenerate fonts** (the desktop faces and the ESP32 firmware's twins):
   ```bash
   make regen-fonts
   make -j
   ```

### Requirements

- **Node.js and npm** - Required for font generation
  - macOS: `brew install node`
  - Ubuntu/Debian: `sudo apt install npm`
  - Fedora/RHEL: `sudo dnf install npm`
- **lv_font_conv** - Installed automatically via `npm install` (see `package.json` devDependencies)

### Troubleshooting

**npm not found:**
```bash
# macOS
brew install node

# Linux
sudo apt install npm   # Debian/Ubuntu
sudo dnf install npm   # Fedora/RHEL

# Verify
npm --version
```

**Fonts not regenerating:**
```bash
# Force regeneration by touching the regen script
touch scripts/regen_mdi_fonts.sh
make generate-fonts
```

**Missing icons:**
```bash
# Validate all icons in codepoints.h are in the font
make validate-fonts
```

**Text fonts:** regenerate with `make regen-text-fonts`. The `convert-noto-*` npm scripts in
`package.json` use a smaller character range than the build does.

## Icon Generation

The build system includes automated icon generation with platform-specific output formats.

### Quick Start

```bash
# Generate/regenerate icon from source logo
make icon
```

**Output:**
- **macOS**: `helix-icon.icns` (multi-resolution bundle), plus the files below
- **All platforms**: `helix-icon.png`, `helix-icon-128.png` and `include/helix_icon_data.h`

### Requirements

**Required:**
- `imagemagick` - Image processing (`magick` command)
  - macOS: `brew install imagemagick`
  - Ubuntu/Debian: `sudo apt install imagemagick`
  - Fedora/RHEL: `sudo dnf install ImageMagick`

**macOS only:**
- `iconutil` - macOS icon bundle creator (built-in on macOS)

### What It Does

The `make icon` target performs the following steps:

**All platforms:**
1. **Crops the source logo** (`assets/images/helixscreen-logo.png`) to the circular helix, on a transparent 680x680 canvas → `helix-icon.png`
2. **Scales it** to 128x128 → `helix-icon-128.png`
3. **Embeds that** as a C header → `include/helix_icon_data.h`

**macOS only (additional steps):**

4. **Generates the sizes** 16, 32, 64, 128, 256 and 512, each with its @2x version
5. **Bundles them** with `iconutil` → `helix-icon.icns`
6. **Removes** the temporary iconset directory

### Usage

**Cross-platform:**
- SDL window icons (programmatically via `SDL_SetWindowIcon()` with PNG)
- Linux `.desktop` files (Icon= field pointing to PNG)

**macOS specific:**
- macOS `.app` bundles with `Info.plist` (CFBundleIconFile pointing to .icns)
- Dock/Finder display when bundled as application

### Troubleshooting

**ImageMagick not found (macOS):**
```bash
brew install imagemagick
make icon
```

**ImageMagick not found (Linux):**
```bash
# Ubuntu/Debian
sudo apt install imagemagick

# Fedora/RHEL
sudo dnf install ImageMagick
```

**Linux output:**
- Linux builds generate PNG only (not .icns)
- This is expected - `.icns` is macOS-specific
- PNG icons work with SDL and Linux desktop environments

**Regenerating after logo changes:**
```bash
# Update assets/images/helixscreen-logo.png
make icon  # Regenerates all icon files (platform-specific)
```

## SVG to PNG Conversion

When converting SVG files to PNG for use in the project, **always use `rsvg-convert`** from the librsvg library.

### Why Not ImageMagick?

ImageMagick's SVG renderer doesn't correctly handle certain SVG features (transforms, filters, complex paths). This produces corrupted output—often solid white/black rectangles instead of the intended graphics.

### Using rsvg-convert

```bash
# Single file at specific size:
rsvg-convert logo.svg -w 64 -h 64 -o logo_64.png

# Batch convert all SVGs in a directory:
for svg in *.svg; do
  name="${svg%.svg}"
  rsvg-convert "$svg" -w 64 -h 64 -o "${name}_64.png"
done

# Common size options:
rsvg-convert input.svg -w 128 -h 128 -o output.png  # By pixel dimensions
rsvg-convert input.svg --dpi-x 192 --dpi-y 192 -o output.png  # By DPI
```

### Installation

The `librsvg` package is already tracked as a dependency for lv_img_conv. Install with:

```bash
# macOS
brew install librsvg

# Debian/Ubuntu
sudo apt install librsvg2-bin

# Fedora/RHEL
sudo dnf install librsvg2-tools
```

### Current Usage

- **AMS logos** (`assets/images/ams/`) - Multi-material system icons converted from SVG sources

---

## Make Target Reference

The Makefile is **self-documenting** — these help targets are the authoritative, always-current list (the tables below are a curated tour of the typical ones):

| Command | Shows |
|---------|-------|
| `make help` | The common build/dependency/quality targets |
| `make help-build` | Build, dependency, and patch targets |
| `make help-test` | Test targets and test discovery |
| `make help-cross` | Cross-compilation + per-device deployment targets and options |
| `make help-remote` | Remote build system (build on a fast host, fetch binaries) |
| `make help-images` / `help-splash` / `help-watchdog` | Asset/splash/watchdog targets |
| `make help-all` | The build, test, cross and remote topics together |
| `make cross-info` | Current cross-compile configuration (platform, backend) |

### Native build & run

| Target | What it does |
|--------|--------------|
| `make -j` (`all`) | Build the main binary (default), `-O2`, auto-parallel |
| `make dev` | Fast build at `-O0` (~2× faster compile; larger/slower binary) |
| `make OPT=1 -j` | `-O1` middle ground |
| `make build` | Clean build with progress + timing |
| `make run` | Build and run the UI |
| `make clean` | Remove build artifacts (keeps deps) |
| `make distclean` | Deep clean to fresh-checkout state |
| `make V=1 …` | Verbose (show full compiler commands) |
| `make JOBS=N …` | Cap parallel job count |

Run flags worth knowing: `./build/bin/helix-screen --test -vv` (mock printer + DEBUG logs, hot reload ON by default for live XML editing).

### Tests

The build system has 30+ test targets by feature area; see **[TESTING.md](TESTING.md)** for the tag taxonomy. Most-used:

| Target | What it does |
|--------|--------------|
| `make test` | Build tests (does **not** run them) |
| `make t F='[tag]'` | Build, then run one tag or case |
| `make unit-sweep` | Build **and** run the C++ suite in parallel shards |
| `make full-test-run` | `unit-sweep` plus the bats shell suite |
| `make test-run` | Runs nothing: prints which of the targets above fits and exits non-zero |
| `make test-serial` | Run sequentially (debugging thread issues) |
| `make test-smoke` | Quick smoke subset (~30s) for rapid iteration |
| `make test-all` | All tests incl. `[slow]` |
| `make test-asan` / `test-tsan` | Run under Address/Thread sanitizer |
| `make test-list-tags` | List available tags |
| `make test-xml` | Configure, build and run the helix-xml engine suite (CMake + Unity + ctest) - **not** part of `make test` |
| `./build/bin/helix-tests "[tag]"` | Run a specific tag (e.g. `[ams]`, `[gcode]`) |

`make test-xml` is the odd one out: it drives the standalone suite in the `lib/helix-xml/`
submodule rather than `helix-tests`. Its build tree is `build/helix-xml-tests/` (outside the
submodule) and LVGL comes from CMake `FetchContent` pinned at v9.6.0, so the **first**
configure needs network and takes minutes; every run after that is a no-op configure plus a
couple of seconds of ctest. Forward extra ctest args with
`make test-xml HELIX_XML_CTEST_ARGS='-R test_expr'`. See
**[TESTING.md](TESTING.md)** § "helix-xml Engine Tests".

### Code quality & IDE

| Target | What it does |
|--------|--------------|
| `make format` | clang-format all C/C++ + xmllint XML |
| `make format-staged` | Format only staged files (pre-commit) |
| `make quality` | All quality checks (formatting, headers, conflicts) |
| `make setup-hooks` | Enable the git pre-commit hook |
| `make compile_commands` | Merge `compile_commands.json` for clangd (~1–2s) |
| `make compile_commands_full` | Full regen via bear/compiledb (slow; use if fragments corrupt) |

### Dependencies & patches

| Target | What it does |
|--------|--------------|
| `make check-deps` | Verify build dependencies (see below) |
| `make install-deps` | Interactively install missing deps |
| `make venv-setup` | Create `.venv` with Python asset/telemetry deps |
| `make libs-clean` | Clean all built library artifacts |
| `make apply-patches` | Apply LVGL/libhv patches (idempotent; auto-run before builds) |
| `make reapply-patches` | Force re-apply (repair manually-edited patched files) |

### Asset regeneration

Usually invoked after editing icons/images. See **[Font Generation](#font-generation)** and **[Icon Generation](#icon-generation)** for the full pipeline.

| Target | What it does |
|--------|--------------|
| `make regen-fonts` | Regenerate MDI icon fonts via `scripts/regen_mdi_fonts.sh` |
| `make regen-text-fonts` | Regenerate Noto Sans text fonts (incl. CJK) |
| `make regen-icon-consts` | Regenerate icon string constants in `globals.xml` |
| `make validate-fonts` | Verify every codepoint is present in the compiled fonts |
| `make regen-images` | Regenerate pre-rendered splash images (all sizes) |
| `make gen-printer-images` | Pre-render printer DB images |
| `make translations` | Regenerate translation tables from YAML, then the compact packs |
| `make translation-packs` | Write `ui_xml/translations/*.hxtr` from the per-locale XML (a prerequisite of every goal that runs or ships the app) |
| `make translation-coverage` | Show per-language translation coverage |

### Cross-compile, deploy & remote build

These get their own deep section above — see **[Cross-Compilation](#cross-compilation-embedded-targets)**. Shape of it:

- **Build:** `make <target>-docker` (recommended, no local toolchain) or `make <target>` (needs host toolchain). Targets: `pi`, `pi32`, `armv7` (spelled `ad5m` or `cc1` too), `mips` (spelled `ad5x` or `k1` too), `k2`, `snapmaker-u1`, `x86`, `x86-desktop`.
- **Deploy + run on device:** `make <target>-test` (build + deploy + run fg), `make deploy-<target>` (background), `deploy-<target>-fg` (foreground), `deploy-<target>-bin` (binaries only, fast iteration), `<target>-ssh`.
- **Host override:** `make deploy-pi PI_HOST=192.168.1.50`. Defaults live in `mk/cross.mk` — note `PI_HOST` actually defaults to `192.168.1.113` (the `make help-cross` text saying `helixpi.local` is stale, and `helixpi.local` does not resolve). `K2_HOST` has **no** default and must be supplied.
- **Remote build:** two transports, and the choice matters on a slow link.
  - `make remote-native` / `make remote-test TAG='[ams]'` send **only the local delta**
    (`scripts/remote-build.sh`). The build host keeps its own clone and fetches committed
    history from GitHub itself; your link carries one patch covering unpushed commits *and*
    uncommitted edits, plus a tar of untracked files — a few KB over one multiplexed SSH
    connection. Use this for every native build and test run.
  - `make remote-pi` / `remote-ad5m` / `remote-all` rsync the whole working tree
    (`make remote-sync`) because the Docker cross builds need a real mirror on the remote.
    rsync is delta-based, but it still exchanges metadata for every file under `lib/` and
    `assets/` before deciding nothing changed, and a **fresh destination directory transfers
    ~260 MB** — so reuse one `REMOTE_DIR` rather than a new one per branch or worktree.
  - `REMOTE_HOST` and `REMOTE_DIR` come from the build-hosts file
    ([Using your own build/test host](#using-your-own-buildtest-host)); `make remote-status`
    checks readiness.

### Utilities

| Target | What it does |
|--------|--------------|
| `make symbols` | Extract `.sym` + `.debug` (crash-backtrace resolution) |
| `make strip` | Strip the binary for release |
| `make doc-screenshots [ONLY=<glob>]` | Regenerate every doc image from `docs/images/doc-screenshots.yml`, headless (`make screenshots` is an alias) |
| `make print-cxxflags` / `print-ldflags` | Dump resolved flags (build debugging) |

## Dependency Checking

Before building, the system automatically checks for required dependencies:

**Required:**
- `clang` / `clang++` - C/C++ compiler with C++17 support
- `cmake` - Build system for SDL2 when building from submodule (version 3.16+)
- Git submodules: `lvgl`, `wpa_supplicant` (auto-built by build system)

**Optional (uses system if available, otherwise builds from submodules):**
- `sdl2`, `spdlog`, `libhv` - Auto-detected and built only if not system-installed

**Optional:**
- `compiledb` or `bear` - Only for `compile_commands_full` (normal builds auto-generate)
- `imagemagick` - For screenshot conversion and icon generation
- `iconutil` - For macOS .icns icon generation (macOS only, built-in)

### Manual Dependency Check

```bash
make check-deps
```

Example output:
```
Checking build dependencies...
✓ clang found: Apple clang version 17.0.0
✓ clang++ found: Apple clang version 17.0.0
✓ SDL2: Using system version 2.32.10
✓ cmake found: cmake version 3.30.5
✓ libhv: Using submodule version
✓ spdlog: Using submodule version (header-only)
✓ LVGL found: lvgl

All dependencies satisfied!
```

If dependencies are missing, the check provides installation instructions.

## IDE/LSP Support (compile_commands.json)

The build system uses **incremental compile command generation** for fast IDE integration.

### How It Works

1. **During compilation**: Each `.o` file generates a `.ccj` (compile command JSON) fragment alongside it
2. **After build**: Fragments are automatically merged into `compile_commands.json`
3. **Adding new files**: Just compile them - fragments are created automatically

This replaces the slow `compiledb make -n -B` approach (which did a full dry-run) with instant merges.

### Usage

```bash
# Normal workflow - compile_commands.json is auto-updated after every build
make -j

# Manual merge (if you want to update without building)
make compile_commands      # ~1-2 seconds for ~1000 files

# Full regeneration (slow, use only if fragments are corrupted)
make compile_commands_full
```

### Fragment Storage

- Fragments are stored as `.ccj` files next to `.o` files in `build/obj/`
- They're automatically cleaned with `make clean`
- They're gitignored (inside `build/`)

### Troubleshooting

**compile_commands.json has missing entries:**
```bash
# Ensure all targets are built
make -j && make test-build
make compile_commands
```

**JSON validation errors:**
```bash
# Check if JSON is valid
python3 -m json.tool compile_commands.json > /dev/null

# If corrupted, do a full regeneration
make compile_commands_full
```

---

## Dependency Management

### Git Submodules

The project uses git submodules for external dependencies:

- `lvgl` - LVGL 9.6.1 graphics library (with automatic patches)
- `libhv` - HTTP/WebSocket client library (auto-built)
- `spdlog` - Logging library
- `wpa_supplicant` - WiFi control (Linux only, auto-built)

Additionally, `lib/helix-xml/` is the XML engine — a permanent MIT fork taken from LVGL at `a15dcbeb5` (`v9.4.0-358`), the last commit before v9.5 removed XML from core. It is a submodule, but **ours**: [prestonbrown/helix-xml](https://github.com/prestonbrown/helix-xml). That makes its workflow the opposite of every other submodule here — edit the files directly, commit and push inside `lib/helix-xml/`, then commit the bumped pointer in this repo. It gets no `patches/*.patch` entry, and it is excluded from clang-format. See `HELIX_XML_FORK.md`.

Being its own repo, it also carries its own tests and its own CI. `lib/helix-xml/tests/` is a standalone CMake + Unity suite that builds the engine against a pinned upstream LVGL v9.6.0 rather than our patched `lib/lvgl`; run it with `make test-xml` (`make test` does not build it), and see **[TESTING.md](TESTING.md)** § "helix-xml Engine Tests". `.github/workflows/ci.yml` *inside* the submodule covers a gcc + clang matrix, ASAN/UBSAN, and a conf-guards job. That CI judges every helix-xml commit before this repo pins it, so this repo's quality sweep does not rerun the suite; run `make test-xml` by hand when you change the engine and want the answer before you push it.

**Automatic handling**: Submodule dependencies are built automatically when missing. Patches are applied automatically before builds. Never commit changes directly to submodules - always create patches instead.

### SDL2

SDL2 is a system dependency installed via package manager:

```bash
# macOS
brew install sdl2

# Debian/Ubuntu
sudo apt install libsdl2-dev

# Fedora/RHEL
sudo dnf install SDL2-devel
```

The Makefile uses `sdl2-config` to auto-detect paths:
```makefile
SDL2_CFLAGS := $(shell sdl2-config --cflags)
SDL2_LIBS := $(shell sdl2-config --libs)
```

## Troubleshooting

### Patch Application Fails

**Symptom**: `✗ <label> does not apply to a clean checkout` (from `make reapply-patches`),
or `⚠ <label>: its marker is absent from the checkout` / `⚠ <label> is not verifiable in place` (from an incremental build)

**Causes**:
1. The patch drifted: a sibling patch moved the context it needs, and it
   matches no reachable state of the submodule
2. The patch was edited without regenerating it against the patched tree

**Solution** — let the from-clean run name every drifted patch, then
regenerate each one it names (`patches/README.md` § "Regenerating a patch
whose file is shared"):
```bash
make reapply-patches
```

### Build Performance

**Symptom**: Slow compilation

The dominant cost is **template instantiation and optimization passes** (not header parsing — preprocessing takes <1s even for the worst files). At `-O2`, individual files take 8–15s to compile.

**Speed tiers** (full app rebuild, 32-core machine):

| Method | Wall time | Notes |
|--------|-----------|-------|
| `make -j` (cold, no ccache) | ~4.5 min | Baseline |
| `make dev` (cold, no ccache) | ~2.5 min | `-O0` skips optimizer passes |
| `make -j` (ccache populated) | ~38 sec | 98% cache hit rate |
| `make dev` (ccache populated) | ~20 sec | `-O0` + ccache |
| Touch one `.cpp`, rebuild | ~7 sec | Recompile + relink |
| Touch widely-included `.h` | ~8 sec | ccache direct hit (content unchanged) |

**Solutions (most impactful first)**:

1. **Install ccache** — by far the biggest win. The Makefile auto-detects and wraps the compiler. Gives ~7x speedup for rebuilds where source content hasn't actually changed (e.g., switching branches back and forth, touching headers without real edits).
   ```bash
   # Ubuntu/Debian
   sudo apt install ccache
   # macOS
   brew install ccache
   ```

2. **Use `make dev` for daily development** — builds at `-O0`, cutting per-file compile time roughly in half. Library code still builds at `-O2` since it rarely changes. The binary is larger and slower at runtime, but compilation is ~2x faster.
   ```bash
   make dev          # -O0, auto-parallel
   make OPT=1 -j    # -O1 (middle ground: some optimization, faster than -O2)
   make -j           # -O2 (default, for release/CI)
   ```

3. **Use parallel builds**: `make -j` (auto-detects all cores)
4. **Use incremental builds**: `make -j` instead of `make clean && make`

**Header fan-out** — changing `theme_manager.h`, `core/update_queue.h`, `app_globals.h` or
`printer_state.h` recompiles hundreds of files.

With ccache installed, touching these headers without content changes costs ~8s (direct cache hit). Actual content changes recompile all dependents (~2 min at `-O2`, ~1 min at `-O0`).

**Forced include** (`include/lvgl_pch.h`, `$(FORCED_INCLUDE)` in the Makefile): covers LVGL, helix-xml and common STL headers, and is passed as `-include` to every app and test C++ source, so many sources compile only because of it. It is an ordinary header, not precompiled: every TU parses it and tracks it through its `.d` file, so editing it rebuilds every C++ object. Don't add project headers to it — only stable external libraries. spdlog and nlohmann JSON stay out: a source that logs or builds a json includes them itself, and a header that only names `json` by reference, pointer or return type includes `json_fwd.h` (`scripts/code_lint.sh json_hpp_in_headers`; a header that needs the complete type says why with `// JSON_HPP_OK: <reason>`). LVGL's own C++ sources (ThorVG, compiled out by `lv_conf.h`) do not get it.

#### ccache across worktrees and Docker cross-builds

ccache (`~/.ccache`) is shared per-user, but two things stop it from being reused as widely as you'd expect:

**1. Worktree path mismatch (native builds).** Because the native build compiles with `-g` and ccache defaults to `hash_dir=true`, the absolute working directory is part of the cache key: so the same source in `.worktrees/foo/` misses everything the main tree cached. `setup-worktree.sh` configures ccache (`base_dir=$HOME`, `hash_dir=false`, `max_size=25G`) so worktree builds reuse the main tree's objects. See **[Git Worktrees → Why worktree builds are fast](#why-worktree-builds-are-fast)** for the full rationale and caveats. If you build outside `$HOME` (e.g. `/tmp`), set `CCACHE_BASEDIR` to a common ancestor yourself.

**2. Docker cross-builds use a separate, per-target cache.** Containers can't see `~/.ccache`, so each `*-docker` target bind-mounts its own persistent cache directory (`mk/cross.mk`):

```makefile
DOCKER_CCACHE_BASE ?= $(HOME)/.cache/helixscreen-ccache
docker-ccache-args = -v "$(DOCKER_CCACHE_BASE)/$(1)":/ccache -e CCACHE_DIR=/ccache
```

So `make pi-docker` caches into `~/.cache/helixscreen-ccache/pi/`, `make armv7-docker` into `.../armv7/`, etc. — one cache per architecture (they must stay separate; a Pi aarch64 object is meaningless to an AD5M armv7-a build). First cross-build of a target is cold; subsequent ones hit ~98%. Override the base location with `DOCKER_CCACHE_BASE=/path make pi-docker`. To wipe a single target's cache, `rm -rf ~/.cache/helixscreen-ccache/<target>`.

Every Docker cross-build runs through `scripts/pool-docker.sh`. With jobpool installed, the container's make joins the machine pool (its `-j` is dropped) and any other in-container build holds pool tokens through `helix-claim hold`; without jobpool the command runs exactly as written.

### Clang Standard Library Issues (Arch Linux)

**Symptom**: `fatal error: 'stdlib.h' file not found` at `#include_next <stdlib.h>`

**Cause**: Clang can't find GCC's libstdc++ headers on bleeding-edge distros (Arch with GCC 15+).

**Automatic Fix**: The build system detects this and auto-falls back to g++. You'll see:
```
Note: clang++ has stdlib issues on this system, using g++ instead
```

**Manual Override**: Force a specific compiler:
```bash
CXX=g++ CC=gcc make -j     # Use GCC
CXX=clang++ make -j        # Force Clang (may fail)
```

### SDL2 Not Found

**Symptom**: `sdl2-config: command not found`

**Solutions**:
```bash
# macOS
brew install sdl2

# Debian/Ubuntu
sudo apt install libsdl2-dev

# Verify installation
which sdl2-config
sdl2-config --version
```

## Makefile Variable & Target Reference

Absorbed from the `helix-build` skill so there is one home for it. Values verified against
`Makefile` and `mk/*.mk`.

### Compiler and flags

| Variable | Default | Notes |
|----------|---------|-------|
| `CC` | clang > gcc | Auto-detected, with a stdlib test for clang |
| `CXX` | clang++ > g++ | Auto-falls back on a broken libstdc++ |
| `OPT` | `2` | Optimization level: 0 (dev), 1, 2 (release) |
| `CXXFLAGS` | `-std=c++17 -Wall -Wextra -O{OPT} -g` | Extended per platform |
| `SUBMODULE_CFLAGS` | `-std=c11 -O2 -g -D_GNU_SOURCE -w` | Third-party code, warnings suppressed |
| `DEPFLAGS` | `-MMD -MP` | Header dependency tracking. A `.d` whose source is gone is deleted with its object at parse time (`mk/depfiles.mk`) |

### Version

Read from `VERSION.txt` and injected as `-DHELIX_VERSION="..."`: `HELIX_VERSION`,
`HELIX_VERSION_MAJOR` / `_MINOR` / `_PATCH`.

`HELIX_VERSION` is the whole string, prerelease suffix included
(`1.1.0-beta.1`). The three numeric defines come from the core triple, because they
are compiled as integers: splitting the full string on `.` puts `0-beta` in the
patch field, and `-DHELIX_VERSION_PATCH=0-beta` fails to compile in every
translation unit that includes `helix_version.h`. Ordering a prerelease against a
release is `helix::version::Version`'s job, not the preprocessor's.

The short git hash is **not** a global define. It changes on every commit, and
`VERSION_DEFINES` lands on every translation unit's command line, which ccache's
direct mode hashes — so a global `-DHELIX_GIT_HASH` invalidated the whole
project's cache on every push (measured: 86% direct hits on a sha matching the
restored cache, 43.7% on any other, and a 12-minute build became two hours).
`scripts/gen-git-hash.sh` writes it to `build/generated/helix_git_hash.h`
instead, rewriting only when the hash changes, and only
`src/core/helix_version.cpp` includes it. Read it through `helix_git_hash()`
from `helix_version.h`; the macro is not visible anywhere else.

### Build directories

| Variable | Default | Per-platform override |
|----------|---------|-----------------------|
| `BUILD_DIR` | `build` | `mk/cross.mk` sets per platform |
| `BIN_DIR` | `build/bin` | e.g. `build/pi/bin` |
| `OBJ_DIR` | `build/obj` | e.g. `build/pi/obj` |
| `BUILD_SUBDIR` | (none) | Platform name: `pi`, `armv7`, `mips` |

### Cross-compile variables

| Variable | Purpose |
|----------|---------|
| `TARGET_ARCH` | Target architecture for the active cross target |
| `TARGET_TRIPLE` | Toolchain triple (e.g. `aarch64-linux-gnu`) |
| `STRIP_BINARY` | Whether to strip the output binary for size |
| `HOTCODE_LIST` | Hot list the main binary's link places first (armv7: `mk/hotcode/armv7.list`, mips: `mk/hotcode/mips.list`). `HOTCODE=0` turns it off for one build; see "Hot-code ordering" |
| `FONT_TIERS` | Which font size tiers to embed for the target — see below |

#### FONT_TIERS

Font faces are the largest single chunk of `.rodata`, so each target links only the
tiers it can actually display. Legal values are `all` (the default, `mk/fonts.mk`)
or any subset of `micro tiny small medium large xlarge xxlarge`. Assignments live per
target in `mk/cross.mk`:

| `PLATFORM_TARGET` | Tiers |
|-------------------|-------|
| `pi`, `pi-fbdev`, `pi-both`, `pi32`, `pi32-fbdev`, `pi32-both` | `all` |
| `x86`, `x86-fbdev`, `x86-both`, `x86-desktop`, `native` | `all` |
| `armv7` / `ad5m` / `cc1` | `micro tiny medium large` |
| `ad5m-br` | `medium large` |
| `mips` / `k1` / `ad5x` | `small medium large` |
| `k2` | `large xlarge` |
| `snapmaker-u1` | `tiny small` |
| `yocto` | `micro tiny` |

`HELIX_MAX_FONT_TIER` is derived from this (`mk/cross.mk`; `micro=0` …
`xxlarge=6`). Two consumers read it: `theme_manager` uses it to distinguish an
expected-missing font (pruned by tier) from an unexpected-missing one (a build bug),
and `cjk_font_manager` uses it to pick its CJK face.

The consequence for layout work: a `<string>` token naming a face outside the
target's tiers silently fails to register on that target, and the token falls back
down the ladder. If you add a font token for a large tier, check it against the
tier list of the smallest device that will run it.

`FONTS_XXLARGE` additionally carries eight faces above the authored ladder —
`noto_sans_36/48/64`, `noto_sans_bold_36/48/64`, `noto_sans_light_32/40` — which exist only
for the high-DPI UI scale factor to step into on phone-class panels. No printer target
declares the `xxlarge` tier, so none of them links these (~11MB of `.rodata`). The
Android and iOS apps do not build through this Makefile at all: their shared
`cmake/helix_app.cmake` globs `assets/fonts/*.c` wholesale, so every face including these eight is linked, and its
`target_compile_definitions` declares `HELIX_MAX_FONT_TIER=6` to match, and
`HELIX_HAS_HIDPI_FONTS` keeps its default of 1 from `include/helix_features.h`.

The iOS app's build, bundle layout and signing are in [IOS.md](IOS.md).

### Feature gates

| Variable | Default | Purpose |
|----------|---------|---------|
| `ENABLE_SDL` | yes (native, `x86-desktop`) | SDL2 desktop display |
| `ENABLE_OPENGLES` | no (all targets) | Requests LVGL's DRM EGL path; the #error in display_backend_drm.cpp fails the build if set without LV_USE_OPENGLES |
| `ENABLE_GLES_3D` | yes (Linux) | 3D gcode rendering. DRM builds link `-lGLESv2`; SDL builds resolve GLES2 at runtime and link nothing |
| `ENABLE_SCREENSAVER` | yes | Screensavers |
| `ENABLE_MOCKS` | yes (no on `armv7`/`ad5m-br`) | Mock backends for development |
| `ENABLE_SSL` | per target | OpenSSL for HTTPS/WSS |
| `HELIX_BACKLIGHT_FLOOR_PERCENT` | 0 | Lowest visible raw backlight level, percent of the raw range. 20 on `k2`, applied only by the sysfs and Sonic Pad CLI backends (the sysfs panel on community K2 firmware renders lower levels as off, #1709); the Allwinner `/dev/disp` backend ignores it. `/display/backlight_floor_percent` in settings.json overrides it on every backend |

The `HELIX_HAS_*` compile-out gates (label printing, the vendor filament systems, the G-code
viewer, the 3D bed mesh, plugins, timelapse viewing, Belt Balance, the Toolhead widget, the
image tagger, the hi-DPI font rungs, CJK) take their defaults from `include/helix_features.h`,
one `#ifndef` block each. `lvgl_pch.h` brings that header into every C++ source in all three
builds, so a gate a build does not pass keeps its default instead of reading as 0 in `#if`.
The Makefile reads the defaults from it into make variables, `mk/cross.mk` turns gates off per
platform, and the app (`cmake/helix_app.cmake` plus each app's own CMakeLists) and firmware
CMake files list only what they change.
`scripts/check_feature_gates.py` (`qc_feature_gates`) keeps the header the one place a default
lives. Presence flags the build sets by probing the host (`HELIX_HAS_SOUND`, `HELIX_HAS_ALSA`,
`HELIX_HAS_SYSTEMD`, ...) are tested with `#ifdef` and are never passed as `=0`.

### Linker flags by platform

```
macOS          -lSDL2 -lhv -lz -lm -lpthread -liconv
               -framework Foundation -framework CoreWLAN -framework CoreLocation …
Linux native   -lSDL2 -lhv -lwpa_client -lusb-1.0 -lssl -lcrypto -ldl -lstdc++fs
Pi (aarch64)   -L/usr/lib/aarch64-linux-gnu -lhv -lwpa_client -lnl-genl-3 -lnl-3
               -ldrm -linput -lEGL -lGLESv2 -lgbm -lusb-1.0 -lssl -lcrypto -lasound …
K1 static      -lhv -lwpa_client -lnl-genl-3 -lnl-3 -latomic -ldl -lz -lm -lpthread
K2 (ARM musl)  -lhv -lwpa_client -lnl-genl-3 -lnl-3 -ldl -lz -lm -lpthread
Yocto          preserves bitbake LDFLAGS, appends the project libs
```

### Source organization

Application sources are `src/*.cpp` at up to three directory levels, plus `src/*.mm` for the
macOS Objective-C++ WiFi code. `src/tools/*.cpp` and `src/bluetooth/*.cpp` build under separate
rules.

Excluded from the main binary: `test_*.cpp`, `src/helix_splash.cpp` and
`src/helix_watchdog.cpp` (separate binaries).

Bundled libraries: `lib/lvgl/` (XML and expat sources excluded — those live in
`lib/helix-xml/`), `lib/helix-xml/`, `lib/lv_markdown/`, `lib/quirc/`, `lib/cpp-terminal/`.
LVGL's thorvg `.cpp` files compile separately.

### Targets

| Build | |
|-------|-|
| `all` | Default: main binary with dependency checks |
| `build` | Clean parallel build with timing |
| `dev` | `OPT=0 -j` fast development build |
| `strict` | Build with `-Werror` |
| `clean` | Remove all build artifacts |
| `install` | Stage to `DESTDIR/opt/helixscreen/` |

| Code quality | |
|--------------|-|
| `format` / `format-staged` | clang-format + xmllint, all or staged files |
| `quality` | Run `scripts/quality-checks.sh` |
| `check-deps` / `install-deps` | Verify, then interactively install dependencies |

| Assets | |
|--------|-|
| `regen-fonts` / `generate-fonts` | Regenerate MDI icon fonts |
| `validate-fonts` | Verify icons are present in the compiled fonts |
| `icon` | Generate the app icon from the logo |
| `apply-patches` / `reset-patches` | Apply or revert submodule patches |

| Tools and debug | |
|-----------------|-|
| `compile_commands` / `compile_commands_full` | Merge `.ccj` fragments (~1-2s) or fully regenerate |
| `moonraker-inspector` / `tools` | Diagnostic tools |
| `symbols` / `strip` | Extract `.sym` + `.debug`, or strip for size (cross-compile only) |
| `print-ldflags` / `print-target-cflags` / `print-cxxflags` / `print-strip` | Print computed values |

## Best Practices

### Development Workflow

1. **Edit code** in `src/` or `include/`
2. **Run `make dev`** - fast build at `-O0` with auto-patching (or `make -j` for optimized build)
3. **Test** with `./build/bin/helix-screen`
4. **Screenshot** with `./scripts/screenshot.sh` (auto-opens on display 1)
5. **Commit** with working incremental changes

For debugging build issues:
```bash
make clean
make V=1   # Verbose sequential build
```

### Clean Builds

Only use `make clean && make` when:
- Switching branches with significant changes
- Build artifacts are corrupted
- Troubleshooting mysterious build errors

**Avoid** clean rebuilds for normal development (wastes time).

### Submodule Management

**spdlog submodule:** uses the fmt-11.2.0 branch. Initialize with
`git submodule update --init --recursive` on a fresh clone.

**Never**:
- Commit changes directly to submodules
- Update submodule commits without testing
- Modify submodule files without creating patches

**Always**:
- Create patches for submodule changes
- Document patches in `patches/README.md`
- Test patch application on clean checkouts

## Cloud sessions: the warm environment

Claude Code cloud sessions run on a fresh Ubuntu 24.04 VM per environment, and a cold one pays
apt + submodule init + a full program and test build before it can do anything — on the order of
hours. `scripts/cloud/env-setup.sh` and `scripts/cloud/session-start.sh` exist to make that a
one-time cost per environment rather than a per-session one.

**The setup script.** The cloud platform runs `scripts/cloud/env-setup.sh` once, as root, **before**
the repo is cloned — there is no checkout for it to operate on, only system and network paths — and
then snapshots the whole filesystem as the starting point of every later session on that
environment. It must exit 0 and finish in a few minutes, so every step is best-effort and logged
to `/var/log/helix-env-setup.log`: apt-installing the native build's dependencies
(`scripts/cloud/env-setup.sh#install_apt_packages` names the single package list shared with CI),
seeding a full clone at `/opt/helixscreen-seed` for
submodule alternates, and prebuilding a Python venv at `/opt/helix-venv`.
`/opt/helix-cloud-env/READY` records what landed and gates everything downstream.

**The snapshot's lifetime.** The platform reuses the snapshot until either ~7 days pass or the
text pasted into the environment dialog changes. Pushing a new `scripts/cloud/env-setup.sh` to
`main` does not refresh it on its own: the pasted three-liner re-fetches that file only when the
snapshot is being rebuilt. To force a rebuild before the timer would, change the dialog text — a
dated comment line there is a legitimate one-line edit purely for that.

**The session hook.** `scripts/cloud/session-start.sh` runs as a `SessionStart` hook
(`.claude/settings.json#SessionStart`) in every session, cloud or not. On a machine that never
wrote the READY marker — a laptop, thelio — it exits silently on its first line, by design: the
pieces below must never run uninvited. On a warmed cloud VM, once the repo exists, it wires
`/opt/helixscreen-seed`'s objects in as a submodule alternate (so `git submodule update` borrows
objects instead of fetching them), runs that submodule init, and symlinks `.venv` to the prebuilt
one before reconciling it with `make venv-setup`.

**Nothing prefetches a ccache, and the measurement is why.** Measured on a cloud box: of the calls
a first build made against a published ccache snapshot, 18.75% hit; of the 955 compilations in a
rebuild after 191 files moved under a new namespace, **none** did. The percentage a session reads
from `ccache -s` at startup is the snapshot's own banked history — it never grows from that number,
it only dilutes as the box builds. A full `make test` took about 85 minutes with 98% on screen.

ccache itself is still installed and configured, and earns its keep *within* a session. What does
not pay for itself is shipping a prebuilt one between machines.

### Do not re-add a prebuilt ccache snapshot

A `build-cache` workflow used to publish `ccache-linux-x64.tar.zst` as a release asset on a
`build-cache` tag. It is gone, and the bar for bringing anything like it back is high, because the
costs are easy to miss and the benefit was measured at the numbers above:

- **No consumer.** `env-setup.sh` never fetched it. It ran on every push to `main` plus daily,
  12-28 minutes warm and 117 cold, to produce something only a human could use by hand.
- **A silent size ceiling.** A GitHub release asset must be under 2 GiB. The snapshot grew past it
  and the upload began failing with a bare `HTTP 422: size must be less than 2147483648`, several
  steps after the cause. It stayed broken for weeks without anyone noticing, precisely because
  nothing downstream depended on it.
- **A cache pinned at its own ceiling is a decaying asset.** Capping `max_size` under the 2 GiB
  limit keeps it publishable but makes it evict internally on every run, so the hit rate that was
  already 18.75% only falls further as the tree grows.

If someone wants to revisit this, the case has to start with a *measurement on the target machine*
showing a hit rate that survives a refactor - not with a faster transport or a bigger size limit.
R2 would sidestep the 2 GiB cap (credentials already exist for releases), so "we ran out of room"
is not by itself a reason to rebuild this.

`ccache-warm.yml` and `cache-prune.yml` are a different pipeline and are unaffected: they warm and
prune the Actions-cache ccache behind this repo's cross-compile CI, restored from the previous run
on the same branch rather than from a snapshot, so the staleness above does not apply to them.

The `compiler_check = content` setting stays in the generated `ccache.conf`: a cached object is
reused only when the compiler that made it is byte-identical to the one asking.

**Pasting the setup script into the environment dialog.** The platform wants the script inline, not
a path, so the pasted script re-fetches the real one and never blocks environment creation on a
network hiccup:

```bash
#!/bin/bash
curl -fsSL https://raw.githubusercontent.com/prestonbrown/helixscreen/main/scripts/cloud/env-setup.sh -o /tmp/helix-env-setup.sh || exit 0
bash /tmp/helix-env-setup.sh || true
```

**Known cache invalidation.** `Makefile#VERSION_DEFINES` puts `-DHELIX_VERSION` on every
translation unit's command line, and ccache's direct mode hashes the full command line — so a
`VERSION.txt` bump misses the *entire* project's cache exactly once, the same way it does for
regular CI (see the comment above `VERSION_DEFINES`). `HELIX_GIT_HASH` deliberately avoids this by
reaching only one generated header instead of every TU.

## Briefing a cloud worker

A coordinator session spawns worker sessions, hands each a scope, and merges their branches. What
follows is the part of that protocol which is a property of this repo rather than of any one
coordinator's plan.

**Give a worker a queue, not a ticket.** On a 4-core cloud box the program binary takes about 44
minutes and the test binary another 55 before a worker can run anything — an hour and a half of
machine time that a one-issue scope pays in full and then throws away. Nothing removes that cost:
a prebuilt ccache measured 18.75% of calls hitting on a first build and 0.00% after a wide header
moved, so a session that starts by building pays roughly the same either way (see the warm
environment section). What a queue saves is the second cost, which is real: a worker that has
already read a subsystem answers the next question in it far faster than a fresh session does.

So scope a worker to an *area* with two to four related issues in dependency order, and say which
may be dropped if time runs short. Sequence anything touching the same files behind the change that
moves them, and keep shared counters — the ratchet baselines in the gate files under `scripts/qc/` — to one
worker at a time, since two workers each ratcheting the same number is a guaranteed merge conflict
over a line neither of them cares about.

**A small finding in the diff's own neighborhood is fixed, not filed.** Workers surface more than
they were sent for, and an issue is the reflex — but an issue costs triage, a milestone, a label, a
brief and a box, which for a twenty-minute refactor is more than the fix. If the finding is small and
sits in code the worker has already read, tell it to fix it in the same branch and say so in the
report. File one only when the work genuinely does not belong to that worker: it needs a decision
somebody else owns, it is blocked on something external, it is large enough to want its own scope, or
it lands in files another worker is holding. A queue that closes four issues and opens three has not
moved as far as the count suggests.

**Never leave a worker blocked on the coordinator.** A worker waiting for a merge to appear on
`main` is an idle box. When a scope depends on work still in review, say so in the brief, name what
it should do meanwhile, and send the unblock as soon as it lands.

**The reply channel is git.** Cross-session chat does not resolve from a worker container, so a
worker reports by pushing a short status file early and a full report at the end to a throwaway
`claude/report-<issue>` branch, never onto its work branch and never as a PR. The push
triggers in `.github/workflows/build.yml` and `quality.yml` exclude that branch pattern, so status
pushes cost no CI.

**Tell a worker the formatter rule explicitly.** `scripts/quality-checks.sh` accepts only the
pinned `clang-format` from `.venv`, so a worker runs `make venv-setup` before `make quality` and
formats only the files its own diff touched. The sweep's `--auto-fix` reformats every file in
`CLANG_FORMAT_BASELINE`, which belong to whoever is retiring them, not to the worker.

**A push to a work branch costs a full CI run.** Build and Code Quality fire on the
`claude/**` namespace (XML Lint too, when the push touches the XML or UI paths), and the Build job alone may run for 260 minutes. Push when the gates are green locally,
never to find out whether they are — a red run on a work branch is a signal the worker skipped a
check it could have run itself, and it queues behind everyone else's work. A coordinator asking for
an early push to review in parallel is accepting that cost deliberately; a worker iterating against
CI is not.

**One OPT flavor per tree.** The pre-commit hook builds at the default optimization level, so a
worker that builds with `OPT=0` makes every later hook run rewrite the objects it just wrote.
Default everywhere, and never two `make` invocations in one tree at once.

## See Also

- **[README.md](../README.md)** - Project overview and quick start
- **[DEVELOPMENT.md](DEVELOPMENT.md)** - Development environment, workflow, and contributing
- **[ARCHITECTURE.md](ARCHITECTURE.md)** - The 15-minute whole-app model + chapter-series routing
- **[CLAUDE.md](../CLAUDE.md)** - Development context and AI assistant guidelines
- **[patches/README.md](../../patches/README.md)** - Patch documentation
