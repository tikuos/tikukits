/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_kits_net_dns.c - DNS stub resolver implementation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Implements a lightweight DNS stub resolver (A records only) over
 * UDP.  Uses the same poll-based architecture as the NTP client:
 * the UDP receive callback copies the response into a FRAM-backed
 * buffer and sets a flag, and dns_poll() parses the response from
 * application context.
 *
 * A 2-entry cache with TTL-based expiry and lowest-remaining-TTL
 * eviction avoids redundant queries for recently resolved hostnames.
 *
 * Memory footprint: ~60 bytes static SRAM + ~170 bytes FRAM.
 */

#include "tiku_kits_net_dns.h"
#include "tiku_kits_net_udp.h"
#if defined(TIKU_KITS_NET_DHCP_ENABLE) && TIKU_KITS_NET_DHCP_ENABLE
#include "tiku_kits_net_dhcp.h"   /* lease-provided resolver */
#endif
#include "tiku_kits_net_ipv4.h"
#include <tikukits/net/tiku_kits_net.h>
#include <kernel/timers/tiku_clock.h>
#if defined(PLATFORM_MSP430)
#include <arch/msp430/tiku_timer_arch.h>
#elif defined(PLATFORM_RP2350)
#include <arch/arm-rp2350/tiku_timer_arch.h>
#elif defined(PLATFORM_AMBIQ)
#include <arch/ambiq/tiku_timer_arch.h>
#elif defined(PLATFORM_NORDIC)
#include <arch/nordic/tiku_timer_arch.h>
#elif defined(PLATFORM_RA8P1)
#include <arch/ra8p1/tiku_timer_arch.h>
#elif defined(PLATFORM_ESP32C61)
#include <arch/esp32c61/tiku_timer_arch.h>
#elif defined(PLATFORM_ESP32C5)
#include <arch/esp32c5/tiku_timer_arch.h>
#elif defined(PLATFORM_ESP32P4)
#include <arch/esp32p4/tiku_timer_arch.h>
#elif defined(PLATFORM_ESP32S31)
#include <arch/esp32s31/tiku_timer_arch.h>
#elif defined(TIKU_TEST_HOST)
/* Host unit tests supply mocked clock symbols without arch headers. */
#else
#error "tikukits/net/ipv4/dns: unsupported platform"
#endif
#include <kernel/memory/tiku_mem.h>
#include <string.h>

/* Seeds the transaction id where the build links a TRNG; MSP430 and RA8P1
 * link theirs only with the crypto kit. */
#if defined(PLATFORM_AMBIQ)
#include <arch/ambiq/tiku_trng_arch.h>
#elif defined(PLATFORM_NORDIC)
#include <arch/nordic/tiku_trng_arch.h>
#elif defined(PLATFORM_RP2350)
#include <arch/arm-rp2350/tiku_trng_arch.h>
#elif defined(PLATFORM_ESP32C61)
#include <arch/esp32c61/tiku_trng_arch.h>
#elif defined(PLATFORM_ESP32S31)
#include <arch/esp32s31/tiku_trng_arch.h>
#elif defined(PLATFORM_RA8P1) && defined(TIKU_KIT_CRYPTO_ENABLE) && \
      TIKU_KIT_CRYPTO_ENABLE
#include <arch/ra8p1/tiku_trng_arch.h>
#elif defined(PLATFORM_MSP430) && defined(TIKU_KIT_CRYPTO_ENABLE) && \
      TIKU_KIT_CRYPTO_ENABLE
#include <arch/msp430/tiku_trng_arch.h>
#endif

/*---------------------------------------------------------------------------*/
/* INTERNAL STATE (SRAM)                                                     */
/*---------------------------------------------------------------------------*/

/** Current resolver state. */
static tiku_kits_net_dns_state_t dns_state;

/* Boot-session policy, separate from the resolver's per-query server. */
static uint8_t dns_default_override[4];
static uint8_t dns_default_override_set;

/** Configured DNS server address (4 bytes, network order). */
static uint8_t dns_server[4];

/** Non-zero once dns_set_server() has been called. */
static uint8_t dns_server_set;

/** Transaction ID for the current query. */
static uint16_t dns_txn_id;

/** Transaction-id generator; zero until the first query of the boot. */
static uint16_t dns_id_state;

/** Flag set by UDP callback when a response arrives. */
static volatile uint8_t dns_reply_ready;

/** Poll retry counter. */
static uint8_t dns_retries;

/** Resolved IPv4 address (valid in DONE state). */
static uint8_t dns_resolved_addr[4];

/** TTL from the resolved A record (valid in DONE state). */
static uint32_t dns_resolved_ttl;

/** RCODE from the most recent response. */
static uint8_t dns_rcode;

/** Hostname hash for the current query (for cache insertion). */
static uint16_t dns_query_hash;

/*---------------------------------------------------------------------------*/
/* DNS CACHE (SRAM)                                                          */
/*---------------------------------------------------------------------------*/

/**
 * @brief Single DNS cache entry.
 *
 * Stores the djb2 hash of the hostname, the resolved address,
 * the TTL, and the clock time when the entry was cached.
 */
