# Release Manifest Signing

Every channel's release list, `releases.helixscreen.org/<channel>/manifest.json`, is published
with a minisign signature beside it, `<channel>/manifest.json.minisig` (#1834). The manifest
carries the SHA-256 of every release archive, so once it is signed with a key held offline,
someone who can write to the R2 bucket or edit a GitHub release can no longer swap a binary and
its hash together: the swapped manifest fails its signature on every client that checks.

Signatures are **prehashed** (`minisign -S -H` semantics, algorithm `ED`: Ed25519 over the
BLAKE2b-512 of the file). Every checker refuses a legacy signature over the raw file. The
trusted comment (`file:manifest.json channel:<channel>`) is covered by the signature's global
signature, and the update checker requires it to be exactly that, naming the channel it
fetched, so a manifest signed for one channel (or for several) is refused on another.

## Post-quantum signatures (#2434)

Beside the `.minisig` every manifest carries `<manifest>.pqsig`, and clients from 1.2 on refuse a
manifest unless **all three** signatures verify: the Ed25519 minisig, ML-DSA-87 (FIPS 204, module
lattices) and SLH-DSA-SHAKE-128f (FIPS 205, hash functions only). The three rest on unrelated
hard problems, so a forger must break all three. A spare key accepted *instead of* a broken one
would protect nothing: the forger would keep signing with the broken key. Older clients read
only the `.minisig`, which is unchanged.

```
untrusted comment: helixscreen post-quantum signatures
trusted comment: <exactly the .minisig's trusted comment>
<base64: "M8" | key id (8) | ML-DSA-87 signature (4627 bytes)>
<base64: "S1" | key id (8) | SLH-DSA-SHAKE-128f signature (17088 bytes)>
```

- **What is signed:** SHA-512 of the manifest, then the trusted comment, with the FIPS context
  string `helixscreen-release-v1`. A `.pqsig` whose comment differs from the `.minisig`'s is
  refused, so the two cannot be paired across manifests.
- **Key lines:** base64 of `M8` or `S1`, then the key id (the first 8 bytes of the public key's
  SHA-512, checked when the key is read), then the public key (2592 or 32 bytes). Each key set
  holds one line per algorithm; a set missing either trusts nothing.
- **Unknown tags** are skipped, so a later client can add an algorithm without breaking this
  one. A tag that appears twice is malformed.
- **Signing:** OpenSSL 3.5 or later (`scripts/lib/pq_sign.sh`). **Verifying:** `lib/mldsa-native`
  (verify-only build) and `lib/slhdsa-c` (SHAKE files only), vendored.
- **SLH-DSA-SHAKE-128f, not a larger set:** its 17 KB signature fits the K-Touch recovery app's
  heap (no PSRAM, ~132 KB free with WiFi up) and verifies in ~1.3 ms on a desktop; tests sign in
  ~22 ms. 128-bit security against a quantum computer is the floor NIST sets for it.

Measured on thelio: ML-DSA-87 verify-only is ~10.9 KB of code, 0.12 ms and ~12.5 KB of heap per
verify; SLH-DSA is ~13.8 KB of code. Each key in § "Two keys" has its post-quantum halves, in the
same environment, under the same rules.

## Two keys

| Key | Signs | Trusted by clients on | Environment | Reviewer |
|-----|-------|-----------------------|-------------|----------|
| **Release key** | Every release that publishes to stable or beta, a beta's dev manifest included | stable, beta, dev | `release-signing` (`v*` tags) | Preston approves each run |
| **Dev key** | A release that publishes to dev alone: an alpha tag (`v*-alpha.*`) from a branch declaring `RELEASE_CHANNEL=dev` | dev only | `release-signing-dev` (`v*-alpha.*` tags) | none |

Alphas and, later, nightly builds publish unattended because the key that signs them can do
nothing outside the dev channel: a stable or beta manifest signed by the dev key is refused as
"signed with a key this channel does not trust". A beta, which publishes to beta and dev, still
signs both manifests with the release key, so the dev channel accepts either key.

**Which key a release uses** is decided once, by the release job's channel step
(`scripts/release-channel.sh`, its `signing` output), before any job that holds a key runs:
`dev` when the channels are exactly `dev`, the tag is an alpha, and
`.github/release-minisign-dev.pub` holds a key; `main` otherwise. `upload-r2` takes its
environment from that output and hands the signing step only that environment's secret.
`recover-r2.yml` resolves it the same way in its guard job.

**The `.pub` file is the switch.** While `.github/release-minisign-dev.pub` is the placeholder,
every release signs with the release key and needs approval, as before the dev key existed.
Clients must trust the dev key before anything is signed with it, so the key is committed in
two steps (§ "Setting it up", step 5).

## Key files

| File | Role |
|------|------|
| `.github/release-minisign.pub` | The release public key. The release workflow verifies every release-key signature against it before upload |
| `.github/release-minisign-dev.pub` | The dev public key, or a placeholder while there is none. Release-key signing is unaffected by it; a real key here, with `release-pq-dev.pub`, switches alpha releases to the dev key |
| `.github/release-pq.pub`, `.github/release-pq-dev.pub` | The release and dev keys' post-quantum public key lines, written by `scripts/gen-pq-release-keys.sh`; placeholders until Preston generates the keys (§ "Setting it up", step 6) |
| `scripts/lib/pq_sign.sh`, `scripts/gen-pq-release-keys.sh` | The `.pqsig` signer and key-line helpers (OpenSSL 3.5); the offline key generator |
| `lib/mldsa-native/`, `lib/slhdsa-c/` | The post-quantum verifiers, vendored unmodified (Apache-2.0 / ISC / MIT); our build config is `lib/mldsa-native/helix_mldsa_config.h` |
| `include/system/release_signature.h` | `kReleasePublicKey`, `kDevPublicKey`, `kReleasePqKeys` and `kDevPqKeys`, the keys compiled into the app; tests pin each equal to its `.pub` once that holds a key |
| `src/update/release_signature.cpp` | The app's minisign verifier (Monocypher's BLAKE2b and Ed25519) and `verify_channel_manifest()`, the per-channel key and trusted-comment rule |
| `lib/monocypher/` | Monocypher 4.0.2, vendored unmodified (CC0 / BSD-2) |
| `src/update/helix_verify.cpp`, `src/helix_verify_main.cpp`, `mk/verify.mk` | `helix-verify`, the same verifier behind a stdio command line, built static per platform for `install.sh` (`make [PLATFORM_TARGET=<p>] verify`) |
| `scripts/lib/installer/signature.sh` | `install.sh`'s check: fetches the signature, finds a verifier matching its pin, runs it, applies the verdict |
| `scripts/helix-verify-pins.sh` | The `<platform> <sha256>` pin table, from the built verifiers; `bundle-installer.sh` writes it into `install.sh` (`HELIX_VERIFY_PINS`) |
| `scripts/release-channel.sh` | Resolves a release's channels and its signing key (`signing=main\|dev`) |
| `scripts/sign-release-manifest.sh` | Signs and checks each channel manifest in CI, and a release's own release-manifest.json (`--release-tag`, `--release-channels`); `--key dev` signs only the dev channel's manifest and a release manifest declared for `dev` alone |
| `.github/workflows/release.yml` (`upload-r2`) | Generates, signs, verifies and uploads each manifest, behind `release-signing` or `release-signing-dev`, and signs the release's own release-manifest.json, which `publish-release` attaches to the GitHub release before publishing it. Its `build-verify` job builds `helix-verify` per platform for the bundles, and `upload-r2` publishes each at `verify/<platform>/<sha256>/helix-verify` |
| `.github/workflows/recover-r2.yml` | Republishes a tag's R2 upload, signing its regenerated manifests the same way, in the same environment; dispatched from the tag (`--ref vX.Y.Z`); `release-signing` admits `v*` tags and `main`, `release-signing-dev` only alpha tags. It uploads nothing unless every manifest and both its signature files were made. A dispatch runs the tag's own copy of the workflow, so a tag whose recover-r2 predates signing would republish an unsigned manifest beside the old signature. If that tag's own `release.yml` already signs (v1.1.0-rc.3 and later on 1.1), re-run its Release `upload-r2` job instead. A tag whose `release.yml` predates signing too (v1.0.9 and earlier, 1.1 betas before rc.3) can't be republished signed by any workflow: recover by cutting a new tag. A tag whose workflow does not pass the post-quantum secrets (v1.1.5 and earlier, 1.2.0-beta.2 and earlier) stops before uploading for want of a `.pqsig`: re-run its `upload-r2` job, within the 30 days GitHub allows a re-run. That regenerates and re-signs the manifest (its `published_at` is new) without a `.pqsig`, so run `backfill-pqsig.yml` for that channel straight after. Never dispatch it from a 1.0 tag: its copy has neither the post-quantum signing nor the 1.0 guard, so it would leave a channel's `.pqsig` over another manifest |
| helix-installer `crates/core/src/keys.rs` (`RELEASE_PUBKEY`) | The release key compiled into the easy installer. It reads the dev channel too (an installed prerelease, a pinned channel), so it needs the dev key, trusted on dev only, before alphas sign with it |

