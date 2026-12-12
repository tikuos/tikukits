/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_crypto_lock.h - One caller at a time in a crypto module
 *
 * HMAC, HKDF, RSA, P-256 and P-384 keep working values in static buffers.
 * Each module holds a lock of its own across a public call, so the kernel
 * thread and the workers never use those buffers at once.  Without worker
 * threads (TIKU_THREADS_ENABLE unset) the macros are empty.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TIKU_KITS_CRYPTO_LOCK_H_
#define TIKU_KITS_CRYPTO_LOCK_H_

#if defined(TIKU_THREADS_ENABLE) && TIKU_THREADS_ENABLE

#include <kernel/threads/tiku_thread.h>

/** @brief Define the module's lock @p name. */
#define TIKU_KITS_CRYPTO_LOCK(name)     static tiku_thread_lock_t name

/** @brief Take @p name, waiting while another caller holds it. */
#define TIKU_KITS_CRYPTO_HOLD(name)     tiku_thread_lock(&(name))

/** @brief Give @p name back. */
#define TIKU_KITS_CRYPTO_RELEASE(name)  ((void)tiku_thread_unlock(&(name)))

#else

#define TIKU_KITS_CRYPTO_LOCK(name)     struct tiku_kits_crypto_unlocked
#define TIKU_KITS_CRYPTO_HOLD(name)     ((void)0)
#define TIKU_KITS_CRYPTO_RELEASE(name)  ((void)0)

#endif

#endif /* TIKU_KITS_CRYPTO_LOCK_H_ */
