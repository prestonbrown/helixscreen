# Android Play Store — Publishing & Automation

How the CI pipeline ships `helix-screen` to Google Play, and the one-time manual setup required before the automated upload can work.

## Account and track state

**HelixScreen 1.0.4 is live as a closed test.** Google approved it the night it was submitted
(2026-10-08). What remains is testers and time.

| Item | State |
|------|-------|
| Developer account | **Personal** account on `preston.brown@gmail.com` (Account ID `7534544719926215250`). There is no separate 356C LLC organization account; the Workspace account `pbrown@brown-house.net` has no Play Console access |
| Package name | `org.helixscreen.app` registered 2026-08-15 against the upload key (Android developer verification, `Keys: 1`) |
| App record | Created 2026-10-08 (app ID `4976272994970005350`) |
| Declarations | All saved: see "Play Console declarations" below for the answers as filed |
| Store listing | Text, icon, feature graphic and the 8 screenshots uploaded; category Tools; contact `privacy@helixscreen.org`, website `https://helixscreen.org` |
| Closed testing track | "Closed testing - Alpha", **Active**: release `1.0.4` (versionCode `100000499`, target SDK 36, min API 28), 178 countries, testers = Google Group `helixscreen-testers@googlegroups.com` (the switch from the old one-person email list was sent for review 2026-10-08), feedback URL = GitHub issues |
| Tester group | `https://groups.google.com/g/helixscreen-testers` on `preston.brown@gmail.com`: searchable by anyone, anyone can join, owners post, managers see the member list |
| Managed publishing | **Off**: an approved change publishes without another click |
| Opt-in link | `https://play.google.com/apps/testing/org.helixscreen.app`. Admits only members of the tester group |
| Testing on your own phone | The opt-in link answered "App not available" for the developer account `preston.brown@gmail.com`; a phone signed into another account that joined the tester group installs normally |

**The production gate.** A personal developer account cannot apply for production until a closed
test has had **at least 12 testers opted in for 14 days**; the app dashboard's "Apply for access to
production" card tracks it. Organization accounts are exempt, but registering one needs a D-U-N-S
number for the company and a fresh verification, and the app would have to be transferred, so the
personal account is the one we publish from.

**Still open on the Play side:** the 12-testers-for-14-days production gate above, and Play App Signing: confirm Google's app signing key exists (Test and release → App integrity → App signing) and register its SHA-256 as a second key on `org.helixscreen.app` in Android developer verification if Google did not add it. The service account and the `PLAY_SERVICE_ACCOUNT_JSON` secret that `publish-android` needs are under "One-time manual prerequisites" below.

**Sideloaded installs cannot update from Play.** Play-served builds carry Google's app signing key and
GitHub-release APKs carry our upload key, so a tester who sideloaded must uninstall first, which
loses the printer list and settings. Say so in every tester announcement.

**Repo copy of the listing.** `android/fastlane/metadata/android/en-US/` holds the text exactly as
filed in Play Console. Edit it there first and paste into Play Console by hand; the workflow does not
sync listing text.

### Target API level

`android/app/build.gradle` sets `compileSdkVersion 37` / `targetSdkVersion 36` (AGP 9.5.3,
Gradle 9.6.0); target 36 is what Play has required for new submissions and updates since
2026-08-31. Target 37 waits on the local network declaration below. AGP 9 strips native
libraries in debug APKs too; the unstripped `libmain.so` stays under
`app/build/intermediates/cxx/`.
`minSdkVersion` is 24 (Android 7.0), the oldest bionic that has every libc call the native code makes. `aligned_alloc` arrived only at 28, so LVGL's SDL draw buffers use `posix_memalign` on Android (`patches/lvgl_sdl_sw.patch`). API 36 behavior changes that touch this app:

- **Predictive back.** Targeting 36 stops `KEYCODE_BACK` reaching SDL by default, so the
  activity sets `android:enableOnBackInvokedCallback="false"` to keep the back key popping
  the nav stack.
- **Large screens (sw >= 600dp) ignore `screenOrientation`.** The app allows portrait
  anyway (`fullUser`), so the temporary `PROPERTY_COMPAT_ALLOW_RESTRICTED_RESIZABILITY`
  opt-out is not used.
