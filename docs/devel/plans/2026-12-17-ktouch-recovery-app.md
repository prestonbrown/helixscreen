# K-Touch recovery app and single-slot layout

Ships in 1.2.0-beta.1. Branch `feature/ktouch-recovery-app`, built in CI as `train/ktouch-recovery-app`.

## Goal

Grow the K-Touch app slot from 6.5 MB to 11.5 MB by replacing the two A/B app slots with one large
app slot (`ota_0`) and a small recovery app in the `factory` partition. Recovery installs every
update, brings WiFi up on a device that has none, and reinstalls a working release when an update
fails to start. Nothing but USB ever writes the recovery partition, so it is always there to fall
back to.

## Layout

The bootloader stays stock IDF and fits at 0x0 below the table at 0x8000, so the table, `nvs`,
`otadata`, `storage` and `cfg` keep their offsets. Saved WiFi and settings survive a `@flash_args`
reflash; the factory image (`write_flash 0x0`) still erases WiFi, and recovery then sets it up.

| Name | Type | SubType | Offset | Size | |
|---|---|---|---|---|---|
| nvs | data | nvs | 0x9000 | 0x6000 | unchanged |
| otadata | data | ota | 0xf000 | 0x2000 | unchanged |
| phy_init | data | phy | 0x11000 | 0x1000 | unchanged |
| recovery | app | factory | 0x20000 | 0x180000 (1.5 MB) | was the start of ota_0 |
| ota_0 | app | ota_0 | 0x1a0000 | 0xb80000 (11.5 MB) | the HelixScreen app |
| storage | data | spiffs | 0xd20000 | 0x2c0000 | unchanged |
| cfg | data | spiffs | 0xfe0000 | 0x20000 | unchanged, ends at 0x1000000 |

Budgets (slot minus 100 KiB, as `size_budget.json` does today): app 11,956,224 B (was 6,713,344);
recovery 1,470,464 B. The recovery partition is sized before CI measured the recovery image; if it
comes in well under 1 MB, shrink it to 0x140000 and give ota_0 the difference before beta.1 ships,
since the table is fixed once it is in users' hands.

## Boot flow

The IDF bootloader picks the slot (`bootloader_utility_get_selected_boot_partition`, v5.5.5):

- **otadata blank** (fresh USB flash, or the main app handing off an update): boots `factory`, the
  recovery app.
- **otadata selects ota_0, state NEW**: marks it PENDING_VERIFY and boots ota_0.
- **ota_0 PENDING_VERIFY at boot** (the last start never confirmed): marks it ABORTED. With no other
  valid entry it falls back to `factory`.
- **ota_0 INVALID** (the app called `esp_ota_mark_app_invalid_rollback_and_reboot`, which
  `esp_ota_check_rollback_is_possible` allows because `factory` holds a valid image): boots
  `factory`.
- **ota_0 selected but its image does not verify** (corrupt flash): `bootloader_utility_load_boot_image`
  tries the lower slots, which is `factory`.

The main app confirms itself exactly as it does today: `ota_health_confirm()` calls
`esp_ota_mark_app_valid_cancel_rollback()` once its assets are mounted, and
`ota_health_assets_unusable()` rolls back, now to recovery.

Recovery decides what to do from these facts (`helix::recovery::plan`, `include/system/recovery_plan.h`,
host-tested). "Intact" below means the image verifies and did not fail to start. Recovery writes
ota_0 header-last (`ota::HeaderLastWriter`): the first sector, which holds the image header, is
erased before anything else and written only once the whole image hashed right. An install that
was cut short or refused (a wrong hash, even from a self-consistent image a MITM served) leaves an
image that does not verify, so a verifying one is the old app, a whole new one, or one flashed
over USB since.

| Install request in NVS | ota_0 image | ota_0 otadata state | Action |
|---|---|---|---|
| yes | any | any | Install the requested release |
| no | does not verify | any | Reinstall |
| no | verifies | ABORTED or INVALID | Reinstall (the image failed to start) |
| no | verifies | no entry (blank otadata) | First boot after USB: boot ota_0, whose own setup asks for WiFi and the printer |
| no | verifies | NEW, PENDING_VERIFY or VALID | Boot ota_0 (recovery was started by hand) |

Five rules sit above the table, so recovery never holds an intact app hostage or loops on a weak
supply:

