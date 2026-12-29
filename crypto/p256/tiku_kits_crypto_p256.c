/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_p256.c - the kit's names for the kernel's P-256
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tiku_kits_crypto_p256.h"
#include <kernel/crypto/tiku_crypto.h>
#include <kernel/crypto/tiku_crypto_internal.h>
#include <string.h>

/** @brief The kit's code for the kernel's result @p rc. */
static int p256_rc(int rc)
{
    return rc == TIKU_CRYPTO_OK ? TIKU_KITS_CRYPTO_P256_OK
                                : TIKU_KITS_CRYPTO_P256_BAD;
}

int tiku_kits_crypto_p256_ecdsa_verify(const uint8_t qx[32],
                                       const uint8_t qy[32],
                                       const uint8_t *hash, size_t hashlen,
                                       const uint8_t r[32],
                                       const uint8_t s[32])
{
    uint8_t pub[64], sig[64];

    memcpy(pub, qx, 32);
    memcpy(pub + 32, qy, 32);
    memcpy(sig, r, 32);
    memcpy(sig + 32, s, 32);
    return p256_rc(tiku_crypto_ecdsa_verify(&tiku_crypto_p256, pub, hash,
                                            hashlen, sig));
}

/** @brief The public key of @p priv after its 04. */
static int public_key(const uint8_t priv[32], uint8_t pub[65],
                      const tiku_crypto_progress_t *progress)
{
    pub[0] = 0x04;
    return p256_rc(tiku_crypto_ec_public_progress(&tiku_crypto_p256, priv,
                                                  pub + 1, progress));
}

int tiku_kits_crypto_p256_public(const uint8_t priv[32], uint8_t pub[65])
{
    return public_key(priv, pub, NULL);
}

int tiku_kits_crypto_p256_ecdh_keypair_progress(const uint8_t seed[32],
    uint8_t priv[32], uint8_t pub[65],
    tiku_kits_crypto_p256_progress_fn progress, void *context)
{
    const tiku_crypto_progress_t p = { progress, context };

    tiku_crypto_ec_reduce(&tiku_crypto_p256, seed, priv);
    return public_key(priv, pub, &p);
}

int tiku_kits_crypto_p256_ecdh_keypair(const uint8_t seed[32],
                                       uint8_t priv[32], uint8_t pub[65])
{
    return tiku_kits_crypto_p256_ecdh_keypair_progress(seed, priv, pub, NULL,
                                                       NULL);
}

int tiku_kits_crypto_p256_ecdh_shared_progress(const uint8_t priv[32],
    const uint8_t peer[65], uint8_t out_x[32],
    tiku_kits_crypto_p256_progress_fn progress, void *context)
{
    const tiku_crypto_progress_t p = { progress, context };

    if (peer[0] != 0x04) {               /* uncompressed only */
        return TIKU_KITS_CRYPTO_P256_BAD;
    }
    return p256_rc(tiku_crypto_ecdh_progress(&tiku_crypto_p256, priv,
                                             peer + 1, out_x, &p));
}

int tiku_kits_crypto_p256_ecdh_shared(const uint8_t priv[32],
                                      const uint8_t peer[65],
                                      uint8_t out_x[32])
{
    return tiku_kits_crypto_p256_ecdh_shared_progress(priv, peer, out_x, NULL,
                                                      NULL);
}

/** @brief The two halves of a signature that worked. */
static int split(int rc, const uint8_t sig[64], uint8_t r[32], uint8_t s[32])
{
    if (rc == TIKU_CRYPTO_OK) {
        memcpy(r, sig, 32);
        memcpy(s, sig + 32, 32);
    }
    return p256_rc(rc);
}

int tiku_kits_crypto_p256_ecdsa_sign_nonce(const uint8_t priv[32],
                                           const uint8_t *hash, size_t hashlen,
                                           tiku_kits_crypto_p256_nonce_fn nonce,
                                           void *ctx, uint8_t r[32],
                                           uint8_t s[32])
{
    uint8_t sig[64];

    return split(tiku_crypto_ecdsa_sign_nonce(&tiku_crypto_p256, priv, hash,
                                              hashlen, nonce, ctx, sig),
                 sig, r, s);
}

int tiku_kits_crypto_p256_ecdsa_sign(const uint8_t priv[32],
                                     const uint8_t *hash, size_t hashlen,
                                     const uint8_t *extra, size_t extralen,
                                     uint8_t r[32], uint8_t s[32])
{
    uint8_t sig[64];

    if (extralen > 32u) {
        return TIKU_KITS_CRYPTO_P256_BAD;
    }
    return split(tiku_crypto_ecdsa_sign_extra(&tiku_crypto_p256, priv, hash,
                                              hashlen, extra, extralen, sig),
                 sig, r, s);
}
