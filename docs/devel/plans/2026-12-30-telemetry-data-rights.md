# Telemetry data rights: monthly totals, self-service deletion, 365-day limit

Decided by Preston on 2026-12-30: keep monthly totals, then delete raw telemetry at 365 days; people delete their own data from the app with nobody in the loop.

Nothing deletes real data until Preston has seen it work on test data and said go. The 365-day rule needs its own go. Both workers may be deployed only with deletion switched off.

## Facts

- `device_id = SHA-256( SHA-256(uuid) + salt )`, all lowercase hex, `+` is string concatenation. The device holds `uuid` and `salt`; neither has ever been sent.
- The `device_id` is in every debug bundle, so knowing it proves nothing.
- Raw events: R2 bucket `helixscreen-telemetry`, `events/YYYY/MM/DD/<epochMs>-<random>.json`, one array per upload, one device per upload in every client we ship. About 128,000 files are mirrored on thelio in `.telemetry-data/events/`.
- The same bucket holds lasting data under `cdn/`, `releases/`, `reports/`, `fleet/`, `loop/` and `symbols/`. Nothing here may delete under those, except one entry inside `fleet/first_seen.json`.
- Analytics Engine rows cannot be deleted one by one; they expire after 90 days.
- Workers Free: 5 of 5 crons used, 50 subrequests and 10 ms CPU per invocation. Searching old files cannot run in the worker.

## Parts

### A. Monthly totals (`scripts/telemetry-totals.py`)

Reads the local mirror and writes one JSON per month: printer models, platforms, versions, boards, languages, print outcomes, crashes per session, filament systems, feature use, screen size, update results.

- Counts and distributions only. No device ID, hash, timestamp finer than the month, or name a person typed (macro, sensor, fan, LED, custom model).
- A value seen on fewer than 5 devices goes into `other`. If `other` itself covers fewer than 5 devices, it is dropped and the month says so.
- Months from February 2026. A month is final once it has closed; running again gives the same bytes.
- Must agree with the raw files: a self-check recounts devices and events a second way.

### B. Deletion service

**Request:** `POST https://telemetry.helixscreen.org/v1/deletions`, ingest key, body `{"uuid_hash": "<64 hex>", "salt": "<uuid>"}`, 512 bytes at most.

The worker computes the `device_id` itself. Any pair gives some ID; only the real pair gives a real device's ID. It never accepts a `device_id` from the caller. It answers `202 {"status":"accepted"}` whether or not that device has data, and writes `deletions/pending/<device_id>.json` with the request time. Asking twice is harmless.

**Refusal of late events:** intake checks for a pending or done marker and answers 200 without storing. The done marker is `deletions/done/<hash>.json`, where the hash is a one-way hash of the `device_id` (as `registerKey` in `first_seen.ts` does), kept 365 days.

**File labels:** new raw files get a device tag in the file name, a one-way hash of the `device_id`. A batch with more than one device gets the tag `mixed`. New debug bundles get the same tag in their metadata.

**Daily job on thelio** (`scripts/telemetry-deletions.py`), dry run unless `--apply` is given:
1. Update the mirror, list pending requests.
2. Find each device's files by tag, and older ones by reading the mirror. A file is deleted whole only when every event in it is that device's; a mixed file is rewritten without them.
3. Delete through an admin endpoint, then the device's tallies, first-seen entry, and debug bundles.
4. Delete the mirror's copies.
5. Check nothing is left, then write the done marker and remove the pending one. Any failure leaves the request pending for the next day.

The daily alert run emails when a request has waited more than 7 days.

**Switch:** worker variable `DELETIONS_ENABLED`. Unless it is `"true"`, the request endpoint answers 503 and the admin delete endpoints refuse. The app treats 503 as "try later".

### C. The app

**Delete My Data** on the Telemetry Data screen, always shown there, sharing on or off. It opens a confirmation that says what goes and what stays. On confirm, in this order, each step surviving a power cut:
1. Write `telemetry_deletion.json` (uuid hash, salt, request time) beside `telemetry_device.json`, where an app update leaves it alone.
2. Turn sharing off, clear the queue and the usage history.
3. Create and save a new uuid and salt.
4. Send the request. On success delete the file. Otherwise retry at start and hourly, with backoff, for as long as the file exists.

The request is sent with sharing off: it is the person's own request. A send already running when they confirm must not put events back. Several pending requests are kept, not overwritten. The file must be left out of debug bundles, Android backup and any settings export.

**Status on the screen:** nothing, "Deletion requested, waiting for a connection", or "Deletion requested on <date>".

### D. Limits by age

After A is checked: a lifecycle rule on `events/` only, 365 days; one on debug bundles, 180 days proposed; the mirror trimmed to 365 days by the daily job.

One mirror exists, on thelio, left out of its backups. `mk/remote.mk` must not sync it to the test host.

### E. Words

`PRIVACY_POLICY.md` and `TELEMETRY.md`: the button, what it cannot remove (dashboard rows until they expire at 90 days, public crash issues, monthly totals, data of a wiped device), retention. Telemetry is described as anonymous (decided by Preston).

## Abuse check

| Threat | Answer |
|---|---|
| Delete someone else's data, knowing their `device_id` from a bundle | The ID is not accepted. Finding the inputs means reversing SHA-256 |
| Learn whether a device exists | The same 202 every time, with no counts |
| Flood with made-up pairs | Rate limit per address, 512 bytes, one small object per ID, at most 1,000 pending in all (then 429, the app retries). The job skips an ID with no files cheaply |
| Ingest key is public (it is in the app) | Assumed. It gives no access to read or delete anything directly |
| A browser page posts on a visitor's behalf | It would need that device's secrets. No cookies or sessions exist, so there is nothing to ride on |
| Stolen admin key | It can already read everything. Delete is limited to keys under `events/` with a pending request for that device, 1,000 keys a call, and every call is logged |
| A bug deletes the wrong files | Dry run by default; every event in the file is checked for the ID; prefix enforced in the worker as well as the job; a job run refuses to delete more than 5% of all files without an extra flag |
| Someone with the person's printer presses the button | Accepted: they already control the device. Confirmation dialog, and the screen lock applies |
| A cloned SD card keeps sending under the old ID | Refused through the marker |
| Undo | None once the job has run. Until then, removing the pending marker cancels it |
| Revert | `DELETIONS_ENABLED=false` stops new requests and all deletes at once; the app keeps its request and retries |

## Acceptance

- Worker tests: wrong shapes, oversize, 202 for unknown and known alike, no `device_id` accepted, disabled switch, prefix refusal, intake refusal after a request, file tag.
- A shared test vector for `device_id` used by the C++, worker and Python tests.
- The job against a local fake server: two devices, a mixed file, a failure half way, a second run.
- App: `[telemetry]` tests for step order across a restart, a send in progress, offline retry, two requests.
- One end-to-end run with a test device on a local worker (`wrangler dev`), shown to Preston.
