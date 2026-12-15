/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_net_dhcp.c - DHCP client implementation (RFC 2131)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Poll-based DHCP client that runs the DORA exchange (Discover-Offer-
 * Request-Ack) to obtain an IPv4 address from a DHCP server.
 *
 * DHCP packets are built directly in net_buf (via ipv4_get_buf)
 * because they exceed the normal UDP max payload and require
 * source IP 0.0.0.0.  Responses are received via a standard UDP
 * port 68 binding and parsed in the receive callback.
 *
 * RAM budget:
 * - Static state: ~42 bytes
 * - MTU increase: +172 bytes (128 -> 300)
 * - Total:        ~214 bytes additional
 */

/*---------------------------------------------------------------------------*/
/* INCLUDES                                                                  */
/*---------------------------------------------------------------------------*/

#include "tiku_kits_net_dhcp.h"
#include "tiku_kits_net_ipv4.h"
#include "tiku_kits_net_udp.h"
#include <kernel/process/tiku_process.h>
#include <kernel/timers/tiku_timer.h>
#include <kernel/timers/tiku_clock.h>
#include <string.h>

/*---------------------------------------------------------------------------*/
/* STATIC STATE                                                              */
/*---------------------------------------------------------------------------*/

/** Current DHCP client state. */
static tiku_kits_net_dhcp_state_t dhcp_state;

/** Pending event from the UDP receive callback. */
static volatile tiku_kits_net_dhcp_evt_t pending_evt;

/** Lease information (valid when state == BOUND). */
static tiku_kits_net_dhcp_lease_t lease;

/** Client hardware address (6 bytes, used in CHADDR field). */
static uint8_t hw_addr[6];

/** Transaction ID for the current exchange. */
static uint32_t xid;

/** Retry counter for DISCOVER/REQUEST. */
static uint8_t retries;

/** Saved IP address before DHCP (restored on failure). */
static uint8_t saved_ip[4];

/*---------------------------------------------------------------------------*/
/* HELPERS: 32-BIT BYTE-ORDER                                                */
/*---------------------------------------------------------------------------*/

/**
 * @brief Read a 32-bit big-endian value from a byte buffer.
 */
static uint32_t
read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] <<  8) |
           ((uint32_t)p[3]);
}

/**
 * @brief Write a 32-bit value in big-endian to a byte buffer.
 */
static void
write_be32(uint8_t *p, uint32_t val)
{
    p[0] = (uint8_t)(val >> 24);
    p[1] = (uint8_t)(val >> 16);
    p[2] = (uint8_t)(val >>  8);
    p[3] = (uint8_t)(val);
}

/*---------------------------------------------------------------------------*/
/* OPTION PARSER                                                             */
/*---------------------------------------------------------------------------*/

/**
 * @brief Parse DHCP options from a received message.
 *
 * Walks the TLV option list starting at @p opts, extracting the
 * message type, subnet mask, router, server ID, and lease time
 * into the static lease struct.
 *
 * @param opts     Pointer to the first option byte (after magic cookie)
 * @param opts_len Number of option bytes available
 * @return The DHCP message type (1-7), or 0 if not found.
 */
static uint8_t
parse_options(const uint8_t *opts, uint16_t opts_len,
              tiku_kits_net_dhcp_lease_t *dst)
{
    uint16_t i = 0;
    uint8_t  msg_type = 0;
    uint8_t  tag, len;

    while (i < opts_len) {
        tag = opts[i];

        /* End marker */
        if (tag == TIKU_KITS_NET_DHCP_OPT_END) {
            break;
        }

        /* Padding (no length byte) */
        if (tag == TIKU_KITS_NET_DHCP_OPT_PAD) {
            i++;
            continue;
        }

        /* TLV: need at least tag + length */
        if (i + 1 >= opts_len) {
            break;
        }
        len = opts[i + 1];
        if (i + 2 + len > opts_len) {
            break;  /* truncated option */
        }

        switch (tag) {
        case TIKU_KITS_NET_DHCP_OPT_MSG_TYPE:
            if (len >= 1) {
                msg_type = opts[i + 2];
            }
            break;

        case TIKU_KITS_NET_DHCP_OPT_SUBNET:
            if (len >= 4) {
                memcpy(dst->mask, &opts[i + 2], 4);
            }
            break;

        case TIKU_KITS_NET_DHCP_OPT_ROUTER:
            if (len >= 4) {
                memcpy(dst->gateway, &opts[i + 2], 4);
            }
            break;

        case TIKU_KITS_NET_DHCP_OPT_DNS:
            if (len >= 4) {
                /* First resolver in the list wins; campus/corporate
                 * networks often block outbound UDP/53 to public
                 * resolvers, so the lease-provided one is preferred
                 * over the 8.8.8.8 fallback at query time (see
                 * tiku_kits_net_dns_default_server). */
                memcpy(dst->dns, &opts[i + 2], 4);
            }
            break;

        case TIKU_KITS_NET_DHCP_OPT_SERVER_ID:
            if (len >= 4) {
                memcpy(dst->server, &opts[i + 2], 4);
            }
            break;

        case TIKU_KITS_NET_DHCP_OPT_LEASE_TIME:
            if (len >= 4) {
                dst->lease_sec = read_be32(&opts[i + 2]);
            }
            break;

        default:
            /* Skip unknown options */
            break;
        }

        i += 2 + len;
    }

    return msg_type;
}

