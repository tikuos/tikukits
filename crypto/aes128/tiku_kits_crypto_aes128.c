/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_aes128.c - the kit's names for the kernel's AES
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tiku_kits_crypto_aes128.h"
#include <stddef.h>

int tiku_kits_crypto_aes128_init(tiku_kits_crypto_aes128_ctx_t *ctx,
                                 const uint8_t *key)
{
    if (ctx == NULL || key == NULL) {
        return TIKU_KITS_CRYPTO_ERR_NULL;
    }
    tiku_crypto_sw_aes_key(ctx, key, TIKU_KITS_CRYPTO_AES128_KEY_SIZE);
    return TIKU_KITS_CRYPTO_OK;
}

int tiku_kits_crypto_aes256_init(tiku_kits_crypto_aes128_ctx_t *ctx,
                                 const uint8_t *key)
{
    if (ctx == NULL || key == NULL) {
        return TIKU_KITS_CRYPTO_ERR_NULL;
    }
    tiku_crypto_sw_aes_key(ctx, key, TIKU_KITS_CRYPTO_AES256_KEY_SIZE);
    return TIKU_KITS_CRYPTO_OK;
}

int tiku_kits_crypto_aes128_encrypt(const tiku_kits_crypto_aes128_ctx_t *ctx,
                                    const uint8_t *plaintext,
                                    uint8_t *ciphertext)
{
    if (ctx == NULL || plaintext == NULL || ciphertext == NULL) {
        return TIKU_KITS_CRYPTO_ERR_NULL;
    }
    tiku_crypto_sw_aes_encrypt(ctx, plaintext, ciphertext);
    return TIKU_KITS_CRYPTO_OK;
}

int tiku_kits_crypto_aes128_decrypt(const tiku_kits_crypto_aes128_ctx_t *ctx,
                                    const uint8_t *ciphertext,
                                    uint8_t *plaintext)
{
    if (ctx == NULL || ciphertext == NULL || plaintext == NULL) {
        return TIKU_KITS_CRYPTO_ERR_NULL;
    }
    tiku_crypto_sw_aes_decrypt(ctx, ciphertext, plaintext);
    return TIKU_KITS_CRYPTO_OK;
}
