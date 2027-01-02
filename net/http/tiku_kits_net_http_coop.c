/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_net_http_coop.c - Cooperative HTTPS/TLS client implementation.
 *
 * Drives DNS, TCP connect, and certificate-validated TLS/HTTP in bounded steps
 * under the kernel owner. Supports active IPv4 links (Wi-Fi or SLIP) and
 * pluggable transport hooks for host testing.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tiku_kits_net_http_coop.h"
#include <string.h>

#if TIKU_KITS_NET_HTTP_ENABLE && !defined(TIKU_KITS_NET_HTTP_COOP_NO_DEFAULT_OPS)
#include "../ipv4/tiku_kits_net_dns.h"
#include "../ipv4/tiku_kits_net_ipv4.h"
#include "../ipv4/tiku_kits_net_tcp.h"
#include <kernel/cpu/tiku_watchdog.h>
#if (TIKU_DRV_WIFI_CYW43_ENABLE + 0) || (TIKU_DRV_WIFI_ESP_ENABLE + 0) || \
    (TIKU_DRV_WIFI_HOSTED_ENABLE + 0)
#include <interfaces/wireless/tiku_wireless.h>
#define HTTP_COOP_HAS_WIFI 1
#endif
#endif

static uint16_t next_local_port = TIKU_KITS_NET_HTTP_LOCAL_PORT;

static uint16_t alloc_local_port(void)
{
    uint16_t p = next_local_port++;
    if (next_local_port < 49152u || next_local_port > 65000u) {
        next_local_port = TIKU_KITS_NET_HTTP_LOCAL_PORT;
    }
    return p;
}

static uint32_t get_ticks(const tiku_kits_net_http_coop_t *c)
{
    if (c->ops != NULL && c->ops->now_ticks != NULL) {
        return c->ops->now_ticks(c->ops_ctx);
    }
    return (uint32_t)tiku_clock_time();
}

static int deadline_expired(uint32_t now, uint32_t dl)
{
    return ((int32_t)(now - dl) >= 0) ? 1 : 0;
}

static int valid_host(const char *host)
{
    size_t len;

    if (host == NULL) {
        return 0;
    }
    len = strlen(host);
    if (len == 0u || len >= TIKU_KITS_NET_HTTP_COOP_HOST_MAX) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)host[i];
        if (ch <= 0x20u || ch >= 0x7fu || ch == '/' || ch == ':') {
            return 0;
        }
    }
    return 1;
}

static int valid_path(const char *path)
{
    size_t len;

    if (path == NULL || path[0] != '/') {
        return 0;
    }
    len = strlen(path);
    if (len == 0u || len >= TIKU_KITS_NET_HTTP_COOP_PATH_MAX) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)path[i];
        if (ch <= 0x20u || ch >= 0x7fu) {
            return 0;
        }
    }
    return 1;
}

/*---------------------------------------------------------------------------*/
/* DEFAULT TIKUKITS BACKEND (ACTIVE IPV4 LINK: WIFI OR SLIP)                 */
/*---------------------------------------------------------------------------*/

#if TIKU_KITS_NET_HTTP_ENABLE && !defined(TIKU_KITS_NET_HTTP_COOP_NO_DEFAULT_OPS)

static volatile uint8_t default_tcp_evt;
static uint32_t def_dns_last_poll;
#if TIKU_KITS_NET_HTTP_CERT_ENABLE
static tiku_kits_net_http_coop_t *default_active;
#endif

static void def_tcp_recv_cb(tiku_kits_net_tcp_conn_t *conn, uint16_t avail)
{
    (void)conn;
    (void)avail;
}

static void def_tcp_evt_cb(tiku_kits_net_tcp_conn_t *conn, uint8_t evt)
{
    (void)conn;
    default_tcp_evt = evt;
}

static void def_pump_active_link(void)
{
    static uint32_t last_tcp;
    const tiku_kits_net_link_t *link = tiku_kits_net_ipv4_get_link();
    uint32_t now = (uint32_t)tiku_clock_time();
    uint16_t buf_size = 0;
    uint8_t *buf = tiku_kits_net_ipv4_get_buf(&buf_size);

    tiku_watchdog_kick();
#if defined(HTTP_COOP_HAS_WIFI)
    (void)tiku_wireless_rx_poll();
#endif
    if (link != NULL && link->poll_rx != NULL && buf != NULL) {
        for (unsigned budget = 0; budget < 8u; budget++) {
            uint16_t pos = 0;
            if (!link->poll_rx(buf, buf_size, &pos)) {
                break;
            }
            if (pos > 0u) {
                tiku_kits_net_ipv4_input(buf, pos);
            }
        }
    }
    if ((uint32_t)(now - last_tcp) >= (uint32_t)(TIKU_CLOCK_SECOND / 8u)) {
        last_tcp = now;
        tiku_kits_net_tcp_periodic();
    }
}