- **Edge-to-edge** is already enforced from 35 and handled by `HelixActivity`'s inset listener.

Native libraries must be 16 KB page aligned. Everything bundled is built from source with NDK
r29, which links with 16 KB max-page-size by default; check a built APK with
`zipalign -c -P 16 -v 4 <apk>` and `llvm-readelf -l <lib>.so` (every `LOAD` `Align` 0x4000).

### Local network access (API 37, prestonbrown/helixscreen#1968)

An app targeting API 37 on an Android 17+ device reaches nothing on the LAN without the
`ACCESS_LOCAL_NETWORK` runtime permission (the Nearby devices group): TCP connects time out,
UDP fails with `EPERM`, mDNS included. Below target 37, `INTERNET` grants it implicitly and the
platform guidance is to neither declare nor request it.

- **The app asks at launch, once per activity instance,** where the platform enforces it
  (`LocalNetworkPermission.java`). It reports the answer to native code on create, every resume
  and after the prompt; the connection screens then name the permission instead of the address
  (`connect_failure_hint`, `local_network_access_denied`).
- **The manifest declares it together with `targetSdkVersion 37`,** not before.
- **The NsdManager picker (`DiscoveryRequest.FLAG_SHOW_PICKER`) is not enough:** it grants
  access only to a service the user picks from an mDNS browse. Moonraker advertises only with
  `[zeroconf]`, so most printers never appear there, and a typed address gets no access at all.
- **Discovery keeps mDNS, the /24 sweep and manual entry** on Android. The sweep runs only while
  a printer-setup screen shows, asks the device's own /24 for Moonraker's `/server/info`, and
  nothing it finds leaves the device.

**Play Console declaration** (App content → Sensitive permissions → Local network), required for
apps targeting 37+ that request the permission:

> HelixScreen is a touchscreen controller for Klipper 3D printers. Its core function is to
> connect to the printer's Moonraker server on the user's local network and keep a persistent
> WebSocket open to it, plus HTTP requests for files, thumbnails and the camera stream. Without
> local network access the app cannot do anything.
>
> Device pickers are not sufficient. The NsdManager picker grants access only to a service the
> user selects from an mDNS browse, but Moonraker advertises over mDNS only when its optional
> zeroconf component is enabled, which most printers do not do. Users therefore add printers by
> typing the printer's IP address, or by picking it from a scan of their own subnet for
> Moonraker's port that runs only while the printer-setup screen is open. Neither is possible
> through a picker. Local network data is used only to reach the user's printer; addresses and
> hostnames found on the network stay on the device and are never collected or shared.

**Data safety:** no change. Local network data stays on the device; telemetry carries no IP
addresses or hostnames (privacy policy §5).

### Review risk: the app needs hardware a reviewer does not have

HelixScreen is a companion app for a Klipper printer on the same LAN. A Play reviewer opening it
cold sees the first-run wizard and no printer, and there is no login for the "App access" section
to explain that with. `--test` (mock printer) is a CLI flag with no path to it from the Android
launcher. The explanation is filed under **App content → Sign in details** (the section Play used to call
"App access"): it states
that the app requires a Klipper/Moonraker printer reachable on the local network, that no account
or credential exists, and that the setup wizard appearing with no printers found is correct
behavior rather than a broken build.

### Play Console declarations

Derived from `docs/user/PRIVACY_POLICY.md`. Section references below point back at it.

**Privacy policy URL:** `https://helixscreen.org/legal/privacy/`

**Data safety — top-level answers:**

| Question | Answer | Basis |
|----------|--------|-------|
| Does your app collect or share any of the required user data types? | **Yes** | Telemetry, opt-in (§4) |
| Is all user data encrypted in transit? | **Yes** | HTTPS/TLS to `telemetry.helixscreen.org` (§7.2) |
| Do you provide a way for users to request data deletion? | **No** | Server-side events are anonymized and kept 365 days (§8); §9.3 says erasure requests cannot apply to them. Users can disable telemetry and clear the on-device queue (§9.1, §9.2), but neither deletes server data, so "Yes" or "deleted within 90 days" would be false. The listing shows "Developer hasn't provided a way to request data deletion" with a pointer to the privacy policy |
| Account creation / outside logins | **None / No** | The app has no accounts |
| Is any data sold or shared with third parties? | **No** | §12 |

