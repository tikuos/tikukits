/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_net_wifi.c - WiFi link backend for tikukits/net
 *
 * Adapter between the kit's `tiku_kits_net_link_t` contract and the radio's
 * frames through tiku_wireless (`tiku_wireless_tx_eth`, `_set_rx`), whichever
 * driver supplies them.  See the header for the full RESPONSIBILITIES list.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*---------------------------------------------------------------------------*/
/* INCLUDES                                                                  */
/*---------------------------------------------------------------------------*/

#include "tiku_kits_net_wifi.h"
#include "../ipv4/tiku_kits_net_ipv4.h"
#if TIKU_DRV_WIFI_IPC_ENABLE
#include <interfaces/wireless/tiku_wireless_ap.h>
#include "../ipv4/tiku_kits_net_dhcps.h"
#include "tiku_kits_net_router.h"

#endif
#include "../ipv4/tiku_kits_net_dhcp.h"   /* lease: gw + netmask for next-hop */
#include <interfaces/wireless/tiku_wireless.h>
#include "../ipv4/tiku_kits_net_tcp.h"
#include <string.h>
#include <kernel/timers/tiku_timer.h>
#if TIKU_DRV_WIFI_IPC_ENABLE
static uint8_t ap_router, router_lease_started;
static tiku_clock_time_t router_lease_until;
#endif

/*---------------------------------------------------------------------------*/
/* CONSTANTS                                                                 */
/*---------------------------------------------------------------------------*/

#define ETH_HDR_LEN          14U
#define ETHERTYPE_IPV4   0x0800U
#define ETHERTYPE_ARP    0x0806U

#define ARP_OP_REQUEST   0x0001U
#define ARP_OP_REPLY     0x0002U

/* ARP request/reply frame size: 14 EthII + 28 ARP body = 42 bytes.
 * The chip pads to the 64-byte 802.3 minimum on the air, so no
 * pre-padding is needed here (the radio ships exactly what it is
 * given).  */
#define ARP_FRAME_BYTES  42U

/* Single staging frame between the driver RX callback (runner ctx)
 * and the kit's poll_rx (net-proc ctx). Sized to hold any v4 frame
 * the kit will produce. A radio delivers up to 1514 B; this caps at the
 * kit's MTU so the kit's buf_size on poll_rx is enough. */
#define RX_STAGE_BYTES       TIKU_KITS_NET_MTU
#if defined(PLATFORM_ESP32P4) && (TIKU_DRV_WIFI_IPC_ENABLE + 0)
#define WIFI_STAGE __attribute__((section(".p4.ipc"),aligned(64)))
#else
#define WIFI_STAGE
#endif

/*---------------------------------------------------------------------------*/
/* RX staging buffer                                                         */
/*---------------------------------------------------------------------------*/
/*
 * Single-slot pipe: the driver callback writes one frame at a time,
 * the kit polls and consumes it. Capacity-of-one is sufficient
 * because the kit's net process serialises RX/process/TX. A backlog
 * shows up as `rx_dropped++` so it's observable.
 */
static uint8_t  rx_stage[RX_STAGE_BYTES] WIFI_STAGE;
static uint16_t rx_stage_len;       /* 0 = empty */
static uint32_t rx_dropped_full;    /* slot full when new frame arrived */
static uint32_t rx_dropped_other;   /* non-v4 / malformed             */
static uint32_t rx_delivered;       /* slots successfully drained     */

/*---------------------------------------------------------------------------*/
/* Passive ARP cache                                                         */
/*---------------------------------------------------------------------------*/
/*
 * Every IPv4 frame carries (sender_ip, sender_mac). Cache that pair
 * implicitly so unicast TX can resolve dst_ip -> dst_mac without
 * sending an ARP request first. Replies to incoming traffic always
 * find a hit because the destination IS the previous sender. Full
 * outbound-first ARP discovery (a gateway never heard from)
 * stays on the 5.A.1 list.
 */
#define ARP_CACHE_SIZE 4

typedef struct {
    uint8_t ip[4];
    uint8_t mac[6];
    uint8_t used;
} arp_entry_t;

static arp_entry_t arp_cache[ARP_CACHE_SIZE];
static uint8_t     arp_cache_next;

