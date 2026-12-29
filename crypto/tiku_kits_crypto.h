/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto.h - Common crypto types and definitions
 *
 * Provides shared return codes used across all TikuKits crypto
 * sub-modules (AES-128, SHA-256, HMAC, CRC, Base64).  Each
 * sub-module includes this header for its common definitions.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TIKU_KITS_CRYPTO_H_
#define TIKU_KITS_CRYPTO_H_

/*---------------------------------------------------------------------------*/
/* INCLUDES                                                                  */
/*---------------------------------------------------------------------------*/

#include <stdint.h>

/*---------------------------------------------------------------------------*/
/* RETURN CODES                                                              */
/*---------------------------------------------------------------------------*/

/*
 * Every public crypto function returns one of these codes.  Zero
 * indicates success; negative values indicate distinct error classes.
 * Sub-modules must never define their own return codes -- all codes
 * live here so that application code can handle errors uniformly.
 */

/**
 * @brief Return codes shared by all TikuKits crypto sub-modules.
 *
 * @defgroup TIKU_KITS_CRYPTO_STATUS Crypto Status Codes
 * @{
 */
#define TIKU_KITS_CRYPTO_OK            0   /**< Operation succeeded */
#define TIKU_KITS_CRYPTO_ERR_NULL    (-1)  /**< NULL pointer argument */
#define TIKU_KITS_CRYPTO_ERR_PARAM   (-2)  /**< Invalid parameter */
#define TIKU_KITS_CRYPTO_ERR_OVERFLOW (-3) /**< Output buffer too small */
#define TIKU_KITS_CRYPTO_ERR_SIZE    (-4)  /**< Input size invalid */
#define TIKU_KITS_CRYPTO_ERR_CORRUPT (-5)  /**< Invalid encoded data */
#define TIKU_KITS_CRYPTO_ERR_ENGINE  (-6)  /**< Crypto engine failed */
/** @} */

#endif /* TIKU_KITS_CRYPTO_H_ */