struct dns_cache_entry {
    uint16_t hash;       /**< djb2 hash of the hostname */
    uint8_t  addr[4];    /**< Resolved IPv4 address */
    uint32_t ttl_sec;    /**< TTL in seconds */
    uint32_t cached_at;  /**< tiku_clock_seconds() when cached */
    uint8_t  valid;      /**< Non-zero if entry is valid */
};

/** 2-entry DNS cache. */
static struct dns_cache_entry dns_cache[TIKU_KITS_NET_DNS_CACHE_SIZE];

/*---------------------------------------------------------------------------*/
/* FRAM RECEIVE BUFFER                                                       */
/*---------------------------------------------------------------------------*/

/*
 * 100 bytes is sufficient for a minimal DNS response containing
 * one A record: 12 (header) + ~20 (question echo) + ~30 (answer
 * with compressed name) = ~62 bytes typical.  The extra headroom
 * accommodates longer hostnames or additional answer records that
 * are skipped past.
 */

/**
 * @brief FRAM-backed receive buffer for DNS responses.
 */
/* Session buffer: capacity placement only (MSP430 FRAM spill; ample-SRAM
 * parts stay in .bss -- same pattern as TIKU_KITS_NET_TCP_BUF_ATTR). */
#ifdef PLATFORM_MSP430
__attribute__((section(".persistent"), aligned(2)))
static uint8_t dns_rx_buf[100];
#else
__attribute__((aligned(2)))
static uint8_t dns_rx_buf[512];
#endif

/** Length of data in dns_rx_buf (set by UDP callback). */
static uint16_t dns_rx_len;

/*
 * Question section of the query in flight (QNAME, QTYPE, QCLASS), kept so a
 * reply is accepted only when it repeats it.  Capacity placement only.
 */
TIKU_FRAM_SPILL
static uint8_t dns_question[TIKU_KITS_NET_DNS_MAX_HOSTNAME + 2 + 4];

/** Length of the question held in dns_question. */
static uint8_t dns_question_len;

/*---------------------------------------------------------------------------*/
/* HOSTNAME HASH                                                             */
/*---------------------------------------------------------------------------*/

/*
 * Used as a compact key for cache lookups. A hash collision can return
 * an address for a different name. This compact cache is not an
 * identity check; authenticated protocols must still verify the peer.
 */

/**
 * @brief Compute a 16-bit hash of a hostname using djb2.
 *
 * @param hostname  Null-terminated hostname string
 * @return 16-bit hash value
 */
static uint16_t dns_hostname_hash(const char *hostname)
{
    uint32_t h = 5381;
    uint8_t c;

    while ((c = (uint8_t)*hostname++) != 0) {
        h = ((h << 5) + h) + c;   /* h * 33 + c */
    }
    return (uint16_t)(h & 0xFFFF);
}

/**
 * @brief Draw the transaction id for the next query.
 *
 * Seeded once per boot from the TRNG (from uptime seconds where the build
 * links none) and stepped by a 16-bit xorshift, so ids do not restart when
 * init() runs before each lookup.
 */
static uint16_t dns_next_id(void)
{
    if (dns_id_state == 0u) {
        uint8_t seed[2] = {0u, 0u};
#if defined(TIKU_TRNG_OK)
        (void)tiku_trng_arch_read_bytes(seed, sizeof(seed));
#endif
        dns_id_state = (uint16_t)(((uint16_t)seed[0] << 8 | seed[1]) ^
                                  (uint16_t)tiku_clock_seconds());
        if (dns_id_state == 0u) {
            dns_id_state = 0xACE1u;
        }
    }
    dns_id_state ^= (uint16_t)(dns_id_state << 7);
    dns_id_state ^= (uint16_t)(dns_id_state >> 9);
    dns_id_state ^= (uint16_t)(dns_id_state << 8);
    return dns_id_state;
}

/*---------------------------------------------------------------------------*/
/* HOSTNAME ENCODING                                                         */
/*---------------------------------------------------------------------------*/

/*
 * Converts "pool.ntp.org" into the label sequence
 * \\x04pool\\x03ntp\\x03org\\x00.  Validates that no single
 * label exceeds 63 bytes, no empty labels exist, and the total
 * encoded length does not exceed DNS_MAX_HOSTNAME.
 */

/**
 * @brief Encode a hostname into DNS wire format.
 *
 * @param hostname  Null-terminated dot-separated hostname
 * @param out       Output buffer (must be at least
 * DNS_MAX_HOSTNAME + 2 bytes)
 * @return Encoded length in bytes (including trailing 0x00),
 * or 0 on validation error.
 */
