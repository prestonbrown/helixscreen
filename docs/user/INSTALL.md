# HelixScreen Installation Guide

This guide gets HelixScreen onto your printer's touchscreen, or onto a separate screen that controls your printer over the network. Start with [Where Will HelixScreen Run?](#where-will-helixscreen-run): each kind of setup has its own guide with the exact steps.

If you are a developer building from source, see [DEVELOPMENT.md](../devel/DEVELOPMENT.md) instead.

---

## Where Will HelixScreen Run?

| Your setup | Follow |
|------------|--------|
| A printer with its own touchscreen (Creality K1 and K2, Flashforge, Elegoo, QIDI, Snapmaker U1 and others). HelixScreen replaces the stock screen program | Your printer's guide in [Which printer are you installing on?](#which-printer-are-you-installing-on) |
| A Klipper computer with a touchscreen attached: a Raspberry Pi, BTT CB1/CB2 or Pad 7, or an x86 PC | [Raspberry Pi and Other Klipper Hosts](guide/install-generic.md) |
| A screen on its own, controlling a printer over the network: for a printer without a screen, one in another room, or one screen for several printers | [Remote Screen Setup](#remote-screen-setup-run-on-a-separate-device), then the guide for your device |
| An Android phone, tablet or TV | [Android](guide/install-android.md) |
| An iPhone or iPad | [iPhone and iPad](guide/install-ios.md) (beta, through TestFlight) |
| A BigTreeTech K-Touch | [K-Touch](guide/install-esp32.md) (beta firmware) |
| A Linux desktop or laptop, with HelixScreen in a window | [Linux Desktop](guide/install-linux-desktop.md) |
| A home server, NAS or Unraid box, with HelixScreen in a browser | [Docker](guide/install-docker.md) |

**No terminal needed on many of these printers:** the [easy installer](#easy-installer-desktop-app), a desktop app for Windows, macOS and Linux, installs HelixScreen for you.

---

## Quick Start

There are two ways to install. Both give you the same HelixScreen.

| | Good for | Which printers |
|---|---|---|
| **[Easy installer](#easy-installer-desktop-app)** | Anyone who would rather not use a terminal | The ones in [its table](#what-the-easy-installer-can-do-for-each-printer) |
| **[Command line](#from-the-command-line)** | Anyone comfortable with SSH | Every supported printer |

### Easy installer (desktop app)

The HelixScreen easy installer runs on a Windows, macOS or Linux computer. [Download it](https://helixscreen.org/installer/), switch your printer on, and open the app. It looks for printers on your network, shows the ones it knows how to handle, and walks you through the rest. It signs in to the printer over SSH, with a password or your SSH key. When it is not sure what a printer is, it stops and changes nothing, and it never installs an older version of HelixScreen over a newer one. A new install takes the newest stable release, and an update follows the version you have: a stable release gets the newest stable, a beta the newest beta or stable.

**Opening it the first time:**

- **macOS** (universal `.dmg`, signed and notarized by Apple): macOS asks once whether to open an app downloaded from the internet. Click **Open**. If macOS asks to let the app find devices on your local network, click **Allow**.
- **Windows** (`.exe` or `.msi`, not signed): at "Windows protected your PC", click **More info**, then **Run anyway**.
- **Linux** (`.AppImage`, `.deb` or `.rpm`, for x86-64 and ARM64): install or run it as you would any other package of that kind.

The `.dmg`, `.exe` and `.AppImage` copies update themselves. A copy installed from a `.msi`, `.deb` or `.rpm` tells you when a new version is out, and you install it over the old one from the [download page](https://helixscreen.org/installer/).

#### What the easy installer can do for each printer

| Printer | Install | Update | Remove | Back up / restore a backup |
|---------|---------|--------|--------|----------------------------|
| [Klipper host](guide/install-generic.md#with-the-easy-installer) on a 64-bit or 32-bit ARM board (not x86) | Yes | Yes | Yes | Yes / Yes |
| [QIDI Q2, Max 4, Plus 5](guide/install-qidi.md#with-the-easy-installer) | Yes | Yes | Yes | Yes / Yes |
| [Creality K1, K1C, K1 Max](guide/install-k1.md#with-the-easy-installer) already on Simple AF or rooted with Moonraker | Yes | Yes | Yes | Yes / Yes |
| [Creality K2, K2 Plus, K2 Pro](guide/install-k2.md#with-the-easy-installer) | No | Yes | No | No / No |
| [Flashforge Adventurer 5M, 5M Pro](guide/install-ad5m.md#with-the-easy-installer) on Forge-X | No | Yes | Yes | Yes / No |
| [Elegoo Centauri Carbon](guide/install-cc1.md#with-the-easy-installer) on OpenCentauri COSMOS | Yes | Yes | Yes | Yes / Yes |
| [Flashforge Adventurer 5X](guide/install-ad5x.md#with-the-easy-installer) on ZMOD 1.7.5 or newer | Yes | Yes | Switches back to the printer's own screen; HelixScreen stays installed | Yes / Yes |
| [Flashforge Creator 5, 5 Pro](guide/easy-installer-unsupported.md#flashforge-creator-5) on Z-Mod 1.7.5 or newer | Yes | Yes | Switches back to Z-Mod's screen; HelixScreen stays installed | Yes / Yes |
| [BigTreeTech K-Touch](guide/install-esp32.md#with-the-easy-installer), over USB | Yes | Yes | No | No / No |

Before it removes HelixScreen, the app backs up the printer's print history, settings and config. You can choose to continue without that backup.

A printer the app recognizes but cannot handle gets a link to the guide that says what works instead. See [Printers the easy installer doesn't handle](guide/easy-installer-unsupported.md).

### From the command line

> **Run these commands on your printer's host, not on your own computer.**
>
> SSH into the computer that runs Klipper: a Raspberry Pi, a BTT CB1/CB2/Manta or similar. On all-in-one printers (Creality K1 and K2, Flashforge Adventurer 5M, and the others in the table below), SSH into the printer itself as root.

```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh
```

The installer works out what kind of printer or computer it is on, shows you its plan, and asks before it changes anything. It runs under `sh` or `bash`, including the minimal BusyBox shell many printers ship.

Some printers have no `curl`, or no secure download support at all. Their install guides give a plain-HTTP download command instead, or a two-step method: download the release on your computer, copy it to the printer, and install it there.

**KIAUH users:** HelixScreen is also available as a KIAUH extension. Run `kiauh` and find HelixScreen in the extensions menu. When the installer finds KIAUH, it registers the extension for you.

After installing, the [setup wizard](guide/getting-started.md#first-time-setup) appears on the screen.

---

## Which printer are you installing on?

The command line works on every supported printer, and the easy installer on many of them. Each family has its own prerequisites, install location, and service commands. Your printer's guide has all of them:

| Printer | Install guide |
|---------|---------------|
| Raspberry Pi, BTT CB1/CB2/Manta, x86 PC running Klipper | [Raspberry Pi and Other Klipper Hosts](guide/install-generic.md): from a terminal, or the [easy installer](guide/install-generic.md#with-the-easy-installer) on ARM boards |
| FLSUN T1 | [Raspberry Pi and Other Klipper Hosts](guide/install-generic.md): the standard installer over SSH |
| Artillery M1 Pro | [Raspberry Pi and Other Klipper Hosts](guide/install-generic.md): the standard installer over SSH. It stops the printer's own screen program |
| Sovol M1D Essential / Advanced | [Raspberry Pi and Other Klipper Hosts](guide/install-generic.md): the standard installer over SSH, HelixScreen 1.2 or newer. Read [what has been tried](guide/supported-printers.md#other-dedicated-builds) first |
| Creality K1 / K1C / K1 Max | [K1 Series Install](guide/install-k1.md): root access, then Simple AF or the Guilouz helper script |
| Creality K2 / K2 Plus / K2 Pro | [K2 Series Install](guide/install-k2.md): works on stock firmware. [Jacobean's firmware](https://jacob10383.github.io/k2-plus-custom-firmware/) for the K2 Plus and K2 Pro installs HelixScreen itself |
| Flashforge Adventurer 5M / 5M Pro | [Adventurer 5M Install](guide/install-ad5m.md): needs the Forge-X (recommended), ZMOD or Klipper Mod firmware mod first |
| Flashforge Adventurer 5X | [Adventurer 5X Install](guide/install-ad5x.md): needs the ZMOD firmware mod, then the easy installer or ZMOD's plugin list. [Kiln OS](https://github.com/kilnos-labs/kiln-os) comes with HelixScreen |
| Flashforge Creator 5 / Creator 5 Pro | The [Z-Mod wiki](https://wiki.zmod.link/C5PRO/): Z-Mod installs and updates HelixScreen itself. On [Reforge](https://github.com/Klipper4FlashForge/firmware), HelixScreen ships with the firmware. On [OpenCreator](https://opencreatorcfw.github.io/), choose HelixScreen as the touchscreen in its installer |
| Elegoo Centauri Carbon | [Centauri Carbon Install](guide/install-cc1.md): needs the OpenCentauri COSMOS firmware, 26.07.0 or newer |
| Elegoo Centauri Carbon 2 | [Centauri Carbon 2 Install](guide/install-cc2.md): needs OpenCentauri COSMOS with CC2 support |
| Creality Sonic Pad | [Sonic Pad Install](guide/install-sonicpad.md): needs the SonicPad-Debian firmware |
| QIDI Q2 / Max 4 / Plus 5 | [QIDI Install](guide/install-qidi.md): replaces QIDI's screen program. Read the QIDI Studio and cloud notice first |
| Snapmaker U1 | [Snapmaker U1 Install](guide/install-u1.md): stock firmware 1.2 or newer with Root access, or PAXX Extended Firmware |
| WonderMaker ZR Ultra-S | [ZR Ultra-S Install](guide/install-zr-ultra-s.md): stock firmware, HelixScreen 1.2 or newer. Read what the stock screen does in the background first |
| BigTreeTech K-Touch (standalone ESP32 screen) | [K-Touch Install](guide/install-esp32.md): beta firmware, flashed from your browser or over USB |
| A Linux desktop or laptop (HelixScreen in a window) | [Run HelixScreen in a Window on a Linux Desktop](guide/install-linux-desktop.md) |
| A home server, NAS or Unraid box (HelixScreen in a Docker container, used from a browser) | [Run HelixScreen in a Docker Container](guide/install-docker.md) |
| An Android phone, tablet or TV | [Android](guide/install-android.md) |
| An iPhone or iPad | [iPhone and iPad](guide/install-ios.md): beta, through TestFlight |

---

## Remote Screen Setup (Run on a Separate Device)

HelixScreen does **not** have to run on your printer. You can install it on another device with a display and have it control your printer over the network.

Choose this setup when:

- Your printer has no screen of its own, like many Vorons, RatRigs and other Klipper printers
- The printer is somewhere else: another room, a garage, a workshop
- You want one screen for several printers: the printer manager switches between every printer you add
- Your printer's own screen cannot be replaced (some QIDI models)

Good screen devices:

- A spare Raspberry Pi (3, 4, 5, Zero 2 W or CM4) with a touchscreen
- A Klipper pad or a small touchscreen PC
- A mini PC with an HDMI touchscreen
- Your Linux desktop or laptop, with HelixScreen in a window: see [Run HelixScreen in a Window on a Linux Desktop](guide/install-linux-desktop.md)
- An Android phone, tablet or TV: see [Android](guide/install-android.md)
- An iPhone or iPad: see [iPhone and iPad](guide/install-ios.md) (beta)
- A home server or NAS, with HelixScreen in a Docker container you open from a browser: see [Docker](guide/install-docker.md)
- A BigTreeTech K-Touch with the [ESP32 firmware](guide/install-esp32.md) (beta)

**How it works:** HelixScreen talks to your printer through Moonraker, Klipper's web API, which listens on port `7125` by default. It only needs to reach that port over the network.

**Steps:**

1. Install HelixScreen on the device that drives the display, not on the printer. A Raspberry Pi uses the [Raspberry Pi and Other Klipper Hosts](guide/install-generic.md) steps; the device needs no Klipper of its own.
2. Make sure the device is on the same network as your printer. From the device, `ping <printer-ip>` should get replies.
3. In the setup wizard, at [Step 4: Moonraker Connection](guide/getting-started.md#connection), pick your printer from the discovered list or enter its IP address (for example `192.168.1.50`), not `localhost`. Leave the port at `7125` unless you changed it.
4. The wizard tests the connection, then reads your printer's hardware as usual.

> **Point it at Moonraker, not at Mainsail or Fluidd.** HelixScreen uses Moonraker's port (`7125`), not the web interface's. The screen device does not need Mainsail or Fluidd at all.

To change the printer's address later, go to **Settings > Connection > Host**. To add another printer, use **Settings > Connection > Printers**.

A remote screen controls the printer just like one on the printer. Only the things that need to run on the printer itself, such as taking over the printer's own panel, do not apply.

---

## After Installing

- **The setup wizard** appears on the screen the first time HelixScreen starts. [First-Time Setup](guide/getting-started.md#first-time-setup) walks through every step.
- **Updating:** **Settings > Updates** on the screen, Mainsail or Fluidd's update manager (Stable channel only), or the installer with `--update`. [Upgrading](UPGRADING.md) has the details for every printer.
- **Every installer option**, the install log and installing a release you downloaded are in the [Installer Reference](guide/installer-reference.md).
- **Checking the install:** [Checking Your Installation](TESTING_INSTALLATION.md) confirms HelixScreen is installed where you expect, starts on its own and reaches your printer.
- **Trying a beta:** see [Beta Releases](guide/beta-features.md).

---

## Uninstalling

`--uninstall` removes HelixScreen and turns your previous screen program back on (KlipperScreen, the printer's stock screen, and so on):

```bash
curl -sSL https://releases.helixscreen.org/install.sh | sh -s -- --uninstall
```

It also removes HelixScreen's entry from Moonraker's update manager, its Moonraker plugin, its service and its caches. Your settings folder in Klipper's config (`printer_data/config/helixscreen/`) is left in place, so a later reinstall picks your settings up again. Delete that folder yourself if you want them gone.

Printers without `curl` have the installer inside the install folder; your printer's install guide has the exact command and any extra steps.

To remove HelixScreen without the installer, see [Uninstalling by Hand](guide/installer-reference.md#uninstalling-by-hand).

---

## Getting Help

If the install failed, read the [installer log](guide/installer-reference.md#installer-log) first. [Troubleshooting](TROUBLESHOOTING.md) covers connection, display and touch problems, and [Diagnostics](troubleshooting/diagnostics.md) shows how to send a debug bundle. Still stuck? Ask in the [HelixScreen Discord](https://discord.gg/RZCT2StKhr) or look through [GitHub Issues](https://github.com/prestonbrown/helixscreen/issues).

---

## Sections That Moved

Older links and bookmarks to this page land here. Each entry points to where the section lives now.

<a id="new-in-11"></a>
- New in 1.1: [Upgrading](UPGRADING.md#coming-from-10)

<a id="installer-options"></a>
- Installer options: [Installer Options](guide/installer-reference.md#installer-options)

<a id="installer-log"></a>
- Installer log: [Installer Log](guide/installer-reference.md#installer-log)

<a id="installing-from-a-downloaded-package"></a>
- Installing from a downloaded package: [Installing from a Downloaded Package](guide/installer-reference.md#installing-from-a-downloaded-package)

<a id="android-app-experimental"></a>
- Android app: [Installing HelixScreen on Android](guide/install-android.md)

<a id="kiosk-mode-a-tablet-that-boots-into-helixscreen"></a>
- Kiosk mode, a tablet that boots into HelixScreen: [Kiosk mode](guide/install-android.md#kiosk-mode-a-tablet-that-boots-into-helixscreen)

<a id="iphone-and-ipad-app"></a>
- iPhone and iPad app: [Installing HelixScreen on iPhone and iPad](guide/install-ios.md)

<a id="generic-linux-install-raspberry-pi-btt-x86"></a>
<a id="prerequisites"></a>
<a id="step-1-connect-to-your-pi"></a>
<a id="step-2-run-the-installer"></a>
<a id="step-3-complete-the-setup-wizard"></a>
- Generic Linux install (Raspberry Pi, BTT, x86): [Raspberry Pi and Klipper hosts](guide/install-generic.md)

<a id="where-it-installs"></a>
- Where it installs: [Where it installs](guide/install-generic.md#where-it-installs)

<a id="service-management"></a>
- Service management: [Service Control and Logs](guide/install-generic.md#service-control-and-logs)

<a id="raspberry-pi-5"></a>
- Raspberry Pi 5: [Raspberry Pi 5 Display Devices](guide/install-generic.md#raspberry-pi-5-display-devices)

<a id="low-memory-systems-pi-3-pi-zero-2-w"></a>
- Low memory systems (Pi 3, Pi Zero 2 W): [Low Memory Systems](guide/install-generic.md#low-memory-systems-pi-3-pi-zero-2-w)

<a id="first-boot--setup-wizard"></a>
<a id="step-1-touchscreen-calibration"></a>
<a id="step-2-language"></a>
<a id="step-5-printer-identification"></a>
<a id="step-6-heaters"></a>
<a id="step-7-fans"></a>
<a id="step-8-multi-filament-system-if-detected"></a>
<a id="step-9-leds-optional"></a>
<a id="step-10-filament-sensor-optional"></a>
<a id="step-11-input-shaping-optional"></a>
<a id="step-12-preferences"></a>
<a id="step-13-review"></a>
<a id="completion"></a>
- First boot and setup wizard: [First-Time Setup](guide/getting-started.md#first-time-setup)

<a id="step-3-network"></a>
- Wizard network step: [Network](guide/getting-started.md#network)

<a id="step-4-moonraker-connection"></a>
- Wizard Moonraker connection step: [Connection](guide/getting-started.md#connection)

<a id="display-configuration"></a>
<a id="hdmi-displays"></a>
<a id="official-raspberry-pi-touchscreen-dsi"></a>
<a id="spi-displays"></a>
<a id="btt-pad-7-and-similar-all-in-one-pads"></a>
- Display configuration: [Display Configuration](guide/install-generic.md#display-configuration)

<a id="screen-rotation"></a>
- Screen rotation: [Screen Rotation](guide/install-generic.md#screen-rotation)

<a id="display-backends-drm-vs-framebuffer"></a>
- Display backends, DRM vs framebuffer: [Display Backends](guide/install-generic.md#display-backends-drm-vs-framebuffer)

<a id="updating-helixscreen"></a>
<a id="in-the-app-preferred"></a>
<a id="from-mainsail-or-fluidd"></a>
<a id="from-the-command-line-1"></a>
- Updating HelixScreen: [Upgrading](UPGRADING.md)

<a id="check-your-version"></a>
- Check your version: [Checking Your Version](UPGRADING.md#checking-your-version)

<a id="with-the-installer-recommended"></a>
- Uninstalling with the installer: [Uninstalling](#uninstalling)

<a id="by-hand-generic-linux"></a>
- Uninstalling by hand: [Uninstalling by Hand](guide/installer-reference.md#uninstalling-by-hand)

<a id="for-image-builders-preinstalling-helixscreen"></a>
<a id="with-a-custompios-or-mainsailos-build"></a>
<a id="with-your-own-build-script"></a>
<a id="what-happens-at-build-time-and-at-first-boot"></a>
- For image builders: [For Image Builders](guide/installer-reference.md#for-image-builders-preinstalling-helixscreen)

<a id="check-the-logs-first"></a>
<a id="capturing-logs-for-a-bug-report"></a>
<a id="common-issues"></a>
<a id="still-stuck"></a>
- Logs, common issues and getting help: [Getting Help](#getting-help)

---

*Next: [User Guide](USER_GUIDE.md), to learn how to use HelixScreen*