/*
 * One packet waiting for its next hop's MAC: a send that misses the cache
 * asks the LAN and keeps the packet here, and the reply's arrival sends it.
 * A newer miss replaces it -- lwIP keeps one per pending entry likewise.
 */
#if TIKU_DRV_WIFI_IPC_ENABLE
#define WIFI_TX_MTU TIKU_ROUTER_MTU
#else
#define WIFI_TX_MTU TIKU_KITS_NET_MTU
#endif
static uint8_t  arp_wait_pkt[WIFI_TX_MTU] WIFI_STAGE;
static uint16_t arp_wait_len;              /* 0 = nothing waiting */
static uint8_t  arp_wait_hop[4];

/**
 * @brief Insert or refresh an (ip, mac) pair in the ARP cache
 *
 * Linear scan over the 4-entry cache; if the IP already has a slot,
 * the MAC is updated in-place. Otherwise the next round-robin slot
 * is overwritten and the cursor advances.
 *
 * @param ip    4-byte IPv4 address (network order)
 * @param mac   6-byte Ethernet address
 */
static void
arp_cache_learn(const uint8_t ip[4], const uint8_t mac[6])
{
    uint8_t i, j;
    for (i = 0U; i < ARP_CACHE_SIZE; ++i) {
        if (arp_cache[i].used
            && arp_cache[i].ip[0] == ip[0] && arp_cache[i].ip[1] == ip[1]
            && arp_cache[i].ip[2] == ip[2] && arp_cache[i].ip[3] == ip[3]) {
            for (j = 0U; j < 6U; ++j) arp_cache[i].mac[j] = mac[j];
            return;
        }
    }
    arp_cache[arp_cache_next].used = 1U;
    for (j = 0U; j < 4U; ++j) arp_cache[arp_cache_next].ip[j]  = ip[j];
    for (j = 0U; j < 6U; ++j) arp_cache[arp_cache_next].mac[j] = mac[j];
    arp_cache_next = (uint8_t)((arp_cache_next + 1U) % ARP_CACHE_SIZE);
}

/**
 * @brief Look up the MAC for an IPv4 destination in the ARP cache
 *
 * Linear scan over the 4-entry cache. On hit, the cached MAC is
 * copied into mac_out.
 *
 * @param ip       4-byte IPv4 destination to resolve
 * @param mac_out  6-byte buffer that receives the cached MAC on hit
 * @return 1 if the address was found (mac_out populated), 0 on miss
 */
static int
arp_cache_lookup(const uint8_t ip[4], uint8_t mac_out[6])
{
    uint8_t i, j;
    for (i = 0U; i < ARP_CACHE_SIZE; ++i) {
        if (arp_cache[i].used
            && arp_cache[i].ip[0] == ip[0] && arp_cache[i].ip[1] == ip[1]
            && arp_cache[i].ip[2] == ip[2] && arp_cache[i].ip[3] == ip[3]) {
            for (j = 0U; j < 6U; ++j) mac_out[j] = arp_cache[i].mac[j];
            return 1;
        }
    }
    return 0;
}

/*---------------------------------------------------------------------------*/
/* Helpers                                                                   */
/*---------------------------------------------------------------------------*/

/**
 * @brief Write a 14-byte Ethernet II header at the start of `out`
 *
 * Layout: dst (6) + src (6) + etype big-endian (2). Caller is
 * responsible for ensuring `out` has at least ETH_HDR_LEN bytes.
 *
 * @param out    Destination buffer (>= 14 bytes)
 * @param dst    Destination MAC (6 bytes)
 * @param src    Source MAC (6 bytes)
 * @param etype  Ethertype in host byte order
 * @return Number of bytes written (always 14)
 */
static uint16_t
eth_hdr_build(uint8_t *out, const uint8_t dst[6], const uint8_t src[6],
              uint16_t etype)
{
    uint8_t i;
    for (i = 0U; i < 6U; ++i) out[i]      = dst[i];
    for (i = 0U; i < 6U; ++i) out[6U + i] = src[i];
    out[12] = (uint8_t)((etype >> 8) & 0xFFU);
    out[13] = (uint8_t)( etype       & 0xFFU);
    return ETH_HDR_LEN;
}