static uint16_t dns_encode_hostname(const char *hostname,
                                     uint8_t *out)
{
    uint16_t pos = 0;
    const char *p = hostname;
    const char *dot;
    uint8_t label_len;

    /* Bound the scan before narrowing a label length to uint8_t. */
    uint16_t length = 0;
    while (length <= TIKU_KITS_NET_DNS_MAX_HOSTNAME && hostname[length]) {
        length++;
    }
    if (!length || length > TIKU_KITS_NET_DNS_MAX_HOSTNAME) {
        return 0;
    }

    while (*p != '\0') {
        /* Find the next dot or end of string */
        dot = p;
        while (*dot != '\0' && *dot != '.') {
            dot++;
        }

        label_len = (uint8_t)(dot - p);

        /* Validate: no empty labels, no label > 63 bytes */
        if (label_len == 0 || label_len > 63) {
            return 0;
        }

        /* Check total length (pos + 1 length byte + label + 1 terminator) */
        if (pos + 1 + label_len + 1 > TIKU_KITS_NET_DNS_MAX_HOSTNAME + 2) {
            return 0;
        }

        /* Write length byte and label */
        out[pos++] = label_len;
        memcpy(&out[pos], p, label_len);
        pos += label_len;

        /* Advance past the dot (if present) */
        p = dot;
        if (*p == '.') {
            p++;
        }
    }

    /* Trailing zero-length label */
    out[pos++] = 0x00;
    return pos;
}

/*---------------------------------------------------------------------------*/
/* 32-BIT BIG-ENDIAN READER                                                  */
/*---------------------------------------------------------------------------*/

/**
 * @brief Read a 32-bit big-endian value from a byte buffer.
 *
 * DNS TTL fields are in network (big-endian) byte order.
 * MSP430 is little-endian, so the fields are reassembled by hand.
 *
 * @param p  Pointer to 4 bytes in big-endian order
 * @return 32-bit value in host byte order
 */
static uint32_t dns_read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] <<  8) |
           ((uint32_t)p[3]);
}

/*---------------------------------------------------------------------------*/
/* UDP RECEIVE CALLBACK                                                      */
/*---------------------------------------------------------------------------*/

/*
 * Called by the UDP layer when a packet arrives on the bound port.
 * Performs minimal validation (length, transaction ID, QR bit)
 * and copies the payload into the FRAM-backed dns_rx_buf.
 * Full parsing is deferred to dns_poll() in application context.
 * Does NOT call udp_send() -- just sets a flag for poll().
 */

/**
 * @brief UDP callback for DNS responses.
 */
static void dns_udp_recv(const uint8_t *src_addr,
                          uint16_t       src_port,
                          const uint8_t *payload,
                          uint16_t       payload_len)
{
    uint16_t rx_id;
    uint16_t flags;

    if (dns_state != TIKU_KITS_NET_DNS_STATE_SENT ||
        src_addr == (void *)0 || src_port != TIKU_KITS_NET_DNS_PORT ||
        memcmp(src_addr, dns_server, sizeof dns_server) != 0) {
        return;
    }

    /* Need at least a 12-byte DNS header */
    if (payload == (void *)0 ||
        payload_len < TIKU_KITS_NET_DNS_HDR_LEN) {
        return;
    }

    /* Check transaction ID matches the outstanding query */
    rx_id = (uint16_t)((uint16_t)payload[TIKU_KITS_NET_DNS_OFF_ID]
                       << 8 |
                       payload[TIKU_KITS_NET_DNS_OFF_ID + 1]);
    if (rx_id != dns_txn_id) {
        return;
    }

    /* Check QR bit (must be a response) */
    flags = (uint16_t)((uint16_t)payload[TIKU_KITS_NET_DNS_OFF_FLAGS]
                       << 8 |
                       payload[TIKU_KITS_NET_DNS_OFF_FLAGS + 1]);
    if ((flags & TIKU_KITS_NET_DNS_FLAG_QR) == 0) {
        return;
    }

    /* Copy into FRAM buffer (truncate if larger than buffer) */
    dns_rx_len = payload_len;
    if (dns_rx_len > sizeof(dns_rx_buf)) {
        dns_rx_len = sizeof(dns_rx_buf);
    }
    {
        uint16_t saved = tiku_mpu_unlock_nvm();
        memcpy(dns_rx_buf, payload, dns_rx_len);
        tiku_mpu_lock_nvm(saved);
    }

    /* Signal poll() that a valid reply arrived */
    dns_reply_ready = 1;
}

/*---------------------------------------------------------------------------*/
/* CACHE LOOKUP                                                              */
/*---------------------------------------------------------------------------*/

/**
 * @brief Look up a hostname hash in the cache.
 *
 * Checks each cache entry for a matching hash and validates
 * that the TTL has not expired using the 32-bit seconds counter.
 * Raw ticks wrap after only 512 seconds on a 128 Hz MSP430 build.
 *
 * @param hash      djb2 hash of the hostname
 * @param addr_out  Output: 4-byte IPv4 address if found
 * @return TIKU_KITS_NET_OK if found and valid,
 *         TIKU_KITS_NET_ERR_PARAM if not found or expired.
 */
