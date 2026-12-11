# Installing HelixScreen on the Elegoo Centauri Carbon 2

> **Untested.** Nobody on the HelixScreen team has run HelixScreen on a Centauri Carbon 2 yet. Everything below comes from the COSMOS firmware's published configuration, not from a working printer. **Ask on [Discord](https://discord.gg/RZCT2StKhr) before you flash**, and tell us how it goes.

The Centauri Carbon 2 (and the Centauri Carbon 2 Combo with its CANVAS four-color unit) can run HelixScreen the same way as the original [Centauri Carbon](install-cc1.md): flash the community [OpenCentauri COSMOS](https://docs.opencentauri.cc/klipper-conversion/cosmos/cosmos/) firmware, then install HelixScreen on top of it.

## Before You Flash COSMOS

- **COSMOS support for the CC2 is new.** It arrived in COSMOS 26.10.0, and the CC2 installers of that release were withdrawn afterwards because of a case that could brick the printer. Check the [COSMOS releases](https://github.com/OpenCentauri/cosmos/releases) and the OpenCentauri community for the current state before you flash. Don't flash a CC2 installer that the COSMOS project has withdrawn.
- Follow the OpenCentauri [install guide](https://docs.opencentauri.cc/klipper-conversion/cosmos/install/) for the CC2's own update file and steps; they differ from the Centauri Carbon's.
- Stock Elegoo firmware can't run HelixScreen: it has no SSH, Klipper or Moonraker.

## Installing HelixScreen

Once COSMOS runs on the printer, the steps are the Centauri Carbon's: [Step 2: Install HelixScreen](install-cc1.md#step-2-install-helixscreen). The installer recognizes COSMOS and installs the Centauri Carbon build. Service control, logs, updating and uninstalling work as on the [Centauri Carbon](install-cc1.md#service-control-and-logs).

What we don't know yet:

- whether the Centauri Carbon build drives the CC2's built-in screen correctly (its size, rotation and touch);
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
