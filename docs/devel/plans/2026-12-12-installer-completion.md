# Easy installer: completion plan (2026-12-12)

Repo `prestonbrown/helix-installer` (public, GPL-3.0). Read at `origin/main` 5896078 (2026-11-29);
the local checkout sits on `engine`, 45 commits behind. Sizes: **S** under half a day, **M** 1-2
days, **L** 3+ days. "Remote" = a lab printer driven from thelio while it is idle, under
`helix-claim device:<name>`. "Preston" = needs hands at the printer or on his own Mac/PC.

## 0. Where it stands

- **Draft v0.1.0** (tag on ecef4c8, 2026-10-22) predates the five #1834 commits on main
  (release-list signature check, installer-entry hash and size, channel check). The draft binary
  does not verify HelixScreen release lists. Publishing it as-is ships the weaker app.
- **Signed printer list** (`releases.helixscreen.org/installer/manifest.json`, `min_app_version`
  0.1.0, read today): 15 printers. Only **update** paths are live: generic (`generic_update`,
  `generic_update_board`), `qidi_update`, `k2_update`, `k1_update`, `ad5m_forgex_update`,
  `ktouch_update` (plus routes from modded `qidi_install`/`k2_install`/`ad5m_forgex_install`/
  `ktouch_install` onto those). Restore recipes ship unverified and unreachable from the UI
  (`manifest/publish.json` notes). AD5X, AD5X Forge-X, U1, QIDI TJC, SV08, Neptune 4, CC1,
  Creator 5 and Kobra are listed only to refuse with a doc link.
- **Not published, staging only** (`manifest/staging.json`): `generic_install`,
  `generic_install_board`, `k1_stock`, `k1_modded`, `ad5m_forgex`, `ad5m_pro_forgex`,
  `ad5m_zmod_*`, `ad5x_zmod`, `ad5x_enable_helix`, `ad5x_helix_update`, `ad5x_switch_screen`,
  `ktouch_reflash`, and every `*_restore` as a verified run.
- So a Pi with Klipper but no HelixScreen gets no install offer today. That is the biggest gap.
- Plan steps never done (`docs/devel/plans/2026-10-16-easy-installer.md`): restore runs in Tasks
  19-22, the `drives-probe` stick check on macOS/Windows (Task 11), clean-VM installs (Task 23).

## 1. Printer coverage

HelixScreen 1.2 install targets (`assets/config/platforms.json#platforms`, `docs/devel/printers/README.md`,
`docs/user/guide/install-*.md`) compared with the signed list:

| # | Printer / path | Today in signed list | Task | Size | Hardware run |
|---|---|---|---|---|---|
| C1 | Generic Klipper host, **first install** (`generic_install`, `_board`) | missing | verify + publish | S | Remote: Pi3 (.1.163), Pi5 (.1.113): uninstall, then install |
| C2 | K1 rooted / Simple AF without HelixScreen (`k1_modded`) | missing | verify + publish | S | Remote: K1C after `k1_restore` |
| C3 | AD5X on Forge-X (`ad5x_forgex`, our AD5X runs it) | refused, no recipes | write `ad5x_forgex_update`/`_install`/`_restore` like the AD5M ones (`platform: ad5x`, chroot service S80) | M | Remote: AD5X .30.254 (one hop, `ssh ad5x`) |
| C4 | AD5X on ZMOD (`ad5x_enable_helix`, `ad5x_helix_update`, `ad5x_switch_screen`) | refused | verify | M | Our AD5X is Forge-X. Community recording, or Preston reflashes (physical) |
| C5 | Elegoo CC1 on COSMOS (`cc1` platform, `helixscreen-cc1.zip`) | refused | new `cc1_install/_update/_restore` (helix_install over SSH, init.d) + identify rule | M | Remote: CC1 .1.52, if on COSMOS (no Moonraker answer today: check it is on) |
| C6 | Creator 5 / 5 Pro on Z-Mod | refused | Z-Mod installs HelixScreen itself: recipes like `ad5x_switch_screen` (macro + `moonraker_update`); Reforge: refuse with doc | M | Remote: our C5 Pro, if on Z-Mod |
| C7 | Snapmaker U1 (stock 1.2 Root access, PAXX) | refused | `u1_install/_update/_restore`; a `user_action` for the Root access toggle on stock | M | U1 is offline for maintenance; never open its camera. Remote once back if root is on; Preston taps the toggle otherwise |
| C8 | K1 SE, Sonic Pad (`pi32`), Artillery M1 (`m1`), SV08 | not identified / SV08 refused | research identify facts; route to `k1_*` / `generic_*` where the install is the same | S each | No fleet hardware: tester `Record this printer` fixtures |
| C9 | AD5M / 5M Pro **stock** (`ad5m_forgex`, `ad5m_pro_forgex`) | missing | clean rerun now that fxdisplay (helixscreen cc467606da) ships | S | **Preston**: REMOVE_MOD confirm on the printer screen, stick in, power cycles (thelio + AD5M Pro .1.67) |
| C10 | AD5X **stock** (`ad5x_zmod`) | missing | verify | M | **Preston**: factory reset, stick, up to 40 min. Needs our AD5X back to stock first: defer past release unless a tester records it |
| C11 | K1 **stock** (`k1_stock`, Simple AF) | missing | verify | M | **Preston**: K1C is on Simple AF; going back to stock means Creality recovery. Defer past release |
| C12 | K-Touch first flash (`ktouch_install`) + `ktouch_reflash` | update only | verify | S | **Preston** plugs the K-Touch in (usually unplugged); then remote |
| C13 | CC2, Kobra (Rinkhals), Neptune 4, QIDI TJC | refused | keep refusing with doc links; CC2 untested upstream | - | - |

