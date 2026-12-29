/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_p384.c - the kit's name for the kernel's P-384 check
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tiku_kits_crypto_p384.h"
#include <kernel/crypto/tiku_crypto.h>
#include <string.h>

int tiku_kits_crypto_p384_ecdsa_verify(const uint8_t qx[48],
                                       const uint8_t qy[48],
                                       const uint8_t *hash, size_t hashlen,
                                       const uint8_t r[48],
                                       const uint8_t s[48])
{
    uint8_t pub[96], sig[96];

    memcpy(pub, qx, 48);
    memcpy(pub + 48, qy, 48);
    memcpy(sig, r, 48);
    memcpy(sig + 48, s, 48);
    return tiku_crypto_ecdsa_verify(&tiku_crypto_p384, pub, hash, hashlen,
                                    sig) == TIKU_CRYPTO_OK
               ? TIKU_KITS_CRYPTO_P384_OK : TIKU_KITS_CRYPTO_P384_BAD;
}