**Data safety — data types.** Every row is *collected, not shared*, not processed ephemerally, and
**optional** ("users can choose whether this data is collected") because telemetry is off by
default (§3). Every purpose is Analytics only: telemetry drives no app feature.

| Category → Type | Purposes | What it is |
|-----------------|----------|------------|
| App info and performance → Crash logs | Analytics | Signal, uptime, backtrace addresses (§4.3) |
| App info and performance → Diagnostics | Analytics | Memory snapshots, frame timing, connection stability (§4.4) |
| App activity → App interactions | Analytics | Panel and overlay visit counts and time, feature adoption (§4.4) |
| App activity → Other actions | Analytics | Settings changes, print outcomes (§4.2, §4.4) |
| Device or other IDs → Device or other IDs | Analytics | The `device_id`. See the note below |

The `device_id` row is a judgment call worth recording rather than re-deriving. It is an
app-generated random UUID, double-hashed with a local salt that is never transmitted (§6), so it
identifies nothing off-device — but it *is* a persistent per-install identifier, and Play's
definition of this category explicitly names the analogous Firebase installation ID. Declare it.
Over-declaring costs nothing; under-declaring is a policy strike.

Note that §5 rules out the categories that usually cause trouble: no IP addresses, MAC addresses,
hostnames, SSIDs, serial numbers, location, contacts, files, or credentials.

**Remaining questionnaires:**

| Section | Answer |
|---------|--------|
| Target audience | 18 and over. Do **not** claim child appeal — it pulls the app into Families policy for no benefit. §11 states we do not knowingly collect from under-16s |
| Content rating (IARC) | Category "All Other App Types"; every content question No. Rated Everyone (ESRB), PEGI 3, USK all ages, Google Play 3+. IARC contact `privacy@helixscreen.org` |
| Ads | No ads |
| Government app | No |
| Financial features | None |
| Health | No |
| COVID-19 contact tracing / status | No |
| News app | No |
| Advertising ID | No. The app links no ads or Google Play services library |
| Sign in details (was "App access") | "Yes, restricted", with one instructions-only entry: no accounts or passwords exist, a Klipper/Moonraker printer on the local network is required, and the wizard reporting no printer is expected behavior |
| Store listing AI declaration | Don't label: the screenshots are app captures, the icon and feature graphic are not AI-made |

**No sensitive-permission declaration is required.** `android/app/src/main/AndroidManifest.xml`
declares only `INTERNET`, `ACCESS_NETWORK_STATE`, `WAKE_LOCK` and
`RECEIVE_BOOT_COMPLETED`. None is in Play's
restricted set, so none of the extra permission-declaration forms (all-files access, package
visibility, location, SMS/call log, camera/mic, accessibility, exact alarms) applies. Re-check
this if a permission is ever added — those forms are a review delay, not a checkbox.

The activity is `android:screenOrientation="fullUser"`, so the app follows the device's rotation
unless the user locks it. The store screenshots are landscape.

**Android TV and kiosk mode are in the manifest.** `android.hardware.touchscreen` and
`android.software.leanback` are not required, the activity has a `LEANBACK_LAUNCHER` filter and
the application an `android:banner`, so the same AAB installs on TV. Kiosk mode is a `HOME`
activity alias that ships disabled, switched by an adb-only activity, plus a `BOOT_COMPLETED`
receiver that does nothing until the alias is enabled.

## Overview

On every release tag (`v*`), `.github/workflows/release.yml` runs:

