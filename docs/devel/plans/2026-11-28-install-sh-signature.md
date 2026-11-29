# install.sh: verifying the signed release manifest (#1834)

Status: proposal, for Preston to decide. #1834 signs every channel's `manifest.json` (prehashed
minisign: Ed25519 over the BLAKE2b-512 of the file), the easy installer and the app's update
checker verify it, and `install.sh` checks nothing (`docs/devel/RELEASE_SIGNING.md` § "install.sh").
This doc picks how `install.sh` verifies the signature on printers that have no minisign binary.

**Recommendation: (b), a small static `helix-verify` per platform, built from the app's own
verifier source, whose SHA-256 for every platform is pinned inside the bundled `install.sh`.**
Plus one cheap addition with no device-side cost: put `install.sh` itself in the signed manifest,
so the easy installer verifies the script from the signed list instead of GitHub's digest.

## What a check inside install.sh can and cannot buy

`install.sh` runs as root and is itself unsigned, so it is the root of trust for everything it
does. A check inside it is worth exactly as much as the route the script arrived by.

| How the script reached the printer | Who can swap it | What an in-script check adds |
|---|---|---|
| `curl -sSL https://releases.helixscreen.org/install.sh \| sh` (most guides) | Anyone with R2 write; the TLS chain | Little: an R2 writer rewrites the script and skips the check. It stops an archive or manifest swapped without the script, nothing more |
| `wget -O - http://dl.helixscreen.org/install.sh \| sh` (K1 and AD5M guides) | Anyone on the network path | Nothing. A network attacker serves their own script. No in-script design fixes this route |
| The raw-GitHub bootstrap (`scripts/install.sh`), which fetches the R2 bundle over HTTPS | Push to `main`, then R2 write for the bundle | Same as the first row: it runs whatever R2 serves |
| The installed copy, `sh <install>/install.sh --update` (UPGRADING.md) | Only someone who already has root on the printer | **Everything.** The script came out of a verified archive (by the app, the easy installer or a verified install), and its manifest and archive often travel plain HTTP |
| A copy fetched over HTTPS on a PC from the GitHub release, then copied over | Edit a GitHub release | Real: GitHub and R2 are separate write domains, and on an HTTP-only printer the script then fetches over plain HTTP |
| The easy installer, which uploads script and archive and runs `--local` | Today: whoever can edit the GitHub release (it checks the GitHub digest) | None needed on the device (no manifest is fetched); the gap is upstream, closed by signing the script's hash (step 6) |
| The app's updater, `install.sh --local <archive> --update` | | None needed: the app verified the manifest before downloading (`src/system/update_checker.cpp#fetch_verified_manifest`) |