/**
 * @brief Test whether an IPv4 destination requires a broadcast MAC
 *
 * Returns true for 255.255.255.255 (limited broadcast) and for
 * 224.0.0.0/4 (multicast). v1 also forces broadcast for any dst
 * whose host bits are all-1, the subnet mask being unknown.
 *
 * @param ipv4_pkt  4-byte IPv4 destination address
 * @return 1 if a broadcast/multicast MAC should be used, 0 otherwise
 */
static int
ipv4_dst_is_broadcast(const uint8_t ipv4_pkt[4])
{
    if (ipv4_pkt[0] == 0xFFU && ipv4_pkt[1] == 0xFFU
        && ipv4_pkt[2] == 0xFFU && ipv4_pkt[3] == 0xFFU) return 1;
    if ((ipv4_pkt[0] & 0xF0U) == 0xE0U) return 1;  /* 224.0.0.0/4 */
    return 0;
}

/*
 * Tells `requester` that `our_ip` is reachable at `our_mac`. The
 * resulting frame is 42 bytes: 14-byte EthII header + 28-byte ARP
 * body (htype Eth, ptype IPv4, hlen 6, plen 4, op REPLY, then
 * sender/target MAC+IP pairs).
 */

/**
 * @brief Build a complete ARP reply frame
 *
 * @param out            Destination buffer (>= ARP_FRAME_BYTES)
 * @param our_mac        MAC address to send as the reply's sender
 * @param our_ip         IPv4 address to send as the reply's sender
 * @param requester_mac  MAC of the host that issued the ARP request
 * @param requester_ip   IPv4 of the host that issued the ARP request
 * @return Number of bytes written (always 42)
 */
static uint16_t
arp_reply_build(uint8_t *out,
                const uint8_t our_mac[6],
                const uint8_t our_ip[4],
                const uint8_t requester_mac[6],
                const uint8_t requester_ip[4])
{
    uint8_t  i;
    uint16_t n = eth_hdr_build(out, requester_mac, our_mac, ETHERTYPE_ARP);
    out[n + 0]  = 0x00U; out[n + 1]  = 0x01U;            /* htype Eth */
    out[n + 2]  = 0x08U; out[n + 3]  = 0x00U;            /* ptype IPv4*/
    out[n + 4]  = 0x06U;                                 /* hlen 6    */
    out[n + 5]  = 0x04U;                                 /* plen 4    */
    out[n + 6]  = (uint8_t)(ARP_OP_REPLY >> 8);
    out[n + 7]  = (uint8_t)(ARP_OP_REPLY & 0xFFU);
    for (i = 0U; i < 6U; ++i) out[n + 8U  + i] = our_mac[i];
    for (i = 0U; i < 4U; ++i) out[n + 14U + i] = our_ip[i];
    for (i = 0U; i < 6U; ++i) out[n + 18U + i] = requester_mac[i];
    for (i = 0U; i < 4U; ++i) out[n + 24U + i] = requester_ip[i];
    return (uint16_t)(n + 28U);
}

/*
 * Validates that the frame is a well-formed IPv4-over-Ethernet ARP
 * request (htype=1, ptype=0x0800, hlen=6, plen=4) and that the
 * target IP matches the kit's configured address; if so, sends an
 * ARP reply via tiku_wireless_tx_eth. Non-request opcodes and requests
 * targeting other hosts are ignored — the AP forwards ARPs broadcast,
 * so seeing one for someone else is expected.
 */

/**
 * @brief Parse an incoming ARP frame and answer if it targets this host
 *
 * @param frame  Pointer to the start of the EthII frame
 * @param len    Total length of the frame in bytes
 * @return 1 if an ARP request was answered, 0 otherwise (caller may
 * treat as dropped)
 */