static int8_t dns_cache_lookup(uint16_t hash, uint8_t *addr_out)
{
    uint8_t i;
    uint32_t now = (uint32_t)tiku_clock_seconds();
    uint32_t elapsed;

    for (i = 0; i < TIKU_KITS_NET_DNS_CACHE_SIZE; i++) {
        if (dns_cache[i].valid && dns_cache[i].hash == hash) {
            /* Check TTL expiry */
            elapsed = now - dns_cache[i].cached_at;
            if (elapsed < dns_cache[i].ttl_sec) {
                memcpy(addr_out, dns_cache[i].addr, 4);
                dns_resolved_ttl = dns_cache[i].ttl_sec - elapsed;
                return TIKU_KITS_NET_OK;
            }
            /* Expired -- invalidate */
            dns_cache[i].valid = 0;
        }
    }
    return TIKU_KITS_NET_ERR_PARAM;
}

/*---------------------------------------------------------------------------*/
/* CACHE INSERT                                                              */
/*---------------------------------------------------------------------------*/

/**
 * @brief Insert a resolved address into the cache.
 *
 * If a free slot exists, uses it.  Otherwise evicts the entry
 * with the lowest remaining TTL (not least-recently-used eviction).
 *
 * @param hash  djb2 hash of the hostname
 * @param addr  4-byte IPv4 address to cache
 * @param ttl   TTL in seconds from the A record
 */
static void dns_cache_insert(uint16_t hash, const uint8_t *addr,
                              uint32_t ttl)
{
    uint8_t i;
    uint8_t victim = 0;
    uint32_t min_remaining = 0xFFFFFFFF;
    uint32_t now = (uint32_t)tiku_clock_seconds();
    uint32_t elapsed;
    uint32_t remaining;

    /* Look for a free slot or the entry closest to expiry. */
    for (i = 0; i < TIKU_KITS_NET_DNS_CACHE_SIZE; i++) {
        if (!dns_cache[i].valid) {
            victim = i;
            break;
        }
        /* Compute remaining TTL */
        elapsed = now - dns_cache[i].cached_at;
        remaining = 0;
        if (elapsed < dns_cache[i].ttl_sec) {
            remaining = dns_cache[i].ttl_sec - (uint32_t)elapsed;
        }
        if (remaining < min_remaining) {
            min_remaining = remaining;
            victim = i;
        }
    }

    dns_cache[victim].hash = hash;
    memcpy(dns_cache[victim].addr, addr, 4);
    dns_cache[victim].ttl_sec = ttl;
    dns_cache[victim].cached_at = now;
    dns_cache[victim].valid = 1;
}

/*---------------------------------------------------------------------------*/
/* DNS NAME FIELD SKIPPER                                                    */
/*---------------------------------------------------------------------------*/

/**
 * @brief Skip a DNS name field in a response buffer.
 *
 * Handles both uncompressed labels (length byte + data, ending
 * with 0x00) and compressed pointers (two bytes starting with
 * 0xC0).  Returns the position immediately after the name.
 *
 * @param buf     DNS response buffer
 * @param pos     Current position in buffer
 * @param buflen  Total buffer length
 * @return New position after the name, or 0 on error.
 */
static uint16_t dns_skip_name(const uint8_t *buf, uint16_t pos,
                               uint16_t buflen)
{
    while (pos < buflen) {
        uint8_t len = buf[pos];

        /* Compression pointer (top 2 bits set) */
        if ((len & 0xC0) == 0xC0) {
            /* Pointer is 2 bytes; skip them */
            if (pos + 2 > buflen) {
                return 0;
            }
            return pos + 2;
        }

        /* Zero-length label = end of name */
        if (len == 0) {
            return pos + 1;
        }

        /* Regular label: skip length byte + label data */
        pos += 1 + len;
    }

    /* Ran off the end of the buffer */
    return 0;
}

/**
 * @brief Check that the reply's question section repeats the query's.
 *
 * Compares QNAME, QTYPE and QCLASS byte for byte, ignoring ASCII case in the
 * name, which a resolver may echo in another case.  Label lengths (at most 63)
 * and the type and class bytes are below 'A', so folding leaves them alone.
 *
 * @return 1 when the question matches, 0 otherwise.
 */
static uint8_t dns_question_matches(void)
{
    uint8_t i;

    if (dns_question_len == 0u ||
        TIKU_KITS_NET_DNS_HDR_LEN + dns_question_len > dns_rx_len) {
        return 0;
    }
    for (i = 0; i < dns_question_len; i++) {
        uint8_t a = dns_rx_buf[TIKU_KITS_NET_DNS_HDR_LEN + i];
        uint8_t b = dns_question[i];

        if (a >= 'A' && a <= 'Z') {
            a = (uint8_t)(a + ('a' - 'A'));
        }
        if (b >= 'A' && b <= 'Z') {
            b = (uint8_t)(b + ('a' - 'A'));
        }
        if (a != b) {
            return 0;
        }
    }
    return 1;
}

/*---------------------------------------------------------------------------*/
/* DNS RESPONSE PARSER                                                       */
/*---------------------------------------------------------------------------*/

/*
 * Validates RCODE, the TC bit and the opcode, requires the one
 * question to repeat the query's, then iterates through answer
 * RRs looking for the first A record (TYPE=1, CLASS=1,
 * RDLENGTH=4).  Extracts the 4-byte address and TTL.  A late
 * reply to an earlier lookup fails the question check.
 */

