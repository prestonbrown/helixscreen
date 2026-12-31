# iOS App

The iPhone and iPad app is a remote screen: it runs the full HelixScreen UI and talks to a
printer's Moonraker over the LAN, as the Android app does. It builds with CMake outside the
Makefile and shares the Android app's library list through `cmake/helix_app.cmake`. Beta
releases go to TestFlight; the app is not in the App Store yet
([user guide](../user/guide/install-ios.md)).

## Build

Needs a Mac with Xcode 27 or later (from April 2027 App Store Connect refuses a build made with an older SDK; CI uses 27.2), `cmake`, `ninja`, and GNU `make` 4.2 or newer
for the patch step (Apple's `/usr/bin/make` is 3.81; `brew install make ninja`).

```bash
git submodule update --init --recursive
make apply-patches                    # LVGL, libhv and SDL patches; idempotent
cmake -S ios -B build/ios-sim -G Ninja -DCMAKE_SYSTEM_NAME=iOS \
      -DCMAKE_OSX_SYSROOT=iphonesimulator -DCMAKE_OSX_ARCHITECTURES=arm64 \
      -DCMAKE_BUILD_TYPE=Debug
ninja -C build/ios-sim                # produces build/ios-sim/HelixScreen.app
```

The simulator build needs no signing. CI runs exactly this daily and on pull requests
(`build-ios` in `.github/workflows/apple.yml`) and runs no tests on the runner.

`ios/CMakeLists.txt` takes the bundle id from `HELIX_IOS_BUNDLE_ID` (`org.helixscreen.app`) and the
oldest supported iOS from `CMAKE_OSX_DEPLOYMENT_TARGET` (16.0).

### Running in the simulator

```bash
xcrun simctl boot "iPhone 16"                      # any installed device name or UDID
xcrun simctl install booted build/ios-sim/HelixScreen.app
xcrun simctl launch --console-pty booted org.helixscreen.app --test -vv
```

`--test` runs against the mock printer. Without it the app starts the setup wizard, where you
enter a real printer's address. Launch arguments after the bundle id reach the app; a variable
prefixed `SIMCTL_CHILD_` reaches its environment. The simulator never shows the Local Network
prompt, so discovery and connection to a real Moonraker are verified on a device.

## Bundle layout

The signed bundle is read-only, so what the app reads ships in it and only user data is written
elsewhere (`include/system/ios_storage.h#ios_storage_layout`):

| Where | What |
|-------|------|
| `HelixScreen.app/ui_xml/` | The XML UI, read in place. Translation files no locale loads are left out |
| `HelixScreen.app/assets/` | Images, sounds and data, read in place. `assets/fonts/*.c` and the paths `RELEASE_ASSETS_EXCLUDE` in `mk/cross.mk` names are left out |
| `Application Support/HelixScreen/HelixScreen/config/` | The live config (SDL's pref path: organization, then app name): `settings.json` and the user layer. Seeded on first launch and kept across app updates |
| App container (`$HOME`) | Cache and state, through their ordinary `$HOME` fallbacks |

`ios_configure_storage` (`src/platform/ios_storage.cpp`) points `HELIX_DATA_DIR` at the bundle and
`HELIX_CONFIG_DIR` at the config directory before the data root resolves. A variable already set
is kept, which is how a simulator launch overrides either one. The copy into the bundle is a
post-build step on the `main` target.

`ios/Info.plist.in` declares the orientations, `NSLocalNetworkUsageDescription`, and
`NSBonjourServices` for `_moonraker._tcp` (printers) plus `_ipp._tcp` and `_pdl-datastream._tcp`
(network label printers). Without those two keys, discovery and connections to LAN hosts fail
silently. A service type missing from `NSBonjourServices` cannot be browsed at all.

SDL is built with `SDL_HIDAPI` off. Its game controller driver links CoreBluetooth, and App Store
Connect warns (ITMS-90683) about an app that links it without `NSBluetoothAlwaysUsageDescription`.
CI fails if the app links CoreBluetooth.

`ITSAppUsesNonExemptEncryption` is false: the app uses only the encryption iOS itself provides
(HTTPS through `NSURLSession`), so TestFlight does not ask about export compliance on each upload.

## Discovery

Sending multicast through BSD sockets on a real device needs the
`com.apple.developer.networking.multicast` entitlement, which Apple grants by hand, and the
simulator does not enforce it. So the iOS build does not compile the raw-socket
`src/network/mdns_discovery.cpp`; `ios/ios_mdns_discovery.mm` implements the same `MdnsDiscovery`
instead. Network.framework's `nw_browser` browses for the service, and `dns_sd` resolves each
instance to its host, port, TXT record and addresses. Both go through mDNSResponder and need only
`NSBonjourServices` and the Local Network permission, no entitlement. The printer list is built by
the shared helpers in `include/bonjour_printers.h`, which pick an IPv4 address (a LAN one
before a link-local one, loopback last; IPv6 never). The LAN sweep (`include/lan_sweep.h`) runs as on every other
platform: its unicast TCP connects need no entitlement.

The simulator shows no Local Network prompt. On a device the first browse raises it, and while it
is denied the browser waits and the list stays empty (`Browse for ... waiting` in the log).

## Orientation and safe area

- **Info.plist:** iPhone allows portrait and both landscapes; iPad allows all four, upside-down
  portrait included.
- **Screen Orientation setting** (Auto, Landscape, Portrait) narrows that set through
  `SDL_HINT_ORIENTATIONS` (`helix::sdl_orientations_for`). Without the hint SDL allows only the
  shape of the window it created.
- **At launch** `init_display` sets the hint from settings.json before SDL creates the window, so
  the app opens in an allowed orientation. A later change goes through
  `helix::ios_set_orientations` (`ios/ios_orientation.mm`), which has UIKit re-read the set at once.
- **A turn** is a window resize: the SDL driver resizes LVGL's canvas and the layout rebuilds
  through the runtime rotation path (#1261), as on Android.
- **Safe area:** the canvas fits inside all four insets (`helix_render_safe_placement`,
  `src/platform/render_scale.cpp`) and the SDL driver places it there by hand, because SDL would
  center it on the whole screen. Insets come from `ios/ios_safe_area.m`.

## Platform model

The build defines `HELIX_PLATFORM_IOS`, and its platform key is `"ios"`
(`src/platform/platform_table.cpp`). Android and iOS are both sandboxed store apps: the OS owns
the network, power and storage, there is no shell, and the app cannot spawn processes. Code that
means that asks one question, `helix::is_sandboxed_app_platform()` (`include/platform_info.h`) at
runtime or `HELIX_SANDBOXED_APP_BUILD` (`include/platform_build.h`) at compile time, never
`__ANDROID__` or `__APPLE__` alone. `__APPLE__` also covers iOS, so macOS-only code tests
`HELIX_MACOS_BUILD`.

An app update is not an installer run: `installs_from_release_asset` is false for `"ios"`, so the
update check points at the App Store or TestFlight listing and never downloads a release asset.

HTTPS (update check, telemetry, https camera snapshots) goes through `NSURLSession` in
`ios/ios_https.mm`, because libhv is built without SSL here.

## Build number

`CFBundleVersion` is the Android versionCode packing of `VERSION.txt`, from
`scripts/android-version-code.sh`; `ios/CMakeLists.txt` calls it and nothing else computes it.
The number only goes up, and a prerelease sorts below the release it leads to.
`CFBundleShortVersionString` is `major.minor.patch`.

## Signing and release

A device build needs an Apple Developer Program membership. The release workflow's iOS jobs
(`ios-config`, `build-ios`, `publish-ios` in `.github/workflows/release.yml`) stay inert until all
six repository secrets exist, as `publish-android` does without `PLAY_SERVICE_ACCOUNT_JSON`:

| Secret | Holds |
|--------|-------|
| `IOS_CERTIFICATE_P12_BASE64` | The Apple Distribution certificate and its private key, `base64` of the `.p12` |
| `IOS_CERTIFICATE_PASSWORD` | The `.p12` password |
| `IOS_PROVISIONING_PROFILE_BASE64` | An App Store provisioning profile for `org.helixscreen.app`, `base64` of the file |
| `APP_STORE_CONNECT_KEY_ID` | The App Store Connect API key id |
| `APP_STORE_CONNECT_ISSUER_ID` | The issuer id shown beside the keys |
| `APP_STORE_CONNECT_API_KEY` | The text of the `.p8` key file |

Once configured:

- **Build.** `build-ios` runs on every release and on a `workflow_dispatch` dry run. It makes the
  same Ninja build as the simulator with `-DCMAKE_OSX_SYSROOT=iphoneos -DCMAKE_BUILD_TYPE=Release`,
  then signs by hand: it fills in the Info.plist keys App Store Connect expects from Xcode
  (`DTPlatformName`, `DTSDKBuild`, `DTXcode`, `MinimumOSVersion` and the rest, each only when the
  build did not write it), embeds the provisioning profile as `embedded.mobileprovision`, runs
  `codesign` with the profile's entitlements and the Apple Distribution identity from a
  throwaway keychain, and zips the bundle as `Payload/HelixScreen.app` into an IPA. The IPA is
  the `release-ios` artifact, so a dry run proves it before any tag. An Xcode-generated CMake
  project is not used: its archive action never writes the static libraries it links.
- **Validate.** On a dry run, `altool --validate-app` runs App Store Connect's upload checks on
  the IPA (SDK floor, required Info.plist keys, signature) without uploading anything.
- **Publish.** `publish-ios` uploads that IPA to TestFlight with `xcrun altool`. It runs only
  after the GitHub release is published, because App Store Connect never accepts a build number
  twice. Stable and beta releases upload; dev-channel alphas do not. A beta's build number
  sorts below the stable release it leads to, so a beta upload never blocks that release's.
  Which TestFlight build goes to App Store review is chosen in App Store Connect.

## Not supported

- **Plugins.** App Store rule 2.5.2 forbids downloading executable code, so nothing installs at
  runtime.
- **Host terminal and anything that runs a program.** iOS has no `fork`, `exec`, `system` or
  `popen`; the child-process paths are compiled out.
- **Timelapse playback.** `HELIX_HAS_TIMELAPSE_VIEWER` is 0 in this build: the viewer is
  compiled out because an iOS app can spawn no ffmpeg process and has no platform frame source.
- **Power controls for the device itself.** An app cannot shut down or restart the phone, so power
  controls act on the printer only.