The release key is `RWRXImmr5YYfqd5aaV48WN+50k5e83NgKuEtxECC6agLUBkXG7t7AH9S` (key id
`A91F86E5AB692257`). It is permanent once clients compile it in: replacing it means shipping
every client again. The secret half is held offline and reaches CI only as an environment secret.
The dev key is equally permanent once compiled in; its secret half reaches CI only as a
`release-signing-dev` secret.

## Who checks what

| Checker | Refuses | Where |
|---------|---------|-------|
| Release workflow | A signature that does not verify, prehashed, against the chosen key's `.pub`; a missing secret; a placeholder `.pub`; the dev key on any manifest but dev's or a dev-only release manifest | `scripts/sign-release-manifest.sh` |
| Easy installer | A release list with no signature, a wrong-key, legacy or failing one, before any hash in it is used for `helix_install` or the K-Touch zip | `fetch_signed_release_list()` in helix-installer's release step |
| HelixScreen's update checker | The same, before the manifest is parsed, plus the dev key on stable or beta and a trusted comment naming another channel; a release that did not come from a verified manifest is never downloaded. On the GitHub fallback, a release's own manifest signed for another tag or for channels leaving this one out | `src/update/update_checker_fetch.cpp#fetch_verified_manifest`, `src/update/update_checker_release.cpp#verify_github_fallback_release`, `src/update/update_checker_download.cpp#start_download` |
| `install.sh` | A manifest whose signature is present and does not verify, or that the verifier fails on in any way, before any hash in it is used; no other channel is tried. A release bundle (pinned) also refuses a missing signature, a missing manifest, a verifier it cannot find, a "latest" no signed manifest lists, and an unhashed plain-HTTP archive, each unless `HELIX_ALLOW_UNSIGNED=1`. An `--update` whose channel's latest is older than the installed release installs nothing (exit 0); only `--version` goes back. A verifier that fails its preflight run only warns | `scripts/lib/installer/signature.sh` with `helix-verify`, see below |

