# mldsa-native 2.1.0 (vendored)

The `mldsa/` tree and `LICENSE` from the mldsa-native v2.1.0 release
(https://github.com/pq-code-package/mldsa-native/archive/refs/tags/v2.1.0.tar.gz, sha256
`6983c47f9df878dc327d09bf512ccbf092b8077f8dcde8c7c4c43935f5220a5f`). Apache-2.0 OR ISC OR MIT (`LICENSE`).
Every file is unmodified; the assembly backends (`mldsa/src/native/` and
`mldsa/src/fips202/native/`) are left out, since this build compiles only the portable C.

HelixScreen builds only `mldsa/mldsa_native.c`, configured by its own `helix_mldsa_config.h`
(not part of the release: ML-DSA-87, signing and key generation compiled out, working memory on
the heap), to check the ML-DSA line of a release manifest's `.pqsig`:
`src/update/release_signature.cpp`, `docs/devel/RELEASE_SIGNING.md`. The tests build a second
copy with signing (`tests/test_helpers/mldsa_test_signer_config.h`).