- **A request that keeps failing is dropped.** Every attempt counts in NVS `recovery`/`req_try`
  as it starts, before WiFi and the download, so one the board dies in (a brownout at WiFi
  association or mid-download) counts too; the count ends with the request once the install
  activates. After 3 the request is cleared: an intact ota_0 boots again, one an install began
  writing is reinstalled.
- **An intact app that asked never waits on the portal.** When the saved network does not answer
  (3 joins of 30 s), recovery counts the attempt and boots the app back; it opens the portal only
  when there is no intact app to return to.
- **Recovery crashing in a row boots an intact app.** A panic or watchdog reset counts in RTC
  memory (cleared by any other reset and by every hand-off to the app). After 3 in a row recovery
  selects an intact ota_0 and restarts into it, touching nothing else. The task watchdog panics
  (`CONFIG_ESP_TASK_WDT_PANIC`), so a hang counts too.
- **The setup portal has a deadline.** While it is up it tries the saved network every 3
  minutes (a router slower to start than the screen comes back on its own); after 20 minutes
  recovery restarts and decides again, the miss counted against any request.
- **Attempts that keep dying stop the installs.** An attempt is marked running in NVS
  (`recovery`/`running`) before WiFi and the download and cleared on every outcome recovery
  handles. A marker still set at the next start, or a brownout reset, counts in
  `recovery`/`interrupted`, whatever the reset reason: a supply that cuts out entirely reads as a
  power-on. Only a hand-off to the app clears the count. At 3 with no intact app, recovery stops:
  WiFi stays off, the screen dims and says "The power supply is too weak to install an update.
  Use a stronger supply, or reinstall over USB." with a countdown, and after 1 hour (then 4, then
  24) it makes one more attempt. There is no wall clock, so a power cycle starts the wait again;
  USB is the immediate way out. A power cycle while the setup portal waits on a person is not
  counted. With an intact app, the request's attempt count drops it and the app boots.

A confirmed app clears any install request it finds (`ota_health_confirm()`), so a request that
outlived its install (a cut between writing it and restarting) never runs later over a release
flashed since.

WiFi comes before any download: with no saved network, recovery runs its WiFi-only setup portal first. It never runs it just to boot the app: a fresh install starts the app, whose combined setup asks for the WiFi network and the printer address (D4).

**Reinstall** picks, in order: the last good release (kept in NVS), unless that is the version
that just failed, the mirror served wrong bytes for it twice (a hash, length or too-long failure,
or a 4xx answer: the mirror no longer has it; a body cut short or an unreachable mirror is a
network failure and does not count), or it was tried 5 times whatever the outcome; else the
newest release on the saved channel, unless it is the version that failed; else the newest on `stable`. A channel's release is taken only at or
above the floor, the newest of the last good, the failed and recovery's own version (see Threats).
Versions compare through `version::parse_version`, the updater's parser
(`recovery::same_version`): the app reports `git describe` ("v1.2.0-beta.2"), a manifest the bare
version.

The last good release is the one recovery last installed, once the app that runs it asks for the
next update (it handed off cleanly, so it confirmed). A release recovery did not install (one
flashed over USB) is recorded the same way: recovery hashes the image in ota_0 and keeps its
`helixscreen-esp32-ktouch-main-v<version>.bin` entry, which the mirror serves under the release's
tag. A build between releases is not recorded; the mirror has no image for it. The version that just failed is retried once (a hash-checked rewrite repairs corrupt
flash); after that recovery shows "Update failed. Reflash over USB" with the failed version and
keeps retrying hourly.

Recovery sets ota_0 bootable by erasing otadata (`esp_ota_set_boot_partition(factory)`) and then
calling `esp_ota_set_boot_partition(ota_0)`, so otadata only ever holds the one ota_0 entry and a
failed start always lands back on recovery.

## Updates: the main app hands off to recovery

The main app cannot write ota_0: it runs from it (`esp_ota_begin` refuses the running partition with
`ESP_ERR_OTA_PARTITION_CONFLICT`, and its code is fetched from that flash through the cache). So:

1. The main app checks the channel as today (`select_release`, signed manifest), refusing while a
   print holds the printer or while its own image is still unconfirmed.
2. It writes the install request to NVS (namespace `recovery`: channel, version, the image's
   sha256 and size, downgrade allowed), then `esp_ota_set_boot_partition(factory)` and restarts.
