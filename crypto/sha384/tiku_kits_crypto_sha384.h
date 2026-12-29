/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_sha384.h - SHA-384 cryptographic hash (FIPS 180-4)
 *
 * SHA-384 is SHA-512 with a distinct initial hash value, truncated to 384
 * bits.  Needed to verify P-384 certificate signatures (ecdsa-with-SHA384)
 * and TLS 1.3 ecdsa_secp384r1_sha384 CertificateVerify.  Same streaming API
 * shape as the SHA-256 kit.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TIKU_KITS_CRYPTO_SHA384_H_
#define TIKU_KITS_CRYPTO_SHA384_H_

#include <kernel/crypto/tiku_crypto.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TIKU_KITS_CRYPTO_SHA384_BLOCK_SIZE   128
#define TIKU_KITS_CRYPTO_SHA384_DIGEST_SIZE  48

/** Streaming SHA-384 context; assigning it copies the hash. */
typedef tiku_crypto_hash_t tiku_kits_crypto_sha384_ctx_t;

/** Initialise a context.  @return 0; -1 for NULL, or in a build without
 *  TIKU_CRYPTO_SHA512_ENABLE */
int tiku_kits_crypto_sha384_init(tiku_kits_crypto_sha384_ctx_t *ctx);

/** Feed @p len bytes of @p data into the running hash. */
int tiku_kits_crypto_sha384_update(tiku_kits_crypto_sha384_ctx_t *ctx,
                                   const uint8_t *data, size_t len);

/** Finalise and write the 48-byte digest. */
int tiku_kits_crypto_sha384_final(tiku_kits_crypto_sha384_ctx_t *ctx,
                                  uint8_t *digest);

#ifdef __cplusplus
}
#endif

#endif /* TIKU_KITS_CRYPTO_SHA384_H_ */