static int8_t def_dns_start(void *ctx, const char *host)
{
    uint8_t dns_srv[4];
    (void)ctx;

    if (tiku_kits_net_dns_get_state() == TIKU_KITS_NET_DNS_STATE_SENT) {
        return TIKU_KITS_NET_ERR_PARAM;
    }
    tiku_kits_net_dns_default_server(dns_srv);
    if (dns_srv[0] != 0u || dns_srv[1] != 0u ||
        dns_srv[2] != 0u || dns_srv[3] != 0u) {
        (void)tiku_kits_net_dns_set_server(dns_srv);
    }
    def_dns_last_poll = (uint32_t)tiku_clock_time();
    return tiku_kits_net_dns_resolve(host);
}

static int def_dns_poll(void *ctx, uint8_t ip_out[4])
{
    tiku_kits_net_dns_state_t st;
    uint32_t now;
    (void)ctx;

    st = tiku_kits_net_dns_get_state();
    if (st == TIKU_KITS_NET_DNS_STATE_SENT) {
        now = (uint32_t)tiku_clock_time();
        if ((uint32_t)(now - def_dns_last_poll) >= (uint32_t)TIKU_CLOCK_SECOND) {
            def_dns_last_poll = now;
            (void)tiku_kits_net_dns_poll();
            st = tiku_kits_net_dns_get_state();
        }
    }
    if (st == TIKU_KITS_NET_DNS_STATE_DONE) {
        tiku_kits_net_dns_get_addr(ip_out);
        return 1;
    }
    if (st == TIKU_KITS_NET_DNS_STATE_ERROR) {
        return -1;
    }
    return 0;
}

static void def_dns_abort(void *ctx)
{
    (void)ctx;
    tiku_kits_net_dns_abort();
}

static void *def_tcp_connect(void *ctx, const uint8_t ip[4], uint16_t port,
                             uint16_t src_port)
{
    (void)ctx;
    default_tcp_evt = 0u;
    return tiku_kits_net_tcp_connect(ip, port, src_port,
                                     def_tcp_recv_cb, def_tcp_evt_cb);
}

static int def_tcp_poll_connect(void *ctx, void *tcp)
{
    (void)ctx;
    (void)tcp;
    if (default_tcp_evt == TIKU_KITS_NET_TCP_EVT_CONNECTED) {
        return 1;
    }
    if (default_tcp_evt == TIKU_KITS_NET_TCP_EVT_ABORTED ||
        default_tcp_evt == TIKU_KITS_NET_TCP_EVT_CLOSED) {
        return -1;
    }
    return 0;
}

static void def_tcp_close(void *ctx, void *tcp, uint8_t abort_now)
{
    (void)ctx;
    if (tcp == NULL) {
        return;
    }
    if (abort_now) {
        tiku_kits_net_tcp_abort((tiku_kits_net_tcp_conn_t *)tcp);
    } else {
        tiku_kits_net_tcp_close((tiku_kits_net_tcp_conn_t *)tcp);
    }
}

#if TIKU_KITS_NET_HTTP_CERT_ENABLE
static int def_tls_send(void *ctx, const uint8_t *buf, size_t len)
{
    tiku_kits_net_tcp_conn_t *tcp = (tiku_kits_net_tcp_conn_t *)ctx;
    tiku_kits_net_http_coop_t *c = default_active;
    size_t off = 0u;

    while (off < len) {
        if (c == NULL || c->aborted || deadline_expired(get_ticks(c), c->deadline)) {
            return -1;
        }
        if (default_tcp_evt == TIKU_KITS_NET_TCP_EVT_ABORTED) {
            return -1;
        }
        uint16_t mss = tcp->snd_mss ? tcp->snd_mss : TIKU_KITS_NET_TCP_MSS;
        size_t chunk = len - off;
        if (chunk > mss) {
            chunk = mss;
        }
        if (tiku_kits_net_tcp_send(tcp, buf + off, (uint16_t)chunk) == TIKU_KITS_NET_OK) {
            off += chunk;
        }
        def_pump_active_link();
    }
    return (int)len;
}

