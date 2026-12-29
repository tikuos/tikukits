/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_sha384.c - the kit's names for the kernel's SHA-384
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tiku_kits_crypto_sha384.h"

int tiku_kits_crypto_sha384_init(tiku_kits_crypto_sha384_ctx_t *ctx)
{
    return tiku_crypto_hash_init(ctx, TIKU_CRYPTO_SHA384);
}

int tiku_kits_crypto_sha384_update(tiku_kits_crypto_sha384_ctx_t *ctx,
                                   const uint8_t *data, size_t len)
{
    return tiku_crypto_hash_update(ctx, data, len);
}

int tiku_kits_crypto_sha384_final(tiku_kits_crypto_sha384_ctx_t *ctx,
                                  uint8_t *digest)
{
    return tiku_crypto_hash_final(ctx, digest);
}