So the design only has to serve a **trusted script** fetching an **untrusted manifest**, and the
case that matters most is an installed copy on a printer whose shell can only speak plain HTTP.
Today those manifests are integrity-only (`scripts/lib/installer/release.sh#_verify_archive_hash`
accepts an HTTP manifest's hash with a warning), so anyone on the path between a K1 and
`dl.helixscreen.org` can hand `--update` any archive with a matching hash.

## The fleet

What the installer's shell can lean on, from `docs/devel/printers/*`, `docs/devel/printer-research/*`
and `scripts/lib/installer/release.sh`. "Not recorded" means no doc says, and step 1 checks it.

| Platform (`assets/config/platforms.json`) | Shell side | HTTPS from the shell | openssl CLI | python3 |
|---|---|---|---|---|
| `k1`, `mips` (Creality K1 family) | BusyBox 1.31.1, `/usr/bin/curl` is libhv's example client | No: wget is HTTP-only, guides use `http://dl.helixscreen.org` | Not recorded | 3.8 stock |
| `ad5m` (FlashForge AD5M, glibc 2.25) | BusyBox | No ("not an http or ftp url") | Not recorded | 3.7, no zlib |
| `ad5x` (AD5X, MIPS) | BusyBox 1.31.1, no bash | No: wget without TLS | **None** (libssl 1.1 libraries only) | Not recorded |
| `k2` (Tina Linux, OpenWrt BusyBox) | BusyBox wget, no curl | Only through python `ssl` | Not recorded | 3.9 |
| `cc1` (Centauri Carbon, Yocto) | BusyBox 1.36.1 | Not recorded | Not recorded | Not recorded |
| `snapmaker-u1` | BusyBox init | Yes (curl in the guide) | Not recorded | Not recorded |
| Creator 5 Pro (FlashForge) | | | OpenSSL 1.0.x libraries: no Ed25519 | |
| `pi`, `pi32`, other Debian hosts (QIDI, CB1) | GNU coreutils, curl | Yes | 1.1.1 or 3.x | 3.7 and newer |

Every supported platform has `sha256sum` (BusyBox or coreutils), with openssl and python
fallbacks already in `_sha256_file`. That is the one primitive every option below can assume.

## The options

### (a) Download the app, then verify with a `verify` subcommand built into it

The app already links the verifier (`src/system/release_signature.cpp`, Monocypher 4.0.2). But
on a fresh device the binary arrives in the archive whose hash the manifest names: an attacker
who swaps the archive swaps a `verify` that always says yes. The cycle breaks only if the script
pins the archive's hash, and a script that installs "latest" (or `--version`) cannot pin a
release that did not exist when it was bundled.

Where it does work is the installed copy, if an earlier install left a verified `helix-screen`
beside the script: same trust as the script itself. That leaves out the first install, any
install whose binary is the broken thing being reinstalled, and the Pi builds whose binary needs
its display libraries just to start (`verify_binary_deps`). It also puts a second CLI on the
app's `main()` (`src/main.cpp` already dispatches `ctl` and `repl`) that has to run with no display.
**Partial coverage, so not the primary path.**

### (b) A tiny static verifier per platform, pinned by hash in the script

Yes, it is bootstrapped the same way: its bytes come from the same R2 bucket or HTTP mirror as
the manifest, and on their own they vouch for nothing. The difference from (a) is that its hash
*can* be pinned. The verifier does not change per release in any way the script cares about, so
`bundle-installer.sh` writes the SHA-256 of every platform's `helix-verify` into the bundle, and
the script refuses to execute one that does not match. The chain:

```
install.sh (trusted by how it arrived; see the table above)
  -> pinned SHA-256 of helix-verify for this platform       (sha256sum, everywhere)
  -> helix-verify, with kTrustedKeys compiled in             (any transport: the pin decides)
  -> manifest.json + manifest.json.minisig for the channel  (any transport: the signature decides)
  -> sha256 of the archive                                  (existing _verify_archive_hash)
```

It reuses the code the app ships, `release_signature::verify_channel_manifest()`, so the
channel-key rule (dev key on dev only) and the exact trusted comment come for free and stay one
implementation. The build has a precedent: `helix-watchdog` (`mk/watchdog.mk`) is a second small
binary built by every cross toolchain with the same static flags. Size is not measured yet:
Monocypher plus a `main()` should be tens of KB on the musl targets and bigger where glibc links
statically (AD5M); step 1 measures it.

Cost: one more make target, a CI step, a pin table in the bundle, ~100 lines of installer shell,
and R2 objects that must never be pruned. **Covers every platform, and every transport.**

### (c) openssl on the device

`openssl dgst -blake2b512` (1.1.0+) and `openssl pkeyutl -verify -pubin -rawin` with an Ed25519
key (1.1.1+) can check a prehashed minisign signature, the global signature over the trusted
comment included, with the public key embedded in the script as PEM. That works on Pi OS and the
Debian-based hosts, which already have HTTPS. The AD5X has no CLI at all, the Creator 5's OpenSSL
1.0 has no Ed25519, and the K1, AD5M, K2 and CC1 are not recorded. The fleet it misses is the
HTTP-only fleet that needs it most, and it would be a second verifier to keep in agreement with
the app's. **Rejected.**

### (d) BLAKE2b-512 and Ed25519 in pure shell or awk

Feasible in principle, not in practice. BusyBox awk has `and`/`or`/`xor`/`lshift` but only
double-precision numbers (53 bits), so BLAKE2b's 64-bit words become pairs of 32-bit halves, and
Ed25519's 255-bit field arithmetic becomes limbs of ~24 bits with carries: two scalar
multiplications of a few thousand field operations of ~100 limb products each, on a MIPS core
through an interpreter. Debian's default awk (mawk) has no bitwise functions at all, so there are
two dialects to support. Run time is not measured; correctness would rest on a hand-written
implementation of both primitives no one else uses. A pure-Python Ed25519 (the RFC 8032
reference is ~100 lines; `hashlib.blake2b` is stdlib) is far more reasonable, but python3 is not
on every target and the AD5M's is crippled. **Rejected**, as is the Python variant, for the same
reason as (c): a partial second implementation.

### (e) TLS plus a hash pinned from a second channel

For example, the manifest from R2 and the archive's hash cross-checked against the GitHub
release's asset digest. It raises the bar from "write R2" to "write R2 and edit a GitHub
release", which is roughly what the reviewer-gated signing environment already costs an attacker,
and it does nothing for the HTTP-only fleet, where both channels travel the same unauthenticated
path. **Rejected** as the mechanism. Its one useful idea, a second write domain, is what the
GitHub-fetched-script row above already gets from (b).

## Recommendation: (b)

It is the only option that turns the plain-HTTP mirror into an authenticated channel on every
platform, it reuses the verifier the app ships rather than a second implementation, and its
bootstrap is no weaker than the script that carries the pins.

## Building it

1. **`helix-verify`** (`mk/verify.mk`, modeled on `mk/watchdog.mk`): `src/helix_verify.cpp` with
   a `helix_verify_main(argc, argv)` that the unit tests call, plus `src/system/release_signature.cpp`
   and `lib/monocypher/`. C stdio, no spdlog, no LVGL. Same `TARGET_LDFLAGS` (static) as the
   watchdog, stripped. Interface:
   `helix-verify manifest <channel> <manifest.json> <manifest.json.minisig>`: exit 0 verified,
   1 refused (prints `describe(verdict)`), 2 usage or unreadable file. `--key <base64>` replaces
   both compiled-in keys, as `release_pubkey` in `update_urls.json` does for the app; the
   installer passes it only from `HELIX_RELEASE_PUBKEY`, for test servers and the e2e test.
   Measure the stripped size on each platform here.
2. **Pins in the bundle.** `bundle-installer.sh` takes `HELIX_VERIFY_PINS=<file>` (lines of
   `<platform> <sha256>`) and writes them into the bundle as a `case` table. No file, empty table:
   a local or dev bundle reports "cannot verify the signature" and follows the policy below. The
   bundle stays deterministic for a given pins file, so the release-zip copies stay byte-identical
   to the published one (the invariant `release.yml`'s `validate-shell` comment relies on).
3. **CI.** A `build-verify` matrix job (same images as `build-platforms`; two source files, so
   minutes) runs after `plan` and uploads the binaries and the pins file. `validate-shell`'s
   `make installer` and every `make release-*` in `build-platforms` take that file, so both jobs
   gain a `needs: build-verify`. Each release zip also carries `bin/helix-verify`.
4. **R2.** `upload-r2` uploads `verify/<platform>/<sha256>/helix-verify` before `install.sh` and
   before any manifest. The path is content-addressed and immutable, so an old installed copy keeps
   finding its pinned verifier; `scripts/r2-prune-plan.sh` never deletes under `verify/`. The HTTP
   mirror serves the same path.
5. **Installer module** `scripts/lib/installer/signature.sh`, called from `_fetch_channel_manifest`:
   fetch `manifest.json.minisig` over the same transport as the manifest; find a verifier whose
   hash matches this platform's pin, first `<install>/bin/helix-verify` of an existing install or
   the package tree, then a download (HTTPS, then the HTTP mirror); copy it into `TMP_DIR`, mark it
   executable, run it. A binary that fails the pin is deleted unrun. Result in
   `_R2_MANIFEST_SIGNATURE` (`verified`, `refused`, `missing`, `unverifiable`), applied by this
   policy:

   | Signature | Manifest over HTTPS | Manifest over HTTP |
   |---|---|---|
   | verified | use its hashes; "release signature verified" | the same, and the HTTP hash is now authenticated, not integrity-only |
   | refused (bad, wrong key, wrong channel, legacy) | **refuse the install**, and do not try another channel's manifest or GitHub | **refuse** |
   | no `.minisig` served | warn and continue on TLS (Q2) | refuse, unless `HELIX_ALLOW_UNVERIFIED_HTTP=1` (Q2) |
   | unverifiable (no pin, no hash tool, verifier will not run, e.g. a `noexec` `TMP_DIR`) | warn and continue on TLS | Q3 |

   A refusal is final, as in the app: `_ensure_manifest`'s loop over the other channels must not
   treat a refused signature as "this channel does not cover the version".
6. **Sign the script's hash.** `scripts/generate-manifest.sh` adds `"installer": {"url", "sha256"}`
   for `install.sh`, so it is covered by the channel signature. helix-installer's `helix_install`
   step then takes the script's hash from the verified release list instead of
   `release::github_asset`'s GitHub digest (a helix-installer change, after a signed release
   carries the field).
7. **Docs.** `RELEASE_SIGNING.md` § "install.sh" and "Who checks what", `UPDATE_SYSTEM.md`'s
   manifest schema, and `docs/user/UPGRADING.md`'s HTTP-fallback sentence. This plan is deleted in
   the change that ships step 5.

## Test plan

Throwaway keys only (`tests/fixtures/release_signing/README.md`).

- **`[helix_verify]` (Catch2)**: `helix_verify_main` returns 0 on a good prehashed signature,
  1 on a tampered manifest, a wrong-channel trusted comment and a dev-key signature on stable,
  2 on usage errors and an unreadable file; `--key` replaces the compiled-in keys. The crypto
  itself is already pinned by `[release_signature]`; these pin only the CLI.
- **`tests/shell/test_installer_signature.bats`**, with a stub verifier script whose hash the test
  writes into the pin table, and one e2e case running the host-built `helix-verify` against a
  manifest signed with a fixture key through `HELIX_RELEASE_PUBKEY`. Cases: verified over HTTP
  uses the hashes and says so; refused aborts and fetches no other channel; a downloaded verifier
  that fails its pin is never executed; the install's own `bin/helix-verify` is used when it
  matches and ignored when it does not; missing `.minisig` and unverifiable, each over HTTPS and
  HTTP, follow the policy table; an empty pin table behaves as unverifiable. Red proof: drop the
  pin comparison, then the refusal, and see each case go red.
- **Bundle and workflow**: the bundler-determinism test (`test_uninstall_hardening.bats`) bundles
  twice with one pins file and gets identical bytes; `test_release_manifest_signing.bats` checks
  that `build-verify` precedes both bundling jobs and that `upload-r2` puts `verify/` up before
  `install.sh` and the manifests; the prune-plan tests keep `verify/`.
- **On hardware** (hw-verify, at Preston's go; one session per printer): K1 (MIPS, HTTP only),
  AD5M (static glibc ARMv7, HTTP only), CC1, a Pi. On each, run the installed copy's `--update`
  against a signed channel, then against a local mirror (`HTTP_BASE_URL`) serving a manifest with
  one changed byte, which must be refused. Record the verifier's size and run time.

## Open questions for Preston

- **Q1. The `wget http://dl.helixscreen.org/install.sh | sh` one-liner** (K1, AD5M guides) cannot
  be made safe by anything inside the script. Keep it, or point those guides at the easy installer
  (verified on the PC) and the two-step HTTPS-on-a-PC route?
- **Q2. A channel that serves no `.minisig`.** Once every channel is signed, is a missing
  signature a refusal on HTTPS too, as it is in the app? Proposed: refuse on HTTP from the release
  that ships step 5, warn on HTTPS until one release later.
- **Q3. Unverifiable over HTTP** (no pin, verifier cannot run). Today's rule accepts an HTTP hash
  with a warning. Refuse with the existing `HELIX_ALLOW_UNVERIFIED_HTTP=1` override, or keep
  warning? Refusing is the point of the work, but a printer with a `noexec` temp dir would need the
  override until we find a writable exec location.
- **Q4. Pins generated by CI, or committed?** CI-generated pins (step 3) need no reproducible
  builds. Committed pins, checked against a reproducible CI build, would let the raw-GitHub
  bootstrap (a separate write domain) carry them too and verify the R2 bundle, at the cost of
  making 11 cross builds bit-reproducible.
- **Q5. `--version` installs** of a release no channel manifest describes get no hash today and no
  signature under this plan. Out of scope, or should per-version signed manifests be published?