static int def_tls_recv(void *ctx, uint8_t *buf, size_t len)
{
    tiku_kits_net_tcp_conn_t *tcp = (tiku_kits_net_tcp_conn_t *)ctx;
    tiku_kits_net_http_coop_t *c = default_active;
    uint16_t want = (uint16_t)(len > 0xffffu ? 0xffffu : len);

    for (;;) {
        uint16_t got = tiku_kits_net_tcp_read(tcp, buf, want);
        if (got > 0u) {
            return (int)got;
        }
        if (c == NULL || c->aborted || deadline_expired(get_ticks(c), c->deadline)) {
            return -1;
        }
        if (default_tcp_evt == TIKU_KITS_NET_TCP_EVT_ABORTED) {
            return -1;
        }
        if (default_tcp_evt == TIKU_KITS_NET_TCP_EVT_CLOSED) {
            got = tiku_kits_net_tcp_read(tcp, buf, want);
            return got > 0u ? (int)got : -1;
        }
        def_pump_active_link();
    }
}

static void *def_tls_reconnect(void *rc_ctx, void *old_ctx)
{
    tiku_kits_net_http_coop_t *c = (tiku_kits_net_http_coop_t *)rc_ctx;
    void *tcp;

    def_tcp_close(NULL, old_ctx, 1u);
    if (c == NULL || c->aborted || deadline_expired(get_ticks(c), c->deadline)) {
        return NULL;
    }
    tcp = def_tcp_connect(NULL, c->resolved_ip, c->port, alloc_local_port());
    if (tcp == NULL) {
        return NULL;
    }
    while (!c->aborted && !deadline_expired(get_ticks(c), c->deadline)) {
        int st = def_tcp_poll_connect(NULL, tcp);
        if (st > 0) {
            return tcp;
        }
        if (st < 0) {
            break;
        }
        def_pump_active_link();
    }
    def_tcp_close(NULL, tcp, 1u);
    return NULL;
}

static uint8_t def_sink(void *ctx, const uint8_t *data, uint16_t len)
{
    return tiku_kits_net_http_coop_feed((tiku_kits_net_http_coop_t *)ctx, data, len);
}

static int8_t def_tls_exchange(void *ctx, tiku_kits_net_http_coop_t *c, void *tcp)
{
    tiku_kits_crypto_tls13_io_t io;
    int8_t rc;
    (void)ctx;

    io.send = def_tls_send;
    io.recv = def_tls_recv;
    io.ctx = tcp;
    io.offload = c->tls.offload;
    default_active = c;
    rc = tiku_kits_net_http_cert_exchange(&io, def_tls_reconnect, c,
                                          &c->tls, c->host,
                                          c->req_buf, c->req_len,
                                          c->body, c->body_len,
                                          def_sink, c);
    default_active = NULL;
    c->tcp = io.ctx;
    return rc;
}
#else
static int8_t def_tls_exchange(void *ctx, tiku_kits_net_http_coop_t *c, void *tcp)
{
    (void)ctx;
    (void)c;
    (void)tcp;
    return TIKU_KITS_NET_ERR_HTTP_NOSUP;
}
#endif

static void def_pump_wrap(void *ctx)
{
    (void)ctx;
    def_pump_active_link();
}

static const tiku_kits_net_http_coop_ops_t default_ops = {
    .dns_start        = def_dns_start,
    .dns_poll         = def_dns_poll,
    .dns_abort        = def_dns_abort,
    .tcp_connect      = def_tcp_connect,
    .tcp_poll_connect = def_tcp_poll_connect,
    .tcp_close        = def_tcp_close,
    .tls_exchange     = def_tls_exchange,
    .pump             = def_pump_wrap,
    .now_ticks        = NULL
};

#endif /* TIKU_KITS_NET_HTTP_ENABLE && !NO_DEFAULT_OPS */

/*---------------------------------------------------------------------------*/
/* INTERNAL STATE TRANSITIONS                                                */
/*---------------------------------------------------------------------------*/

