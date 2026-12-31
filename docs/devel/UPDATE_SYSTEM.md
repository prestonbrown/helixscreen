# Update System (Developer Guide)

How the HelixScreen update system works internally: architecture, update channels, CDN distribution, download/install flow, Moonraker integration, and troubleshooting.

---

## Architecture Overview

The update system has three main components:

```
UpdateChecker (singleton, async update checker)
  |  Checks for new versions, manages download/install lifecycle.
  |  All network I/O runs on background threads; results dispatched to LVGL thread.
  |
  +-> R2 CDN (primary source)
  |     Fetches manifest.json from releases.helixscreen.org/{channel}/
  |     Platform-specific .zip archives + SHA-256 checksums.
  |
  +-> GitHub API (fallback)
  |     /repos/prestonbrown/helixscreen/releases/latest (stable)
  |     /repos/prestonbrown/helixscreen/releases (beta - full array)
  |
  +-> Moonraker update_manager (parallel path)
        type: zip in moonraker.conf - enables updates from Mainsail/Fluidd web UI.
        Configured automatically by install.sh.
```

### Thread Model

```
LVGL thread (main)                    Worker thread (background)
  |                                     |
  check_for_updates(callback)           |
    |                                   |
    +-- cache channel config --+        |
    +-- spawn worker thread ---+------->|
    |                                   |
    |                          fetch_r2_manifest() or fetch_*_release()
    |                          parse JSON, compare versions
    |                          |
    |                          report_result() --- helix::ui::queue_update() --->|
    |                                                                    |
    |<---- callback(status, ReleaseInfo) on LVGL thread -----------------+
```

Key safety rules:
- **Config** is read on the main thread and cached before spawning the worker (Config is NOT thread-safe).
- **LVGL subjects** are only updated via `helix::ui::queue_update()` from background threads.
- **The LVGL thread never joins the download worker.** `start_download()` runs inside a button's
  event callback, and the worker sits in the synchronous `helix::tls::trusted_download()`, whose
  `req->timeout` is **3600 seconds** with no abort hook (its progress callback returns `void`).
  Joining there froze the touchscreen until the transfer ended. `shutdown()` and the destructor
  wait a bounded time and then **detach** for the same reason - see `reap_download_thread()`.
- **Downloads are blocked** while a job holds the machine (`PrintState::PREPARING`, `PRINTING` or
  `PAUSED`).
- **Rate limited** to one check per `kMinCheckInterval` (10 minutes), except on the Dev channel. A
  manual tap inside that window returns the cached result and logs only at `debug`, so it looks
  like nothing happened.

---

## When the Updater Hides Itself

**Looking and applying are gated separately**, by two predicates in `app_globals.h`. Which
one fired is the first thing to establish on any "my updates are disabled" report:

| Predicate | Definition | Gates |
|-----------|------------|-------|
| `update_checks_suppressed()` | `updates_externally_managed()` alone | `check_for_updates()`, `start_auto_check()`, and `show_update_settings` - false hides the whole update section |
| `update_install_suppressed()` | `updates_externally_managed() \|\| !self_update_supported()` | `start_download()` and the "Install Update" row |

The weaker check gate is deliberate. Checking is a manifest fetch that touches no files, so an
install tree we cannot write is no reason to refuse to look, and knowing a newer version exists
is the only thing that makes a suppressed install recoverable - the user can still be told to
re-run the installer. Fold this into one predicate and a false negative in
`self_update_supported()` becomes a permanent lockout: the rows vanish wholesale, nothing can
tell the user an update exists, and the fix can only ship inside the update they are being
kept from.

The two underlying reasons, and the notice each raises:

| Reason | Predicate | UI notice |
|--------|-----------|-----------|
| Firmware owns updates | `updates_externally_managed()` - the `HELIX_DISABLE_AUTO_UPDATES` env flag, else the platform default | "Managed by your firmware" |
| Self-update can't physically apply | `!self_update_supported()` | "Updates aren't available on this installation" |

### Who decides `updates_externally_managed()`

`HELIX_DISABLE_AUTO_UPDATES` decides it **in either direction** when set to a value that
parses - truthy suppresses, falsy force-enables. Unset (or empty) defers to
`helix::platform_defaults_to_external_updates()` in `include/platform_info.h`, which asks
`helix::board::firmware_manages_updates()` (`include/board_identity.h`), the single place any
platform is named.

A board row names the directory a firmware package manager installs HelixScreen into
(`firmware_package_dir`, one subdirectory per version) and our installer's own root
(`installer_root`). Today only the **Snapmaker U1** row names them. PAXX Extended Firmware ships
HelixScreen as a selectable component, downloading a pinned, sha256-verified tarball into
`/oem/apps/helixscreen/<versioned dir>` via `extended-pkg` and pointing `latest` at it;
self-updating there rewrites a package the firmware believes it owns. The decision fails
toward "managed", because self-updating a firmware's package is the worse mistake:

