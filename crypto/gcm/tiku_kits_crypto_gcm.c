/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_gcm.c - the kit's names for the kernel's AES-GCM
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tiku_kits_crypto_gcm.h"
#include <hal/tiku_crypto_hal.h>   /* the port's own offload + mode knob */
#include <kernel/crypto/tiku_crypto.h>
#include <string.h>

/** @brief Keep the @p len-byte key at @p key. */
static int gcm_key(tiku_kits_crypto_gcm_ctx_t *ctx, const uint8_t *key,
                   uint8_t len)
{
    if (ctx == NULL || key == NULL) {
        return TIKU_KITS_CRYPTO_ERR_NULL;
    }
    memcpy(ctx->key, key, len);
    ctx->key_sz = len;
    return TIKU_KITS_CRYPTO_OK;
}

int tiku_kits_crypto_gcm_init(tiku_kits_crypto_gcm_ctx_t *ctx,
                              const uint8_t *key)
{
    return gcm_key(ctx, key, 16U);
}

int tiku_kits_crypto_gcm_init256(tiku_kits_crypto_gcm_ctx_t *ctx,
                                 const uint8_t *key)
{
    return gcm_key(ctx, key, 32U);
}

/** @brief 1 when a pointer the lengths call for is NULL. */
static int gcm_null(const void *ctx, const uint8_t *nonce, const uint8_t *aad,
                    uint16_t aad_len, const uint8_t *in, const uint8_t *out,
                    uint16_t len, const uint8_t *tag)
{
    return ctx == NULL || nonce == NULL || tag == NULL ||
           (len > 0 && (in == NULL || out == NULL)) ||
           (aad_len > 0 && aad == NULL);
}

/** @brief The kit's code for the kernel's result @p rc. */
static int gcm_rc(int rc)
{
    return rc == TIKU_CRYPTO_OK ? TIKU_KITS_CRYPTO_OK :
           rc == TIKU_CRYPTO_ERR_AUTH ? TIKU_KITS_CRYPTO_ERR_CORRUPT :
           rc == TIKU_CRYPTO_ERR_ENGINE ? TIKU_KITS_CRYPTO_ERR_ENGINE :
                                          TIKU_KITS_CRYPTO_ERR_PARAM;
}

int tiku_kits_crypto_gcm_encrypt(
    const tiku_kits_crypto_gcm_ctx_t *ctx,
    const uint8_t *nonce,
    const uint8_t *aad,
    uint16_t aad_len,
    const uint8_t *pt,
    uint16_t pt_len,
    uint8_t *ct,
    uint8_t *tag)
{
    tiku_crypto_key_t key;
    tiku_crypto_msg_t m = { nonce, TIKU_KITS_CRYPTO_GCM_NONCE_SIZE, aad,
                            aad_len, pt, ct, pt_len };

    if (gcm_null(ctx, nonce, aad, aad_len, pt, ct, pt_len, tag)) {
        return TIKU_KITS_CRYPTO_ERR_NULL;
    }
#if TIKU_CRYPTO_HW
    if (tiku_crypto_hw_mode() == TIKU_CRYPTO_HW_MODE_AUTO &&
        tiku_crypto_arch_aes_gcm_kit(0, ctx->key, ctx->key_sz, nonce,
                                     aad, aad_len, pt, pt_len, ct, tag) == 0) {
        return TIKU_KITS_CRYPTO_OK;
    }
    tiku_crypto_hw_count_sw();
#endif
    key.bytes = ctx->key;
    key.len = ctx->key_sz;
    return gcm_rc(tiku_crypto_aead_seal(TIKU_CRYPTO_AES_GCM, &key, &m, tag,
                                        TIKU_KITS_CRYPTO_GCM_TAG_SIZE));
}

int tiku_kits_crypto_gcm_decrypt(
    const tiku_kits_crypto_gcm_ctx_t *ctx,
    const uint8_t *nonce,
    const uint8_t *aad,
    uint16_t aad_len,
    const uint8_t *ct,
    uint16_t ct_len,
    const uint8_t *tag,
    uint8_t *pt)
{
    tiku_crypto_key_t key;
    tiku_crypto_msg_t m = { nonce, TIKU_KITS_CRYPTO_GCM_NONCE_SIZE, aad,
                            aad_len, ct, pt, ct_len };

    if (gcm_null(ctx, nonce, aad, aad_len, ct, pt, ct_len, tag)) {
        return TIKU_KITS_CRYPTO_ERR_NULL;
    }
#if TIKU_CRYPTO_HW
    if (tiku_crypto_hw_mode() == TIKU_CRYPTO_HW_MODE_AUTO) {
        uint8_t made[TIKU_KITS_CRYPTO_GCM_TAG_SIZE], differ = 0U, i;

        if (tiku_crypto_arch_aes_gcm_kit(1, ctx->key, ctx->key_sz, nonce,
                                         aad, aad_len, ct, ct_len, pt,
                                         made) == 0) {
            /* The offload made the tag over the ciphertext; each byte is
             * compared, so the time says nothing of it. */
            for (i = 0U; i < sizeof made; i++) {
                differ |= (uint8_t)(made[i] ^ tag[i]);
            }
            if (differ != 0U) {
                if (ct_len > 0) {
                    memset(pt, 0, ct_len);
                }
                return TIKU_KITS_CRYPTO_ERR_CORRUPT;
            }
            return TIKU_KITS_CRYPTO_OK;
        }
    }
    tiku_crypto_hw_count_sw();
#endif
    key.bytes = ctx->key;
    key.len = ctx->key_sz;
    return gcm_rc(tiku_crypto_aead_open(TIKU_CRYPTO_AES_GCM, &key, &m, tag,
                                        TIKU_KITS_CRYPTO_GCM_TAG_SIZE));
}