static void teardown_transport(tiku_kits_net_http_coop_t *c, uint8_t abort_now)
{
    if (c->state == TIKU_KITS_NET_HTTP_COOP_DNS &&
        c->ops != NULL && c->ops->dns_abort != NULL) {
        c->ops->dns_abort(c->ops_ctx);
    }
    if (c->tcp != NULL && c->ops != NULL && c->ops->tcp_close != NULL) {
        c->ops->tcp_close(c->ops_ctx, c->tcp, abort_now);
        c->tcp = NULL;
    }
}

static void fail_or_retry(tiku_kits_net_http_coop_t *c, int8_t err,
                          uint8_t retryable)
{
    teardown_transport(c, 1u);
    if (retryable && !c->aborted && c->retries_left > 0u) {
        c->retries_left--;
        c->attempts++;
        c->truncated = 0u;
        c->status_code = 0u;
        c->resp_len = 0u;
        tiku_kits_net_http_parser_init(&c->parser, c->resp_buf, c->resp_cap);
        if (c->ops != NULL && c->ops->dns_start != NULL &&
            c->ops->dns_start(c->ops_ctx, c->host) == TIKU_KITS_NET_OK) {
            c->state = TIKU_KITS_NET_HTTP_COOP_DNS;
            c->deadline = get_ticks(c) + c->phase_timeout_ticks;
            return;
        }
    }
    c->error = err;
    c->state = c->aborted ? TIKU_KITS_NET_HTTP_COOP_ABORTED
                          : TIKU_KITS_NET_HTTP_COOP_ERROR;
}

/*---------------------------------------------------------------------------*/
/* PUBLIC API                                                                */
/*---------------------------------------------------------------------------*/

uint8_t tiku_kits_net_http_coop_feed(tiku_kits_net_http_coop_t *c,
                                     const uint8_t *data, uint16_t len)
{
    uint16_t before_len;

    if (c == NULL || c->aborted) {
        return 0u;
    }
    if (data == NULL || len == 0u) {
        return 1u;
    }
    for (uint16_t i = 0; i < len; i++) {
        uint8_t prev_state = c->parser.state;
        before_len = c->parser.body_len;
        tiku_kits_net_http_parser_feed(&c->parser, &data[i], 1u);
        if (prev_state == TIKU_KITS_NET_HTTP_PARSE_BODY &&
            c->parser.body_len == before_len &&
            before_len >= c->parser.body_max) {
            c->truncated = 1u;
            return 0u;
        }
    }
    c->resp_len = c->parser.body_len;
    c->status_code = c->parser.status_code;
    return 1u;
}

static uint16_t append_str(uint8_t *buf, uint16_t pos, uint16_t max,
                           const char *s)
{
    while (*s != '\0' && pos < max) {
        buf[pos++] = (uint8_t)*s++;
    }
    return pos;
}

static uint16_t build_http10_request(const char *method, const char *host,
                                     const char *path, const char *ua,
                                     uint16_t body_len,
                                     uint8_t *buf, uint16_t max)
{
    uint16_t p = 0u;
    const char *agent = (ua != NULL && ua[0] != '\0')
                        ? ua : "TikuOS/" TIKU_VERSION;

    /* HTTP/1.0 avoids chunked transfer encoding while preserving Host + UA. */
    p = append_str(buf, p, max, method);
    p = append_str(buf, p, max, " ");
    p = append_str(buf, p, max, path);
    p = append_str(buf, p, max, " HTTP/1.0\r\nHost: ");
    p = append_str(buf, p, max, host);
    p = append_str(buf, p, max, "\r\nUser-Agent: ");
    p = append_str(buf, p, max, agent);
    p = append_str(buf, p, max, "\r\nAccept: application/json\r\n");
    if (body_len > 0u) {
        char num[8];
        uint16_t v = body_len;
        unsigned n = 0u;
        char rev[8];
        do {
            rev[n++] = (char)('0' + (v % 10u));
            v /= 10u;
        } while (v > 0u && n < sizeof rev);
        for (unsigned i = 0u; i < n; i++) {
            num[i] = rev[n - 1u - i];
        }
        num[n] = '\0';
        p = append_str(buf, p, max, "Content-Type: application/json\r\nContent-Length: ");
        p = append_str(buf, p, max, num);
        p = append_str(buf, p, max, "\r\n");
    }
    p = append_str(buf, p, max, "Connection: close\r\n\r\n");
    return p;
}