/*---------------------------------------------------------------------------*/
/* UDP RECEIVE CALLBACK                                                      */
/*---------------------------------------------------------------------------*/

/*
 * Validates the response (op=2, XID match, magic cookie), parses
 * options, and sets the appropriate pending event for poll().
 * Does NOT call udp_send (re-entrancy guard).
 * Accepts two payload layouts:
 * Standard (>= 241 B): magic cookie at offset 236, options at 240
 * Compact  (>=  49 B): magic cookie at offset  44, options at  48
 * The compact layout omits the 192-byte sname + file fields that
 * this client never inspects.  It exists because the eZ-FET debug
 * probe's backchannel UART buffer (~150 B) is too small to carry
 * a standard DHCP reply (~296 B on the wire).
 */

/**
 * @brief UDP callback for DHCP responses on port 68.
 */
static void
dhcp_recv_cb(const uint8_t *src_addr, uint16_t src_port,
             const uint8_t *payload, uint16_t payload_len)
{
    uint8_t msg_type;
    uint32_t rx_xid;
    uint16_t magic_off;
    uint16_t opts_off;

    (void)src_addr;
    (void)src_port;

    /* Determine payload layout: standard or compact.
     * Standard: >= 241 bytes, cookie at 236, options at 240.
     * Compact:  >=  49 bytes, cookie at  44, options at  48. */
    if (payload_len >= TIKU_KITS_NET_DHCP_OFF_OPTIONS + 1) {
        magic_off = TIKU_KITS_NET_DHCP_OFF_MAGIC;
        opts_off  = TIKU_KITS_NET_DHCP_OFF_OPTIONS;
    } else if (payload_len >=
               TIKU_KITS_NET_DHCP_COMPACT_OPTIONS + 1) {
        magic_off = TIKU_KITS_NET_DHCP_COMPACT_MAGIC;
        opts_off  = TIKU_KITS_NET_DHCP_COMPACT_OPTIONS;
    } else {
        return;
    }

    /* Must be a BOOTP reply (op == 2) */
    if (payload[TIKU_KITS_NET_DHCP_OFF_OP] !=
        TIKU_KITS_NET_DHCP_OP_REPLY) {
        return;
    }

    /* Transaction ID must match */
    rx_xid = read_be32(&payload[TIKU_KITS_NET_DHCP_OFF_XID]);
    if (rx_xid != xid) {
        return;
    }

    /* Validate magic cookie: 99.130.83.99 */
    if (payload[magic_off]     != TIKU_KITS_NET_DHCP_MAGIC_0 ||
        payload[magic_off + 1] != TIKU_KITS_NET_DHCP_MAGIC_1 ||
        payload[magic_off + 2] != TIKU_KITS_NET_DHCP_MAGIC_2 ||
        payload[magic_off + 3] != TIKU_KITS_NET_DHCP_MAGIC_3) {
        return;
    }

    /* Parse into a scratch copy so stray or rejected replies cannot
     * overwrite an active lease during renewal or rebinding. */
    {
        tiku_kits_net_dhcp_lease_t cand = lease;

        memcpy(cand.ip, &payload[TIKU_KITS_NET_DHCP_OFF_YIADDR], 4);
        msg_type = parse_options(
            &payload[opts_off],
            payload_len - opts_off, &cand);

        switch (msg_type) {
        case TIKU_KITS_NET_DHCP_MSG_OFFER:
            if (dhcp_state == TIKU_KITS_NET_DHCP_STATE_DISCOVER_SENT) {
                lease = cand;
                pending_evt = TIKU_KITS_NET_DHCP_EVT_OFFER;
            }
            break;
        case TIKU_KITS_NET_DHCP_MSG_ACK:
            if (dhcp_state == TIKU_KITS_NET_DHCP_STATE_REQUESTING ||
                dhcp_state == TIKU_KITS_NET_DHCP_STATE_RENEWING ||
                dhcp_state == TIKU_KITS_NET_DHCP_STATE_REBINDING) {
                lease = cand;
                pending_evt = TIKU_KITS_NET_DHCP_EVT_ACK;
            }
            break;
        case TIKU_KITS_NET_DHCP_MSG_NAK:
            if (dhcp_state == TIKU_KITS_NET_DHCP_STATE_REQUESTING ||
                dhcp_state == TIKU_KITS_NET_DHCP_STATE_RENEWING ||
                dhcp_state == TIKU_KITS_NET_DHCP_STATE_REBINDING) {
                pending_evt = TIKU_KITS_NET_DHCP_EVT_NAK;
            }
            break;
        default:
            /* Ignore other message types */
            break;
        }
    }
}

