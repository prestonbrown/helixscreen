# Elegoo Centauri Carbon: Yocto Build (OpenCentauri COSMOS)

The Centauri Carbon 1 (Allwinner R528, Cortex-A7 hard-float NEON VFPv4, 480x272 fbdev, 112 MB
RAM) has two build targets:

| Target | What it is |
|--------|------------|
| `armv7` (spelled `cc1` too) | The release build: the unified armv7 binary the AD5M also runs, fully static, built in Docker (`make armv7-docker`, `make package-armv7`) and published as `helixscreen-cc1.zip` with the CC1's own art and preset. The board is the CC1 at runtime because COSMOS's `/usr/bin/update-cosmos` is present. Installed onto COSMOS by the regular installer into `/user-resource/helixscreen/`. Deploy with `make deploy-cc1 CC1_HOST=<ip>` (`-fg`, `-bin` variants as for other printers). User steps: [`../../user/guide/install-cc1.md`](../../user/guide/install-cc1.md) |
| `yocto` | Built by bitbake as a recipe inside [OpenCentauri/cosmos](https://github.com/OpenCentauri/cosmos) (`meta-opencentauri/recipes-apps/helixscreen/`). Bitbake supplies `CC`/`CXX`/`CFLAGS`/`LDFLAGS` and every library through the recipe's `DEPENDS`, so `YOCTO_BUILD := yes` skips all in-tree submodule builds |

The rest of this page is the local dev loop for the `yocto` target, which lets you iterate on
the recipe and the Makefile without pushing commits to GitHub each time. The sunxi BSP lives in
cosmos's `meta-sunxi` + `meta-opencentauri`.

## One-time setup

Requires Docker, git, and ~40GB free disk.

```bash
# 1. Clone cosmos (~1.5GB including submodules)
git clone --recurse-submodules --jobs=8 \
    https://github.com/OpenCentauri/cosmos.git ~/Code/Printing/yocto-cosmos

# 2. Pull the official poky dev container
docker pull crops/poky:ubuntu-22.04

# 3. Drop a dev-only auto.conf into cosmos's build/conf/ (see below)
cat > ~/Code/Printing/yocto-cosmos/build/conf/auto.conf <<'EOF'
# Public Yocto sstate mirror: pulls prebuilt gcc/glibc/pkgconfig-native/etc.
# for the scarthgap release, saving hours on the first build.
SSTATE_MIRRORS ?= "file://.* http://sstate.yoctoproject.org/all/PATH;downloadfilename=PATH"

# Build helixscreen from our live worktree mounted at /workdir/helixscreen
# (no push-to-github per iteration).
INHERIT += "externalsrc"
EXTERNALSRC:pn-helixscreen = "/workdir/helixscreen"
# B = S so the Makefile actually runs. Our Makefile builds into ./build/
# which is gitignored.
EXTERNALSRC_BUILD:pn-helixscreen = "/workdir/helixscreen"

BB_NUMBER_THREADS = "8"
PARALLEL_MAKE = "-j 8"
EOF
```

The `auto.conf` stays *outside* this repo: it is a user-local dev override
for the cosmos tree.

## Iteration loop

From anywhere inside the helixscreen repo (including a worktree):

```bash
./scripts/yocto-docker.sh                           # full build
./scripts/yocto-docker.sh helixscreen -c compile -f # force-recompile only (fastest)
./scripts/yocto-docker.sh -e helixscreen | less     # dump recipe env
./scripts/yocto-docker.sh bash                      # interactive poky shell
```

The script mounts whichever tree it was invoked from (via `$HELIX_SRC`, auto-
detected) at `/workdir/helixscreen`. Edit Makefile / code locally → rerun →
see errors in seconds-to-minutes.

First build will also pull sstate from yoctoproject.org's public mirror for
gcc-cross, glibc, pkgconfig-native, etc. Expect 10-30 minutes. Subsequent
incremental builds take seconds.

## Recipe location

```
~/Code/Printing/yocto-cosmos/meta-opencentauri/recipes-apps/helixscreen/helixscreen_0.1.bb
```

When iterating on recipe changes, edit that file directly. When it's right,
we open a PR against `OpenCentauri/cosmos` with the updated recipe.

## Moonraker on COSMOS

COSMOS has no systemd and no `sudo`: it boots with SysV init (`/etc/rc6.d/K04moonraker`
stops Moonraker through `start-stop-daemon` on reboot), `/sbin/reboot` is sysvinit's `halt`,
and HelixScreen runs as root. Three Moonraker setups exist on these printers, and they differ
in what HelixScreen can rely on:

| Setup | `machine.reboot` / `machine.shutdown` | Python components (HelixPrint plugin, timelapse) |
|---|---|---|
| COSMOS stable (26.09.0 and earlier): Python Moonraker, `[machine] provider: none` | Fails: shells out to `sudo systemctl reboot`, no sudo | Load |
| COSMOS main (since 2026-10-06, not in a release yet): Python Moonraker with a `sysvinit` machine provider | Works | Load |
| [Moonruster](https://github.com/shawn-makes-stuff/moonruster): third-party Rust port of Moonraker, installed by the user over SSH, not shipped by COSMOS | Fails the same way under `provider: none` (logs `sudo reboot`) | **Do not load.** Its components are a fixed compiled list; any other `moonraker.conf` section logs `ModuleNotFoundError: No module named 'moonraker.components.<name>'` and becomes a startup warning |

What this means for HelixScreen on a CC1:

- **Power actions do not use Moonraker.** When Moonraker is on this host and the host does
  not run systemd (`helix::host_runs_systemd()`), the shutdown dialog calls `SystemPower`
  directly (`src/ui/panel_widgets/shutdown_widget.cpp#plan_shutdown_dialog`), so all three
  setups reboot through `/sbin/reboot` with no Moonraker error (#1869). Mainsail and Fluidd
  reboot buttons still go through `machine.reboot` and fail on stable COSMOS and Moonruster.
- **The framebuffer is cleared on the way down.** Once a local reboot or shutdown is
  dispatched, LVGL stops rendering and fb0 is written to opaque black, and the SIGTERM fast
  exit (`include/fbdev_signal_clear.h`) writes it again, so the last frame does not show
  through the next boot. Every SIGTERM stop blanks the panel this way, including the
  gui-switcher hand-off to another UI and COSMOS's GUI stop before resonance calibration.
- **If local power fails while Moonraker is connected**, HelixScreen retries through
  `machine.reboot` / `machine.shutdown` before showing an error, for setups where the systemd
  check reads wrong (a container without `/run/systemd`, a localhost tunnel).
- **The HelixPrint plugin installs through an overlay.** Moonraker's components sit on the
  read-only squashfs (`/usr/share/moonraker/moonraker/components`), and Moonraker has no option
  for another component path. The plugin installer mounts an overlay over that directory, with
  its writable layer in `/data/helix/moonraker-components`, and adds the matching `overlay` line
  to `/etc/fstab` (persistent through the `/etc` overlay) so it is mounted again at boot.
  Uninstalling the plugin removes all three. By hand: delete that line and its comment from
  `/etc/fstab`, `umount` the components directory, and remove `/data/helix`.
- **Under Moonruster the HelixPrint plugin is absent.** HelixScreen detects no plugin and runs
  its no-plugin paths. On the printer it reads the process table and skips the install prompt
  (`diag::moonraker_loads_python_addons`); a remote screen cannot tell, because Moonruster reports
  itself as Moonraker, so it still offers. The plugin installer's `[helix_print]` section only adds a Moonruster
  startup warning. Moonruster ports Moonraker's extension (agent) API, so an out-of-process
  plugin could work there, but the plugin is a Python component today and that would be a
  redesign. Moonruster measured about 10 MB more `MemAvailable` on a 115 MB CC1, so expect COSMOS users to try it.
- **Plain API clients do not care which server answers.** Moonruster reports itself as
  Moonraker `v0.11.0-3-g9e676eb`, API 1.5.0, and HelixScreen talks to it like any Moonraker.
  Its `Server` header reads `Moonruster/<version>` if a bug report needs telling them apart.

## Notes

- `scripts/yocto-docker.sh` reads the cosmos checkout from `$YOCTO_COSMOS` (default
  `~/Code/Printing/yocto-cosmos`) and the helixscreen tree from `$HELIX_SRC` (default: the
  script's own repo). From a worktree it also mounts the main tree so `lib/` symlinks resolve.
- `-Wno-psabi` is on for the `yocto` target (top of `Makefile`), so ARM psABI-transition notes
  from the Cortex-A7 hard-float cross build do not trip `-Werror`.

## Centauri Carbon 2 on COSMOS

COSMOS 26.10.0 added the Centauri Carbon 2 (`meta-opencentauri/conf/machine/centauri-carbon-2.conf`,
an Allwinner R528 like the CC1, `cortexa7thf-neon-vfpv4`). The installer's `update-cosmos`
check sends it the `cc1` build; nothing has run on one yet, so the screen, its touch and the
memory headroom are unverified (`docs/user/guide/install-cc2.md`).

At runtime the board is `Board::Cc2` when the device tree model names a "Centauri Carbon 2"
(`src/platform/board_identity.cpp#resolve_with_evidence`). What differs from the CC1, from
COSMOS's `elegoo-centauri-carbon2.dts`: a 5.0" 532x300 MIPI DSI panel in place of the 4.3"
480x272 RGB one, and a Sitronix ST77922 touch controller in place of the Goodix. Its defaults
are `assets/config/presets/cc2.json`, without the CC1 panel's white balance. In-app rollback is
off until a device run proves it (`src/update/update_rollback.cpp`, `kRollbackProvenPlatforms`).

Detection (`assets/config/printer_database.json`, `elegoo_centauri_carbon_2`): the COSMOS macros
ship on both models. The CC2's own `macros.cfg` defines `M6211` and `G180` and its `machine.cfg`
`[canvas_filament_sensor]` (removed again by `canvas.cfg`); the CC1's `machine.cfg` defines
`[led hotend]`, which excludes the CC2 entry. `gcode_button toolhead_front_cover_detection` is not
a CC2 signal: the CC1's `canvas-toolhead.cfg` adds it too. The hostname names no model: the real
CC1 capture reports COSMOS's image default, `cosmos`, so the hostname rows catch only a renamed
machine. The load cell and CoreXY rows are corroborating there, so a generic CoreXY load-cell
printer does not tie the CC1 and CC2 entries. The open-frame Centauri 2 runs the same image (`enclosed = False`), reports
the same objects and identifies as this (enclosed) entry. Only `enclosed.cfg`'s objects
(`servo case_servo`, `fan_generic aux_fan` / `case_fan`, `led case`, `temperature_sensor chamber`)
separate the two, and on the open frame by their absence, which an `object_exclude` cannot test. The CANVAS itself: `FILAMENT_BACKEND_AFC.md` § "Elegoo CANVAS".
