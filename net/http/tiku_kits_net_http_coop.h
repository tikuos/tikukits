/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_net_http_coop.h - Cooperative HTTPS/TLS client state machine.
 *
 * Advances DNS, TCP connect, and certificate-validated TLS/HTTP exchange under
 * the kernel owner with per-phase deadlines, bounded retries, bounded response
 * size, and link-generation / abort cancellation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TIKU_KITS_NET_HTTP_COOP_H_
#define TIKU_KITS_NET_HTTP_COOP_H_

#include "tiku.h"
#include "tiku_kits_net_http.h"
#include <kernel/timers/tiku_clock.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TIKU_KITS_NET_HTTP_COOP_HOST_MAX    64u
#define TIKU_KITS_NET_HTTP_COOP_PATH_MAX    320u
#define TIKU_KITS_NET_HTTP_COOP_REQ_MAX     512u
#define TIKU_KITS_NET_HTTP_COOP_MAX_RETRIES 3u

typedef enum {
    TIKU_KITS_NET_HTTP_COOP_IDLE = 0,
    TIKU_KITS_NET_HTTP_COOP_DNS,
    TIKU_KITS_NET_HTTP_COOP_TCP_CONNECT,
    TIKU_KITS_NET_HTTP_COOP_TLS_EXCHANGE,
    TIKU_KITS_NET_HTTP_COOP_DONE,
    TIKU_KITS_NET_HTTP_COOP_ERROR,
    TIKU_KITS_NET_HTTP_COOP_ABORTED
} tiku_kits_net_http_coop_state_t;

struct tiku_kits_net_http_coop;

/**
 * @brief Optional backend hooks for transport injection and host testing.
 *
 * NULL uses the active TikuKits DNS, TCP, and certificate TLS backends.
 */
typedef struct {
    int8_t (*dns_start)(void *ops_ctx, const char *host);
    /* Return 0 while pending, 1 with resolved ip[4], or <0 on error. */
    int    (*dns_poll)(void *ops_ctx, uint8_t ip_out[4]);
    void   (*dns_abort)(void *ops_ctx);

    void  *(*tcp_connect)(void *ops_ctx, const uint8_t ip[4], uint16_t port,
                          uint16_t src_port);
    /* Return 0 while connecting, 1 when connected, <0 on error/abort. */
    int    (*tcp_poll_connect)(void *ops_ctx, void *tcp);
    void   (*tcp_close)(void *ops_ctx, void *tcp, uint8_t abort_now);

    /* Run certificate-validated TLS + HTTP exchange over connected @p tcp.
     * Must check @p is_aborted(c) and enforce @p deadline; feed decrypted
     * HTTP bytes into @p parser. Returns TIKU_KITS_NET_OK or negative error. */
    int8_t (*tls_exchange)(void *ops_ctx, struct tiku_kits_net_http_coop *c,
                           void *tcp);
    void   (*pump)(void *ops_ctx);
    uint32_t (*now_ticks)(void *ops_ctx);
} tiku_kits_net_http_coop_ops_t;

/** @brief Request descriptor passed to tiku_kits_net_http_coop_start(). */
typedef struct {
    const char *method;             /**< "GET" or "POST" (NULL -> "GET") */
    const char *host;               /**< Target hostname (SNI + SAN check) */
    const char *path;               /**< Request path starting with '/' */
    const char *user_agent;         /**< User-Agent (NULL -> "TikuOS/" TIKU_VERSION) */
    uint16_t    port;               /**< Remote port (0 -> 443) */
    const uint8_t *body;            /**< Optional POST body */
    uint16_t    body_len;           /**< POST body length (0 for GET) */
    const tiku_kits_net_http_tls_t *tls; /**< Required CERT trust config */
    uint8_t    *resp_buf;           /**< Bounded caller response buffer */
    uint16_t    resp_cap;           /**< Capacity of resp_buf */
    uint8_t     reject_truncated;   /**< 1: fail with ERR_HTTP_TRUNC on overflow */
    uint8_t     max_retries;        /**< Bounded retry count (0..3) */
    uint32_t    phase_timeout_ticks;/**< Deadline per phase (0 -> 10s default) */
    uint32_t    link_gen;           /**< Active link generation at start */
    uint32_t    req_id;             /**< Caller request correlation ID */
    const tiku_kits_net_http_coop_ops_t *ops; /**< NULL -> TikuKits defaults */
    void       *ops_ctx;            /**< Context passed to @p ops */
} tiku_kits_net_http_coop_req_t;

/** @brief Caller-allocated cooperative HTTPS transaction state (zero heap). */
typedef struct tiku_kits_net_http_coop {
    tiku_kits_net_http_coop_state_t state;
    int8_t   error;
    uint8_t  truncated;
    uint8_t  aborted;
    uint8_t  retries_left;
    uint8_t  attempts;
    uint8_t  reject_truncated;
    uint16_t port;
    uint16_t local_port;
    uint16_t status_code;
    uint16_t req_len;
    uint16_t body_len;
    uint16_t resp_cap;
    uint16_t resp_len;
    uint32_t phase_timeout_ticks;
    uint32_t deadline;
    uint32_t link_gen;
    uint32_t req_id;
    uint8_t  resolved_ip[4];
    char     host[TIKU_KITS_NET_HTTP_COOP_HOST_MAX];
    char     path[TIKU_KITS_NET_HTTP_COOP_PATH_MAX];
    uint8_t  req_buf[TIKU_KITS_NET_HTTP_COOP_REQ_MAX];
    const uint8_t *body;
    uint8_t *resp_buf;
    tiku_kits_net_http_tls_t tls;
    tiku_kits_net_http_parser_t parser;
    const tiku_kits_net_http_coop_ops_t *ops;
    void    *ops_ctx;
    void    *tcp;
} tiku_kits_net_http_coop_t;

/**
 * @brief Validate parameters, require trust roots and current wall-clock time,
 *        and start a cooperative HTTPS transaction.
 *
 * @return TIKU_KITS_NET_OK if started (state == DNS), or negative error.
 */
int8_t tiku_kits_net_http_coop_start(tiku_kits_net_http_coop_t *c,
                                     const tiku_kits_net_http_coop_req_t *req);

/**
 * @brief Advance the transaction by one bounded cooperative step.
 *
 * @param c                Transaction state
 * @param current_link_gen Current active network link generation; mismatch
 *                         aborts immediately with ERR_HTTP_ABORT.
 * @return Current transaction state.
 */
tiku_kits_net_http_coop_state_t tiku_kits_net_http_coop_step(
    tiku_kits_net_http_coop_t *c, uint32_t current_link_gen);

/**
 * @brief Cancel an in-flight transaction and tear down DNS/TCP cleanly.
 */
void tiku_kits_net_http_coop_abort(tiku_kits_net_http_coop_t *c);

/**
 * @brief Feed decrypted HTTP response bytes into @p c while enforcing bounds.
 *
 * Intended for TLS exchange implementations and host fixtures. Returns 1 to
 * keep reading or 0 when the response buffer cap is reached.
 */
uint8_t tiku_kits_net_http_coop_feed(tiku_kits_net_http_coop_t *c,
                                     const uint8_t *data, uint16_t len);

#ifdef __cplusplus
}
#endif

#endif /* TIKU_KITS_NET_HTTP_COOP_H_ */
