/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_hmac_sha1.c - the kit's names for the kernel's HMAC-SHA1
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tiku_kits_crypto_hmac_sha1.h"

/** @brief The kit's code for the kernel's result @p rc. */
static int hmac_rc(int rc)
{
    return rc == TIKU_CRYPTO_OK ? TIKU_KITS_CRYPTO_OK
                                : TIKU_KITS_CRYPTO_ERR_NULL;
}

int tiku_kits_crypto_hmac_sha1_init(tiku_kits_crypto_hmac_sha1_ctx_t *ctx,
                                    const uint8_t *key, size_t key_len)
{
    return hmac_rc(tiku_crypto_hmac_init(ctx, TIKU_CRYPTO_SHA1, key,
                                         key_len));
}

int tiku_kits_crypto_hmac_sha1_update(tiku_kits_crypto_hmac_sha1_ctx_t *ctx,
                                      const uint8_t *data, size_t len)
{
    return hmac_rc(tiku_crypto_hmac_update(ctx, data, len));
}

int tiku_kits_crypto_hmac_sha1_final(tiku_kits_crypto_hmac_sha1_ctx_t *ctx,
                                     uint8_t *mac)
{
    return hmac_rc(tiku_crypto_hmac_final(ctx, mac));
}

int tiku_kits_crypto_hmac_sha1(const uint8_t *key, size_t key_len,
                               const uint8_t *data, size_t data_len,
                               uint8_t *mac)
{
    return hmac_rc(tiku_crypto_hmac(TIKU_CRYPTO_SHA1, key, key_len, data,
                                    data_len, mac));
}