/**
 * @brief Parse a DNS response from dns_rx_buf.
 *
 * @return TIKU_KITS_NET_OK on success (address extracted),
 * TIKU_KITS_NET_ERR_PARAM on parse or protocol error.
 */
static int8_t dns_parse_response(void)
{
    uint16_t flags;
    uint16_t qdcount;
    uint16_t ancount;
    uint16_t pos;
    uint16_t i;
    uint16_t rr_type;
    uint16_t rr_class;
    uint32_t rr_ttl;
    uint16_t rdlength;

    if (dns_rx_len < TIKU_KITS_NET_DNS_HDR_LEN) {
        return TIKU_KITS_NET_ERR_PARAM;
    }

    /* Read flags */
    flags = (uint16_t)(
        (uint16_t)dns_rx_buf[TIKU_KITS_NET_DNS_OFF_FLAGS] << 8 |
        dns_rx_buf[TIKU_KITS_NET_DNS_OFF_FLAGS + 1]);

    /* Check RCODE */
    dns_rcode = (uint8_t)(flags & TIKU_KITS_NET_DNS_RCODE_MASK);
    if (dns_rcode != TIKU_KITS_NET_DNS_RCODE_OK) {
        return TIKU_KITS_NET_ERR_PARAM;
    }

    /* Check TC (truncation) -- truncated replies are not handled */
    if (flags & TIKU_KITS_NET_DNS_FLAG_TC) {
        return TIKU_KITS_NET_ERR_PARAM;
    }

    /* Read question and answer counts */
    qdcount = (uint16_t)(
        (uint16_t)dns_rx_buf[TIKU_KITS_NET_DNS_OFF_QDCOUNT] << 8 |
        dns_rx_buf[TIKU_KITS_NET_DNS_OFF_QDCOUNT + 1]);
    ancount = (uint16_t)(
        (uint16_t)dns_rx_buf[TIKU_KITS_NET_DNS_OFF_ANCOUNT] << 8 |
        dns_rx_buf[TIKU_KITS_NET_DNS_OFF_ANCOUNT + 1]);

    if (ancount == 0) {
        return TIKU_KITS_NET_ERR_PARAM;
    }

    /* A standard query's reply, repeating the one question asked */
    if ((flags & TIKU_KITS_NET_DNS_OPCODE_MASK) != 0 || qdcount != 1 ||
        !dns_question_matches()) {
        return TIKU_KITS_NET_ERR_PARAM;
    }
    pos = (uint16_t)(TIKU_KITS_NET_DNS_HDR_LEN + dns_question_len);

    /* Iterate through answer RRs looking for first A record */
    for (i = 0; i < ancount; i++) {
        /* Skip the name field */
        pos = dns_skip_name(dns_rx_buf, pos, dns_rx_len);
        if (pos == 0) {
            return TIKU_KITS_NET_ERR_PARAM;
        }

        /* Need at least 10 bytes: TYPE(2) + CLASS(2) + TTL(4) + RDLENGTH(2) */
        if (pos + 10 > dns_rx_len) {
            return TIKU_KITS_NET_ERR_PARAM;
        }

        rr_type = (uint16_t)(
            (uint16_t)dns_rx_buf[pos] << 8 |
            dns_rx_buf[pos + 1]);
        rr_class = (uint16_t)(
            (uint16_t)dns_rx_buf[pos + 2] << 8 |
            dns_rx_buf[pos + 3]);
        rr_ttl = dns_read_be32(&dns_rx_buf[pos + 4]);
        rdlength = (uint16_t)(
            (uint16_t)dns_rx_buf[pos + 8] << 8 |
            dns_rx_buf[pos + 9]);
        pos += 10;

        /* Check if this is an A record (TYPE=1, CLASS=1, RDLENGTH=4) */
        if (rr_type == TIKU_KITS_NET_DNS_QTYPE_A &&
            rr_class == TIKU_KITS_NET_DNS_QCLASS_IN &&
            rdlength == 4) {
            if (pos + 4 > dns_rx_len) {
                return TIKU_KITS_NET_ERR_PARAM;
            }
            memcpy(dns_resolved_addr, &dns_rx_buf[pos], 4);
            dns_resolved_ttl = rr_ttl;
            return TIKU_KITS_NET_OK;
        }

        /* Skip RDATA for non-A records */
        if (rdlength > dns_rx_len - pos) {
            return TIKU_KITS_NET_ERR_PARAM;
        }
        pos += rdlength;
        if (pos > dns_rx_len) {
            return TIKU_KITS_NET_ERR_PARAM;
        }
    }

    /* No A record found in any answer */
    return TIKU_KITS_NET_ERR_PARAM;
}

/*---------------------------------------------------------------------------*/
/* PUBLIC API                                                                */
/*---------------------------------------------------------------------------*/

/**
 * @brief Reset all resolver state and flush the cache.
 *
 * Clears the reply flags and cache entries and unbinds any previously-bound
 * UDP port, leaving the resolver IDLE with no query server configured;
 * transaction ids and the explicit default-resolver override carry on.
 */
