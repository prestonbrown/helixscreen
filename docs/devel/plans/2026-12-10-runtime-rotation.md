# Runtime portrait/landscape flipping (#1261): targetSdk 37

Status: phase 6 is open. `targetSdkVersion` is 36; the deadline is 2027-08-25.

Shipped: rotating rebuilds the open view stack and chrome, the Android orientation policy, and
Settings > Display > Screen Orientation.

## Phase 6

*targetSdk 37* (with the Play declaration; deadline 2027-08-25). Install `platforms;android-37`
and a matching AGP (local + CI). Three behavior changes land together:
- Large screens (>= 600dp) ignore orientation locks: on tablets the lock setting is advisory,
  so phases 1-3 must hold at every size Android hands us (portrait, split screen, freeform).
- `ACCESS_LOCAL_NETWORK` enforced: declare it and request it only when
  `targetSdkVersion >= 37 && SDK_INT >= 37` (reuse the Java request + denial dialog from
  bf4532e8ad on feat/1968-android-local-network, minus its target-36 manifest entry and
  unconditional request). Native holds the first LAN connect (Moonraker, mDNS, LAN sweep,
  camera, wizard probes) until the grant, via a JNI `isLocalNetworkAllowed()` plus a grant
  sequence counter like `sResumeSeq`; denial shows an LVGL notice.
- Certificate transparency on by default (update check, telemetry over HTTPS); native libs
  loaded read-only (check `android_asset_extractor`).
Tests: T11 `shouldRequest(target, api)` table: (36,37) no, (37,36) no, (37,37) yes.
T12 native connect gate: not allowed -> no connect attempt, state "connecting"; grant bump ->
connects once. Break: drop the gate. T13 denial -> notice shown once, retry on grant.
Tablet check list (Fire HD 10, a phone, a Fold inner screen, each at API 37 where available):
cold start with permission pending (no "connection failed" flash); deny then grant in settings;
rotate with Print Status open mid print; lock landscape on a 600dp+ tablet and rotate (expect
it rotates anyway, UI correct); split screen at 1/3 and 1/2; freeform window resize; update
check over HTTPS; camera stream after rotation.

Tests named above are to be written with the change, each seen to fail first.

## Rules the shipped phases follow

- A modal or keyboard open at rotation catches up on close: the screen behind rotates, the
  dialog keeps its layout until it closes.
- `/display/rotate` on embedded (Pi, DRM, fbdev) stays restart-to-apply. Live rotation is for
  window and Android surface resizes only.

## Open items

- Whether Android delivers one or two resizes per rotation, and whether the 250 ms debounce
  merges them.
- Camera reconnect cost on rotation; never test it on a printing U1.
- If live resize ever matters on embedded: re-resolve pixel tokens in place in `lib/helix-xml`,
  as it does colors, instead of rebuilding views. That is a separate issue.