/*---------------------------------------------------------------------------*/
/* PACKET BUILDER                                                            */
/*---------------------------------------------------------------------------*/

enum {
    DHCP_TX_BROADCAST_ZERO = 0,
    DHCP_TX_RENEW          = 1,
    DHCP_TX_REBIND         = 2
};

/**
 * @brief Build and send a DHCP packet directly in net_buf.
 *
 * @param msg_type  DHCP message type (DISCOVER, REQUEST, RELEASE)
 * @param tx_mode   DHCP_TX_BROADCAST_ZERO, DHCP_TX_RENEW, or DHCP_TX_REBIND
 * @return TIKU_KITS_NET_OK on success, negative on error.
 */
static int8_t
dhcp_send_ex(uint8_t msg_type, uint8_t tx_mode)
{
    uint8_t *buf;
    uint16_t buf_size;
    uint8_t *dhcp;
    uint8_t *opts;
    uint16_t opt_pos;
    uint16_t udp_len;
    uint16_t total_len;
    uint16_t dhcp_payload_len;

    buf = tiku_kits_net_ipv4_get_buf(&buf_size);
    if (buf == (void *)0) {
        return TIKU_KITS_NET_ERR_NOLINK;
    }

    /* Zero the entire buffer (clears sname, file, padding) */
    memset(buf, 0, buf_size);

    /* Pointer to DHCP payload (after IPv4 + UDP headers) */
    dhcp = buf + TIKU_KITS_NET_IPV4_HDR_LEN + 8;  /* 20 + 8 = 28 */

    /* --- DHCP fixed header (236 bytes, mostly zero from memset) --- */
    dhcp[TIKU_KITS_NET_DHCP_OFF_OP]    = TIKU_KITS_NET_DHCP_OP_REQUEST;
    dhcp[TIKU_KITS_NET_DHCP_OFF_HTYPE] = 1;    /* Ethernet */
    dhcp[TIKU_KITS_NET_DHCP_OFF_HLEN]  = 6;    /* 6-byte addr */
    dhcp[TIKU_KITS_NET_DHCP_OFF_HOPS]  = 0;

    /* Transaction ID */
    write_be32(&dhcp[TIKU_KITS_NET_DHCP_OFF_XID], xid);

    /* Broadcast flag for discovery, selecting request, and rebind; unicast
     * renewals leave flags clear so the server replies directly to ciaddr. */
    if (tx_mode != DHCP_TX_RENEW) {
        dhcp[TIKU_KITS_NET_DHCP_OFF_FLAGS]     =
            (uint8_t)(TIKU_KITS_NET_DHCP_FLAG_BROADCAST >> 8);
        dhcp[TIKU_KITS_NET_DHCP_OFF_FLAGS + 1] =
            (uint8_t)(TIKU_KITS_NET_DHCP_FLAG_BROADCAST & 0xFF);
    }

    if (tx_mode == DHCP_TX_RENEW || tx_mode == DHCP_TX_REBIND) {
        memcpy(&dhcp[TIKU_KITS_NET_DHCP_OFF_CIADDR], lease.ip, 4);
    }

    /* Client hardware address (6 bytes, rest zeroed by memset) */
    memcpy(&dhcp[TIKU_KITS_NET_DHCP_OFF_CHADDR], hw_addr, 6);

    /* Magic cookie: 99.130.83.99 */
    dhcp[TIKU_KITS_NET_DHCP_OFF_MAGIC]     = TIKU_KITS_NET_DHCP_MAGIC_0;
    dhcp[TIKU_KITS_NET_DHCP_OFF_MAGIC + 1] = TIKU_KITS_NET_DHCP_MAGIC_1;
    dhcp[TIKU_KITS_NET_DHCP_OFF_MAGIC + 2] = TIKU_KITS_NET_DHCP_MAGIC_2;
    dhcp[TIKU_KITS_NET_DHCP_OFF_MAGIC + 3] = TIKU_KITS_NET_DHCP_MAGIC_3;

    /* --- Options --- */
    opts = &dhcp[TIKU_KITS_NET_DHCP_OFF_OPTIONS];
    opt_pos = 0;

    /* Option 53: DHCP Message Type (always present) */
    opts[opt_pos++] = TIKU_KITS_NET_DHCP_OPT_MSG_TYPE;
    opts[opt_pos++] = 1;
    opts[opt_pos++] = msg_type;

    if (msg_type == TIKU_KITS_NET_DHCP_MSG_DISCOVER ||
        tx_mode == DHCP_TX_RENEW || tx_mode == DHCP_TX_REBIND) {
        /* Option 55: Parameter Request List */
        opts[opt_pos++] = TIKU_KITS_NET_DHCP_OPT_PARAM_LIST;
        opts[opt_pos++] = 4;
        opts[opt_pos++] = TIKU_KITS_NET_DHCP_OPT_SUBNET;
        opts[opt_pos++] = TIKU_KITS_NET_DHCP_OPT_ROUTER;
        opts[opt_pos++] = TIKU_KITS_NET_DHCP_OPT_DNS;
        opts[opt_pos++] = TIKU_KITS_NET_DHCP_OPT_LEASE_TIME;
    }

    if (msg_type == TIKU_KITS_NET_DHCP_MSG_REQUEST &&
        tx_mode == DHCP_TX_BROADCAST_ZERO) {
        /* Option 50: Requested IP Address */
        opts[opt_pos++] = TIKU_KITS_NET_DHCP_OPT_REQUESTED_IP;
        opts[opt_pos++] = 4;
        memcpy(&opts[opt_pos], lease.ip, 4);
        opt_pos += 4;

        /* Option 54: Server Identifier */
        opts[opt_pos++] = TIKU_KITS_NET_DHCP_OPT_SERVER_ID;
        opts[opt_pos++] = 4;
        memcpy(&opts[opt_pos], lease.server, 4);
        opt_pos += 4;
    }

    if (msg_type == TIKU_KITS_NET_DHCP_MSG_RELEASE) {
        /* For RELEASE, set ciaddr to the bound IP */
        memcpy(&dhcp[TIKU_KITS_NET_DHCP_OFF_CIADDR], lease.ip, 4);

        /* Option 54: Server Identifier */
        opts[opt_pos++] = TIKU_KITS_NET_DHCP_OPT_SERVER_ID;
        opts[opt_pos++] = 4;
        memcpy(&opts[opt_pos], lease.server, 4);
        opt_pos += 4;
    }

    /* End marker */
    opts[opt_pos++] = TIKU_KITS_NET_DHCP_OPT_END;

    /* --- Compute lengths --- */
    dhcp_payload_len = TIKU_KITS_NET_DHCP_OFF_OPTIONS + opt_pos;
    udp_len = 8 + dhcp_payload_len;
    total_len = TIKU_KITS_NET_IPV4_HDR_LEN + udp_len;

    /* Ensure it fits in the buffer */
    if (total_len > buf_size) {
        return TIKU_KITS_NET_ERR_OVERFLOW;
    }

    /* --- Build IPv4 header (20 bytes) --- */
    buf[0]  = 0x45;                          /* version=4, IHL=5 */
    buf[1]  = 0x00;                          /* TOS = 0 */
    buf[2]  = (uint8_t)(total_len >> 8);     /* total length */
    buf[3]  = (uint8_t)(total_len & 0xFF);
    buf[4]  = 0x00; buf[5] = 0x00;           /* identification */
    buf[6]  = 0x00; buf[7] = 0x00;           /* flags + frag */
    buf[8]  = TIKU_KITS_NET_TTL;             /* TTL */
    buf[9]  = TIKU_KITS_NET_IPV4_PROTO_UDP;  /* protocol = UDP */
    buf[10] = 0x00; buf[11] = 0x00;          /* checksum (ipv4_output fills) */

    if (tx_mode == DHCP_TX_RENEW || tx_mode == DHCP_TX_REBIND) {
        memcpy(&buf[12], lease.ip, 4);
    } else {
        buf[12] = 0; buf[13] = 0; buf[14] = 0; buf[15] = 0;
    }

    if (tx_mode == DHCP_TX_RENEW) {
        memcpy(&buf[16], lease.server, 4);
    } else {
        buf[16] = 255; buf[17] = 255; buf[18] = 255; buf[19] = 255;
    }

    /* --- Build UDP header (8 bytes) --- */
    {
        uint8_t *udp = buf + TIKU_KITS_NET_IPV4_HDR_LEN;
        /* Source port = 68 (DHCP client) */
        udp[0] = (uint8_t)(TIKU_KITS_NET_DHCP_CLIENT_PORT >> 8);
        udp[1] = (uint8_t)(TIKU_KITS_NET_DHCP_CLIENT_PORT & 0xFF);
        /* Destination port = 67 (DHCP server) */
        udp[2] = (uint8_t)(TIKU_KITS_NET_DHCP_SERVER_PORT >> 8);
        udp[3] = (uint8_t)(TIKU_KITS_NET_DHCP_SERVER_PORT & 0xFF);
        /* UDP length */
        udp[4] = (uint8_t)(udp_len >> 8);
        udp[5] = (uint8_t)(udp_len & 0xFF);
        /* Checksum = 0 (optional per RFC 768 for IPv4) */
        udp[6] = 0; udp[7] = 0;
    }

    /* Transmit via ipv4_output (recomputes IPv4 header checksum) */
    return tiku_kits_net_ipv4_output(buf, total_len);
}