void tiku_kits_net_dns_init(void)
{
    dns_state = TIKU_KITS_NET_DNS_STATE_IDLE;
    memset(dns_server, 0, sizeof(dns_server));
    dns_server_set = 0;
    dns_reply_ready = 0;
    dns_retries = 0;
    memset(dns_resolved_addr, 0, sizeof(dns_resolved_addr));
    dns_resolved_ttl = 0;
    dns_rcode = 0;
    dns_query_hash = 0;
    dns_rx_len = 0;

    /* Flush cache */
    tiku_kits_net_dns_cache_flush();

    /* Ensure port is unbound from any previous session */
    tiku_kits_net_udp_unbind(TIKU_KITS_NET_DNS_LOCAL_PORT);
}

/*---------------------------------------------------------------------------*/

/**
 * @brief Store the DNS server address for future queries.
 *
 * Copies 4 bytes into static storage.  Must be called at least
 * once before dns_resolve() -- the resolver rejects queries if
 * no server has been configured.
 */
int8_t tiku_kits_net_dns_set_server(const uint8_t *addr)
{
    if (addr == (void *)0) {
        return TIKU_KITS_NET_ERR_NULL;
    }

    /* Changing the peer mid-query would reject its response and misdirect
     * retries. Cache entries also belong to the server that supplied them. */
    if (dns_state == TIKU_KITS_NET_DNS_STATE_SENT) {
        return TIKU_KITS_NET_ERR_PARAM;
    }
    if (!dns_server_set || memcmp(dns_server, addr, 4) != 0) {
        tiku_kits_net_dns_cache_flush();
    }

    memcpy(dns_server, addr, 4);
    dns_server_set = 1;
    return TIKU_KITS_NET_OK;
}

/*---------------------------------------------------------------------------*/

/**
 * @brief Return the query server, or NULL before one is set.
 */
const uint8_t *tiku_kits_net_dns_get_server(void)
{
    return dns_server_set ? dns_server : NULL;
}

/**
 * @brief Return the boot-session override, or NULL when there is none.
 */
const uint8_t *tiku_kits_net_dns_get_default_override(void)
{
    return dns_default_override_set ? dns_default_override : NULL;
}

/**
 * @brief Set or clear the boot-session override and flush the cache.
 *
 * Refused while a query is pending, so the query's answer cannot be cached
 * under the new policy.
 */
int8_t tiku_kits_net_dns_set_default_override(const uint8_t *addr)
{
    if (dns_state == TIKU_KITS_NET_DNS_STATE_SENT) {
        return TIKU_KITS_NET_ERR_PARAM;
    }
    if (addr != NULL) {
        memcpy(dns_default_override, addr, 4);
    }
    dns_default_override_set = (uint8_t)(addr != NULL);
    tiku_kits_net_dns_cache_flush();
    return TIKU_KITS_NET_OK;
}

/*
 * Prefers an explicit default override, then the DHCP DNS server (option 6)
 * when a lease is bound and carried one, since campus and corporate networks
 * often block outbound UDP/53 to public resolvers.  Falls back to Google
 * public DNS when there is no lease (SLIP builds, static setups) or the
 * server sent no option 6.
 */

/**
 * @brief Pick the best default resolver for this network.
 */
void tiku_kits_net_dns_default_server(uint8_t out[4])
{
    if (dns_default_override_set) {
        memcpy(out, dns_default_override, 4);
        return;
    }
#if defined(TIKU_KITS_NET_DHCP_ENABLE) && TIKU_KITS_NET_DHCP_ENABLE
    if (tiku_kits_net_dhcp_get_state() == TIKU_KITS_NET_DHCP_STATE_BOUND) {
        const tiku_kits_net_dhcp_lease_t *l = tiku_kits_net_dhcp_get_lease();
        if (l != (const tiku_kits_net_dhcp_lease_t *)0 &&
            (l->dns[0] | l->dns[1] | l->dns[2] | l->dns[3]) != 0) {
            memcpy(out, l->dns, 4);
            return;
        }
    }
#endif
    out[0] = 8; out[1] = 8; out[2] = 8; out[3] = 8;
}

/*---------------------------------------------------------------------------*/

/*
 * First computes a djb2 hash of the hostname and checks the 2-entry
 * cache.  On a cache hit the resolver transitions directly to DONE
 * without sending a packet.  On a miss, the hostname is encoded into
 * DNS wire format (length-prefixed labels), a standard query packet
 * is built on the stack (ID, RD=1, QDCOUNT=1, QTYPE=A, QCLASS=IN),
 * the local UDP port is bound for receiving the response, and the
 * packet is sent to the configured DNS server on port 53.
 * After calling resolve(), poll dns_poll() periodically until
 * get_state() returns DONE or ERROR.
 */

/**
 * @brief Start a DNS A-record query for the given hostname.
 */