### The update checker

`UpdateChecker::fetch_verified_manifest()` fetches `manifest.json`, then `manifest.json.minisig`,
and hands both, with the channel it fetched, to `helix::parse_signed_release_manifest()`, which
parses the manifest only after `release_signature::verify_channel_manifest()` accepts the
signature: by the release key on any channel or the dev key on dev, with a trusted comment
that is exactly `file:manifest.json channel:<that channel>`. Only then is `ReleaseInfo::signature_verified`
set. `start_download()` refuses any release for which `helix::release_is_verified()` is false
(unsigned, or no SHA-256 to check the download against), and `do_download()` refuses a download
with no hash rather than skipping the check.

- **A refused signature is an error, not a fallback.** Stable and beta fall back to the GitHub
  API only when R2 is unreachable. A manifest that is served but fails its signature is reported
  ("manifest signature refused: ..."), because the GitHub answer carries no signature and would
  only hide the failure.
- **A GitHub-fallback release installs only through its own signed manifest** (§ "The GitHub
  fallback" below). Without one it announces but is refused: "Couldn't reach the release
  server, so vX can't be verified or installed here".
- **The dev channel and `dev_url`** verify exactly the same way. A test server signing with its
  own key names that key in the root-owned update_urls.json
  (`docs/devel/UPDATE_SYSTEM.md` § "R2 Base URL Override"):

  ```json
  { "dev_url": "http://192.168.1.100:8080/dev/", "release_pubkey": "RW..." }
  ```

  The file is trusted only when root or the app's user owns it and nothing else can write it,
  the same rule that already lets it redirect where updates come from. A key named there
  replaces both compiled-in keys on every channel, and the signature's trusted comment must
  still be exactly `file:manifest.json channel:dev` (`-t "file:manifest.json channel:dev"`).

### The GitHub fallback

A printer that reaches GitHub but not `releases.helixscreen.org` (Cloudflare blocked, as in
some regions) installs from the GitHub release instead (#2237). Every release
carries its own manifest as two release assets, release-manifest.json and
release-manifest.json.minisig: the channel manifest's schema and the same zips and SHA-256s
(one `generate-manifest.sh` run over the same files), with URLs at
`https://github.com/<repo>/releases/download/<tag>/`. It is signed in `upload-r2`'s signing
step with the release's own key (the release key, or the dev key for an alpha), behind the same
approval, with the trusted comment

```
file:release-manifest.json tag:<tag> channels:<declared channels, comma-separated>
```

where the channels are the release job's `channels` output (`stable,beta` for a stable
release, `beta,dev` for a beta). These are the declared channels, not the upload guard's narrowed list:
the guard leaves a following channel off R2 only so its manifest never moves backward, and the
fallback already refuses anything not newer than the install, so the narrowing has nothing to
add there. The declared list is also a fixed property of the release, where the narrowed one
depends on what R2 held when it was published; and a beta client reads stable releases anyway
(§ "Beta reads Stable too" in UPDATE_SYSTEM.md), so a stable release listing beta offers beta
nothing it would not otherwise see. `upload-r2` hands the pair to `publish-release` as the
`github-release-manifest` artifact, which attaches it to the draft before making the release
public. A dev-key release (an alpha publishing to dev alone) declares `dev` only, and the
signing script lets the dev key sign a release manifest only when its channels are exactly
`dev`; the app tries the dev key on the dev channel alone, so a dev-key manifest can never
vouch for a stable or beta release. A dry run signs it with its throwaway key and attaches
nothing.

The app (`helix::verify_github_fallback_release()`), when R2 is unreachable on stable, beta or
dev (Dev only without a `dev_url`: it reads the newest prerelease, `helix::parse_github_dev_release()`):

| Step | Refuses |
|---|---|
| The API names a release; only one newer than the install is looked up | An older or equal release: every release keeps its signed manifest, so vouching for an old one would let whoever answers the API offer any past release as a downgrade |
| The manifest URL is built from a fixed prefix and the tag (`helix::github_release_asset_url()`) | A tag that is not `v` + a version of letters, digits, `.` and `-`; nothing the API answers can move the host |
| release-manifest.json and its .minisig are fetched | A missing manifest or signature (a release from before #2237), a manifest over 4 MiB or a signature over 1 KiB |
| `release_signature::verify_release_manifest()` | Another key (the dev key on stable or beta, as for channel manifests), a changed byte, a comment for another tag (`WrongRelease`), channels leaving this one out (`WrongChannel`) |
| The manifest's own `tag` and `version` must equal the tag | A manifest signed under one tag's comment that describes another release |

A refused or missing manifest leaves the API's release unverified, refused as before. The API
answer is trusted for nothing but the tag to look at: version, URL, size and SHA-256 come from
the signed manifest.

What it does not stop: whoever answers the API can hold a client on an older release that is
still newer than its install instead of the newest (a freeze), as withholding the R2 manifest
can. The app's update GETs read whole bodies before the size check; there is no streaming cap.

**Revert.** App: revert its commit; a GitHub-fallback release is refused again. Workflow:
revert its commit; releases stop carrying the two assets and the app refuses them as it does a
pre-#2237 release. Assets already published are inert; `gh release delete-asset <tag>
release-manifest.json` removes one.

`recover-r2.yml` republishes R2 only and never touches the GitHub release: a release whose
`publish-release` failed before attaching re-runs that job.

### The ESP32 firmware

`release_signature.cpp` and Monocypher are in the firmware's source list
(`firmware/helixscreen-esp32/components/helixapp/app_srcs.txt`) and compile under its
`-fno-exceptions` flags, but the firmware has no on-device updater yet (updates arrive over USB or
the web flasher), so nothing references the verifier and `--gc-sections` drops it from the image.
An OTA path calls `helix::release_signature::verify()` on the manifest it fetched, as the update
checker does.

### `install.sh`

`install.sh` runs as root and is itself unsigned, so a check inside it is worth what the route
the script arrived by is worth. What it buys:

| How the script reached the printer | What the check adds |
|---|---|
| The installed copy, `sh <install>/install.sh --update` | **Everything.** The script came out of an archive the app, the easy installer or an earlier verified install checked, and on an HTTP-only printer its manifest and archive travel plain HTTP: the signature is the only thing that authenticates them |
| A copy fetched over HTTPS on a PC from the GitHub release, then copied over | Real: GitHub and R2 are separate write domains |
| `curl -sSL https://releases.helixscreen.org/install.sh \| sh` | Little: someone who can write R2 rewrites the script and skips the check. It stops an archive or manifest swapped without the script |
| `wget -O - http://dl.helixscreen.org/install.sh \| sh` (K1 and AD5M guides) | Nothing: a network attacker serves their own script. The guides keep it as an alternative to the easy installer and the two-step install (download `install.sh` over HTTPS on a computer), and say so |
| The easy installer (`--local`), the app's updater (`--local --update`) | None needed: they verified the release themselves |

**The chain.** A printer with no minisign gets a small static `helix-verify` built from the
app's own verifier (`release_signature::verify_channel_manifest()`, so the channel-key rule
and the trusted comment are the app's), and `install.sh` carries the SHA-256 of each release
platform's binary:

```
install.sh (trusted by how it arrived)
  -> pinned SHA-256 of helix-verify for this platform     (sha256sum, openssl or python)
  -> helix-verify, with the release and dev keys compiled in  (any transport: the pin decides)
  -> manifest.json + manifest.json.minisig for the channel   (any transport: the signature decides)
  -> sha256 of the archive                                   (_verify_archive_hash)
```

`_fetch_channel_manifest()` (`scripts/lib/installer/release.sh`) checks every manifest it
fetches before anything reads a hash from it, except in `probe_release`'s look-ahead before
the confirm point, which writes nothing: `download_release` fetches the manifest again and
checks it there. `signature.sh` fetches `manifest.json.minisig`
over the transport the manifest came by, and from the plain-HTTP mirror when HTTPS fails (the
signature authenticates itself). Each of these small fetches tries curl, wget and python in
turn, as the manifest fetch does, so a device whose curl cannot reach HTTPS while its wget or
python can still gets the signature. It then looks for a verifier matching the pin: the
install's own `bin/helix-verify` (every release zip carries one), then
`verify/<platform>/<sha256>/helix-verify` from R2 over HTTPS, then the same path from the
plain-HTTP mirror. Whatever it finds is copied into `TMP_DIR` and hashed there, and a copy
that fails the pin is deleted unrun. Boards sharing a release build share its pin (`k1` and
`ad5x` use `mips`, `ad5m` and `cc1` use `armv7`).

"Pinned" below means the bundle carries a verifier pin for the platform being installed: every
release bundle does, a local or dev `make installer` does not. `HELIX_ALLOW_UNSIGNED=1` turns
each pinned refusal marked † into a warning.

| Verdict | Pinned | Not pinned |
|---|---|---|
| **verified** | Uses the manifest's hashes and says "Release signature verified". A hash from the plain-HTTP mirror is then authenticated, not integrity-only | (cannot happen) |
| **refused**: a signature is present and does not verify (bad, wrong key, wrong channel, legacy, malformed); a minisign-shaped signature over 1 KiB; a manifest larger than 4 MiB (the shell refuses the manifest before writing it); a manifest that cannot be written to `TMP_DIR`; or any other failure of a verifier that passed its preflight (a crash included: the attacker chose that input) | Stops with an error before downloading anything, and tries no other channel, mirror or GitHub. A refusal is final, as in the app | (cannot happen) |
| **missing**: `manifest.json.minisig` could not be fetched (anything but HTTP 200, a failed request, a full disk), or what came back is not minisign-shaped (an error page a `wget` stand-in saves for a 404 and exits 0 with, as the K2's python shim does) | Stops † | Warns and goes on |
| **no-verifier**: no helix-verify matching the pin in the install, on R2 or on the mirror (a mismatch is deleted unrun), or no hash tool to check one | Stops † | (cannot happen) |
| **unverifiable**: the verifier matches its pin but fails its preflight, `helix-verify version-compare 1.0.0 1.0.0` on input of our own (a `noexec` `TMP_DIR`, a loader failure; the log names the binary, the exit code and its first line of output) | Warns and goes on; a plain-HTTP hash stays integrity-only | Warns: no pin for this platform |

The order is fixed so that nothing the server sends can turn a refusal into a warning: the
pin, then the verifier, then its preflight, and only then the signature and the manifest are
written to `TMP_DIR`. A signature big enough to fill a tmpfs can only make its own fetch fail
(missing), never the preflight. A verifier body that is an error page fails its pin and is
deleted unrun.

A manifest body is judged only when it carries a release version: an error page `fetch_url`
hands back for a 403 or 5xx is no manifest, so the next transport (the plain-HTTP mirror) or
the next channel is tried.

On top of the verdict, `_check_resolved_release` (`scripts/lib/installer/signature.sh`) judges
the release an install to the channel's latest (no `--version`) resolved:

| Situation | Pinned | Not pinned |
|---|---|---|
| No manifest at all, or a version the verified manifest does not list (a GitHub-API fallback, or an unverified manifest read by `get_latest_version`) | Stops †: no unhashed archive installs as "latest" | Goes on, as before signing |
| `--update`, and the verified manifest's version is older than the installed release, read from `<install>/release_info.json` (compared by `helix-verify version-compare`, the app's own semver precedence) | Installs nothing and exits 0: "already newer than the channel's latest". `--version` goes back on purpose | (no verifier to compare with) |
| `--version` of a release no channel manifest lists, so its archive has no hash | Over plain HTTP: stops † (`HELIX_ALLOW_UNVERIFIED_HTTP` no longer lifts it). Over HTTPS: warns and trusts TLS | Over plain HTTP: stops unless `HELIX_ALLOW_UNVERIFIED_HTTP=1`, as before |

Every refusal above comes before the printer changes: `apply_install` runs
`verify_release_before_changes` right after the confirm point, ahead of the AD5M gcode cleanup,
the library installs and the download, and `download_release` reuses the manifest it judged.

Only a present, wrong signature refuses everywhere. A pinned bundle also refuses what it should
be able to check and cannot: no signature, no manifest, no verifier (Preston, 2026-11-29). A
verifier that cannot run only warns, because a printer whose temp directory will not execute
would otherwise need an override for every update.

`HELIX_RELEASE_PUBKEY=<base64 key line>` with `HELIX_RELEASE_PQ_PUBKEYS=<path to a .pq.pub
file>` makes the verifier trust those keys instead of the compiled-in ones (`helix-verify --key
--pq-keys`), for a test server and the end-to-end tests, as `release_pubkey` and
`release_pq_pubkeys` do for the app. One without the other verifies nothing. The installer warns
whenever either is set.

`TMP_DIR`, where the verifier is copied, hashed and run, is never a directory someone else made
first: an existing scratch dir must be a real directory owned by the installing user that
neither its group nor anyone else can write (`tmp_dir_is_ours`), and in `/tmp` or `/var/tmp`
the installer always takes a fresh `mktemp -d` name (mode 700) rather than the fixed one.

**Out of scope.** `install.sh --version vX.Y.Z` of a release no channel manifest describes
gets no signed hash: the manifests describe only each channel's newest release. Over HTTPS
such an install trusts TLS alone, with a warning; over plain HTTP a release bundle refuses it
without `HELIX_ALLOW_UNSIGNED=1` (the table above). The user guide says so.

**The pins and the binaries.** The release workflow's `build-verify` job builds
`helix-verify` for every release platform in its toolchain image. `validate-shell` and each
`build-platforms` package bundle `install.sh` with the pins of those binaries
(`scripts/helix-verify-pins.sh`, `HELIX_VERIFY_PINS`), so every copy of the script is
byte-identical, and each package ships its platform's binary as `bin/helix-verify`.
`upload-r2` puts each binary at `verify/<platform>/<sha256>/helix-verify` before the archives,
manifests and `install.sh`. The path is content-addressed and nothing prunes `verify/`, so an
installed `install.sh` keeps finding the verifier it was bundled with. Pins are made by CI at
release time; a local `make installer` pins nothing and checks no signature.

Sizes (2026-11-29), every target fully static: mips 193 KB, k2 149 KB, armv7 385 KB,
pi 574 KB, snapmaker-u1 712 KB.

**The installer's own hash.** Each channel manifest names the release's `install.sh`
(`"installer": {url, sha256, size}`, `generate-manifest.sh --installer`), at its per-version
URL `releases/v<version>/install.sh`, so the script's hash is covered by the channel
signature. The easy installer can take the script's hash from the verified release list
instead of GitHub's asset digest (a helix-installer change, once a signed release carries
the field).

## Setting it up (Preston, once)

The private keys never go through an agent or CI logs. Run these yourself, from the machine
that holds `~/.helixscreen-release-key/`.

### 1. The release environment (done)

The `release-signing` environment exists with you as required reviewer and a deployment policy
admitting only `v*` tags (tag pushes are how releases run):

```bash
R=prestonbrown/helixscreen
gh api -X PUT repos/$R/environments/release-signing \
  -F "reviewers[][type]=User" -F "reviewers[][id]=$(gh api user --jq .id)" \
  -F "deployment_branch_policy[protected_branches]=false" \
  -F "deployment_branch_policy[custom_branch_policies]=true"
gh api -X POST repos/$R/environments/release-signing/deployment-branch-policies \
  -f name='v*' -f type=tag
```

`gh api repos/$R/environments/release-signing` shows it. A dry run (`workflow_dispatch`) runs
`upload-r2` with no environment and never waits for approval.

### 2. The secrets

Environment secrets are readable only by a job a reviewer has approved:

```bash
R=prestonbrown/helixscreen
gh secret set HELIX_RELEASE_MINISIGN_KEY --env release-signing -R $R \
  < ~/.helixscreen-release-key/helixscreen-release.key
gh secret set HELIX_RELEASE_MINISIGN_PASSWORD --env release-signing -R $R   # prompts; skip if the key has no password
```

If an earlier setup put either secret at repository level, delete it so only the environment
holds the key: `gh secret delete HELIX_RELEASE_MINISIGN_KEY -R $R` (and the password).

Until the key secret is set, every release fails at "Generate and sign channel manifests" with
nothing uploaded: `sign-release-manifest.sh --mode publish` refuses to run without it.

### 3. Every branch that tags

`.github/release-minisign.pub` must hold the real key on every branch a release is tagged from
(`main`, `release/1.1`, `release/1.0`), or that branch's releases fail closed at the placeholder
check. Each branch also needs `sign-release-manifest.sh` and the `upload-r2` signing step.

### 4. Approving a release

A tag push runs the build, and "Create Release" leaves the GitHub release as a draft.
`upload-r2` and `upload-symbols` then wait with "Waiting for review: release-signing needs approval";
one approval starts both. Approve it in
the run's page (or `gh run view <id> --web`). Nothing is public until you do: after `upload-r2`
succeeds, `publish-release` publishes the draft and posts to Discord, and only then do
`verify-release-assets`, `publish-android` and `notify-website` run. An alpha signed with the
dev key does not wait: it runs in `release-signing-dev` straight through.

### 6. The post-quantum keys

Four new keys: an ML-DSA-87 and an SLH-DSA-SHAKE-128f key for the release key, and the same
pair for the dev key. Generate them offline with OpenSSL 3.5 or later (`openssl version`),
outside the repository:

```bash
scripts/gen-pq-release-keys.sh main ~/.helixscreen-release-key/pq
scripts/gen-pq-release-keys.sh dev  ~/.helixscreen-release-key/pq
```

Each run writes the two private keys (mode 600), writes `.github/release-pq.pub` or
`release-pq-dev.pub`, proves the pair by signing and verifying a probe, and prints the C++
literal for `kReleasePqKeys` / `kDevPqKeys` in `include/system/release_signature.h`. Commit the
two `.pub` files and the header together (the pin test fails on either alone), then set the
secrets and back the four `.pem` files up offline beside the minisign keys:

```bash
R=prestonbrown/helixscreen; K=~/.helixscreen-release-key/pq
gh secret set HELIX_RELEASE_MLDSA_KEY  --env release-signing     -R $R < $K/main-mldsa87.pem
gh secret set HELIX_RELEASE_SLHDSA_KEY --env release-signing     -R $R < $K/main-slhdsa-shake-128f.pem
gh secret set HELIX_DEV_MLDSA_KEY      --env release-signing-dev -R $R < $K/dev-mldsa87.pem
gh secret set HELIX_DEV_SLHDSA_KEY     --env release-signing-dev -R $R < $K/dev-slhdsa-shake-128f.pem
```

Until `release-pq.pub` holds keys and the secrets are set, every release fails at "Generate and
sign channel manifests" with nothing uploaded. `release/1.1` needs the same `.pub` files, signing
script and workflow steps before it tags again (§ "Rollout order").

### 5. The dev key

**a. Generate it**, offline, on the machine that holds the release key, with a password:

```bash
minisign -G -p ~/.helixscreen-release-key/helixscreen-dev.pub \
            -s ~/.helixscreen-release-key/helixscreen-dev.key \
            -c "HelixScreen dev-channel key"
chmod 600 ~/.helixscreen-release-key/helixscreen-dev.key
```

Keep the secret beside the release key and back it up the same way. Never reuse the release key's
password.

**b. The environment.** No reviewers, and a deployment policy admitting only alpha tags:

```bash
R=prestonbrown/helixscreen
gh api -X PUT repos/$R/environments/release-signing-dev \
  -F "deployment_branch_policy[protected_branches]=false" \
  -F "deployment_branch_policy[custom_branch_policies]=true"
gh api -X POST repos/$R/environments/release-signing-dev/deployment-branch-policies \
  -f name='v*-alpha.*' -f type=tag
gh api repos/$R/environments/release-signing-dev/deployment-branch-policies   # shows one: v*-alpha.*
```

**c. The secrets**, on that environment only (never repository level, never `release-signing`):

```bash
gh secret set HELIX_DEV_MINISIGN_KEY --env release-signing-dev -R $R \
  < ~/.helixscreen-release-key/helixscreen-dev.key
gh secret set HELIX_DEV_MINISIGN_PASSWORD --env release-signing-dev -R $R   # prompts
```

**d. Teach the clients the key, signing with the release key still.** Put the key line
(`sed -n 2p ~/.helixscreen-release-key/helixscreen-dev.pub`) into `kDevPublicKey` in
`include/system/release_signature.h`, and into helix-installer's dev-channel key, and leave
`.github/release-minisign-dev.pub` as the placeholder. Ship an alpha from that commit: it is
signed with the release key and approved as usual, and every dev-channel client that installs
it trusts the dev key from then on.

**e. Switch alphas to the dev key.** Once that alpha is out (and the installer release carrying
the key), replace `.github/release-minisign-dev.pub` with the `.pub` file. From the next alpha
on, CI signs dev-only releases with the dev key in `release-signing-dev`. A dev client older
than step d refuses those manifests ("signed with a key this channel does not trust") until
reinstalled; that is why d comes first.

**Revoking the dev key** (leaked, or no longer wanted): restore the placeholder
`.github/release-minisign-dev.pub` and delete the environment's secrets, so alphas sign with the
release key again; then ship a release with `kDevPublicKey` emptied. Clients that have not
updated keep trusting the old key on the dev channel only.

## R2 credentials

The write token for the release bucket (`helixscreen-releases`) lives only in the two signing
environments, as `R2_ACCESS_KEY_ID` and `R2_SECRET_ACCESS_KEY`, scoped to Object Read and Write on
that bucket. A job that writes the bucket runs in the same environment as `upload-r2`:
`upload-r2` and `upload-symbols` on a publish run, `recover` in `recover-r2.yml`, and `cleanup` in
`cleanup-r2.yml` (always `release-signing`, so a reviewer approves each prune).

Dry runs have no environment. Their R2 steps use the repo-level `R2_SCRATCH_ACCESS_KEY_ID` and
`R2_SCRATCH_SECRET_ACCESS_KEY`, scoped to the `helixscreen-ci-scratch` bucket (a one-day lifecycle;
`vars.R2_SCRATCH_BUCKET_NAME` overrides the name). A dry run never names `helixscreen-releases`.
`R2_ACCOUNT_ID` is repo-level, since it is an identifier rather than a credential. No repo-level
`R2_ACCESS_KEY_ID` or `R2_SECRET_ACCESS_KEY` exists.

```bash
gh secret set R2_ACCESS_KEY_ID --env release-signing -R $R
gh secret set R2_SECRET_ACCESS_KEY --env release-signing -R $R
gh secret set R2_ACCESS_KEY_ID --env release-signing-dev -R $R
gh secret set R2_SECRET_ACCESS_KEY --env release-signing-dev -R $R
gh secret set R2_SCRATCH_ACCESS_KEY_ID -R $R
gh secret set R2_SCRATCH_SECRET_ACCESS_KEY -R $R
```

## What a leaked dev key can and cannot do

The dev key is held where no reviewer stands between it and a published manifest, so it is
assumed easier to steal than the release key.

| An attacker holding the dev key | Can | Cannot |
|----|----|----|
| and nothing else | Sign any manifest the dev channel will accept | Publish it: R2 write access is a separate environment secret |
| and R2 write access | Make dev-channel installs (and dev-channel `dev_url` servers) install any archive whose hash the manifest names, i.e. run code on every dev-channel printer that updates | Get a stable or beta client to accept anything: those verify against the release key only, and a dev-key signature there is refused whatever its trusted comment says. Replay a release-signed beta or dev manifest onto stable: the trusted comment names its own channel |
| through the workflow (push an alpha tag) | Run `upload-r2` without review, publishing a dev manifest signed with the dev key | Sign with the release key: its secrets live only in `release-signing`, which still needs approval. Publish a stable or beta manifest that verifies: the dev key signs only the dev channel's manifest, and clients would refuse it elsewhere anyway |

So the blast radius of the dev key is the dev channel, which is already opted into unfinished
builds. Two things narrow who can push an alpha tag at all: a tag ruleset restricting creation of
`v*` tags to maintainers, and keeping the environment's policy at `v*-alpha.*`. The workflow's
key choice is not itself the security boundary (anyone who can push a tag controls the workflow
file at that tag); the boundaries are the environments' secret scoping and reviewer, and the
clients' per-channel key rule.

## Nightly builds (proposed, not built)

A nightly is a dev-only release, so it needs no new key or environment if its tag is an alpha
build: `vX.Y.Z-alpha.N.YYYYMMDD`, where `N` is the last alpha. That matches `v*-alpha.*`, resolves
to `signing=dev`, and under semver precedence (which `helix::version` follows) orders after
`alpha.N`, after the previous night's, and before `alpha.N+1`, so the dev channel only moves
forward. A nightly workflow would push that tag from a scheduled job on main and let
`release.yml` do the rest.

## Rollout order

A client that requires a signature cannot update from a channel that serves none, so:

1. Signed manifests published on **every** channel (`stable`, `beta`, `dev`): check with
   `curl -fsS https://releases.helixscreen.org/<channel>/manifest.json.minisig`. This needs a
   signed release from each branch that publishes to that channel.
2. Then the easy installer's `RELEASE_PUBKEY` lands ([helix-installer SIGNING.md](https://github.com/prestonbrown/helix-installer/blob/main/docs/SIGNING.md),
   "HelixScreen release lists").