static int8_t
dhcp_send(uint8_t msg_type)
{
    return dhcp_send_ex(msg_type, DHCP_TX_BROADCAST_ZERO);
}

/*---------------------------------------------------------------------------*/
/* INITIALISATION                                                            */
/*---------------------------------------------------------------------------*/

/*
 * Unbinds the DHCP client port (68), clears the lease, hardware
 * address, transaction ID, retry counter, and saved IP.  After
 * init the client is in IDLE state and ready for a new exchange.
 * Safe to call at any time to forcibly abort a running exchange.
 */

/**
 * @brief Reset the DHCP client to its initial idle state.
 */
void
tiku_kits_net_dhcp_init(void)
{
    tiku_kits_net_udp_unbind(TIKU_KITS_NET_DHCP_CLIENT_PORT);

    dhcp_state  = TIKU_KITS_NET_DHCP_STATE_IDLE;
    pending_evt = TIKU_KITS_NET_DHCP_EVT_NONE;
    retries     = 0;
    xid         = 0;

    memset(&lease, 0, sizeof(lease));
    memset(hw_addr, 0, sizeof(hw_addr));
    memset(saved_ip, 0, sizeof(saved_ip));
}

/*---------------------------------------------------------------------------*/
/* DHCP EXCHANGE                                                             */
/*---------------------------------------------------------------------------*/