static int
arp_handle_in(const uint8_t *frame, uint16_t len)
{
    const uint8_t *body;
    uint16_t       op;
    const uint8_t *kit_ip;
    uint8_t        i;
    uint8_t        reply[ARP_FRAME_BYTES];
    tiku_wireless_status_t st;

    if (len < ARP_FRAME_BYTES) return 0;
    body = frame + ETH_HDR_LEN;

    /* htype=1, ptype=0x0800, hlen=6, plen=4 — anything else, drop. */
    if (body[0] != 0x00U || body[1] != 0x01U
        || body[2] != 0x08U || body[3] != 0x00U
        || body[4] != 0x06U || body[5] != 0x04U) {
        return 0;
    }
    op = (uint16_t)((body[6] << 8) | body[7]);
    if (op != ARP_OP_REQUEST) return 0;

    /* Target IP is at body+24..27. Compare against the kit's configured
     * address; if no match, ignore (the AP forwards ARPs broadcast). */
    kit_ip = tiku_kits_net_ipv4_get_addr();
    if (kit_ip == (const uint8_t *)0) return 0;
    for (i = 0U; i < 4U; ++i) {
        if (body[24U + i] != kit_ip[i]) return 0;
    }

    if (tiku_wireless_status(&st) != 0 || st.up == 0U) return 0;

    /* requester_mac = body[8..13], requester_ip = body[14..17] */
    (void)arp_reply_build(reply, st.mac, kit_ip,
                          &body[8], &body[14]);
    (void)tiku_wireless_tx_eth(reply, ARP_FRAME_BYTES);
    return 1;
}

/*
 * Outbound-first discovery (the 5.A.1 piece): when a unicast send misses the
 * passive cache, ask the LAN for the peer's MAC. The reply is learned by
 * wifi_rx_cb's arp_cache_learn, so the caller's retry resolves. Sender = the
 * local MAC + DHCP-assigned IP, so the peer learns this host and can reply.
 */

/**
 * @brief Broadcast an ARP request ("who has @p target_ip?").
 */
static void
arp_request_send(const uint8_t target_ip[4])
{
    uint8_t        frame[ARP_FRAME_BYTES];
    uint8_t        bcast[6];
    const uint8_t *our_ip;
    uint16_t       n;
    uint8_t        i;
    tiku_wireless_status_t st;

    our_ip = tiku_kits_net_ipv4_get_addr();
    if (our_ip == (const uint8_t *)0) return;
    if (tiku_wireless_status(&st) != 0 || st.up == 0U) return;

    for (i = 0U; i < 6U; ++i) bcast[i] = 0xFFU;
    n = eth_hdr_build(frame, bcast, st.mac, ETHERTYPE_ARP);
    frame[n + 0] = 0x00U; frame[n + 1] = 0x01U;            /* htype Eth  */
    frame[n + 2] = 0x08U; frame[n + 3] = 0x00U;            /* ptype IPv4 */
    frame[n + 4] = 0x06U;                                  /* hlen 6     */
    frame[n + 5] = 0x04U;                                  /* plen 4     */
    frame[n + 6] = (uint8_t)(ARP_OP_REQUEST >> 8);
    frame[n + 7] = (uint8_t)(ARP_OP_REQUEST & 0xFFU);
    for (i = 0U; i < 6U; ++i) frame[n + 8U  + i] = st.mac[i];     /* sender MAC */
    for (i = 0U; i < 4U; ++i) frame[n + 14U + i] = our_ip[i];     /* sender IP  */
    for (i = 0U; i < 6U; ++i) frame[n + 18U + i] = 0x00U;         /* target MAC */
    for (i = 0U; i < 4U; ++i) frame[n + 24U + i] = target_ip[i];  /* target IP  */
    (void)tiku_wireless_tx_eth(frame, ARP_FRAME_BYTES);
}

static int8_t wifi_send(const uint8_t *pkt, uint16_t len);

/**
 * @brief An ARP reply has taught the cache @p ip's MAC: send the packet
 *        that waited for it, if any.
 */
static void
arp_wait_flush(const uint8_t ip[4])
{
    uint16_t len = arp_wait_len;

    if (len == 0U || ip[0] != arp_wait_hop[0] || ip[1] != arp_wait_hop[1]
        || ip[2] != arp_wait_hop[2] || ip[3] != arp_wait_hop[3]) {
        return;
    }
    arp_wait_len = 0U;
    (void)wifi_send(arp_wait_pkt, len);
}

/*---------------------------------------------------------------------------*/
/* The radio's receiver -- runs in the kernel thread (the driver's runner).  */
/*---------------------------------------------------------------------------*/

/*
 * Strips the EthII header, learns sender (ip, mac) pairs into the
 * passive ARP cache, answers ARP requests targeting us, and stages a
 * single IPv4 packet for the kit's poll_rx to consume. ARP and
 * non-IPv4 ethertypes are handled (or counted as dropped) inline; an
 * IPv4 frame that arrives while the staging slot is already full
 * bumps rx_dropped_full so backlog is observable.
 */