3. HelixScreen builds that verify (1.2 on) can ship once their own channel and any channel their
   users may switch to are signed. A user switching a verifying build to a channel that serves no
   signature sees "manifest is not signed" until that channel publishes a signed release.
4. The first release whose `install.sh` pins `helix-verify` refuses any channel that serves no
   signature (§ "install.sh"), on every printer that runs it, unless `HELIX_ALLOW_UNSIGNED=1`.
   Every channel must be signed (step 1) before such a release is tagged, and the plain-HTTP
   mirror (`server/dl-worker`) must serve `manifest.json.minisig` and `verify/` first, or every
   HTTP-only printer refuses its update.

   Release note for that release: on an installer that pins `helix-verify` (every release
   bundle), `HELIX_ALLOW_UNVERIFIED_HTTP=1` no longer overrides anything; use
   `HELIX_ALLOW_UNSIGNED=1` to install without the signature check.

### Post-quantum rollout

A 1.2 client requires a `.pqsig` on every channel it may read, so:

1. The four keys and their secrets (§ "Setting it up", step 6), committed on `main` and
   `release/1.1`.
2. The download worker (`server/dl-worker`) deployed with its `manifest.json.pqsig` route.
3. `release/1.1` gains the signing script and workflow steps (CI only; 1.1 clients keep reading
   the `.minisig`), and a 1.1.x tag publishes a `.pqsig` on stable.