/*
 * Saves the current IP address, sets the local IP to 0.0.0.0 (as required
 * by RFC 2131), stores the client hardware address (or the default
 * "TIKU\x01\x00" if NULL), generates a transaction ID by XOR-ing
 * the first 4 hardware bytes with "DHCP", binds UDP port 68 for
 * receiving responses, and transmits a DHCPDISCOVER.
 * On any failure (already active, bind failure, send failure) the
 * saved IP is restored and the client port is unbound.
 * After start(), call dhcp_poll() periodically until get_state()
 * returns BOUND or ERROR.
 */

/**
 * @brief Begin a DHCP exchange by broadcasting a DISCOVER.
 */
int8_t
tiku_kits_net_dhcp_start(const uint8_t *client_hw)
{
    static const uint8_t default_hw[] = TIKU_KITS_NET_DHCP_DEFAULT_HWADDR;
    static const uint8_t zero_ip[4] = {0, 0, 0, 0};
    const uint8_t *cur_ip;
    int8_t rc;

    if (dhcp_state == TIKU_KITS_NET_DHCP_STATE_DISCOVER_SENT ||
        dhcp_state == TIKU_KITS_NET_DHCP_STATE_REQUESTING ||
        dhcp_state == TIKU_KITS_NET_DHCP_STATE_RENEWING ||
        dhcp_state == TIKU_KITS_NET_DHCP_STATE_REBINDING) {
        return TIKU_KITS_NET_ERR_PARAM;
    }

    /* Save current IP and set to 0.0.0.0 for DHCP */
    cur_ip = tiku_kits_net_ipv4_get_addr();
    memcpy(saved_ip, cur_ip, 4);
    tiku_kits_net_ipv4_set_addr(zero_ip);

    /* Store client hardware address */
    if (client_hw != (void *)0) {
        memcpy(hw_addr, client_hw, 6);
    } else {
        memcpy(hw_addr, default_hw, 6);
    }

    /* Generate a transaction ID from the hardware address mixed with
     * the system clock. Without the clock mix, two identical boot
     * cycles produce identical xids — and a DHCP server with a
     * sticky cache will hand back the same lease, hiding bugs in
     * fresh-bind paths. Mixing tiku_clock_time() makes each boot
     * unique. A future interfaces/random/ surface would replace
     * this with a real TRNG. */
    xid = ((uint32_t)hw_addr[0] << 24) |
           ((uint32_t)hw_addr[1] << 16) |
           ((uint32_t)hw_addr[2] <<  8) |
           ((uint32_t)hw_addr[3]);
    xid ^= 0x44484350UL;  /* XOR with "DHCP" */
    xid ^= ((uint32_t)tiku_clock_time() * 2654435761UL);  /* Knuth hash */

    /* Clear previous lease data */
    memset(&lease, 0, sizeof(lease));
    pending_evt = TIKU_KITS_NET_DHCP_EVT_NONE;
    retries = 0;

    /* Bind client port 68 for receiving responses */
    rc = tiku_kits_net_udp_bind(TIKU_KITS_NET_DHCP_CLIENT_PORT,
                                 dhcp_recv_cb);
    if (rc != TIKU_KITS_NET_OK) {
        tiku_kits_net_ipv4_set_addr(saved_ip);
        return rc;
    }

    /* Send DHCPDISCOVER */
    rc = dhcp_send(TIKU_KITS_NET_DHCP_MSG_DISCOVER);
    if (rc != TIKU_KITS_NET_OK) {
        tiku_kits_net_udp_unbind(TIKU_KITS_NET_DHCP_CLIENT_PORT);
        tiku_kits_net_ipv4_set_addr(saved_ip);
        return rc;
    }

    dhcp_state = TIKU_KITS_NET_DHCP_STATE_DISCOVER_SENT;
    return TIKU_KITS_NET_OK;
}

/*---------------------------------------------------------------------------*/
/* POLLING                                                                   */
/*---------------------------------------------------------------------------*/

