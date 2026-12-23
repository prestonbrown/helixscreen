/* SPDX-License-Identifier: GPL-3.0-or-later */
/* HelixScreen's mldsa-native configuration (not part of the vendored release): every build,
 * the library's own and every file that includes mldsa_native.h, names it as MLD_CONFIG_FILE.
 *
 * ML-DSA-87, verify only. The working memory (about 12.5 KB with REDUCE_RAM) comes from the
 * heap, because the K-Touch's tasks have 8 KB stacks and musl's threads small ones. The
 * vendored defaults supply every option not set here. */
#ifndef HELIX_MLDSA_CONFIG_H
#define HELIX_MLDSA_CONFIG_H

#define MLD_CONFIG_PARAMETER_SET 87
#define MLD_CONFIG_NO_KEYPAIR_API
#define MLD_CONFIG_NO_SIGN_API
#define MLD_CONFIG_NO_RANDOMIZED_API
#define MLD_CONFIG_REDUCE_RAM
#define MLD_CONFIG_SERIAL_FIPS202_ONLY

#define MLD_CONFIG_CUSTOM_ALLOC_FREE
#if !defined(__ASSEMBLER__)
#include <stdlib.h>
/* The size is a multiple of the alignment, as aligned_alloc wants: MLD_ALIGN_UP rounds it.
 * Android has aligned_alloc only from API 28, and memalign at every level. */
#if defined(__ANDROID__)
#include <malloc.h>
#define HELIX_MLD_ALIGNED_ALLOC memalign
#else
#define HELIX_MLD_ALIGNED_ALLOC aligned_alloc
#endif
#define MLD_CUSTOM_ALLOC(v, T, N) \
    T*(v) = (T*)HELIX_MLD_ALIGNED_ALLOC(MLD_DEFAULT_ALIGN, MLD_ALIGN_UP(sizeof(T) * (N)))
#define MLD_CUSTOM_FREE(v, T, N) free(v)
#endif

#include "mldsa/mldsa_native_config.h"

#endif