4. `backfill-pqsig.yml` adds a `.pqsig` to every channel manifest already live, so no channel
   waits for its next release (below).
5. A 1.2 beta publishes `.pqsig` on beta and dev with every release from then on.
6. Then 1.2 rc. The easy installer adopts the format before its keys are filled in.

`backfill-pqsig.yml` (from `main`, in `release-signing`, so Preston approves it) downloads each
named channel's live manifest, signs it again with the release keys and compares the new `.minisig`
with the live one. minisign signatures are deterministic, so they match exactly when the live
manifest is the one the release key signed for that channel; only then does the `.pqsig` go up, and
the manifest, its `.minisig` and the release files stay untouched. It checks afterwards that R2
serves the new `.pqsig` and the unchanged manifest and `.minisig`. Release-key manifests only.

The `.minisig` match is an Ed25519 proof alone, so the run also takes each manifest's sha256 and
refuses a channel that serves anything else. Take the hashes from manifests you read yourself: the
version and tag are that channel's release, and the asset hashes match the files on its GitHub
release. The run waits for any release upload or recover-r2 run in progress (they share the
`r2-channel-manifests` concurrency group) and checks again right before each upload that the channel
still serves what it signed. A backfill waiting for its reviewer may already hold that group, so a
release upload queues behind it: approve or cancel a waiting backfill promptly.