/*
 * Consumes the pending_evt flag set by the UDP receive callback.
 * If no event is pending, increments the retry counter and
 * retransmits the current message (DISCOVER or REQUEST) -- but
 * only when the SLIP receive buffer is idle, to avoid corrupting
 * a partially-received response in the half-duplex net_buf.
 * On OFFER: resets retries, sends DHCPREQUEST for the offered IP,
 * and transitions to REQUESTING.
 * On ACK: unbinds the client port, updates the system IP address
 * via ipv4_set_addr(), and transitions to BOUND.
 * On NAK or retry exhaustion: unbinds the port, restores the
 * saved IP, and transitions to ERROR.
 */

/**
 * @brief Check for pending DHCP events and drive the state machine.
 */
tiku_kits_net_dhcp_evt_t
tiku_kits_net_dhcp_poll(void)
{
    tiku_kits_net_dhcp_evt_t evt;

    evt = pending_evt;
    pending_evt = TIKU_KITS_NET_DHCP_EVT_NONE;

    if (evt == TIKU_KITS_NET_DHCP_EVT_NONE) {
        /* No event -- retransmit or timeout.
         * RFC 2131 Section 4.1: client retransmits DISCOVER if no
         * OFFER is received.  Retransmission happens on each poll until
         * MAX_RETRIES is exhausted. */
        retries++;
        if (retries >= TIKU_KITS_NET_DHCP_MAX_RETRIES) {
            tiku_kits_net_udp_unbind(TIKU_KITS_NET_DHCP_CLIENT_PORT);
            if (dhcp_state == TIKU_KITS_NET_DHCP_STATE_RENEWING ||
                dhcp_state == TIKU_KITS_NET_DHCP_STATE_REBINDING) {
                /* Keep existing lease until monotonic expiry; caller decides
                 * whether to rebind or expire. */
                dhcp_state = TIKU_KITS_NET_DHCP_STATE_BOUND;
            } else {
                tiku_kits_net_ipv4_set_addr(saved_ip);
                dhcp_state = TIKU_KITS_NET_DHCP_STATE_ERROR;
            }
            return TIKU_KITS_NET_DHCP_EVT_TIMEOUT;
        }

        /* Retransmit while waiting for a response.
         * RFC 2131 Section 4.1: client retransmits if no response.
         *
         * CRITICAL: only retransmit if the SLIP receive buffer is
         * idle (no partial frame being decoded).  dhcp_send() writes
         * to net_buf via ipv4_get_buf(), which would destroy any
         * partially-received OFFER or ACK in the shared buffer.
         * This is the key guard against the half-duplex buffer
         * conflict on constrained systems with a single net_buf. */
        if (tiku_kits_net_ipv4_rx_idle()) {
            if (dhcp_state ==
                TIKU_KITS_NET_DHCP_STATE_DISCOVER_SENT) {
                dhcp_send(TIKU_KITS_NET_DHCP_MSG_DISCOVER);
            } else if (dhcp_state ==
                       TIKU_KITS_NET_DHCP_STATE_REQUESTING) {
                dhcp_send(TIKU_KITS_NET_DHCP_MSG_REQUEST);
            } else if (dhcp_state ==
                       TIKU_KITS_NET_DHCP_STATE_RENEWING) {
                dhcp_send_ex(TIKU_KITS_NET_DHCP_MSG_REQUEST, DHCP_TX_RENEW);
            } else if (dhcp_state ==
                       TIKU_KITS_NET_DHCP_STATE_REBINDING) {
                dhcp_send_ex(TIKU_KITS_NET_DHCP_MSG_REQUEST, DHCP_TX_REBIND);
            }
        }

        return TIKU_KITS_NET_DHCP_EVT_NONE;
    }

    switch (evt) {

    case TIKU_KITS_NET_DHCP_EVT_OFFER:
        /* OFFER received -- send DHCPREQUEST for the offered IP */
        if (dhcp_state == TIKU_KITS_NET_DHCP_STATE_DISCOVER_SENT) {
            retries = 0;
            dhcp_send(TIKU_KITS_NET_DHCP_MSG_REQUEST);
            dhcp_state = TIKU_KITS_NET_DHCP_STATE_REQUESTING;
        }
        break;

    case TIKU_KITS_NET_DHCP_EVT_ACK:
        /* ACK received -- lease is active */
        tiku_kits_net_udp_unbind(TIKU_KITS_NET_DHCP_CLIENT_PORT);
        tiku_kits_net_ipv4_set_addr(lease.ip);
        tiku_kits_net_ipv4_set_netmask(lease.mask);
        tiku_kits_net_ipv4_set_gateway(lease.gateway);
        dhcp_state = TIKU_KITS_NET_DHCP_STATE_BOUND;
        break;

    case TIKU_KITS_NET_DHCP_EVT_NAK:
        /* NAK -- server rejected the request */
        tiku_kits_net_udp_unbind(TIKU_KITS_NET_DHCP_CLIENT_PORT);
        if (dhcp_state == TIKU_KITS_NET_DHCP_STATE_RENEWING ||
            dhcp_state == TIKU_KITS_NET_DHCP_STATE_REBINDING) {
            static const uint8_t zero_ip[4] = {0, 0, 0, 0};
            memset(&lease, 0, sizeof(lease));
            tiku_kits_net_ipv4_set_addr(zero_ip);
            tiku_kits_net_ipv4_set_netmask(zero_ip);
            tiku_kits_net_ipv4_set_gateway(zero_ip);
        } else {
            tiku_kits_net_ipv4_set_addr(saved_ip);
        }
        dhcp_state = TIKU_KITS_NET_DHCP_STATE_ERROR;
        break;

    default:
        break;
    }

    return evt;
}

