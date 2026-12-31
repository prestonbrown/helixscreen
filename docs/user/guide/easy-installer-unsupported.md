# Printers the Easy Installer Doesn't Handle Yet

The [HelixScreen easy installer](https://helixscreen.org/installer/) sends you to this page when it recognizes your printer but cannot do what you asked, for example with "This printer can't be set up automatically". It does this on purpose: when it isn't sure it has the right files for a printer, it changes nothing. Nothing on your printer was touched.

Each section says what works today.

## Snapmaker U1

Install by hand. The U1 needs SSH access, either from the **Root access** option on stock firmware 1.2 and newer or from PAXX Extended Firmware. The steps, firmware-upgrade notes and recovery are in the [Snapmaker U1 install guide](install-u1.md). Afterwards, HelixScreen updates from its own screen (**Settings > Updates**). If HelixScreen came with PAXX firmware as a firmware component, the firmware updates it instead.

## QIDI with a TJC screen

This covers the X-Smart 3, X-Plus 3, X-Max 3, Q1 Pro and Plus 4: their serial TJC display can't be driven by HelixScreen (see [Supported Printers](supported-printers.md#qidi-plus-4--q2--plus-5--max-4)). Use HelixScreen as a **remote screen** on a separate touchscreen device pointed at the printer's Moonraker: [Remote screen setup](../INSTALL.md#remote-screen-setup-run-on-a-separate-device). The Q2, Max 4 and Plus 5 run it on-device; see [QIDI](install-qidi.md).

## Sovol

The easy installer has no recipe for the Sovol SV08. HelixScreen supports it; follow the [Installation guide](../INSTALL.md) and the printer's entry in [Supported Printers](supported-printers.md), or run HelixScreen as a [remote screen](../INSTALL.md#remote-screen-setup-run-on-a-separate-device).

## Elegoo Neptune 4

Not installable on-device by the easy installer. HelixScreen works with the Neptune 4 as a [remote screen](../INSTALL.md#remote-screen-setup-run-on-a-separate-device) on a separate touchscreen device pointed at the printer's Moonraker.

## Elegoo Centauri Carbon

The easy installer handles a Centauri Carbon running the OpenCentauri COSMOS firmware: see [With the Easy Installer](install-cc1.md#with-the-easy-installer). Stock Elegoo firmware can't run HelixScreen, so flash COSMOS first. If the app stopped on a printer that already runs COSMOS, follow the [Centauri Carbon install guide](install-cc1.md) to install by hand.

## FlashForge Creator 5

HelixScreen runs on three replacement firmwares for the Creator 5 and Creator 5 Pro: Z-Mod, Reforge and OpenCreator. The easy installer works with Z-Mod only.

On **Z-Mod 1.7.5 or newer**, the easy installer (0.2.1 or newer) turns HelixScreen on, updates it, backs up the printer, restores a backup, and switches back to Z-Mod's own screen while keeping HelixScreen installed. If it turns your printer away, update Z-Mod and search again.

If HelixScreen does not appear after the app has restarted the printer:

- Wait five minutes: the printer restarts and then starts HelixScreen.
- Search again in the app. The printer can come back with a new network address.
- To get Z-Mod's own screen back, open Fluidd or Mainsail and run `DISPLAY_ON` in the console.

The app does not update HelixScreen on the Beta channel when Z-Mod's update manager has no `helixscreen` entry. Open **Settings > Updates** on the printer's screen instead. See the [Z-Mod wiki](https://wiki.zmod.link/C5PRO/) for Z-Mod itself.

**Reforge** ships HelixScreen with [the firmware](https://github.com/Klipper4FlashForge/firmware), so there is nothing to install.

On **[OpenCreator](https://opencreatorcfw.github.io/)**, choose HelixScreen as the touchscreen in OpenCreator's own installer. If it is already installed and another screen is showing, run `oc-switchscreen helix` over SSH.

## Anycubic Kobra

The Kobra needs a community firmware such as [Rinkhals](https://github.com/jbatonnet/Rinkhals) that provides Moonraker. With that in place HelixScreen can run as a [remote screen](../INSTALL.md#remote-screen-setup-run-on-a-separate-device) or on-device through the community firmware. See [Anycubic Kobra and ACE Pro](supported-printers.md#anycubic-kobra--ace-pro-and-sovol-sv06-ace) for what's supported.

## Something Else

Any Klipper printer can run HelixScreen as a remote screen, and a printer whose Klipper host is a Raspberry Pi or similar board can run it on that host: see [Installing on a Klipper host](install-generic.md). The full list is in [Supported Printers](supported-printers.md).