1. **`build-android-native`** compiles each ABI's native code in its own job, in parallel, through `.github/actions/android-native-release` (the same action `ccache-warm.yml` warms each ABI's ccache with). **`build-android`** then packages those libraries with `-PhelixPrebuiltJniLibs`, with no native recompile: it builds APKs (`assembleRelease`) and an AAB (`bundleRelease`), signed with the upload keystore held in GitHub secrets. Verifies the signature on the built bytes before anything is uploaded (see "What happens when the keystore is missing"). Generates the Play Store "What's new" text (`android/whatsnew/<version>.txt`, see below) and uploads three artifacts: `release-android` (APKs), `release-android-aab` (AAB), `release-android-whatsnew`.
2. **`publish-android`** — uploads the AAB to the Play Store's **production** track with status **completed** (a full rollout) and sends it for review, using the `r0adkll/upload-google-play@v1` action. Inert when `PLAY_SERVICE_ACCOUNT_JSON` is unset.
3. **`release`** — attaches all artifacts to the GitHub release. It `needs` **both** `build-platforms` and `build-android`, and asserts the three APKs and the AAB are present by name before creating the release. Without the `build-android` dependency the release could be created while Android was still building and, because the artifact globs run with `fail_on_unmatched_files: false`, it would publish with no Android downloads and still report success.

A stable tag reaches every Play user once Google's review passes, with no step in Play Console. Google's review is the only gate left, and Play cannot roll a release back: a bad stable is fixed by shipping a newer one. If Managed publishing is turned on in Play Console (Publishing overview), an approved release waits there until you publish it.

## Source of truth

| Path | Holds |
|------|-------|
| `android/fastlane/metadata/android/en-US/title.txt` | App title (≤30 chars) |
| `android/fastlane/metadata/android/en-US/short_description.txt` | Short description (≤80 chars) |
| `android/fastlane/metadata/android/en-US/full_description.txt` | Full description (≤4000 chars) |
| `android/fastlane/metadata/android/en-US/images/icon.png` | Store icon (512×512, symlinked to `docs/store/android/icon-512.png`) |
| `android/fastlane/metadata/android/en-US/images/featureGraphic.png` | Feature graphic (1024×500, symlinked to `docs/store/android/`) |
| `android/fastlane/metadata/android/en-US/images/phoneScreenshots/*.png` | Phone screenshots (symlinked to `docs/store/android/`) |
| `android/fastlane/metadata/android/en-US/changelogs/<versionCode>.txt` | "What's new" per release. **Generated, not maintained** — `scripts/generate-whatsnew.sh` writes it at release time and `release.yml` reads it straight back. Nothing is committed here. |
| `android/whatsnew/<version>.txt` | The source of that text for a stable release: plain text, at most 500 characters, hand-written and committed in the release commit (`android/whatsnew/README.md`). Used verbatim; over-length or missing fails the release. A prerelease needs none: it never reaches Play, and the script distills its `CHANGELOG.md` section instead. |

The listing text (title / descriptions / screenshots) is **not** synced by the workflow — `r0adkll/upload-google-play` only handles the AAB + whatsnew. Updates to those files are version-controlled here so the Play Console listing can be kept in sync by hand, with this tree as the canonical record. If we ever need full metadata sync, switch to `fastlane supply` (see "Future work").

## One-time manual prerequisites

Before the first run of `publish-android` can succeed, the following must be done by hand. Tick each item as it completes.