3. Recovery fetches the channel manifest again and verifies its signature itself (it never trusts
   what the main app read), checks the served release is exactly the requested one (version,
   sha256 and size: `recovery::served_is_requested`) and voids the request otherwise, streams the image into
   ota_0 through `apply_image` (size and sha256 checked before ota_0 becomes bootable), records the
   entry, clears the request, selects ota_0 and restarts.
4. The new app boots PENDING_VERIFY, fetches its storage image through the existing asset recovery
   if the release changed it, and confirms.

Power loss, by step: during 1-2 nothing has changed (the request is written before otadata, and an
orphan request just reinstalls the same version). After 2 the device always boots recovery until
step 3 completes, because otadata is blank: a cut mid-download restarts the download from the
request, which is cleared only after ota_0 is selected. A cut between "select ota_0" and the restart
boots the new app normally. A cut during the new app's first start leaves it PENDING_VERIFY, so the
next boot aborts it to recovery, which reinstalls it once and then falls back to the previous good
release.

The asset (`storage`) image stays the main app's job, as today: recovery writes only ota_0.

## What recovery contains

`firmware/helixscreen-recovery/`, a second ESP-IDF project sharing the main project's partition
table, board header and display driver:

- **Display**: `board_display_init()` (shared source, `num_fbs = 0`) with recovery's own
  `on_bounce_empty` filling every line from a 1-bit, 800x480 canvas (48 KB) in internal RAM. The
  panel is fed only from internal RAM, so it stays readable while flash is erased and written with
  the cache off; reading PSRAM there crashed the main app once (bounce ISR through a shut DCache
  bus). Text is LVGL's public-domain unscii-8 glyphs scaled 2x/3x, converted to a 96-glyph table by
  `scripts/esp32_recovery_font.py`. No LVGL, no touch.
- **WiFi STA**: credentials from NVS namespace `wifi`, keys `ssid` and `psk`, which is what the main
  app's `WifiBackendEsp` reads and writes.