int8_t tiku_kits_net_http_coop_start(tiku_kits_net_http_coop_t *c,
                                     const tiku_kits_net_http_coop_req_t *req)
{
    const char *method;
    const tiku_kits_net_http_coop_ops_t *ops = NULL;
    uint16_t req_len;

    if (c == NULL || req == NULL || req->resp_buf == NULL || req->resp_cap == 0u) {
        return TIKU_KITS_NET_ERR_NULL;
    }
    if (!valid_host(req->host) || !valid_path(req->path)) {
        return TIKU_KITS_NET_ERR_PARAM;
    }
    if (req->tls == NULL || req->tls->trust != TIKU_KITS_NET_HTTP_CERT) {
        return TIKU_KITS_NET_ERR_HTTP_TLS;
    }
    if (req->tls->roots == NULL || req->tls->nroots <= 0 || req->tls->rng == NULL) {
        return TIKU_KITS_NET_ERR_HTTP_TLS;
    }
    if (req->tls->now_unix == 0u) {
        return TIKU_KITS_NET_ERR_HTTP_TIME;
    }

    if (req->ops != NULL) {
        ops = req->ops;
    } else {
#if TIKU_KITS_NET_HTTP_ENABLE && !defined(TIKU_KITS_NET_HTTP_COOP_NO_DEFAULT_OPS)
        ops = &default_ops;
#else
        return TIKU_KITS_NET_ERR_HTTP_NOSUP;
#endif
    }
    if (ops->dns_start == NULL || ops->dns_poll == NULL ||
        ops->tcp_connect == NULL || ops->tcp_poll_connect == NULL ||
        ops->tcp_close == NULL || ops->tls_exchange == NULL) {
        return TIKU_KITS_NET_ERR_PARAM;
    }

    method = (req->method != NULL && req->method[0] != '\0') ? req->method : "GET";
    if (strcmp(method, "GET") != 0 && strcmp(method, "POST") != 0) {
        return TIKU_KITS_NET_ERR_PARAM;
    }

    memset(c, 0, sizeof *c);
    memcpy(c->host, req->host, strlen(req->host) + 1u);
    memcpy(c->path, req->path, strlen(req->path) + 1u);
    c->port = req->port ? req->port : TIKU_KITS_NET_HTTP_PORT;
    c->body = req->body;
    c->body_len = req->body_len;
    c->resp_buf = req->resp_buf;
    c->resp_cap = req->resp_cap;
    c->reject_truncated = req->reject_truncated ? 1u : 0u;
    c->retries_left = (req->max_retries > TIKU_KITS_NET_HTTP_COOP_MAX_RETRIES)
                      ? TIKU_KITS_NET_HTTP_COOP_MAX_RETRIES : req->max_retries;
    c->attempts = 1u;
    c->phase_timeout_ticks = req->phase_timeout_ticks
                             ? req->phase_timeout_ticks
                             : (uint32_t)(10u * TIKU_CLOCK_SECOND);
    c->link_gen = req->link_gen;
    c->req_id = req->req_id;
    c->tls = *req->tls;
    c->ops = ops;
    c->ops_ctx = req->ops_ctx;

    req_len = build_http10_request(method, c->host, c->path, req->user_agent,
                                   c->body_len, c->req_buf,
                                   (uint16_t)sizeof c->req_buf);
    if (req_len >= sizeof c->req_buf) {
        c->state = TIKU_KITS_NET_HTTP_COOP_ERROR;
        c->error = TIKU_KITS_NET_ERR_OVERFLOW;
        return TIKU_KITS_NET_ERR_OVERFLOW;
    }
    c->req_len = req_len;
    tiku_kits_net_http_parser_init(&c->parser, c->resp_buf, c->resp_cap);

    if (c->ops->dns_start(c->ops_ctx, c->host) != TIKU_KITS_NET_OK) {
        c->state = TIKU_KITS_NET_HTTP_COOP_ERROR;
        c->error = TIKU_KITS_NET_ERR_HTTP_DNS;
        return TIKU_KITS_NET_ERR_HTTP_DNS;
    }
    c->state = TIKU_KITS_NET_HTTP_COOP_DNS;
    c->deadline = get_ticks(c) + c->phase_timeout_ticks;
    return TIKU_KITS_NET_OK;
}

