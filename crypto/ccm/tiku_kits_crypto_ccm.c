/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_ccm.c - AES-128-CCM* with a 13-byte nonce (RFC 3610)
 *
 * Forms the first blocks a 13-byte nonce gives; the kernel does the rest.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tiku_kits_crypto_ccm.h"
#include <kernel/crypto/sw/tiku_crypto_sw.h>
#include <string.h>

int tiku_kits_crypto_ccm_star(int decrypt, const uint8_t key[16],
                              const uint8_t nonce[13], const uint8_t *aad,
                              size_t aad_len, const uint8_t *m, size_t m_len,
                              uint8_t mic_len, uint8_t *out, uint8_t *mic)
{
    uint8_t b0[16], a0[16], enc[2], tag[16];

    if (key == NULL || nonce == NULL || mic == NULL ||
        (aad == NULL && aad_len != 0U) ||
        ((m == NULL || out == NULL) && m_len != 0U)) {
        return TIKU_KITS_CRYPTO_ERR_NULL;
    }
    if (mic_len != 4U && mic_len != 8U && mic_len != 16U) {
        return TIKU_KITS_CRYPTO_ERR_PARAM;
    }
    if ((uint32_t)m_len > 0xFFFFUL || (uint32_t)aad_len > 0xFEFFUL) {
        return TIKU_KITS_CRYPTO_ERR_SIZE;
    }
    /* A 13-byte nonce leaves two bytes for the length: A0 is the flags L - 1,
     * the nonce and a zero counter; B0 adds the tag length, a flag for
     * additional data, and the message length. */
    memset(a0, 0, sizeof a0);
    a0[0] = 1U;
    memcpy(a0 + 1, nonce, 13U);
    memcpy(b0, a0, sizeof b0);
    b0[0] |= (uint8_t)(((mic_len - 2U) / 2U) << 3 |
                       (aad_len != 0U ? 0x40U : 0U));
    b0[14] = (uint8_t)(m_len >> 8);
    b0[15] = (uint8_t)m_len;
    enc[0] = (uint8_t)(aad_len >> 8);
    enc[1] = (uint8_t)aad_len;
    tiku_crypto_sw_ccm(decrypt, key, 16U, b0, a0, enc, sizeof enc, aad,
                       aad_len, m, out, m_len, tag);
    memcpy(mic, tag, mic_len);
    return TIKU_KITS_CRYPTO_OK;
}
