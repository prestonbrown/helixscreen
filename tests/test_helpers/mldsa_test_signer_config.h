/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A second build of mldsa-native for the tests only: ML-DSA-87 with signing, under its own symbol
 * prefix so it links beside the app's verify-only build. Deterministic signing only, so it needs
 * no random source. */
#ifndef HELIX_MLDSA_TEST_SIGNER_CONFIG_H
#define HELIX_MLDSA_TEST_SIGNER_CONFIG_H

#define MLD_CONFIG_PARAMETER_SET 87
#define MLD_CONFIG_NAMESPACE_PREFIX HELIX_TEST_MLDSA87
#define MLD_CONFIG_NO_RANDOMIZED_API
#define MLD_CONFIG_INTERNAL_API_QUALIFIER static

#include "mldsa-native/mldsa/mldsa_native_config.h"

#endif