- [x] **Google Play Developer account** — a personal account on `preston.brown@gmail.com`, registered 2026-04-23.
- [x] **Android developer verification / package-name registration** — `org.helixscreen.app` verified 2026-08-15 against the upload key's fingerprint. See "Android developer verification" below for the challenge process that got it there.
- [x] **Create the app in Play Console** — done 2026-10-08: name "HelixScreen", default language English (US), free, app type = App.
- [x] **Complete Play Console declarations** — done 2026-10-08: target audience, data safety, content rating (expected: Everyone), ads (none), government/COVID/financial questionnaires. Answers are pre-derived in "Play Console declarations" above.
- [x] **Reviewer instructions** — App content → Sign in details, done 2026-10-08. The app is useless without a Klipper printer on the LAN and a cold reviewer sees only the setup wizard; say so explicitly.
- [x] **Upload listing assets manually** — done 2026-10-08: title, short/full description, store icon, feature graphic, and 8 screenshots from `android/fastlane/metadata/android/en-US/`. Use the text in the `.txt` files verbatim so Play Console matches the repo.
- [x] **Privacy policy URL** — `https://helixscreen.org/legal/privacy/` is live. Paste that URL into Play Console → App content → Privacy policy. The Play Console "Data Safety" questionnaire is separate from the privacy policy URL — fill it out based on what Section 4 of the policy describes (opt-in telemetry; no PII; encrypted in transit; users can request deletion of local queue).
- [x] **First manual AAB upload** — `helixscreen-android-v1.0.4.aab` uploaded by hand to the closed testing track 2026-10-08. Play flagged versionCode `100000499` as far above the registration stub's and the warning was acknowledged ("Proceed anyway"), which commits the app to never lowering version codes; the packing leaves room up to major version 20. Earlier AABs cannot be used: anything before 1.0.4 targets SDK 35, and v0.99.43 and earlier are debug-signed. Whether Play App Signing enrolled is still to be confirmed ("Where to pick up", step 4).

  **Decision: accept the Google-generated app signing key.** Google holds the app signing key, our upload keystore stays an upload key only, and a lost or compromised upload key can be reset by Google instead of orphaning the app. The consequence is worth stating plainly because nothing else in this doc did:

  - **`org.helixscreen.app` then has two signatures.** Play-served installs carry Google's app signing key; the APKs we attach to GitHub releases carry our upload key. Android identifies an app by package name *plus* signing certificate, so the two channels are mutually exclusive on a device: a user who installed from GitHub cannot take a Play update, and vice versa, without uninstalling first — which wipes local config (printer list, wizard state, themes).
  - **Both keys must be registered against the package name** for Android developer verification. Multiple signing keys per package are supported, so this is a registration detail, not a conflict — but registering only one of them leaves the other channel's installs unverifiable.
  - **Escape hatch, if the split becomes a real support burden:** the Play Developer API's `generatedapks.download` returns the Play-signed universal APK for a given versionCode. Publishing *that* to GitHub releases instead of our own `assembleRelease` output would converge both channels on Google's key and make installs interchangeable. Not worth the extra API plumbing until someone actually hits the problem.
- [ ] **Generate a service account for the API** — in Google Cloud Console (linked to the Play Developer account):
  1. Create a new service account named e.g. `helixscreen-ci`.
  2. Enable the "Google Play Android Developer API" for the project. Done 2026-11-04. Brave's Cloud Console page failed to load, so use Safari if that recurs.
  3. Create a JSON key for the service account and download it.
- [ ] **Grant the service account access to the app** — Play Console → Users and permissions → Invite new users → add the service account email → grant **"Release manager"** role scoped to the HelixScreen app (production + testing tracks). Do **not** grant account-level admin.
- [x] **Generate the upload keystore** — done 2026-04-23. Backed up at `~/.android-keystore/helixscreen-upload.jks`. Passwords stored in password manager.
- [x] **Add the four keystore GitHub secrets** — `ANDROID_KEYSTORE_BASE64`, `ANDROID_KEYSTORE_PASSWORD`, `ANDROID_KEY_ALIAS`, `ANDROID_KEY_PASSWORD` all set 2026-04-23 (verified via `gh secret list`).
- [ ] **Add the `PLAY_SERVICE_ACCOUNT_JSON` secret** — paste the full JSON contents (plain text, not base64) once the service account is created. Blocked on the Play Console app existing.

After all prerequisites are ticked off, the next stable tag will trigger an automated upload to the production track. Until then, **regular releases continue normally** — the `build-android` job produces properly-signed AABs (thanks to the keystore secrets being in place), and the `publish-android` job detects the missing service-account secret and skips every step via its guarded `if:` conditions. No build fails; the AAB is just not pushed to Google until we're ready.

### What happens when the keystore is missing

`publish-android` runs after `release`, so the GitHub artifacts are already published by the time it could object, and it is inert without `PLAY_SERVICE_ACCOUNT_JSON`. The signing checks therefore live in `build-android`.

A release build refuses to produce an artifact it cannot sign properly, at three points:

