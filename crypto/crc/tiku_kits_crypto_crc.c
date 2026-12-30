/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_crc.c - CRC-32 and CRC-16/CCITT for embedded systems
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * CRC-32 is the kernel's, which runs on the chip's unit where it has one.
 *
 * CRC-16/CCITT-FALSE is computed bit-by-bit (no table at all) since
 * the 16-bit arithmetic is fast enough on MSP430 and saves every
 * byte of RAM.
 */

/*---------------------------------------------------------------------------*/
/* INCLUDES                                                                  */
/*---------------------------------------------------------------------------*/

#include "tiku_kits_crypto_crc.h"
#include <kernel/memory/tiku_nvm_mirror.h>
#include <stddef.h>

/*---------------------------------------------------------------------------*/
/* CRC-32                                                                    */
/*---------------------------------------------------------------------------*/

int tiku_kits_crypto_crc32(const uint8_t *data,
                            uint16_t len,
                            uint32_t *crc_out)
{
    if (data == NULL || crc_out == NULL) {
        return TIKU_KITS_CRYPTO_ERR_NULL;
    }

    *crc_out = tiku_nvm_crc32(data, len);

    return TIKU_KITS_CRYPTO_OK;
}

/*---------------------------------------------------------------------------*/
/* CRC-16/CCITT-FALSE                                                        */
/*---------------------------------------------------------------------------*/

int tiku_kits_crypto_crc16_ccitt(const uint8_t *data,
                                  uint16_t len,
                                  uint16_t *crc_out)
{
    uint16_t crc;
    uint16_t i;
    uint8_t bit;

    if (data == NULL || crc_out == NULL) {
        return TIKU_KITS_CRYPTO_ERR_NULL;
    }

    crc = 0xFFFF;

    for (i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;

        for (bit = 0; bit < 8; bit++) {
            if (crc & 0x8000) {
                crc = (crc << 1) ^ 0x1021;
            } else {
                crc = crc << 1;
            }
        }
    }

    *crc_out = crc;

    return TIKU_KITS_CRYPTO_OK;
}