int8_t tiku_kits_net_dns_resolve(const char *hostname)
{
    uint8_t qname[TIKU_KITS_NET_DNS_MAX_HOSTNAME + 2];
    uint16_t qname_len;
    uint16_t hash;
    uint8_t pkt[TIKU_KITS_NET_DNS_HDR_LEN +
                TIKU_KITS_NET_DNS_MAX_HOSTNAME + 2 + 4];
    uint16_t pkt_len;
    int8_t rc;

    if (hostname == (void *)0) {
        return TIKU_KITS_NET_ERR_NULL;
    }

    if (!dns_server_set) {
        return TIKU_KITS_NET_ERR_PARAM;
    }

    /* Do not replace a live transaction (or its cache insertion key). */
    if (dns_state == TIKU_KITS_NET_DNS_STATE_SENT) {
        return TIKU_KITS_NET_ERR_PARAM;
    }

    qname_len = dns_encode_hostname(hostname, qname);
    if (qname_len == 0) {
        return TIKU_KITS_NET_ERR_PARAM;
    }

    /* Compute hostname hash for cache lookup and later insertion */
    hash = dns_hostname_hash(hostname);
    dns_query_hash = hash;

    /* Check cache -- if hit, go directly to DONE */
    if (dns_cache_lookup(hash, dns_resolved_addr) == TIKU_KITS_NET_OK) {
        dns_state = TIKU_KITS_NET_DNS_STATE_DONE;
        return TIKU_KITS_NET_OK;
    }

    /* Reset state for new query */
    dns_reply_ready = 0;
    dns_retries = 0;
    memset(dns_resolved_addr, 0, sizeof(dns_resolved_addr));
    dns_resolved_ttl = 0;

    dns_txn_id = dns_next_id();

    /*
     * Build DNS query packet on the stack.
     *
     * Header (12 bytes):
     *   ID      = dns_txn_id
     *   FLAGS   = RD (recursion desired)
     *   QDCOUNT = 1
     *   ANCOUNT = 0
     *   NSCOUNT = 0
     *   ARCOUNT = 0
     *
     * Question section:
     *   QNAME  = encoded hostname
     *   QTYPE  = A (1)
     *   QCLASS = IN (1)
     */
    memset(pkt, 0, sizeof(pkt));

    /* Transaction ID (big-endian) */
    pkt[TIKU_KITS_NET_DNS_OFF_ID]     =
        (uint8_t)(dns_txn_id >> 8);
    pkt[TIKU_KITS_NET_DNS_OFF_ID + 1] =
        (uint8_t)(dns_txn_id & 0xFF);

    /* Flags: RD=1 */
    pkt[TIKU_KITS_NET_DNS_OFF_FLAGS]     =
        (uint8_t)(TIKU_KITS_NET_DNS_FLAG_RD >> 8);
    pkt[TIKU_KITS_NET_DNS_OFF_FLAGS + 1] =
        (uint8_t)(TIKU_KITS_NET_DNS_FLAG_RD & 0xFF);

    /* QDCOUNT = 1 */
    pkt[TIKU_KITS_NET_DNS_OFF_QDCOUNT]     = 0;
    pkt[TIKU_KITS_NET_DNS_OFF_QDCOUNT + 1] = 1;

    /* Copy encoded QNAME after header */
    pkt_len = TIKU_KITS_NET_DNS_HDR_LEN;
    memcpy(&pkt[pkt_len], qname, qname_len);
    pkt_len += qname_len;

    /* QTYPE = A (1), big-endian */
    pkt[pkt_len++] = 0;
    pkt[pkt_len++] = (uint8_t)TIKU_KITS_NET_DNS_QTYPE_A;

    /* QCLASS = IN (1), big-endian */
    pkt[pkt_len++] = 0;
    pkt[pkt_len++] = (uint8_t)TIKU_KITS_NET_DNS_QCLASS_IN;

    /* Keep the question for dns_question_matches() */
    dns_question_len = (uint8_t)(pkt_len - TIKU_KITS_NET_DNS_HDR_LEN);
    {
        uint16_t saved = tiku_mpu_unlock_nvm();
        memcpy(dns_question, &pkt[TIKU_KITS_NET_DNS_HDR_LEN],
               dns_question_len);
        tiku_mpu_lock_nvm(saved);
    }

    /* Bind local port to receive response */
    rc = tiku_kits_net_udp_bind(TIKU_KITS_NET_DNS_LOCAL_PORT,
                                 dns_udp_recv);
    if (rc != TIKU_KITS_NET_OK) {
        dns_state = TIKU_KITS_NET_DNS_STATE_ERROR;
        return rc;
    }

    /* Send via UDP to DNS server port 53 */
    rc = tiku_kits_net_udp_send(
             dns_server,
             TIKU_KITS_NET_DNS_PORT,
             TIKU_KITS_NET_DNS_LOCAL_PORT,
             pkt,
             pkt_len);

    if (rc != TIKU_KITS_NET_OK) {
        tiku_kits_net_udp_unbind(TIKU_KITS_NET_DNS_LOCAL_PORT);
        dns_state = TIKU_KITS_NET_DNS_STATE_ERROR;
        return rc;
    }

    dns_state = TIKU_KITS_NET_DNS_STATE_SENT;
    return TIKU_KITS_NET_OK;
}

/*---------------------------------------------------------------------------*/