1. **`release.yml` → "Materialize upload keystore"** exits 1 when `ANDROID_KEYSTORE_BASE64` is unset. A release tag has no business producing unsigned artifacts, and failing here names the missing secret.
2. **Gradle** fails any release-signing task (`assembleRelease`, `bundleRelease`, `packageRelease`, …) when no keystore is configured, listing the four env vars it needs. The check hangs off `gradle.taskGraph.whenReady` rather than firing at configuration time — configuration is shared with the debug variant, and `.github/workflows/build.yml` runs `assembleDebug` on every PR, which must keep working. `assembleDebug` and `lintRelease` are deliberately unaffected.
3. **`release.yml` → "Verify release artifacts are signed with the upload key"** runs after `bundleRelease` and before anything is renamed or uploaded. It reads the signature actually on the bytes — `apksigner verify --print-certs` for the APKs, `keytool -printcert -jarfile` for the AAB, since apksigner cannot read a bundle — and fails on the debug keystore's `CN=Android Debug`.

   **The two tools are not interchangeable, in either direction.** `minSdk` is 24, where APK Signature Scheme v2 begins, so apksigner signs the APKs with v2/v3 only and skips the v1 JAR signature entirely; `keytool -printcert -jarfile` on one of our APKs answers `Not a signed jar file`. The AAB goes the other way — AGP jar-signs bundles, so keytool reads it fine and apksigner cannot. Worse, keytool prints that refusal and **exits 0**, so a check that merely looks for the absence of `CN=Android Debug` would pass on an artifact it never actually read. The step therefore requires *positive* evidence: a SHA-256 fingerprint with hex after it must be present, or the artifact fails. Absence of the debug DN is not proof of a good signature. It also prints each artifact's SHA-256 signer fingerprint, which is what Play Console and Android developer verification want for package-name registration; read it off any release run rather than recomputing it from the keystore.

**Local escape hatch:** `./gradlew assembleRelease -PallowDebugSigning` builds a debug-signed release variant for a local smoke test. It exists so a developer without the keystore can still build; anything produced with it must never leave the machine.

## Android developer verification

Google is phasing in a requirement that the developer behind a package name be a verified identity. Where we stand:

- **Status: cleared 2026-08-15.** The upload key is registered against `org.helixscreen.app`. Google's app signing key still is not — it does not exist until Play App Signing enrollment completes on the first manual upload. The rest of this section is the record of how the challenge worked, kept because the same flow applies when registering that second key turns out not to be automatic.
- **Registration requires an ownership challenge, even though the app has never been on Play.** The docs describe a lighter path for "new" package names, but `org.helixscreen.app` has real installs from sideloaded GitHub-release APKs, so Play Console treats it as existing: adding the fingerprint leaves the package in **Draft** with `Keys: 0` until an APK signed by that key is uploaded. Draft is not registered.

  The challenge does **not** want our real app — Google's instruction is to use an empty project matching the package name, so the upload is a ~2 KB stub, not the 117 MB release APK:

  1. Play Console → Android developer verification → the package → **Verify** on the fingerprint row, and copy the snippet it shows (a bare ~26-character token, no `key=` prefix).
  2. Build a throwaway Gradle project with `applicationId "org.helixscreen.app"`, no code, and the snippet in `app/src/main/assets/adi-registration.properties`.
  3. Build `assembleRelease` unsigned, then sign by hand so the keystore password never enters a file or env var:
     `apksigner sign --ks ~/.android-keystore/helixscreen-upload.jks --ks-key-alias helixscreen-upload --out signed.apk app-release-unsigned.apk`
  4. Confirm before uploading: `apksigner verify --print-certs signed.apk` must report the registered fingerprint. Add `--min-sdk-version 21` if you want to see the v1/v2 rows — at the APK's own `minSdk 24` apksigner reports them `false` because it does not evaluate them in that range, which looks like a signing failure and is not one.
  5. Upload it in the Verify flow.

  Keep the stub out of the repo. It is account-specific, single-use, and never distributed — Google only reads its signature.
- **Register both signing keys.** With Play App Signing accepted (see above), Play-served installs carry Google's app signing key and GitHub-release APKs carry our upload key. Multiple keys per package name are supported — register both, or one channel's installs are unverifiable. The two fingerprints come from different places, and only one of them is ours to print:

  | Key | SHA-256 fingerprint from |
  |-----|--------------------------|
  | Our upload key (GitHub-release APKs) | The "Verify release artifacts are signed with the upload key" step on any release run |
  | Google's app signing key (Play-served installs) | Play Console → Test and release → App integrity → App signing. Does not exist until Play App Signing enrollment completes, so it cannot be registered before the first manual upload |