/*---------------------------------------------------------------------------*/
/* STATE AND LEASE QUERY                                                     */
/*---------------------------------------------------------------------------*/

/**
 * @brief Return the current DHCP client state.
 *
 * IDLE = no exchange active, DISCOVER_SENT = awaiting OFFER,
 * REQUESTING = awaiting ACK, BOUND = lease active (IP assigned),
 * ERROR = exchange failed.
 */
tiku_kits_net_dhcp_state_t
tiku_kits_net_dhcp_get_state(void)
{
    return dhcp_state;
}

/*---------------------------------------------------------------------------*/

/*
 * Only valid when get_state() returns BOUND.  The lease struct
 * contains the assigned IP, subnet mask, gateway, server IP,
 * and lease duration in seconds.  Returns NULL if the client
 * is not in BOUND state.
 */

/**
 * @brief Return a pointer to the lease information.
 */
const tiku_kits_net_dhcp_lease_t *
tiku_kits_net_dhcp_get_lease(void)
{
    if (dhcp_state != TIKU_KITS_NET_DHCP_STATE_BOUND &&
        dhcp_state != TIKU_KITS_NET_DHCP_STATE_RENEWING &&
        dhcp_state != TIKU_KITS_NET_DHCP_STATE_REBINDING) {
        return (void *)0;
    }
    return &lease;
}

/*---------------------------------------------------------------------------*/
/* RENEW AND REBIND                                                          */
/*---------------------------------------------------------------------------*/

int8_t
tiku_kits_net_dhcp_renew(void)
{
    int8_t rc;

    if (dhcp_state != TIKU_KITS_NET_DHCP_STATE_BOUND) {
        return TIKU_KITS_NET_ERR_PARAM;
    }
    if ((lease.server[0] | lease.server[1] | lease.server[2] | lease.server[3]) == 0) {
        return TIKU_KITS_NET_ERR_PARAM;
    }
    if (tiku_kits_net_ipv4_get_link() == (void *)0) {
        return TIKU_KITS_NET_ERR_NOLINK;
    }

    xid = (xid == 0u) ? 0x54494B55UL : (xid + 1u);
    retries = 0;
    pending_evt = TIKU_KITS_NET_DHCP_EVT_NONE;

    rc = tiku_kits_net_udp_bind(TIKU_KITS_NET_DHCP_CLIENT_PORT, dhcp_recv_cb);
    if (rc != TIKU_KITS_NET_OK) {
        return rc;
    }

    dhcp_state = TIKU_KITS_NET_DHCP_STATE_RENEWING;
    rc = dhcp_send_ex(TIKU_KITS_NET_DHCP_MSG_REQUEST, DHCP_TX_RENEW);
    if (rc != TIKU_KITS_NET_OK) {
        tiku_kits_net_udp_unbind(TIKU_KITS_NET_DHCP_CLIENT_PORT);
        dhcp_state = TIKU_KITS_NET_DHCP_STATE_BOUND;
        return rc;
    }
    return TIKU_KITS_NET_OK;
}

int8_t
tiku_kits_net_dhcp_rebind(void)
{
    int8_t rc;

    if (dhcp_state != TIKU_KITS_NET_DHCP_STATE_BOUND &&
        dhcp_state != TIKU_KITS_NET_DHCP_STATE_RENEWING) {
        return TIKU_KITS_NET_ERR_PARAM;
    }
    if (tiku_kits_net_ipv4_get_link() == (void *)0) {
        return TIKU_KITS_NET_ERR_NOLINK;
    }

    xid = (xid == 0u) ? 0x54494B55UL : (xid + 1u);
    retries = 0;
    pending_evt = TIKU_KITS_NET_DHCP_EVT_NONE;

    tiku_kits_net_udp_unbind(TIKU_KITS_NET_DHCP_CLIENT_PORT);
    rc = tiku_kits_net_udp_bind(TIKU_KITS_NET_DHCP_CLIENT_PORT, dhcp_recv_cb);
    if (rc != TIKU_KITS_NET_OK) {
        dhcp_state = TIKU_KITS_NET_DHCP_STATE_BOUND;
        return rc;
    }

    dhcp_state = TIKU_KITS_NET_DHCP_STATE_REBINDING;
    rc = dhcp_send_ex(TIKU_KITS_NET_DHCP_MSG_REQUEST, DHCP_TX_REBIND);
    if (rc != TIKU_KITS_NET_OK) {
        tiku_kits_net_udp_unbind(TIKU_KITS_NET_DHCP_CLIENT_PORT);
        dhcp_state = TIKU_KITS_NET_DHCP_STATE_BOUND;
        return rc;
    }
    return TIKU_KITS_NET_OK;
}