1. No `/oem/apps/helixscreen`: self-updating.
2. The running executable is the same file, by device and inode, as
   `bin/helix-screen` in any subdirectory of it, `latest` included: managed. Identity rather
   than a path, because PAXX's lmd hook bind-mounts the binary over `/usr/bin/gui`, so
   `/proc/self/exe` names `/usr/bin/gui`, a path that leads to no install tree.
   `board::firmware_package_root()` makes the same identity match and names the package
   through `latest` when `latest` is what runs, and `helix::board::resolve_install_root()` falls back
   to it, so `app_get_install_root()` and the HelixPrint plugin installer find the package tree
   there. The plugin's Moonraker link goes through `latest` and survives a package upgrade.
   Writes into the install root (the release info repair, the stale `.old` cleanup, update
   downloads) go through `app_get_writable_install_root()`, which is empty for a
   firmware-managed install (#2136).
3. Otherwise managed, unless the executable resolves inside `/userdata/helixscreen`. An
   executable that cannot be stat'd or resolved counts as the firmware's.

install.sh asks a wider question before it touches anything (`scripts/lib/installer/main.sh#_refuse_if_firmware_managed`), and so does the HelixPrint plugin (`moonraker-plugin/helix_signal_migration.py#paxx_runs_helixscreen`): whether PAXX's lmd hook binds its package at all. Neither has a running binary to compare, so both read the hook's own condition: the hook present, an executable `/oem/apps/helixscreen/latest/bin/helix-screen`, and `[components] gui` in `/oem/printer_data/config/extended/extended2.cfg` (the only file the hook reads; gui defaults to snapmaker) set to `helixscreen`. PAXX ships the hook whatever `gui` says, so the hook file alone proves nothing, and a package directory beside our install runs only through that hook. With the hook and the package present, a config that cannot be read or parsed counts as firmware-managed, although the hook itself binds nothing then. The two sides differ in one case: our install runs while PAXX also binds its package (gui switched to helixscreen after our install). There the app offers the update and install.sh refuses it every night, changing nothing; the refusal is the safe side. `tests/shell/test_firmware_managed_guard.bats` holds the installer's reader and the plugin's configparser reader to the same answers.

PAXX keeps `HELIX_CACHE_DIR` under `/userdata/helixscreen`, so that directory existing proves
nothing; only where the executable lives does. A U1 on stock
firmware runs our installer's `/userdata/helixscreen` and self-updates like any other
printer from its manifest entry, `helixscreen-snapmaker-u1.zip`. The default lives here in C++ rather than in the firmware hook
because the hook exports data paths and nothing else: their lmd hook
(<paxx-firmware>/etc/hooks/lmd.d/30-helixscreen.sh) exports `HELIX_DATA_DIR`,
`HELIX_SUPERVISED`, `HELIX_DRM_DEVICE`, `HELIX_CACHE_DIR`, `HELIX_CONFIG_DIR` and
`HELIX_REMOTE_SCREEN_FB0`.

The falsy arm is the dev-box escape hatch: `HELIX_DISABLE_AUTO_UPDATES=0` turns self-update
back on where the platform defaults it off, from the CLI or a deploy script, without a
rebuild. An **empty** value reads as unset rather than falsy, because `helixscreen.env` can
export one and treating that as an explicit "no" would silently re-enable self-update on a
firmware-managed box.

ESP32 stubs both predicates constant-true (`helixapp_platform_stubs.cpp`): OTA is the only
update route there, so the settings UI hides its update affordances entirely.

`self_update_supported()` must recognize **every** route `install.sh` can take to apply an
update, because suppression is a one-way door: the fix for a false negative can only ship
inside an update the user is being prevented from installing. It is true when any of:

1. the **parent** of the install root is writable by the service user → `install.sh` takes the
   atomic swap (`mv <root> <root>.old; mv <new> <root>`); rename mutates the parent's entries,
   which is why the parent is what matters, **or**
2. the **install root itself** is writable → `install.sh` takes the in-place path: delete the
   root's contents (bar `config/`) and move the new ones in, entirely inside the root. It
   selects this by itself whenever the parent is not writable, **or**
3. root is reachable - `geteuid() == 0`, or `sudo -n true` succeeds.

Term 2 is what covers an unprivileged install at `/opt/helixscreen`, one that is already on
disk (`detect_pi_install_dir()` keeps an existing install where it is). `/opt` is root-owned,
so term 1 is false - but the root itself is chowned to the service user by the unit's
`ExecStartPre`, so the install updates fine.

**Term 3 cannot rescue term 2's absence, despite what it looks like.** `config/helixscreen.service`
sets `NoNewPrivileges=true`, which strips setuid on `execve`, so `sudo` fails from the app and
from the `install.sh` it forks regardless of what sudoers says. Escalation only ever answers
for installs that are already root (`geteuid() == 0` - every root-run embedded platform) or
that run outside the shipped unit. `install.sh` knows this and has `_has_no_new_privs()`
branches throughout; the in-place update path is one of them.

The sudo probe runs at most once per process, only when terms 1 and 2 have both failed, and is
bounded at 2s so a network-backed sudoers lookup can't stall startup.

Debug bundles carry all of this under `update`: `install_parent_writable` (term 1),
`install_root_writable` (term 2), `self_update_supported` (the OR of all three),
`externally_managed`, and `suppressed`. Read the first three together:

| parent | root | supported | Meaning |
|--------|------|-----------|---------|
| true   | -    | true      | ordinary home-directory / ecosystem install, atomic swap |
| false  | true | true      | unprivileged `/opt` install, in-place update |
| false  | false| true      | running as root, or outside the shipped unit - sudo is carrying it |
| false  | false| false     | genuinely stuck; the user must re-run the installer |

The `[UpdateChecker] ... suppressed` log line names which branch fired, but the bundle fields
are what separate the four shapes above.

---

## Update Channels

Three channels are available. The channel is stored in config at `/update/channel` as an integer.

| Channel | Enum | Config Value | Source | Description |
|---------|------|-------------|--------|-------------|
| **Stable** | `UpdateChannel::Stable` | `0` | R2 stable/manifest.json, fallback: GitHub `/releases/latest` | Production releases only. Default for all users. |
| **Beta** | `UpdateChannel::Beta` | `1` | R2 beta/manifest.json and R2 stable/manifest.json, each with its GitHub fallback (`/releases` array: the newest beta or rc, else the newest release, never an alpha; `/releases/latest`) | Pre-release tags (`v1.0.0-beta.1`, `v1.0.0-rc.1`) and every stable release: the newer of the two sources is offered, so Beta never trails Stable (see [Beta reads Stable too](#beta-reads-stable-too)). |
| **Dev** | `UpdateChannel::Dev` | `2` | R2 dev/manifest.json, or explicit `dev_url` (update_urls.json) | Cutting-edge builds. Supports custom manifest URLs for local development servers. |

### Beta reads Stable too

A stable release outranks every prerelease of its line (`1.1.0` > `1.1.0-beta.N`), and
the beta fleet must be offered it as an ordinary forward step. Two mechanisms hold this,
and either alone is enough:

- **The client.** `UpdateChecker::fetch_beta_release()` reads the beta source
  (`fetch_beta_line_release()`) and the stable source (`fetch_stable_release()`), and
  `helix::pick_channel_release()` offers the newer by `helix::version::Version`. On a
  tie, a release read from a signed manifest beats a GitHub announcement, else the beta
  source wins. The beta source's GitHub fallback (`helix::parse_github_beta_release()`)
  skips the devel line's alphas, which GitHub also marks as prereleases, so a fallback
  answer never outranks stable with a dev build. When one source fails, the other's release is offered only
  if it moves the install forward. A partial answer that reads as up to date or as a
  downgrade may be wrong about what the failed source serves, so the check reports the
  failed source's error instead. Both failing reports the beta source's error. The
  downgrade rule below applies to whatever is picked: when both answers are behind the
  install, the newer is offered as a downgrade and never auto-notified.
- **Publishing.** A stable release also publishes to the beta manifest whenever that is a
  forward step for beta ([How CI Determines Upload Channels](#how-ci-determines-upload-channels)).

Dev reads only its own manifest (or `dev_url`). Its alphas of the next minor outrank every
stable and beta release of the current one, and a `dev_url` test server must answer for
itself.

### Channel Selection in UI

The Update Channel row (`ui_xml/update_channel_rows.xml`, shared by the Updates overlay
and the setup wizard) offers `"Stable\nBeta\nDev"` on every install, visible while
`show_update_settings` is 1. Its index is `/update/channel`, set through
`on_about_update_channel_changed`.

The row does not bind its selection to a subject; `lv_dropdown` has no such binding in
the XML engine. `UpdatesSettingsOverlay::sync_update_channel_rows()` seeds it from
`UpdateChecker::get_channel()` on activate.

### Switching Channels (and moving backward)

Changing the dropdown calls `UpdateChecker::on_channel_changed()`, which drops the
cached result, re-snapshots the config for the debug bundle's off-thread reader,
**clears the rate-limit clock**, and starts a fresh check. The rate-limit reset is
load-bearing: the limiter predates user-switchable channels, so without it the
check returns the previous channel's verdict and the Check for Updates row keeps advertising a
version the newly selected channel does not serve.

The check is a three-way comparison (`compare_channel_version()`), not the old
strict `latest > current`:

| Relation | Result |
|----------|--------|
| Channel is **ahead** | `UpdateAvailable`, `is_downgrade = false` - ordinary update |
| Channel is **behind** | `UpdateAvailable`, `is_downgrade = true` - offered, never auto-notified |
| **Same** or unparseable | `UpToDate` |

`Older` has to be actionable because channels are user-selectable. Someone who ran
the devel track and switched back to stable is *ahead* of the channel they now
want; under "offer only if newer" the check reports "Already up to date" forever
and there is no way back short of a manual reinstall.

A downgrade is deliberately quieter than an update:

- The auto-check **never** raises it unprompted (a transient bad manifest would
  otherwise push a "go back" prompt to the whole fleet at once).
- The Check for Updates row reads *"Switch to vX"*, not *"vX available"*.
- Tapping install shows a confirmation naming both versions before anything
  downloads.

**Config compatibility.** An older build loading a config written by a newer one
leaves it entirely alone - `run_versioned_migrations()` returns early when
`config_version > kCurrentConfigVersion` rather than stamping it down. Migration
gates are all `version < N` so none would fire anyway; an unconditional stamp would make
the newer build re-run already-applied migrations
on its next boot. Unknown keys survive because `Config::save()` serializes the
whole in-memory document. Pinned by `tests/unit/test_config_migration_future.cpp`.

### Dev Channel Custom URL

The dev channel supports an explicit URL override. The channel selection stays in
settings.json; the URL itself lives in the root-owned
`/var/lib/helixscreen/update_urls.json` (see "R2 Base URL Override" below for the
trust rules and per-platform location). settings.json's web-editable storage is
exactly why the app ignores any `dev_url`/`r2_url` key it finds there:

```json
{
  "dev_url": "http://192.168.1.100:8080/dev/"
}
```

When `dev_url` is set, the checker fetches `{dev_url}/manifest.json` directly instead of using R2. The URL must use `http://` or `https://` scheme. This is useful for testing dev builds served from a local machine.

### How CI Determines Upload Channels

The channel is declared by the **`RELEASE_CHANNEL` file at the repo root**, on the
branch being tagged. `scripts/release-channel.sh` reads it and the release workflow
consumes its output; nothing is inferred from the tag string.

| `RELEASE_CHANNEL` | R2 channels | GitHub release | Docs deploy |
|-------------------|-------------|----------------|-------------|
| `stable` | `stable`, then `beta` | full release | yes |
| `beta` | `beta`, then `dev` | prerelease | yes |
| `dev` | `dev` | prerelease | yes |

The first channel is the declared one; the rest follow it. A following channel takes the
release only while that moves it forward: a stable `1.1.2` goes to a beta manifest at
`1.1.1`, and skips one already at `1.2.0-beta.1` while stable still publishes.

Each maintenance line carries its own value, so cutting a release is just tagging
the right branch (`release/1.0` holds `stable`; `main` holds `dev` while it ships alphas
and `beta` while it ships betas and release candidates).

**Why not derive it from the tag.** Routing is a property of the branch, not of the
version string. Three things break when the tag decides: the `dev` channel cannot
be spelled in a version at all; a plain `v1.1.0` tag cut from the trunk would reach
the stable fleet, and the pre-upload guard cannot refuse it because `1.1.0 > 1.0.0`
is a forward move; and a stable-line release candidate (`1.0.1-rc.1`) could not be
tested on a prerelease channel while still belonging to the stable line. Declaring
the channel in a tracked file per branch makes cutting a release nothing but tagging
the right branch. The version string is then free to say only what it means:
`1.1.0-beta.3` is the third beta of 1.1, and `helix::version::Version` orders it
below `1.1.0` on precedence. See `RELEASE_PROCESS.md` § "The trunk's prerelease line".

**Stable does not publish to `dev`.** The `dev` channel follows the devel line, whose
alphas of the next minor outrank every stable release of the current one.

**No channel manifest moves backward.** Before anything uploads,
`scripts/channel-upload-guard.sh` reads each channel's served version and judges it on its
own: a backward move on the declared channel fails the run (override with the
`ALLOW_CHANNEL_DOWNGRADE` repository variable), and a following channel already ahead is
left off the upload, whatever the override says. Only a 404 means a channel has no
manifest yet. A manifest that cannot be read (a timeout, a 5xx, a body naming no version)
or a served version that cannot be ordered fails the run on the declared channel, with
no override for the unreadable case, and leaves a following channel off. The release workflow and
`recover-r2.yml` both publish only to the channels the guard keeps.

---

## R2 CDN Distribution

The primary update source is the R2 CDN at `releases.helixscreen.org`. This avoids GitHub API rate limits and provides faster downloads.

### Manifest Format

All channels use the same manifest schema, generated by `scripts/generate-manifest.sh`:

```json
{
  "version": "0.9.5",
  "tag": "v0.9.5",
  "notes": "Bug fixes and stability improvements",
  "published_at": "2026-02-07T10:00:00Z",
  "assets": {
    "pi": {
      "url": "https://releases.helixscreen.org/releases/v0.9.5/helixscreen-pi.zip",
      "sha256": "def456...",
      "size": 8123456,
      "zip_url": "https://releases.helixscreen.org/releases/v0.9.5/helixscreen-pi.zip",
      "zip_sha256": "def456...",
      "zip_size": 8123456
    },
    "pi32": { ... },
    "ad5m": { ... },
    "k1": { ... }
  },
  "installer": {
    "url": "https://releases.helixscreen.org/releases/v0.9.5/install.sh",
    "sha256": "0a1b2c...",
    "size": 901234
  }
}
```

Fields:
- `version` - Semver string without `v` prefix
- `tag` - Git tag with `v` prefix
- `notes` - Release notes: the version's CHANGELOG.md section
- `published_at` - ISO 8601 timestamp
- `assets` - Object keyed by platform (`pi`, `pi32`, `ad5m`, `k1`, `k2`)
  - `zip_url` - Download URL of the platform's `.zip` archive (unversioned filename, shared with Moonraker `type: zip` updates)
  - `zip_sha256` - SHA-256 hash of the zip archive
  - `zip_size` - Size in bytes of the zip archive
  - `url`, `sha256`, `size` - The same zip again. Releases ship no tarball, so these mirror the `zip_*` fields: the installer looks a platform up by `url`, and a reader that predates `zip_url` finds an entry that is still complete and correct.
  - The update checker prefers `zip_url` / `zip_sha256` when present and falls back to `url` / `sha256` otherwise, which is how it still reads the manifest of a release that shipped a tarball.
  - **No platform is zip-gated any more.** Releases before 1.1.0 withheld `zip_url` from `ad5m ad5x cc1 k1 k2 snapmaker-u1` (helixscreen#993): their pre-v0.99.102 in-app updaters verify with `unzip -tqq`, which BusyBox before 1.32 and the K2's OpenWrt cannot run, so they reject an intact zip as "Corrupt download". With the tarball gone those clients cannot self-update at all; they need a fresh install.
- `installer` - The release's bundled `install.sh` at its per-version URL, with its SHA-256 and size (`generate-manifest.sh --installer`). The root `install.sh` is replaced by every release, so only the versioned copy keeps matching this hash. Because the field sits inside the signed manifest, a consumer that runs the script (the easy installer) checks it against a signed hash rather than GitHub's asset digest. Absent from releases made before it existed.

Each manifest is signed: `<channel>/manifest.json.minisig` and `<channel>/manifest.json.pqsig` beside it (`docs/devel/RELEASE_SIGNING.md`).

### URL Structure

```
https://releases.helixscreen.org/
  install.sh                  (the latest release's; replaced by every release)
  stable/
    manifest.json
    manifest.json.minisig
    manifest.json.pqsig
  beta/
    (the same three files)
  dev/
    (the same three files)
  releases/
    v0.9.5/
      helixscreen-pi.zip
      helixscreen-ad5m.zip
      install.sh              (the manifest's "installer")
      ...
  verify/
    <platform>/<sha256>/helix-verify   (install.sh's pinned signature checker; never pruned)
  symbols/
    v0.9.5/
      pi.sym
      ad5m.sym
      ...
```

The plain-HTTP mirror `dl.helixscreen.org` (`server/dl-worker`) serves an allowlist of the
same paths for printers whose shell cannot speak HTTPS: `install.sh`, each channel's
`manifest.json`, `manifest.json.minisig` and `manifest.json.pqsig`, the release archives under `releases/`, the ESP32 boards'
over-the-air app and storage images beside them (`releases/<tag>/helixscreen-esp32-<board>-{app,storage}-<tag>.bin`),
and `verify/<platform>/<sha256>/helix-verify`.

### R2 Base URL Override

The R2 base URL can be overridden for testing. The override lives in
`/var/lib/helixscreen/update_urls.json`, NOT in settings.json: the updater
downloads a payload and runs its install.sh from wherever this URL points, and
settings.json sits where the web UI can write it. The file only counts when it
is owned by root or the app's user and has no group or world write bit
(`chown root:root ... && chmod 644 ...`); anything else is ignored with a
warning.

```json
{
  "r2_url": "https://my-test-cdn.example.com"
}
```

Default: `https://releases.helixscreen.org` (compiled as `kDefaultR2BaseUrl`).

**Where the state dir lives.** `/var/lib/helixscreen` on every platform - Pi, K1,
K2, AD5M, AD5X, CC1 and U1 all resolve the same compile-time `kStateDirDefault`
(`include/app_constants.h`); no platform falls back to `~/.helixscreen` for this
file. The Android app is the exception: it has no `/var/lib`, so
`android_configure_backup_dirs()` points the state dir at `files/state` in app storage
(`docs/devel/ANDROID_ASSETS.md`). systemd units create it via `StateDirectory=helixscreen`
(`StateDirectoryMode=0700`), and the SysV init script (`config/helixscreen.init`)
`mkdir -p`s it at boot. On a device where neither has run yet:

```bash
sudo mkdir -p /var/lib/helixscreen && sudo chown root:root /var/lib/helixscreen && sudo chmod 755 /var/lib/helixscreen
sudo install -o root -g root -m 644 update_urls.json /var/lib/helixscreen/update_urls.json
```

The parent must carry no group/world write bit or the file is ignored alongside
it.

### Manifest Signatures

Every manifest the checker reads, R2 or `dev_url`, must carry a prehashed minisign signature at `<manifest URL>.minisig` and post-quantum signatures at `<manifest URL>.pqsig` that verify against keys compiled into the app, or against `release_pubkey` and `release_pq_pubkeys` in the root-owned update_urls.json for a test server with its own keys (either one set replaces every compiled-in key). Which compiled-in key a channel accepts:

| Channel | Release key (`kReleasePublicKey`) | Dev key (`kDevPublicKey`) |
|---------|-----------------------------------|---------------------------|
| stable | accepted | refused |
| beta | accepted | refused |
| dev, and `dev_url` | accepted | accepted |

The signature's trusted comment must also be exactly `file:manifest.json channel:<the channel fetched>`, so a manifest signed for one channel is refused on another (`helix::release_signature::verify_channel_manifest()`). `UpdateChecker::fetch_verified_manifest()` refuses a missing, wrong-key, legacy, other-channel or failing signature before the manifest is parsed, and only a release parsed from a verified manifest (`ReleaseInfo::signature_verified`) with a SHA-256 is ever downloaded (`helix::release_is_verified()`). Setup, tests and rollout: [RELEASE_SIGNING.md](RELEASE_SIGNING.md).

### GitHub API Fallback

If the R2 manifest is unreachable (network error, HTTP error, missing manifest), the checker falls back to the GitHub API: on Stable the latest release, on Beta the newest beta-line release, and on Dev without a `dev_url` the newest prerelease (alphas are signed with the dev key, which the app trusts on Dev alone). A manifest that is served but fails its signature does **not** fall back: the check reports the refusal. The API only picks the release: when it is newer than the install, the checker fetches that release's own signed manifest, release-manifest.json and its .minisig and .pqsig, from `https://github.com/prestonbrown/helixscreen/releases/download/<tag>/`, and offers the release as installable only when the signature verifies for that tag and this channel (`helix::verify_github_fallback_release()`; [RELEASE_SIGNING.md](RELEASE_SIGNING.md) § "The GitHub fallback"). Version, download URL and SHA-256 then come from that manifest. A release with no such manifest (published before #2237), or one that fails, announces an update but is refused ("Couldn't reach the release server, so vX can't be verified or installed here").

- **Stable**: `GET /repos/prestonbrown/helixscreen/releases/latest` - parses single release object
- **Beta**: `GET /repos/prestonbrown/helixscreen/releases` - scans array for first non-draft prerelease, falls back to latest stable

GitHub responses are parsed for platform-specific assets. The update checker prefers an asset named `helixscreen-{platform}.zip` and falls back to the versioned tar.gz (`helixscreen-{platform}-v{version}.tar.gz`) only for a release old enough to have no zip. Still no fallback to arbitrary assets - wrong-platform binaries could brick embedded devices.

### Release Notes

The notification modal shows the `notes` of the manifest that was read. The release workflow fills it with the version's CHANGELOG.md section (`scripts/changelog-section.sh`), so a check downloads nothing else for them. A release read from the GitHub API without a signed manifest shows the release body.

---

## Platform Detection

The platform key is determined at compile time via preprocessor defines, in
`helix::platform::current_key()` (`src/platform/platform_table.cpp#current_key`):

| Define | Platform Key | Devices |
|--------|-------------|---------|
| `HELIX_PLATFORM_AD5M` | `ad5m` | The Klipper Mod buildroot build (`ad5m-br`) of the Flashforge Adventurer 5M |
| `HELIX_PLATFORM_ARMV7` | `armv7` | The unified armv7 build: Flashforge Adventurer 5M, Elegoo Centauri Carbon and the FLSUN V400's Speeder Pad, which installs the Centauri Carbon's package. A release publishes it only as the boards' own packages (`helixscreen-ad5m.zip`, `helixscreen-cc1.zip`, each with its board's art and preset), so `release_asset_keys("armv7", board)` is `armv7` and then the board's `legacy_release_asset` (`ad5m` or `cc1`), and the updater takes the board's package. Releases cut before the build carry the same names, so a move back to one needs nothing more |
| `HELIX_PLATFORM_MIPS` | `mips` | The unified MIPS build: Creality K1 series, FlashForge AD5X, Creator 5 and Creator 5 Pro. A release cut before that build has no `mips` asset, so `release_asset_keys(key, board)` also tries the resolved board's pre-unification asset (`board::info(board).legacy_release_asset`: `k1` or `ad5x`); a Creator 5 has none and answers to `mips` alone. A newer or older release with no asset for this board is refused (`decide_check_outcome()` reports `Error` with the release attached; the main thread renders `no_build_message()` with the board's display name). Stable stays selectable; only the message changes |
| `HELIX_PLATFORM_K2` | `k2` | Creality K2 series |
| `HELIX_PLATFORM_X86` | `x86` | x86_64 kiosk (DRM/fbdev) |
| `HELIX_PLATFORM_X86_DESKTOP` | `x86-desktop` | x86_64 Linux desktop window (SDL). Announces updates but never installs them: see [Builds that open the release page](#builds-that-open-the-release-page) |
| `HELIX_PLATFORM_SNAPMAKER_U1` | `snapmaker-u1` | Snapmaker U1 |
| `HELIX_PLATFORM_PI32` | `pi32` | Raspberry Pi (32-bit) |
| `HELIX_PLATFORM_ESP32` | `esp32` | BTT K-Touch firmware (no tarball updater) |
| `HELIX_PLATFORM_ANDROID` | `android` | The Android app. Updates come from Google Play or the release page |
| `HELIX_PLATFORM_IOS` | `ios` | The iPhone and iPad app. Updates come from the App Store or TestFlight |
| (default) | `pi` | Raspberry Pi (64-bit), and native dev builds |

Asset name format: `helixscreen-{platform}.zip` (e.g., `helixscreen-pi.zip`). Releases before 1.1.0 also published `helixscreen-{platform}-{tag}.tar.gz`; none do now.

---

## Download and Install Flow

### State Machine

The download lifecycle is tracked by `DownloadStatus`:

```
Idle (0) ─> Confirming (1) ─> Downloading (2) ─> Verifying (3) ─> Installing (4) ─> Complete (5)
                |                   |                 |                |               |
                v                   v                 v                v               v
             (cancel)           (cancel)          Error (6)        Error (6)     Restarting (7)
                |                   |                 |                |               |
                v                   v                 v                v               v
             Idle (0)           Idle (0)       (Retry or Close)  (Retry or Close)   _exit(0)
```

**Cancel is deferred, and the status enum lies about it.** `cancel_download()` only sets a flag
the worker reads *after* `trusted_download()` returns, while `hide_update_download_modal()` resets
`download_status` to `Idle` immediately. So "Idle" can mean "a worker is still inside an hour-long
blocking call". `download_in_flight()` is the real answer, and `start_download()` gates re-entry on
it - a second Install while the old worker is alive is **refused with an Error**, never queued and
never joined.

**Every early return from `start_download()` must report a status.** `update_download_modal.xml`
binds every container *and* every button row to a NON-ZERO `download_status`, so a silent return
leaves an empty dialog with no buttons - dismissable only by an undiscoverable backdrop tap.

**Complete (5) → Restarting (7) → exit.** `report_download_status()` only *queues* its subject
write, so `::_exit(0)` straight after it meant the completion frame never painted and the last
thing on screen was "Installing... Do not power off your printer." The worker now holds each
terminal frame long enough for the LVGL thread to render it (2s, then 1s) and hands the exit
itself to that thread via `queue_update()`, with a 5s backstop in case no main loop is draining.

### Download Steps

1. **Safety check**: Refuses to download while a job holds the machine: a print preparing, active or paused.
2. **Signature gate**: Refuses a release that did not come from a manifest whose signature verified, or has no SHA-256 (`helix::release_is_verified()`).
3. **Directory selection**: Scans candidate directories (`$TMPDIR`, `/tmp`, `/data`, `$HOME`, etc.) and picks the one with the **most free space** (at least 50 MB required, and for a known size three times the archive plus 28 MB: what `install.sh` needs beside the download to extract, and 8 MB for its rounding and the script it extracts first).
4. **HTTP download**: Uses `helix::tls::trusted_download()` with progress callback. UI updates throttled to every 2%.
5. **Size validation**: Rejects files < 1 MB or > 150 MB.
6. **Archive verification**: Validates archive integrity (python's `zipfile.testzip()` when python3 can test, `unzip -l` when it cannot, `gunzip -t` for a tar.gz from an older release) via `safe_exec()` (fork/exec, no shell).
7. **Architecture validation**: Extracts the binary from the archive and reads the ELF header to verify it matches the runtime architecture (ARM 32-bit vs AARCH64 64-bit). This prevents installing a Pi 64-bit build on a 32-bit Pi or vice versa.
8. **SHA-256 check**: The download must match the manifest's hash; a missing hash is refused.
9. **Install**: Forks `install.sh --local {archive} --update` itself and runs it with `execv()` in its own session, with its output in the install log.

### Install Script Discovery

The installer is found by searching these paths in order:
1. Resolved from `/proc/self/exe` (strips `/bin/helix-screen` to find install root)
2. /opt/helixscreen/install.sh
3. /root/printer_software/helixscreen/install.sh
4. /usr/data/helixscreen/install.sh
5. /home/biqu/helixscreen/install.sh
6. /home/pi/helixscreen/install.sh
7. `build/installer/install.sh` (development fallback, from `make installer`)

### Safe Execution

The tools the download and install steps run are spawned via `safe_exec()`, which uses `fork()/execvp()` directly, bypassing the shell entirely. This prevents command injection via crafted filenames or URLs. Stdout goes to `/dev/null`, and so does stderr unless a caller asks to capture it. `do_install()` forks the installer the same way, without a shell, and sends its stdout and stderr to the install log.

---

## Auto-Check Timer

After successful connection to a printer, `start_auto_check()` creates an LVGL timer:
- **Initial delay**: 15 seconds after startup
- **Periodic interval**: 24 hours (converted after the first check fires)

The auto-check callback:
1. Calls `check_for_updates()` with a notification callback
2. Skips notification if the version is **dismissed** (user previously chose "Ignore")
3. Skips notification if the printer is **printing or paused**
4. Populates release notes subject and shows `update_notify_modal`

### Dismissed Versions

Users can dismiss a specific version via the "Ignore" button. The dismissed version is stored in config at `/update/dismissed_version`. A version is considered dismissed if it is **less than or equal to** the dismissed version -- so only a *newer* version than what was dismissed triggers a notification.

### Automatic Updates and Rollback (prestonbrown/helixscreen#1304)

Settings > Updates > Automatic Updates stores `/update/auto_mode` (`helix::update::AutoUpdateMode`: 0 Off, 1 Download and ask, 2 Install overnight; default 1). `UpdateChecker::auto_update_tick()` runs every 5 minutes and asks `decide_auto_update()` (`src/update/auto_update_schedule.cpp`) what to do. Install overnight is offered only where `helix::update::auto_rollback_supported()` is true: the platform rule below accepts the install and the device test plan (§ "Rollback device test plan") has passed for its platform class (`kRollbackDeviceProven`, `include/system/update_rollback.h`). Elsewhere the row lists Off and Download and ask, and a stored Install overnight runs as Download and ask (`effective_auto_update_mode()`). An automatic install also waits while Klipper reports startup, shutdown or error (`AutoUpdateInputs::klippy_ready`, read from the klippy-state subject), and resumes if Klipper recovers inside the window; a manual Install Update is not affected.

Rollback, in order:

1. The automatic install runs `install.sh` with `HELIX_UPDATE_KEEP_PREVIOUS=1`. The installer keeps the previous tree at `<install>.old` and names it in `HELIX_UPDATE_PREVIOUS_FILE`, or refuses before touching anything when the update would not leave such a copy (in-place, payload, or off-partition updates). It also names it in `HELIX_UPDATE_SWAPPED_FILE` the moment the swap makes the new tree live: an automatic install that fails or times out after that point arms the guard from this note and restarts, so the launcher keeps or restores the new tree instead of leaving it live unguarded.
2. `UpdateChecker::arm_rollback_guard()` writes `update_rollback.armed` (install dir, previous dir, both versions) into `HELIX_ROLLBACK_DIR`, which `helix-launcher.sh` exports when the watchdog is present.
3. Right before running install.sh, which swaps the trees, an automatic install asks the main thread whether a job or a power-loss resume holds the machine, and gives up for the night if one does. The restart follows the install within seconds, so nothing runs a whole print on the other version's files.
4. The update restart: with the marker present, `helix-watchdog` exits to the launcher (`hand_clean_exit_to_service_manager`) instead of respawning in place. The launcher relaunches whenever a marker exists, valid or not, so a marker it cannot use never leaves the screen dark; it drops that marker and removes the kept copy it named when that copy is this install's own sibling. Paths are compared resolved (`pwd -P`), because the app names its install by `/proc/self/exe` while the launcher may run through a symlink.
5. The guarded launch runs the new tree's own launcher (`scripts/helix-launcher.sh`, installed as `<install>/bin/helix-launcher.sh`) as a child of the running launcher (`HELIX_ROLLBACK_SUPERVISOR`), so the new script, platform hooks and environment are judged with the new binaries. The new version, once its UI is up (`helix::update::on_ui_ready()`), writes `update_rollback.request` when the existing crash-loop detector put it in safe mode, or `update_rollback.healthy` after 150 s, and keeps `update_rollback.busy` present while a job holds the machine.
6. The watcher waits up to `HELIX_ROLLBACK_WINDOW` (600 s). Healthy: it deletes the previous tree and the marker. If that version later installs the next update in the same run, the new marker starts a fresh guard. Under `helixscreen.service` it first ends the launch (once nothing is busy) so the service restarts with refreshed units, writes `update_rollback.phase = units`, and keeps the previous tree until that restarted start is healthy too. A stop or shutdown (`update_rollback.stopping`, written by the watchdog on SIGTERM or SIGINT, or a signal to the launcher) ends the window without restoring; the guard resumes on the next start. Every guarded start is counted in `update_rollback.starts` before it runs, so a power loss, a reset or a reboot loop that never records a stop spends it. A recorded stop (no request pending) gives its start back and is counted in `update_rollback.stops`, up to `HELIX_ROLLBACK_MAX_STOPS` (10); stops past that spend their starts again, so a service manager that keeps stopping a hung version, or a graceful reboot loop, still runs out after at most 13 guarded starts. A version that reaches its healthy report ends the guard, so stops pile up only from runs shorter than 150 s. The units-phase handoff resets both counters. A request, the window running out, any other exit of the guarded launch, or more than `HELIX_ROLLBACK_MAX_STARTS` (3) counted guarded starts: it writes `self_restart_sentinel` (so `helixscreen-update.path` does not restart the service over the renames), moves the new tree aside, moves the previous one back, writes `update_rollback.result` and execs the restored launcher.
7. The restored version reads the result, records an `update_failure` with reason `rollback`, stores the failed version as dismissed so the scheduler never installs it again unprompted, and shows "Update Rolled Back". The notice is kept in `/update/rollback_notice` and shown on every start until it has been up for 120 s, so a restart right after the rollback does not lose it.

The platform rule:

| Platform | Rollback | Why |
|---|---|---|
| Pi, Pi 32-bit, x86 (systemd) | Yes, with the watchdog | Same-filesystem swap under `INSTALL_PARENT`, which the unit lists in `ReadWritePaths` |
| K1 series (`mips` or `k1` on the K1 board) | Yes, with the watchdog | SysV launcher loop; the watchdog hands the update restart back to it |
| AD5M on Klipper Mod (`ad5m`) | Yes, with the watchdog | Same SysV shape as the K1. Klipper Mod leaves no Forge-X or Z-Mod marker (`/opt/config/mod`, `/ZMOD`, `/usr/prog`), so it is not a mod payload |
| AD5M under Forge-X or ZMOD | No | The mod owns the install tree and updates it in place. Forge-X is recognized by its descriptor in the mod tree: `<mod>/.shell/common.sh` upstream (the AD5M), `<mod>/.shell/platform.sh` on the AD5X fork |
| AD5X, Creator 5, Creator 5 Pro (any firmware) | No | Share the `mips` key, but only the K1 board is proven: untested, add after a device run |
| CC1 (`cc1` on the CC1 board) | Yes, with the watchdog | SysV rc under COSMOS, proven with its GUI switcher: a switch inside the window ends the guarded launch like a service stop and gives its guarded start back, so switching GUIs restores nothing until it has happened more than `HELIX_ROLLBACK_MAX_STOPS` (10) times in one trial. The board has a DRM card and no `timeout`, so the launcher's EGL probe carries its own 10 s deadline (`scripts/helix-launcher.sh#probe_egl_with_deadline`) |
| Snapmaker U1 (`snapmaker-u1` on the U1 board) | Yes, with the watchdog | Same SysV launcher loop as the K1, proven on a paxx U1 running its own UI. Where paxx runs HelixScreen (its lmd hook binds the package), updates are the firmware's and the install is suppressed |
| FLSUN V400 (`armv7` on the V400 board) | No | Runs the CC1 package, but no device run has proven it |
| K2 | No | `/opt` cannot hold both versions; the old tree is staged off-partition |
| x86 desktop, Android, ESP32 | No | They never run the in-app installer |
| Any other platform key or board | No | The rule allows only what a device run proved |

Every platform difference lives in `rollback_support()` and its allow-list `kRollbackProvenPlatforms` (platform key plus the board it must resolve to, `src/update/update_rollback.cpp`); the runtime facts (guard exported, watchdog parent, install suppressed, mod tree) decide the rest. An install whose layout turns out not to allow a kept copy fails the automatic install cleanly; nothing is changed.

Known limits:

- Settings the new version wrote during its window stay as it left them where `config/*` are symlinks into `printer_data/config/helixscreen/` (§ "Moonraker Integration"); the restored version reads them as any older build reads newer settings.
- The window is wall-clock local time. On a board without a real-time clock whose time never syncs, 03:00 can be any real hour; the idle and no-job checks still apply.
- A unit refresh that breaks `ExecStartPre` stops the service before any launcher runs, so no guard can see it.
- A manual install (Install Update) that fails after its swap leaves the new tree live with no guard: only an automatic install keeps the previous tree and arms the guard from the swap note.
- An install.sh that times out is stopped where it is, so the steps after that point do not run; past the swap, the guard still judges the tree that is live.

#### Rollback device test plan

A platform class gets Install overnight only after this plan passes on one of its devices. Passed, both on 2026-11-24 from 1.1.0-rc.4: **systemd** on a Raspberry Pi 3B (MainsailOS, Debian 13; covers Pi, Pi 32-bit and the x86 kiosk), and **SysV with the watchdog** on a Creality K1C (Simple AF, BusyBox init; covers the K1 series and the AD5M on Klipper Mod). On 2026-11-25 the same SysV class passed on a Snapmaker U1 (paxx on its own UI) and on a CC1 (COSMOS), each from a main build; the AD5X and Creator 5 Pro read as mod payloads and stay off. Results are on #1304. Passing adds a row to `kRollbackProvenPlatforms`; everything without one stays off.

**AD5M under Forge-X (2026-11-24, 192.168.1.67).** Forge-X 1.4.1, HelixScreen v1.1.0 at `/opt/config/mod_data/helixscreen`, run by `S90helixscreen` inside the `/data/.mod/.forge-x` chroot. A mod payload, so the plan's R1-R9 do not apply. The check is that Install overnight stays off. Shipping `ad5m` builds (`HELIX_PACKAGING=1`) with `HELIX_LOG_LEVEL=debug`, started from the chroot's init with `HELIX_ROLLBACK_DIR` and `HELIX_SUPERVISED` set:

| Build | `[UpdateRollback] Automatic-update rollback:` | Install overnight |
|---|---|---|
| origin/main 5583751260 | `supported` | Offered: the probe knew Forge-X only by `<mod>/.shell/platform.sh`, and 1.4.1 ships `<mod>/.shell/common.sh` |
| With the descriptor fix | `mod_payload` | Hidden |

Afterwards the printer went back to the v1.1.0 tree it had, byte for byte (binary md5 matched), with its settings, Beta channel, env, telemetry and diagnostic uploads as before. `moonraker.conf` and `user.moonraker.conf` were unchanged. It rebooted to v1.1.0 under the chroot's init, and thelio's key logged in over ssh. The chroot has no `/etc/localtime`, so the app there logs in UTC.

**AD5X under Forge-X and Creator 5 Pro under Z-Mod (2026-11-25).** Both are mod payloads on the shared `mips` key, so the plan's R1-R9 do not apply, and the check is that Install overnight stays off. Both had HelixScreen 1.1.0-rc.3. An origin/main 9e17c82fe8 `mips` tree, with `HELIX_LOG_LEVEL=debug`, ran from the chroot's init: on the AD5X (192.168.30.254) that was `S80helixscreen` in `/usr/data/.mod/.forge-x`, with the app at `/opt/config/mod_data/helixscreen`; on the Creator 5 Pro it was the tree's own `config/helixscreen.init` in `/usr/data/.mod/.zmod`, with the app at `/srv/helixscreen`. `HELIX_ROLLBACK_DIR` and `HELIX_SUPERVISED` were set on both:

| Board | Diagnostics | `[UpdateRollback] Automatic-update rollback:` | Install overnight |
|---|---|---|---|
| AD5X | `mips / ad5x (Forge-X)` | `platform` | Hidden |
| Creator 5 Pro | `mips / creator5-pro (ZMOD)` | `platform` | Hidden |

The reason reads `platform` rather than `mod_payload` because `rollback_support()` consults the allow-list first, and neither board has a row. Both installs are mod payloads all the same, so adding a row would read `mod_payload` and stay off. Both printers went back to their rc.3 trees byte for byte, with config and Moonraker files unchanged, and were rebooted. The Creator 5 Pro came back from that reboot at 192.168.30.131.

**Snapmaker U1 (2026-11-25, 192.168.30.103): R1-R9 pass.** The unit runs paxx Extended firmware 1.6.0 with HelixScreen v1.1.0 from our installer at `/userdata/helixscreen` (`[components] gui: snapmaker`, no `/oem/apps/helixscreen`, so the app is self-updating), under BusyBox SysV: `S99screen` runs `config/helixscreen.init`, then the launcher, the watchdog and the app. `HELIX_ROLLBACK_DIR` is `/userdata/.helixscreen/rollback-helixscreen`, and the launcher log is `/var/log/helixscreen/launcher.log`, persistent on this overlay root. The watchdog logs to `/home/lava/printer_data/logs/syslog`. The test builds are 9e17c82fe8 with a scratch `{"snapmaker-u1", Board::SnapmakerU1}` row, `kAutoUpdateIdleSeconds = 60` and the ctl server, built in `toolchain-snapmaker-u1` and packaged by hand (they report 1.2.0-alpha.1). With the row the app logs `Automatic-update rollback: supported`. `serve-local-update.sh --platform snapmaker-u1 --no-build` serves 99.0.0, and the timezone (Noronha, Sao Paulo, Halifax, New York) puts the clock in the window. Times are UTC.

| Run | Result | Evidence |
|---|---|---|
| R3 happy path | PASS | 05:48:30 tick; 05:50:58 install.sh exit 0, armed; 05:51:01 guarded start 1 from a child launcher of the unchanged outer one; 05:53:35 healthy; `.old` removed. `ls -la /userdata` and `config/` diffs show only the crash counter and telemetry files |
| R1 launch failure | PASS, `exit_42` | 06:12:42 guarded start; backoff to failure 5, "Restart loop detected ... exiting watchdog with code 42" 06:14:16; restored 06:14:17 (94 s). The notice shows, and again on a restart within 120 s but not after. `dismissed_version` is 99.0.0, and with 99.0.0 still served the next check says "version 99.0.0 is dismissed" |
| R2 hang | PASS, `timeout` | 06:24:10 guarded start; 06:34:11 timeout, watchdog stopped; restored 06:34:12 |
| R7 broken new launcher | PASS, `exit_2` | 06:42:09 guarded start and restored the same second |
| R5 crash loop | PASS, `crash_loop` | With the line above: three SIGABRTs from 07:19:50, Safe Mode start 07:22:49, restored 07:22:55, no `safe_mode.flag` left. With a line that spares only `crash_loop_safe_mode`, the Safe Mode start aborts too and the guard restores at 600 s with `timeout` |
| R6 too many starts | PASS, `too_many_starts` | `starts` set to 3, reboot; restored at boot with no guarded start |
| R8 stop during the window | PASS | `S99screen stop` 61 s in, and once a reboot: "Stopped during the rollback window", the trial files and `.old` kept; start 2 resumes and is healthy (07:34:00, and 07:44:55 after the reboot) |
| R4 reboot during a hang | PASS, `timeout` | Reboot 63 s in; start 2 at boot (logged on the restored boot clock); restored 600 s after start 2 |
| R9 shipping rule | PASS | Without the row: `Automatic-update rollback: platform`, `auto_update_overnight_available` 0, a stored Install overnight runs as Download and ask with no install in the window. Install from the notice: no `.old`, no `update_rollback.*`, no guard line, and the watchdog respawns in place under the same launcher |

The v1.1.0 installer on this unit counts paxx's lmd hook (`<paxx-firmware>/etc/hooks/lmd.d/30-helixscreen.sh`) as firmware ownership by itself, so its install.sh refuses every install there, the in-app updater's included: a boot-started app's overnight install ends in `install.sh exit: code=1` ("HelixScreen is managed by your firmware") before touching anything. The runs therefore start the service from a shell exporting `HELIX_IGNORE_FIRMWARE_MANAGED=1`, which stands in for stock firmware. § "Who decides `updates_externally_managed()`" has the rule install.sh applies. After the runs the U1 is back on its v1.1.0 tree byte for byte (959 files), with its settings, env, init scripts and `moonraker.conf` unchanged; it boots v1.1.0 under `S99screen`, and thelio's key logs in. Moonraker's database is restored from a live `sqlite3 .backup`, so its `unsafe_shutdowns` counter is one higher.

**CC1 (2026-11-25, 192.168.1.52).** OpenCentauri COSMOS 26.10.1, HelixScreen v1.1.0-rc.5 at `/user-resource/helixscreen` with the watchdog, started by SysV rc: `S96gui-switcher` runs `config-manager ui screen_ui` (grumpyscreen), whose `HELIXSCREEN_WRAPPER` shim execs `/etc/init.d/helixscreen`; the watchdog writes `/var/run/gui.pid`, which the switcher's stop signals. Builds of origin/main 9e17c82fe8 with the ctl server, `kAutoUpdateIdleSeconds = 60` and a scratch `{"cc1", Board::Cc1}` row; R9 used main's rule as it is.

| Run | Result |
|---|---|
| R3 | Pass: healthy at 150 s, `.old` removed |
| R1 | Pass: watchdog exit 42, restored with `exit_42` |
| R2 | Pass: restored at 600 s with `timeout`; the notice shows again on a restart inside 120 s and not after; 99.0.0 dismissed |
| R5 | Passes, `crash_loop`, with the abort placed after `consume_safe_mode_marker()` and sparing `s_safe_mode_active`: the watchdog's Safe Mode start writes the request. The recipe's line, after `crash_loop_detected_and_record()`, aborts that Safe Mode start too, so it ends in `timeout` |
| R6 | Passes, `too_many_starts`, with the EGL probe's own deadline where `timeout` is missing (`scripts/helix-launcher.sh#probe_egl_with_deadline`). The boot launcher probes the new binary before the guard runs, the CC1 has `/dev/dri/card0`, and its BusyBox has no `timeout`: without the deadline a binary that hangs holds the launcher forever, with no screen and no rollback. A hung binary costs boot 10 s |
| R7 | Pass: `exit_2` at once |
| R8 | Pass, both the service stop and a reboot: kept files and `.old`, resumed at start 2, healthy |
| R4 | Passes with the same probe deadline: start 2 after boot, restored at its 600 s with `timeout` |
| R9 | Pass: `auto_update_overnight_available` 0 with a stored Install overnight; a manual install logs `Automatic-update rollback: platform`, keeps no `.old` and arms nothing |
| GUI switcher | Pass: `gui-switcher stop` inside the window ends the guarded launch like a service stop (files and `.old` kept, nothing left running, screen blanked by the switcher); `start` resumes at start 2 and `restart` at start 3, one UI each time, then healthy. Each stop or restart inside the window spends a guarded start, so a fourth would restore a healthy version with `too_many_starts` |

That run predates the stop refund in step 6, which gives a recorded stop its guarded start back; a CC1 re-check of four or more switches inside the window is owed.

Afterwards the printer went back to the rc.5 tree it had (all 940 file md5s matched), its settings, env, `/etc/init.d/helixscreen`, `moonraker.conf` and `helixscreen.conf`; it rebooted to rc.5 on the screen under the same switcher chain, and thelio's key logged in over ssh. `/var/lib` there is a tmpfs overlay, so `/var/lib/helixscreen/update_urls.json` is gone after each reboot and a test setup writes it again.

| Run | New version | Expected |
|---|---|---|
| R1 launch failure | A static ELF for the platform that exits 1 | The watchdog backs off (3, 6, 12, 24, 48 s) and exits 42 after about 95 s; restored, reason `exit_42` |
| R2 hang | A static ELF that prints a version for `--version` and otherwise sleeps | Nothing reports healthy; restored after 600 s, reason `timeout` |
| R3 happy path | The unmodified 99.0.0 build | Healthy at 150 s; only `<install>.old` and the `update_rollback.*` files are removed (on systemd after the restarted start is healthy too). `ls -la <install parent>` and a `config/` diff before and after show nothing else changed |
| R4 reboot during a hang | R2's build, reboot about 60 s in | Start 2 after boot, restored at that start's timeout |
| R5 crash loop | 99.0.0 with `if (!s_safe_mode_active && !get_runtime_config()->crash_loop_safe_mode) std::abort();` right after `s_safe_mode_active = consume_safe_mode_marker();` in `src/application/application.cpp`. The line must spare the watchdog's Safe Mode start: that start comes 120 s after the third crash, outside the app's own detector window, so a line that spares only `crash_loop_safe_mode` aborts it too and the run ends in `timeout` | The watchdog's crash dialog spaces the starts, so its Safe Mode start (not the app's 3-in-120 s detector) writes `.request`; restored, reason `crash_loop` |
| R6 too many starts | R2's build; `echo 3 > $D/update_rollback.starts`, reboot | Restored before 99.0.0 starts, reason `too_many_starts` |
| R7 broken new launcher | R3's build with `<install>/bin/helix-launcher.sh` replaced by `#!/bin/sh` + `exit 2` | Restored at once, reason `exit_2` |
| R8 stop during the window | R3's build; stop the service (and once, reboot) about 60 s in | "Stopped during the rollback window", no rollback, the trial files and `.old` kept; the next start resumes at start 2 and passes |
| R9 manual update | A build with `kRollbackDeviceProven` set false as a scratch edit, or on a platform the rule excludes | No Install overnight row; Install Update installs as before: no `.old`, no `update_rollback.*`, no guard line |

Every run: the app logs `Automatic install: keeping the previous version` and `Rollback armed: ...`; the launcher logs `Update installed; relaunching under the rollback guard`, then the new launcher's own start lines from a child PID (on SysV this is the watchdog handing back; a respawn in place fails the class). After a rollback: "Update Rolled Back" shows (again on a restart within 120 s, not after), `/update/dismissed_version` is 99.0.0 and no install starts at the next tick, About shows the old version, and on SysV no second launcher or orphaned `helix-screen` remains.

Rerunning it on a device:

1. Build the platform with the ctl server compiled in and, as uncommitted edits, `kAutoUpdateIdleSeconds = 60` (`include/system/auto_update_schedule.h`) so the idle wait is short. Install it with `install.sh --local --update`; it is the previous version. `bin/helix-watchdog` must be in the install, or Install overnight is absent and that is the platform's result.
2. `HELIX_TEST_PRINTER=<host> HELIX_TEST_USERNAME=<user> scripts/serve-local-update.sh --platform <p> --configure-remote` once (on a non-Pi platform write its two files by hand, as the script's header says). On a K1, `--platform k1` serves `helixscreen-mips.zip` under the `mips` asset key the app asks for. `release-mips` refuses a build with the ctl server, so package that one by hand.
3. For each run, start the server, then restart the service: the app reads the manifest about 15 s after start and then once a day.
4. R1 and R2 need real ELF stand-ins: `UpdateChecker` reads the new `bin/helix-screen`'s ELF header before install.sh runs and refuses a shell script ("Binary too small to be valid ELF"). Build them static with the platform's toolchain (for the K1, `mipsel-k1-linux-musl-gcc -static` from `toolchain-mips`); R2's must answer `--version`, which install.sh runs. R7's launcher can stay a shell script, since only `bin/helix-screen` is checked. Repack the zip with the stand-in and serve it with `--no-build`, which re-signs the manifest.
5. Reach the window through Settings > Language & Time > Timezone: pick a zone where local time is just before 03:00 and leave the screen untouched. With no job and no power-loss resume pending, the install starts at the first 5-minute tick inside the window.
6. Watch `$D` (`HELIX_ROLLBACK_DIR`, `<install parent>/.helixscreen/rollback-<install name>`) and catch `update_rollback.result` as it appears; the restored app deletes it within seconds. Launcher log: `journalctl -u helixscreen -f` on systemd. On SysV boards whose `/var/log` is tmpfs it is in the board's state root, `/usr/data/helixscreen-state/logs/launcher.log` on the K1 (`<install parent>/.helixscreen/logs/` before that root exists), outside the trees a swap moves. The K1 watchdog logs to syslog (`/var/log/messages`, tmpfs, UTC).

On a real printer, check `print_stats` is idle before every install, restart and reboot.

install.sh sets umask 022, so a tree it installs is 0755 whether the app was started at boot or restarted from an ssh session (Dropbear's sessions run with umask 077).

---

## State, Marker and Sentinel Files

The update path is four cooperating programs: the app (`src/update/update_checker*.cpp`, `src/update/update_rollback.cpp`), `helix-watchdog` (`src/helix_watchdog.cpp`), the launcher (`scripts/helix-launcher.sh`) and the installer (`scripts/lib/installer/*.sh`, run as `install.sh`), plus `config/helixscreen-update.service` when systemd supervises. They share no memory and no socket. Everything one tells another travels as a file, so every file below is a protocol message, and a copy that outlives its message is how one program misreads the next run.

Locations used in the table:

- **Guard dir**: `HELIX_ROLLBACK_DIR`, `<install parent>/.helixscreen/rollback-<install name>`. The launcher creates and exports it only when the watchdog is present and the directory is writable, and it sits beside the install so the swap never moves it. Every file in it is named `update_rollback.<name>`. A file the C++ side writes goes through `src/update/update_rollback.cpp#write_rollback_file` (temporary name, then rename); the launcher's counters do the same through `scripts/helix-launcher.sh#helix_rollback_set_count`.
- **Writable dir**: `helix::writable_path()`, the config directory of the running install (`HELIX_CONFIG_DIR`, else `config/` under the install).
- **State dir**: `app_constants::update::state_dir()`, `/var/lib/helixscreen` by default.
- **Fallback dir**: `app_constants::update::backup_fallback_dir()`, `$HOME/.helixscreen`.

### Files

| File and where it lives | Written by, and when | Read by, and what it does | Removed when | A stale copy causes |
|---|---|---|---|---|
| `update_rollback.previous` (guard dir). One line: `previous_dir=<path>` | `install.sh`, through `HELIX_UPDATE_PREVIOUS_FILE`, when an automatic install kept the old tree at `<install>.old` (`scripts/lib/installer/release.sh`) | The app after install.sh exits 0, in `src/update/update_checker_install.cpp#arm_rollback_guard`: the path goes into the armed marker | By `arm_rollback_guard` right after reading it, and by `do_install` before each automatic install | Nothing in practice: the app deletes it before every automatic install, so only a note from an install that never ran could be read |
| `update_rollback.swapped` (guard dir). Same one-line format | `install.sh`, through `HELIX_UPDATE_SWAPPED_FILE`, the moment its swap makes the new tree live | The app when install.sh failed or timed out: `src/update/update_rollback.cpp#install_swapped_tree` decides whether the new tree is live, so the guard arms from this note and the launcher keeps or restores it | Same as `.previous` | A failed install read as swapped, which would arm a rollback onto a tree that never moved. The pre-install delete prevents it |
| `update_rollback.armed` (guard dir). Lines `install_dir=`, `previous_dir=`, `from_version=`, `to_version=` | The app, `arm_rollback_guard`, after an automatic install succeeded or failed past the swap | The watchdog (`src/helix_watchdog.cpp#rollback_marker_present`): an update restart exits to the launcher instead of respawning in place. The launcher (`scripts/helix-launcher.sh#helix_rollback_armed`): validates it, resolves both paths, and runs the guarded start. The app: keeps `<install>.old` during stale-copy cleanup (`rollback_guard_armed`), runs the busy-file timer, and decides at startup whether to report healthy or ask for a rollback | Launcher: `helix_rollback_disarm` on a healthy finish, after a restore, or when the marker is unusable (it also deletes the kept copy if that is this install's own sibling). App: `disarm_rollback_guard` when a manual install ends the trial | The launcher relaunches instead of respawning in place, and a marker that is valid (kept copy still present) runs a guarded trial and can restore an old tree over a good install. An unusable one is dropped at the next launcher start |
| `update_rollback.starts`, `update_rollback.stops` (guard dir). One integer each | The launcher only: `starts` before each guarded start, `stops` when a recorded stop gives its start back (`helix_rollback_refund_start`); the units-phase handoff resets both | The launcher: more than `HELIX_ROLLBACK_MAX_STARTS` (3) counted starts restores with `too_many_starts`; stops past `HELIX_ROLLBACK_MAX_STOPS` (10) stop being refunded | `helix_rollback_disarm` | Starts already spent: a restore earlier than the trial deserves, with reason `too_many_starts`. A garbled value reads as 0 |
| `update_rollback.healthy` (guard dir). Empty | The app, `on_ui_ready`, 150 s after the UI is up when the crash-loop detector did not trigger | The launcher's watcher (`helix_rollback_watch`) and its main loop: ends the window, then the launcher removes the kept tree. Under a service manager it also starts the units phase first | The launcher before every guarded start, when the watcher hands off, and in `helix_rollback_disarm` | Would end the next trial at once as healthy. The launcher deletes it before each guarded start, so it cannot outlive a start |
| `update_rollback.request` (guard dir). `reason=<token>` | The app, `on_ui_ready`, as `reason=crash_loop` when the app's own crash-loop detector put it in Safe Mode or the watchdog started it in Safe Mode; the launcher's watcher as `reason=timeout` when the window runs out | The launcher, which restores the previous tree and passes the reason on in `.result` | `helix_rollback_disarm` | An immediate restore of the next armed trial, with a reason that belongs to an earlier one. Only reachable after a kill between write and disarm |
| `update_rollback.stopping` (guard dir). One newline | The watchdog (`src/helix_watchdog.cpp#note_rollback_stop`) on SIGTERM or SIGINT. A stop that reaches only the launcher sets `HELIX_SHUTTING_DOWN` instead, which the loop reads the same way | The launcher after the guarded launch ends: with no request pending, a stop is not a failed update, so the start is refunded and the guard resumes on the next start | The launcher at each guarded start and when it consumes it; `helix_rollback_disarm` | A later failure read as a stop, so no restore. Cleared at every guarded start |
| `update_rollback.busy` (guard dir). Empty | The app, every 30 seconds while armed (`kRollbackBusyPollMs`), when a job or a power-loss resume holds the machine | The launcher before the units-phase service restart: it waits while the file exists | The app when idle or disarmed; `helix_rollback_disarm` | A service restart that waits for a job that is gone, until the app starts and refreshes it |
| `update_rollback.phase` (guard dir). The word `units` | The launcher, once a healthy start under a service manager must be restarted with refreshed units | The launcher's loop and watcher: under `HELIX_SERVICE_RESTARTS`, `.healthy` is final only in this phase | `helix_rollback_disarm` | The next trial under a service ends at its first healthy report, skipping the units restart |
| `update_rollback.handoff` (guard dir). Empty | The launcher, beside `phase=units`, when it ends its own launch so the service manager restarts everything with refreshed units | The launcher after the guarded child exits: it breaks out of its loop instead of restoring | The launcher on that break and at each guarded start; `helix_rollback_disarm` | One launch ended early, which a service manager answers with a restart |
| `update_rollback.guard` (guard dir). The launcher's PID | The launcher at each guarded start | The launcher after the guarded child exits: its absence while a marker exists means the guard finished healthy and the version it passed installed the next update, so it relaunches under a fresh guard | `helix_rollback_disarm` | A later install's marker read as the old guard's own failure, so a restore instead of a fresh guarded relaunch. Only reachable after a SIGKILL |
| `update_rollback.result` (guard dir). Lines `from_version=`, `to_version=`, `reason=` | The launcher after a restore (temporary name, then rename) | The restored app in `on_ui_ready`: records `update_failure` with reason `rollback`, dismisses the failed version, stores `/update/rollback_notice` | The app, as soon as it reads it | An "Update Rolled Back" notice and a dismissed version for an old failure. Only if the app never started after the restore |
| `update_restart` (state dir when it exists, else fallback dir; `app_constants::update::update_restart_marker_path`). Empty | The app (`src/update/update_checker_install.cpp#perform_update_restart`) just before `_exit(0)` after a successful install | The watchdog on every loop turn (`src/helix_watchdog.cpp#main`): a clean exit with the marker is an update restart, so it exits to the launcher or service manager and shows no crash dialog | The watchdog, on first sight, always | A later clean exit(0) treated as an update restart: the watchdog hands off instead of respawning in place |
| `self_restart_sentinel` (fallback dir; the update unit and the launcher use `<install parent>/.helixscreen/`, the same directory whenever the install is under `$HOME`). Empty, or install.sh's PID while it runs. Legacy copy: `/tmp/helixscreen_self_restart` | The app before install.sh (with its PID) and before the restart (`UpdateChecker::write_self_restart_sentinel`); the launcher during a rollback restore | `helixscreen-update.service`: skips its restart while it exists, because the watchdog handles it. The app: `sentinel_installer_running` and `settle_sentinel_after_connect` | The app: `settle_self_restart_sentinel` when nothing installed; `settle_sentinel_after_connect` once it is older than `kFreshSentinelSeconds` after Moonraker connects; the legacy path on every connect | `helixscreen-update.path` skips the restart after a later Moonraker update, so Mainsail shows a new version while the old one runs |
| `update_success.json` (writable dir of the new install; JSON `version`, `from_version`, `platform`, `timestamp`) | `TelemetryManager::write_update_success_flag`, called by the app after a successful install and before the restart | `TelemetryManager::check_previous_update` at init: enqueues the `update_success` event. Crash checks: a `<dir>/crash.txt` beside it is the old binary dying after the swap, so it is not reported | `check_previous_update`, always, even when telemetry is off or the file is malformed | A real crash hidden from telemetry as an update restart |
| `<dir>/crash.txt` (writable dir) | The app's crash handler, or the watchdog for a signal death (`crash_record::write_external`) | `TelemetryManager` (crash event) and `CrashReporter::consume_crash_file`, which rotates it to `<dir>/crash_1.txt` | Rotated at the next start; the installer deletes the old tree's crash files from the config it restores | A repeated crash report, or one wrongly suppressed while `update_success.json` also exists |
| `.crash_restart_count` (writable dir). One start per line: kernel boot id and seconds since boot | The app at every start (`src/application/process_guards.cpp#crash_loop_detected_and_record`) | The app: three starts in 120 s within one boot is a crash loop and enters Safe Mode, and with an armed guard writes `update_rollback.request` | A clean shutdown or a supervisor SIGTERM clears it (`clear_crash_marker_signal_safe`); the launcher clears it on a restore; the installer deletes it from the config it restores into a new tree | A false crash loop on the next start, and Safe Mode |
| `safe_mode.flag` (writable dir, fallback `/tmp/helix-screen-safe-mode.flag`) | The watchdog, when the user picks Safe Mode after a crash loop (`write_safe_mode_marker`) | The app at start (`src/application/process_guards.cpp#consume_safe_mode_marker`): boots without the Moonraker connection | The app on reading; the launcher on a restore (`helix_rollback_clear_trial_markers`) | One start without the printer connection |
| `.uninstalling` (`/var/lib/helixscreen/` and `<install parent>/.helixscreen/`). Empty | `uninstall.sh` before any destructive work | `helixscreen-update.service`: does not restart helixscreen while it exists | `clean_helix_state_dirs` at the end of the uninstall | An update restart that never happens on that device |
| `.helixscreen-update.tar.gz` or `.zip`, with `.validate` and `.installer` scratch dirs (the writable directory with the most free space, never inside the install root; `compute_update_staging_dir`) | The app while downloading | The app (ELF check, installer extraction) and `install.sh --local` | The app after the install and on every failure path | Occupied space on a small partition; the next download overwrites it |
| `.helixscreen-space-probe.<pid>` (the service definition directory, `/etc/init.d` or the systemd unit dir) | `UpdateChecker::service_dest_probe_error`, before an update that writes the service file | Nobody: creating a new file is the test, because overwriting an existing file succeeds on a full filesystem | The same function, immediately | A few bytes of hidden clutter on a root filesystem that is tight; the PID in the name keeps a leftover from satisfying a later probe |
| `<dir>/update_urls.json` (state dir) | An operator or `scripts/serve-local-update.sh --configure-remote` | `helix::config_trust::read_update_urls`: counts only when the file and its directory are owned by a trusted user; supplies `dev_url`, `r2_url`, `release_pubkey` and `release_pq_pubkeys` (named keys replace every compiled-in key on every channel) | Never by the update path | The app checks a dev server or alternate CDN that no longer exists |
| `<install>.old`, `<install>.old.<digits>` (beside the install) | `install.sh`'s swap | The launcher restores from it; the app's `cleanup_stale_old_install` removes it unless the guard is armed | The launcher on a healthy finish; the app's cleanup; a manual install | Wasted space, and on a tight partition an install that cannot swap |
| `.helix-screen.lock` (writable dir) | The app at start, `flock` | The next app instance, which refuses to start while it is held | The kernel, when the process exits | A file lock leaked into a forked child once blocked the post-install restart; it is opened close-on-exec now |

### Rules implemented twice

The update path has several rules written once in C++ and once in shell. A change to one must change the other. The last column says whether a single test input pins both sides or only each side's own tests exist.

| Rule | C++ site | Shell site | Shared fixture |
|---|---|---|---|
| The kept previous tree is `<install>.old` or `<install>.old.<digits>` and nothing else | `src/update/update_rollback.cpp#is_kept_previous_of` | `scripts/helix-launcher.sh#helix_rollback_is_kept_copy` | No. `tests/unit/test_update_rollback.cpp` and `tests/shell/test_helix_launcher_rollback.bats` each pin their side |
| The `.armed` marker keys and the `.result` keys | `src/update/update_rollback.cpp#format_rollback_marker`, `parse_rollback_result` | `scripts/helix-launcher.sh#helix_rollback_armed`, `helix_rollback_restore` | No. The bats suite writes markers by hand and the unit test builds them from the C++ writer |
| Update-manager stanza switched off and back on | `include/moonraker_config_manager.h#MoonrakerConfigManager` | `scripts/lib/installer/moonraker.sh#update_manager_off_awk` | Yes: `tests/fixtures/moonraker_stanza` (`on.conf`, `off.conf`), read by `tests/unit/test_update_checker.cpp` and `tests/shell/test_moonraker_config.bats` |
| Where the update download and the installer's extraction go: the writable directory with the most free space | `src/update/update_checker_download.cpp#get_download_path`, `src/settings/helix_cache_dir.cpp#get_helix_cache_dir` | `scripts/lib/installer/platform.sh#detect_tmp_dir` | No. `tests/unit/test_cache_dir.cpp` and `tests/shell/test_platform_cache_dirs.bats` |
| The service destination must take a new file before an update starts | `src/update/update_checker_install.cpp#service_dest_probe_error` | `scripts/lib/installer/requirements.sh#check_service_dest_space` | No. `tests/unit/test_update_checker.cpp` and `tests/shell/test_install_service_dest_space.bats` |
| The install source names `install.sh` may record | `src/update/install_provenance.cpp#"constexpr const char* kInstallSources[]"` | `scripts/lib/installer/printer_seed.sh#install_source_allowlist` | No. `tests/unit/test_install_provenance.cpp` and `tests/shell/test_install_source.bats`. The telemetry worker keeps a third list in `server/telemetry-worker/src/schema.ts` |
| The directories that hold cache and logs outside an install root | `include/helix_install_roots.h#"kStateRoots"` | `scripts/lib/installer/common.sh#"HELIX_STATE_DIRS=\"/mnt/UDISK"` | No. `tests/unit/test_install_provenance.cpp` checks the C++ list against `assets/config/platforms.json`; no test compares it to the shell list |
| Which trial files a restore clears so the restored version starts clean: `safe_mode.flag`, `.crash_restart_count`, `gpu_3d_guard`, `gpu_blur_guard`, and the `/tmp` Safe Mode fallback | `src/application/process_guards.cpp#consume_safe_mode_marker` and the path helpers beside it | `scripts/helix-launcher.sh#helix_rollback_clear_trial_markers` | No. `tests/shell/test_helix_launcher_rollback.bats` pins the shell side |
| First-boot preset seed matches the runtime preset apply | `src/printer/printer_detector.cpp` calling `Config::apply_preset_file` | `scripts/lib/installer/printer_seed.sh#seed_full_preset_for_printer` | No. `tests/shell/test_printer_seed_wiring.bats` |

---

## Moonraker Integration

HelixScreen registers itself with Moonraker's `update_manager` for updates via Mainsail/Fluidd web interfaces. This is a **parallel update path** -- users can update either from the HelixScreen touchscreen UI or from the web UI.

### Configuration Block

The installer appends this to `moonraker.conf`, unless moonraker.conf or a file it pulls in with `[include]` already holds one:

```ini
[update_manager helixscreen]
type: web
channel: stable
repo: prestonbrown/helixscreen
path: /opt/helixscreen
```

Key points:
- `type: web` -- Moonraker downloads ZIP assets from GitHub releases (workaround for mainsail-crew/mainsail#2444 where `type: zip` always shows UP-TO-DATE)
- Do not add `install_script` or `managed_services`: a `type: web` stanza does not read them and Moonraker warns about unparsed config. Do not add `persistent_files` either: it is read, but it matches top-level names of `path:` only and the release zip ships a top-level `config/`, so it cannot preserve anything useful (listing `config` restores it to `config/config`, nested entries never match)
- User config files live in `printer_data/config/helixscreen/` (outside the managed path) and `$INSTALL_DIR/config/<file>` are symlinks into it, so the targets survive Moonraker's `shutil.rmtree`; `config/restore-user-config.sh` re-creates the symlinks after extraction (run by `refresh-service-units.sh` on systemd and by `helixscreen.init` `start` elsewhere)
- release_info.json -- Written to the install directory so Moonraker can detect the installed version
- A systemd path unit (`helixscreen-update.path`) watches release_info.json and restarts the service after Moonraker extracts an update
- As a self-healing fallback, `helixscreen.service` runs `refresh-service-units.sh` on every start to re-template systemd units and install missing watcher units

#### Listed on Stable only

Moonraker picks the release it offers: `releases/latest` on its stable lane, and on beta the first entry of `releases?per_page=1`, the newest release of every line. It offers an update whenever that release's version differs from the installed one, downgrades included, and an `asset_name` the release lacks falls back to `assets[0]` (#2147). So the stanza always names `channel: stable` and is listed only while the app follows Stable and runs a stable build: on a prerelease, `releases/latest` is older than what runs, so the entry would offer a downgrade. On Beta or Dev updates come from the screen. The installer side is `docs/devel/INSTALLER.md` § "Listed on Stable only".

The app keeps it that way: `UpdateChecker::sync_moonraker_channel()` runs on every Moonraker discovery (the `moonraker_update_channel` step in `src/application/discovery_steps.cpp`), on a channel change (`UpdateChecker::on_channel_changed()`), and when the beta-features toggle moves a stored Dev channel. It runs only when Moonraker is on this host (`helix::is_moonraker_on_same_host()`) and the stanza's `path:` resolves to this running install's directory (`app_get_install_root()`), so a remote screen or a second instance never touches someone else's stanza. It finds the stanza the way Moonraker reads it: it lists the `config` root, downloads `moonraker.conf` and every file its `[include]` lines reach (`helix::system::download_config_include_graph()`; patterns resolve against the including file's directory and may be globs), and `MoonrakerConfigManager::find_section_file()` names the file Moonraker reads the stanza from last. With no listed stanza it looks for one the installer switched off (`MoonrakerConfigManager::has_switched_off_section()`). Each download is issued from the main thread and abandoned once the printer changes, so a walk never reaches a torn-down API. A download that fails abandons the sync: a config missing one of its files cannot say which stanza wins.

On Stable a switched-off stanza is switched back on (`MoonrakerConfigManager::switch_section_on()`) and a listed one is held to `channel: stable` (`set_existing_value()`); on Beta or Dev (Dev without beta features is Stable) a listed one is switched off (`switch_section_off()`: every line of the section behind `#~ `, closed by `#~ # end [update_manager helixscreen]`). Switching on is strict: only a block with the exact header, the exact prefix on every line and that end line counts, so a user's own commented-out lines are never switched on. The result is uploaded to the same file. It never creates a stanza: where none exists, the installer judged the update unsafe or found no `moonraker.conf`. Where a firmware mod owns moonraker.conf (`helix::firmware_mod_owns_moonraker_conf()`), only `user.moonraker.conf` is edited (`UpdateChecker::stanza_file_editable()`).

Moonraker reads its config only at startup, so whether to restart it is decided from what it has loaded, not from the file: `machine.update.status` lists a `helixscreen` entry in `version_info` exactly when Moonraker lists HelixScreen, with the channel it follows (`UpdateChecker::moonraker_entry_matches()`). Every sync that finds this install's stanza asks, whether or not it wrote the file, and restarts Moonraker when the two disagree. A restart skipped because `update_manager` was busy, the status could not be read, the restart failed or the app restarted in between is therefore made by the next sync. A restart is made only when it can change the outcome: the stanza's file must be the one copy of `[update_manager helixscreen]` among the files Moonraker reads (another copy, in a firmware mod's conf or a second include, decides whatever ours says), and a restart already made for the same file state and channel is not repeated. Either case is logged once and left, so a mismatch nothing here can fix never restarts Moonraker in a loop; a printer switch (`UpdateChecker::detach()`) clears that memory. While a job holds the machine (`job_holds_machine()`: preparing, printing or paused) nothing is written or restarted: the job is checked when the sync starts, again just before the upload (the download takes round-trips a print can start in), and again before the restart, and `UpdateChecker::defer_moonraker_sync_until_job_ends()` runs the sync again once the job ends.

A commented-out `#~ [update_manager helixscreen]` that is not a whole switched-off block (edited by hand, or damaged by an editor that trimmed the `#~ ` prefix) is left alone and logged, on both sides; the installer also warns about it and adds no new stanza beside it, so the file never ends up holding a live stanza next to a dead copy. `UpdateChecker::detach()`, which runs on every printer teardown, bumps a generation that every hop of the sync checks, so a sync in flight across a printer switch is dropped. The restart drops the app's websocket; the reconnect's discovery runs the sync again, finds Moonraker matching and does nothing, so there is no restart loop.

#### Moonraker version requirement (helixscreen#993)

**This stanza requires Moonraker >= v0.10.0 (or a git checkout newer than 2025-01-19).** The installer probes for the capability and skips writing the stanza when it isn't there - see `moonraker_asset_name_support()` in `scripts/lib/installer/moonraker.sh`, which inspects the installed Moonraker source (found via `find_moonraker_update_manager_dir()`) rather than parsing a version string, since `v0.9.3-73-gfab6c5c1`-style descriptions can't be ordered across branches. It returns three states: `supported` (net_deploy.py containing `asset_name`), `unsupported` (zip_deploy.py/web_deploy.py, or a net_deploy.py without it), and `undetermined` (no source found - preserves the previous behavior and warns, rather than guessing). On `unsupported` the installer also *removes* an already-written stanza.

Asset selection lives in Moonraker's `NetDeploy._get_remote_version()` (moonraker/components/update_manager/net_deploy.py). It seeds `release_asset = assets[0]` and only overrides it when release_info.json's `asset_name` **exactly** matches an asset name; a miss logs `Asset '<name>' not found` at INFO and downloads `assets[0]` anyway. Support for `asset_name` arrived in commit `530f1c2016` (2025-01-19), which also renamed zip_deploy.py to net_deploy.py; the first tag containing it is **v0.10.0** (2026-01-21). Every earlier version reads `assets[0]` unconditionally and never looks at `asset_name`.

That matters because the GitHub API returns release assets **sorted by name**, and `_extract_release()` runs `shutil.rmtree(self.path)` *before* opening the archive. On an unsupported Moonraker the in-UI update button therefore wipes the install directory and then fails with `zipfile.BadZipFile: File is not a zip file`. Release symbol assets are named `symbols-<platform>.sym.zst` specifically so they sort after the `helixscreen-*` artifacts and never land in `assets[0]` (see the guard in `.github/workflows/release.yml`).

**Rollback is unsupported on every Moonraker version, including master.** `NetDeploy.rollback()` ignores `asset_name` entirely - it is still hardcoded to `result.get('assets', [{}])[0]`. The Mainsail/Fluidd rollback button will always fetch the alphabetically-first asset regardless of what release_info.json says, so it cannot be made to work from our side. Use HelixScreen's built-in updater or re-run the installer pinned to a version instead.

### Service Allowlist

The installer also adds `helixscreen` to `moonraker.asvc` (the service management allowlist in the printer_data directory). Moonraker reads that file only at startup, so a run that appends the entry restarts Moonraker once; until then Mainsail and Fluidd cannot restart HelixScreen.

### Migration

The installer detects and migrates old `type: git_repo` and `type: zip` configurations to `type: web`, cleaning up any leftover sparse clone directories. Existing `type: web` sections are stripped of `managed_services` and `install_script` (unread, so Moonraker warns) and of `persistent_files` (read, but unable to match our layout).

### Platform Scope

Moonraker integration is configured on **all platforms except AD5M** (which typically lacks a Mainsail/Fluidd web UI).

---

## User-Facing UI

### Updates Settings Overlay (`settings_updates_overlay.xml`)

Opened from the **Updates** row in the HELIXSCREEN group of the Settings root (`row_updates`), and from the upgrade banner's Update button. `UpdatesSettingsOverlay` (`src/ui/settings/ui_settings_updates.cpp`) owns it:
- **Update Channel** dropdown - Stable/Beta on any install, Stable/Beta/Dev with beta features enabled (see [Channel Selection in UI](#channel-selection-in-ui))
- **Check for Updates** row (triggers manual check, description bound to `update_version_text` subject)
- **Install Update** row (visible only when `show_update_settings == 1`, `updates_unavailable == 0` and `update_status == UpdateAvailable`, in one `bind_flag_if` expression)
- **Software Updates** notice "Managed by your firmware" (visible when `updates_firmware_managed == 1`; the channel, check and install rows hide)
- **Software Updates** action row "Not available here. Update from a terminal." (visible when `updates_unavailable == 1`; opens an info QR modal pointing at the docs)

The root row's status line (`settings_status_updates`) summarizes the same state: up to date, `X available`, checking, check failed, the installed version, or managed by firmware. The root row hides only when `show_update_settings`, `updates_firmware_managed` and `updates_unavailable` are all 0.

The **Current Version** row (7-tap to toggle beta features) stays in the About overlay (`about_settings_overlay.xml`, under Help & About). Toggling beta there re-runs `UpdatesSettingsOverlay::sync_update_channel_rows()` so the Updates page shows the right channel row.

### Update Notification Modal (`update_notify_modal.xml`)

Shown automatically by auto-check when an update is found:
- Header with version info
- "View Changelog" toggle button that reveals a scrollable markdown area (`ui_markdown` bound to `update_release_notes`)
- "Ignore" button (dismisses this version) and "Install" button (opens download modal)

### Builds that open the release page

Two builds never run the tarball updater. Every install intent, the Updates overlay's Install
Update row and the notification's Install button alike, reaches
`UpdatesSettingsOverlay::show_update_download_modal()`, which on these builds opens a page with
`SDL_OpenURL` instead of the download modal:

| Build | Opens |
|-------|-------|
| Android | The Play listing for a Play install, else the GitHub release page (`helix::android::update_url`) |
| `x86-desktop` | The GitHub release page for the offered release (`helix::release_page_url`, `include/system/release_page.h`); a toast says so when no browser opens. The user installs with `install.sh --update` |

`release_page_url()` falls back to the latest release when the channel is not on GitHub (dev)
or the manifest's version is not a safe tag. On `x86-desktop`, `UpdateChecker::start_download()`
also refuses outright, so no future path into it can run the installer, which would treat an
in-app update as the kiosk flavour.

### Download Modal (`update_download_modal.xml`)

Multi-state modal driven by `download_status` subject:

| State | UI |
|-------|------|
| Confirming (1) | Version info + Cancel/Install buttons |
| Downloading (2) | Progress bar + percentage + Cancel button |
| Verifying (3) | Spinner + "Verifying..." text |
| Installing (4) | Spinner + "Installing..." + "Do not power off" warning |
| Complete (5) | Success icon + "Update installed!" (no buttons - the restart is automatic) |
| Error (6) | Error icon + error text + "Close" / "Retry" buttons |
| Restarting (7) | "Hang on, we'll be right back!" - the last frame before `_exit(0)` |

### LVGL Subjects

| Subject | Type | Purpose |
|---------|------|---------|
| `update_status` | int | `Status` enum (Idle/Checking/UpdateAvailable/UpToDate/Error) |
| `update_version_text` | string | Status text for the Check for Updates row |
| `update_new_version` | string | New version number (e.g., "0.9.6") |
| `update_channel` | int | Selected channel (owned by `SystemSettingsManager`, not UpdateChecker) |
| `download_status` | int | `DownloadStatus` enum |
| `download_progress` | int | 0-100 percentage |
| `download_text` | string | Status text shown in download modal |
| `update_release_notes` | string | Markdown release notes for notification modal |
| `update_changelog_visible` | int | Toggle for changelog visibility in notification |

---

## Configuration Reference

The channel setting lives under the `/update/` key in `settings.json`; the URL
overrides live in the root-owned `/var/lib/helixscreen/update_urls.json` (see
"R2 Base URL Override" above):

| Key | Where | Type | Default | Description |
|-----|-------|------|---------|-------------|
| `/update/channel` | settings.json | int | `0` | Update channel: 0=Stable, 1=Beta, 2=Dev |
| `/update/dismissed_version` | settings.json | string | `""` | Version the user chose to ignore |
| `r2_url` | update_urls.json | string | `""` | R2 base URL override (default: `https://releases.helixscreen.org`) |
| `dev_url` | update_urls.json | string | `""` | Custom manifest URL for dev channel |
| `release_pubkey` | update_urls.json | string | `""` | Minisign public key (the `RW...` line) that manifests on every channel are checked against instead of the compiled-in release and dev keys; for a test server signing with its own key |
| `release_pq_pubkeys` | update_urls.json | string | `""` | The test server's post-quantum key lines (the text of its `.pub`, lines joined by `\n`), checked against every `.pqsig` instead of the compiled-in ones; set with `release_pubkey` |

---

## Developer Guide

### Adding a New Platform

1. `mk/cross.mk`: the `PLATFORM_TARGET` block (with a `HELIX_PLATFORM_*` define in its
   `TARGET_CFLAGS`), a `<platform>-docker` target, `REL_LABEL.<platform>`, and
   `release-<platform>` / `package-<platform>` targets
2. `src/platform/platform_table.cpp`: an `#elif` in `current_key()` and a row in `kPlatforms`; then
   the known-platform lists in `tests/unit/test_update_checker.cpp`
3. `assets/config/platforms.json`: the platform's entry (`scripts/check_platform_manifest.py --strict`
   cross-checks it against the package targets)
4. `.github/workflows/release.yml`: an entry in the build matrix. `scripts/generate-manifest.sh`
   discovers platforms from the uploaded file names, so it needs nothing
5. `server/crash-worker/src/index.ts`: `KNOWN_PLATFORMS` (and its test), then **deploy the
   worker**, or it refuses the new platform's crash reports
   (`tests/shell/test_update_platform_coverage.bats` fails until the list matches)
6. The installer: `detect_platform` / `get_download_platform` in `scripts/lib/installer/platform.sh`
   if the installer should pick it, and `validate_tarball`'s ELF expectation in `release.sh`
7. `firmware/helixscreen-esp32/components/helixapp/app_srcs_excluded.txt` for any new source file

### Testing Update Checks

Run the program with `--test` mode and verbose logging:

```bash
./build/bin/helix-screen --test -vv
```

Navigate to Settings -> Updates -> Check for Updates. The log output shows the full check flow including R2 fetch, GitHub fallback, and version comparison.

### Testing with a Custom Dev Server

Serve a manifest locally, signed with a throwaway key (the app refuses an unsigned one;
[RELEASE_SIGNING.md](RELEASE_SIGNING.md)):

```bash
# Build a local manifest
scripts/generate-manifest.sh \
  --version "99.0.0" \
  --tag "v99.0.0" \
  --notes "Test build" \
  --dir ./releases/ \
  --base-url "http://192.168.1.100:8080/dev" \
  --output ./manifest.json

# Sign it with test keys, never a release key; the trusted comment must be exactly this
minisign -G -W -p test.pub -s test.key
minisign -S -s test.key -m manifest.json -t "file:manifest.json channel:dev"
bash -c 'source scripts/lib/pq_sign.sh &&
  pq_generate M8 ml.pem && pq_generate S1 slh.pem &&
  pq_sign manifest.json "file:manifest.json channel:dev" ml.pem slh.pem manifest.json.pqsig &&
  { pq_key_line M8 ml.pem; echo; pq_key_line S1 slh.pem; echo; } > test.pq.pub'

# Serve all three
python3 -m http.server 8080
```

Configure HelixScreen:

```json
{
  "update": {
    "channel": 2
  }
}
```

in settings.json, and

```json
{
  "dev_url": "http://192.168.1.100:8080/",
  "release_pubkey": "RW...",
  "release_pq_pubkeys": "TTg...\nUzE..."
}
```

in `/var/lib/helixscreen/update_urls.json` (root-owned, mode 644; see "R2 Base
URL Override" for the trust rules), where `release_pubkey` is the second line of
`test.pub` and `release_pq_pubkeys` the two lines of `test.pq.pub` joined by `\n`. The app
then checks every manifest against those keys instead of the release keys, and says so in its
log.

### End-to-End Self-Update Testing on Device

Use `scripts/serve-local-update.sh` to drive the complete download → install → restart
cycle without publishing a real release. See the script's `--help` for full setup.

**Quick setup (once per device):**

```bash
export HELIX_TEST_PRINTER=helixscreen.local   # device hostname or IP
export HELIX_TEST_USERNAME=pi                  # SSH username

# Configures dev channel, copies install.sh to /tmp/, enables debug logging
./scripts/serve-local-update.sh --configure-remote
```

**Two testing paths:**

| Path | Command | When to use |
|------|---------|-------------|
| Via update checker | Trigger from Settings → Updates → Check for Updates | Tests the full self-update flow |
| Direct local install | `ssh USER@PRINTER 'sh /tmp/install.sh --local /tmp/helixscreen-update.zip'` | Tests install.sh in isolation, bypasses update checker |

`--configure-remote` copies `install.sh` to `/tmp/` on the device automatically, enabling the direct path without an extra transfer step.

**Signing.** Every run signs `manifest.json` into `manifest.json.minisig` and
`manifest.json.pqsig` with local test keys, created on first use in
`~/.helixscreen-local-update-key/` (`HELIX_LOCAL_UPDATE_KEY_DIR` overrides) and kept between
runs; it needs OpenSSL 3.5 or later. `--configure-remote` writes their public halves as
`release_pubkey` and `release_pq_pubkeys` beside `dev_url` in update_urls.json, so the device
accepts the local manifest and nothing signed by any other key. A device configured before the script signed needs
`--configure-remote` once more; until then its check reports "manifest is not signed" or
"the signature does not match". The script refuses a key directory holding a release or dev key.

#### The Two-Install Rule for `update_checker*.cpp` Changes

When you change `update_checker*.cpp` (or any code that participates in the install flow),
**two consecutive installs are required** before you can observe the effect of your change:

| Install | Which binary runs the update? | What you see |
|---------|-------------------------------|-------------|
| First | The **old** binary - still in memory | Old update-checker behavior. Your fix is on disk but not in the running process. |
| Second | The **new** binary - restarted after first install | Your change is now live. |

This is an inherent property of self-updating executables: the running process cannot
replace its own instructions mid-flight. Linux keeps the old inode in memory even after
`install.sh` swaps the file on disk. Only after the process exits and the watchdog restarts
it does the new binary take over.

**Practical workflow:**
```bash
# Serve the build (--no-build reuses the last archive for fast iteration)
./scripts/serve-local-update.sh --no-build

# On device: trigger update from Settings → Updates → Check for Updates
# → install completes, helix-screen restarts (1st install done, new binary running)

# Trigger update again from the UI  ← this is the one that exercises your change
```

`serve-local-update.sh` always serves version `99.0.0`, which is higher than any real
binary version, so the freshly restarted binary immediately sees a pending update and
lets you trigger the second install right away.

#### Monitoring Logs on Device

The service writes all output - launcher, watchdog, and app - to the systemd journal.
Use `-u helixscreen` (unit name) rather than `-t` (syslog identifier) to capture
everything, including install.sh lines forwarded through update_checker:

```bash
# Follow live, surviving service restarts
journalctl -u helixscreen -f

# Start from the last 50 lines (useful after the service has already been running)
journalctl -u helixscreen -f -n 50

# Dump the entire current boot session (offline analysis)
journalctl -u helixscreen -b
```

> **Note:** `journalctl -t helix -f` filters by syslog identifier, not unit name, and
> may show no output if the identifier doesn't match exactly. Stick with `-u helixscreen`.

`journalctl -f` continues across service restarts automatically - you don't need to
rerun it after the watchdog brings the new binary up.

### Unit Tests

- `tests/unit/test_update_checker.cpp` - Version comparison, JSON parsing, status enums, lifecycle, subjects, dismissed versions, auto-check timer

Run with:

```bash
./build/bin/helix-tests "[update_checker]"
./build/bin/helix-tests "[update_channel]"
```

### Release Workflow

Pushing a `v*` tag builds every platform, signs the channel manifests and publishes to the
channels the branch's `RELEASE_CHANNEL` names. The steps are in
[RELEASE_PROCESS.md](RELEASE_PROCESS.md). Devices pick the update up on their next
auto-check (within 24 hours).

---

## Troubleshooting

### Update Check Fails

**Symptom**: "Error: Network request failed" or "Error: HTTP 403"

- Check network connectivity from the device
- R2 CDN may be down -- the checker automatically falls back to GitHub API
- GitHub API has rate limits (60 requests/hour unauthenticated). `kMinCheckInterval` caps a single
  running instance at 6 checks/hour, but the limiter is in-process only -- rapid restarts reset it
  and can exhaust the quota.
- Check logs: `./build/bin/helix-screen --test -vv` and look for `[UpdateChecker]` messages

### No Asset for Platform

**Symptom**: "No asset found for platform 'pi' in release X.Y.Z"

- The release may not have been built for this platform
- Check the manifest at `https://releases.helixscreen.org/stable/manifest.json`
- Verify `helix::platform::current_key()` returns the expected value for the device

### Wrong Architecture

**Symptom**: "Error: Wrong architecture" during install

- The binary in the archive doesn't match the device's CPU architecture
- This is an ELF header check: ARM 32-bit (`armv7l`) vs AARCH64 (`aarch64`)
- Ensure the correct platform archive was downloaded (e.g., `pi32` for 32-bit Pi OS)

### Download Fails (No Space)

**Symptom**: "Error: No space for download"

- The checker requires the archive plus twice the archive plus 28 MB free in the download directory (what `install.sh` needs beside the download to extract it, and 8 MB for its rounding and the installer script it extracts first; 50 MB at the minimum)
- Check disk space: `df -h`
- On embedded devices, `/tmp` may be a small tmpfs. The checker tries `/data`, `/mnt/data`, and other persistent storage paths.

### Install Script Not Found

**Symptom**: "Error: Installer not found"

- `install.sh` must be executable in the install directory
- Check: `ls -la /opt/helixscreen/install.sh` (or equivalent path)
- The checker searches multiple paths including resolving from the running binary's location

### Moonraker Update Not Showing

**Symptom**: HelixScreen doesn't appear in Moonraker's update manager

- Check that `[update_manager helixscreen]` exists in `moonraker.conf` or a file it `[include]`s
- Check that `helixscreen` is listed in `moonraker.asvc`
- Check that release_info.json exists in the install directory
- Restart Moonraker after config changes

### Debug Logging

Enable verbose logging for full update system trace:

```bash
./build/bin/helix-screen -vv  # DEBUG level shows all UpdateChecker messages
./build/bin/helix-screen -vvv # TRACE level for maximum detail
```

Or for deployed installations, set `HELIX_LOG_LEVEL=debug` in `~/helixscreen/config/helixscreen.env` and restart the service.

---

## Key Files

| File | Purpose |
|------|---------|
| `include/system/update_checker.h` | UpdateChecker class declaration |
| `src/update/update_checker.cpp` | State machine, getters, check entry point, auto-check timer |
| `src/update/update_checker_release.cpp` | Manifest parsing, signature checks, version comparison |
| `src/update/update_checker_fetch.cpp` | The check worker: manifest and GitHub fetches |
| `src/update/update_checker_download.cpp` | Download staging, the download worker, verification |
| `src/update/update_checker_archive.cpp` | Archive extraction and checks, tool lookup |
| `src/update/update_checker_install.cpp` | Running install.sh, rollback guard, restart |
| `src/update/update_checker_moonraker.cpp` | Moonraker update entry, self-restart sentinel, external updates |
| `src/update/update_checker_subjects.cpp` | The `update_*` / `download_*` subjects |
| `src/settings/system_settings_manager.cpp` | `update_channel` subject and persistence |
| `src/ui/settings/ui_panel_settings.cpp` | Settings root: the Updates row and its status line |
| `src/ui/settings/ui_settings_updates.cpp` | UpdatesSettingsOverlay - channel rows, check/install, download modal callbacks, firmware-managed and unavailable notices |
| `src/ui/settings/ui_settings_about.cpp` | AboutSettingsOverlay - version info, branding, easter eggs, the beta 7-tap |
| `ui_xml/update_notify_modal.xml` | Auto-check notification modal |
| `ui_xml/update_download_modal.xml` | Multi-state download/install modal |
| `ui_xml/settings_updates_overlay.xml` | Updates settings overlay: channel, check, install, notices |
| `ui_xml/about_settings_overlay.xml` | About overlay: version, branding, contributors |
| `scripts/generate-manifest.sh` | Manifest generator for CI and dev |
| `scripts/bundle-installer.sh` | Builds the bundled `install.sh` (used for `--update` mode) via `make installer` |
| `scripts/lib/installer/moonraker.sh` | Moonraker update_manager configuration |
| `.github/workflows/release.yml` | CI: build, release, R2 upload |
| `tests/unit/test_update_checker.cpp` | UpdateChecker unit tests |
