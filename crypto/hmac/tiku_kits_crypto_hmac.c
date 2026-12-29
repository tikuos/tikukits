/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_hmac.c - the kit's names for the kernel's HMAC-SHA256
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tiku_kits_crypto_hmac.h"
#include <kernel/crypto/tiku_crypto.h>

int tiku_kits_crypto_hmac_sha256(const uint8_t *key, uint16_t key_len,
                                 const uint8_t *data, uint16_t data_len,
                                 uint8_t *mac)
{
    if (key == NULL || data == NULL || mac == NULL) {
        return TIKU_KITS_CRYPTO_ERR_NULL;
    }
    (void)tiku_crypto_hmac(TIKU_CRYPTO_SHA256, key, key_len, data, data_len,
                           mac);
    return TIKU_KITS_CRYPTO_OK;
}