Rule for every row: a recipe publishes only with a verified run at its current `behavior_sha256`
(`manifest-lint --digests`; the signing lint refuses anything in `awaiting_rerun`). New step kinds
(backup, area 3) raise `min_app_version`, so older apps never receive recipes they cannot run.

## 2. The v0.1.1 list

| # | Task | Where | Size | Hardware |
|---|---|---|---|---|
| V1 | "My printer isn't listed" takes a network: `192.168.30.0/24` or `192.168.30.x` runs the existing one-port /24 sweep on that network; a plain address keeps today's path. Refuse public ranges, prefixes shorter than /24 and anything the user did not type. Never sweep other ranges on its own | `ui/src/routes/Picker.svelte` (manual mode), helix-installer `commands.rs` (`add_manual_host`) (new sibling `sweep_network`), helix-installer `sweep.rs` (`subnet_targets`) (already caps at one /24) | M | Remote: thelio on .1.x sweeping .30.0/24 (K1C, AD5X) |
| V2 | AD5M Forge-X card says "Ready to install". Forge-X runs HelixScreen from the chroot's `S90helixscreen` with no update_manager entry (`platforms.json` ad5m `moonraker.update_manager: false`), so helix-installer `probe.rs` (`moonraker_facts`) never sets `helix_installed`. Fix: when the Moonraker answers but names no helixscreen, read `release_info.json` through Moonraker's file API at `config/mod_data/helixscreen/` (present on the AD5M Pro today: `/server/files/directory?path=config/mod_data/helixscreen` lists `release_info.json`), set `helix_installed` + `helix_version`. Same probe covers AD5X Forge-X | probe.rs, `crates/core/src/discovery/mod.rs`, fixture from the AD5M Pro | S | Remote: AD5M Pro read-only |
| V3 | Linux arm64 build: `ubuntu-22.04-arm` matrix row (repo is public, so the runner is free), `linux-aarch64` in helix-installer `updater_manifest.py` (`PLATFORMS`), AppImage + .deb | `.github/workflows/release.yml`, `ci.yml` | S | Remote smoke on the Pi5 desktop (aarch64) under Xvfb |
| V4 | Printer pictures: add `photo` to each printer in staging/manifest, copy from helixscreen `assets/images/printers/*.png` (947x1188, 28 MB for 90 files) downscaled to ~240 px into `manifest/img/printers/`; lint already checks referenced images exist; set `image_base` for file-loaded lists so the e2e shows them | `manifest/*.json`, `crates/core/src/manifest.rs` (`photo` exists), `ui/src/lib/PrinterTile.svelte`, `scripts/publish_manifest.py` | S | none |

## 3. Backup and restore safety