/**
 * @brief The radio's RX callback (kernel thread, the driver's runner)
 *
 * @param frame  Pointer to the start of the EthII frame
 * @param len    Total length of the frame in bytes
 * @param ctx    Opaque callback context (unused)
 */
static void
wifi_rx_cb(const uint8_t *frame, uint16_t len, void *ctx)
{
    uint16_t etype;
    (void)ctx;

    if (len < ETH_HDR_LEN) {
        rx_dropped_other += 1U;
        return;
    }
    etype = (uint16_t)((frame[12] << 8) | frame[13]);

    if (etype == ETHERTYPE_ARP) {
        /* Learn from any ARP traffic seen (request OR reply) — the
         * ARP body carries sender_mac + sender_ip at body[8..17]. */
        if (len >= ETH_HDR_LEN + 28U) {
            const uint8_t *body = frame + ETH_HDR_LEN;
            arp_cache_learn(&body[14], &body[8]);
            arp_wait_flush(&body[14]);
        }
        /* Reply if it is "who has <local IP>". Otherwise just leave the
         * cached MAC in place. */
        (void)arp_handle_in(frame, len);
        return;
    }

    if (etype != ETHERTYPE_IPV4) {
        rx_dropped_other += 1U;
        return;
    }

    {
        uint16_t ip_len = (uint16_t)(len - ETH_HDR_LEN);
        uint16_t i;

        if (ip_len > RX_STAGE_BYTES) {
            rx_dropped_other += 1U;
            return;
        }

        /* Passive ARP learn: IPv4 header has sender IP at offset 12
         * (12..15) within the IP packet; Ethernet src MAC is at
         * frame[6..11]. */
        if (ip_len >= 20U) {
            arp_cache_learn(frame + ETH_HDR_LEN + 12U,
                            frame + 6U);
        }

        /* Copy out of the const, borrowed frame into mutable scratch, then push
         * straight into the IP stack (ipv4_input may rewrite the buffer in
         * place). Done here in the runner's RX callback -- exactly like the ARP
         * reply above -- so RX works with NO poll loop draining a stage: the
         * shell+net build owns RX in the shell and never runs the net process's
         * active_link->poll_rx() loop. The standalone net app is unaffected
         * (its poll_rx() simply finds the stage empty). */
        for (i = 0U; i < ip_len; ++i) {
            rx_stage[i] = frame[ETH_HDR_LEN + i];
        }
        rx_delivered += 1U;
        tiku_kits_net_ipv4_input(rx_stage, ip_len);
    }
}

#if TIKU_DRV_WIFI_IPC_ENABLE
/** @brief Keep AP traffic outside the station IPv4 and ARP state. */
static void wifi_rx_interface(uint8_t interface, const uint8_t *frame, uint16_t len, void *ctx)
{
    if (tiku_wireless_is_dual()) {
        if (tiku_kits_net_router_input(interface, frame, len) || interface) return;
    }
    wifi_rx_cb(frame, len, ctx);
}
/** @brief Send a translated packet through station next-hop resolution. */
static int router_station(const uint8_t *ip, uint16_t n, void *ctx)
{ (void)ctx; return wifi_send(ip, n); }
/** @brief Send an AP Ethernet frame with its interface identity. */
static int router_ap(const uint8_t *frame, uint16_t n, void *ctx)
{ (void)ctx; return tiku_wireless_tx_if(TIKU_WIRELESS_IF_AP, frame, n); }
#endif

/*---------------------------------------------------------------------------*/
/* tiku_kits_net_link_t implementation                                       */
/*---------------------------------------------------------------------------*/

/*
 * Prepends an EthII header (broadcast MAC for limited-broadcast /
 * multicast destinations, otherwise the cached MAC from the passive
 * ARP cache) and ships the result via tiku_wireless_tx_eth. For v1, unicast
 * peers never heard from fail with NOLINK until outbound-
 * first ARP discovery lands in 5.A.1.
 */