- **Enforcement starts 2026-09-30**, and only for **Brazil, Indonesia, Singapore, and Thailand**, and only on *participating* app stores. Our sideload channel (direct APK download from a GitHub release) is not affected by that wave. Global enforcement is **2027**.
- **Register early anyway.** It costs nothing now, and it parks the package name — `org.helixscreen.app` is not reserved by anything today.

## Uploading a stable release by hand

When `publish-android` is skipped (no `PLAY_SERVICE_ACCOUNT_JSON`) or fails, a stable tag reaches Play only through these steps.

1. Download `helixscreen-android-vX.Y.Z.aab` from the GitHub release (`gh release download vX.Y.Z -p 'helixscreen-android-vX.Y.Z.aab'`). Play takes the bundle, never the APKs.
2. Play Console (`/u/1/`, the `preston.brown@gmail.com` account) → HelixScreen → Test and release → Testing → **Closed testing** → **Closed testing - Alpha** → **Create new release**.
3. Upload the AAB under **App bundles**. The row must show the versionCode `scripts/android-version-code.sh X.Y.Z` prints (1.0.5 is `100000599`).
4. Release name `X.Y.Z`. Release notes: `android/whatsnew/<X.Y.Z>.txt` from the release commit (the `release-android-whatsnew` artifact of the tag's Release run holds the same text as `whatsnew-en-US`); paste it between `<en-US>` and `</en-US>`.
5. **Next**. Errors block the release; the "no deobfuscation file" warning is expected because the build does not minify. **Save** → **Go to Publishing overview** → **Send changes for review**.
6. With managed publishing off, testers get the update as soon as Google approves it. Check by opening the Play listing on a tester phone: it offers **Update**.

## How a Play install finds and takes updates

The update checker reads the same release manifest on every platform, but a Play install
(installer `com.android.vending`) can only update through Play, which may lag a GitHub
release for days: not uploaded yet, in review, or in a staged rollout. So on a Play install
`UpdateChecker` asks Play itself through the In-App Updates library
(`com.google.android.play:app-update`) and announces only the version Play reports for this
device, decoded from its versionCode by the inverse of `scripts/android-version-code.sh`.
Play saying no, or not answering, announces nothing. The decision is
`src/update/android_update_source.cpp#decide_update`; sideloaded and other-store installs
keep the manifest comparison and the GitHub release page.

"Install Update" on a Play install starts Play's immediate update flow (Play's own
full-screen download, install and restart) and opens the Play listing when the flow cannot
start. Neither path can be exercised without a Play-installed build: use Internal app
sharing or the internal track with two versionCodes.

## Promoting a release

