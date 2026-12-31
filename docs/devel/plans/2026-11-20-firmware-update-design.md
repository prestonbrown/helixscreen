# In-app firmware update: design

Status: phases 2 to 5 are open.

When HelixScreen replaces a printer's stock screen, the stock firmware-update menu goes with
it (stock Snapmaker U1: Settings > About > Firmware Version > Local Update). Users then have
no way to update the printer short of SSH (prestonbrown/helixscreen#2131). This plan adds a
firmware-update page backed by a vendor abstraction: one provider table that knows each
firmware's update mechanism, and generic UI that only asks it capability questions.

Research behind the rows (scripts read, docs, third-party mirrors): the per-platform notes
attached to this work. Nothing in this plan has been run on a printer.

Shipped (phase 1): `helix::fwupdate` (`include/firmware_update.h`), the runner, the update_manager
page, the U1 stock row behind `HELIX_FWUPDATE_UNVERIFIED_APPLY=1`, status-only rows, remote-check
plumbing, the mock and the user guide. There is no developer doc, so the rows and rules below are
the reference.

## Provider rows

| Row (predicate) | Mechanism | Readiness | Image | Apply | Notes |
|---|---|---|---|---|---|
| Snapmaker U1 stock (`SnapmakerU1`, host mod not `paxx`) | VendorScript | **Needs device verification**; apply behind `HELIX_FWUPDATE_UNVERIFIED_APPLY=1`, default off | `*.bin` in a USB root, at least 50 MB | `/home/lava/bin/systemUpgrade.sh upgrade all <bin>`, detached (`setsid`, output to a log HelixScreen tails) | Script read from a third-party backup (J0eB0l/U1_Backup); the copy on current firmware may differ. Kills Klipper, flashes 5 MCUs, writes the other A/B slot, reboots. Deletes `/oem/.debug` before it unpacks, so the standalone HelixScreen install is gone even when the update then fails. Lock `/tmp/.system_upgrade.lock` |
| Snapmaker U1 PAXX (`SnapmakerU1`, host mod `paxx`) | OwnerTool | Needs vendor cooperation | - | none | paxx's firmware-config API (`127.0.0.1:9091`) owns updates; HelixScreen needs an explicit, agreed contract first (PR #590 thread: "explicit, not implicit") |
| Creality K1 family (`K1`) | VendorScript | Needs device verification; no apply path this phase | `*.img` | (later) `/etc/ota_bin/local_ota_update.sh <img>` with `OTA_CB_APP` progress callback | Stock `/etc` restored afterwards, HelixScreen likely needs reinstalling (unverified). Simple AF needs pellcorp's view |
| Creality K2 family (`K2`) | VendorScript | Needs device verification; no apply path this phase | `*.img` | (later) same script, which calls `swupdate_cmd.sh` | A/B + recovery; swupdate progress socket and signing unverified; `hooks-k2.sh` stops `upgrade-server` |
| FlashForge AD5M / AD5X / Creator 5 (`Ad5m`, `Ad5x`, `Creator5`, `Creator5Pro`) | UsbAtBoot | Needs device verification; no apply path this phase | model-prefixed `*.tgz` (`Adventurer5M-`, `Adventurer5MPro-`, `AD5X-`, `Creator5-`, `Creator5Pro-`) | (later) "reboot with the stick in" | Which process scans the stick at boot is unconfirmed; a stock update disables ZMOD on AD5X/Creator 5 |
| QIDI Q2 / Max 4 / Plus 5 (printer type starts with `QIDI`) | VendorPackage | **Needs vendor/community cooperation**; status only | zip with `firmware_manifest.json`, a SoC `.deb` (installed with `dpkg`) and board images, from QIDI's CDN or a USB `QD_Update/` folder | none | `qidiclient` applies it on stock. The community Valve Oil updater already does it outside `qidiclient` (pinned sha256, idle and all-heaters-0 gate, a detached systemd unit that resumes after power loss): the partner to agree a contract with |
| Elegoo CC1 / COSMOS (`Cc1`) | SelfUpdating | No action needed | - | none | Updates arrive as Klipper action prompts HelixScreen already renders |
| Everything else | - | - | - | - | No row: `provider_for()` returns nullptr |

Only rows with an apply plan and `Supported` readiness (none yet), or `NeedsDeviceVerification`
plus the runtime flag (U1 stock only), can reach `start_vendor_apply`.

## Remote checks: no endpoint is configured

`include/firmware_update_check.h` reads an answer from a configured URL through JSON pointers,
from `UpdateChecker`'s timer. No row has a URL, so every one needs endpoint verification.
Candidates: QIDI `api.qidimaker.com/backend/v1/fireware/upgrade-info` (needs a device id), the
Q2's `api.qidi3dprinter.com/code/x_q_2_version_info`, Snapmaker's
`id.snapmaker.com/api/device/firmware/latest` (signed in only), PAXX's channel mirror (needs
paxx's agreement), Creality OTA (not documented). The URL is fetched with no identifying data
beyond the User-Agent: an endpoint that needs a device id or an account is not configured without
a decision from Preston. Nothing downloads or flashes on its own.

## Safety rules

1. **No flash without an explicit confirm.** The confirm dialog lists the row's
   `confirm_points()`: keep the printer powered, the printer reboots, Klipper stops, and on U1
   stock that HelixScreen is removed and must be reinstalled.
2. **Never while a job holds the machine.** `first_blocker()` refuses when the app's lifecycle
   says Preparing / Printing / Paused, and the page re-queries `print_stats.state` from
   Moonraker right before sending: only `standby`, `complete`, `cancelled` and `error` pass;
   anything else, including no answer, blocks.
3. **One update at a time.** `update_manager` busy, the vendor lock file, or our own job in
   flight blocks a second start.
4. **Space.** Vendor rows check free space where the vendor unpacks (`/tmp` on U1) against
   the image size; unknown free space blocks.
5. **Unverified rows stay off.** `apply_enabled()` is false for every row without an apply plan,
   and for `NeedsDeviceVerification` rows unless `HELIX_FWUPDATE_UNVERIFIED_APPLY=1`.
6. **Tested code paths only.** Every gate above is a pure function with unit tests; the runner
   takes a `ProcessRunner`, so tests and the mock never run a vendor script.
7. **Detached apply.** The vendor script must outlive HelixScreen (it may stop the service that
   runs us), so it runs under `setsid` with stdin from `/dev/null` and stdout/stderr to a file;
   a pipe back to us would SIGPIPE the script mid-flash if we died.

8. **One start in flight.** A confirmed start waits for its print_stats answer; a second
   confirm meanwhile is refused, and a vendor start re-checks the blockers when the answer
   lands.
9. **No false verdicts.** A vendor run whose flasher vanishes without an end line, or goes
   silent for 30 minutes, ends as "unknown, check the printer" (`check_vendor_run()`),
   never as success or failure. A managed update whose Moonraker connection drops or
   times out shows "lost contact, the update may still be running" and polls
   `machine.update.status` until update_manager is idle (`managed_outcome_after_lost_contact()`).
10. **Private run files.** Each vendor run's log and pid file live in a fresh 0700
    directory (`make_private_run_dir()`), never at a fixed name in the shared /tmp that
    the root flasher would write through.

## Decisions (Preston, 2026-11-20)

Stock U1 flashing is offered once device-verified, behind a confirm that says the update removes
HelixScreen and points to the U1 install guide (the row's `reinstall_guide`). Until then
`HELIX_FWUPDATE_UNVERIFIED_APPLY=1` stays the gate.

## Open phases

2. U1 stock verified on a printer the team holds: run the flagged path, confirm the log lines,
   the user HelixScreen runs as, and what survives; then Supported.
3. K1 / K2 apply plans (`OTA_CB_APP`, swupdate progress), each verified on hardware.
4. FlashForge "reboot with the stick in" guidance; USB-insert prompt across rows.
5. Cooperation rows: PAXX contract, ZMOD `ZFLASH`, Valve Oil on QIDI.

## Open questions

- A stock QIDI update's pre-install script deletes every file under
  `printer_data/config` that is not on its keep list. HelixScreen's settings live in
  `printer_data/config/helixscreen` on QIDI, so any QIDI firmware update (from
  `qidiclient` or anything else) may wipe them. Unverified on hardware; it is a risk
  today, independent of this feature.

- Does stock U1 HelixScreen run as root (needed by `systemUpgrade.sh`)? Does anything kill it
  when Klipper stops?
- Is `setsid` on the U1's PATH?