/**
 * @brief `tiku_kits_net_link_t.send` impl — outbound IPv4 packet
 *
 * @param pkt  IPv4 packet (>= 20 bytes; dst at bytes 16..19)
 * @param len  Length of the IPv4 packet in bytes
 * @return TIKU_KITS_NET_OK on success, otherwise a TIKU_KITS_NET_ERR_*
 * code mapped from the underlying driver result
 */
static int8_t
wifi_send(const uint8_t *pkt, uint16_t len)
{
    tiku_wireless_status_t st;
    uint8_t   eth[ETH_HDR_LEN + WIFI_TX_MTU];
    uint8_t   dst[6];
    uint16_t  i, total;
    int       rc;

    if (pkt == (const uint8_t *)0 || len < 20U) {
        return TIKU_KITS_NET_ERR_PARAM;
    }
    if ((uint32_t)len + ETH_HDR_LEN > sizeof eth) {
        return TIKU_KITS_NET_ERR_OVERFLOW;
    }
    if (tiku_wireless_status(&st) != 0 || st.up == 0U) {
        return TIKU_KITS_NET_ERR_NOLINK;
    }

    /* Destination MAC selection: IP dst at bytes 16..19 of an IPv4
     * packet. Broadcast/multicast -> broadcast MAC. Unicast hits
     * the passive ARP cache populated by wifi_rx_cb; cache miss
     * still returns NOLINK (outbound-first ARP discovery is the
     * remaining 5.A.1 piece). */
    if (ipv4_dst_is_broadcast(&pkt[16])) {
        for (i = 0U; i < 6U; ++i) dst[i] = 0xFFU;
    } else {
        /* Next-hop selection: an on-subnet dst is reached directly; an
         * off-subnet dst is reached via the effective default gateway.
         * Prefer the IPv4 effective route tuple (populated on static apply
         * or DHCP bind), falling back to any active DHCP lease. */
        const uint8_t *nexthop = &pkt[16];
        const uint8_t *our = tiku_kits_net_ipv4_get_addr();
        const uint8_t *mask = tiku_kits_net_ipv4_get_netmask();
        const uint8_t *gw = tiku_kits_net_ipv4_get_gateway();
        uint8_t has_mask = (uint8_t)(mask != (const uint8_t *)0 &&
                                     (mask[0] | mask[1] | mask[2] | mask[3]) != 0u);
        uint8_t has_gw = (uint8_t)(gw != (const uint8_t *)0 &&
                                   (gw[0] | gw[1] | gw[2] | gw[3]) != 0u);
        if (!has_mask) {
            const tiku_kits_net_dhcp_lease_t *lease = tiku_kits_net_dhcp_get_lease();
            if (lease != (const tiku_kits_net_dhcp_lease_t *)0) {
                mask = lease->mask;
                gw = lease->gateway;
                has_mask = (uint8_t)((mask[0] | mask[1] | mask[2] | mask[3]) != 0u);
                has_gw = (uint8_t)((gw[0] | gw[1] | gw[2] | gw[3]) != 0u);
            }
        }
        if (has_mask && has_gw && our != (const uint8_t *)0 &&
            !tiku_kits_net_ipv4_same_subnet(&pkt[16], our, mask)) {
            nexthop = gw;
        }
        if (arp_cache_lookup(nexthop, dst)) {
            /* dst now holds the cached MAC for the next hop. */
        } else {
            /* Cache miss: ARP the next hop and keep this packet until the
             * reply lands (wifi_rx_cb sends it then). */
            if (len <= sizeof arp_wait_pkt) {
                for (i = 0U; i < len; ++i) arp_wait_pkt[i] = pkt[i];
                for (i = 0U; i < 4U; ++i) arp_wait_hop[i] = nexthop[i];
                arp_wait_len = len;
            }
            arp_request_send(nexthop);
            return TIKU_KITS_NET_OK;
        }
    }

    (void)eth_hdr_build(eth, dst, st.mac, ETHERTYPE_IPV4);
    for (i = 0U; i < len; ++i) eth[ETH_HDR_LEN + i] = pkt[i];
    total = (uint16_t)(ETH_HDR_LEN + len);

    rc = tiku_wireless_tx_eth(eth, total);
    if (rc == TIKU_DRV_OK)            return TIKU_KITS_NET_OK;
    if (rc == TIKU_DRV_ERR_INVALID)   return TIKU_KITS_NET_ERR_PARAM;
    if (rc == TIKU_DRV_ERR_TIMEOUT)   return TIKU_KITS_NET_ERR_TIMEOUT;
    return TIKU_KITS_NET_ERR_NOLINK;
}

