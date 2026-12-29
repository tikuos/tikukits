/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_sha1.c - the kit's names for the kernel's SHA-1
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tiku_kits_crypto_sha1.h"

int tiku_kits_crypto_sha1_init(tiku_kits_crypto_sha1_ctx_t *ctx)
{
    return tiku_crypto_hash_init(ctx, TIKU_CRYPTO_SHA1) == TIKU_CRYPTO_OK
               ? TIKU_KITS_CRYPTO_OK : TIKU_KITS_CRYPTO_ERR_NULL;
}

int tiku_kits_crypto_sha1_update(tiku_kits_crypto_sha1_ctx_t *ctx,
                                 const uint8_t *data, size_t len)
{
    return tiku_crypto_hash_update(ctx, data, len) == TIKU_CRYPTO_OK
               ? TIKU_KITS_CRYPTO_OK : TIKU_KITS_CRYPTO_ERR_NULL;
}

int tiku_kits_crypto_sha1_final(tiku_kits_crypto_sha1_ctx_t *ctx,
                                uint8_t *digest)
{
    return tiku_crypto_hash_final(ctx, digest) == TIKU_CRYPTO_OK
               ? TIKU_KITS_CRYPTO_OK : TIKU_KITS_CRYPTO_ERR_NULL;
}

int tiku_kits_crypto_sha1(const uint8_t *data, size_t len, uint8_t *digest)
{
    return tiku_crypto_hash(TIKU_CRYPTO_SHA1, data, len, digest) ==
                   TIKU_CRYPTO_OK
               ? TIKU_KITS_CRYPTO_OK : TIKU_KITS_CRYPTO_ERR_NULL;
}
