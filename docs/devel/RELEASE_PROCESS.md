# HelixScreen Release Process

This document describes how to create and publish releases of HelixScreen.

---

## Table of Contents

- [Version Scheme](#version-scheme)
- [Automated Release Pipeline](#automated-release-pipeline)
- [Creating a Release](#creating-a-release)
- [Release Checklist](#release-checklist)
- [Hotfix Releases](#hotfix-releases)
- [Pre-release Versions](#pre-release-versions)

---

## Version Scheme

HelixScreen uses [Semantic Versioning](https://semver.org/):

```
MAJOR.MINOR.PATCH[-PRERELEASE]
```

| Component | When to Increment |
|-----------|-------------------|
| **MAJOR** | Breaking changes (config format, API, incompatible UI changes) |
| **MINOR** | New features, backwards-compatible |
| **PATCH** | Bug fixes, documentation, minor improvements |
| **PRERELEASE** | `-alpha.N`, `-beta.N` and `-rc.N`, all from the trunk; its `RELEASE_CHANNEL` says which stage it is in |

> ### A prerelease sorts below its release, and the whole scheme rests on that
>
> `helix::version::Version` implements Semantic Versioning 2.0.0 precedence
> (`src/core/version.cpp`), so `1.1.0-beta.1 < 1.1.0-beta.2 < 1.1.0-rc.1 < 1.1.0`.
> That ordering is what lets the trunk ship `1.1.0-beta.N` while `release/1.0`
> still ships `1.0.x`: a beta outranks every 1.0 hotfix and is still superseded by
> the real `1.1.0` when it publishes.
>
> The same question gets asked in three languages, so three implementations exist:
> the app (`src/core/version.cpp`), CI's pre-upload channel guard
> (`scripts/version-compare.sh`), and the Android versionCode
> (`scripts/android-version-code.sh`). They share one set of cases in
> `tests/fixtures/version_precedence.txt`, and adding a version there fails every
> suite that disagrees with it. Change one comparator and you change all three.
>
> `sort -V` is not one of them and must not be used: GNU version sort orders
> `1.1.0` **before** `1.1.0-beta.1`, the opposite of semver.

### Suffixes the tooling accepts

`-alpha.N`, `-beta.N`, `-rc.N`, with N from 1 to 29. The Android versionCode packs
the suffix into a 100-wide lane and errors on anything it does not recognize rather
than guess an ordinal, so a novel suffix fails the release build instead of
shipping an unpublishable APK. Build metadata (`+sha`) does not affect precedence
and is not used.

### Examples

- `v1.0.0` - First stable release
- `v1.2.0-alpha.1` - First alpha of the 1.2 line, from `main` on the dev channel
- `v1.2.0-beta.1` - First beta of the 1.2 line, from `main` on the beta channel
- `v1.2.0-rc.1` - Release candidate, same line, higher precedence than any beta
- `v1.2.0` - The 1.2 stable release, the commit `release/1.2` is cut from
- `v1.2.1` - Bug fix on the 1.2 line, from `release/1.2`
- `v2.0.0` - Breaking changes

### The trunk's prerelease line

The trunk carries the next minor through every prerelease stage, and its
`RELEASE_CHANNEL` names the stage. A minor's release branch is cut from the trunk
when its stable release ships:

| Stage | Trunk versions | Trunk `RELEASE_CHANNEL` | Publishes to |
|-------|----------------|-------------------------|--------------|
| Alpha | `1.2.0-alpha.N` | `dev` | dev |
| Beta | `1.2.0-beta.N` | `beta` | beta + dev |
| Release candidate | `1.2.0-rc.N` | `beta` | beta + dev |
| Stable | `1.2.0`, tagged on `release/1.2` as it is cut | `stable` on `release/1.2` | stable + beta |

| Branch | Versions | Channel |
|--------|----------|---------|
| `release/1.0` | `1.0.0`, `1.0.1`, `1.0.2` ... | stable + beta |
| `release/1.1` | `1.1.0`, `1.1.1` ... | stable + beta |
| `main` | `1.2.0-beta.N`, then `1.2.0-rc.N` | beta + dev |
| `release/1.2`, once cut | `1.2.0`, `1.2.1` ... | stable + beta |

**What each stage promises.** An alpha is built while features are still going
in and may be missing pieces. A beta is intended to be usable day to day and may
have rough edges. Beta has no feature freeze: features keep landing on the trunk
between betas. The freeze starts at the first release candidate, and from then the
trunk takes fixes only until the stable cut.

**Where each stage ships.** Alphas go to the dev channel and nowhere else. Betas
and release candidates also upload to TestFlight (the public link), never to Google
Play. Play takes stable releases only (`ANDROID_PLAY_STORE.md`).

The trunk names the release it is heading for, so a prerelease install says which
minor it belongs to. Precedence runs `1.2.0-alpha.N < 1.2.0-beta.N < 1.2.0-rc.N <
1.2.0`, so each step from dev to beta to stable is a forward move, and a `1.1.x`
hotfix on the stable line never looks like an upgrade to a 1.2 prerelease. Once
`release/1.2` is cut, the trunk moves to the next minor (`1.3.0-alpha.1`) and back
to `dev`, in the same change. See `BRANCHING.md`.

---

## Automated Release Pipeline

The release process is fully automated via GitHub Actions (`.github/workflows/release.yml`).

### Trigger

Pushing a tag matching `v*` triggers the release workflow:

```bash
git tag v1.2.0
git push origin v1.2.0
```

### Dry run

Only a `v*` tag push publishes. `workflow_dispatch` is always a dry run of the whole pipeline, on any ref:

```bash
gh workflow run release.yml --ref <branch> -f platforms=x86   # platforms empty = full matrix
```

A dry run creates no GitHub release and sends nothing to Play, Discord or the website, and pushes no home-server image: the `homeserver-image` job builds that image and starts the container once in both modes, and pushes in a release only. Its R2 uploads go to the scratch bucket under `dry-run/<run_id>/` with version `0.0.0-dryrun.<run_id>`, and the would-be release assets go to the `dry-run-release-assets` workflow artifact. The scratch bucket has no public domain, so a dry run reads every key back with the scratch credentials, and its manifests carry a placeholder base URL (`https://scratch.invalid/<prefix>`) that `dry-run-verify` checks against; a publish run checks what the public URL serves. The `dry-run-verify` job then runs `scripts/verify-dry-run-release.sh` against both and deletes the prefix. `tests/shell/test_release_dry_run.bats` fails any publishing step that is not gated on `RELEASE_MODE == 'publish'` and does not write through `R2_PREFIX`.

### Signed channel manifests

Every channel's `manifest.json` is published with a prehashed minisign signature beside it, `<channel>/manifest.json.minisig` in R2 (#1834). The easy installer and HelixScreen's own update checker check it against the release key compiled into them before they trust any hash in the manifest, and refuse a missing or failing signature. The `upload-r2` job's "Generate and sign channel manifests" step runs `scripts/sign-release-manifest.sh` before anything uploads; the upload puts each signature up before its manifest and checks that R2 serves it unchanged.

- **Approval:** a stable or beta publish asks for `release-signing` approval twice, once for `upload-r2` and once for `upload-symbols`, which start as soon as their builds finish.
- **R2 write access** (`R2_ACCESS_KEY_ID`, `R2_SECRET_ACCESS_KEY` for `helixscreen-releases`) is an environment secret of `release-signing` and `release-signing-dev`, read by `upload-r2` and `upload-symbols` on a publish run; see the R2 credentials section of [RELEASE_SIGNING.md](RELEASE_SIGNING.md).
- **A release** waits for a reviewer to approve the `release-signing` environment, which holds the `HELIX_RELEASE_MINISIGN_KEY` secret (the text of the minisign `.key` file; its password in `HELIX_RELEASE_MINISIGN_PASSWORD`). It verifies the result against `.github/release-minisign.pub`, the same public key the clients compile in. A missing secret, a placeholder `.pub` or a secret that is not that key's pair fails the release before any manifest goes live.
- **An alpha** (a `-alpha.N` tag publishing to dev alone) signs with the dev key instead, once `.github/release-minisign-dev.pub` holds it: `upload-r2` runs in the `release-signing-dev` environment, which needs no reviewer, holds only `HELIX_DEV_MINISIGN_KEY` and its password, and admits only `v*-alpha.*` tags. Clients trust that key on the dev channel only. The release job's channel step picks the key (`scripts/release-channel.sh`, `signing=main|dev`). While the `.pub` is the placeholder, alphas sign with the release key and wait for approval like any release.
- **A dry run** uses no environment, reads no signing key and holds no write access to the release bucket: its R2 steps use the scratch token and the `helixscreen-ci-scratch` bucket. It signs with a key generated in the job, so the whole signing path runs on any ref, and nothing a dry run leaves in R2 verifies against the release key. `dry-run-verify` checks that each channel's signature reached R2.

Setup (both environments, the exact `gh secret set` commands, the dev key's two-step rollout), what each client checks, what a leaked dev key can do, the ESP32 and `install.sh` status and the rollout order: [RELEASE_SIGNING.md](RELEASE_SIGNING.md).

### Pipeline Stages

```text
┌─────────────────────────────────────────────────────────────┐
│                     Tag Push (v1.2.0)                       │
└──────────────────────────────┬──────────────────────────────┘
                               │
                               ▼
┌─────────────────────────────────────────────────────────────┐
│                         Build Matrix                        │
└──────────────────────────────┬──────────────────────────────┘
                               │
                               ▼
  plan → build-verify → validate-shell → build-platforms matrix (8):
    pi · pi32 · armv7 (AD5M + CC1) · mips (K1 series + AD5X) · k2 · x86 ·
    x86-desktop · snapmaker-u1
  plus build-android → publish-android, build-ios → publish-ios (skipped while
    the iOS signing secrets are unset, see IOS.md), and build-esp32 (K-Touch
    firmware, via esp32-build.yml; skipped for v1.0.* tags and release/1.0)
  after `release`: upload-r2 → publish-release → homeserver-image,
    verify-release-assets, notify-website (upload-symbols runs beside it)
    `release` leaves a draft; publish-release makes it public only after
    upload-r2 succeeds.
    `release` needs build-android too, not just build-platforms, otherwise it
    could publish before Android finished and ship with no APKs, silently.
    build-android FAILS the whole release if ANDROID_KEYSTORE_BASE64 is unset;
    there is no debug-keystore fallback. See ANDROID_PLAY_STORE.md.

  Each platform job: Docker cross-toolchain → target arch → package .zip
                               │
                               ▼
                     ┌──────────────────┐
                     │     release      │
                     │                  │
                     │ • Download all   │
                     │   artifacts      │
                     │ • Extract version│
                     │ • Generate notes │
                     │ • Create release │
                     └──────────────────┘
```

### Build Artifacts

| Platform | Artifact Name | Contents |
|----------|---------------|----------|
| Raspberry Pi (64-bit) | `helixscreen-pi.zip` | aarch64 binary, assets, configs |
| Raspberry Pi (32-bit) | `helixscreen-pi32.zip` | armhf binary, assets, configs |
| AD5M | `helixscreen-ad5m.zip` | Unified armv7 binary (static), AD5M assets and preset |
| CC1 | `helixscreen-cc1.zip` | The same armv7 binary, CC1 assets and preset |
| K1 series and AD5X | `helixscreen-mips.zip` | Unified MIPS32 binary (static, musl), assets, configs |
| K1 series | `helixscreen-k1.zip` | A copy of the mips zip under the K1 name |
| AD5X | `helixscreen-ad5x.zip` | A copy of the mips zip under the AD5X name |
| K2 | `helixscreen-k2.zip` | ARM binary (static, musl), assets, configs |
| x86 | `helixscreen-x86.zip` | x86 binary, assets, configs |
| x86 desktop | `helixscreen-x86-desktop.zip` | x86_64 Linux desktop build |
| Home server | `ghcr.io/prestonbrown/helixscreen-homeserver` | The x86 desktop package as a container image, pushed by `homeserver-image` as `<version>`, one tag per channel and, for a stable release, `latest` |
| Snapmaker U1 | `helixscreen-snapmaker-u1.zip` | ARM binary, assets, configs |
| ESP32 K-Touch | `helixscreen-esp32-ktouch-<version>.zip` | Firmware image and `README.txt` |
| Android | APK and AAB; Play Store upload via `publish-android` | |
| iOS | IPA, uploaded to TestFlight by `publish-ios` (beta and stable channels); not a GitHub release asset | |

The home-server image is pushed after the GitHub release is public, and only while each channel's manifest still serves the release, because a registry has no downgrade guard. Its package is created private by the first push: once, by hand, set `ghcr.io/prestonbrown/helixscreen-homeserver` to public in its package settings, and check on its page that it is linked to this repository (every image carries the source label that asks for the link). Until then a `docker pull` answers `denied`.

Each platform ships as `helixscreen-{platform}.zip` (unversioned filename) and nothing else. `helixscreen-ad5m.zip` must stay the alphabetically first asset of the release, which the release job checks: an old Moonraker's `zip_deploy` installs `assets[0]` (helixscreen#993, #2147).

---

## Creating a Release

### Step 1: Prepare the Release

1. **Ensure main branch is stable:**
   ```bash
   git checkout main
   git pull origin main
   make land-gate  # Run tests
   ```

2. **Bump `VERSION.txt` and add the CHANGELOG entry, in one `chore(release):` commit.**
   `VERSION.txt` is the source of truth for the built binary (`Makefile#HELIX_VERSION`,
   `mk/cross.mk`) - the version does **not** come from the git tag. Tagging
   without bumping the file ships a binary that reports the previous version.
   - `echo "X.Y.Z" > VERSION.txt`
   - Add the release section to `CHANGELOG.md` above the previous one
   - `git commit -m "chore(release): vX.Y.Z" CHANGELOG.md VERSION.txt`
   - Also check `CLAUDE.md` / `README.md` for any hardcoded version strings

3. **Test on actual hardware:**
   - MainsailOS / Raspberry Pi
   - AD5M with ForgeX (if applicable)
   - Run through verification checklist in `docs/user/TESTING_INSTALLATION.md`

### Step 2: Create the Tag

**With release notes (recommended):**

```bash
# Create annotated tag with release notes
git tag -a v1.2.0 -m "$(cat <<'EOF'
## What's New

### Features
- Added input shaper visualization
- Improved AMS panel responsiveness

### Bug Fixes
- Fixed crash when Moonraker disconnects during print
- Fixed touch calibration on rotated displays

### Other
- Updated documentation
- Performance improvements
EOF
)"

# Push the tag
git push origin v1.2.0
```

**Without release notes:**

```bash
git tag v1.2.0
git push origin v1.2.0
```

The workflow auto-generates basic release notes if no annotation is provided.

### Step 3: Monitor the Build

1. Go to **Actions** tab on GitHub
2. Watch the "Release" workflow
3. Build time varies: most platforms finish in 35-50 minutes, and a cold Pi cross-compile is the long pole (up to a couple of hours)

### Step 4: Verify the Release

1. Go to **Releases** on GitHub
2. Check every platform zip, the APK/AAB files and `install.sh` are attached
3. Verify checksums in release notes
4. Test installation:
   ```bash
   curl -sSL https://releases.helixscreen.org/install.sh | sh
   ```

---

## Release Checklist

### Before Tagging

- [ ] All tests pass (`make land-gate`)
- [ ] No critical bugs in issue tracker
- [ ] Documentation updated for new features
- [ ] Tested on real hardware (Pi and/or AD5M)

`scripts/release-gate.sh fast` also runs `scripts/release-health.sh`, which compares the newest beta of `VERSION.txt`'s release against the current stable release in telemetry (releases endpoint, 14 days): crash-free devices, crash rate, update failure rate, print success rate, and p95 frame time and memory. It prints a table and a `WARN` line per metric that trails stable, and notes a candidate seen on fewer than 10 devices. It is informational and never fails the gate; with no admin key, no network or no beta in telemetry it prints one line saying so. The table is in `build/release-gate/release-health.log`; `RELEASE_HEALTH=0` skips the step. The thresholds are `RELEASE_WARN` in `server/telemetry-worker/scripts/releaseHealth.ts`.

### After Release

- [ ] Release workflow completed successfully
- [ ] Every platform artifact attached
- [ ] Release notes accurate
- [ ] Installation tested via curl|sh
- [ ] Update any external references (Discord, documentation sites)
- [ ] After every release: Review all user docs for accuracy

---

## Hotfix Releases

A fix for an already-released line lands on `main` first and is cherry-picked to that line's branch (`release/1.0`, `release/1.1`), never merged between lines; see [BRANCHING.md](BRANCHING.md). Then, on the release branch:

1. Verify the fix and check for regressions (`make land-gate`).
2. Bump `VERSION.txt` and add the CHANGELOG entry in one `chore(release):` commit (Step 1).
3. Tag and push:
   ```bash
   git tag -a v1.0.3 -m "Fix: [description of fix]"
   git push origin release/1.0 v1.0.3
   ```

---

## Pre-release Versions

For testing new features before stable release:

### Creating a Pre-release

Tag the branch whose `RELEASE_CHANNEL` already routes where you want it to go. The
suffix expresses precedence; the branch chooses the audience:

```bash
git tag -a v1.2.0-beta.2 -m "Beta: new AMS features"
git push origin v1.2.0-beta.2
```

### Pre-release Behavior

The GitHub prerelease flag and the R2 upload channels both come from the
**`RELEASE_CHANNEL` file at the repo root**, on the branch being tagged — not from
the tag string. See `docs/devel/UPDATE_SYSTEM.md` § "How CI Determines Upload
Channels" for the full table and the reason.

- `RELEASE_CHANNEL=stable` -> full GitHub release, shown as "latest"
- `RELEASE_CHANNEL=beta` or `dev` -> marked **prerelease**, not shown as "latest"
- Users must explicitly choose to install a prerelease:
  ```bash
  curl -sSL .../install.sh | sh -s -- --version v1.2.0-beta.2
  ```

**The suffix is not the routing.** A `-beta.N` suffix says where the version sits
in the ordering, not who receives it: the dev channel cannot be spelled in a
version string at all, and a plain `v1.1.0` tag pushed from the trunk would reach
the stable fleet if the tag decided. `RELEASE_CHANNEL` keeps that decision a
property of the branch, which is why `scripts/release-channel.sh` rejects a
suffixed tag on a `stable` branch: a prerelease has no business on the stable
channel regardless of which branch it was cut from.

### Graduating the beta line

A stable release is not a re-tag of the last release candidate. Cut the minor's
release branch from the trunk, edit its `RELEASE_CHANNEL` to `stable`, drop the
suffix from `VERSION.txt`, and tag there:

```bash
git switch -c release/1.2 origin/main
$EDITOR RELEASE_CHANNEL          # beta -> stable
printf '1.2.0\n' > VERSION.txt   # was 1.2.0-rc.N
git commit -m "chore(release): v1.2.0" -- RELEASE_CHANNEL VERSION.txt CHANGELOG.md
git tag -a v1.2.0 -m "1.2.0"
git push origin release/1.2 v1.2.0
```

Dropping the suffix is itself the promotion: `1.2.0` outranks every
`1.2.0-rc.N` and `1.2.0-beta.N`, so the beta fleet is offered it as an ordinary
forward step. Every stable release of the line reaches the beta fleet the same way,
and Beta never trails Stable: a stable release also publishes to the beta manifest
whenever that moves beta forward, and the app on Beta reads the stable manifest too
and offers the newer (`docs/devel/UPDATE_SYSTEM.md` § "Beta reads Stable too"). A
stable `1.1.5` cut after `1.2.0-beta.1` leaves the beta manifest on the beta.

In the same change on `main`, set `RELEASE_CHANNEL` back to `dev` and `VERSION.txt`
to the next minor's first alpha (`1.3.0-alpha.1`): the trunk is a dev-channel line
again until that minor's beta phase.

---

## Manual Release (Emergency)

If GitHub Actions fails, you can build and release manually:

### Build Locally

```bash
# Build for Pi
make PLATFORM_TARGET=pi clean release-pi

# Build for the AD5M and Centauri Carbon (one binary, a package per board)
make PLATFORM_TARGET=armv7 clean release-armv7
```

### Create Release Manually

1. Go to GitHub **Releases** → **Draft a new release**
2. Choose the tag
3. Write release notes
4. Upload the `.zip` files from `releases/`
5. Publish

---

## Changelog Generation

`CHANGELOG.md` is the changelog. It is written by hand in the release commit (Step 1);
nothing generates it. The annotated tag's message becomes the GitHub release body
(Step 2). The Play Store "What's New" is not taken from it: a stable release writes that
text by hand in `android/whatsnew/<version>.txt`, which `scripts/generate-whatsnew.sh`
uses verbatim (`android/whatsnew/README.md`).

Prose style - user-facing voice, separator, issue-link form, and the daily vs milestone
entry shapes - is specified in [CHANGELOG_STYLE.md](CHANGELOG_STYLE.md). Read it before
drafting the release's section.

---

## Troubleshooting

### Build Fails

1. Check Actions logs for the specific error
2. Common issues:
   - Submodule not checked out
   - Docker cache issues (try re-running)
   - Cold release ccaches (the Pi build alone takes about two hours): run `gh workflow run ccache-warm.yml --ref main` about 90 minutes before the tag. It saves caches only when started by hand.
   - A cold toolchain image: the layer cache is the registry package `ghcr.io/prestonbrown/helixscreen-toolchain-cache`, written only by `toolchain-warm.yml` and `ccache-warm.yml` on main. A release reads it and builds a platform without a tag cold (mips: about 36 minutes, once in `build-verify` and again in `build-platforms`). Run both warm workflows on main before cutting a tag that changes a Dockerfile.
   - Toolchain image problems

### Wrong Version Released

1. **Delete the release** on GitHub
2. **Delete the tag:**
   ```bash
   git tag -d v1.2.0
   git push origin :refs/tags/v1.2.0
   ```
3. Fix the issue
4. Re-tag and push

### Missing Artifact

If one platform's build fails:

1. Fix the issue
2. Delete the partial release
3. Delete and re-push the tag to trigger fresh build

---

*Related: [CI/CD Guide](CI_CD_GUIDE.md) | [Testing Installation](../user/TESTING_INSTALLATION.md)*
