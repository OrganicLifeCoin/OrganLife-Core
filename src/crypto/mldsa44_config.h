// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef ORGANICLIFE_MLDSA44_CONFIG_H
#define ORGANICLIFE_MLDSA44_CONFIG_H

#define MLD_CONFIG_PARAMETER_SET 44
#define MLD_CONFIG_NAMESPACE_PREFIX olc_mldsa44
#define MLD_CONFIG_KEYGEN_PCT
// Native arithmetic is an explicit build-time target, without CPU dispatch.
#ifdef OLC_MLDSA_SIMD
#if !(defined(__AARCH64EL__) && defined(__ARM_NEON)) && \
    !(defined(__x86_64__) && defined(__AVX2__) && defined(__BMI2__) && defined(__POPCNT__))
#error "ML-DSA SIMD requires little-endian AArch64 NEON or x86-64 AVX2, BMI2 and POPCNT"
#endif
#define MLD_CONFIG_USE_NATIVE_BACKEND_ARITH
#define MLD_CONFIG_ARITH_BACKEND_FILE "native/meta.h"
#endif
#define MLD_CONFIG_SERIAL_FIPS202_ONLY
#define MLD_CONFIG_CUSTOM_RANDOMBYTES
#define MLD_CONFIG_CUSTOM_ZEROIZE

#ifndef __ASSEMBLER__
#include <stddef.h>
#include <stdint.h>
#include <sodium.h>

#ifdef __cplusplus
extern "C"
#endif
void olc_ensure_sodium_init(void);

static inline int mld_randombytes(uint8_t* out, size_t len)
{
    // Thread-safe one-time initialization guard; libsodium aborts if OS entropy is unavailable.
    olc_ensure_sodium_init();
    randombytes_buf(out, len);
    return 0;
}

static inline void mld_zeroize(void* ptr, size_t len)
{
    sodium_memzero(ptr, len);
}

#endif // !__ASSEMBLER__

#endif // ORGANICLIFE_MLDSA44_CONFIG_H
