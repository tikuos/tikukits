/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_x25519.c - the kit's names for the kernel's X25519
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tiku_kits_crypto_x25519.h"
#include <kernel/crypto/tiku_crypto.h>

void tiku_kits_crypto_x25519_scalarmult(
    uint8_t out[TIKU_KITS_CRYPTO_X25519_LEN],
    const uint8_t scalar[TIKU_KITS_CRYPTO_X25519_LEN],
    const uint8_t point[TIKU_KITS_CRYPTO_X25519_LEN])
{
    /* Zeros are the output for the points that give the secret 0. */
    (void)tiku_crypto_x25519(scalar, point, out);
}

void tiku_kits_crypto_x25519_base(
    uint8_t out[TIKU_KITS_CRYPTO_X25519_LEN],
    const uint8_t scalar[TIKU_KITS_CRYPTO_X25519_LEN])
{
    (void)tiku_crypto_x25519(scalar, NULL, out);
}
