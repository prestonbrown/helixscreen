# Release Manifest Signing

Every channel's release list, `releases.helixscreen.org/<channel>/manifest.json`, is published
with a minisign signature beside it, `<channel>/manifest.json.minisig` (#1834). The manifest
carries the SHA-256 of every release archive, so once it is signed with a key held offline,
someone who can write to the R2 bucket or edit a GitHub release can no longer swap a binary and
its hash together: the swapped manifest fails its signature on every client that checks.

This branch carries the signing side only. HelixScreen 1.1 does not verify the signature itself;
the app's verifier starts in 1.2, so 1.1 builds keep reading `manifest.json` as before and ignore
the `.minisig` beside it.

Signatures are **prehashed** (`minisign -S -H` semantics, algorithm `ED`: Ed25519 over the
BLAKE2b-512 of the file). Every checker refuses a legacy signature over the raw file. The
trusted comment (`file:manifest.json channel:<channel>`) is covered by the signature's global
signature, so it cannot be moved onto another channel's signature.

## Key files

| File | Role |
|------|------|
| `.github/release-minisign.pub` | The public key. The release workflow verifies every signature against it before upload |
| `.github/release-pq.pub` | The post-quantum public keys (ML-DSA-87 and SLH-DSA-SHAKE-128f) the release workflow verifies every `.pqsig` against |
| `scripts/sign-release-manifest.sh` | Signs and checks each channel manifest in CI (`.minisig` and `.pqsig`) |
| `scripts/lib/pq_sign.sh` | The `.pqsig` signer (OpenSSL 3.5 or later) |
| `.github/workflows/release.yml` (`upload-r2`) | Generates, signs, verifies and uploads each manifest, behind the `release-signing` environment |
| `.github/workflows/recover-r2.yml` | Republishes a tag's R2 upload, signing its regenerated manifests the same way; dispatched from the tag (`--ref vX.Y.Z`); the environment admits `v*` tags and `main`. The run uses the tag's copy of the workflow with `main`'s scripts, and uploads nothing unless every manifest and both its signature files were made. Once `main` signs with the post-quantum keys, a tag whose workflow does not pass those secrets stops before uploading: re-run that release's `upload-r2` job instead, within the 30 days GitHub allows a re-run. That regenerates and re-signs the manifest (its `published_at` is new) without a `.pqsig`, so run the backfill workflow on `main` (backfill-pqsig.yml there) for that channel straight after |
| helix-installer `crates/core/src/keys.rs` (`RELEASE_PUBKEY`) | The same key compiled into the easy installer |

The release key is `RWRXImmr5YYfqd5aaV48WN+50k5e83NgKuEtxECC6agLUBkXG7t7AH9S` (key id
`A91F86E5AB692257`). It is permanent once clients compile it in: replacing it means shipping
every client again. The secret half is held offline and reaches CI only as an environment secret.

## Who checks what

| Checker | Refuses | Where |
|---------|---------|-------|
| Release workflow | A signature that does not verify, prehashed, against `.github/release-minisign.pub`; a missing secret; a placeholder `.pub` | `scripts/sign-release-manifest.sh` |
| Easy installer | A release list with no signature, a wrong-key, legacy or failing one, before any hash in it is used | `fetch_signed_release_list()` in helix-installer's release step |
| HelixScreen 1.1's update checker | Nothing: it does not read the signature | |
| `install.sh` | Nothing (out of scope): BusyBox printers have no tool that can check Ed25519 | |

## Setting it up (Preston, once)

The private key never goes through an agent or CI logs. Run these yourself, from the machine that
holds `~/.helixscreen-release-key/helixscreen-release.key`.

### 1. The environment

The `release-signing` environment has Preston as required reviewer and a deployment policy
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

### Post-quantum signatures

Beside each `manifest.json.minisig` CI publishes `manifest.json.pqsig`: ML-DSA-87 and
SLH-DSA-SHAKE-128f signatures over the same manifest and the same trusted comment, made with
OpenSSL 3.5 by `scripts/lib/pq_sign.sh`. 1.2 clients refuse a manifest without it; 1.1 clients
never read it. The keys come from the key generator on main (gen-pq-release-keys.sh; this branch does not carry it), and
reach CI as the environment secrets `HELIX_RELEASE_MLDSA_KEY` and `HELIX_RELEASE_SLHDSA_KEY`
(PEM text, set like the minisign key below); `.github/release-pq.pub` holds their public halves.
A release fails before upload if either secret is missing or is not the pair of a key in that file.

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
`verify-release-assets`, `publish-android` and `notify-website` run.

### 5. Recovering a failed R2 upload

`recover-r2.yml` runs the tag's own copy of the workflow, not the branch's. Tags cut after the
signing port use it as `CI_CD_GUIDE.md` § "Manual Recovery" describes. A tag cut before recover-r2
learned to sign carries an unsigned copy: run for such a tag, it would republish `manifest.json`
beside the previous release's signature, which every verifying client refuses. Never run
recover-r2 for those tags. Instead:

- **The tag's `release.yml` already signs** (v1.1.0-rc.3, and any later 1.1 tag cut before
  recover-r2 signed): re-run that tag's Release workflow `upload-r2` job, which signs. Use `gh run
  rerun <run-id> --job <job-id>`, the job id being upload-r2's `databaseId` from `gh run view
  <run-id> --json jobs`, and approve `release-signing` when it waits. GitHub re-runs a workflow
  run only within 30 days of it.
- **The tag predates signing entirely** (the 1.1 betas through v1.1.0-rc.2, and every 1.0.x):
  nothing can republish it signed. Cut a new tag from a branch that signs.

## R2 credentials

The write token for the release bucket (`helixscreen-releases`) lives only in the `release-signing`
environment, as `R2_ACCESS_KEY_ID` and `R2_SECRET_ACCESS_KEY`, scoped to Object Read and Write on
that bucket. A job that writes the bucket runs in the same environment as `upload-r2`:
`upload-r2` and `upload-symbols` on a publish run, `recover` in `recover-r2.yml`, and `cleanup` in
`cleanup-r2.yml` (always `release-signing`, so a reviewer approves each prune).

Dry runs have no environment. Their R2 steps use the repo-level `R2_SCRATCH_ACCESS_KEY_ID` and
`R2_SCRATCH_SECRET_ACCESS_KEY`, scoped to the `helixscreen-ci-scratch` bucket (a one-day lifecycle;
`vars.R2_SCRATCH_BUCKET_NAME` overrides the name). A dry run never names `helixscreen-releases`.
`R2_ACCOUNT_ID` is repo-level, since it is an identifier rather than a credential. No repo-level
`R2_ACCESS_KEY_ID` or `R2_SECRET_ACCESS_KEY` exists.

```bash
R=prestonbrown/helixscreen
gh secret set R2_ACCESS_KEY_ID --env release-signing -R $R
gh secret set R2_SECRET_ACCESS_KEY --env release-signing -R $R
gh secret set R2_SCRATCH_ACCESS_KEY_ID -R $R
gh secret set R2_SCRATCH_SECRET_ACCESS_KEY -R $R
```

## Rollout order

A client that requires a signature cannot update from a channel that serves none, so:

1. Signed manifests published on **every** channel (`stable`, `beta`, `dev`): check with
   `curl -fsS https://releases.helixscreen.org/<channel>/manifest.json.minisig`. This needs a
   signed release from each branch that publishes to that channel.
2. Then the easy installer's `RELEASE_PUBKEY` lands ([helix-installer SIGNING.md](https://github.com/prestonbrown/helix-installer/blob/main/docs/SIGNING.md),
   "HelixScreen release lists").
3. HelixScreen builds that verify (1.2 on) can ship once their own channel and any channel their
   users may switch to are signed.

## Testing

Tests use throwaway keys only, never the release key.
`tests/shell/test_release_manifest_signing.bats` covers the signing script, and the release and
recovery workflows' signing step, upload order, secret gating and environment;
`tests/shell/test_release_dry_run.bats` covers the dry-run check that each signature reached R2.

Signing a test manifest by hand:

```bash
minisign -G -W -p test.pub -s test.key
minisign -S -s test.key -m manifest.json -t "file:manifest.json channel:dev"
minisign -V -H -p test.pub -m manifest.json     # -H refuses a legacy signature
```
