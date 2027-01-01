# Installing HelixScreen on a Raspberry Pi or Other Klipper Host

This page is for printers whose Klipper runs on a separate computer with a touchscreen attached: a Raspberry Pi, a BTT CB1, CB2 or Manta, an Orange Pi, a Radxa board, a BTT Pad 7, or an x86 PC running Debian or Ubuntu. That covers Voron, RatRig, Sovol SV06 and SV08, and most self-built printers. You can install from a terminal on the host, or with the [HelixScreen easy installer](https://helixscreen.org/installer/) from your computer.

> **Want HelixScreen in a window on your desktop PC instead?** That is a separate package that leaves your desktop alone: see [Run HelixScreen in a Window on a Linux Desktop](install-linux-desktop.md).

> **No screen on the printer, or one screen for several printers?** Put HelixScreen on a separate device instead: see [Remote Screen Setup](../INSTALL.md#remote-screen-setup-run-on-a-separate-device).

## Getting started

1. Make sure Klipper and Moonraker already work on the host (MainsailOS, FluiddPi and KIAUH setups all qualify), and that the host runs Debian 11 (Bullseye) or newer.
2. Sign in to the host over SSH, for example `ssh pi@mainsailos.local`.
3. Run the installer:
   ```bash
   curl -sSL https://releases.helixscreen.org/install.sh | sh
   ```
   It picks the right build for your board, shows its plan and asks `Continue? [Y/n]`. It stops KlipperScreen or any other screen program it finds, installs HelixScreen, and starts it.
4. Finish the setup wizard on the touchscreen: see [First-Time Setup](getting-started.md#first-time-setup).
5. If the picture is rotated or the touch is off, see [Display Configuration](#display-configuration) and [Touch Calibration](touch-calibration.md).

6. If you use OrcaSlicer, set your printer profile's **Printer Agent** to **Moonraker**, or your spools will not sync. See [Filament Sync with OrcaSlicer](orca-filament-sync.md#set-printer-agent-to-moonraker).

The rest of this page covers each step in detail, the easy installer, service control, displays, updating and removing HelixScreen.

---

## What You Need

- **Hardware:**
  - A Raspberry Pi 3, 4, 5 or Zero 2 W, or a BTT CB1/CB2. A Pi 3 or Zero 2 W is plenty for HelixScreen itself; a faster board only helps the rest of your setup (cameras and the like)
  - 64-bit or 32-bit Raspberry Pi OS / MainsailOS
  - A touchscreen (HDMI or DSI)
  - A network connection (Ethernet or WiFi)
- **Software:**
  - Klipper and Moonraker installed and printing from Mainsail or Fluidd
  - SSH access to the board
  - **Debian 11 (Bullseye) or newer.** See the OS version note below
  - About 100 MB of free disk space

> **32-bit or 64-bit:** the installer checks which system you run and downloads the matching build. You do not need to choose.

> **OS version: Bullseye or newer.** The Raspberry Pi builds need glibc 2.31, the version in Debian 11 (Bullseye). On Debian 10 (Buster) the program does not start, and fails with an error such as `version 'GLIBC_2.29' not found`. Check yours with:
>
> ```bash
> ldd --version | head -1        # glibc version
> cat /etc/os-release | head -2  # distro release
> ```
>
> This mostly affects stock printer images that still ship Buster. If you cannot upgrade the OS, see [TROUBLESHOOTING: binary won't start](../TROUBLESHOOTING.md#binary-wont-start-glibc-version-not-found).

---

## From the Command Line

### Step 1: Connect to Your Pi

Open a terminal on your computer and SSH into the Pi:

```bash
ssh pi@mainsailos.local
# Or use its IP address:
ssh pi@192.168.1.xxx
```

Use the user name and password you set when you prepared the Pi's SD card.

### Step 2: Run the Installer

```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh
```

The installer:

1. Detects your board, 32-bit or 64-bit system, and Klipper setup
2. Downloads the matching release
3. Turns off other screen programs, such as KlipperScreen
4. Installs HelixScreen (see [Where it installs](#where-it-installs))
5. Sets up and starts the `helixscreen` service
6. Adds HelixScreen to Moonraker's update manager, so you can update it from Mainsail or Fluidd while you follow the Stable channel
7. Installs `libturbojpeg` when it is missing, which speeds up the camera view

It prints its plan first and asks `Continue? [Y/n]`. To see the plan without changing anything:

```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh -s -- --dry-run
```

To watch every detail as it happens:

```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh -s -- --verbose
```

#### Where it installs

On a Klipper host, HelixScreen installs in the home folder of the user Klipper runs as, for example `/home/pi/helixscreen`. That is true even when you run the installer as root. An existing install is always updated where it is. Only when there is no Klipper user does it install to `/opt/helixscreen`. `INSTALL_DIR` overrides this (see [Installer options](installer-reference.md#installer-options)).

Your settings live in Klipper's config folder, at `~/printer_data/config/helixscreen/settings.json`, so you can see and edit them from Mainsail or Fluidd. The install's own `config` folder links to them.

### Step 3: Complete the Setup Wizard

When the installer finishes, HelixScreen starts and the setup wizard appears on the screen. See [First-Time Setup](getting-started.md#first-time-setup).

Every run writes a log you can read from Mainsail or Fluidd, and the installer can also install a release you downloaded: see the [Installer Reference](installer-reference.md#installer-log).

---

## With the Easy Installer

The [easy installer](https://helixscreen.org/installer/) is a desktop app for Windows, macOS and Linux. It finds the host on your network, signs in over SSH and installs or updates HelixScreen for you. It can also remove HelixScreen, back up the host and restore a backup. It handles ARM boards only and does not handle the Sovol SV08, so on an x86 PC or an SV08 use the [command-line install](#from-the-command-line).

### What it needs

- A host running Klipper and Moonraker, switched on and on the same network as your computer
- SSH access to it, with a login that can use `sudo`
- A 64-bit (`aarch64`) or 32-bit (`armv7l`) ARM board. The installer picks the matching build for you
- A board the installer recognizes: Raspberry Pi, BigTreeTech CB1/CB2, Orange Pi, Radxa or Rock boards. It does not guess at a board it does not know; it stops and points you to the command-line guide

### Signing in

There is no factory password on a Klipper host, so the installer always asks for a login.

**With a password:** type the user name and password. You get three tries.

**With an SSH key:** if the installer finds a key on your computer, a "Use my SSH key instead of a password" box appears. It tries, in this order:

1. Keys held by your SSH agent (the OpenSSH agent on Windows, `ssh-agent` or your desktop's agent on macOS and Linux)
2. The key files in your `.ssh` folder, in the order `id_ed25519`, `id_ecdsa`, `id_rsa`

If a key file is protected by a passphrase, a "Key passphrase" field appears. Type the passphrase you chose when you made the key, or leave it empty if the key has none. A key held in your agent is already unlocked and needs no passphrase.

Keys with other file names are not read. Add them to your agent first (`ssh-add ~/.ssh/my_key`) and the installer uses them.

The password and passphrase are used for this install only and are never saved to disk, to the logs or to the support bundle.

### The sudo password

Installing needs root. If you sign in as `root`, or the account has passwordless sudo, nothing more is asked. Otherwise:

- Signed in with a **password:** the installer gives that password to sudo without asking again. If sudo rejects it (the account's sudo password differs from its login password), the install stops; sign in with an SSH key instead and the installer asks for the sudo password separately.
- Signed in with an **SSH key:** the installer has no password to give, so it asks for the account's password on a screen titled "Your printer needs your password". It checks the password with sudo before anything is uploaded and asks again if sudo refuses it, three tries in all.

If sudo cannot be used at all, the installer tells you to sign in as root or give the account sudo rights, or to use the [command-line install](#from-the-command-line).

### Installing and updating

On a host without HelixScreen, the easy installer installs the newest stable release. The setup wizard then appears on the touchscreen.

On a host that already has HelixScreen, it updates instead:

- It never installs an older version over a newer one, including a development build newer than any release.
- It follows the version you have, not the **Update Channel** setting. A stable install is offered stable releases. If a prerelease is installed, it is offered the newest of beta and stable, so a beta tester reaches the stable release once it is out.
- It reads the installed version from the running HelixScreen. If it cannot tell what is installed, it refuses to update and tells you to reinstall following the guide, because it could otherwise put an older release over a newer one.
- When nothing newer exists, it says HelixScreen is up to date and changes nothing.

### Removing, backing up and restoring

- **Remove HelixScreen** appears on a host that has HelixScreen. It backs up the host first, then removes HelixScreen and puts back the screen the host had before it.
- **Back up this printer** copies print history, settings and config to your computer and to the `.helix_backups` folder on the host.
- **Restore from a backup** writes one of those backups back.

---

## Service Control and Logs

HelixScreen runs as the `helixscreen` systemd service and starts at boot. Day-to-day control:

```bash
sudo systemctl restart helixscreen    # restart (after config changes)
sudo systemctl stop helixscreen       # stop
sudo systemctl start helixscreen      # start
sudo systemctl status helixscreen     # is it running?
sudo journalctl -u helixscreen -f     # follow live logs
```

If it does not start at boot, check `sudo systemctl is-enabled helixscreen` (it should print `enabled`) and run `sudo systemctl enable helixscreen` if it does not.

The installer turns off other screen programs it finds. To turn off KlipperScreen by hand:

```bash
sudo systemctl stop KlipperScreen
sudo systemctl disable KlipperScreen
```

Printers that do not use systemd (K1, K2, Adventurer 5M and 5X, Centauri Carbon, Snapmaker U1) have their own start and stop commands in their install guides.

---

## Display Configuration

### HDMI Displays

Most HDMI touchscreens work without any setup. If touch does not respond:

1. Check that the display's USB cable (it carries the touch signal) is plugged into the Pi
2. Check that the touchscreen shows up as an input device:
   ```bash
   ls /dev/input/event*
   ```

### Official Raspberry Pi Touchscreen (DSI)

The official Pi touchscreen on the DSI connector is detected automatically. To turn the picture, see [Screen Rotation](#screen-rotation).

### SPI Displays

Small SPI screens need a driver set up in the Pi's boot configuration before any program can use them. Follow your display maker's instructions, or the [MainsailOS documentation](https://docs.mainsail.xyz/), then install HelixScreen.

### BTT Pad 7 and Similar All-in-One Pads

The BTT Pad 7 and similar Klipper pads combine the computer and touchscreen in one housing, with the display and touch already set up. HelixScreen detects and uses them automatically.

### Screen Rotation

The easiest way: **Settings > Display > Screen Rotation**. Pick Normal, 90° Clockwise, 180° Upside Down or 270° Clockwise, then restart HelixScreen. Touch follows the rotation by itself.

If the display can rotate itself, that costs nothing, so prefer it:

- A monitor with a rotation option in its own menu
- A Pi DSI panel, which the kernel can turn: add `video=DSI-1:panel_orientation=upside_down` to /boot/firmware/cmdline.txt. HelixScreen notices this on first start. See [TROUBLESHOOTING: display upside down or rotated](../TROUBLESHOOTING.md#display-upside-down-or-rotated)

Before HelixScreen starts the first time, you can also set the rotation in `settings.json`:

```json
{
  "display": {
    "rotate": 180
  }
}
```

Valid values: `0`, `90`, `180`, `270`.

### Display Backends: DRM vs Framebuffer

HelixScreen draws to the screen through DRM when the board supports it. DRM shows each frame in step with the display, which avoids tearing, and builds with GPU support also use it to speed up drawing and rotation. On boards without DRM, HelixScreen uses the plain framebuffer (`fbdev`). When the screen is rotated and the display hardware cannot rotate it, a build without GPU support switches to the framebuffer automatically.

DRM works on the Raspberry Pi 3B+, 4 and 5, and BTT CB1 and CB2 boards, with HDMI or DSI displays.

To force one, add a line to `helixscreen.env` in HelixScreen's config folder (on a Pi, `~/printer_data/config/helixscreen/helixscreen.env`, also editable from Mainsail or Fluidd):

```ini
HELIX_DISPLAY_BACKEND=fbdev
```

Then restart HelixScreen:

```bash
sudo systemctl restart helixscreen
```

Valid values: `drm` (in step with the display, no tearing), `egl` (DRM with GPU drawing, on builds that have it) and `fbdev` (works almost everywhere). Remove the line to go back to automatic.

On a Raspberry Pi 5, if HelixScreen picks the wrong display, add `HELIX_DRM_DEVICE=/dev/dri/card1` (DSI) or `HELIX_DRM_DEVICE=/dev/dri/card2` (HDMI) to the same file. See [CONFIGURATION.md](../CONFIGURATION.md#display-settings) for every display setting.

### Raspberry Pi 5 Display Devices

A Pi 5 has several display devices. HelixScreen picks the right one by itself. If it picks the wrong one, set it in `settings.json`:

```json
{
  "display": {
    "drm_device": "/dev/dri/card1"
  }
}
```

On a Pi 5, `/dev/dri/card1` is usually the DSI touchscreen and `/dev/dri/card2` the HDMI output. `/dev/dri/card0` is the 3D engine and drives no display.

### Low Memory Systems (Pi 3, Pi Zero 2 W)

HelixScreen is built for small boards. If memory is still tight:

1. Turn off the camera stream if you do not need it. It is usually the biggest user of memory on a small Pi
2. Turn off other services you do not use

---

## Updating

**Settings > Updates** installs new versions from the touchscreen, and Mainsail and Fluidd list HelixScreen in their update manager while you follow the Stable channel. From a terminal on the host:

```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh -s -- --update
```

[Upgrading](../UPGRADING.md) covers what an update keeps and how to go back to an earlier version.

---

## Uninstalling

```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh -s -- --uninstall
```

This removes HelixScreen and turns your previous screen program, such as KlipperScreen, back on. Your settings in `~/printer_data/config/helixscreen/` stay, so a later reinstall picks them up. To remove HelixScreen without the installer, see [Uninstalling by Hand](installer-reference.md#uninstalling-by-hand).

---

## If the Easy Installer Stops

| What it says | What to do |
|--------------|------------|
| It does not recognize this computer's board | Use the [command-line install](#from-the-command-line) |
| There is no HelixScreen build for this CPU | [What You Need](#what-you-need) lists the supported boards |
| HelixScreen does not appear on the screen | Give it five minutes, then run `sudo systemctl status helixscreen` and `sudo journalctl -u helixscreen -n 100` on the host |

## See also

- [Installer Reference](installer-reference.md): every installer option, the install log, installing a downloaded release
- [Remote screen setup](../INSTALL.md#remote-screen-setup-run-on-a-separate-device): a screen device that drives a printer somewhere else
- [Run HelixScreen in a window on a Linux desktop](install-linux-desktop.md): the app on your desktop PC instead of a touchscreen