tiku_kits_net_http_coop_state_t tiku_kits_net_http_coop_step(
    tiku_kits_net_http_coop_t *c, uint32_t current_link_gen)
{
    uint32_t now;

    if (c == NULL) {
        return TIKU_KITS_NET_HTTP_COOP_ERROR;
    }
    if (c->state == TIKU_KITS_NET_HTTP_COOP_IDLE ||
        c->state == TIKU_KITS_NET_HTTP_COOP_DONE ||
        c->state == TIKU_KITS_NET_HTTP_COOP_ERROR ||
        c->state == TIKU_KITS_NET_HTTP_COOP_ABORTED) {
        return c->state;
    }
    if (c->aborted || current_link_gen != c->link_gen) {
        tiku_kits_net_http_coop_abort(c);
        return c->state;
    }

    if (c->ops->pump != NULL) {
        c->ops->pump(c->ops_ctx);
    }
    now = get_ticks(c);

    if (c->state == TIKU_KITS_NET_HTTP_COOP_DNS) {
        int dns_rc = c->ops->dns_poll(c->ops_ctx, c->resolved_ip);
        if (dns_rc > 0) {
            c->local_port = alloc_local_port();
            c->tcp = c->ops->tcp_connect(c->ops_ctx, c->resolved_ip, c->port,
                                         c->local_port);
            if (c->tcp == NULL) {
                fail_or_retry(c, TIKU_KITS_NET_ERR_HTTP_TCP, 1u);
                return c->state;
            }
            c->state = TIKU_KITS_NET_HTTP_COOP_TCP_CONNECT;
            c->deadline = get_ticks(c) + c->phase_timeout_ticks;
            return c->state;
        }
        if (dns_rc < 0 || deadline_expired(now, c->deadline)) {
            fail_or_retry(c, TIKU_KITS_NET_ERR_HTTP_DNS, 1u);
        }
        return c->state;
    }

    if (c->state == TIKU_KITS_NET_HTTP_COOP_TCP_CONNECT) {
        int tcp_rc = c->ops->tcp_poll_connect(c->ops_ctx, c->tcp);
        if (tcp_rc > 0) {
            c->state = TIKU_KITS_NET_HTTP_COOP_TLS_EXCHANGE;
            c->deadline = get_ticks(c) + c->phase_timeout_ticks;
            return c->state;
        }
        if (tcp_rc < 0 || deadline_expired(now, c->deadline)) {
            fail_or_retry(c, TIKU_KITS_NET_ERR_HTTP_TCP, 1u);
        }
        return c->state;
    }

    if (c->state == TIKU_KITS_NET_HTTP_COOP_TLS_EXCHANGE) {
        int8_t rc;
        if (deadline_expired(now, c->deadline)) {
            fail_or_retry(c, TIKU_KITS_NET_ERR_TIMEOUT, 1u);
            return c->state;
        }
        rc = c->ops->tls_exchange(c->ops_ctx, c, c->tcp);
        if (c->aborted || current_link_gen != c->link_gen) {
            tiku_kits_net_http_coop_abort(c);
            return c->state;
        }
        c->resp_len = c->parser.body_len;
        c->status_code = c->parser.status_code;
        if (rc != TIKU_KITS_NET_OK) {
            uint8_t retryable = (rc == TIKU_KITS_NET_ERR_HTTP_TCP ||
                                 rc == TIKU_KITS_NET_ERR_TIMEOUT) ? 1u : 0u;
            fail_or_retry(c, rc, retryable);
            return c->state;
        }
        teardown_transport(c, 0u);
        if (c->truncated && c->reject_truncated) {
            c->error = TIKU_KITS_NET_ERR_HTTP_TRUNC;
            c->state = TIKU_KITS_NET_HTTP_COOP_ERROR;
            return c->state;
        }
        if (c->status_code != 200u) {
            uint8_t retryable = (c->status_code >= 500u && c->status_code < 600u) ? 1u : 0u;
            fail_or_retry(c, TIKU_KITS_NET_ERR_HTTP_STATUS, retryable);
            return c->state;
        }
        c->error = TIKU_KITS_NET_OK;
        c->state = TIKU_KITS_NET_HTTP_COOP_DONE;
        return c->state;
    }

    return c->state;
}

void tiku_kits_net_http_coop_abort(tiku_kits_net_http_coop_t *c)
{
    if (c == NULL) {
        return;
    }
    c->aborted = 1u;
    teardown_transport(c, 1u);
    c->error = TIKU_KITS_NET_ERR_HTTP_ABORT;
    c->state = TIKU_KITS_NET_HTTP_COOP_ABORTED;
}
