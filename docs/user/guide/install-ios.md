# Installing HelixScreen on iPhone and iPad

HelixScreen runs on iPhone and iPad as a remote screen, like the [Android app](install-android.md): it talks to your printer's Moonraker over your network and installs nothing on the printer.

> **This is a beta, through Apple's TestFlight.** The app is not in the App Store yet. Betas go out through TestFlight, Apple's app for trying apps before they are released.

## What You Need

- An iPhone or iPad on iOS or iPadOS 16 or newer
<!-- TODO(Preston): confirm 16.0 as the minimum users should be told (ios/CMakeLists.txt sets the deployment target to 16.0). -->
- The phone or tablet on the same network as your printer
- Your printer's IP address, if HelixScreen does not find the printer by itself

## Installing

<!-- TODO(Preston): the public TestFlight invitation link goes here once Beta App Review has passed. -->

1. Install **TestFlight** from the App Store.
2. Open the HelixScreen TestFlight invitation link on the phone or tablet. Ask in the [HelixScreen Discord](https://discord.gg/RZCT2StKhr) for the link.
3. Tap **Accept**, then **Install**.
4. Open HelixScreen. The first time it looks for printers, iOS asks whether HelixScreen may find devices on your local network. Tap **Allow**, or it can't find or reach your printer.

## First Run

The setup wizard skips the network step. At its [Connection step](getting-started.md#connection), pick your printer from the discovered list, or enter its IP address (for example `192.168.1.50`) and leave the port at `7125`.

## Good to Know

- **Updates come from TestFlight.** **Settings > Updates** has no channel to pick. TestFlight shows each new beta, and installs it by itself if you let it.
- **It turns with the device.** **Settings > Display > Screen Orientation** keeps it in landscape or portrait instead.
- **Some things an app on a phone can't do:** plugins, the host terminal, and shutting down or restarting the device it runs on. The power controls act on the printer only.
- **If it can't find your printer,** check **Settings > Privacy & Security > Local Network** on the device and turn HelixScreen on.

## See Also

- [Remote screen setup](../INSTALL.md#remote-screen-setup-run-on-a-separate-device)
- [Getting Started](getting-started.md): the setup wizard