/*
 * Copies any staged IP packet into the caller's buffer. The kit calls
 * this in a loop until it returns 0, so single-slot staging is fine —
 * backlog is just deferred to the next poll (with the cost of a drop
 * counter for slot-full events). A caller buffer that's too small is
 * also reported as zero-frame so corrupt delivery is avoided.
 */

/**
 * @brief `tiku_kits_net_link_t.poll_rx` impl — drain the staging slot
 *
 * @param buf       Destination buffer for the staged IP packet
 * @param buf_size  Capacity of `buf` in bytes
 * @param pos       Out: length of the delivered frame in bytes
 * @return 1 if a frame was delivered, 0 otherwise (empty slot, bad
 * arguments, or oversized frame dropped)
 */
static uint8_t
wifi_poll_rx(uint8_t *buf, uint16_t buf_size, uint16_t *pos)
{
    uint16_t n, i;
    if (buf == (uint8_t *)0 || pos == (uint16_t *)0) return 0U;
    if (rx_stage_len == 0U) return 0U;

    n = rx_stage_len;
    if (n > buf_size) {
        /* Caller buffer too small — drop the frame to keep the slot
         * unblocked; signal as zero-frame to avoid corrupt delivery. */
        rx_stage_len = 0U;
        rx_dropped_other += 1U;
        return 0U;
    }
    for (i = 0U; i < n; ++i) buf[i] = rx_stage[i];
    *pos = n;
    rx_stage_len = 0U;
    rx_delivered += 1U;
    return 1U;
}

/*---------------------------------------------------------------------------*/
/* Public                                                                    */
/*---------------------------------------------------------------------------*/

void tiku_kits_net_wifi_reset(void)
{
    static const uint8_t zero[4] = {0};
#if TIKU_DRV_WIFI_IPC_ENABLE
    router_lease_started = 0;
    if (tiku_wireless_is_dual() && ap_router) tiku_kits_net_router_uplink(NULL, NULL);
    else { tiku_kits_net_router_stop(); tiku_kits_net_dhcps_stop(); ap_router = 0; }
#endif
    rx_stage_len = arp_wait_len = 0;
    memset(arp_cache, 0, sizeof arp_cache);
    arp_cache_next = 0;
#if TIKU_KITS_NET_DHCP_ENABLE
    tiku_process_exit(&tiku_kits_net_dhcp_process);
    tiku_kits_net_dhcp_init();
#endif
    tiku_kits_net_ipv4_set_addr(zero);
    tiku_kits_net_ipv4_set_netmask(zero);
    tiku_kits_net_ipv4_set_gateway(zero);
#if TIKU_KITS_NET_TCP_ENABLE
    tiku_kits_net_tcp_link_down();
#endif
}

void tiku_kits_net_wifi_periodic(void)
{
#if TIKU_KITS_NET_TCP_ENABLE
    static tiku_clock_time_t last;
    tiku_clock_time_t now = tiku_clock_time();
    if ((tiku_clock_time_t)(now - last) >= TIKU_CLOCK_SECOND / 8) {
        last = now;
        tiku_kits_net_tcp_periodic();
    }
#endif
}

