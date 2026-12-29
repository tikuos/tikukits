/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_hmac.h - HMAC-SHA256 in one call
 *
 * HMAC (RFC 2104) by kernel/crypto.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TIKU_KITS_CRYPTO_HMAC_H_
#define TIKU_KITS_CRYPTO_HMAC_H_

/*---------------------------------------------------------------------------*/
/* INCLUDES                                                                  */
/*---------------------------------------------------------------------------*/

#include "../tiku_kits_crypto.h"
#include "../sha256/tiku_kits_crypto_sha256.h"

/*---------------------------------------------------------------------------*/
/* CONSTANTS                                                                 */
/*---------------------------------------------------------------------------*/

/** @brief HMAC-SHA256 output size in bytes. */
#define TIKU_KITS_CRYPTO_HMAC_SHA256_SIZE  32

/*---------------------------------------------------------------------------*/
/* PUBLIC API                                                                */
/*---------------------------------------------------------------------------*/

/**
 * @brief Compute HMAC-SHA256 over a message in one shot.
 *
 * @param[in]  key       HMAC key
 * @param[in]  key_len   Key length in bytes
 * @param[in]  data      Message data to authenticate
 * @param[in]  data_len  Message length in bytes
 * @param[out] mac       Output buffer for the 32-byte MAC
 * @return TIKU_KITS_CRYPTO_OK on success,
 * TIKU_KITS_CRYPTO_ERR_NULL if any pointer is NULL
 */
int tiku_kits_crypto_hmac_sha256(const uint8_t *key,
                                  uint16_t key_len,
                                  const uint8_t *data,
                                  uint16_t data_len,
                                  uint8_t *mac);

#endif /* TIKU_KITS_CRYPTO_HMAC_H_ */