```bash
for ch in stable beta dev; do curl -fsS https://releases.helixscreen.org/$ch/manifest.json -o $ch.json; done
jq '{version, tag}' stable.json beta.json dev.json   # and compare the asset hashes with each GitHub release
gh workflow run backfill-pqsig.yml --ref main -f channels="stable beta dev" \
  -f expected="stable=$(sha256sum < stable.json | cut -c1-64) beta=$(sha256sum < beta.json | cut -c1-64) dev=$(sha256sum < dev.json | cut -c1-64)"
# afterwards, for each channel: the manifest and .minisig hashes the run printed are unchanged,
# and the files verify with the release keys
curl -fsSO https://releases.helixscreen.org/stable/manifest.json{,.minisig,.pqsig}
helix-verify manifest stable manifest.json manifest.json.minisig manifest.json.pqsig
```

## Testing

Tests use throwaway keys only (`tests/fixtures/release_signing/README.md`), never the release key.

| Test | Covers |
|------|--------|
| `tests/unit/test_release_artifacts.cpp` (`[release_signature]`) | Good prehashed signature, tampered manifest, wrong key, legacy signature, edited trusted comment, malformed input; the key matrix (release and dev key, by stable, beta and dev, valid and tampered, with keys made in the test); a manifest signed for one channel refused on another; no dev key; compiled-in keys equal their `.pub` files |
| `tests/unit/test_update_checker_signature.cpp` (`[update_checker][signature]`) | Unsigned, badly signed and other-channel manifests refused, a good one parsed as verified, a bare GitHub release never installable, and a full check against a loopback server. `[2237]`: the GitHub fallback made installable by a release's signed manifest; refused when missing, unsigned, for another channel or tag, tampered, by another key, oversized, mislabeled, or not newer than the install; the URL built from a release tag only |
| `tests/unit/test_release_artifacts.cpp` (`[release_signature][2237]`) | `verify_release_manifest()`: the tag and channel binding of the trusted comment, and the channel key rule |
| `tests/shell/test_release_manifest_signing.bats` | The release and recovery workflows' signing step, upload order, secret gating, and the environment and key for each run mode and signing key; the script's dev-key rules; a release's own manifest: its trusted comment, the flags it needs, never the dev key, attached before the release is public |
| `tests/shell/test_release_channel.bats` | Which releases resolve to the dev key, and that both dev `.pub` files must hold keys first |
| `tests/unit/test_release_artifacts.cpp` (post-quantum cases) | Both PQ signatures required, by trusted keys; either order; an unknown tag skipped, a repeated one malformed; a comment that differs from the `.minisig`'s; a signature over other bytes; key sets missing an algorithm; the compiled-in PQ keys equal their `.pub` files |
| `tests/unit/test_helix_verify.cpp` (`[helix_verify]`) | helix-verify's exit status: good signature, one changed byte, another key, malformed, legacy and other-channel signatures, a padded oversized manifest refused, compiled-in keys, usage errors and unreadable files; `version-compare` |
| `tests/shell/test_installer_signature.bats` | install.sh's verdicts, pinned and not, with a stub verifier pinned by hash; an HTTP 404 body read as missing; the latest-release gate; and end-to-end cases (good, one changed byte, compiled-in keys, the downgrade guard) with helix-verify compiled from source against the signing fixtures |
| `tests/shell/test_detect_tmp_dir.bats` (ownership cases) | A pre-made scratch dir others can write, or a symlink, is never staged in |
| `tests/shell/test_release_manifest_signing.bats` (helix-verify cases) | `build-verify` precedes both bundling jobs, which bundle its pins; `upload-r2` puts `verify/` up before the archives, manifests and `install.sh`, and the manifests list `install.sh` |

Signing a test manifest by hand:

```bash
minisign -G -W -p test.pub -s test.key
minisign -S -s test.key -m manifest.json -t "file:manifest.json channel:dev"
minisign -V -H -p test.pub -m manifest.json     # -H refuses a legacy signature
```