- **Provisioning**: open SoftAP `HelixScreen-XXXX` (MAC-derived, like the main app's portal), an
  HTTP form at 192.168.4.1 that scans for networks and takes SSID and password, writes them to
  `wifi`/`ssid`,`psk`, and tests the join; a failed join returns to the form with the error. A DNS
  catch-all answers every name with 192.168.4.1, so a phone opens the form on its own. The AP name,
  the form-field decoding, the credential rules (SSID 1-32 bytes; password empty, 5 or 13 for WEP,
  8-63, or 64 hex) and the DNS catch-all are shared with the main app's portal
  (`components/recovery_handoff/portal_common.cpp`).
- **Fetch**: plain HTTP from the same mirror the main app uses (`CONFIG_HELIX_OTA_MIRROR_URL`,
  `http://dl.helixscreen.org`), through `plain_tcp_transport` and `EspHttpSource`. Trust comes from
  the minisign-signed channel manifest (`release_signature::verify_channel_manifest`, the same keys)
  and the image's sha256 and size from it, exactly as the main app's updater checks them. No TLS:
  see decision D1.
- **Write**: header-last into ota_0 (`ota::HeaderLastWriter` over the partition, as the app writes
  its asset partition) via the shared `apply_image()`, then `esp_image_verify` and
  `esp_ota_set_boot_partition`.
- **Status screen**: title, one status line (joining WiFi, downloading 42%, verifying, restarting,
  failed: reason), the installed and target versions, and the portal instructions when needed.
  The backlight runs at a fixed 40% (`RECOVERY_BACKLIGHT_PERCENT`): a status screen needs no
  more, and recovery cannot read the app's supply-sag settings (#2356) from the unmounted `cfg`.

## Shared code, no second copy of the update logic

- The manifest, signature and image checks stay in `src/update/ota_update.cpp`,
  `src/update/release_signature.cpp`, `src/core/sha256_util.cpp`, `src/core/json_utils.cpp`,
  `src/core/version.cpp` and `lib/monocypher`. The main app keeps compiling them through
  `app_srcs.txt`; recovery's `main` component compiles the same files by path.
- `select_release()` takes the image key to read (`app` today, `main` for the new layout).
- New, shared, host-tested: `src/update/recovery_plan.cpp` (`include/system/recovery_plan.h`): the
  table above, the reinstall choice, and the install request's encoding.
- New ESP component `components/recovery_handoff` (in the main project's components dir; recovery
  adds it through `EXTRA_COMPONENT_DIRS`): reads and writes the request and the install record in NVS,
  and finds the recovery partition. Both apps use it.
- `esp_http_image_source.h`, `nvs_init.h`, the trusted-keys helper and the OTA Kconfig (mirror URL,
  test key) move into `recovery_handoff`; `main/board_display.c`, `main/backlight_ramp.h` and
  `boards/ktouch.h` are compiled or included by recovery from their current paths.

## Manifest

Old-layout firmware reads `assets.esp32-ktouch.app` and would write that image into one of its A/B
slots. The new layout's app image is published as `helixscreen-esp32-ktouch-main-<tag>.bin` and
listed as `assets.esp32-ktouch.main`; `app` is no longer built (the scripts and the dl-worker still
accept it, for releases already published). An old-layout device then sees
`NoBuild` and can only be moved over USB, which is how every user updates today anyway (over-the-air
update is reachable only from the serial console). `storage` is unchanged. Touched: `generate-manifest.sh`,
`check-esp32-manifest.sh`, `verify-dry-run-release.sh`, release.yml's reachability check, the
dl-worker's `ESP32_IMAGE_PATTERN` (`server/dl-worker/src/index.ts`) and its test. The dl-worker
deploys before the first release that lists `main`.

## Build, CI and release packaging

- `esp32-build.yml` builds recovery first, then the main app, in the same container and ccache.
- The main project adds the recovery image to its `flash` target at the `factory` offset
  (`esptool_py_flash_target_image`), so `flash_args`, `idf.py flash` and the merged factory image all
  carry it. Without a built recovery image the main build warns and leaves it out;
  `esp32_package_release.sh` refuses to package a `flash_args` that lacks it.
- Size gates: `check_esp32_size.py` runs on both images, each against its own `size_budget.json`
  (`firmware/helixscreen-recovery/size_budget.json` for recovery).
- The zip (`release-esp32-ktouch`) gains `helixscreen_recovery.bin` and the new table through
  `flash_args`. Beside it: `helixscreen-esp32-ktouch-main-<tag>.bin` and the storage image.

## Migration (user docs)

`docs/user/guide/install-esp32.md` gets a "Moving to 1.2" section: the update to 1.2.0-beta.1 must be
done over USB like every update so far, with the web flasher (Erase device unticked) or the easy
installer; WiFi and settings are kept. After a factory-image flash or an erase, the app opens its
own setup on first boot: join `HelixScreen-XXXX` and enter the network and the printer address. From 1.2 on, updates
can come over WiFi.

## Bench test list (Preston's K-Touch, in order)

1. **Flash**: USB flash the zip with `@flash_args` over a 1.1/alpha install. Expect recovery to show
   briefly, then HelixScreen with the old WiFi network and settings.
2. **First boot, no WiFi**: `erase_flash`, then flash the factory image. Expect recovery to show
   briefly, then the app's own setup with `HelixScreen-XXXX`; join it from a phone, enter the network
   and the printer address; expect the app to connect to both.
3. **Update**: serial console `ota <channel>` (or the on-screen check) on a dev-channel build with a
   newer release served. Expect the restart into recovery, progress to 100%, a restart into the new
   version, and `OTA image confirmed valid` in the log.
4. **Power cut mid-download**: pull power at about 50%. Expect recovery on the next boot to restart
   the download and finish.
5. **Bad image falls back**: from a USB-flashed release, install a test build that aborts before
   `ota_health_confirm()`. Expect one boot of it (the bootloader aborts a second start of a pending
   image), then recovery reinstalling the USB-flashed release (its log says it recorded it before
   the first install).
6. **Recovery reinstall of the same version**: corrupt ota_0 (`esptool write_flash 0x1a0000` of 4 KB
   of zeros). Expect recovery to reinstall the same release.
7. **Timing**: note the download and write time for an 11 MB-budget image (a full one is ~7 MB today).
8. **Mirror down**: block `dl.helixscreen.org` at the router, then `ota <channel>`. Expect three
   tries a minute apart, then the app starting again as it was.
9. **Router slow to start**: power the router off, `ota <channel>`. Expect the WiFi setup screen;
   power the router on and expect recovery to join it within about 3 minutes and install.
10. **Captive portal**: with the setup screen up (step 9), join `HelixScreen-XXXX` from a phone and
    expect the form to open without typing the address.
11. **Heap**: note the `heap N free, M largest` figures from recovery's first log line, and again
    after a manifest fetch; recovery has no PSRAM.

## Phases

1. Layout, recovery app, handoff, manifest key, CI and packaging (this branch).
2. Bench tests 1-7 on Preston's K-Touch.
3. Release notes and the user doc section; then beta.1.

## Threats

Recovery talks to the network in two places: the download over plain HTTP, and the setup portal.

- **Who can reach it.** The download is outbound only; anyone on the LAN path (or the mirror) can
  answer it. The portal is an open SoftAP that exists only while recovery has no working network;
  anyone in WiFi range can open it then. It has no authentication, and none is possible on a
  screen with no input: what it can do is point recovery at a network of their choosing, from which
  it still installs only signed releases at or above the floor.
- **Tampering.** Every manifest must carry a valid minisign signature for its channel
  (`release_signature::verify_channel_manifest`, the main app's keys), and every image must match the
  manifest's sha256 and size before ota_0 becomes bootable. A forged image or manifest is refused.
- **Replay.** A signed manifest never expires, so a LAN attacker can serve an older, validly signed
  manifest and its image. Defences:
  - An install the main app asked for is pinned: the request carries the version, sha256 and size
    the app chose, and recovery installs only a served release matching all three. Anything else
    voids the request; the device boots the app it has.
  - The pin carries the app's decision: it weighed the version against its own and asked the user
    to confirm a downgrade. Recovery does not rank the version again (a build between releases
    reports a version that ranks above the next prerelease); it requires the signed manifest to
    serve exactly the pinned image (`recovery::select_requested`).
  - An automatic reinstall takes an older release only from the last good record, whose sha256 is
    pinned in NVS. From a channel it takes only a release at or above the floor: the newest of the
    last good, the failed and recovery's own version (`recovery::choose_reinstall`). Recovery's own
    version is the release last flashed over USB, so no replay goes below it. Recovery has no input, so there is no user-chosen reinstall of
    an older release on the device; that is a USB flash.
  - A stale request cannot fire later: the app clears any request once it confirms.
- **Size and depth limits, before anything is written.** Recovery has no PSRAM, so it reads a
  manifest of at most 64 KB (`ota::kMaxRecoveryManifestBytes`; `check-esp32-manifest.sh` holds
  every release to it), only with a declared length, and only when the heap holds three times that
  plus 32 KB; the buffer is reserved once. A larger reply is refused before it is read, so it
  cannot exhaust the heap. The signature is read to at most 1 KB. The image entry
  must fit ota_0 (`Verdict::TooLarge`); the response must declare exactly the manifest's size
  (`require_declared_length`, `LengthMismatch`) before ota_0 is begun; a body running past it is
  `TooLong`. The portal's form body is at most 512 bytes; the SSID 32 and password 64 bytes; every
  scanned SSID is HTML-escaped into the page.
- **DNS rebinding and origin.** Recovery serves nothing on the LAN, so a browser on the LAN has
  nothing to rebind to. The portal's web server and DNS catch-all answer only on its own SoftAP; the
  DNS socket is bound to the SoftAP's address. A form field that is missing, too long or holds a
  control character is an error, never read as empty.
- **Revert.** Recovery stores only WiFi credentials (`wifi`/`ssid`,`psk`, the main app's own keys)
  and its records in NVS namespace `recovery`; a USB flash of any release restores the device.

## Decisions for Preston

- **D1. Plain HTTP with signed manifests, not HTTPS, in recovery.** The brief said HTTPS. Recommend
  plain HTTP: the main updater already relies on the minisign signature plus sha256, which HTTPS
  adds nothing to; a TLS stack and CA bundle cost ~0.6 MB; and a CA bundle frozen in a partition
  that is never updated would stop working when the mirror's certificate chain changes, years into
  the device's life. Plain HTTP leaves replay open; recovery pins the image the app asked
  for and floors automatic reinstalls (see Threats).
- **D2. Recovery is never updated over the air in 1.2.** Recommend not now. The main app could
  rewrite it (it is not running), but a cut mid-write leaves a device whose only fallback is broken;
  revisit if recovery ever needs a fix in the field.
- **D3. Recovery partition 1.5 MB.** CI measured the recovery image at 875,184 B and the app at
  6,705,040 B of its 11,956,224 B budget. Recommend keeping 1.5 MB: the app slot has 5 MB spare,
  and the layout can only change over USB, so recovery keeps room to grow (TLS alone is ~0.6 MB).
- **D4 (decided). First-boot setup is the app's.** A fresh install boots the app, whose combined
  setup asks for the WiFi network and the printer address; recovery's WiFi-only page runs only when
  recovery itself needs a network to download from.