#if TIKU_DRV_WIFI_IPC_ENABLE
static struct tiku_timer wifi_timer;
TIKU_PROCESS(wifi_link_process, "Wi-Fi link");
static uint8_t wifi_reconnect;
TIKU_PROCESS_THREAD(wifi_link_process, ev, data)
{
    (void)data;
    TIKU_PROCESS_BEGIN();
    wifi_reconnect = 1;
#if TIKU_KITS_NET_TCP_ENABLE
    tiku_kits_net_tcp_init();
#endif
    for (;;) {
        tiku_timer_set_event(&wifi_timer, TIKU_CLOCK_SECOND / 8);
        TIKU_PROCESS_WAIT_EVENT();
        if (tiku_kits_net_ipv4_get_link() != &tiku_kits_net_wifi_link) {
            wifi_reconnect = 0;
            continue;
        }
        tiku_kits_net_wifi_periodic();
        {
            tiku_wireless_ap_status_t ap;
            uint8_t dual = tiku_wireless_is_dual();
            tiku_wireless_status_t status;
            const tiku_kits_net_dhcp_lease_t *lease = tiku_kits_net_dhcp_get_lease();
            if (!dual || tiku_wireless_status(&status) ||
                status.link_state != TIKU_WIRELESS_LINK_JOINED) lease = NULL;
            if (lease) {
                if (!router_lease_started) {
                    uint32_t seconds = lease->lease_sec ? lease->lease_sec : 60;
                    uint32_t maximum = UINT32_MAX / 2 / TIKU_CLOCK_SECOND;
                    if (seconds > maximum) seconds = maximum;
                    router_lease_until = tiku_clock_time() + seconds * TIKU_CLOCK_SECOND;
                    router_lease_started = 1;
                }
                if (!TIKU_CLOCK_LT(tiku_clock_time(), router_lease_until)) {
                    tiku_kits_net_wifi_reset(); wifi_reconnect = 1; lease = NULL;
                }
            } else router_lease_started = 0;
            if (!tiku_wireless_ap_status(&ap) && ap.active) {
                if (!dual) {
                    if (ap_router) { tiku_kits_net_router_stop(); ap_router = 0; }
                    if (!tiku_kits_net_dhcps_start()) tiku_kits_net_dhcps_poll();
                    wifi_reconnect = 0;
                    continue;
                }
                if (!ap_router) {
                    uint8_t mac[6];
                    tiku_kits_net_dhcps_stop();
                    if (!tiku_wireless_ap_mac(mac) &&
                        !tiku_kits_net_router_start(mac, router_station, router_ap, NULL)) ap_router = 1;
                }
                tiku_kits_net_router_uplink(lease ? lease->ip : NULL, lease ? lease->dns : NULL);
                tiku_kits_net_router_poll();
            } else if (ap_router) { tiku_kits_net_router_stop(); ap_router = 0; }
        }
        if (ev == TIKU_WIRELESS_EVT_LINK_DOWN) {
            tiku_kits_net_wifi_reset();
            wifi_reconnect = 1;
        }
#if TIKU_KITS_NET_DHCP_ENABLE
        if (wifi_reconnect) {
            tiku_wireless_status_t status;
            if (!tiku_wireless_status(&status) && status.link_state == TIKU_WIRELESS_LINK_JOINED &&
                !tiku_kits_net_dhcp_start(status.mac)) {
                tiku_process_start(&tiku_kits_net_dhcp_process, NULL);
                wifi_reconnect = 0;
            }
        }
#endif
    }
    TIKU_PROCESS_END();
}
#endif

const tiku_kits_net_link_t tiku_kits_net_wifi_link = {
    .send    = wifi_send,
    .poll_rx = wifi_poll_rx,
    .name    = "WiFi"
};

/*
 * Clears the RX staging slot and drop counters, registers the RX
 * callback with the radio driver, and installs this link with the IPv4
 * kit via tiku_kits_net_ipv4_set_link so outbound packets flow
 * through wifi_send.
 */

/**
 * @brief Initialise the WiFi link adapter
 *
 * @return TIKU_KITS_NET_OK on success, TIKU_KITS_NET_ERR_NOLINK if
 * the driver rejected the callback registration
 */
int8_t
tiku_kits_net_wifi_init(void)
{
    int rc;

#if TIKU_DRV_WIFI_IPC_ENABLE
    if (!wifi_link_process.is_running) tiku_process_start(&wifi_link_process, NULL);
#endif
    rx_stage_len      = 0U;
    arp_wait_len      = 0U;
    rx_dropped_full   = 0UL;
    rx_dropped_other  = 0UL;
    rx_delivered      = 0UL;

#if TIKU_DRV_WIFI_IPC_ENABLE
    rc = tiku_wireless_set_rx_if(wifi_rx_interface, NULL);
#else
    rc = tiku_wireless_set_rx(wifi_rx_cb, (void *)0);
#endif
    if (rc != TIKU_DRV_OK) return TIKU_KITS_NET_ERR_NOLINK;

    tiku_kits_net_ipv4_set_link(&tiku_kits_net_wifi_link);
    return TIKU_KITS_NET_OK;
}