/*---------------------------------------------------------------------------*/
/* RELEASE                                                                   */
/*---------------------------------------------------------------------------*/

/*
 * If currently BOUND (or renewing/rebinding), briefly re-binds the client
 * port, sends a DHCPRELEASE to the server (so it can reclaim the address),
 * and unbinds.  Resets the state to IDLE and clears pending events.
 * The system IP is NOT cleared -- the caller should set a new address or
 * call dhcp_start() for a fresh lease.
 */

/**
 * @brief Release the DHCP lease and return to IDLE.
 */
int8_t
tiku_kits_net_dhcp_release(void)
{
    if (dhcp_state == TIKU_KITS_NET_DHCP_STATE_BOUND ||
        dhcp_state == TIKU_KITS_NET_DHCP_STATE_RENEWING ||
        dhcp_state == TIKU_KITS_NET_DHCP_STATE_REBINDING) {
        /* Rebind port briefly to send the release */
        tiku_kits_net_udp_unbind(TIKU_KITS_NET_DHCP_CLIENT_PORT);
        tiku_kits_net_udp_bind(TIKU_KITS_NET_DHCP_CLIENT_PORT,
                                dhcp_recv_cb);
        dhcp_send(TIKU_KITS_NET_DHCP_MSG_RELEASE);
        tiku_kits_net_udp_unbind(TIKU_KITS_NET_DHCP_CLIENT_PORT);
    }

    dhcp_state  = TIKU_KITS_NET_DHCP_STATE_IDLE;
    pending_evt = TIKU_KITS_NET_DHCP_EVT_NONE;
    return TIKU_KITS_NET_OK;
}

/*---------------------------------------------------------------------------*/
/* DHCP PROCESS                                                              */
/*---------------------------------------------------------------------------*/

TIKU_PROCESS(tiku_kits_net_dhcp_process, "dhcp");

static struct tiku_timer dhcp_timer;

/*
 * Must be > 2.5s so that the SLIP host's serial port setup
 * (2.0s boot wait + 0.5s flush) completes before the first
 * *  DISCOVER is sent.
 */

/**
 * Boot delay before starting DHCP (seconds).
 */
#define DHCP_BOOT_DELAY_SEC  4

/** Poll interval while waiting for DHCP responses (ticks). */
#define DHCP_POLL_TICKS      (TIKU_CLOCK_SECOND)

TIKU_PROCESS_THREAD(tiku_kits_net_dhcp_process, ev, data)
{
    (void)data;

    TIKU_PROCESS_BEGIN();

    /* If nobody has already kicked off an exchange, self-start one: this is
     * the SLIP autostart path, where the net process brings the link up at
     * boot, DISCOVER would then go out with the default MAC.
     *
     * The WiFi `wifi up` path, by contrast, calls dhcp_init() + dhcp_start()
     * with the real station MAC BEFORE starting this process, so on the first
     * run the exchange is already in flight (DISCOVER_SENT) and this skips
     * straight to polling.  Re-initing here would unbind the UDP socket and
     * re-DISCOVER with the default MAC -- racing the real exchange and, on its
     * eventual timeout, reverting the IP to the saved default.  That double
     * start was the "wifi up #1 -> 0.0.0.0, #2 -> bound" flakiness. */
    if (dhcp_state != TIKU_KITS_NET_DHCP_STATE_DISCOVER_SENT &&
        dhcp_state != TIKU_KITS_NET_DHCP_STATE_REQUESTING &&
        dhcp_state != TIKU_KITS_NET_DHCP_STATE_RENEWING &&
        dhcp_state != TIKU_KITS_NET_DHCP_STATE_REBINDING) {
        /* Wait for the net process to initialise SLIP and the link */
        tiku_timer_set_event(&dhcp_timer,
                              TIKU_CLOCK_SECOND * DHCP_BOOT_DELAY_SEC);
        TIKU_PROCESS_WAIT_EVENT_UNTIL(ev == TIKU_EVENT_TIMER);

        /* Start DHCP with the default hardware address */
        tiku_kits_net_dhcp_init();
        if (tiku_kits_net_dhcp_start((void *)0) != TIKU_KITS_NET_OK) {
            TIKU_PROCESS_EXIT();
        }
    }

    /* Poll until BOUND or ERROR */
    while (dhcp_state == TIKU_KITS_NET_DHCP_STATE_DISCOVER_SENT ||
           dhcp_state == TIKU_KITS_NET_DHCP_STATE_REQUESTING ||
           dhcp_state == TIKU_KITS_NET_DHCP_STATE_RENEWING ||
           dhcp_state == TIKU_KITS_NET_DHCP_STATE_REBINDING) {

        tiku_timer_set_event(&dhcp_timer, DHCP_POLL_TICKS);
        TIKU_PROCESS_WAIT_EVENT_UNTIL(ev == TIKU_EVENT_TIMER);

        tiku_kits_net_dhcp_poll();
    }

    TIKU_PROCESS_END();
}
