# Release-signing test fixtures

Signatures over `manifest.json` made with throwaway minisign keys whose secret halves were
deleted after signing; nothing here relates to the real release key.

| File | Made with |
|------|-----------|
| `test.pub` | `minisign -G -W` (the key the tests trust) |
| `other.pub` | a second `minisign -G -W` key |
| `good.minisig` | `minisign -S` with the test key (prehashed) |
| `legacy.minisig` | `minisign -S -l` with the test key (legacy, not prehashed) |
| `other.minisig` | `minisign -S` with the other key |

Every signature carries the trusted comment `file:manifest.json channel:dev`. Changing
`manifest.json` invalidates them; regenerate all three with a fresh pair of keys.

A third throwaway key, `channels.pub`, signs one manifest per published channel, each with
the trusted comment `file:manifest.json channel:<channel>`:

| File | Version | Made with |
|------|---------|-----------|
| `beta_manifest.json` + `.minisig` | 1.0.0 | `minisign -S -t "file:manifest.json channel:beta"` |
| `stable_manifest.json` + `.minisig` | 99.0.0 | `minisign -S -t "file:manifest.json channel:stable"` |

Regenerate both together with a fresh `channels.pub` when either manifest changes.

A fourth throwaway key, `release.pub`, signs a GitHub release's own manifest
(`release-manifest.json`, #2237), whose trusted comment names the release's tag and channels:

| File | Signs | Trusted comment |
|------|-------|-----------------|
| `release_manifest.minisig` | `release_manifest.json` (v99.0.0, GitHub URLs) | `file:release-manifest.json tag:v99.0.0 channels:stable,beta` |
| `release_manifest_dev.minisig` | `release_manifest.json` | `file:release-manifest.json tag:v99.0.0 channels:dev` |
| `release_manifest_other_tag.minisig` | `release_manifest.json` | `file:release-manifest.json tag:v98.0.0 channels:stable,beta` |
| `release_manifest_v98.minisig` | `release_manifest_v98.json` (a v98.0.0 manifest) | `file:release-manifest.json tag:v99.0.0 channels:stable,beta` |

Each made with `minisign -S -s release.key -m <manifest> -x <sig> -t "<comment>"`. Regenerate all
four with a fresh `release.pub` when either manifest changes.

A fifth throwaway key, `dev.pub`, stands in for the dev-channel key on the same
`release_manifest.json`:

| File | Trusted comment |
|------|-----------------|
| `release_manifest_devkey.minisig` | `file:release-manifest.json tag:v99.0.0 channels:dev` |
| `release_manifest_devkey_stable.minisig` | `file:release-manifest.json tag:v99.0.0 channels:stable,beta,dev` |

Each made with `minisign -S -s dev.key -m release_manifest.json -x <sig> -t "<comment>"`; the
secret half was deleted after signing.

## Post-quantum halves

Each minisign key above has a post-quantum pair beside it, `<name>.pq.pub` (`test`, `other`,
`channels`, `release`, `dev`): an ML-DSA-87 and an SLH-DSA-SHAKE-128f key line, generated with
OpenSSL 3.5 (`pq_generate` and `pq_key_line` in `scripts/lib/pq_sign.sh`). Every `.minisig`
here has a `.pqsig` of the same name, signed by the matching pair with `pq_sign` over the same
manifest and with the same trusted comment. The secret halves were deleted after signing.
Regenerate a `.pqsig` whenever its `.minisig` is regenerated, with that key's pair.
