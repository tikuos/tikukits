/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_sha256.c - the kit's names for the kernel's SHA-256
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tiku_kits_crypto_sha256.h"
#include <hal/tiku_crypto_hal.h>   /* the port's own offload + mode knob */

int tiku_kits_crypto_sha256_init(tiku_kits_crypto_sha256_ctx_t *ctx)
{
    return tiku_crypto_hash_init(ctx, TIKU_CRYPTO_SHA256) == TIKU_CRYPTO_OK
               ? TIKU_KITS_CRYPTO_OK : TIKU_KITS_CRYPTO_ERR_NULL;
}

int tiku_kits_crypto_sha256_update(tiku_kits_crypto_sha256_ctx_t *ctx,
                                   const uint8_t *data, size_t len)
{
    if (data == NULL ||
        tiku_crypto_hash_update(ctx, data, len) != TIKU_CRYPTO_OK) {
        return TIKU_KITS_CRYPTO_ERR_NULL;
    }
    return TIKU_KITS_CRYPTO_OK;
}

int tiku_kits_crypto_sha256_final(tiku_kits_crypto_sha256_ctx_t *ctx,
                                  uint8_t *digest)
{
    return tiku_crypto_hash_final(ctx, digest) == TIKU_CRYPTO_OK
               ? TIKU_KITS_CRYPTO_OK : TIKU_KITS_CRYPTO_ERR_NULL;
}

int tiku_kits_crypto_sha256_hash(const uint8_t *data, size_t len,
                                 uint8_t *digest)
{
    if (data == NULL || digest == NULL) {
        return TIKU_KITS_CRYPTO_ERR_NULL;
    }
#if TIKU_CRYPTO_HW
    /* CRACEN on Nordic, the SHA engine on the P4: the run-time mode selects
     * the offload or software alone, and the kernel takes an input the
     * offload refuses or fails. */
    if (tiku_crypto_hw_mode() == TIKU_CRYPTO_HW_MODE_AUTO &&
        tiku_crypto_arch_sha256(data, len, digest) == 0) {
        return TIKU_KITS_CRYPTO_OK;
    }
    tiku_crypto_hw_count_sw();
#endif
    (void)tiku_crypto_hash(TIKU_CRYPTO_SHA256, data, len, digest);
    return TIKU_KITS_CRYPTO_OK;
}
