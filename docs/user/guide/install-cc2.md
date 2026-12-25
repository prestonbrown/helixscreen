# Installing HelixScreen on the Elegoo Centauri Carbon 2

> **Untested.** Nobody on the HelixScreen team has run HelixScreen on a Centauri Carbon 2 yet. Everything below comes from the COSMOS firmware's published configuration, not from a working printer. **Ask on [Discord](https://discord.gg/RZCT2StKhr) before you flash**, and tell us how it goes.

The Centauri Carbon 2 (and the Centauri Carbon 2 Combo with its CANVAS four-color unit) can run HelixScreen the same way as the original [Centauri Carbon](install-cc1.md): flash the community [OpenCentauri COSMOS](https://docs.opencentauri.cc/klipper-conversion/cosmos/cosmos/) firmware, then install HelixScreen on top of it.

## Before You Flash COSMOS

- **COSMOS support for the CC2 is new.** It arrived in COSMOS 26.10.0, whose CC2 installers were withdrawn because of a case that could brick the printer; they returned in 26.10.1. Install 26.10.1 or newer, never a withdrawn installer.
- **Open-frame Centauri 2 owners, take care.** COSMOS 26.10.1 warns: "a bad batch has been identified of mainboards from Centauri 2 printers (Not Centauri Carbon 2) that will brick when installing COSMOS." If you have a Centauri 2 and could not recover a bricked board yourself, hold off, and check the [COSMOS releases](https://github.com/OpenCentauri/cosmos/releases) for a fix first.
- Follow the CC2 steps in the [COSMOS release notes](https://github.com/OpenCentauri/cosmos/releases) and the OpenCentauri [install guide](https://docs.opencentauri.cc/klipper-conversion/cosmos/install/): the CC2 installs from a `.zip.sig` file on a USB stick through the stock **offline updates** menu, which differs from the Centauri Carbon.
- **Keep `ELEGOO.txt`.** Flashing writes a backup of the printer's Elegoo credentials to the USB stick. You need it to go back to the stock firmware later. Keep a copy and don't share it.
- Stock Elegoo firmware can't run HelixScreen: it has no SSH, Klipper or Moonraker.

## Installing HelixScreen

Once COSMOS runs on the printer, the steps are the Centauri Carbon's: [Step 2: Install HelixScreen](install-cc1.md#step-2-install-helixscreen). The installer recognizes COSMOS and installs the Centauri Carbon build. Service control, logs, updating and uninstalling work as on the [Centauri Carbon](install-cc1.md#service-control-and-logs).

What we don't know yet:

- whether the CC2's built-in screen comes up the right way round, with touch lined up and natural colors. HelixScreen has defaults for this 5-inch 532x300 panel, but they come from COSMOS's configuration;
- how much memory is left for HelixScreen on the CC2.

If HelixScreen doesn't start on the built-in screen, uninstall it as the Centauri Carbon guide shows, and run HelixScreen on a separate screen instead ([Remote Screen Setup](../INSTALL.md#remote-screen-setup-run-on-a-separate-device)).

## Getting Started

HelixScreen recognizes a Centauri Carbon 2 on COSMOS by the printer's own COSMOS configuration. If it picks the wrong model, change it in the [Printer Manager](printer-manager.md).

- **Slice with the COSMOS printer profile.** As on the Centauri Carbon, COSMOS stops the printer on Elegoo's stock start G-code.
- **CANVAS:** on a Combo with CANVAS turned on in COSMOS, the four lanes appear in the Filament System panel. See [Elegoo CANVAS](filament.md#elegoo-canvas).

## See Also

- [Installing on the Centauri Carbon](install-cc1.md)
- [Supported printers](supported-printers.md#other-dedicated-builds)
- [Troubleshooting](../TROUBLESHOOTING.md)
