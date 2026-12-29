/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_rsa.c - the kit's names for the kernel's RSA checks
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tiku_kits_crypto_rsa.h"
#include <kernel/crypto/tiku_crypto.h>

/** @brief One signature over @p hash, a digest of @p alg. */
static int rsa_check(tiku_crypto_rsa_pad_t pad, tiku_crypto_hash_alg_t alg,
                     const uint8_t *n, size_t nlen, const uint8_t *e,
                     size_t elen, const uint8_t *sig, size_t siglen,
                     const uint8_t *hash)
{
    const tiku_crypto_rsa_key_t key = { n, nlen, e, elen };

    return tiku_crypto_rsa_verify(pad, alg, &key, hash, sig, siglen) ==
           TIKU_CRYPTO_OK ? TIKU_KITS_CRYPTO_RSA_OK : TIKU_KITS_CRYPTO_RSA_BAD;
}

int tiku_kits_crypto_rsa_pkcs1_sha256_verify(const uint8_t *n, size_t nlen,
                                             const uint8_t *e, size_t elen,
                                             const uint8_t *sig, size_t siglen,
                                             const uint8_t hash32[32])
{
    return rsa_check(TIKU_CRYPTO_RSA_PKCS1, TIKU_CRYPTO_SHA256, n, nlen, e,
                     elen, sig, siglen, hash32);
}

int tiku_kits_crypto_rsa_pkcs1_sha384_verify(const uint8_t *n, size_t nlen,
                                             const uint8_t *e, size_t elen,
                                             const uint8_t *sig, size_t siglen,
                                             const uint8_t hash48[48])
{
    return rsa_check(TIKU_CRYPTO_RSA_PKCS1, TIKU_CRYPTO_SHA384, n, nlen, e,
                     elen, sig, siglen, hash48);
}

int tiku_kits_crypto_rsa_pss_sha256_verify(const uint8_t *n, size_t nlen,
                                           const uint8_t *e, size_t elen,
                                           const uint8_t *sig, size_t siglen,
                                           const uint8_t mhash32[32])
{
    return rsa_check(TIKU_CRYPTO_RSA_PSS, TIKU_CRYPTO_SHA256, n, nlen, e,
                     elen, sig, siglen, mhash32);
}