Nothing to promote: `publish-android` uploads every stable tag straight to **Production** as a full rollout. To stage a release first, upload by hand to **Internal testing** or **Closed testing - Alpha** (the tester group's track) before tagging, or change the `track` and `status` below.

## Changing automation behavior

To change the target track or status, edit the `publish-android` job in `.github/workflows/release.yml`:

| Setting | Value now | Alternatives |
|---------|-----------|--------------|
| `track` | `production` | `internal`, `alpha`, `beta` |
| `status` | `completed` | `draft`, `inProgress` (staged rollout, with `userFraction`), `halted` |
| `changesNotSentForReview` | `false` | `true` — leaves the release unsent, so it waits in Play Console for you to send it for review |

## Local dry runs

Regenerate the whatsnew file locally to inspect what CI will upload:

```bash
scripts/generate-whatsnew.sh /tmp/whatsnew-preview.txt
cat /tmp/whatsnew-preview.txt
```

For a stable version the script copies `android/whatsnew/<version>.txt` verbatim and fails if it is missing or over 500 characters (UTF-16 code units, as Play counts them). For a prerelease with no such file it reads the version's `CHANGELOG.md` section, drops HTML comments and markdown, and truncates on a sentence boundary.

To test the full upload path without touching production, point the action at a sandbox app: create a second Play Console app (e.g. `org.helixscreen.app.dev`), invite the same service account, and override `packageName` in a temporary workflow branch. Not currently set up — only add this if we need to debug the uploader itself.

## Gotchas

- **First upload must be manual.** The Publishing API refuses the very first upload for any new app. This is a Google constraint, not a workflow limitation.
- **versionCode must strictly increase**, and there is exactly one definition of it: **`scripts/android-version-code.sh`**. It packs `VERSION.txt` as `(major*1000000 + minor*1000 + patch)*100 + ordinal`, so `1.0.0` → `100000099` and `1.1.0-beta.1` → `100100031`. Re-releasing the same `VERSION.txt` to the Play Store will be rejected.

  Every field owns a lane wide enough that it can never carry into the one above: minor and patch each stay under 1000, major at or below 20 (Android's cap is 2100000000, and `20.999.999` already packs to `2099999999`). The low two digits are the prerelease ordinal: `-alpha.N` → `N`, `-beta.N` → `30+N`, `-rc.N` → `60+N` with N in 1..29, a bare `-alpha`/`-beta`/`-rc` → N=0, and no suffix → `99`. That ordering puts every prerelease of a version above the last one and below the release itself. A suffix outside that table is a hard error rather than a guessed ordinal, because two versions sharing a versionCode is an unpublishable build.

  Three consumers call that script: `android/app/build.gradle` (the versionCode itself), `scripts/generate-whatsnew.sh` (names `changelogs/<code>.txt`), `.github/workflows/release.yml` (reads that same file back). A second copy of the arithmetic in any of them would not show in the APK, because Gradle owns the number that reaches it; what drifts is the changelog filename one side writes and the other reads back. The workflow catches that in `build-android`: when `if [ -f "$SRC" ]` misses, the else branch prints an `::error::` naming the versionCode mismatch and exits 1, and the artifact upload behind it carries `if-no-files-found: error`, so the release goes red there rather than waiting for `publish-android`, which is inert without the service-account secret. `tests/shell/test_android_version_code.bats` gates against a second copy reappearing. Query the current value with `cd android && ./gradlew -q printVersionCode` or `scripts/android-version-code.sh`.
- **Play receives stable releases only.** `publish-android` carries `if: needs.release.outputs.channel == 'stable'`, so a tag from a `beta` or `dev` branch builds and attaches its APK to the GitHub release but never reaches Play. The versionCode is a one-way ratchet per track and the trunk's versions lead the stable line: `1.1.0-beta.1` packs to `100100031` while a `1.0.1` hotfix that follows it packs to `100000199`, so one beta upload would make the next stable hotfix unpublishable. Android beta testers sideload the APK. The condition reads the channel the branch declares rather than the tag string, matching every other routing decision in the workflow, and `tests/shell/test_android_version_code.bats` asserts both halves of the wiring.
- **Store icon vs launcher icon.** `android/app/src/main/res/mipmap-*/ic_launcher.png` (max 192×192) is what users see on their home screen. Play Console separately requires a **512×512** store icon for the listing, generated from `assets/images/helix-icon.png` onto a #2D2D2B background (the launcher icons are the same helix on transparency) and committed at `docs/store/android/icon-512.png`. Upload it manually the first time; after that it persists on the listing until you change it.
- **Screenshot dimensions.** Current screenshots in `docs/store/android/` are 960×540. Play Store accepts anything ≥320 on each side, so these pass, but re-shooting at 1920×1080 would look crisper on large-screen previews. Not blocking.
- **Secret hygiene.** `PLAY_SERVICE_ACCOUNT_JSON` is the key to pushing arbitrary code to production. Rotate if exposed. The service account should hold only "Release manager" scoped to this app, not account-level admin.

## Future work

- **Full metadata sync via `fastlane supply`** — would let the workflow also update the store listing text/screenshots on every release. Adds a fastlane install step in CI. Skipped for now since listing copy changes rarely.
- **Automatic promotion internal → open testing** — possible via a scheduled workflow that checks internal crash rates. Premature until we have tester volume.

## Related docs

- `docs/user/PRIVACY_POLICY.md` — privacy policy text (to be published at helixscreen.org/privacy)
- `scripts/generate-upload-keystore.sh` — one-time upload keystore generation
- `scripts/generate-whatsnew.sh` — writes the per-release whatsnew file from `android/whatsnew/<version>.txt`
