/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_aes128.h - AES-128 ECB encryption/decryption
 *
 * Minimal AES-128 in Electronic Codebook (ECB) mode for embedded
 * systems.  All storage is statically allocated; no heap usage.
 * Implements the FIPS 197 standard with 10 rounds.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TIKU_KITS_CRYPTO_AES128_H_
#define TIKU_KITS_CRYPTO_AES128_H_

/*---------------------------------------------------------------------------*/
/* INCLUDES                                                                  */
/*---------------------------------------------------------------------------*/

#include "../tiku_kits_crypto.h"
#include <kernel/crypto/sw/tiku_crypto_sw.h>

/*---------------------------------------------------------------------------*/
/* CONSTANTS                                                                 */
/*---------------------------------------------------------------------------*/

/** @brief AES block size in bytes (128 bits). */
#define TIKU_KITS_CRYPTO_AES128_BLOCK_SIZE  16

/** @brief AES-128 key size in bytes (128 bits). */
#define TIKU_KITS_CRYPTO_AES128_KEY_SIZE    16

/** @brief Number of AES-128 rounds per FIPS 197. */
#define TIKU_KITS_CRYPTO_AES128_NUM_ROUNDS  10

/** @brief AES-256 key size (32 bytes) and round count (14). */
#define TIKU_KITS_CRYPTO_AES256_KEY_SIZE    32
#define TIKU_KITS_CRYPTO_AES256_NUM_ROUNDS  14

/*---------------------------------------------------------------------------*/
/* TYPE DEFINITIONS                                                          */
/*---------------------------------------------------------------------------*/

/*
 * The context must be initialized with @ref tiku_kits_crypto_aes128_init
 * before use.
 * Example:
 * tiku_kits_crypto_aes128_init(&ctx, key);
 * tiku_kits_crypto_aes128_encrypt(&ctx, pt, ct);
 */

/** @brief An AES-128 or AES-256 key made ready: its round keys, or the key
 *         itself on a port whose AES unit expands it. */
typedef tiku_crypto_sw_aes_t tiku_kits_crypto_aes128_ctx_t;

/*---------------------------------------------------------------------------*/
/* PUBLIC API                                                                */
/*---------------------------------------------------------------------------*/

/**
 * @brief Make a 16-byte AES-128 key ready in @p ctx.
 *
 * Must be called once before any encrypt/decrypt operation; every
 * later block operation uses it until the key changes.
 *
 * @param ctx  Context to initialize (must not be NULL).
 * @param key  16-byte encryption key (must not be NULL).
 * @return TIKU_KITS_CRYPTO_OK on success,
 *         TIKU_KITS_CRYPTO_ERR_NULL if ctx or key is NULL.
 */
int tiku_kits_crypto_aes128_init(tiku_kits_crypto_aes128_ctx_t *ctx,
                                 const uint8_t *key);

/**
 * @brief Make a 32-byte AES-256 key ready (FIPS 197, Nk=8, Nr=14); encrypt
 *        and decrypt take either length.
 * @param ctx  Context to initialize.
 * @param key  32-byte key.
 */
int tiku_kits_crypto_aes256_init(tiku_kits_crypto_aes128_ctx_t *ctx,
                                 const uint8_t *key);

/**
 * @brief Encrypt one 16-byte block in ECB mode.
 *
 * Applies the standard AES-128 forward cipher (10 rounds) to a
 * single 16-byte plaintext block and writes the result to
 * @p ciphertext.  The @p plaintext and @p ciphertext buffers may
 * alias (in-place encryption).
 *
 * @param ctx        Initialized AES-128 context (must not be NULL).
 * @param plaintext  16-byte input block (must not be NULL).
 * @param ciphertext 16-byte output block (must not be NULL).
 * @return TIKU_KITS_CRYPTO_OK on success,
 *         TIKU_KITS_CRYPTO_ERR_NULL if any pointer is NULL.
 */
int tiku_kits_crypto_aes128_encrypt(
    const tiku_kits_crypto_aes128_ctx_t *ctx,
    const uint8_t *plaintext,
    uint8_t *ciphertext);

/**
 * @brief Decrypt one 16-byte block in ECB mode.
 *
 * Applies the standard AES-128 inverse cipher (10 rounds) to a
 * single 16-byte ciphertext block and writes the result to
 * @p plaintext.  The @p ciphertext and @p plaintext buffers may
 * alias (in-place decryption).
 *
 * @param ctx        Initialized AES-128 context (must not be NULL).
 * @param ciphertext 16-byte input block (must not be NULL).
 * @param plaintext  16-byte output block (must not be NULL).
 * @return TIKU_KITS_CRYPTO_OK on success,
 *         TIKU_KITS_CRYPTO_ERR_NULL if any pointer is NULL.
 */
int tiku_kits_crypto_aes128_decrypt(
    const tiku_kits_crypto_aes128_ctx_t *ctx,
    const uint8_t *ciphertext,
    uint8_t *plaintext);

#endif /* TIKU_KITS_CRYPTO_AES128_H_ */