What actually loses data today (`task-DBKEEP-findings.md`, read against these recipes): no engine
step deletes a Moonraker DB; Simple AF deletes top-level `.gcode` (handled by `keep_gcodes`, a
same-filesystem set-aside). The losses come from steps **the user** takes outside the app:
Forge-X `REMOVE_MOD` (the 2026-10-22 AD5M run came back with a fresh DB; the backup was restored by
hand), a K1 factory reset (`k1_leftovers` refusal text), the AD5X factory reset ZMOD demands.

**Design**

- **Where backups live: on the computer running the app**, under the app data dir
  `backups/<printer>-<UTC stamp>/` with `backup.json` (printer, Moonraker version, file list,
  sizes, sha256). The printer is never the backup target: AD5M's root partition runs 91-95%
  full, and a copy on the same eMMC dies with the same reset. Printer-side work is limited to a
  same-filesystem rename (the `keep_gcodes` pattern), checked with `stat -c %d` on both paths.
- **What:** the Moonraker database (sqlite `moonraker-sql.db`, or lmdb `data.mdb` on older
  forks such as Creality's K1 Moonraker; check each family), the Klipper config root, and the
  gcodes root with `.thumbs`. Paths come from Moonraker `/server/files/roots` and
  `machine.system_info`, never hard-coded.
- **How:** gcodes and config through Moonraker's file API (list with sizes, download, upload);
  the DB over SSH with Moonraker stopped, or Moonraker's own database backup endpoint where its
  version has one (verify per family before relying on it). Restore stops Moonraker, keeps the
  fresh DB beside it as `*.before-restore`, writes the backup, starts Moonraker (Forge-X: the
  chroot's S65moonraker, or a reboot, as the 2026-10-22 run found). Files are written one by
  one; a restore never deletes a directory, refuses any target that is a mount root (checked
  against `/proc/mounts`) or outside the resolved roots, and never overwrites a newer
  same-name file without asking.
- **Space check, before anything is copied** (Preston's requirement):
  - Need = DB + config + gcodes bytes (from the listing), +10% and 200 MB headroom.
  - Host: free space on the backup folder's filesystem (statvfs; `fs4` crate or similar).
  - Printer: free space on each filesystem the backup or restore touches (Moonraker
    `get_directory` `disk_usage` for gcodes, `df -k` over SSH for the DB dir); a DB snapshot
    on the printer needs DB size x 1.2 free there.
  - Short on either side: **refuse with the numbers** ("This backup needs 1.4 GB; the folder
    has 600 MB free"), then offer (a) choose another folder (external drive), (b) back up the
    database and config only, naming the files and size left out, (c) "Continue without a
    backup" behind an explicit checkbox, recorded in the run log. Nothing proceeds silently.
- **Measured today (read-only, gcodes filesystem via Moonraker, top-level files only):**
  K1C 6.95 GB total / 5.75 GB free, 0 files; AD5M Pro `/data` 6.2 / 4.55 GB free, 23 files
  160 MB + 17 dirs; AD5X 5.9 / 4.4 GB free, 21 files 76 MB; Q2 30.6 / 21.1 GB free, 60 files
  330 MB; Pi3 126 / 108 GB free. DB sizes not measured yet: estimate 1-50 MB (history-heavy
  printers at the top). Task B1 measures DB and recursive gcodes sizes per family.

| # | Task | Size | Hardware |
|---|---|---|---|
| B1 | Measure DB file, config and recursive gcodes size on K1C, K2 Plus, AD5M Pro, AD5X, Q2, Pi5 (read-only, idle only; no recursive scans while printing) | S | Remote |
| B2 | `backup` step kind (`crates/core/src/steps/backup.rs`): space check, copy, sha256 verify, `backup.json`; fakes in `crates/core/tests/` for short host, short printer, mount-root target, mid-copy failure | L | none |
| B3 | `restore_backup` step kind + "Restore from a backup" entry on a printer card | M | none |
| B4 | Space-short screens and the skip checkbox (Run.svelte, text.ts, mock screens) | M | none |
| B5 | Wire into recipes: new `ad5m_forgex_reinstall` (backup, REMOVE_MOD instruction, stock path, restore); `k1_stock` leftovers refusal offers a backup before telling the user to reset; `ad5x_zmod` reset text says the app cannot read a stock AD5X and to copy files off first; every `*_restore` (uninstall) recipe takes a DB+config backup first (cheap) | M | - |
| B6 | Restore-recipe UI: "Remove HelixScreen" on a helix-state card, stating what it restores to (design table: stock screen / GrumpyScreen / GuppyScreen / ZMOD screen). Today no app path reaches `*_restore` | M | none |
| B7 | **The four restore runs**: `generic_restore` (Pi5), `k2_restore` (K2 Plus), `k1_restore` (K1C), `ad5m_restore` (AD5M Pro). Each: backup, uninstall, confirm the stock/previous screen, reinstall through C1/C2/update, restore check (job count and totals match, as on 2026-10-22). Fix first: helixscreen `install.sh --uninstall` on Forge-X leaves the screen.sh patch (ledger open item) | M | Remote, one printer at a time |
| B8 | Backup/restore around REMOVE_MOD on the AD5M Pro (rides on C9) | S | **Preston** |

## 4. UX / polish pass

Screens: `ui/src/routes/{Picker,Run,Recovery,Resume}.svelte`, copy in `ui/src/lib/text.ts`,
`candidates.ts`. Rough spots found reading the code (U1-U8) and ones the walk must confirm (U9+):

| # | Rough spot | Fix | Size |
|---|---|---|---|
| U1 | No way to remove HelixScreen; docs say "the easy installer can't remove HelixScreen yet" | B6; update the guides' lines | (B6) |
| U2 | A card that does not answer says only "This printer didn't answer." with no next step | say what to check (on, same network, stock printers answer nothing) and offer the model+address path | S |
| U3 | Empty state tells everyone about the CH340 driver | show the K-Touch line only on Windows, after a USB scan | S |
| U4 | macOS re-smoke never showed the Local Network prompt; a denied permission looks like "No printers found" | on macOS, an empty result names System Settings > Privacy & Security > Local Network | S |
| U5 | Unsupported cards offer only "Read the install guide" | add "what works instead" from `easy-installer-unsupported.md` anchors | S |
| U6 | Long waits (ZMOD up to 40 min, Forge-X ~4 min, Moonraker restarts) show a message but no elapsed/expected time | elapsed clock + "usually N minutes" on `wait_for` | S |
| U7 | Recovery shows `Technical detail: <raw reason>` inline | move under the "Get help" disclosure | S |
| U8 | Manual-mode address help assumes the printer shows its IP under Settings > Network | per-model hint (FlashForge: About page; K1/K2: Settings > Network) from the manifest | S |
| U9 | Walk every recipe's prompts in mock: ask/require/warn text length, the 3.1.5 warning wall of text, step counter accuracy ("Step 2 of 4") | copy edits per in-app help rules | M |
| U10 | Help links: `scripts/pending-help-pages.txt` must be empty and `help-links.yml` green at release | docs pages | S |

**Screenshots for Preston, headless:**
- Every screen, mock layer: `npm ci --prefix ui && npx --prefix ui playwright install chromium-headless-shell`,
  then `node ui/scripts/shots.mjs <out>` (Vite + Playwright, 21 screens x 960x720/760x640 x
  light/dark = 84 PNGs, `?screen=` routes in `ui/src/lib/mock.ts`). Add mock screens for each
  new screen (not-listed network, Forge-X installed card, photos, backup, space-short, restore,
  remove) in the same change that adds the screen.
- Real app against a real printer: `e2e/run-xvfb.sh` (Xvfb + tauri-driver + WebKitWebDriver
  unpacked to `~/.local/opt/webkit2gtk-driver/`, debug build, `HELIX_INSTALLER_MANIFEST` +
  `HELIX_INSTALLER_PUBKEY` with a throwaway key, isolated `XDG_*` dirs). Proven in
  `task-C1-launch-report.md` and the 2026-10-22 AD5M stock run. One pass per recipe verified
  in B7/C-rows, shots saved with the run record.
- Show each set with `show_image`; Preston judges copy and layout from them.

## 5. CI and runtime facts

- macOS and Windows builds ship **unsigned by Preston's choice**; Apple Developer is on hold and
  Azure Trusted Signing is not set up. `release.yml` signs only when all secrets are present.
  Users hit Gatekeeper ("Open Anyway" in Privacy & Security) and SmartScreen ("More info, Run
  anyway"); the download page and README must say so with pictures.
- The in-app updater signs with its own key (`keys.rs`, `UPDATER_PUBKEY`,
  `TAURI_SIGNING_PRIVATE_KEY`), independent of OS signing. `publish-updater` and
  `manifest-publish` environments need Preston's approval; the manifest has its own R2 token.
- macOS needs `crates/app/Info.plist` (Local Network + `_moonraker._tcp`); present since ecef4c8.
- Linux builds on ubuntu-22.04 (glibc floor 2.35); arm64 per V3.
- Release lists are minisign-verified (#1834) only in builds from 79d1c94 on.
- Windows `write_stick` and macOS drive listing were never run with a real stick (`drives-probe`).

## 6. Order of work

1. **No hardware, in parallel** (separate worktrees): V2, V1, V4, V3, B2+B3+B4, B6, U2-U8,
   C3/C5/C6/C7 recipe drafting. Then one review of the batch and one shots.mjs set for Preston.
2. **Remote lab runs**, one printer at a time, idle only, with backups on: B1, then C1 + B7
   generic (Pi3/Pi5), C2 + B7 K1 (K1C), B7 K2 (K2 Plus), qidi_restore (Q2), B7 AD5M + V2
   (AD5M Pro), C3 (AD5X), C5 (CC1), C6 (C5 Pro), V1 sweep across VLANs, V3 on the Pi5.
3. **Preston sessions** (one sitting, about 2 hours): C9 + B8 AD5M Pro stock with REMOVE_MOD;
   C12 K-Touch; unsigned install on his Mac and a Windows PC, plus `drives-probe` with a stick.
4. **Publish**: list with every verified recipe (signing lint), then the app release, then
   delete the installer plan and spec from helixscreen `docs/devel/plans/` (Task 24).
5. After release: C4, C7 (when U1 is back), C10, C11, C8 from tester recordings.

## 7. Release criteria

- [ ] App built from main including #1834; CI green on all OS rows plus linux-arm64.
- [ ] Signed list publishes first installs for generic hosts and K1 modded, and every restore
      recipe it publishes has a verified run (the four in B7 at minimum).
- [ ] V1, V2, V4 done; Forge-X AD5M card says HelixScreen is installed with its version.
- [ ] Backup: space check proven by tests (short host, short printer, mount-root target) and by
      one real backup + restore with matching job counts on K1C and AD5M Pro.
- [ ] No recipe that can lose data runs without a backup or an explicit, logged skip.
- [ ] shots.mjs set and one real-printer e2e set reviewed by Preston.
- [ ] Unsigned install verified by hand on macOS and Windows; download page explains the warnings.
- [ ] Help links all live; `pending-help-pages.txt` empty.

**Version: recommend v0.2.0.** The v0.1.0 draft was never published, but its tag sits on an
older commit and has already been moved once; this release adds step kinds that need a new
`min_app_version`. Delete the v0.1.0 draft, keep the tag as history, ship v0.2.0 as a
prerelease on the beta channel as planned, and set the list's `min_app_version` to 0.2.0.

## 8. Decisions for Preston

1. v0.2.0 (recommended) or reuse v0.1.0.
2. Backups on the host only (recommended), or also allow a printer-side copy when space allows.
3. Include the Klipper config folder in backups (recommended; small) or DB + gcodes only.
4. Which hardware-gated paths gate the release: recommended only C9 (AD5M stock) and C12
   (K-Touch); C4/C10/C11 (AD5X ZMOD/stock, K1 stock) and C7 (U1) ship later.
5. Whether "Continue without a backup" exists at all, or space-short always refuses.

## Decisions (Preston, 2026-12-12)
- Version: release as **v0.2.0**; delete the stale v0.1.0 draft and raise the list's `min_app_version`.
- Backups: **on the computer or on the printer**. The space check covers whichever target is picked, and the printer copy is offered only when the printer has room for it plus margin.
- Release gate: **every lab printer run passes too** (generic Pi, K1 modded, AD5X Forge-X, CC1 COSMOS, C5 Pro Z-Mod), plus AD5M stock and the K-Touch with Preston present.