/*
 * If the UDP callback has set dns_reply_ready, parses the response
 * from the FRAM-backed rx buffer, extracts the first A record,
 * caches the result (hash + address + TTL), unbinds the port, and
 * transitions to DONE.  If the parse fails (NXDOMAIN, truncation,
 * no A record), transitions to ERROR.
 * If no reply has arrived, increments the retry counter.  When
 * retries reach DNS_MAX_RETRIES the port is unbound and the state
 * moves to ERROR with a TIMEOUT return code.
 */

/**
 * @brief Poll for a DNS reply and drive the state machine.
 */
int8_t tiku_kits_net_dns_poll(void)
{
    int8_t rc;

    if (dns_state != TIKU_KITS_NET_DNS_STATE_SENT) {
        return TIKU_KITS_NET_ERR_PARAM;
    }

    if (dns_reply_ready) {
        rc = dns_parse_response();

        if (rc == TIKU_KITS_NET_OK) {
            /* Cache using the hash saved at resolve() time */
            dns_cache_insert(dns_query_hash, dns_resolved_addr,
                             dns_resolved_ttl);
        }

        /* Clean up regardless of parse result */
        tiku_kits_net_udp_unbind(TIKU_KITS_NET_DNS_LOCAL_PORT);
        dns_reply_ready = 0;

        if (rc == TIKU_KITS_NET_OK) {
            dns_state = TIKU_KITS_NET_DNS_STATE_DONE;
            return TIKU_KITS_NET_OK;
        }

        dns_state = TIKU_KITS_NET_DNS_STATE_ERROR;
        return TIKU_KITS_NET_ERR_PARAM;
    }

    /* No reply yet -- check retry count for timeout.
     * Each poll() call without a reply counts as one retry.
     * The caller is expected to poll periodically (e.g. every
     * 1 second), so MAX_RETRIES ~ seconds to wait. */
    dns_retries++;
    if (dns_retries >= TIKU_KITS_NET_DNS_MAX_RETRIES) {
        tiku_kits_net_udp_unbind(TIKU_KITS_NET_DNS_LOCAL_PORT);
        dns_state = TIKU_KITS_NET_DNS_STATE_ERROR;
        return TIKU_KITS_NET_ERR_TIMEOUT;
    }

    return TIKU_KITS_NET_OK;
}

/*---------------------------------------------------------------------------*/

/**
 * @brief Whether a reply waits for tiku_kits_net_dns_poll().
 */
int tiku_kits_net_dns_answered(void)
{
    return dns_state == TIKU_KITS_NET_DNS_STATE_SENT && dns_reply_ready;
}

/*---------------------------------------------------------------------------*/

/**
 * @brief Return the current resolver state.
 *
 * IDLE = no query active, SENT = query in flight, DONE = address
 * available via get_addr(), ERROR = query failed.
 */
tiku_kits_net_dns_state_t tiku_kits_net_dns_get_state(void)
{
    return dns_state;
}

/*---------------------------------------------------------------------------*/

/**
 * @brief Copy the resolved IPv4 address to the caller's buffer.
 *
 * Only valid when get_state() returns DONE.  Copies 4 bytes in
 * network order into @p addr_out.
 */
int8_t tiku_kits_net_dns_get_addr(uint8_t *addr_out)
{
    if (addr_out == (void *)0) {
        return TIKU_KITS_NET_ERR_NULL;
    }

    if (dns_state != TIKU_KITS_NET_DNS_STATE_DONE) {
        return TIKU_KITS_NET_ERR_PARAM;
    }

    memcpy(addr_out, dns_resolved_addr, 4);
    return TIKU_KITS_NET_OK;
}

/*---------------------------------------------------------------------------*/

/**
 * @brief Return the TTL from the resolved A record.
 *
 * Only meaningful in DONE state.  Returns 0 if no result is
 * available.  The TTL is in seconds: as received for a fresh
 * answer, or the time left on the entry for a cache hit.
 */
uint32_t tiku_kits_net_dns_get_ttl(void)
{
    if (dns_state != TIKU_KITS_NET_DNS_STATE_DONE) {
        return 0;
    }
    return dns_resolved_ttl;
}

/*---------------------------------------------------------------------------*/

/**
 * @brief Cancel any in-flight query and return to IDLE.
 *
 * Unbinds the DNS port, clears the reply flag and retry counter.
 * Safe to call in any state (including IDLE, where it is a no-op).
 */
int8_t tiku_kits_net_dns_abort(void)
{
    tiku_kits_net_udp_unbind(TIKU_KITS_NET_DNS_LOCAL_PORT);
    dns_state = TIKU_KITS_NET_DNS_STATE_IDLE;
    dns_reply_ready = 0;
    dns_retries = 0;
    return TIKU_KITS_NET_OK;
}

/*---------------------------------------------------------------------------*/

/**
 * @brief Invalidate every cache entry.
 *
 * Sets the valid flag to 0 on all TIKU_KITS_NET_DNS_CACHE_SIZE
 * slots.  The next resolve() call will always send a query on
 * the wire regardless of hostname.
 */
void tiku_kits_net_dns_cache_flush(void)
{
    uint8_t i;

    for (i = 0; i < TIKU_KITS_NET_DNS_CACHE_SIZE; i++) {
        dns_cache[i].valid = 0;
    }
}
