/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_hkdf.c - the kit's names for the kernel's HKDF, and TLS labels
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tiku_kits_crypto_hkdf.h"
#include <kernel/crypto/tiku_crypto.h>
#include <string.h>

/** @brief What precedes each TLS 1.3 label. */
#define HKDF_PREFIX      "tls13 "
#define HKDF_PREFIX_LEN  6u

/** @brief Longest encoded label: two bytes of length, two length bytes, the
 *         prefix, 22 bytes of label and a 32-byte context. */
#define HKDF_LABEL_MAX   64u

/** @brief The kit's code for the kernel's result @p rc. */
static int hkdf_rc(int rc)
{
    return rc == TIKU_CRYPTO_OK ? TIKU_KITS_CRYPTO_OK
                                : TIKU_KITS_CRYPTO_ERR_PARAM;
}

int tiku_kits_crypto_hkdf_extract(const uint8_t *salt, uint16_t salt_len,
                                  const uint8_t *ikm, uint16_t ikm_len,
                                  uint8_t *prk)
{
    if (ikm == NULL || prk == NULL) {
        return TIKU_KITS_CRYPTO_ERR_NULL;
    }
    return hkdf_rc(tiku_crypto_hkdf_extract(TIKU_CRYPTO_SHA256, salt,
                                            salt == NULL ? 0u : salt_len, ikm,
                                            ikm_len, prk));
}

int tiku_kits_crypto_hkdf_expand(const uint8_t *prk, const uint8_t *info,
                                 uint16_t info_len, uint8_t *okm,
                                 uint16_t okm_len)
{
    if (prk == NULL || okm == NULL) {
        return TIKU_KITS_CRYPTO_ERR_NULL;
    }
    return hkdf_rc(tiku_crypto_hkdf_expand(TIKU_CRYPTO_SHA256, prk,
                                           TIKU_KITS_CRYPTO_HKDF_PRK_SIZE,
                                           info, info == NULL ? 0u : info_len,
                                           okm, okm_len));
}

int tiku_kits_crypto_hkdf_expand_label(const uint8_t *secret,
                                       const char *label,
                                       const uint8_t *context,
                                       uint16_t context_len,
                                       uint8_t *out,
                                       uint16_t out_len)
{
    uint8_t buf[HKDF_LABEL_MAX], *p = buf;
    size_t n;

    if (secret == NULL || label == NULL || out == NULL) {
        return TIKU_KITS_CRYPTO_ERR_NULL;
    }
    if (context == NULL) {
        context_len = 0u;
    }
    n = strlen(label);
    if ((uint32_t)n + context_len + HKDF_PREFIX_LEN + 4u > HKDF_LABEL_MAX) {
        return TIKU_KITS_CRYPTO_ERR_PARAM;
    }
    /* RFC 8446, 7.1: the output length, then the label and the context, each
     * after a byte of its own length. */
    *p++ = (uint8_t)(out_len >> 8);
    *p++ = (uint8_t)out_len;
    *p++ = (uint8_t)(HKDF_PREFIX_LEN + n);
    memcpy(p, HKDF_PREFIX, HKDF_PREFIX_LEN);
    p += HKDF_PREFIX_LEN;
    memcpy(p, label, n);
    p += n;
    *p++ = (uint8_t)context_len;
    if (context_len != 0u) {
        memcpy(p, context, context_len);
        p += context_len;
    }
    return tiku_kits_crypto_hkdf_expand(secret, buf, (uint16_t)(p - buf), out,
                                        out_len);
}
