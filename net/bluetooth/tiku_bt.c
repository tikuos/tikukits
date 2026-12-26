/*
 * Tiku Operating System
 * http://tiku-os.org
 *
 * Authors: Ambuj Varshney <ambuj@tiku-os.org>
 *
 * tiku_bt.c - generic Bluetooth Low Energy protocol stack
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Layered model:
 *
 * tiku_bt.c (this file)        HCI / L2CAP / ATT / GATT / GAP / SMP
 * ^
 * |  tiku_bt_transport_t vtable (send / recv / is_ready)
 * v
 * driver-provided transport    the CYW43439's BTSDIO
 * (drivers/wifi/cyw43/bt_transport.c),
 * the ESP32-C61's in-memory HCI
 * (drivers/wifi/esp/esp_ble.c) or the
 * EM9305's SPI-HCI (arch/ambiq/tiku_em9305.c).
 *
 * This file owns everything above the transport: the HCI command/event
 * machinery, L2CAP channel demux (ATT on CID 4, SMP on CID 6), the ATT
 * server and minimal client, the GATT service registry + notification
 * push, the GAP advertising / scanning / connection control plane, and
 * the SMP "not supported" stub. No chip register accesses, no firmware
 * upload, no ring buffer arithmetic -- those belong to the transport.
 *
 * The transport is selected at runtime: the driver registers its
 * @ref tiku_bt_transport_t vtable via tiku_bt_register_transport(),
 * then calls tiku_bt_init() once the chip-side bring-up is complete.
 */

#include <string.h>
#include <interfaces/bluetooth/tiku_bt.h>
#include <interfaces/bluetooth/tiku_bt_transport.h>
#include "tiku.h"
#include <kernel/cpu/tiku_common.h>
#include <kernel/memory/tiku_mem.h>
#include <kernel/process/tiku_process.h>
#include <kernel/timers/tiku_clock.h>
#include <kernel/timers/tiku_timer.h>
/* SMP crypto for a controller without its own (TIKU_BT_SW_CRYPTO): AES-128
 * for the key functions, P-256 for the key pair and the DHKey. */
#if (TIKU_BT_SW_CRYPTO + 0)
#include <tikukits/crypto/aes128/tiku_kits_crypto_aes128.h>
#include <tikukits/crypto/p256/tiku_kits_crypto_p256.h>
#if TIKU_THREADS_ENABLE
#include <kernel/threads/tiku_thread.h>
#endif
#endif

#if PLATFORM_RP2350
/* TRNG access for Phase 14 SMP work (ECDH ephemeral keys, Pairing
 * Random nonces). Wrapped in a platform guard because the API is
 * still arch-specific; a kernel-level wrapper (tiku_trng_*) is a
 * follow-up. */
#include <arch/arm-rp2350/tiku_trng_arch.h>
#elif PLATFORM_ESP32C61
#include <arch/esp32c61/tiku_trng_arch.h>
#elif PLATFORM_ESP32C6
#include <arch/esp32c6/tiku_trng_arch.h>
#elif PLATFORM_ESP32P4
#include <arch/esp32p4/tiku_trng_arch.h>
#elif PLATFORM_ESP32C5
#include <arch/esp32c5/tiku_trng_arch.h>
#elif PLATFORM_ESP32S31
#include <arch/esp32s31/tiku_trng_arch.h>
#elif PLATFORM_AMBIQ
#include <arch/ambiq/tiku_trng_arch.h>
#elif PLATFORM_NORDIC
#include <arch/nordic/tiku_trng_arch.h>
#endif

#ifndef TIKU_BT_PRINTF
#define TIKU_BT_PRINTF(...) TIKU_PRINTF("[bt] " __VA_ARGS__)
#endif

/*---------------------------------------------------------------------------*/
/* BT runner process (forward declaration)                                   */
/*---------------------------------------------------------------------------*/
/* The BT stack runs on its own protothread, separate from the WHD WiFi
 * runner, so the two driver layers stay decoupled. The
 * runner ticks at ~128 Hz while BT is active (scanning, advertising,
 * or has an open connection) and YIELDs to idle otherwise. Wake
 * events posted via bt_wake_runner() re-dispatch it after state
 * flips (scan on/off, advertise on/off, connect/disconnect). */
TIKU_PROCESS(tiku_bt_runner, "bt");
static void bt_wake_runner(void);                          /* fwd */
static int  bt_advertise_begin(const char *name, uint8_t adv_type,
                               const uint8_t *uuid128);    /* fwd */

/*---------------------------------------------------------------------------*/
/* Transport registry (a driver registers its vtable via                     */
/* tiku_bt_register_transport; this layer calls through it for every         */
/* HCI packet send/recv)                                                     */
/*---------------------------------------------------------------------------*/

static const tiku_bt_transport_t *g_bt_transport;

int tiku_bt_register_transport(const tiku_bt_transport_t *t)
{
    if (t == (const tiku_bt_transport_t *)0) return TIKU_DRV_ERR_INVALID;
    if (t->send == 0 || t->recv == 0 || t->is_ready == 0) {
        return TIKU_DRV_ERR_INVALID;
    }
    g_bt_transport = t;
    return TIKU_DRV_OK;
}

const tiku_bt_transport_t *tiku_bt_get_transport(void)
{
    return g_bt_transport;
}

/*---------------------------------------------------------------------------*/
/* HCI OPCODES                                                               */
/*---------------------------------------------------------------------------*/
/* Format: opcode = (OGF << 10) | OCF. OGF=0x03 is "Controller and
 * Baseband" (Reset etc.), 0x04 is "Informational Parameters" (chip
 * identity), 0x08 is "LE Controller". The OCF lower bits match the
 * Bluetooth Core Spec command tables. */
#define HCI_OP_DISCONNECT               0x0406U  /* OGF=0x01 (link ctrl) */
#define HCI_OP_SET_EVENT_MASK           0x0C01U
#define HCI_OP_RESET                    0x0C03U
#define HCI_OP_LE_SET_EVENT_MASK        0x2001U
#define HCI_OP_READ_LOCAL_VERSION       0x1001U
#define HCI_OP_READ_BD_ADDR             0x1009U
#define HCI_OP_READ_BUFFER_SIZE         0x1005U
#define HCI_OP_LE_READ_BUFFER_SIZE      0x2002U
#define HCI_OP_LE_SET_RANDOM_ADDR       0x2005U
#define HCI_OP_LE_SET_ADV_PARAMS        0x2006U
#define HCI_OP_LE_READ_ADV_TX_POWER     0x2007U
#define HCI_OP_LE_SET_ADV_DATA          0x2008U
#define HCI_OP_LE_SET_SCAN_RSP_DATA     0x2009U
#define HCI_OP_LE_SET_ADV_ENABLE        0x200AU
#define HCI_OP_LE_SET_SCAN_PARAMS       0x200BU
#define HCI_OP_LE_SET_SCAN_ENABLE       0x200CU
#define HCI_OP_LE_CREATE_CONNECTION     0x200DU
#define HCI_OP_LE_READ_LOCAL_FEATURES   0x2003U
#define HCI_OP_LE_SET_DATA_LENGTH       0x2022U
#define HCI_OP_LE_WRITE_DEFAULT_DATA_LENGTH 0x2024U
#define HCI_OP_LE_SET_DEFAULT_PHY       0x2031U
#define HCI_OP_LE_SET_PHY               0x2032U
#define HCI_OP_LE_READ_PHY              0x2030U
#define HCI_OP_LE_SET_ADV_SET_ADDR      0x2035U
#define HCI_OP_LE_SET_EXT_ADV_PARAMS    0x2036U
#define HCI_OP_LE_SET_EXT_ADV_DATA      0x2037U
#define HCI_OP_LE_SET_EXT_SCAN_RSP      0x2038U
#define HCI_OP_LE_SET_EXT_ADV_ENABLE    0x2039U
#define HCI_OP_LE_READ_ADV_SETS         0x203BU
#define HCI_OP_LE_SET_EXT_SCAN_PARAMS   0x2041U
#define HCI_OP_LE_SET_EXT_SCAN_ENABLE   0x2042U
#define HCI_OP_LE_EXT_CREATE_CONNECTION 0x2043U
#define HCI_OP_LE_SET_PER_ADV_PARAMS    0x203EU
#define HCI_OP_LE_SET_PER_ADV_DATA      0x203FU
#define HCI_OP_LE_SET_PER_ADV_ENABLE    0x2040U
#define HCI_OP_LE_PER_CREATE_SYNC       0x2044U
#define HCI_OP_LE_PER_CREATE_SYNC_CANCEL 0x2045U
#define HCI_OP_LE_PER_TERMINATE_SYNC    0x2046U
/* Periodic advertising and sync are off under a header that does not name
 * them. */
#ifndef TIKU_BT_PERIODIC
#define TIKU_BT_PERIODIC                0
#endif
/* Nonzero while a periodic sync is looked for or held: its events come with
 * no scan, advert or link on. */
#if (TIKU_BT_PERIODIC + 0)
#define BT_PSYNC_ACTIVE                 (bt_state.psync.state != 0U)
#else
#define BT_PSYNC_ACTIVE                 0
#endif
/* Phase 14: SMP crypto offload + encryption key management. The chip
 * has a dedicated AES-128 + P-256 ECDH engine reachable via these LE
 * controller HCI commands, which avoid a software AES/ECDH
 * port (which would dwarf the rest of the stack on Cortex-M33). */
#define HCI_OP_LE_ENCRYPT                       0x2017U
#define HCI_OP_LE_CONN_UPDATE                   0x2013U
#define HCI_OP_LE_REMOTE_CONN_PARAM_REPLY       0x2020U
#define HCI_OP_LE_LTK_REQUEST_REPLY             0x201AU
#define HCI_OP_LE_LTK_REQUEST_NEGATIVE_REPLY    0x201BU
#define HCI_OP_LE_READ_LOCAL_P256_PUBKEY        0x2025U
#define HCI_OP_LE_GENERATE_DHKEY_V2             0x205EU
#define HCI_OP_LE_GENERATE_DHKEY_V1             0x2026U
#define HCI_OP_LE_ENABLE_ENCRYPTION             0x2019U

/* HCI Event codes. */
#define HCI_EVT_DISCONNECTION_COMPLETE  0x05U
#define HCI_EVT_ENCRYPTION_CHANGE       0x08U
#define HCI_EVT_NUM_COMPLETED_PACKETS   0x13U
#define HCI_EVT_COMMAND_COMPLETE        0x0EU
#define HCI_EVT_COMMAND_STATUS          0x0FU
#define HCI_EVT_LE_META                 0x3EU
#define HCI_EVT_ENCRYPTION_KEY_REFRESH_COMPLETE 0x30U

/* Connection Complete status: the link ended before its first packet. */
#define HCI_STATUS_CONN_NOT_ESTABLISHED 0x3EU

/* LE Create Connection requests sent again after that status. */
#define BT_CONNECT_RETRIES              2U

/* HCI packet types (byte 0 returned by tiku_bt_recv). */
#define HCI_PKT_TYPE_CMD                0x01U
#define HCI_PKT_TYPE_ACL                0x02U
#define HCI_PKT_TYPE_EVENT              0x04U

/* LE Meta subevent codes (event[3] in an HCI_EVT_LE_META frame). */
#define LE_SUBEVT_CONNECTION_COMPLETE   0x01U
#define LE_SUBEVT_ADVERTISING_REPORT    0x02U
#define LE_SUBEVT_DATA_LENGTH_CHANGE    0x07U
#define LE_SUBEVT_ENH_CONNECTION_COMPLETE 0x0AU
/* Phase 14: encryption + P-256 crypto offload async results. */
#define LE_SUBEVT_LONG_TERM_KEY_REQUEST         0x05U
#define LE_SUBEVT_READ_LOCAL_P256_PUBKEY_CPL    0x08U
#define LE_SUBEVT_GENERATE_DHKEY_COMPLETE       0x09U
#define LE_SUBEVT_PHY_UPDATE_COMPLETE           0x0CU
#define LE_SUBEVT_CONN_UPDATE_COMPLETE          0x03U
#define LE_SUBEVT_REMOTE_CONN_PARAM_REQUEST     0x06U

/* LE features (LE Read Local Supported Features, its first two octets). */
#define LE_FEAT_DATA_LENGTH             (1U << 5)
#define LE_FEAT_2M_PHY                  (1U << 8)
#define LE_FEAT_CODED_PHY               (1U << 11)
#define LE_FEAT_EXT_ADV                 (1U << 12)

/* L2CAP fixed-channel IDs (Core Spec Vol 3 Part A 2.1). */
#define L2CAP_CID_ATT                   0x0004U
#define L2CAP_CID_LE_SIGNALING          0x0005U
#define L2CAP_CID_SMP                   0x0006U

/* ATT opcodes (subset; full list in Core Spec Vol 3 Part F 3.4). */
#define ATT_OP_ERROR_RSP                0x01U
#define ATT_OP_EXCHANGE_MTU_REQ         0x02U
#define ATT_OP_EXCHANGE_MTU_RSP         0x03U
#define ATT_OP_FIND_INFORMATION_REQ     0x04U
#define ATT_OP_FIND_INFORMATION_RSP     0x05U
#define ATT_OP_READ_BY_TYPE_REQ         0x08U
#define ATT_OP_READ_BY_TYPE_RSP         0x09U
#define ATT_OP_READ_REQ                 0x0AU
#define ATT_OP_READ_RSP                 0x0BU
#define ATT_OP_READ_BY_GROUP_TYPE_REQ   0x10U
#define ATT_OP_READ_BY_GROUP_TYPE_RSP   0x11U
#define ATT_OP_WRITE_REQ                0x12U
#define ATT_OP_WRITE_RSP                0x13U
#define ATT_OP_WRITE_CMD                0x52U
#define ATT_OP_HANDLE_VALUE_NOTIFY      0x1BU
#define ATT_OP_HANDLE_VALUE_IND         0x1DU
#define ATT_OP_HANDLE_VALUE_CONF        0x1EU

/* ATT error codes used in Error Response (0x01) PDUs. */
#define ATT_ERR_INVALID_HANDLE          0x01U
#define ATT_ERR_READ_NOT_PERMITTED      0x02U
#define ATT_ERR_WRITE_NOT_PERMITTED     0x03U
#define ATT_ERR_REQUEST_NOT_SUPPORTED   0x06U
#define ATT_ERR_ATTRIBUTE_NOT_FOUND     0x0AU

/* SMP opcodes + Pairing Failed reason codes (Core Spec Vol 3 Part H 3.5).
 * Phase 14 added LE Secure Connections Just-Works (peripheral role):
 * Pairing Request → Response → Public Key swap → Confirm + Random
 * exchange → DHKey Check pair, then encryption start via LE LTK
 * Request. Security Request (peripheral→central) is still ignored
 * because this stack is typically the peripheral. */
#define SMP_OP_PAIRING_REQUEST          0x01U
#define SMP_OP_PAIRING_RESPONSE         0x02U
#define SMP_OP_PAIRING_CONFIRM          0x03U
#define SMP_OP_PAIRING_RANDOM           0x04U
#define SMP_OP_PAIRING_FAILED           0x05U
#define SMP_OP_PAIRING_PUBLIC_KEY       0x0CU
#define SMP_OP_PAIRING_DHKEY_CHECK      0x0DU
#define SMP_OP_SECURITY_REQUEST         0x0BU
#define SMP_OP_IDENTITY_INFO            0x08U
#define SMP_OP_IDENTITY_ADDR_INFO       0x09U
#define SMP_OP_SIGNING_INFO             0x0AU
#define SMP_KEYDIST_ID                  0x02U

#define SMP_ERR_PASSKEY_ENTRY_FAILED    0x01U
#define SMP_ERR_PAIRING_NOT_SUPPORTED   0x05U
#define SMP_ERR_CONFIRM_VALUE_FAILED    0x04U
#define SMP_ERR_DHKEY_CHECK_FAILED      0x0BU
#define SMP_ERR_UNSPECIFIED_REASON      0x08U
#define SMP_ERR_INVALID_PARAMETERS      0x0AU
#define SMP_ERR_NUMERIC_COMPARISON_FAILED 0x0CU

/* Association models (Core Spec Vol 3 Part H 2.3.5.1): Just Works, numeric
 * comparison, and passkey entry by who types the passkey. */
#define SMP_JUST_WORKS                  0U
#define SMP_NUMERIC                     1U
#define SMP_PASSKEY_INIT_TYPES          2U   /* the responder shows it */
#define SMP_PASSKEY_RESP_TYPES          3U   /* the initiator shows it */
#define SMP_PASSKEY_BOTH_TYPE           4U

/* A passkey is confirmed a bit a round, its 20 bits from the least
 * significant. */
#define SMP_PASSKEY_ROUNDS              20U

/* AuthReq bits (Pairing Request/Response octet 3). */
#define SMP_AUTHREQ_BONDING_MASK        0x03U
#define SMP_AUTHREQ_MITM                0x04U
#define SMP_AUTHREQ_SC                  0x08U

/* SMP session lifecycle (Phase 14 Just-Works LE-SC, peripheral side).
 * Each peripheral session walks: WAITING_PUBKEY (after sending Pairing
 * Response) → WAITING_CONFIRM (after receiving the peer pubkey -- but in
 * Just-Works the peer waits for the local confirm, so this state is brief
 * on peripheral) → WAITING_RANDOM (after sending that confirm) →
 * WAITING_DHCHECK (after exchanging randoms) → ENCRYPTING (LTK
 * Request reply sent) → ENCRYPTED (encryption-change OK). The IDLE
 * state is the "no pairing in flight" terminal state and lets the
 * bond_save -> link-encryption restart cleanly. */
typedef enum {
    SMP_IDLE          = 0U,
    SMP_WAITING_PUBKEY,
    SMP_WAITING_CONFIRM,
    SMP_WAITING_RANDOM,
    SMP_WAITING_DHCHECK,
    SMP_ENCRYPTING,
    SMP_ENCRYPTED,
} smp_state_t;

/* Bluetooth SIG-assigned 16-bit UUIDs used in the minimal table. */
#define UUID_PRIMARY_SERVICE            0x2800U
#define UUID_CHARACTERISTIC             0x2803U
#define UUID_CCCD                       0x2902U
#define UUID_GAP_SERVICE                0x1800U
#define UUID_GATT_SERVICE               0x1801U
#define UUID_DEVICE_NAME                0x2A00U
#define UUID_APPEARANCE                 0x2A01U
#define UUID_SERVICE_CHANGED            0x2A05U

/* Service Changed in the GATT service: its value handle, which the
 * indication names, and its CCCD's.  A bond keeps the peer's choice to be
 * told (BT_BOND_F_SC) and, in its top 16 bits, the digest of the layout it
 * last saw; a changed digest on a bonded reconnect is indicated. */
#define BT_SC_VALUE_HANDLE              0x0008U
#define BT_BOND_F_SC                    (1UL << 8)
#define BT_BOND_DIGEST_POS              16U

/* Demo "Tiku Stats" service + uptime characteristic. Vendor-allocated
 * 16-bit UUIDs in the 0xF000+ space (reserved for vendor use per
 * Bluetooth SIG assigned-numbers convention). Real production
 * services should use a 128-bit UUID, which Phase 11.x will add. */
#define UUID_TIKU_STATS_SERVICE         0xF100U
#define UUID_TIKU_UPTIME_CHAR           0xF101U

/* Characteristic property bits (Core Spec Vol 3 Part G 3.3.1.1). */
#define ATT_PROP_READ                   0x02U
#define ATT_PROP_INDICATE               0x20U

/* Default ATT MTU per spec (Core Spec Vol 3 Part F 3.4.2). The chip's
 * BT firmware may permit larger via Exchange MTU; this caps at 23 for
 * the demo because that's all the GAP service replies need to fit. */
#define ATT_MTU_DEFAULT                 23U

/* AD record types (from "Generic Access Profile" assigned numbers). */
#define AD_TYPE_FLAGS                   0x01U
#define AD_TYPE_INCOMPLETE_LOCAL_NAME   0x08U
#define AD_TYPE_COMPLETE_LOCAL_NAME     0x09U

/* AD Flags value sent in the advertising data:
 *  bit 1 = LE General Discoverable Mode
 *  bit 2 = BR/EDR Not Supported (LE-only device) */
#define AD_FLAGS_LE_GENERAL_DISC        0x06U

/*---------------------------------------------------------------------------*/
/* Module-scope scratch buffer                                               */
/*---------------------------------------------------------------------------*/
/*
 * HCI command construction (1 type byte + 3-byte header + up to 255
 * bytes of params) needs a ~260-byte buffer. Keeping it as a local
 * would inflate the runner / shell stack frames; making it file-scope
 * keeps the stack frames small at the cost of non-reentrancy. Safe
 * under TikuOS's cooperative scheduler because:
 *
 *   - bt_hci_cmd_response never PT_YIELDs inside;
 *   - only one BT-side caller is active at a time (the shell process
 *     when running `bt scan / advertise / status`, or the runner
 *     during bring-up + tiku_bt_poll).
 *
 * The buffer is allocated from a tiku_arena (id=0xB1) at init time
 * rather than living as a static .bss array, so `ps` / region
 * listings see BT's memory budget rather than the buffer being an
 * invisible static. The transport has its own arena (id=0xB2) for
 * its ring-staging scratch.
 *
 * If a future caller needs to invoke this from an ISR or a second
 * process, switch to a per-call arena allocation.
 */
#define BT_SCRATCH_CMD_SIZE   260U
#define BT_ARENA_BYTES        (BT_SCRATCH_CMD_SIZE + 32U /* alignment slack */)

#if !defined(PLATFORM_ESP32C6) && !defined(PLATFORM_ESP32S31) &&                                   \
    !defined(TIKU_BOARD_ESP32_P4X_FUNCTION_EV_BOARD) && !(TIKU_DRV_BLE_IPC_ENABLE + 0)
static uint8_t       bt_arena_buf[BT_ARENA_BYTES] __attribute__((aligned(4)));
#endif
static tiku_arena_t  bt_arena;
static uint8_t      *bt_scratch_cmd;

/* The largest HCI packet a controller sends: an event (3 + 255 bytes) or an
 * ACL packet of up to a 251-byte link-layer payload. */
#define BT_PKT_MAX            260U

/* The largest ATT PDU the stack sends or takes, and the L2CAP PDU it rides
 * in: one 251-byte link-layer payload once the data length is extended. */
#define BT_ATT_MTU_MAX        247U
#define BT_L2CAP_MAX          (4U + BT_ATT_MTU_MAX)

/* LE's smallest link-layer payload, the length every link starts with, and
 * its largest, with the time that takes on the 1M PHY in microseconds. */
#define BT_LL_OCTETS_MIN      27U
#define BT_LL_OCTETS_MAX      251U
#define BT_LL_TIME_MAX        2120U

/*
 * Packets come in through one of these by nesting depth.  A handler that
 * waits on the controller (a command's reply, a free ACL buffer) takes the
 * packets that arrive meanwhile into the next buffer, so the one it is
 * reading stays intact.  The stack nests at most this deep.
 */
#define BT_RX_DEPTH           3U
static uint8_t bt_rx_buf[BT_RX_DEPTH][BT_PKT_MAX];
static uint8_t bt_rx_depth;

static struct {
    uint8_t  ready;         /* 1 after tiku_bt_init() completes */

    /* Cached chip identity (filled by phase 6.D queries). bd_addr[0..5]
     * being all zero is taken as "identity not yet cached" since real
     * BD_ADDRs from any vendor have at least one non-zero byte (the
     * OUI). Avoids an extra info_ready flag. */
    uint8_t                 bd_addr[6];       /* MSB-first print order */
    uint8_t                 addr_type;        /* 0 public, 1 random static */
    tiku_bt_version_t version;

    /* Phase 7 — GAP advertising state. The name is cached because
     * the ATT layer needs to serve it back when a peer reads the
     * GAP service's Device Name characteristic (handle 0x0003). */
    uint8_t  advertising;
    uint8_t  adv_name_len;
    char     adv_name[TIKU_BT_ADV_NAME_MAX];

    /* A central's LE Create Connection in flight: its Connection
     * Complete (or failure) is still to come.  The peer it names, and
     * the requests left to send again should the link not establish. */
    uint8_t                    connecting;
    uint8_t                    conn_peer[6];     /* MSB-first print order */
    uint8_t                    conn_peer_type;
#if (TIKU_BT_CONNECT_RETRY + 0)
    uint8_t                    conn_retries;
#endif
#if (TIKU_BT_LINK_UPDATE + 0) || (TIKU_BT_EXTENDED + 0)
    /* The controller's LE features, its first two octets (LE_FEAT_*). */
    uint16_t                   le_feat;
#endif
#if (TIKU_BT_PRIVACY + 0)
    /* The resolvable private address made last (MSB-first), whether the
     * controller holds it, and the second it was made. */
    uint8_t                    rpa[6];
    uint8_t                    rpa_live;
    uint32_t                   rpa_at;
#endif
#if (TIKU_BT_PASSKEY + 0)
    /* What a pairing waits on the user for (TIKU_BT_AUTH_*), on which
     * link, and the number it shows. */
    uint8_t                    auth_need;
    uint8_t                    auth_conn;
    uint32_t                   auth_number;
#endif

    /* Phase 8 — GAP scanning state + dedup'd results cache. */
    uint8_t                    scanning;
    uint8_t                    scan_count;
    tiku_bt_scan_entry_t scan[TIKU_BT_SCAN_MAX];
    char                       scan_prefix[TIKU_BT_SCAN_NAME_MAX];
    uint8_t                    scan_prefix_len;  /* 0: cache every device */
#if (TIKU_BT_EXTENDED + 0)
    uint8_t ext_commands;
    uint8_t extra_advertising, extra_private;
    uint32_t extra_address_at[TIKU_BT_ADV_SET_MAX];
    uint8_t adv_primary;       /* zero selects legacy PDUs */
    uint8_t adv_secondary;
    int8_t adv_tx_power;
    uint8_t conn_phy;
    uint8_t scan_fault;
    struct {
        uint8_t active;
        uint8_t discard;
        uint8_t key[11];       /* properties, address, PHYs and SID */
        uint8_t len;
        uint8_t data[TIKU_BT_EXT_ADV_MAX];
    } fragments[2];
#endif
#if (TIKU_BT_PERIODIC + 0)
    /* The periodic sync: what the application reads, the controller's
     * handle, and the report under way: its length so far and its first
     * bytes. */
    uint8_t periodic_sets;     /* sets whose periodic train is enabled */
    tiku_bt_periodic_sync_t psync;
    uint16_t psync_handle;
    uint16_t psync_len;
    uint8_t  psync_data[TIKU_BT_PERIODIC_KEEP];
#endif

    /* Phase 9 — active LE connections. `in_use` is 0 for free slots,
     * 1 for live links. ATT context (current_mtu) is per-connection
     * because Exchange MTU only affects the requester's link. */
    struct {
        uint8_t                    in_use;
        uint8_t                    acl_inflight;
        /* info.tx_octets is the payload the link layer sends per PDU (Data
         * Length Change): every outgoing ACL fragment fits one, since the
         * EM9305 does not split a packet the PDU cannot carry. */
        tiku_bt_connection_t info;
        /* An L2CAP PDU arriving in ACL fragments: its length (0: none
         * open) and the bytes in so far. */
        uint16_t                   rx_need;
        uint16_t                   rx_len;
        uint8_t                    rx_buf[BT_L2CAP_MAX];
#if (TIKU_BT_LINK_UPDATE + 0)
        /* The data length, PHY and MTU requests are still to send. */
        uint8_t                    upd_due;
#endif
#if (TIKU_BT_PRIVACY + 0)
        /* The address this end used on the link, as pairing names it. */
        uint8_t                    own_type;
        uint8_t                    own_addr[6];      /* MSB-first */
#endif
#if (TIKU_BT_SERVICE_CHANGED + 0)
        /* The peer's Service Changed CCCD (bit 1: indications), and
         * whether an indication waits for its confirmation. */
        uint16_t                   sc_cccd;
        uint8_t                    sc_waiting;
#endif
    } conns[TIKU_BT_CONN_MAX];

    /* ACL flow control: the payload one HCI ACL packet carries and the
     * packets the controller buffers (0: unknown, no limit), and how many it
     * holds unsent; Number Of Completed Packets hands them back. */
    uint16_t  acl_len;
    uint8_t   acl_num;
    uint8_t   acl_inflight;

    /* Phase 11 — user-registered services. user_svc_count grows on
     * tiku_bt_register_service() and is capped at
     * TIKU_BT_SVC_MAX. user_svc[k] points to caller-owned
     * storage; callers must keep the tiku_bt_service_t alive. */
    uint8_t                              user_svc_count;
    const tiku_bt_service_t       *user_svc[TIKU_BT_SVC_MAX];

    /* Subscription values belong to one connection and characteristic. */
    uint8_t   cccd_count;
    const tiku_bt_char_t *cccd_char[TIKU_BT_CHAR_MAX];
    uint16_t  cccd_value[TIKU_BT_CONN_MAX][TIKU_BT_CHAR_MAX];

    /* Per-char Characteristic Declaration value scratch: properties,
     * value handle (2) and the characteristic's UUID (2 or 16 bytes).
     * Filled at snapshot time because value_handle depends on the
     * order of registration; can't be a static const. */
    uint8_t   char_decl_buf[TIKU_BT_CHAR_MAX][19];

    /* Advertising as last started, for the re-advertise after a link
     * drops: ADV_IND or ADV_NONCONN_IND, and the service UUID the scan
     * response lists (NULL: none). */
    uint8_t        adv_type;
    const uint8_t *adv_uuid128;
    uint8_t        adv_wanted;   /* 1 from a start until a stop */

    /* Legacy advertising reports for the broadcast facade's observer. */
    tiku_bt_adv_hook_t adv_hook;

    /* Phase 14 — per-connection SMP session state (one parallel slot
     * per conns[] slot). Lives outside conns[] so the bookkeeping is
     * easy to clear on disconnect without disturbing the connection
     * table fields, and to keep the per-link cost (~180 B / link)
     * visible. */
    struct {
        uint8_t  state;             /* smp_state_t */
        uint8_t  have_pubkey;       /* 1 once chip returned the P-256 pubkey  */
        uint8_t  have_dhkey;        /* 1 once chip handed back DHKey */
        uint8_t  have_peer_pubkey;  /* 1 once the SMP Public Key arrived */
        uint8_t  have_peer_random;  /* 1 once the SMP Random arrived  */
        uint8_t  pending_pubkey_tx; /* 1 if local pubkey is queued to send */
        uint8_t  pending_f5;        /* 1 if f5/LTK derivation is pending DHKey */
        uint8_t  peer_pubkey[64];   /* LE byte order, X(32) || Y(32)        */
        uint8_t  local_pubkey[64];
        uint8_t  dhkey[32];         /* LE byte order from chip              */
        uint8_t  peer_nonce[16];    /* Na (central)                          */
        uint8_t  local_nonce[16];   /* Nb (local, peripheral)                */
        uint8_t  ltk[16];
        uint8_t  mackey[16];
        /* IO capability, OOB flag, AuthReq as on the wire: f6 takes them
         * so, the least significant octet first. */
        uint8_t  peer_iocap[3];     /* the peer's, from its Request/Response */
        uint8_t  own_iocap[3];      /* ours, as sent                         */
        /* Keys to distribute once the link is encrypted (SMP_KEYDIST_ID):
         * this end's, sent after the peer's when this end initiated. */
        uint8_t  own_keys;
#if (TIKU_BT_PRIVACY + 0)
        uint8_t  peer_keys;         /* the peer's, still to come             */
        uint8_t  have_irk;          /* its Identity Information is in        */
        uint8_t  peer_irk[16];
#endif
#if (TIKU_BT_PASSKEY + 0)
        uint8_t  method;            /* SMP_JUST_WORKS ... SMP_PASSKEY_*      */
        uint8_t  round;             /* the passkey bit being confirmed       */
        uint8_t  have_passkey;      /* shown, or typed                       */
        uint8_t  confirm_sent;      /* this round's confirm is out           */
        uint8_t  held_confirm;      /* a responder's Cai waits on the passkey */
        uint8_t  user_ok;           /* the numbers compared, or no need      */
        uint32_t passkey;
#endif
        uint8_t  peer_check[16];    /* Ea, when it beats the DHKey           */
        uint8_t  have_peer_check;   /* 1 while that Ea waits for f5          */
        uint8_t  peer_addr_le[6];   /* LE-order copy of peer addr            */
        uint8_t  peer_addr_type;    /* 0 public, 1 random                    */
        /* The initiator's side (this end is the central): the Pairing
         * Response is in, the local key sent, the peer's confirm Cb. */
        uint8_t  initiator;
        uint8_t  got_response;
        uint8_t  pka_sent;
        uint8_t  dhkey_requested;   /* 1 once the DHKey is asked for */
        uint8_t  peer_confirm[16];
    } smp[TIKU_BT_CONN_MAX];

    /* Crypto the controller lacks, done here instead (a build with
     * TIKU_BT_SW_CRYPTO): AES-128 (it has no LE Encrypt) and P-256 (no LE
     * Read Local P-256 Public Key), the latter found out at the first
     * pairing. */
    uint8_t  sw_aes;
    uint8_t  sw_p256;
#if TIKU_BT_CONN_MAX > 1
    uint8_t pubkey_owner, dhkey_owner;
#endif
} bt_state;

/*---------------------------------------------------------------------------*/
/* HCI send / recv / is_ready — vtable indirection                           */
/*---------------------------------------------------------------------------*/

int tiku_bt_send(const uint8_t *packet, uint16_t len)
{
    if (!g_bt_transport) return TIKU_DRV_ERR_NOT_PRESENT;
    return g_bt_transport->send(packet, len);
}

int tiku_bt_recv(uint8_t *out, uint16_t out_max)
{
    if (!g_bt_transport) return 0;
    return g_bt_transport->recv(out, out_max);
}

int tiku_bt_is_ready(void)
{
    return (g_bt_transport && g_bt_transport->is_ready()
            && bt_state.ready) ? 1 : 0;
}

/*---------------------------------------------------------------------------*/
/* Connection table (phase 9) helpers                                        */
/*---------------------------------------------------------------------------*/

/** Find a connection slot by handle. Returns its index or -1. */
static int bt_conn_find(uint16_t handle)
{
    uint8_t i;
    for (i = 0U; i < TIKU_BT_CONN_MAX; ++i) {
        if (bt_state.conns[i].in_use
            && bt_state.conns[i].info.handle == handle) {
            return (int)i;
        }
    }
    return -1;
}

/** Allocate a free connection slot. Returns its index or -1. */
static int bt_conn_alloc(void)
{
    uint8_t i;
    for (i = 0U; i < TIKU_BT_CONN_MAX; ++i) {
        if (bt_state.conns[i].in_use == 0U) return (int)i;
    }
    return -1;
}

/** Return 1 if at least one connection is active. */
static int bt_any_connection(void)
{
    uint8_t i;
    for (i = 0U; i < TIKU_BT_CONN_MAX; ++i) {
        if (bt_state.conns[i].in_use) return 1;
    }
    return 0;
}

/*---------------------------------------------------------------------------*/
/* ACL / L2CAP send (phase 10)                                               */
/*---------------------------------------------------------------------------*/

/*
 * An L2CAP PDU goes out as one or more HCI ACL packets, each at most what
 * the controller's ACL buffer and the link layer's PDU hold.  The first
 * carries PB=00 (the start of a non-flushable PDU, the start value a host
 * sends on LE-U), the rest PB=01 (continuing).  Each takes one of the
 * controller's ACL buffers; with none free the stack waits for Number Of
 * Completed Packets.
 */

static int bt_rx_one(void);
static void bt_transport_wait(uint16_t ms);                /* fwd */

/**
 * @brief The largest ACL payload one HCI packet carries on @p conn_idx's
 *        link: the link layer's PDU, within the controller's ACL buffer.
 */
static uint16_t bt_acl_frag_max(int conn_idx)
{
    uint16_t m = BT_LL_OCTETS_MIN;

    if (conn_idx >= 0 && bt_state.conns[conn_idx].info.tx_octets > m) {
        m = bt_state.conns[conn_idx].info.tx_octets;
    }
    if (bt_state.acl_len != 0U && bt_state.acl_len < m) {
        m = bt_state.acl_len;
    }
    return m;
}

/** @brief Wait up to one second for controller credit without discarding other links' debt. */
static int bt_acl_credit_wait(void)
{
    unsigned polls = 0U;
    while (bt_state.acl_num != 0U && bt_state.acl_inflight >= bt_state.acl_num) {
        if (polls++ >= 200U) return TIKU_BT_ERR_BUSY;
        if (bt_rx_one() <= 0)
            bt_transport_wait(5U);
    }
    return TIKU_DRV_OK;
}

/**
 * @brief Send one L2CAP PDU over the named connection
 *
 * @param handle   Chip-assigned connection handle (12 bits)
 * @param cid      L2CAP channel ID (e.g. L2CAP_CID_ATT)
 * @param payload  Bytes of the L2CAP payload (the ATT/SMP PDU)
 * @param len      Payload length in bytes, at most BT_ATT_MTU_MAX
 * @return TIKU_DRV_OK on send success.
 */
static int bt_send_acl(uint16_t handle, uint16_t cid,
                       const uint8_t *payload, uint16_t len)
{
    /* Each packet: [0] 0x02 (ACL), [1..2] handle(12) | PB(2) | BC(2),
     * [3..4] its data length, [5..] the next bytes of the L2CAP PDU, which
     * is length(2) + CID(2) + payload. */
    uint8_t  pkt[5U + BT_L2CAP_MAX];
    uint8_t  hdr[4];
    uint16_t total = (uint16_t)(4U + len);
    int conn_idx = bt_conn_find(handle);
    uint16_t frag  = bt_acl_frag_max(conn_idx);
    uint16_t off   = 0U;

    if (len > BT_ATT_MTU_MAX || conn_idx < 0) return TIKU_DRV_ERR_INVALID;
    hdr[0] = (uint8_t)(len & 0xFFU);
    hdr[1] = (uint8_t)((len >> 8) & 0xFFU);
    hdr[2] = (uint8_t)(cid & 0xFFU);
    hdr[3] = (uint8_t)((cid >> 8) & 0xFFU);
    while (off < total) {
        uint16_t n  = (uint16_t)(total - off);
        uint16_t hf = (uint16_t)(handle & 0x0FFFU);
        uint16_t k;
        int      rc;

        if (n > frag) n = frag;
        if (off != 0U) hf = (uint16_t)(hf | (0x1U << 12));   /* PB=01 */
        pkt[0] = HCI_PKT_TYPE_ACL;
        pkt[1] = (uint8_t)(hf & 0xFFU);
        pkt[2] = (uint8_t)((hf >> 8) & 0xFFU);
        pkt[3] = (uint8_t)(n & 0xFFU);
        pkt[4] = (uint8_t)((n >> 8) & 0xFFU);
        for (k = 0U; k < n; ++k) {
            uint16_t at = (uint16_t)(off + k);
            pkt[5U + k] = (at < 4U) ? hdr[at] : payload[at - 4U];
        }
        rc = bt_acl_credit_wait();
        if (rc != TIKU_DRV_OK) return rc;
        if (!bt_state.conns[conn_idx].in_use || bt_state.conns[conn_idx].info.handle != handle)
            return TIKU_DRV_ERR_NOT_PRESENT;
        rc = tiku_bt_send(pkt, (uint16_t)(5U + n));
        if (rc != TIKU_DRV_OK) return rc;
        if (bt_state.acl_num != 0U) {
            bt_state.acl_inflight++;
            bt_state.conns[conn_idx].acl_inflight++;
        }
        off = (uint16_t)(off + n);
    }
    return TIKU_DRV_OK;
}

/*---------------------------------------------------------------------------*/
/* Minimal ATT attribute table (phase 10)                                    */
/*---------------------------------------------------------------------------*/
/*
 * Nine attributes covering the mandatory GAP service and the GATT service
 * with Service Changed (six, the GATT service bare, when
 * TIKU_BT_SERVICE_CHANGED is off), before any registered service:
 *
 *   0x0001  Primary Service          UUID=0x2800  value=0x1800 (GAP)
 *   0x0002  Characteristic Decl      UUID=0x2803  value=[READ, 0x0003, 0x2A00]
 *   0x0003  Device Name              UUID=0x2A00  value=adv_name
 *   0x0004  Characteristic Decl      UUID=0x2803  value=[READ, 0x0005, 0x2A01]
 *   0x0005  Appearance               UUID=0x2A01  value=0x0000 (Unknown)
 *   0x0006  Primary Service          UUID=0x2800  value=0x1801 (GATT)
 *   0x0007  Characteristic Decl      UUID=0x2803  value=[IND, 0x0008, 0x2A05]
 *   0x0008  Service Changed          UUID=0x2A05  (indicated, not read)
 *   0x0009  CCCD                     UUID=0x2902  per connection
 *
 * The attribute table is built dynamically when the first ATT
 * request arrives because attribute 0x0003 (Device Name) needs to
 * reflect whatever bt_advertise_setup cached as adv_name. That keeps
 * the on-air identity consistent with what the advertise step set.
 */

/* Maximum attributes ever in the snapshot table. Sized for:
 *   - 9 built-in (GAP service + 2 chars × {decl+value} + GATT service
 *     with Service Changed: decl, value, CCCD)
 *   - For each user char: 2 (decl+value) or 3 (with CCCD)
 *   - 8 user chars * 3 = 24 worst case
 * 35 leaves headroom. */
#define ATT_HANDLE_MAX                  35U

/*
 * Built fresh in bt_att_snapshot every time an ATT request arrives.
 * One of three value sources is active per row:
 * - @p value + @p value_len  static bytes (services, char decls,
 * built-in Device Name etc.)
 * - @p char_ref              user characteristic with read/write
 * callbacks (or its own static value)
 * - @p cccd_ref              points into bt_state.cccd_value[]
 * for a CCCD attribute (read returns
 * the 2 bytes; write updates them)
 * Read/write dispatch in bt_att_handle_read / bt_att_handle_write
 * picks the active source by checking pointers in priority order:
 * cccd_ref → char_ref → static value.  An attribute's type is the
 * 16-bit @p uuid, or @p uuid128 when that is set.
 */

/**
 * @brief One row of the per-request attribute snapshot
 */
typedef struct {
    uint16_t                          handle;
    uint16_t                          uuid;
    const uint8_t                    *uuid128;
    const uint8_t                    *value;
    uint8_t                           value_len;
    const tiku_bt_char_t       *char_ref;
    uint16_t                         *cccd_ref;
} bt_att_entry_t;

/* The snapshot the request handlers share.  Each reads it and replies
 * last, so a request handled while one waits to send rebuilds it the
 * same way without harm. */
static bt_att_entry_t bt_att_table[ATT_HANDLE_MAX];

#if (TIKU_BT_SERVICE_CHANGED + 0)
/* Service Changed: the helpers live beside the bond store at the bottom. */
static void bt_sc_remember(uint8_t conn_idx);
static void bt_sc_indicate(uint8_t conn_idx);
static void bt_sc_confirmed(uint8_t conn_idx);
static void bt_sc_on_encrypted(uint8_t conn_idx);
#endif

/* The central's connect request: beside the GATT client at the bottom. */
static int  bt_create_connection(void);
#if (TIKU_BT_CONNECT_RETRY + 0)
static void bt_connect_again(void);
#endif

/* The Bluetooth Base UUID, little-endian: the 16-bit UUID xxxx is
 * 0000xxxx-0000-1000-8000-00805F9B34FB, its bytes at [12] and [13]. */
static const uint8_t bt_uuid_base[16] = {
    0xFBU, 0x34U, 0x9BU, 0x5FU, 0x80U, 0x00U, 0x00U, 0x80U,
    0x00U, 0x10U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U
};

/** @brief Byte @p k (0..15) of @p e's type as a 128-bit UUID. */
static uint8_t bt_att_type_byte(const bt_att_entry_t *e, uint8_t k)
{
    if (e->uuid128 != (const uint8_t *)0) return e->uuid128[k];
    if (k == 12U) return (uint8_t)(e->uuid & 0xFFU);
    if (k == 13U) return (uint8_t)((e->uuid >> 8) & 0xFFU);
    return bt_uuid_base[k];
}

/**
 * @brief 1 when attribute @p e has the type @p t, given as a 16-bit UUID
 *        (@p tlen 2) or a 128-bit one (@p tlen 16), little-endian.
 */
static int bt_att_type_is(const bt_att_entry_t *e, const uint8_t *t,
                          uint16_t tlen)
{
    uint8_t k;

    if (tlen == 2U && e->uuid128 == (const uint8_t *)0) {
        return e->uuid == (uint16_t)(t[0] | ((uint16_t)t[1] << 8));
    }
    for (k = 0U; k < 16U; ++k) {
        uint8_t want;
        if (tlen == 16U) {
            want = t[k];
        } else if (tlen == 2U) {
            want = (k == 12U) ? t[0] : (k == 13U) ? t[1] : bt_uuid_base[k];
        } else {
            return 0;
        }
        if (bt_att_type_byte(e, k) != want) return 0;
    }
    return 1;
}

/* Value payloads for the static (non-name) attributes. The two
 * Characteristic Declarations encode {properties, value_handle, char_uuid}. */
static const uint8_t att_val_gap_svc[2]   = { 0x00U, 0x18U }; /* 0x1800 LE */
static const uint8_t att_val_gatt_svc[2]  = { 0x01U, 0x18U }; /* 0x1801 LE */
static const uint8_t att_val_appearance[2] = { 0x00U, 0x00U };
static const uint8_t att_val_char_devname[5] = {
    ATT_PROP_READ,           /* properties */
    0x03U, 0x00U,            /* value handle 0x0003 LE */
    0x00U, 0x2AU,            /* char UUID    0x2A00 LE */
};
static const uint8_t att_val_char_appear[5] = {
    ATT_PROP_READ,
    0x05U, 0x00U,            /* value handle 0x0005 LE */
    0x01U, 0x2AU,            /* char UUID    0x2A01 LE */
};
#if (TIKU_BT_SERVICE_CHANGED + 0)
static const uint8_t att_val_char_svc_changed[5] = {
    ATT_PROP_INDICATE,       /* indicate only: the value is not read */
    0x08U, 0x00U,            /* value handle 0x0008 LE */
    0x05U, 0x2AU,            /* char UUID    0x2A05 LE */
};
/* The range a Service Changed indication names: every handle. */
static const uint8_t att_val_svc_changed[4] = { 0x01U, 0x00U, 0xFFU, 0xFFU };
/* The Service Changed CCCD row points here; the read and write handlers
 * use the requesting connection's own value instead. */
static uint16_t bt_sc_cccd_row;
#endif

/** Find or assign the CCCD slot for characteristic @p c. Returns -1 if
 *  the pool is exhausted. CCCD slots are created lazily on the first
 *  snapshot that sees a notify-capable char. */
static int bt_cccd_slot_for(const tiku_bt_char_t *c)
{
    uint8_t i;
    for (i = 0U; i < bt_state.cccd_count; ++i) {
        if (bt_state.cccd_char[i] == c) return (int)i;
    }
    if (bt_state.cccd_count >= TIKU_BT_CHAR_MAX) return -1;
    i = bt_state.cccd_count;
    bt_state.cccd_char[i]  = c;
    for (unsigned link = 0; link < TIKU_BT_CONN_MAX; link++)
        bt_state.cccd_value[link][i] = 0U;
    bt_state.cccd_count = (uint8_t)(bt_state.cccd_count + 1U);
    return (int)i;
}

/** Initialise one attribute row (helper to keep bt_att_snapshot compact). */
static void bt_att_set_static(bt_att_entry_t *e, uint16_t handle,
                              uint16_t uuid, const uint8_t *val,
                              uint8_t len)
{
    e->handle    = handle;
    e->uuid      = uuid;
    e->uuid128   = (const uint8_t *)0;
    e->value     = val;
    e->value_len = len;
    e->char_ref  = (const tiku_bt_char_t *)0;
    e->cccd_ref  = (uint16_t *)0;
}

/*
 * Built-in (always present, handles assigned first):
 * GAP service with Device Name + Appearance
 * GATT stub service (Primary Service Decl only)
 * Then for each registered user service:
 * Primary Service Decl (its UUID: 2 bytes, or the 16 of a 128-bit one)
 * For each characteristic:
 * Char Declaration (5- or 19-byte value in bt_state.char_decl_buf[])
 * Char Value       (refs char def for callbacks / static)
 * If NOTIFY/INDICATE in properties:
 * CCCD attribute (refs bt_state.cccd_value[slot])
 */

/**
 * @brief Build the attribute snapshot from built-in + user services
 *
 * @param out  Destination array, sized for ATT_HANDLE_MAX entries
 * @return Number of entries written
 */
static uint8_t bt_att_snapshot(bt_att_entry_t *out)
{
    static const char default_name[] = "TikuPico";
    uint16_t        h = 1U;
    uint8_t         n = 0U;
    uint8_t         char_buf_slot = 0U;
    uint8_t         svc;
    const uint8_t  *name_bytes;
    uint8_t         name_len;

    if (bt_state.adv_name_len > 0U) {
        name_bytes = (const uint8_t *)bt_state.adv_name;
        name_len   = bt_state.adv_name_len;
    } else {
        name_bytes = (const uint8_t *)default_name;
        name_len   = (uint8_t)(sizeof default_name - 1U);
    }

    /* GAP service: 5 attributes. */
    bt_att_set_static(&out[n++], h++, UUID_PRIMARY_SERVICE,
                      att_val_gap_svc, sizeof att_val_gap_svc);
    bt_att_set_static(&out[n++], h++, UUID_CHARACTERISTIC,
                      att_val_char_devname, sizeof att_val_char_devname);
    bt_att_set_static(&out[n++], h++, UUID_DEVICE_NAME,
                      name_bytes, name_len);
    bt_att_set_static(&out[n++], h++, UUID_CHARACTERISTIC,
                      att_val_char_appear, sizeof att_val_char_appear);
    bt_att_set_static(&out[n++], h++, UUID_APPEARANCE,
                      att_val_appearance, sizeof att_val_appearance);

    /* GATT service: Service Changed, indicate only, and its CCCD. */
    bt_att_set_static(&out[n++], h++, UUID_PRIMARY_SERVICE,
                      att_val_gatt_svc, sizeof att_val_gatt_svc);
#if (TIKU_BT_SERVICE_CHANGED + 0)
    bt_att_set_static(&out[n++], h++, UUID_CHARACTERISTIC,
                      att_val_char_svc_changed,
                      sizeof att_val_char_svc_changed);
    bt_att_set_static(&out[n++], h++, UUID_SERVICE_CHANGED,
                      att_val_svc_changed, sizeof att_val_svc_changed);
    bt_att_set_static(&out[n++], h++, UUID_CCCD, (const uint8_t *)0, 2U);
    out[n - 1U].cccd_ref = &bt_sc_cccd_row;
#endif

    /* User services. */
    for (svc = 0U; svc < bt_state.user_svc_count; ++svc) {
        const tiku_bt_service_t *s = bt_state.user_svc[svc];
        uint8_t  ch;
        /* Primary Service Decl: value = the service UUID, little-endian.
         * A 16-bit one is copied into a char_decl_buf slot; a 128-bit
         * one is the caller's (static) bytes, and its slot stays unused
         * so the limit counts services the same either way. */
        if (char_buf_slot >= TIKU_BT_CHAR_MAX || n >= ATT_HANDLE_MAX) break;
        if (s->uuid128 != (const uint8_t *)0) {
            bt_att_set_static(&out[n++], h++, UUID_PRIMARY_SERVICE,
                              s->uuid128, 16U);
        } else {
            bt_state.char_decl_buf[char_buf_slot][0] =
                (uint8_t)(s->uuid & 0xFFU);
            bt_state.char_decl_buf[char_buf_slot][1] =
                (uint8_t)((s->uuid >> 8) & 0xFFU);
            bt_att_set_static(&out[n++], h++, UUID_PRIMARY_SERVICE,
                              &bt_state.char_decl_buf[char_buf_slot][0], 2U);
        }
        ++char_buf_slot;

        for (ch = 0U; ch < s->char_count && n + 3U <= ATT_HANDLE_MAX; ++ch) {
            const tiku_bt_char_t *c = &s->chars[ch];
            uint16_t value_handle = (uint16_t)(h + 1U);
            uint8_t *decl_bytes;
            uint8_t  decl_len = 5U;
            if (char_buf_slot >= TIKU_BT_CHAR_MAX) break;
            decl_bytes = bt_state.char_decl_buf[char_buf_slot++];
            decl_bytes[0] = c->properties;
            decl_bytes[1] = (uint8_t)(value_handle & 0xFFU);
            decl_bytes[2] = (uint8_t)((value_handle >> 8) & 0xFFU);
            if (c->uuid128 != (const uint8_t *)0) {
                uint8_t k;
                for (k = 0U; k < 16U; ++k) decl_bytes[3U + k] = c->uuid128[k];
                decl_len = 19U;
            } else {
                decl_bytes[3] = (uint8_t)(c->uuid & 0xFFU);
                decl_bytes[4] = (uint8_t)((c->uuid >> 8) & 0xFFU);
            }
            /* Char Decl attribute. */
            bt_att_set_static(&out[n], h++, UUID_CHARACTERISTIC,
                              decl_bytes, decl_len);
            ++n;
            /* Char Value attribute. Static value used as fallback in
             * the read handler when on_read is NULL. */
            out[n].handle    = h++;
            out[n].uuid      = c->uuid;
            out[n].uuid128   = c->uuid128;
            out[n].value     = c->static_value;
            out[n].value_len = (uint8_t)c->static_value_len;
            out[n].char_ref  = c;
            out[n].cccd_ref  = (uint16_t *)0;
            ++n;
            /* CCCD attribute if NOTIFY/INDICATE set. */
            if ((c->properties &
                 (TIKU_BT_PROP_NOTIFY |
                  TIKU_BT_PROP_INDICATE)) != 0U) {
                int slot = bt_cccd_slot_for(c);
                if (slot >= 0) {
                    out[n].handle    = h++;
                    out[n].uuid      = UUID_CCCD;
                    out[n].uuid128   = (const uint8_t *)0;
                    out[n].value     = (const uint8_t *)
                                         &bt_state.cccd_value[0][slot];
                    out[n].value_len = 2U;
                    out[n].char_ref  = (const tiku_bt_char_t *)0;
                    out[n].cccd_ref  = &bt_state.cccd_value[0][slot];
                    ++n;
                }
            }
        }
    }
    return n;
}

/** Find the Char Value attribute of characteristic @p c. Returns -1 if
 *  it is not in the snapshot. */
static int bt_att_find_char(const bt_att_entry_t *table, uint8_t n,
                            const tiku_bt_char_t *c)
{
    uint8_t i;
    for (i = 0U; i < n; ++i) {
        if (table[i].char_ref == c) return (int)i;
    }
    return -1;
}

/** Find the Char Value attribute for a given 16-bit char UUID. Returns
 *  -1 if not present in the snapshot. */
static int bt_att_find_char_value(const bt_att_entry_t *table,
                                  uint8_t n, uint16_t char_uuid)
{
    uint8_t i;
    for (i = 0U; i < n; ++i) {
        if (table[i].char_ref != (const tiku_bt_char_t *)0
            && table[i].uuid128 == (const uint8_t *)0
            && table[i].uuid == char_uuid) {
            return (int)i;
        }
    }
    return -1;
}

/** The ATT MTU of connection @p conn_idx: 23 until an exchange raises it. */
static uint16_t bt_att_mtu(uint8_t conn_idx)
{
    uint16_t m = bt_state.conns[conn_idx].info.att_mtu;
    if (m < ATT_MTU_DEFAULT) m = ATT_MTU_DEFAULT;
    if (m > BT_ATT_MTU_MAX)  m = BT_ATT_MTU_MAX;
    return m;
}

/*---------------------------------------------------------------------------*/
/* ATT request handlers (phase 10)                                           */
/*---------------------------------------------------------------------------*/

/** Send an ATT Error Response (opcode 0x01) on @p conn_idx. */
static void bt_att_send_error(uint8_t conn_idx, uint8_t req_op,
                              uint16_t handle, uint8_t err)
{
    uint8_t rsp[5];
    rsp[0] = ATT_OP_ERROR_RSP;
    rsp[1] = req_op;
    rsp[2] = (uint8_t)(handle & 0xFFU);
    rsp[3] = (uint8_t)((handle >> 8) & 0xFFU);
    rsp[4] = err;
    (void)bt_send_acl(bt_state.conns[conn_idx].info.handle,
                      L2CAP_CID_ATT, rsp, sizeof rsp);
}

/**
 * @brief Handle ATT Exchange MTU Request (opcode 0x02)
 *
 * Request layout: opcode(1) + client_rx_mtu(2 LE). The reply offers
 * BT_ATT_MTU_MAX, and the link then uses the smaller of the two (never
 * below the default 23).
 *
 * @param conn_idx  Connection table index
 * @param pdu       ATT PDU bytes (opcode at [0])
 * @param len       Length of @p pdu in bytes
 */
static void bt_att_handle_mtu(uint8_t conn_idx, const uint8_t *pdu,
                              uint16_t len)
{
    uint8_t  rsp[3];
    uint16_t client_mtu;
    uint16_t mtu;

    if (len < 3U) {
        bt_att_send_error(conn_idx, ATT_OP_EXCHANGE_MTU_REQ, 0U,
                          ATT_ERR_REQUEST_NOT_SUPPORTED);
        return;
    }
    client_mtu = (uint16_t)(pdu[1] | ((uint16_t)pdu[2] << 8));
    mtu = (client_mtu < BT_ATT_MTU_MAX) ? client_mtu : BT_ATT_MTU_MAX;
    if (mtu < ATT_MTU_DEFAULT) mtu = ATT_MTU_DEFAULT;
    TIKU_BT_PRINTF("p10.att: Exchange MTU req client=%u -> MTU %u\n",
                    client_mtu, mtu);
    rsp[0] = ATT_OP_EXCHANGE_MTU_RSP;
    rsp[1] = (uint8_t)(BT_ATT_MTU_MAX & 0xFFU);
    rsp[2] = (uint8_t)((BT_ATT_MTU_MAX >> 8) & 0xFFU);
    /* The response goes out at the old MTU; the new one holds after. */
    (void)bt_send_acl(bt_state.conns[conn_idx].info.handle,
                      L2CAP_CID_ATT, rsp, sizeof rsp);
    bt_state.conns[conn_idx].info.att_mtu = mtu;
}

/*
 * Used by clients to enumerate Primary Service declarations. The
 * request gives a handle range + group UUID (0x2800); the reply is a
 * list of {start_handle, end_handle, service_uuid} tuples for matching
 * attributes in range, all of one length (2- or 16-byte UUIDs), as
 * many as the MTU holds.  The client asks again from past the last.
 */

/**
 * @brief Handle ATT Read By Group Type Request (opcode 0x10)
 *
 * @param conn_idx  Connection table index
 * @param pdu       ATT PDU bytes
 * @param len       Length of @p pdu in bytes
 */
static void bt_att_handle_read_by_group(uint8_t conn_idx,
                                        const uint8_t *pdu, uint16_t len)
{
    bt_att_entry_t primary_type;
    uint16_t start_h, end_h;
    uint8_t  n_attrs;
    uint8_t  rsp[BT_ATT_MTU_MAX];
    uint16_t mtu = bt_att_mtu(conn_idx);
    uint16_t off = 2U;
    uint8_t  rec_len = 0U;
    uint8_t  i;

    if (len != 7U && len != 21U) {
        bt_att_send_error(conn_idx, ATT_OP_READ_BY_GROUP_TYPE_REQ, 0U,
                          ATT_ERR_REQUEST_NOT_SUPPORTED);
        return;
    }
    start_h = (uint16_t)(pdu[1] | ((uint16_t)pdu[2] << 8));
    end_h   = (uint16_t)(pdu[3] | ((uint16_t)pdu[4] << 8));
    TIKU_BT_PRINTF("p10.att: Read By Group Type range 0x%04x..0x%04x\n",
                    start_h, end_h);
    bt_att_set_static(&primary_type, 0U, UUID_PRIMARY_SERVICE,
                      (const uint8_t *)0, 0U);
    if (!bt_att_type_is(&primary_type, &pdu[5], (uint16_t)(len - 5U))) {
        bt_att_send_error(conn_idx, ATT_OP_READ_BY_GROUP_TYPE_REQ,
                          start_h, ATT_ERR_ATTRIBUTE_NOT_FOUND);
        return;
    }

    n_attrs = bt_att_snapshot(bt_att_table);
    rsp[0] = ATT_OP_READ_BY_GROUP_TYPE_RSP;
    for (i = 0U; i < n_attrs; ++i) {
        const bt_att_entry_t *e = &bt_att_table[i];
        uint16_t end_grp;
        uint8_t  j;

        if (e->uuid != UUID_PRIMARY_SERVICE || e->uuid128 != 0) continue;
        if (e->handle < start_h || e->handle > end_h) continue;
        if (rec_len == 0U) {
            rec_len = (uint8_t)(4U + e->value_len);
            rsp[1]  = rec_len;
        } else if ((uint8_t)(4U + e->value_len) != rec_len) {
            break;                       /* one entry length per reply */
        }
        if (off + rec_len > mtu) break;
        /* The group ends before the next service, or at the last
         * attribute. */
        end_grp = bt_att_table[n_attrs - 1U].handle;
        for (j = (uint8_t)(i + 1U); j < n_attrs; ++j) {
            if (bt_att_table[j].uuid == UUID_PRIMARY_SERVICE
                && bt_att_table[j].uuid128 == (const uint8_t *)0) {
                end_grp = (uint16_t)(bt_att_table[j].handle - 1U);
                break;
            }
        }
        rsp[off++] = (uint8_t)(e->handle & 0xFFU);
        rsp[off++] = (uint8_t)((e->handle >> 8) & 0xFFU);
        rsp[off++] = (uint8_t)(end_grp & 0xFFU);
        rsp[off++] = (uint8_t)((end_grp >> 8) & 0xFFU);
        for (j = 0U; j < e->value_len; ++j) rsp[off++] = e->value[j];
    }
    if (rec_len == 0U) {
        bt_att_send_error(conn_idx, ATT_OP_READ_BY_GROUP_TYPE_REQ,
                          start_h, ATT_ERR_ATTRIBUTE_NOT_FOUND);
        return;
    }
    (void)bt_send_acl(bt_state.conns[conn_idx].info.handle,
                      L2CAP_CID_ATT, rsp, off);
}

/**
 * @brief Handle ATT Read By Type Request (opcode 0x08)
 *
 * Enumerates a service's Characteristic declarations (a 16- or 128-bit
 * type): {attr_handle, value} pairs in range, of one length, as many as
 * the MTU holds.
 *
 * @param conn_idx  Connection table index
 * @param pdu       ATT PDU bytes
 * @param len       Length of @p pdu in bytes
 */
static void bt_att_handle_read_by_type(uint8_t conn_idx,
                                       const uint8_t *pdu, uint16_t len)
{
    uint16_t start_h, end_h;
    uint8_t  n_attrs;
    uint8_t  rsp[BT_ATT_MTU_MAX];
    uint16_t mtu = bt_att_mtu(conn_idx);
    uint16_t off = 2U;
    uint8_t  i;
    uint8_t  rec_len = 0U;

    if (len != 7U && len != 21U) {
        bt_att_send_error(conn_idx, ATT_OP_READ_BY_TYPE_REQ, 0U,
                          ATT_ERR_REQUEST_NOT_SUPPORTED);
        return;
    }
    start_h = (uint16_t)(pdu[1] | ((uint16_t)pdu[2] << 8));
    end_h   = (uint16_t)(pdu[3] | ((uint16_t)pdu[4] << 8));
    TIKU_BT_PRINTF("p10.att: Read By Type (%u-bit) range "
                    "0x%04x..0x%04x\n", (len == 7U) ? 16U : 128U,
                    start_h, end_h);

    n_attrs = bt_att_snapshot(bt_att_table);
    rsp[0] = ATT_OP_READ_BY_TYPE_RSP;

    for (i = 0U; i < n_attrs; ++i) {
        const bt_att_entry_t *e = &bt_att_table[i];
        uint8_t vlen = e->value_len;
        uint8_t k;

        if (e->handle < start_h || e->handle > end_h) continue;
        if (!bt_att_type_is(e, &pdu[5], (uint16_t)(len - 5U))) continue;
        if (vlen > (uint8_t)(mtu - 4U)) vlen = (uint8_t)(mtu - 4U);
        if (rec_len == 0U) {
            rec_len = (uint8_t)(2U + vlen);
            rsp[1]  = rec_len;
        } else if ((uint8_t)(2U + vlen) != rec_len) {
            /* Spec says all returned entries in one Read By Type Rsp
             * must share the same length. Stop at the first mismatch
             * -- client will issue another request to walk further. */
            break;
        }
        if (off + rec_len > mtu) break;
        rsp[off++] = (uint8_t)(e->handle & 0xFFU);
        rsp[off++] = (uint8_t)((e->handle >> 8) & 0xFFU);
        for (k = 0U; k < vlen; ++k) rsp[off++] = e->value[k];
    }
    if (rec_len == 0U) {
        bt_att_send_error(conn_idx, ATT_OP_READ_BY_TYPE_REQ,
                          start_h, ATT_ERR_ATTRIBUTE_NOT_FOUND);
        return;
    }
    (void)bt_send_acl(bt_state.conns[conn_idx].info.handle,
                      L2CAP_CID_ATT, rsp, off);
}

/**
 * @brief Handle ATT Read Request (opcode 0x0A)
 *
 * Returns the value of the named attribute, cut to the MTU less one.
 *
 * @param conn_idx  Connection table index
 * @param pdu       ATT PDU bytes (opcode + handle LE)
 * @param len       Length of @p pdu in bytes
 */
static void bt_att_handle_read(uint8_t conn_idx, const uint8_t *pdu,
                               uint16_t len)
{
    uint16_t h;
    uint8_t  n_attrs;
    uint8_t  i;

    if (len < 3U) {
        bt_att_send_error(conn_idx, ATT_OP_READ_REQ, 0U,
                          ATT_ERR_REQUEST_NOT_SUPPORTED);
        return;
    }
    h = (uint16_t)(pdu[1] | ((uint16_t)pdu[2] << 8));
    TIKU_BT_PRINTF("p10.att: Read handle 0x%04x\n", h);
    n_attrs = bt_att_snapshot(bt_att_table);
    for (i = 0U; i < n_attrs; ++i) {
        const bt_att_entry_t *e = &bt_att_table[i];
        if (e->handle != h) continue;
        {
            uint8_t  rsp[BT_ATT_MTU_MAX];
            uint16_t room = (uint16_t)(bt_att_mtu(conn_idx) - 1U);
            uint16_t produced = 0U;
            uint16_t k;

            rsp[0] = ATT_OP_READ_RSP;

            /* Value source priority: CCCD ref → char read callback →
             * char static value → entry static value. */
#if (TIKU_BT_SERVICE_CHANGED + 0)
            if (e->uuid == UUID_SERVICE_CHANGED && e->uuid128 == 0) {
                bt_att_send_error(conn_idx, ATT_OP_READ_REQ, h,
                                  ATT_ERR_READ_NOT_PERMITTED);
                return;
            }
            if (e->cccd_ref == &bt_sc_cccd_row) {
                rsp[1] = (uint8_t)(bt_state.conns[conn_idx].sc_cccd & 0xFFU);
                rsp[2] = (uint8_t)(bt_state.conns[conn_idx].sc_cccd >> 8);
                produced = 2U;
            } else
#endif
            if (e->cccd_ref != (uint16_t *)0) {
                unsigned slot = (unsigned)(e->cccd_ref - bt_state.cccd_value[0]);
                uint16_t value = bt_state.cccd_value[conn_idx][slot];
                rsp[1] = (uint8_t)(value & 0xFFU);
                rsp[2] = (uint8_t)(value >> 8);
                produced = 2U;
            } else if (e->char_ref != (const tiku_bt_char_t *)0
                       && e->char_ref->on_read != (tiku_bt_char_read_t)0) {
                if (e->char_ref->on_read(e->char_ref->user, &rsp[1], room,
                                         &produced) != 0) {
                    bt_att_send_error(conn_idx, ATT_OP_READ_REQ, h,
                                      ATT_ERR_READ_NOT_PERMITTED);
                    return;
                }
                if (produced > room) produced = room;
            } else {
                produced = e->value_len;
                if (produced > room) produced = room;
                for (k = 0U; k < produced; ++k) rsp[1U + k] = e->value[k];
            }
            (void)bt_send_acl(bt_state.conns[conn_idx].info.handle,
                              L2CAP_CID_ATT, rsp,
                              (uint16_t)(1U + produced));
            return;
        }
    }
    bt_att_send_error(conn_idx, ATT_OP_READ_REQ, h,
                      ATT_ERR_INVALID_HANDLE);
}

/*
 * The handle either resolves to a CCCD (in which case the 2-byte
 * value is stored in bt_state.cccd_value via the row's cccd_ref) or
 * to a user characteristic whose on_write callback is invoked.
 * Anything else gets Write Not Permitted (0x03).  A Write Command is
 * never answered, so it gets neither the response nor an error.
 */

/**
 * @brief Handle ATT Write Request (opcode 0x12) or Write Command (0x52)
 *
 * @param conn_idx  Connection table index
 * @param pdu       ATT PDU (opcode at [0])
 * @param len       PDU length
 * @param with_rsp  1 for a Write Request, 0 for a Write Command
 */
static void bt_att_handle_write(uint8_t conn_idx, const uint8_t *pdu,
                                uint16_t len, uint8_t with_rsp)
{
    uint16_t h;
    uint8_t  n_attrs;
    uint8_t  i;
    uint8_t  rsp;
    if (len < 3U) {
        if (with_rsp) {
            bt_att_send_error(conn_idx, ATT_OP_WRITE_REQ, 0U,
                              ATT_ERR_REQUEST_NOT_SUPPORTED);
        }
        return;
    }
    h = (uint16_t)(pdu[1] | ((uint16_t)pdu[2] << 8));
    TIKU_BT_PRINTF("p11.att: Write handle 0x%04x len=%u\n",
                    h, (unsigned)(len - 3U));
    n_attrs = bt_att_snapshot(bt_att_table);
    for (i = 0U; i < n_attrs; ++i) {
        const bt_att_entry_t *e = &bt_att_table[i];
        if (e->handle != h) continue;

        /* CCCD write: 2 bytes little-endian, store + ack. */
        if (e->cccd_ref != (uint16_t *)0) {
            uint16_t new_val = (len >= 5U)
                ? (uint16_t)(pdu[3] | ((uint16_t)pdu[4] << 8))
                : 0U;
#if (TIKU_BT_SERVICE_CHANGED + 0)
            if (e->cccd_ref == &bt_sc_cccd_row) {
                bt_state.conns[conn_idx].sc_cccd = new_val;
                bt_sc_remember(conn_idx);
            } else
#endif
            {
                unsigned slot = (unsigned)(e->cccd_ref - bt_state.cccd_value[0]);
                bt_state.cccd_value[conn_idx][slot] = new_val;
            }
            TIKU_BT_PRINTF("p12: CCCD set to 0x%04x "
                            "(notify=%u indicate=%u)\n",
                            new_val,
                            (new_val & 0x0001U) ? 1U : 0U,
                            (new_val & 0x0002U) ? 1U : 0U);
            rsp = ATT_OP_WRITE_RSP;
            if (with_rsp) {
                (void)bt_send_acl(bt_state.conns[conn_idx].info.handle,
                                  L2CAP_CID_ATT, &rsp, 1U);
            }
            return;
        }

        /* User char with on_write. */
        if (e->char_ref != (const tiku_bt_char_t *)0
            && e->char_ref->on_write != (tiku_bt_char_write_t)0) {
            int wrc = e->char_ref->on_write(e->char_ref->user, &pdu[3],
                                            (uint16_t)(len - 3U));
            if (wrc != 0) {
                if (with_rsp) {
                    bt_att_send_error(conn_idx, ATT_OP_WRITE_REQ, h,
                                      ATT_ERR_WRITE_NOT_PERMITTED);
                }
                return;
            }
            rsp = ATT_OP_WRITE_RSP;
            if (with_rsp) {
                (void)bt_send_acl(bt_state.conns[conn_idx].info.handle,
                                  L2CAP_CID_ATT, &rsp, 1U);
            }
            return;
        }

        if (with_rsp) {
            bt_att_send_error(conn_idx, ATT_OP_WRITE_REQ, h,
                              ATT_ERR_WRITE_NOT_PERMITTED);
        }
        return;
    }
    if (with_rsp) {
        bt_att_send_error(conn_idx, ATT_OP_WRITE_REQ, h,
                          ATT_ERR_INVALID_HANDLE);
    }
}

/**
 * @brief Handle ATT Find Information Request (opcode 0x04)
 *
 * Returns {handle, UUID} pairs in the requested range, all 16-bit
 * (format 1) or all 128-bit (format 2), as many as the MTU holds: how a
 * client finds descriptors the declarations do not name.
 *
 * @param conn_idx  Connection table index
 * @param pdu       ATT PDU bytes
 * @param len       Length of @p pdu in bytes
 */
static void bt_att_handle_find_info(uint8_t conn_idx,
                                    const uint8_t *pdu, uint16_t len)
{
    uint16_t start_h, end_h;
    uint8_t  n_attrs;
    uint8_t  rsp[BT_ATT_MTU_MAX];
    uint16_t mtu = bt_att_mtu(conn_idx);
    uint16_t off = 2U;
    uint8_t  i;
    uint8_t  format = 0U;

    if (len < 5U) {
        bt_att_send_error(conn_idx, ATT_OP_FIND_INFORMATION_REQ, 0U,
                          ATT_ERR_REQUEST_NOT_SUPPORTED);
        return;
    }
    start_h = (uint16_t)(pdu[1] | ((uint16_t)pdu[2] << 8));
    end_h   = (uint16_t)(pdu[3] | ((uint16_t)pdu[4] << 8));
    TIKU_BT_PRINTF("p10.att: Find Information range "
                    "0x%04x..0x%04x\n", start_h, end_h);
    n_attrs = bt_att_snapshot(bt_att_table);

    rsp[0] = ATT_OP_FIND_INFORMATION_RSP;
    for (i = 0U; i < n_attrs; ++i) {
        const bt_att_entry_t *e = &bt_att_table[i];
        uint8_t f = (e->uuid128 != (const uint8_t *)0) ? 0x02U : 0x01U;
        uint8_t ulen = (f == 0x02U) ? 16U : 2U;
        uint8_t k;

        if (e->handle < start_h || e->handle > end_h) continue;
        if (format == 0U) {
            format = f;
            rsp[1] = f;
        } else if (f != format) {
            break;                       /* one UUID format per reply */
        }
        if (off + 2U + ulen > mtu) break;
        rsp[off++] = (uint8_t)(e->handle & 0xFFU);
        rsp[off++] = (uint8_t)((e->handle >> 8) & 0xFFU);
        for (k = 0U; k < ulen; ++k) {
            rsp[off++] = (f == 0x02U) ? e->uuid128[k]
                                      : (uint8_t)(e->uuid >> (8U * k));
        }
    }
    if (format == 0U) {
        bt_att_send_error(conn_idx, ATT_OP_FIND_INFORMATION_REQ,
                          start_h, ATT_ERR_ATTRIBUTE_NOT_FOUND);
        return;
    }
    (void)bt_send_acl(bt_state.conns[conn_idx].info.handle,
                      L2CAP_CID_ATT, rsp, off);
}

/**
 * @brief Top-level ATT dispatcher
 *
 * Routes by opcode to the per-request handler. Unsupported opcodes
 * get Error Response with code 0x06 (Request Not Supported), which
 * is the spec-correct way to surface "I don't implement that".
 *
 * @param conn_idx  Connection table index
 * @param pdu       ATT PDU bytes
 * @param len       Length of @p pdu in bytes
 */
static tiku_bt_client_receiver_t client_receiver;

static void bt_handle_att(uint8_t conn_idx, const uint8_t *pdu,
                          uint16_t len)
{
    if (len < 1U) return;
    if (client_receiver &&
        (pdu[0] == 0x01 || pdu[0] == 0x05 || pdu[0] == 0x07 || pdu[0] == 0x09 || pdu[0] == 0x0b ||
         pdu[0] == 0x0d || pdu[0] == 0x11 || pdu[0] == 0x13 || pdu[0] == 0x1b)) {
        client_receiver(bt_state.conns[conn_idx].info.handle, pdu, len);
        return;
    }
    switch (pdu[0]) {
    case ATT_OP_EXCHANGE_MTU_REQ:
        bt_att_handle_mtu(conn_idx, pdu, len);
        break;
    case ATT_OP_READ_BY_GROUP_TYPE_REQ:
        bt_att_handle_read_by_group(conn_idx, pdu, len);
        break;
    case ATT_OP_READ_BY_TYPE_REQ:
        bt_att_handle_read_by_type(conn_idx, pdu, len);
        break;
    case ATT_OP_FIND_INFORMATION_REQ:
        bt_att_handle_find_info(conn_idx, pdu, len);
        break;
    case ATT_OP_READ_REQ:
        bt_att_handle_read(conn_idx, pdu, len);
        break;
    case ATT_OP_WRITE_REQ:
        bt_att_handle_write(conn_idx, pdu, len, 1U);
        break;
    case ATT_OP_WRITE_CMD:
        bt_att_handle_write(conn_idx, pdu, len, 0U);
        break;
    /* Phase 13 client-side responses: log + drop. A future
     * Phase 13.x pass will add per-request state so callers can
     * receive results, but for shell-driven `bt read / discover`
     * tracing in the UART log is enough. */
    case ATT_OP_ERROR_RSP:
        if (len >= 5) {
            TIKU_BT_PRINTF("p13.att: Error Rsp op=0x%02x "
                            "handle=0x%04x err=0x%02x\n",
                            pdu[1],
                            (uint16_t)(pdu[2] | (pdu[3] << 8)),
                            pdu[4]);
        }
        break;
    case ATT_OP_EXCHANGE_MTU_RSP:
        if (len >= 3) {
            uint16_t server = (uint16_t)(pdu[1] | (pdu[2] << 8));
            TIKU_BT_PRINTF("p13.att: MTU Rsp server=%u\n", server);
#if (TIKU_BT_LINK_UPDATE + 0)
            /* The link takes the smaller of the two, 23 at least. */
            if (server > BT_ATT_MTU_MAX) server = BT_ATT_MTU_MAX;
            if (server < ATT_MTU_DEFAULT) server = ATT_MTU_DEFAULT;
            bt_state.conns[conn_idx].info.att_mtu = server;
#endif
        }
        break;
    case ATT_OP_READ_RSP:
        {
            /* The value's first 16 bytes in hex, on one line; the digits
             * are made here, as TIKU_PRINTF has no zero-padded %02x on
             * every platform. */
            static const char hex[] = "0123456789abcdef";
            char     txt[16U * 3U + 1U];
            uint16_t k;
            uint16_t n = 0U;
            for (k = 1U; k < len && k < 17U; ++k) {
                txt[n++] = hex[(pdu[k] >> 4) & 0xFU];
                txt[n++] = hex[pdu[k] & 0xFU];
                txt[n++] = ' ';
            }
            txt[n] = '\0';
            TIKU_BT_PRINTF("p13.att: Read Rsp %u B: %s\n",
                            (unsigned)(len - 1U), txt);
        }
        break;
    case ATT_OP_READ_BY_TYPE_RSP:
    case ATT_OP_READ_BY_GROUP_TYPE_RSP:
    case ATT_OP_FIND_INFORMATION_RSP:
        TIKU_BT_PRINTF("p13.att: discovery Rsp opcode=0x%02x "
                        "len=%u (decode in shell)\n",
                        pdu[0], (unsigned)len);
        break;
    case ATT_OP_WRITE_RSP:
        TIKU_BT_PRINTF("p13.att: Write Rsp\n");
        break;
    case ATT_OP_HANDLE_VALUE_NOTIFY:
        if (len >= 3) {
            /* The value as text (non-printables as '.'), its first 40
             * bytes: TIKU_PRINTF has no %.*s. */
            char     txt[41];
            uint16_t k;
            uint16_t n = (uint16_t)(len - 3U);
            if (n > 40U) n = 40U;
            for (k = 0U; k < n; ++k) {
                uint8_t c = pdu[3U + k];
                txt[k] = (c >= 0x20U && c < 0x7FU) ? (char)c : '.';
            }
            txt[n] = '\0';
            TIKU_BT_PRINTF("p13.att: *** Notify handle=0x%04x "
                            "%u B *** \"%s\"\n",
                            (uint16_t)(pdu[1] | (pdu[2] << 8)),
                            (unsigned)(len - 3U), txt);
        }
        break;
#if (TIKU_BT_SERVICE_CHANGED + 0)
    case ATT_OP_HANDLE_VALUE_CONF:
        bt_sc_confirmed(conn_idx);
        break;
#endif
#if (TIKU_BT_SERVICE_CHANGED + 0)
    case ATT_OP_HANDLE_VALUE_IND:
        /* As a client: every indication is confirmed.  A Service Changed
         * one names the range to discover again. */
        {
            uint8_t conf = ATT_OP_HANDLE_VALUE_CONF;
            (void)bt_send_acl(bt_state.conns[conn_idx].info.handle,
                              L2CAP_CID_ATT, &conf, 1U);
        }
        if (len >= 7U) {
            TIKU_BT_PRINTF("p13.att: *** Indication handle=0x%04x: "
                           "services changed 0x%04x-0x%04x ***\n",
                           (uint16_t)(pdu[1] | (pdu[2] << 8)),
                           (uint16_t)(pdu[3] | (pdu[4] << 8)),
                           (uint16_t)(pdu[5] | (pdu[6] << 8)));
        }
        break;
#endif
    default:
        bt_att_send_error(conn_idx, pdu[0], 0U,
                          ATT_ERR_REQUEST_NOT_SUPPORTED);
        break;
    }
}

/*---------------------------------------------------------------------------*/
/* SMP forward declaration (full impl after bt_hci_cmd_response)             */
/*---------------------------------------------------------------------------*/
/*
 * The real Security Manager Protocol -- Just-Works LE Secure
 * Connections pairing + bonding -- lives further down because it
 * leans on bt_hci_cmd_response (for the chip-side AES-128 ECB and
 * P-256 ECDH offloads). Forward-declare so bt_handle_acl_pkt can
 * dispatch CID 6 PDUs without depending on file ordering.
 */
static void bt_handle_smp(uint8_t conn_idx, const uint8_t *pdu,
                          uint16_t len);

/*---------------------------------------------------------------------------*/
/* ACL / L2CAP receive (phase 10)                                            */
/*---------------------------------------------------------------------------*/

/*
 * Header layout:
 * [0]    HCI_PKT_TYPE_ACL
 * [1..2] handle(12) | PB(2) | BC(2)  little-endian
 * [3..4] data_total_length            little-endian
 * [5..]  this packet's part of the L2CAP PDU: a start packet (PB=10 from a
 *        controller) opens with the L2CAP length(2) and CID(2), and a
 *        PDU longer than the link layer's payload goes on in continuing
 *        packets (PB=01), which the stack joins before dispatching.
 */

/**
 * @brief Answer one LE signalling command (CID 5): a Connection Parameter
 *        Update Request is declined (the link keeps its parameters), the
 *        other requests (disconnection, the credit-based connections and
 *        their reconfiguration) get a Command Reject; the rest is dropped.
 */
static void bt_l2cap_signal(uint8_t conn_idx, const uint8_t *cmd,
                            uint16_t len)
{
    uint8_t rsp[6];

    if (len < 4U) return;
    if (cmd[0] != 0x06U && cmd[0] != 0x12U && cmd[0] != 0x14U
        && cmd[0] != 0x17U && cmd[0] != 0x19U) {
        return;                       /* a response or an indication */
    }
    rsp[1] = cmd[1];                                  /* identifier */
    rsp[3] = 0x00U;
    if (cmd[0] == 0x12U) {
        rsp[0] = 0x13U;            /* Connection Parameter Update Response */
        rsp[2] = 0x02U;
        rsp[4] = 0x01U;            /* result: rejected */
        rsp[5] = 0x00U;
    } else {
        rsp[0] = 0x01U;            /* Command Reject */
        rsp[2] = 0x02U;
        rsp[4] = 0x00U;            /* reason: command not understood */
        rsp[5] = 0x00U;
    }
    (void)bt_send_acl(bt_state.conns[conn_idx].info.handle,
                      L2CAP_CID_LE_SIGNALING, rsp, sizeof rsp);
}

/**
 * @brief Hand one whole L2CAP PDU (header first) to its channel's handler.
 */
static void bt_l2cap_dispatch(uint8_t conn_idx, const uint8_t *pdu,
                              uint16_t len)
{
    uint16_t l2cap_len = (uint16_t)(pdu[0] | ((uint16_t)pdu[1] << 8));
    uint16_t cid       = (uint16_t)(pdu[2] | ((uint16_t)pdu[3] << 8));

    if ((uint16_t)(4U + l2cap_len) > len) return;
    if (cid == L2CAP_CID_ATT) {
        bt_handle_att(conn_idx, &pdu[4], l2cap_len);
    } else if (cid == L2CAP_CID_SMP) {
        bt_handle_smp(conn_idx, &pdu[4], l2cap_len);
    } else if (cid == L2CAP_CID_LE_SIGNALING) {
        bt_l2cap_signal(conn_idx, &pdu[4], l2cap_len);
    } else {
        TIKU_BT_PRINTF("acl: dropping CID 0x%04x (only ATT, SMP and "
                        "signalling handled)\n", cid);
    }
}

/**
 * @brief Decode one HCI ACL data packet and dispatch by L2CAP CID
 *
 * @param pkt  Packet bytes including the type byte at offset 0
 * @param len  Length of @p pkt in bytes
 */
static void bt_handle_acl_pkt(const uint8_t *pkt, int len)
{
    uint16_t handle;
    uint16_t data_len;
    uint8_t  pb;
    int      conn_idx;

    if (len < 5) return;
    handle   = (uint16_t)((pkt[1] | ((uint16_t)pkt[2] << 8)) & 0x0FFFU);
    pb       = (uint8_t)((pkt[2] >> 4) & 0x03U);
    data_len = (uint16_t)(pkt[3] | ((uint16_t)pkt[4] << 8));
    conn_idx = bt_conn_find(handle);
    if (conn_idx < 0) {
        TIKU_BT_PRINTF("acl: dropping pkt for unknown handle 0x%04x\n",
                        handle);
        return;
    }
    if (5 + (int)data_len > len) {
        TIKU_BT_PRINTF("acl: truncated packet (len=%d expected=%d)\n",
                        len, 5 + (int)data_len);
        return;
    }
    {
        uint8_t *rx = bt_state.conns[conn_idx].rx_buf;
        uint16_t i;

        if (pb == 0x01U) {
            /* Continuing: append to the PDU this link has open. */
            uint16_t need = bt_state.conns[conn_idx].rx_need;
            uint16_t have = bt_state.conns[conn_idx].rx_len;

            if (need == 0U) return;          /* no start seen: drop */
            if ((uint32_t)have + data_len > need) {
                TIKU_BT_PRINTF("acl: continuation overruns its PDU\n");
                bt_state.conns[conn_idx].rx_need = 0U;
                return;
            }
            for (i = 0U; i < data_len; ++i) rx[have + i] = pkt[5U + i];
            have = (uint16_t)(have + data_len);
            bt_state.conns[conn_idx].rx_len = have;
            if (have == need) {
                bt_state.conns[conn_idx].rx_need = 0U;
                bt_l2cap_dispatch((uint8_t)conn_idx, rx, need);
            }
            return;
        }
        /* A start packet: the L2CAP header leads it. */
        bt_state.conns[conn_idx].rx_need = 0U;
        if (data_len < 4U) return;
        {
            uint16_t whole = (uint16_t)(4U + (pkt[5] |
                                              ((uint16_t)pkt[6] << 8)));

            if (whole <= data_len) {
                bt_l2cap_dispatch((uint8_t)conn_idx, &pkt[5], data_len);
                return;
            }
            if (whole > BT_L2CAP_MAX) {
                TIKU_BT_PRINTF("acl: dropping a %u-byte L2CAP PDU (max "
                                "%u)\n", whole, (unsigned)BT_L2CAP_MAX);
                return;
            }
            for (i = 0U; i < data_len; ++i) rx[i] = pkt[5U + i];
            bt_state.conns[conn_idx].rx_len  = data_len;
            bt_state.conns[conn_idx].rx_need = whole;
        }
    }
}

/*---------------------------------------------------------------------------*/
/* HCI event dispatcher (phase 9 + 10)                                       */
/*---------------------------------------------------------------------------*/

/**
 * @brief Top-level HCI event dispatcher
 *
 * Routes events by code. LE Meta events (0x3E) go to bt_handle_le_meta
 * which then routes by subevent. Disconnection Complete (0x05) clears
 * the connection table entry. Everything else is logged + ignored.
 *
 * @param pkt  Event bytes including the type byte at offset 0
 * @param len  Length of @p pkt in bytes
 */
static void bt_handle_hci_event(const uint8_t *pkt, int len);  /* fwd */

/**
 * @brief Give the controller the CPU (its transport's wait) or sleep, for
 *        up to @p ms while the stack expects a packet.
 */
static void bt_transport_wait(uint16_t ms)
{
    if (g_bt_transport != 0 && g_bt_transport->wait != 0) {
        g_bt_transport->wait(ms);
    } else {
        tiku_common_delay_ms(ms);
    }
}

/* A command's caller owns its reply buffer until the wait returns. */
typedef struct bt_cmd_wait {
    struct bt_cmd_wait *previous;
    uint8_t *out;
    uint16_t capacity, opcode;
    uint8_t event, done;
    int length;
} bt_cmd_wait_t;

static bt_cmd_wait_t *bt_waiting;

/** @brief 1 when @p pkt is the @p evt reply (Complete or Status) to @p op. */
static int bt_reply_is(const uint8_t *pkt, int n, uint8_t evt, uint16_t op)
{
    /* Command Complete: 04 0E len ncmd op(2) status...; Command Status:
     * 04 0F len status ncmd op(2). */
    int at = (evt == HCI_EVT_COMMAND_STATUS) ? 5 : 4;
    return n >= at + 2 && pkt[0] == HCI_PKT_TYPE_EVENT && pkt[1] == evt
           && pkt[at] == (uint8_t)(op & 0xFFU)
           && pkt[at + 1] == (uint8_t)((op >> 8) & 0xFFU);
}

/**
 * @brief Dispatch one controller packet and deliver a command reply directly
 *        to the caller waiting for its event and opcode.
 * @return 1 for a consumed packet, 0 for no packet, or a transport error.
 */
static int bt_rx_one(void)
{
    uint8_t *pkt;
    int n;

    if (bt_rx_depth >= BT_RX_DEPTH) return 0;
    pkt = bt_rx_buf[bt_rx_depth];
    n = tiku_bt_recv(pkt, (uint16_t)BT_PKT_MAX);
    if (n <= 0) return n;
    if (bt_waiting && n >= 6 && pkt[0] == HCI_PKT_TYPE_EVENT
        && (pkt[1] == HCI_EVT_COMMAND_COMPLETE || pkt[1] == HCI_EVT_COMMAND_STATUS)) {
        for (bt_cmd_wait_t *w = bt_waiting; w != NULL; w = w->previous) {
            if (!w->done && bt_reply_is(pkt, n, w->event, w->opcode)) {
                w->length = n > (int)w->capacity ? (int)w->capacity : n;
                memcpy(w->out, pkt, (size_t)w->length);
                w->done = 1U;
                break;
            }
        }
        return 1;
    }
    bt_rx_depth++;
    if (pkt[0] == HCI_PKT_TYPE_EVENT) {
        bt_handle_hci_event(pkt, n);
    } else if (pkt[0] == HCI_PKT_TYPE_ACL) {
        bt_handle_acl_pkt(pkt, n);
    } else {
        TIKU_BT_PRINTF("poll: dropping unknown packet type 0x%02x "
                        "(%d B)\n", pkt[0], n);
    }
    bt_rx_depth--;
    return 1;
}

/** @brief Pump controller traffic until the command receives its reply or times out. */
static int bt_await_reply(bt_cmd_wait_t *w)
{
    unsigned polls = 0U, others = 0U;
    while (!w->done && polls < 200U && others < 256U) {
        if (bt_rx_one() > 0) {
            ++others;
        } else {
            bt_transport_wait(5U);
            ++polls;
        }
    }
    return w->done ? TIKU_DRV_OK : TIKU_DRV_ERR_TIMEOUT;
}

/**
 * @brief Send a command and wait for its Complete or Status event. A receive
 *        callback requesting the same event and opcode drains the earlier
 *        reply before submitting its command.
 */
static int bt_hci_cmd_wait(uint8_t event, uint16_t opcode, const uint8_t *params,
                           uint8_t plen, uint8_t *out, uint16_t capacity, int *out_n)
{
    bt_cmd_wait_t current = { .previous = bt_waiting, .out = out, .capacity = capacity,
                              .opcode = opcode, .event = event };
    int rc;

    *out_n = 0;
    if (plen > 252U) return TIKU_DRV_ERR_INVALID;
    for (bt_cmd_wait_t *w = bt_waiting; w != NULL; w = w->previous) {
        if (!w->done && w->opcode == opcode && w->event == event) {
            rc = bt_await_reply(w);
            if (rc != TIKU_DRV_OK) return rc;
        }
    }
    bt_scratch_cmd[0] = HCI_PKT_TYPE_CMD;
    bt_scratch_cmd[1] = (uint8_t)opcode;
    bt_scratch_cmd[2] = (uint8_t)(opcode >> 8);
    bt_scratch_cmd[3] = plen;
    if (plen) memcpy(bt_scratch_cmd + 4, params, plen);
    bt_waiting = &current;
    rc = tiku_bt_send(bt_scratch_cmd, (uint16_t)(4U + plen));
    if (rc == TIKU_DRV_OK) rc = bt_await_reply(&current);
    bt_waiting = current.previous;
    *out_n = current.length;
    return rc;
}

/** @brief Issue an HCI command and copy its Command Complete event to @p out_evt. */
static int bt_hci_cmd_response(uint16_t opcode, const uint8_t *params,
                               uint8_t plen, uint8_t *out_evt,
                               uint16_t out_max, int *out_n)
{
    return bt_hci_cmd_wait(HCI_EVT_COMMAND_COMPLETE, opcode, params, plen,
                           out_evt, out_max, out_n);
}

/** @brief Issue an HCI command and return the status from its Command Status event. */
static int bt_hci_cmd_status(uint16_t opcode, const uint8_t *params,
                             uint8_t plen, uint8_t *status)
{
    uint8_t evt[8];
    int n;
    int rc = bt_hci_cmd_wait(HCI_EVT_COMMAND_STATUS, opcode, params, plen, evt, sizeof evt, &n);
    *status = rc == TIKU_DRV_OK ? evt[3] : 0xFFU;
    return rc;
}

/**
 * @brief A controller with no public address answers BD_ADDR with zeros:
 *        the host takes a random static one, the same every boot (from the
 *        device's unique id) so a central's bond holds, and sets it with
 *        LE Set Random Address.  The identity stays unset if it is refused.
 *        It differs from what the board's own BLE paths derive from that
 *        id: a client caches a server's handles by address, and theirs are
 *        other servers.
 */
static void bt_random_static_addr(uint8_t *evt, uint16_t cap)
{
    uint8_t le[6];
    int     i, n;

    bt_state.addr_type = 0U;
    for (i = 0; i < 6; ++i) {
        if (bt_state.bd_addr[i] != 0U) return;  /* a public address */
    }
    (void)tiku_common_unique_id(le, 6U);
    le[0] ^= 0x5AU;                              /* not the board's own */
    le[5] |= 0xC0U;                              /* random static */
    if (bt_hci_cmd_response(HCI_OP_LE_SET_RANDOM_ADDR, le, 6U,
                            evt, cap, &n) != TIKU_DRV_OK
        || n < 7 || evt[6] != 0U) {
        TIKU_BT_PRINTF("p6.D: no public address, and the random one was "
                        "refused\n");
        return;
    }
    for (i = 0; i < 6; ++i) bt_state.bd_addr[i] = le[5 - i];
    bt_state.addr_type = 1U;
    TIKU_BT_PRINTF("p6.D: no public address: random static "
                    "%02x:%02x:%02x:%02x:%02x:%02x\n",
                    bt_state.bd_addr[0], bt_state.bd_addr[1],
                    bt_state.bd_addr[2], bt_state.bd_addr[3],
                    bt_state.bd_addr[4], bt_state.bd_addr[5]);
}

/*===========================================================================*/
/* Phase 14 -- LE Secure Connections Just-Works pairing + bonding            */
/*===========================================================================*/

/* TRNG wrapper for SMP entropy (Nb nonce). Sits inside the Phase 14
 * block because it's only consumed by the pairing state machine.
 * Returns 0 on success. */
#if PLATFORM_RP2350 || PLATFORM_ESP32C61 || PLATFORM_ESP32C5 || \
    PLATFORM_ESP32C6 || PLATFORM_ESP32P4 || PLATFORM_ESP32S31 || \
    PLATFORM_AMBIQ || PLATFORM_NORDIC
static int bt_rand_bytes(uint8_t *out, size_t n)
{
    if (out == (uint8_t *)0) return TIKU_TRNG_ERR_INVALID;
    return tiku_trng_arch_read_bytes(out, n);
}
#else
static int bt_rand_bytes(uint8_t *out, size_t n)
{
    /* No TRNG wired here: refuse pairing rather than emit predictable
     * nonces. */
    (void)out; (void)n;
    return -1;
}
#endif

/*
 * Crypto strategy: the CYW43439 controller exposes an AES-128 ECB
 * primitive (HCI_LE_Encrypt, 0x2017) and a P-256 ECDH engine
 * (HCI_LE_Read_Local_P256_Public_Key 0x2025 + HCI_LE_Generate_DHKey
 * 0x205E) -- the heavy lifting goes to the chip, leaving only
 * implement AES-CMAC (RFC 4493) and the Bluetooth f4/f5/f6 KDFs
 * (Core Spec Vol 3 Part H 2.2) in software. That keeps the code
 * footprint manageable on the Cortex-M33 host: ~3 KB of text rather
 * than a software P-256 + AES port that would run several times
 * larger.
 *
 * State machine (peripheral, Just-Works only):
 *
 *   IDLE                                  --recv Pairing Request-->
 *   WAITING_PUBKEY  (sent Pairing Rsp, awaiting peer Public Key)
 *                                         --recv Public Key-------->
 *   WAITING_RANDOM  (sent Public Key + Confirm Cb, awaiting Na)
 *                                         --recv Random------------>
 *   WAITING_DHCHECK (sent Nb + computed LTK; awaiting peer DH check)
 *                                         --recv DH Check---------->
 *   ENCRYPTING      (sent the DH check, awaiting LE LTK Request)
 *                                         --LE LTK Request reply--->
 *   ENCRYPTED       (Encryption Change OK -- bond persisted)
 *
 * Any error during pairing surfaces as SMP Pairing Failed (the spec
 * way of saying "give up cleanly"); the session walks back to IDLE
 * without persisting partial state.
 */

/*---------------------------------------------------------------------------*/
/* AES-128 ECB single block via chip-side HCI_LE_Encrypt                     */
/*---------------------------------------------------------------------------*/
/*
 * Synchronous helper. Per Core Spec Vol 4 Part E 7.8.22 the
 * HCI_LE_Encrypt command's Key and Plaintext_Data are "16 octets
 * least significant octet first" -- meaning the bytes are sent
 * LE-first but the AES algorithm internally treats them as an
 * MSB-first 128-bit integer. To make AES-CMAC's byte-oriented
 * arithmetic line up with NimBLE / RFC4493, the inputs are byte-reversed
 * before sending and the output reversed back.
 * The CYW43439 sends the encrypted block as the 16 bytes immediately
 * after the standard CC header (evt[7..22] in this buffer indexing).
 */

/**
 * @brief One AES-128 ECB block via HCI_LE_Encrypt
 *
 * @param key  16-byte AES key (MSB-first byte order)
 * @param in   16-byte plaintext (MSB-first byte order)
 * @param out  16-byte ciphertext destination (MSB-first byte order)
 * @return TIKU_DRV_OK on success, transport error otherwise
 */
static int bt_aes128_ecb(const uint8_t key[16], const uint8_t in[16],
                         uint8_t out[16])
{
    uint8_t  params[32];
    uint8_t  evt[40];
    int      n  = 0;
    int      rc;
    uint8_t  i;
#if (TIKU_BT_SW_CRYPTO + 0)
    if (bt_state.sw_aes) {
        /* No LE Encrypt in the controller: the kit's AES, which takes
         * the same MSB-first block order. */
        tiku_kits_crypto_aes128_ctx_t ctx;
        if (tiku_kits_crypto_aes128_init(&ctx, key) != TIKU_KITS_CRYPTO_OK
            || tiku_kits_crypto_aes128_encrypt(&ctx, in, out)
               != TIKU_KITS_CRYPTO_OK) {
            return TIKU_DRV_ERR_INVALID;
        }
        return TIKU_DRV_OK;
    }
#endif
    /* Reverse key/plaintext to LE wire form for HCI_LE_Encrypt. */
    for (i = 0U; i < 16U; ++i) params[i]       = key[15U - i];
    for (i = 0U; i < 16U; ++i) params[16U + i] = in[15U - i];
    rc = bt_hci_cmd_response(HCI_OP_LE_ENCRYPT, params, 32U,
                             evt, sizeof evt, &n);
    if (rc != TIKU_DRV_OK) return rc;
    /* CC layout: [0]=0x04 [1]=0x0E [2]=plen [3]=num_pkts [4..5]=opcode
     * [6]=status [7..22]=encrypted_data (LE). Reverse back to MSB-first. */
    if (n < 23 || evt[6] != 0x00U) return TIKU_DRV_ERR_INVALID;
    for (i = 0U; i < 16U; ++i) out[i] = evt[22U - i];
    return TIKU_DRV_OK;
}

/*---------------------------------------------------------------------------*/
/* AES-CMAC-128 (RFC 4493) on top of chip-side AES                           */
/*---------------------------------------------------------------------------*/

/** Left-shift a 128-bit big-endian buffer by one bit. */
static void cmac_lshift1(const uint8_t in[16], uint8_t out[16])
{
    int     i;
    uint8_t carry = 0U;
    for (i = 15; i >= 0; --i) {
        uint8_t b = in[i];
        out[i]    = (uint8_t)((b << 1) | carry);
        carry     = (uint8_t)((b >> 7) & 0x01U);
    }
}

/** Sub-key derivation per RFC 4493 §2.3: K1, K2 from L = AES(K, 0^128). */
static int bt_aes_cmac_subkeys(const uint8_t key[16],
                               uint8_t K1[16], uint8_t K2[16])
{
    static const uint8_t Rb = 0x87U;
    uint8_t L[16];
    uint8_t zero[16] = {0};
    int     rc       = bt_aes128_ecb(key, zero, L);
    if (rc != TIKU_DRV_OK) return rc;
    cmac_lshift1(L, K1);
    if (L[0] & 0x80U) K1[15] = (uint8_t)(K1[15] ^ Rb);
    cmac_lshift1(K1, K2);
    if (K1[0] & 0x80U) K2[15] = (uint8_t)(K2[15] ^ Rb);
    return TIKU_DRV_OK;
}

/*
 * Process the message in 16-byte blocks. The final block is either
 * complete (XOR with K1) or padded with 0x80 0x00 ... (XOR with K2).
 * The empty-message case (msg_len == 0) is the "padded with 0x80
 * followed by zeros" path because there is no last-block-as-is option.
 */

/**
 * @brief AES-CMAC-128 (RFC 4493)
 *
 * @param key      16-byte CMAC key
 * @param msg      Message bytes (may be NULL when msg_len == 0)
 * @param msg_len  Message length in bytes
 * @param mac      16-byte MAC destination
 */
static int bt_aes_cmac(const uint8_t key[16],
                       const uint8_t *msg, size_t msg_len,
                       uint8_t mac[16])
{
    uint8_t K1[16], K2[16];
    uint8_t X[16] = {0};
    uint8_t Y[16];
    uint8_t M_last[16];
    size_t  n_blocks;
    int     last_complete;
    int     rc;
    size_t  i;

    rc = bt_aes_cmac_subkeys(key, K1, K2);
    if (rc != TIKU_DRV_OK) return rc;

    if (msg_len == 0U) {
        n_blocks      = 1U;
        last_complete = 0;
    } else {
        n_blocks      = (msg_len + 15U) / 16U;
        last_complete = ((msg_len % 16U) == 0U);
    }

    /* Build the final block (with padding XOR'd into the right subkey). */
    if (last_complete) {
        size_t off = (n_blocks - 1U) * 16U;
        for (i = 0U; i < 16U; ++i) M_last[i] = (uint8_t)(msg[off + i] ^ K1[i]);
    } else {
        size_t off = (n_blocks - 1U) * 16U;
        size_t rem = msg_len - off;
        for (i = 0U; i < rem; ++i)  M_last[i] = msg[off + i];
        M_last[rem] = 0x80U;
        for (i = rem + 1U; i < 16U; ++i) M_last[i] = 0x00U;
        for (i = 0U; i < 16U; ++i) M_last[i] = (uint8_t)(M_last[i] ^ K2[i]);
    }

    /* Hash all but the last block. */
    for (i = 0U; i < n_blocks - 1U; ++i) {
        uint8_t k;
        for (k = 0U; k < 16U; ++k) {
            Y[k] = (uint8_t)(X[k] ^ msg[i * 16U + k]);
        }
        rc = bt_aes128_ecb(key, Y, X);
        if (rc != TIKU_DRV_OK) return rc;
    }
    {
        uint8_t k;
        for (k = 0U; k < 16U; ++k) Y[k] = (uint8_t)(X[k] ^ M_last[k]);
    }
    rc = bt_aes128_ecb(key, Y, mac);
    return rc;
}

/*---------------------------------------------------------------------------*/
/* Bluetooth KDFs: f4, f5, f6 (Core Spec Vol 3 Part H 2.2)                   */
/*---------------------------------------------------------------------------*/

/* Swap N bytes in place (in-place reverse), converting between
 * the LE byte order of the SMP wire and the spec's MSB-first
 * "mathematical" byte order that AES-CMAC operates on for the Core
 * Spec sample data to match. */
static void bt_smp_swap_buf(uint8_t *dst, const uint8_t *src, size_t n)
{
    size_t i;
    for (i = 0U; i < n; ++i) dst[i] = src[n - 1U - i];
}

/*
 * Computes Cb = AES-CMAC(X, U || V || Z) over a 65-byte input where
 * the spec defines U, V, X as integer values (MSB-first conceptually).
 * The wire byte order for these fields is LE; they are swapped to MSB-first
 * before feeding AES-CMAC and swap the output back to LE.
 * U = peer  public key X coordinate (32 B, LE on the wire)
 * V = local public key X coordinate (32 B, LE)
 * X = the nonce of the side computing the confirm (16 B, LE)
 * Z = 1 byte, 0x00 for Just Works / Numeric Comparison
 */

/**
 * @brief f4 confirm-value generator (Core Spec Vol 3 Part H 2.2.6)
 *
 * @param U   peer PK X coordinate (32 B, LE byte order)
 * @param V   local PK X coordinate (32 B, LE byte order)
 * @param X   16-byte nonce (LE byte order)
 * @param Z   single byte
 * @param out 16-byte confirm value (LE byte order, matches wire)
 */
static int bt_smp_f4(const uint8_t U[32], const uint8_t V[32],
                     const uint8_t X[16], uint8_t Z, uint8_t out[16])
{
    uint8_t buf[65];
    uint8_t xs[16];
    int     rc;
    bt_smp_swap_buf(buf,           U, 32U);
    bt_smp_swap_buf(buf + 32U,     V, 32U);
    buf[64] = Z;
    bt_smp_swap_buf(xs, X, 16U);
    rc = bt_aes_cmac(xs, buf, sizeof buf, out);
    if (rc == TIKU_DRV_OK) {
        uint8_t tmp[16];
        bt_smp_swap_buf(tmp, out, 16U);
        {
            uint8_t i;
            for (i = 0U; i < 16U; ++i) out[i] = tmp[i];
        }
    }
    return rc;
}

/*
 * Two-stage AES-CMAC:
 * T = AES-CMAC(salt, W)
 * where salt = 0x6C888391AAF5A538_60370BDB5A6083BE  (big-endian)
 * MacKey = AES-CMAC(T, 0x00 || "btle" || N1 || N2 || A1 || A2 || 0x0100)
 * LTK    = AES-CMAC(T, 0x01 || "btle" || N1 || N2 || A1 || A2 || 0x0100)
 * The wire byte order for W, N1, N2 and the 6 address bytes inside
 * A1/A2 is LE; those fields are swapped to MSB-first before feeding
 * AES-CMAC (the spec defines the inputs as integer values). The
 * addr_type byte at the head of each A-block, the "btle" keyID, the
 * Counter, and the Length are byte-string constants and pass through
 * unchanged. Outputs are swapped back to LE.
 * Counter is one byte (BE/LE equivalent). Length is the 16-bit value
 * 256 encoded MSB-first (0x01 0x00). The 2-byte Length field is the
 * only place in this function where byte ordering is anti-intuitive.
 */

/**
 * @brief f5 LTK + MacKey derivation (Core Spec Vol 3 Part H 2.2.7)
 *
 * @param W      32-byte DHKey (LE byte order from the chip)
 * @param N1     16-byte initiator nonce (Na, LE)
 * @param N2     16-byte responder nonce (Nb, LE)
 * @param A1     7-byte initiator address (addr_type || addr_LE)
 * @param A2     7-byte responder address
 * @param mackey 16-byte MacKey output (LE byte order)
 * @param ltk    16-byte LTK output (LE byte order)
 */
static int bt_smp_f5(const uint8_t W[32],
                     const uint8_t N1[16], const uint8_t N2[16],
                     const uint8_t A1[7],  const uint8_t A2[7],
                     uint8_t mackey[16], uint8_t ltk[16])
{
    /* salt = 0x6C888391_AAF5A538_60370BDB_5A6083BE   (MSB-first per spec) */
    static const uint8_t salt[16] = {
        0x6CU, 0x88U, 0x83U, 0x91U,
        0xAAU, 0xF5U, 0xA5U, 0x38U,
        0x60U, 0x37U, 0x0BU, 0xDBU,
        0x5AU, 0x60U, 0x83U, 0xBEU,
    };
    uint8_t Ws[32];
    uint8_t T[16];
    uint8_t msg[1 + 4 + 16 + 16 + 7 + 7 + 2];   /* 53 bytes */
    int     rc;
    size_t  off;
    uint8_t tmp[16];

    bt_smp_swap_buf(Ws, W, 32U);
    rc = bt_aes_cmac(salt, Ws, 32U, T);
    if (rc != TIKU_DRV_OK) return rc;

    /* msg layout: Counter(1) || keyID(4) || N1_BE(16) || N2_BE(16)
     *             || addr_type1(1) || addr1_BE(6)
     *             || addr_type2(1) || addr2_BE(6) || Length(2 BE)
     * Note A1/A2 hold {addr_type, addr_LE x6}; addr_type is copied as-is
     * and swap the 6 address bytes to BE. */
    off          = 0U;
    msg[off++]   = 0x00U;       /* Counter -- placeholder, fixed below */
    msg[off++]   = 'b';
    msg[off++]   = 't';
    msg[off++]   = 'l';
    msg[off++]   = 'e';
    bt_smp_swap_buf(&msg[off], N1, 16U); off = (size_t)(off + 16U);
    bt_smp_swap_buf(&msg[off], N2, 16U); off = (size_t)(off + 16U);
    msg[off++]   = A1[0];                            /* addr_type1     */
    bt_smp_swap_buf(&msg[off], &A1[1], 6U); off = (size_t)(off + 6U);
    msg[off++]   = A2[0];                            /* addr_type2     */
    bt_smp_swap_buf(&msg[off], &A2[1], 6U); off = (size_t)(off + 6U);
    msg[off++]   = 0x01U;       /* Length high (BE) = 0x0100 = 256 */
    msg[off++]   = 0x00U;       /* Length low  (BE)                 */

    msg[0] = 0x00U;
    rc = bt_aes_cmac(T, msg, sizeof msg, tmp);
    if (rc != TIKU_DRV_OK) return rc;
    bt_smp_swap_buf(mackey, tmp, 16U);
    msg[0] = 0x01U;
    rc = bt_aes_cmac(T, msg, sizeof msg, tmp);
    if (rc != TIKU_DRV_OK) return rc;
    bt_smp_swap_buf(ltk, tmp, 16U);
    return TIKU_DRV_OK;
}

/*
 * E = AES-CMAC(W, N1 || N2 || R || IOcap || A1 || A2)
 * where W is the MacKey from f5, R is 16 B (zero for Just Works), and
 * IOcap is AuthReq || OOB || IO capability, AuthReq most significant.
 * Byte-order treatment matches f5: integer fields (W, N1, N2, R, IOcap
 * and the 6 address bytes within A1/A2) are swapped to MSB-first, so
 * IOcap goes in as the Pairing Request/Response carries it; the
 * addr_type at the head of each A-block passes through. Output is
 * swapped back to LE.
 */

/**
 * @brief f6 DH-key check value (Core Spec Vol 3 Part H 2.2.8)
 *
 * @param W      16-byte MacKey (LE)
 * @param N1     16-byte own-side nonce (this side computing E, LE)
 * @param N2     16-byte peer-side nonce (LE)
 * @param R      16-byte randomiser (zero for Just Works)
 * @param IOcap  IO capability, OOB flag, AuthReq, as on the wire
 * @param A1     7-byte address (initiator: addr_type || addr_LE)
 * @param A2     7-byte address (responder: addr_type || addr_LE)
 * @param out    16-byte check value (LE byte order)
 */
static int bt_smp_f6(const uint8_t W[16],
                     const uint8_t N1[16], const uint8_t N2[16],
                     const uint8_t R[16],  const uint8_t IOcap[3],
                     const uint8_t A1[7],  const uint8_t A2[7],
                     uint8_t out[16])
{
    uint8_t Ws[16];
    uint8_t msg[16 + 16 + 16 + 3 + 7 + 7];   /* 65 bytes */
    size_t  off = 0U;
    uint8_t tmp[16];
    int     rc;
    bt_smp_swap_buf(Ws, W, 16U);
    bt_smp_swap_buf(&msg[off], N1,    16U); off = (size_t)(off + 16U);
    bt_smp_swap_buf(&msg[off], N2,    16U); off = (size_t)(off + 16U);
    bt_smp_swap_buf(&msg[off], R,     16U); off = (size_t)(off + 16U);
    bt_smp_swap_buf(&msg[off], IOcap,  3U); off = (size_t)(off + 3U);
    msg[off++]   = A1[0];
    bt_smp_swap_buf(&msg[off], &A1[1], 6U); off = (size_t)(off + 6U);
    msg[off++]   = A2[0];
    bt_smp_swap_buf(&msg[off], &A2[1], 6U); off = (size_t)(off + 6U);
    rc = bt_aes_cmac(Ws, msg, sizeof msg, tmp);
    if (rc != TIKU_DRV_OK) return rc;
    bt_smp_swap_buf(out, tmp, 16U);
    return TIKU_DRV_OK;
}

#if (TIKU_BT_PASSKEY + 0)
/**
 * @brief g2, the numeric comparison value (Core Spec Vol 3 Part H 2.2.9):
 *        AES-CMAC_X(U || V || Y) mod 2^32, then mod 10^6.
 *
 * @param U    the initiator's public key X (32 B, LE)
 * @param V    the responder's public key X (32 B, LE)
 * @param X    the initiator's nonce (16 B, LE)
 * @param Y    the responder's nonce (16 B, LE)
 * @param val  Receives the six-digit number
 */
static int bt_smp_g2(const uint8_t U[32], const uint8_t V[32],
                     const uint8_t X[16], const uint8_t Y[16], uint32_t *val)
{
    uint8_t msg[80], xs[16], mac[16];
    int     rc;

    bt_smp_swap_buf(msg,       U, 32U);
    bt_smp_swap_buf(msg + 32U, V, 32U);
    bt_smp_swap_buf(msg + 64U, Y, 16U);
    bt_smp_swap_buf(xs, X, 16U);
    rc = bt_aes_cmac(xs, msg, sizeof msg, mac);
    if (rc == TIKU_DRV_OK) {
        *val = (((uint32_t)mac[12] << 24) | ((uint32_t)mac[13] << 16) |
                ((uint32_t)mac[14] << 8) | (uint32_t)mac[15]) % 1000000UL;
    }
    return rc;
}
#endif

#if (TIKU_BT_PRIVACY + 0)
/**
 * @brief ah, the hash of a resolvable private address (Core Spec Vol 3
 *        Part H 2.2.2): the low 24 bits of e(IRK, 0^104 || prand).
 *
 * @param irk    16-byte IRK, least significant octet first (as SMP sends it)
 * @param prand  the address's top three octets, MSB-first
 * @param hash   Receives its bottom three octets, MSB-first
 */
static int bt_rpa_hash(const uint8_t irk[16], const uint8_t prand[3],
                       uint8_t hash[3])
{
    uint8_t key[16], r[16] = {0}, out[16];
    int     rc;

    bt_smp_swap_buf(key, irk, 16U);
    r[13] = prand[0];
    r[14] = prand[1];
    r[15] = prand[2];
    rc = bt_aes128_ecb(key, r, out);
    if (rc == TIKU_DRV_OK) {
        hash[0] = out[13];
        hash[1] = out[14];
        hash[2] = out[15];
    }
    return rc;
}

/*
 * This end's identity for privacy, durable so a bonded peer still resolves
 * its private addresses after a reboot: its IRK (drawn from the TRNG the
 * first time the radio is up), whether private addresses are on, and the
 * seconds each one lasts.
 */
#define BT_LOCAL_MAGIC        0x49524B31UL      /* "IRK1" */
#define BT_RPA_SECONDS        900U
typedef struct {
    uint32_t magic;
    uint8_t  irk[16];         /* least significant octet first */
    uint16_t rpa_s;
    uint8_t  privacy;
    uint8_t  _pad;
} bt_local_t;
static TIKU_DURABLE bt_local_t bt_local;

/** @brief Draw this end's IRK the first time, and keep it. */
static void bt_local_ready(void)
{
    bt_local_t l;
    uint16_t   mpu_saved;

    if (bt_local.magic == BT_LOCAL_MAGIC) return;
    if (bt_rand_bytes(l.irk, 16U) != 0) {
        TIKU_BT_PRINTF("privacy: no entropy for the IRK\n");
        return;
    }
    l.magic   = BT_LOCAL_MAGIC;
    l.rpa_s   = BT_RPA_SECONDS;
    l.privacy = 0U;
    l._pad    = 0U;
    mpu_saved = tiku_mpu_unlock_nvm();
    bt_local  = l;
    tiku_mpu_lock_nvm(mpu_saved);
}

/** @brief The address type this end advertises, scans and connects with:
 *         random while a private address is on air, else its identity's. */
static uint8_t bt_own_type(void)
{
    if (bt_local.privacy && bt_state.rpa_live) return 1U;
    return bt_state.addr_type;
}

/**
 * @brief Put a fresh resolvable private address in the controller when
 *        privacy is on and the last one is older than its time (or
 *        @p force); with privacy off, put back a random static identity.
 *        The controller refuses while advertising, scanning or connecting;
 *        the last address stays then.
 */
static void bt_rpa_refresh(uint8_t force)
{
    uint8_t prand[3], hash[3], le[6], evt[16];
    int     n;

    if (!bt_local.privacy || bt_local.magic != BT_LOCAL_MAGIC) {
        if (bt_state.rpa_live && bt_state.addr_type == 1U) {
            for (n = 0; n < 6; ++n) le[n] = bt_state.bd_addr[5 - n];
            (void)bt_hci_cmd_response(HCI_OP_LE_SET_RANDOM_ADDR, le, 6U,
                                      evt, sizeof evt, &n);
        }
        bt_state.rpa_live = 0U;
        return;
    }
    if (!force && bt_state.rpa_live
        && (uint32_t)(tiku_clock_seconds() - bt_state.rpa_at)
               < (uint32_t)bt_local.rpa_s) {
        return;
    }
    if (bt_rand_bytes(prand, 3U) != 0) return;
    /* The two top bits 01 mark it resolvable; the 22 random bits are
     * neither all 0 nor all 1. */
    prand[0] = (uint8_t)((prand[0] & 0x3FU) | 0x40U);
    if ((prand[0] == 0x40U && prand[1] == 0x00U && prand[2] == 0x00U)
        || (prand[0] == 0x7FU && prand[1] == 0xFFU && prand[2] == 0xFFU)) {
        prand[2] ^= 0x01U;
    }
    if (bt_rpa_hash(bt_local.irk, prand, hash) != TIKU_DRV_OK) return;
    le[0] = hash[2];
    le[1] = hash[1];
    le[2] = hash[0];
    le[3] = prand[2];
    le[4] = prand[1];
    le[5] = prand[0];
    if (bt_hci_cmd_response(HCI_OP_LE_SET_RANDOM_ADDR, le, 6U,
                            evt, sizeof evt, &n) != TIKU_DRV_OK
        || n < 7 || evt[6] != 0x00U) {
        TIKU_BT_PRINTF("privacy: private address refused (status 0x%02x)\n",
                        (n >= 7) ? evt[6] : 0xFFU);
        return;
    }
    for (n = 0; n < 6; ++n) bt_state.rpa[n] = le[5 - n];
    bt_state.rpa_live = 1U;
    bt_state.rpa_at   = (uint32_t)tiku_clock_seconds();
    TIKU_BT_PRINTF("privacy: private address "
                    "%02x:%02x:%02x:%02x:%02x:%02x\n",
                    bt_state.rpa[0], bt_state.rpa[1], bt_state.rpa[2],
                    bt_state.rpa[3], bt_state.rpa[4], bt_state.rpa[5]);
}
#else
#define bt_own_type()         (bt_state.addr_type)
#define bt_rpa_refresh(force) ((void)0)
#endif

/*---------------------------------------------------------------------------*/
/* SMP test vectors (Core Spec Vol 3 Part H 2.7)                             */
/*---------------------------------------------------------------------------*/
#ifdef BT_SMP_SELFTEST
/* Sample data 2.7 vectors. All input + expected output bytes are in
 * LE wire order (matches NimBLE ble_sm_test.c, which is itself a
 * verbatim copy of the Core Spec 5.x §2.7 sample suite). */
static int bt_smp_selftest(void)
{
    int      pass = 1;
    uint8_t  got[16];
    uint8_t  i;

    /* ---- AES-128 ECB sanity (FIPS-197 known answer + spec-vector)
     * Failing AES here means the chip's HCI_LE_Encrypt isn't doing
     * what it should -- surface it before f4/f5/f6 confuse the picture.
     *   AES(0, 0)                  = 66e94bd4ef8a2c3b884cfa59ca342b2e
     *   AES(FIPS-197 K, FIPS P)    = 3ad77bb40d7a3660a89ecaf32466ef97
     */
    {
        uint8_t k0[16] = {0};
        uint8_t p0[16] = {0};
        uint8_t c[16];
        static const uint8_t expect[16] = {
            0x66,0xe9,0x4b,0xd4,0xef,0x8a,0x2c,0x3b,
            0x88,0x4c,0xfa,0x59,0xca,0x34,0x2b,0x2e,
        };
        int match = 1;
        if (bt_aes128_ecb(k0, p0, c) != TIKU_DRV_OK) {
            TIKU_BT_PRINTF("p14.selftest: AES(0,0) ERR (HCI fail)\n");
            pass = 0;
        } else {
            for (i = 0U; i < 16U; ++i) if (c[i] != expect[i]) match = 0;
            TIKU_BT_PRINTF("p14.selftest: AES(0,0) %s\n",
                            match ? "PASS" : "FAIL");
            if (!match) pass = 0;
        }
    }
    {
        static const uint8_t k[16] = {
            0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,
            0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c,
        };
        static const uint8_t p[16] = {
            0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,
            0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a,
        };
        static const uint8_t expect[16] = {
            0x3a,0xd7,0x7b,0xb4,0x0d,0x7a,0x36,0x60,
            0xa8,0x9e,0xca,0xf3,0x24,0x66,0xef,0x97,
        };
        uint8_t c[16];
        int match = 1;
        if (bt_aes128_ecb(k, p, c) != TIKU_DRV_OK) {
            TIKU_BT_PRINTF("p14.selftest: AES(FIPS) ERR (HCI fail)\n");
            pass = 0;
        } else {
            for (i = 0U; i < 16U; ++i) if (c[i] != expect[i]) match = 0;
            TIKU_BT_PRINTF("p14.selftest: AES(FIPS) %s\n",
                            match ? "PASS" : "FAIL");
            if (!match) pass = 0;
        }
    }

    /* ---- f4 sample vector ---- */
    {
        static const uint8_t U[32] = {
            0xE6,0x9D,0x35,0x0E,0x48,0x01,0x03,0xCC,
            0xDB,0xFD,0xF4,0xAC,0x11,0x91,0xF4,0xEF,
            0xB9,0xA5,0xF9,0xE9,0xA7,0x83,0x2C,0x5E,
            0x2C,0xBE,0x97,0xF2,0xD2,0x03,0xB0,0x20,
        };
        static const uint8_t V[32] = {
            0xFD,0xC5,0x7F,0xF4,0x49,0xDD,0x4F,0x6B,
            0xFB,0x7C,0x9D,0xF1,0xC2,0x9A,0xCB,0x59,
            0x2A,0xE7,0xD4,0xEE,0xFB,0xFC,0x0A,0x90,
            0x9A,0xBB,0xF6,0x32,0x3D,0x8B,0x18,0x55,
        };
        static const uint8_t X[16] = {
            0xAB,0xAE,0x2B,0x71,0xEC,0xB2,0xFF,0xFF,
            0x3E,0x73,0x77,0xD1,0x54,0x84,0xCB,0xD5,
        };
        static const uint8_t expect_v[16] = {
            0x2D,0x87,0x74,0xA9,0xBE,0xA1,0xED,0xF1,
            0x1C,0xBD,0xA9,0x07,0xF1,0x16,0xC9,0xF2,
        };
        if (bt_smp_f4(U, V, X, 0x00U, got) != TIKU_DRV_OK) {
            TIKU_BT_PRINTF("p14.selftest: f4 ERR (HCI fail)\n");
            pass = 0;
        } else {
            int match = 1;
            for (i = 0U; i < 16U; ++i) if (got[i] != expect_v[i]) match = 0;
            if (!match) {
                TIKU_BT_PRINTF("p14.selftest: f4 FAIL got=");
                for (i = 0U; i < 16U; ++i) TIKU_BT_PRINTF("%02x", got[i]);
                TIKU_BT_PRINTF("\n");
                pass = 0;
            } else {
                TIKU_BT_PRINTF("p14.selftest: f4 PASS\n");
            }
        }
    }

    /* ---- f5 sample vector (NimBLE ble_sm_test_case_f5) ---- */
    {
        static const uint8_t W[32] = {
            0x98,0xA6,0xBF,0x73,0xF3,0x34,0x8D,0x86,
            0xF1,0x66,0xF8,0xB4,0x13,0x6B,0x79,0x99,
            0x9B,0x7D,0x39,0x0A,0xA6,0x10,0x10,0x34,
            0x05,0xAD,0xC8,0x57,0xA3,0x34,0x02,0xEC,
        };
        static const uint8_t N1[16] = {
            0xAB,0xAE,0x2B,0x71,0xEC,0xB2,0xFF,0xFF,
            0x3E,0x73,0x77,0xD1,0x54,0x84,0xCB,0xD5,
        };
        static const uint8_t N2[16] = {
            0xCF,0xC4,0x3D,0xFF,0xF7,0x83,0x65,0x21,
            0x6E,0x5F,0xA7,0x25,0xCC,0xE7,0xE8,0xA6,
        };
        /* A1/A2 = addr_type(1) || addr_LE(6). NimBLE test passes the
         * addresses as 6-byte buffers separately; here the code builds the
         * 7-byte block that bt_smp_f5 takes. */
        static const uint8_t A1[7] = {
            0x00, 0xCE,0xBF,0x37,0x37,0x12,0x56,
        };
        static const uint8_t A2[7] = {
            0x00, 0xC1,0xCF,0x2D,0x70,0x13,0xA7,
        };
        static const uint8_t mackey_exp[16] = {
            0x20,0x6E,0x63,0xCE,0x20,0x6A,0x3F,0xFD,
            0x02,0x4A,0x08,0xA1,0x76,0xF1,0x65,0x29,
        };
        static const uint8_t ltk_exp[16] = {
            0x38,0x0A,0x75,0x94,0xB5,0x22,0x05,0x98,
            0x23,0xCD,0xD7,0x69,0x11,0x79,0x86,0x69,
        };
        uint8_t mackey[16], ltk[16];
        int     match;
        if (bt_smp_f5(W, N1, N2, A1, A2, mackey, ltk) != TIKU_DRV_OK) {
            TIKU_BT_PRINTF("p14.selftest: f5 ERR (HCI fail)\n");
            pass = 0;
        } else {
            match = 1;
            for (i = 0U; i < 16U; ++i) if (mackey[i] != mackey_exp[i]) match = 0;
            for (i = 0U; i < 16U; ++i) if (ltk[i]    != ltk_exp[i])    match = 0;
            if (!match) {
                TIKU_BT_PRINTF("p14.selftest: f5 FAIL got_mackey=");
                for (i = 0U; i < 16U; ++i) TIKU_BT_PRINTF("%02x", mackey[i]);
                TIKU_BT_PRINTF(" got_ltk=");
                for (i = 0U; i < 16U; ++i) TIKU_BT_PRINTF("%02x", ltk[i]);
                TIKU_BT_PRINTF("\n");
                pass = 0;
            } else {
                TIKU_BT_PRINTF("p14.selftest: f5 PASS\n");
            }
        }
    }

    /* ---- f6 sample vector ---- */
    {
        static const uint8_t W[16] = {
            0x20,0x6E,0x63,0xCE,0x20,0x6A,0x3F,0xFD,
            0x02,0x4A,0x08,0xA1,0x76,0xF1,0x65,0x29,
        };
        static const uint8_t N1[16] = {
            0xAB,0xAE,0x2B,0x71,0xEC,0xB2,0xFF,0xFF,
            0x3E,0x73,0x77,0xD1,0x54,0x84,0xCB,0xD5,
        };
        static const uint8_t N2[16] = {
            0xCF,0xC4,0x3D,0xFF,0xF7,0x83,0x65,0x21,
            0x6E,0x5F,0xA7,0x25,0xCC,0xE7,0xE8,0xA6,
        };
        static const uint8_t R[16] = {
            0xC8,0x0F,0x2D,0x0C,0xD2,0x42,0xDA,0x08,
            0x54,0xBB,0x53,0xB4,0x3B,0x34,0xA3,0x12,
        };
        static const uint8_t IOcap[3] = { 0x02, 0x01, 0x01 };
        static const uint8_t A1[7]    = { 0x00,0xCE,0xBF,0x37,0x37,0x12,0x56 };
        static const uint8_t A2[7]    = { 0x00,0xC1,0xCF,0x2D,0x70,0x13,0xA7 };
        static const uint8_t expect_v[16] = {
            0x61,0x8F,0x95,0xDA,0x09,0x0B,0x6C,0xD2,
            0xC5,0xE8,0xD0,0x9C,0x98,0x73,0xC4,0xE3,
        };
        if (bt_smp_f6(W, N1, N2, R, IOcap, A1, A2, got) != TIKU_DRV_OK) {
            TIKU_BT_PRINTF("p14.selftest: f6 ERR (HCI fail)\n");
            pass = 0;
        } else {
            int match = 1;
            for (i = 0U; i < 16U; ++i) if (got[i] != expect_v[i]) match = 0;
            if (!match) {
                TIKU_BT_PRINTF("p14.selftest: f6 FAIL got=");
                for (i = 0U; i < 16U; ++i) TIKU_BT_PRINTF("%02x", got[i]);
                TIKU_BT_PRINTF("\n");
                pass = 0;
            } else {
                TIKU_BT_PRINTF("p14.selftest: f6 PASS\n");
            }
        }
    }

#if (TIKU_BT_PASSKEY + 0)
    /* ---- g2 sample vector: f4's U, V and X, f5's N2 as Y ---- */
    {
        static const uint8_t U[32] = {
            0xE6,0x9D,0x35,0x0E,0x48,0x01,0x03,0xCC,
            0xDB,0xFD,0xF4,0xAC,0x11,0x91,0xF4,0xEF,
            0xB9,0xA5,0xF9,0xE9,0xA7,0x83,0x2C,0x5E,
            0x2C,0xBE,0x97,0xF2,0xD2,0x03,0xB0,0x20,
        };
        static const uint8_t V[32] = {
            0xFD,0xC5,0x7F,0xF4,0x49,0xDD,0x4F,0x6B,
            0xFB,0x7C,0x9D,0xF1,0xC2,0x9A,0xCB,0x59,
            0x2A,0xE7,0xD4,0xEE,0xFB,0xFC,0x0A,0x90,
            0x9A,0xBB,0xF6,0x32,0x3D,0x8B,0x18,0x55,
        };
        static const uint8_t X[16] = {
            0xAB,0xAE,0x2B,0x71,0xEC,0xB2,0xFF,0xFF,
            0x3E,0x73,0x77,0xD1,0x54,0x84,0xCB,0xD5,
        };
        static const uint8_t Y[16] = {
            0xCF,0xC4,0x3D,0xFF,0xF7,0x83,0x65,0x21,
            0x6E,0x5F,0xA7,0x25,0xCC,0xE7,0xE8,0xA6,
        };
        uint32_t v = 0U;
        int match = bt_smp_g2(U, V, X, Y, &v) == TIKU_DRV_OK
                    && v == 0x2F9ED5BAUL % 1000000UL;
        TIKU_BT_PRINTF("p14.selftest: g2 %s\n", match ? "PASS" : "FAIL");
        if (!match) pass = 0;
    }
#endif
#if (TIKU_BT_PRIVACY + 0)
    /* ---- ah sample vector ---- */
    {
        static const uint8_t irk[16] = {
            0x9B,0x7D,0x39,0x0A,0xA6,0x10,0x10,0x34,
            0x05,0xAD,0xC8,0x57,0xA3,0x34,0x02,0xEC,
        };
        static const uint8_t prand[3] = { 0x70, 0x81, 0x94 };
        uint8_t h[3] = {0};
        int match = bt_rpa_hash(irk, prand, h) == TIKU_DRV_OK
                    && h[0] == 0x0DU && h[1] == 0xFBU && h[2] == 0xAAU;
        TIKU_BT_PRINTF("p14.selftest: ah %s\n", match ? "PASS" : "FAIL");
        if (!match) pass = 0;
    }
#endif

    TIKU_BT_PRINTF("p14.selftest: %s\n", pass ? "ALL PASS" : "FAIL");
    return pass;
}
#endif /* BT_SMP_SELFTEST */

/*---------------------------------------------------------------------------*/
/* SMP session helpers                                                       */
/*---------------------------------------------------------------------------*/

/*
 * addr_type(1) || addr_LE(6).
 * Source @p addr_msb is in MSB-first display order (as cached in
 * conns[].peer_addr / bt_state.bd_addr); the LE order is restored
 * *  by reversing the 6 address bytes.
 */

/**
 * Build the 7-byte A_init / A_resp block for f5 / f6:
 */
static void bt_smp_addr_block(uint8_t addr_type,
                              const uint8_t addr_msb[6],
                              uint8_t out[7])
{
    int k;
    out[0] = addr_type;
    for (k = 0; k < 6; ++k) out[1 + k] = addr_msb[5 - k];
}

/** @brief This end's address block on @p conn_idx's link: the address it
 *         used there. */
static void bt_smp_own_block(uint8_t conn_idx, uint8_t out[7])
{
#if (TIKU_BT_PRIVACY + 0)
    bt_smp_addr_block(bt_state.conns[conn_idx].own_type,
                      bt_state.conns[conn_idx].own_addr, out);
#else
    (void)conn_idx;
    bt_smp_addr_block(bt_state.addr_type, bt_state.bd_addr, out);
#endif
}

/** @brief Clear @p conn_idx's pairing session for a fresh start. */
static void bt_smp_session_reset(uint8_t conn_idx)
{
#if TIKU_BT_CONN_MAX > 1
    if (bt_state.pubkey_owner == conn_idx + 1U) bt_state.pubkey_owner = 255U;
    if (bt_state.dhkey_owner == conn_idx + 1U) bt_state.dhkey_owner = 255U;
#endif
    bt_state.smp[conn_idx].state             = SMP_IDLE;
    bt_state.smp[conn_idx].have_pubkey       = 0U;
    bt_state.smp[conn_idx].have_dhkey        = 0U;
    bt_state.smp[conn_idx].have_peer_pubkey  = 0U;
    bt_state.smp[conn_idx].have_peer_random  = 0U;
    bt_state.smp[conn_idx].pending_pubkey_tx = 0U;
    bt_state.smp[conn_idx].pending_f5        = 0U;
    bt_state.smp[conn_idx].initiator         = 0U;
    bt_state.smp[conn_idx].got_response      = 0U;
    bt_state.smp[conn_idx].pka_sent          = 0U;
    bt_state.smp[conn_idx].dhkey_requested   = 0U;
    bt_state.smp[conn_idx].own_keys          = 0U;
    bt_state.smp[conn_idx].have_peer_check   = 0U;
#if (TIKU_BT_PRIVACY + 0)
    bt_state.smp[conn_idx].peer_keys         = 0U;
    bt_state.smp[conn_idx].have_irk          = 0U;
#endif
#if (TIKU_BT_PASSKEY + 0)
    bt_state.smp[conn_idx].method            = SMP_JUST_WORKS;
    bt_state.smp[conn_idx].round             = 0U;
    bt_state.smp[conn_idx].have_passkey      = 0U;
    bt_state.smp[conn_idx].confirm_sent      = 0U;
    bt_state.smp[conn_idx].held_confirm      = 0U;
    bt_state.smp[conn_idx].user_ok           = 1U;
    if (bt_state.auth_conn == conn_idx) {
        bt_state.auth_need = TIKU_BT_AUTH_NONE;
    }
#endif
}

/** @brief Send one SMP PDU on @p conn_idx's link. */
static void bt_smp_send(uint8_t conn_idx, const uint8_t *pdu, uint16_t len)
{
    (void)bt_send_acl(bt_state.conns[conn_idx].info.handle, L2CAP_CID_SMP,
                      pdu, len);
}

/** Send SMP Pairing Failed and reset the session to IDLE. */
static void bt_smp_send_failed(uint8_t conn_idx, uint8_t reason)
{
    uint8_t rsp[2];
    rsp[0] = SMP_OP_PAIRING_FAILED;
    rsp[1] = reason;
    (void)bt_send_acl(bt_state.conns[conn_idx].info.handle,
                      L2CAP_CID_SMP, rsp, sizeof rsp);
    bt_smp_session_reset(conn_idx);
    TIKU_BT_PRINTF("p14.smp: pairing failed reason=0x%02x\n", reason);
}

/** Forward decls -- the bond find and keep helpers live beside the bond
 *  store at the bottom of the file. */
static int bt_bond_find_by_addr(uint8_t addr_type, const uint8_t addr_le[6],
                                tiku_bt_bond_record_t *out);
static uint8_t bt_bond_keep(const tiku_bt_bond_record_t *rec);
#if (TIKU_BT_SERVICE_CHANGED + 0) || (TIKU_BT_PRIVACY + 0)
static int bt_bond_slot_of(uint8_t conn_idx);
#endif
#if (TIKU_BT_PRIVACY + 0)
static void bt_bond_identity(uint8_t conn_idx, uint8_t id_type,
                             const uint8_t id_le[6]);
#endif

#if (TIKU_BT_SW_CRYPTO + 0)
/* The private key of a key pair the stack made itself (big-endian), for
 * a controller without P-256. */
static uint8_t bt_sw_priv[32];

static void bt_handle_le_meta(const uint8_t *pkt, int len);   /* fwd */

/** @brief Service controller workers without reentering host packet handling. */
static void bt_crypto_progress(void *context)
{
    (void)context;
    tiku_watchdog_kick();
#if TIKU_THREADS_ENABLE
    if (tiku_thread_in_kernel()) {
        tiku_atomic_enter();
        if (tiku_thread_worker_ready()) tiku_thread_kernel_block();
        tiku_atomic_exit();
    }
#endif
}

/**
 * @brief Make the local P-256 key pair here and hand the public key on as
 *        the controller's LE Read Local P-256 Public Key Complete would.
 */
static int bt_sw_p256_pubkey(void)
{
    uint8_t seed[32], pub[65], evt[5 + 64];
    uint8_t k;

    if (bt_rand_bytes(seed, 32U) != 0) return TIKU_DRV_ERR_INVALID;
    tiku_watchdog_kick();
    if (tiku_kits_crypto_p256_ecdh_keypair_progress(seed, bt_sw_priv, pub,
                                                  bt_crypto_progress, NULL)
        != TIKU_KITS_CRYPTO_P256_OK) {
        return TIKU_DRV_ERR_INVALID;
    }
    tiku_watchdog_kick();
    /* 04 3E 42 08 status, then X || Y little-endian (the kit's point is
     * 04 || X || Y big-endian). */
    evt[0] = HCI_PKT_TYPE_EVENT;
    evt[1] = HCI_EVT_LE_META;
    evt[2] = 66U;
    evt[3] = LE_SUBEVT_READ_LOCAL_P256_PUBKEY_CPL;
    evt[4] = 0x00U;
    for (k = 0U; k < 32U; ++k) {
        evt[5U + k]  = pub[32U - k];
        evt[37U + k] = pub[64U - k];
    }
    bt_handle_le_meta(evt, (int)sizeof evt);
    return TIKU_DRV_OK;
}

/**
 * @brief The DHKey from the stack's own private key and the peer's public
 *        key (X || Y little-endian), handed on as LE Generate DHKey
 *        Complete would be.
 */
static int bt_sw_p256_dhkey(const uint8_t peer_pubkey[64])
{
    uint8_t point[65], sx[32], evt[5 + 32];
    uint8_t k;

    point[0] = 0x04U;
    for (k = 0U; k < 32U; ++k) {
        point[1U + k]  = peer_pubkey[31U - k];
        point[33U + k] = peer_pubkey[63U - k];
    }
    tiku_watchdog_kick();
    if (tiku_kits_crypto_p256_ecdh_shared_progress(bt_sw_priv, point, sx,
                                                 bt_crypto_progress, NULL)
        != TIKU_KITS_CRYPTO_P256_OK) {
        return TIKU_DRV_ERR_INVALID;             /* not a point on P-256 */
    }
    tiku_watchdog_kick();
    evt[0] = HCI_PKT_TYPE_EVENT;
    evt[1] = HCI_EVT_LE_META;
    evt[2] = 34U;
    evt[3] = LE_SUBEVT_GENERATE_DHKEY_COMPLETE;
    evt[4] = 0x00U;
    for (k = 0U; k < 32U; ++k) evt[5U + k] = sx[31U - k];
    bt_handle_le_meta(evt, (int)sizeof evt);
    return TIKU_DRV_OK;
}
#endif /* TIKU_BT_SW_CRYPTO */

/**
 * @brief Start the local P-256 public key: the controller's (its Complete
 *        event follows), or the stack's own when the controller refuses
 *        the command, from then on for both keys.
 */
static int bt_smp_request_local_pubkey(void)
{
    uint8_t st = 0xFFU;

    if (!bt_state.sw_p256) {
        if (bt_hci_cmd_status(HCI_OP_LE_READ_LOCAL_P256_PUBKEY,
                              (const uint8_t *)0, 0U, &st) == TIKU_DRV_OK
            && st == 0x00U) {
            return TIKU_DRV_OK;
        }
#if (TIKU_BT_SW_CRYPTO + 0)
        TIKU_BT_PRINTF("p14.smp: the controller has no P-256 (status "
                        "0x%02x): the stack makes the keys\n", st);
        bt_state.sw_p256 = 1U;
#else
        TIKU_BT_PRINTF("p14.smp: the controller has no P-256 (status "
                        "0x%02x)\n", st);
        return TIKU_DRV_ERR_NOT_PRESENT;
#endif
    }
#if (TIKU_BT_SW_CRYPTO + 0)
    return bt_sw_p256_pubkey();
#else
    return TIKU_DRV_ERR_NOT_PRESENT;
#endif
}

/** @brief Bind a public-key completion to its initiating pairing session. */
static int bt_smp_local_key(uint8_t conn_idx)
{
#if TIKU_BT_CONN_MAX > 1
    if (bt_state.pubkey_owner || bt_state.dhkey_owner) return TIKU_BT_ERR_BUSY;
    bt_state.pubkey_owner = conn_idx + 1U;
#else
    (void)conn_idx;
#endif
    int rc = bt_smp_request_local_pubkey();
#if TIKU_BT_CONN_MAX > 1
    if (rc) bt_state.pubkey_owner = 0U;
#endif
    return rc;
}

/**
 * @brief Start the DHKey with the peer's 64-byte public key: LE Generate
 *        DHKey v2 (or v1 on a controller without it), or the stack's own.
 */
static int bt_smp_request_dhkey(const uint8_t peer_pubkey[64])
{
    uint8_t params[65];
    uint8_t st = 0xFFU;
    uint8_t i;

#if (TIKU_BT_SW_CRYPTO + 0)
    if (bt_state.sw_p256) {
        return bt_sw_p256_dhkey(peer_pubkey);
    }
#endif
    for (i = 0U; i < 64U; ++i) params[i] = peer_pubkey[i];
    params[64] = 0x00U;   /* key_type = 0 (use prior P256 private key) */
    if (bt_hci_cmd_status(HCI_OP_LE_GENERATE_DHKEY_V2, params, 65U, &st)
        == TIKU_DRV_OK && st == 0x00U) {
        return TIKU_DRV_OK;
    }
    if (bt_hci_cmd_status(HCI_OP_LE_GENERATE_DHKEY_V1, params, 64U, &st)
        == TIKU_DRV_OK && st == 0x00U) {
        return TIKU_DRV_OK;
    }
    TIKU_BT_PRINTF("p14.smp: LE Generate DHKey refused (status 0x%02x)\n",
                    st);
    return TIKU_DRV_ERR_INVALID;
}

/*
 * are all in hand. Idempotent: ignores calls where prerequisites
 * aren't set yet. Returns 0 on success (or already done), -1 on
 * cryptographic failure. Does NOT emit anything on the wire --
 * *  emission of Eb happens only after Ea arrives.
 */

/**
 * @brief Na and Nb, the initiator's nonce and the responder's, by which
 *        end of the link this is.
 */
static void bt_smp_nonces(uint8_t conn_idx, uint8_t Na[16], uint8_t Nb[16])
{
    const uint8_t *mine   = bt_state.smp[conn_idx].local_nonce;
    const uint8_t *theirs = bt_state.smp[conn_idx].peer_nonce;
    uint8_t i;
    for (i = 0U; i < 16U; ++i) {
        Na[i] = bt_state.smp[conn_idx].initiator ? mine[i] : theirs[i];
        Nb[i] = bt_state.smp[conn_idx].initiator ? theirs[i] : mine[i];
    }
}

/**
 * @brief The address blocks of the initiator (A) and the responder (B):
 *        this end's public address and the peer's.
 */
static void bt_smp_addrs(uint8_t conn_idx, uint8_t A[7], uint8_t B[7])
{
    uint8_t *peer = bt_state.smp[conn_idx].initiator ? B : A;
    uint8_t *mine = bt_state.smp[conn_idx].initiator ? A : B;
    bt_smp_addr_block(bt_state.smp[conn_idx].peer_addr_type,
                      bt_state.conns[conn_idx].info.peer_addr, peer);
    bt_smp_own_block(conn_idx, mine);
}

#if (TIKU_BT_PASSKEY + 0)
/* The association model for the initiator's IO capability (row) and the
 * responder's (column) when either asks for MITM protection (Core Spec
 * Vol 3 Part H Table 2.8, LE Secure Connections). */
static const uint8_t bt_smp_models[5][5] = {
    { SMP_JUST_WORKS, SMP_JUST_WORKS, SMP_PASSKEY_RESP_TYPES,
      SMP_JUST_WORKS, SMP_PASSKEY_RESP_TYPES },
    { SMP_JUST_WORKS, SMP_NUMERIC, SMP_PASSKEY_RESP_TYPES,
      SMP_JUST_WORKS, SMP_NUMERIC },
    { SMP_PASSKEY_INIT_TYPES, SMP_PASSKEY_INIT_TYPES, SMP_PASSKEY_BOTH_TYPE,
      SMP_JUST_WORKS, SMP_PASSKEY_INIT_TYPES },
    { SMP_JUST_WORKS, SMP_JUST_WORKS, SMP_JUST_WORKS,
      SMP_JUST_WORKS, SMP_JUST_WORKS },
    { SMP_PASSKEY_INIT_TYPES, SMP_NUMERIC, SMP_PASSKEY_RESP_TYPES,
      SMP_JUST_WORKS, SMP_NUMERIC },
};

/* This end's IO capability; TIKU_BT_IO_NONE pairs by Just Works. */
static uint8_t bt_io_cap = TIKU_BT_IO_NONE;

/* The AuthReq this end sends: SC and bonding, and MITM with an IO
 * capability. */
#define BT_SMP_AUTHREQ                                                    \
    ((uint8_t)(SMP_AUTHREQ_SC | 0x01U                                     \
               | ((bt_io_cap != TIKU_BT_IO_NONE) ? SMP_AUTHREQ_MITM : 0U)))

#define BT_SMP_USER_OK(i)       (bt_state.smp[i].user_ok)
#define BT_SMP_AUTHENTICATED(i) (bt_state.smp[i].method != SMP_JUST_WORKS)

/** @brief 1 when @p conn_idx's pairing is by passkey entry. */
static int bt_smp_by_passkey(uint8_t conn_idx)
{
    return bt_state.smp[conn_idx].method >= SMP_PASSKEY_INIT_TYPES;
}

/** @brief f4's Z on @p conn_idx's link: 0x80 and the passkey's bit for this
 *         round in a passkey entry, else 0. */
static uint8_t bt_smp_z(uint8_t conn_idx)
{
    if (!bt_smp_by_passkey(conn_idx)) return 0x00U;
    return (uint8_t)(0x80U | ((bt_state.smp[conn_idx].passkey
                               >> bt_state.smp[conn_idx].round) & 1U));
}

/** @brief The randomiser f6 takes on @p conn_idx's link: the passkey as a
 *         128-bit number, least significant octet first, or zero. */
static const uint8_t *bt_smp_r(uint8_t conn_idx)
{
    static uint8_t r[16];
    uint32_t p = bt_smp_by_passkey(conn_idx) ? bt_state.smp[conn_idx].passkey
                                             : 0UL;
    r[0] = (uint8_t)p;
    r[1] = (uint8_t)(p >> 8);
    r[2] = (uint8_t)(p >> 16);
    r[3] = (uint8_t)(p >> 24);
    return r;
}

/** @brief Ask this end's user for @p need on @p conn_idx's link, and say
 *         so on the console. */
static void bt_auth_ask(uint8_t conn_idx, uint8_t need, uint32_t number)
{
    char    digits[7];
    uint8_t k;

    bt_state.auth_need   = need;
    bt_state.auth_conn   = conn_idx;
    bt_state.auth_number = number;
    for (k = 6U; k > 0U; --k) {
        digits[k - 1U] = (char)('0' + (char)(number % 10UL));
        number /= 10UL;
    }
    digits[6] = '\0';
    if (need == TIKU_BT_AUTH_DISPLAY) {
        TIKU_BT_PRINTF("p14.smp: *** passkey %s: type it on the peer ***\n",
                       digits);
    } else if (need == TIKU_BT_AUTH_ENTER) {
        TIKU_BT_PRINTF("p14.smp: *** type the passkey the peer shows "
                       "(bt passkey <number>) ***\n");
    } else {
        TIKU_BT_PRINTF("p14.smp: *** does the peer show %s? (bt confirm "
                       "yes|no) ***\n", digits);
    }
}

/**
 * @brief Take the association model of the pairing on @p conn_idx from both
 *        IO capabilities (each 0..4) and their AuthReq octets ORed: a
 *        passkey this end shows is drawn now, or its user asked for one.
 * @return 0, or -1 without entropy for the passkey
 */
static int bt_smp_choose(uint8_t conn_idx, uint8_t init_io, uint8_t resp_io,
                         uint8_t authreq)
{
    static const char *const names[] = {
        "Just Works", "numeric comparison", "passkey entry",
        "passkey entry", "passkey entry"
    };
    uint8_t m = ((authreq & SMP_AUTHREQ_MITM) != 0U)
                    ? bt_smp_models[init_io][resp_io] : SMP_JUST_WORKS;

    bt_state.smp[conn_idx].method  = m;
    bt_state.smp[conn_idx].user_ok = (uint8_t)(m != SMP_NUMERIC);
    TIKU_BT_PRINTF("p14.smp: pairing by %s\n", names[m]);
    if (m < SMP_PASSKEY_INIT_TYPES) return 0;
    if (m == SMP_PASSKEY_BOTH_TYPE
        || (m == SMP_PASSKEY_INIT_TYPES) == (bt_state.smp[conn_idx].initiator
                                             != 0U)) {
        bt_auth_ask(conn_idx, TIKU_BT_AUTH_ENTER, 0UL);
        return 0;
    }
    {
        uint8_t b[4];
        if (bt_rand_bytes(b, 4U) != 0) return -1;
        bt_state.smp[conn_idx].passkey =
            (((uint32_t)b[3] << 24) | ((uint32_t)b[2] << 16) |
             ((uint32_t)b[1] << 8) | (uint32_t)b[0]) % 1000000UL;
    }
    bt_state.smp[conn_idx].have_passkey = 1U;
    bt_auth_ask(conn_idx, TIKU_BT_AUTH_DISPLAY,
                bt_state.smp[conn_idx].passkey);
    return 0;
}

/**
 * @brief Send this end's confirm for the passkey round under way: a fresh
 *        nonce, and f4 over this end's key, the peer's, the nonce and the
 *        round's passkey bit.
 */
static int bt_smp_pk_confirm(uint8_t conn_idx)
{
    uint8_t pdu[17];

    if (bt_rand_bytes(bt_state.smp[conn_idx].local_nonce, 16U) != 0
        || bt_smp_f4(bt_state.smp[conn_idx].local_pubkey,
                     bt_state.smp[conn_idx].peer_pubkey,
                     bt_state.smp[conn_idx].local_nonce,
                     bt_smp_z(conn_idx), &pdu[1]) != TIKU_DRV_OK) {
        return TIKU_DRV_ERR_INVALID;
    }
    pdu[0] = SMP_OP_PAIRING_CONFIRM;
    bt_smp_send(conn_idx, pdu, sizeof pdu);
    bt_state.smp[conn_idx].confirm_sent = 1U;
    return TIKU_DRV_OK;
}

/**
 * @brief Move a passkey entry on once its inputs are in.  The initiator's
 *        confirm opens each round once both keys and the passkey are in; the
 *        responder's answers the initiator's, held until the passkey is.
 */
static void bt_smp_pk_next(uint8_t conn_idx)
{
    if (!bt_smp_by_passkey(conn_idx) || !bt_state.smp[conn_idx].have_passkey) {
        return;
    }
    if (bt_state.smp[conn_idx].initiator) {
        if (bt_state.smp[conn_idx].state != SMP_WAITING_CONFIRM
            || !bt_state.smp[conn_idx].have_peer_pubkey
            || bt_state.smp[conn_idx].confirm_sent) {
            return;
        }
    } else {
        if (!bt_state.smp[conn_idx].held_confirm) return;
        bt_state.smp[conn_idx].held_confirm = 0U;
        bt_state.smp[conn_idx].state = SMP_WAITING_RANDOM;
    }
    if (bt_smp_pk_confirm(conn_idx) != TIKU_DRV_OK) {
        bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
    }
}

/**
 * @brief After a passkey round's nonces: 1 when another round follows (the
 *        session is set up for it), 0 after the last.
 */
static int bt_smp_pk_more(uint8_t conn_idx)
{
    if (!bt_smp_by_passkey(conn_idx)
        || bt_state.smp[conn_idx].round + 1U >= SMP_PASSKEY_ROUNDS) {
        return 0;
    }
    bt_state.smp[conn_idx].round++;
    bt_state.smp[conn_idx].confirm_sent     = 0U;
    bt_state.smp[conn_idx].have_peer_random = 0U;
    bt_state.smp[conn_idx].state            = SMP_WAITING_CONFIRM;
    return 1;
}

/** @brief Numeric comparison: show g2 over both keys and nonces; the DHKey
 *         check waits on the user's yes. */
static void bt_smp_numeric(uint8_t conn_idx)
{
    uint8_t  Na[16], Nb[16];
    uint8_t  init = bt_state.smp[conn_idx].initiator;
    uint32_t v;

    if (bt_state.smp[conn_idx].method != SMP_NUMERIC) return;
    bt_smp_nonces(conn_idx, Na, Nb);
    if (bt_smp_g2(init ? bt_state.smp[conn_idx].local_pubkey
                       : bt_state.smp[conn_idx].peer_pubkey,
                  init ? bt_state.smp[conn_idx].peer_pubkey
                       : bt_state.smp[conn_idx].local_pubkey,
                  Na, Nb, &v) != TIKU_DRV_OK) {
        bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
        return;
    }
    bt_auth_ask(conn_idx, TIKU_BT_AUTH_CONFIRM, v);
}

/** @brief The pairing on @p conn_idx is done: nothing more to ask. */
static void bt_auth_done(uint8_t conn_idx)
{
    if (bt_state.auth_conn == conn_idx) {
        bt_state.auth_need = TIKU_BT_AUTH_NONE;
    }
}
#else
#define BT_SMP_AUTHREQ          ((uint8_t)(SMP_AUTHREQ_SC | 0x01U))
#define BT_SMP_USER_OK(i)       1
#define BT_SMP_AUTHENTICATED(i) 0
#define bt_smp_z(i)             0x00U
#define bt_smp_r(i)             bt_smp_r0
#define bt_smp_pk_more(i)       0
#define bt_smp_numeric(i)       ((void)0)
#define bt_auth_done(i)         ((void)0)
static const uint8_t bt_smp_r0[16];
#endif

static int bt_smp_init_send_ea(uint8_t conn_idx);              /* fwd */
static void bt_smp_resp_check_ea(uint8_t conn_idx);            /* fwd */

/**
 * Derive MacKey + LTK via f5 once {DHKey, peer_nonce, local_nonce}
 */
static int bt_smp_try_derive_keys(uint8_t conn_idx)
{
    uint8_t Na[16], Nb[16];
    uint8_t A_init[7], A_resp[7];
    int     rc;
    if (!bt_state.smp[conn_idx].have_dhkey)        return 0;
    if (!bt_state.smp[conn_idx].pending_f5)        return 0;
    if (!bt_state.smp[conn_idx].have_peer_random)  return 0;

    bt_smp_nonces(conn_idx, Na, Nb);
    bt_smp_addrs(conn_idx, A_init, A_resp);

    rc = bt_smp_f5(bt_state.smp[conn_idx].dhkey,
                   Na, Nb, A_init, A_resp,
                   bt_state.smp[conn_idx].mackey,
                   bt_state.smp[conn_idx].ltk);
    if (rc != TIKU_DRV_OK) {
        TIKU_BT_PRINTF("p14.smp: f5 FAIL rc=%d\n", rc);
        bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
        return -1;
    }
    bt_state.smp[conn_idx].pending_f5 = 0U;
    TIKU_BT_PRINTF("p14.smp: f5 derived MacKey + LTK\n");
    /* The initiator checks first: its Ea goes out once the keys are in.
     * A responder may already hold the initiator's Ea.  Either waits for
     * its user's yes to a numeric comparison. */
    if (bt_state.smp[conn_idx].initiator && BT_SMP_USER_OK(conn_idx)
        && bt_smp_init_send_ea(conn_idx) != TIKU_DRV_OK) {
        bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
        return -1;
    }
    if (!bt_state.smp[conn_idx].initiator
        && bt_state.smp[conn_idx].have_peer_check && BT_SMP_USER_OK(conn_idx)) {
        bt_smp_resp_check_ea(conn_idx);
    }
    return 0;
}

/** Compute the DH check Eb and emit it as SMP_OP_PAIRING_DHKEY_CHECK.
 *  Called only after the peer's Ea is validated -- per spec,
 *  responder sends Eb in response to receiving Ea, not before. */
static int bt_smp_send_dhkey_check(uint8_t conn_idx)
{
    uint8_t Na[16], Nb[16];
    uint8_t A_init[7], A_resp[7];
    uint8_t Eb[16];
    uint8_t IOcap_b[3];
    uint8_t i;
    int     rc;
    for (i = 0U; i < 16U; ++i) Na[i] = bt_state.smp[conn_idx].peer_nonce[i];
    for (i = 0U; i < 16U; ++i) Nb[i] = bt_state.smp[conn_idx].local_nonce[i];
    bt_smp_addr_block(bt_state.smp[conn_idx].peer_addr_type,
                      bt_state.conns[conn_idx].info.peer_addr, A_init);
    bt_smp_own_block(conn_idx, A_resp);
    /* Eb = f6(MacKey, Nb, Na, ra, IOcapB, B, A): own nonce first per
     * spec 2.2.8, ra the passkey or 0; IOcapB as on the wire, which f6
     * turns MSB first. */
    for (i = 0U; i < 3U; ++i) IOcap_b[i] = bt_state.smp[conn_idx].own_iocap[i];
    rc = bt_smp_f6(bt_state.smp[conn_idx].mackey,
                   Nb, Na, bt_smp_r(conn_idx), IOcap_b, A_resp, A_init, Eb);
    if (rc != TIKU_DRV_OK) {
        TIKU_BT_PRINTF("p14.smp: f6(Eb) FAIL rc=%d\n", rc);
        return rc;
    }
    {
        uint8_t pdu[17];
        pdu[0] = SMP_OP_PAIRING_DHKEY_CHECK;
        for (i = 0U; i < 16U; ++i) pdu[1U + i] = Eb[i];
        (void)bt_send_acl(bt_state.conns[conn_idx].info.handle,
                          L2CAP_CID_SMP, pdu, sizeof pdu);
        TIKU_BT_PRINTF("p14.smp: sent DH Check Eb\n");
    }
    return TIKU_DRV_OK;
}

/** Once both the local pubkey (from the chip) and the peer's are in hand,
 *  send the local pubkey out and emit the Pairing Confirm Cb. */
static void bt_smp_try_send_pubkey_confirm(uint8_t conn_idx)
{
    if (!bt_state.smp[conn_idx].pending_pubkey_tx)         return;
    if (!bt_state.smp[conn_idx].have_pubkey)               return;

    /* Send the local public key (opcode 0x0C + 64 B in LE order). */
    {
        uint8_t pdu[65];
        uint8_t i;
        pdu[0] = SMP_OP_PAIRING_PUBLIC_KEY;
        for (i = 0U; i < 64U; ++i) {
            pdu[1U + i] = bt_state.smp[conn_idx].local_pubkey[i];
        }
        (void)bt_send_acl(bt_state.conns[conn_idx].info.handle,
                          L2CAP_CID_SMP, pdu, sizeof pdu);
        TIKU_BT_PRINTF("p14.smp: sent local Public Key\n");
    }
    bt_state.smp[conn_idx].pending_pubkey_tx = 0U;
#if (TIKU_BT_PASSKEY + 0)
    if (bt_smp_by_passkey(conn_idx)) {
        /* Passkey entry: the initiator's confirm opens each round. */
        bt_state.smp[conn_idx].state = SMP_WAITING_CONFIRM;
        return;
    }
#endif

    /* Compute Cb = f4(PKbx, PKax, Nb, 0) and send Pairing Confirm.
     *   PKbx = local pubkey X (= U for the confirming side)
     *   PKax = peer  pubkey X (= V) */
    {
        uint8_t Cb[16];
        int     rc;
        rc = bt_smp_f4(bt_state.smp[conn_idx].local_pubkey,
                       bt_state.smp[conn_idx].peer_pubkey,
                       bt_state.smp[conn_idx].local_nonce,
                       0x00U, Cb);
        if (rc != TIKU_DRV_OK) {
            TIKU_BT_PRINTF("p14.smp: f4(Cb) FAIL rc=%d\n", rc);
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
        {
            uint8_t pdu[17];
            uint8_t i;
            pdu[0] = SMP_OP_PAIRING_CONFIRM;
            for (i = 0U; i < 16U; ++i) pdu[1U + i] = Cb[i];
            (void)bt_send_acl(bt_state.conns[conn_idx].info.handle,
                              L2CAP_CID_SMP, pdu, sizeof pdu);
            TIKU_BT_PRINTF("p14.smp: sent Pairing Confirm Cb\n");
        }
    }
    bt_state.smp[conn_idx].state = SMP_WAITING_RANDOM;
}

/*---------------------------------------------------------------------------*/
/* SMP initiator (this end is the central)                                   */
/*---------------------------------------------------------------------------*/
/*
 * LE Secure Connections Just Works from the initiator's side:
 *   Pairing Request -> Response; Public Key PKa -> PKb (DHKey started);
 *   Cb arrives -> Na goes out; Nb arrives, Cb = f4(PKbx, PKax, Nb, 0)
 *   checked; f5 gives MacKey + LTK; Ea = f6(.., Na, Nb, .., IOcapA, A, B)
 *   out; Eb checked; the bond is kept and LE Enable Encryption starts
 *   the link encryption with the LTK.
 */

/**
 * @brief Ask for the DHKey once both public keys are in: a controller
 *        refuses it (Command Disallowed) until its own key pair exists.
 */
static int bt_smp_try_request_dhkey(uint8_t conn_idx)
{
    if (!bt_state.smp[conn_idx].have_pubkey
        || !bt_state.smp[conn_idx].have_peer_pubkey
        || bt_state.smp[conn_idx].dhkey_requested) {
        return TIKU_DRV_OK;
    }
    bt_state.smp[conn_idx].dhkey_requested = 1U;
#if TIKU_BT_CONN_MAX > 1
    if (bt_state.dhkey_owner) return TIKU_BT_ERR_BUSY;
    bt_state.dhkey_owner = conn_idx + 1U;
#endif
    int rc = bt_smp_request_dhkey(bt_state.smp[conn_idx].peer_pubkey);
#if TIKU_BT_CONN_MAX > 1
    if (rc) bt_state.dhkey_owner = 0U;
#endif
    return rc;
}

/**
 * @brief Start encryption on @p conn_idx's link with @p ltk (LE Secure
 *        Connections: Rand and EDIV 0); Encryption Change reports it.
 */
static int bt_smp_start_encryption(uint8_t conn_idx, const uint8_t ltk[16])
{
    uint8_t params[28];
    uint8_t st = 0xFFU;
    uint8_t k;
    uint16_t handle = bt_state.conns[conn_idx].info.handle;

    params[0] = (uint8_t)(handle & 0xFFU);
    params[1] = (uint8_t)((handle >> 8) & 0xFFU);
    for (k = 0U; k < 10U; ++k) params[2U + k] = 0U;   /* Rand, EDIV */
    for (k = 0U; k < 16U; ++k) params[12U + k] = ltk[k];
    if (bt_hci_cmd_status(HCI_OP_LE_ENABLE_ENCRYPTION, params,
                          sizeof params, &st) != TIKU_DRV_OK
        || st != 0x00U) {
        TIKU_BT_PRINTF("p14.smp: LE Enable Encryption refused "
                        "(status 0x%02x)\n", st);
        return TIKU_DRV_ERR_INVALID;
    }
    bt_state.smp[conn_idx].state = SMP_ENCRYPTING;
    TIKU_BT_PRINTF("p14.smp: encryption requested (handle=0x%04x)\n",
                    handle);
    return TIKU_DRV_OK;
}

/**
 * @brief As the central, start pairing on @p conn_idx's link: the Pairing
 *        Request goes out and the local P-256 key is started.
 */
/** @brief Whether another link owns the pairing exchange and user prompt. */
static int bt_pairing_busy(uint8_t conn_idx)
{
#if TIKU_BT_CONN_MAX > 1
    if (bt_state.pubkey_owner || bt_state.dhkey_owner) return 1;
#endif
    for (unsigned i = 0; i < TIKU_BT_CONN_MAX; i++)
        if (i != conn_idx && bt_state.conns[i].in_use &&
            bt_state.smp[i].state != SMP_IDLE && bt_state.smp[i].state != SMP_ENCRYPTED)
            return 1;
    return 0;
}

static int bt_smp_init_start(uint8_t conn_idx)
{
    uint8_t req[7];
    int     k;

    if (bt_pairing_busy(conn_idx)) return TIKU_BT_ERR_BUSY;
    bt_smp_session_reset(conn_idx);
    bt_state.smp[conn_idx].initiator = 1U;
    for (k = 0; k < 6; ++k) {
        bt_state.smp[conn_idx].peer_addr_le[k] =
            bt_state.conns[conn_idx].info.peer_addr[5 - k];
    }
    bt_state.smp[conn_idx].peer_addr_type =
        bt_state.conns[conn_idx].info.peer_addr_type;
    if (bt_rand_bytes(bt_state.smp[conn_idx].local_nonce, 16U) != 0) {
        return TIKU_DRV_ERR_INVALID;
    }
    /* This end's IO capability (MITM asked for unless it is
     * NoInputNoOutput), no OOB, SC + Bonding, a 16-byte key, and the
     * identity keys both ways where the build keeps them. */
    req[0] = SMP_OP_PAIRING_REQUEST;
#if (TIKU_BT_PASSKEY + 0)
    req[1] = bt_io_cap;
#else
    req[1] = 0x03U;
#endif
    req[2] = 0x00U;
    req[3] = BT_SMP_AUTHREQ;
    req[4] = 16U;
#if (TIKU_BT_PRIVACY + 0)
    req[5] = SMP_KEYDIST_ID;
    req[6] = SMP_KEYDIST_ID;
#else
    req[5] = 0x00U;
    req[6] = 0x00U;
#endif
    bt_state.smp[conn_idx].own_iocap[0] = req[1];
    bt_state.smp[conn_idx].own_iocap[1] = req[2];
    bt_state.smp[conn_idx].own_iocap[2] = req[3];
    bt_state.smp[conn_idx].state = SMP_WAITING_PUBKEY;
    bt_smp_send(conn_idx, req, sizeof req);
    TIKU_BT_PRINTF("p14.smp: Pairing Request sent (LE-SC, initiator)\n");
    if (bt_smp_local_key(conn_idx) != TIKU_DRV_OK) {
        TIKU_BT_PRINTF("p14.smp: no local P-256 key pair\n");
        bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
        return TIKU_DRV_ERR_INVALID;
    }
    return TIKU_DRV_OK;
}

/** @brief Send PKa once the Pairing Response and the local key are in. */
static void bt_smp_init_try_send_pka(uint8_t conn_idx)
{
    uint8_t pdu[65];
    uint8_t i;

    if (!bt_state.smp[conn_idx].got_response
        || !bt_state.smp[conn_idx].have_pubkey
        || bt_state.smp[conn_idx].pka_sent) {
        return;
    }
    pdu[0] = SMP_OP_PAIRING_PUBLIC_KEY;
    for (i = 0U; i < 64U; ++i) {
        pdu[1U + i] = bt_state.smp[conn_idx].local_pubkey[i];
    }
    bt_smp_send(conn_idx, pdu, sizeof pdu);
    bt_state.smp[conn_idx].pka_sent = 1U;
    TIKU_BT_PRINTF("p14.smp: sent local Public Key (PKa)\n");
}

/** @brief Send the initiator's DHKey check Ea. */
static int bt_smp_init_send_ea(uint8_t conn_idx)
{
    uint8_t Na[16], Nb[16], A[7], B[7], iocap[3], pdu[17];
    uint8_t k;
    int     rc;

    bt_smp_nonces(conn_idx, Na, Nb);
    bt_smp_addrs(conn_idx, A, B);
    for (k = 0U; k < 3U; ++k) iocap[k] = bt_state.smp[conn_idx].own_iocap[k];
    rc = bt_smp_f6(bt_state.smp[conn_idx].mackey, Na, Nb, bt_smp_r(conn_idx),
                   iocap, A, B, &pdu[1]);
    if (rc != TIKU_DRV_OK) return rc;
    pdu[0] = SMP_OP_PAIRING_DHKEY_CHECK;
    bt_smp_send(conn_idx, pdu, sizeof pdu);
    TIKU_BT_PRINTF("p14.smp: sent DH Check Ea\n");
    return TIKU_DRV_OK;
}

/**
 * @brief The central asks for security: with a bond for this peer the
 *        stored key encrypts the link, else pairing starts.
 */
static void bt_smp_init_secure(uint8_t conn_idx)
{
    tiku_bt_bond_record_t rec;
    uint8_t addr_le[6];
    int     k;

    if (bt_state.smp[conn_idx].state != SMP_IDLE) return;  /* under way */
    for (k = 0; k < 6; ++k) {
        addr_le[k] = bt_state.conns[conn_idx].info.peer_addr[5 - k];
    }
    if (bt_bond_find_by_addr(bt_state.conns[conn_idx].info.peer_addr_type,
                             addr_le, &rec) == TIKU_DRV_OK) {
        for (k = 0; k < 16; ++k) bt_state.smp[conn_idx].ltk[k] = rec.ltk[k];
        TIKU_BT_PRINTF("p14.smp: bonded peer: encrypting with the stored "
                        "LTK\n");
        (void)bt_smp_start_encryption(conn_idx, rec.ltk);
        return;
    }
    (void)bt_smp_init_start(conn_idx);
}

/**
 * @brief Keep the bond the pairing on @p conn_idx agreed: its LTK under the
 *        address the peer paired from; MITM marks a passkey or numeric
 *        comparison.
 */
static void bt_smp_bond(uint8_t conn_idx)
{
    tiku_bt_bond_record_t rec;
    uint8_t *p = (uint8_t *)&rec;
    uint8_t k;

    for (k = 0U; k < (uint8_t)sizeof rec; ++k) p[k] = 0U;
    rec.magic          = TIKU_BT_BOND_MAGIC;
    rec.peer_addr_type = bt_state.smp[conn_idx].peer_addr_type;
    /* MSB-first display order, as the scan and connection lists show it. */
    for (k = 0U; k < 6U; ++k) {
        rec.peer_addr[k] = bt_state.conns[conn_idx].info.peer_addr[k];
    }
    for (k = 0U; k < 16U; ++k) rec.ltk[k] = bt_state.smp[conn_idx].ltk[k];
    rec.flags = (uint32_t)(SMP_AUTHREQ_SC
                           | (BT_SMP_AUTHENTICATED(conn_idx) ? SMP_AUTHREQ_MITM
                                                             : 0U));
    TIKU_BT_PRINTF("p14.smp: bond saved slot %u\n",
                    (unsigned)bt_bond_keep(&rec));
    bt_auth_done(conn_idx);
}

/**
 * @brief Distribute this end's identity keys on the encrypted link: its IRK
 *        (zeros in a build without TIKU_BT_PRIVACY) and identity address.
 */
static void bt_smp_send_keys(uint8_t conn_idx)
{
    uint8_t key[17] = {0};
    uint8_t k;

    key[0] = SMP_OP_IDENTITY_INFO;
#if (TIKU_BT_PRIVACY + 0)
    if (bt_local.magic == BT_LOCAL_MAGIC) {
        for (k = 0U; k < 16U; ++k) key[1U + k] = bt_local.irk[k];
    }
#endif
    bt_smp_send(conn_idx, key, sizeof key);
    key[0] = SMP_OP_IDENTITY_ADDR_INFO;
    key[1] = bt_state.addr_type;                /* public or static */
    for (k = 0U; k < 6U; ++k) key[2U + k] = bt_state.bd_addr[5U - k];
    bt_smp_send(conn_idx, key, 8U);
    bt_state.smp[conn_idx].own_keys = 0U;
    TIKU_BT_PRINTF("p14.smp: identity keys sent\n");
}

#if (TIKU_BT_PRIVACY + 0)
/**
 * @brief Take an identity key the peer distributes: its IRK, then its
 *        identity address, which with the IRK goes into its bond.  This end,
 *        when it initiated, sends its own keys after them.
 */
static void bt_smp_take_key(uint8_t conn_idx, const uint8_t *pdu,
                            uint16_t len)
{
    uint8_t k;

    if ((bt_state.smp[conn_idx].peer_keys & SMP_KEYDIST_ID) == 0U) {
        TIKU_BT_PRINTF("p14.smp: key 0x%02x not asked for\n", pdu[0]);
        return;
    }
    if (pdu[0] == SMP_OP_IDENTITY_INFO && len >= 17U) {
        for (k = 0U; k < 16U; ++k) {
            bt_state.smp[conn_idx].peer_irk[k] = pdu[1U + k];
        }
        bt_state.smp[conn_idx].have_irk = 1U;
        return;
    }
    if (pdu[0] != SMP_OP_IDENTITY_ADDR_INFO || len < 8U
        || !bt_state.smp[conn_idx].have_irk) {
        return;
    }
    bt_bond_identity(conn_idx, pdu[1], &pdu[2]);
    bt_state.smp[conn_idx].peer_keys = 0U;
    if (bt_state.smp[conn_idx].initiator && bt_state.smp[conn_idx].own_keys) {
        bt_smp_send_keys(conn_idx);
    }
}
#endif

/**
 * @brief Handle one SMP PDU on a link where this end is the central.
 */
static void bt_handle_smp_initiator(uint8_t conn_idx, const uint8_t *pdu,
                                    uint16_t len)
{
    uint8_t i;

    switch (pdu[0]) {
    case SMP_OP_SECURITY_REQUEST:
        TIKU_BT_PRINTF("p14.smp: Security Request from the peripheral\n");
        bt_smp_init_secure(conn_idx);
        return;

    case SMP_OP_PAIRING_RESPONSE:
        if (len < 7U || bt_state.smp[conn_idx].state != SMP_WAITING_PUBKEY
            || bt_state.smp[conn_idx].got_response) {
            break;
        }
        if ((pdu[3] & SMP_AUTHREQ_SC) == 0U) {
            bt_smp_send_failed(conn_idx, SMP_ERR_PAIRING_NOT_SUPPORTED);
            return;
        }
#if (TIKU_BT_PASSKEY + 0)
        if (pdu[1] > TIKU_BT_IO_KEYBOARD_DISPLAY) {
            bt_smp_send_failed(conn_idx, SMP_ERR_INVALID_PARAMETERS);
            return;
        }
#endif
        bt_state.smp[conn_idx].peer_iocap[0] = pdu[1];   /* IOCap   */
        bt_state.smp[conn_idx].peer_iocap[1] = pdu[2];   /* OOB     */
        bt_state.smp[conn_idx].peer_iocap[2] = pdu[3];   /* AuthReq */
        bt_state.smp[conn_idx].got_response  = 1U;
#if (TIKU_BT_PRIVACY + 0)
        /* The identity keys agreed: the initiator's, then the responder's. */
        bt_state.smp[conn_idx].own_keys  = (uint8_t)(pdu[5] & SMP_KEYDIST_ID);
        bt_state.smp[conn_idx].peer_keys = (uint8_t)(pdu[6] & SMP_KEYDIST_ID);
#endif
        TIKU_BT_PRINTF("p14.smp: Pairing Response in\n");
#if (TIKU_BT_PASSKEY + 0)
        if (bt_smp_choose(conn_idx, bt_state.smp[conn_idx].own_iocap[0],
                          pdu[1], (uint8_t)(bt_state.smp[conn_idx].own_iocap[2]
                                            | pdu[3])) != 0) {
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
#endif
        bt_smp_init_try_send_pka(conn_idx);
        return;

    case SMP_OP_PAIRING_PUBLIC_KEY:
        if (len < 65U || !bt_state.smp[conn_idx].pka_sent
            || bt_state.smp[conn_idx].have_peer_pubkey) {
            break;
        }
        for (i = 0U; i < 64U; ++i) {
            bt_state.smp[conn_idx].peer_pubkey[i] = pdu[1U + i];
        }
        bt_state.smp[conn_idx].have_peer_pubkey = 1U;
        bt_state.smp[conn_idx].state = SMP_WAITING_CONFIRM;
        TIKU_BT_PRINTF("p14.smp: received peer Public Key (PKb)\n");
        if (bt_smp_try_request_dhkey(conn_idx) != TIKU_DRV_OK) {
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
#if (TIKU_BT_PASSKEY + 0)
        bt_smp_pk_next(conn_idx);          /* a passkey entry's first round */
#endif
        return;

    case SMP_OP_PAIRING_CONFIRM:
        if (len < 17U
            || bt_state.smp[conn_idx].state != SMP_WAITING_CONFIRM) {
            break;
        }
#if (TIKU_BT_PASSKEY + 0)
        /* In a passkey entry the responder answers this end's confirm. */
        if (bt_smp_by_passkey(conn_idx)
            && !bt_state.smp[conn_idx].confirm_sent) {
            break;
        }
#endif
        for (i = 0U; i < 16U; ++i) {
            bt_state.smp[conn_idx].peer_confirm[i] = pdu[1U + i];
        }
        {
            uint8_t out[17];
            out[0] = SMP_OP_PAIRING_RANDOM;
            for (i = 0U; i < 16U; ++i) {
                out[1U + i] = bt_state.smp[conn_idx].local_nonce[i];
            }
            bt_state.smp[conn_idx].state = SMP_WAITING_RANDOM;
            bt_smp_send(conn_idx, out, sizeof out);
            TIKU_BT_PRINTF("p14.smp: Cb in, sent Pairing Random Na\n");
        }
        return;

    case SMP_OP_PAIRING_RANDOM: {
        uint8_t cb[16];
        if (len < 17U
            || bt_state.smp[conn_idx].state != SMP_WAITING_RANDOM) {
            break;
        }
        for (i = 0U; i < 16U; ++i) {
            bt_state.smp[conn_idx].peer_nonce[i] = pdu[1U + i];
        }
        bt_state.smp[conn_idx].have_peer_random = 1U;
        /* The responder committed to Nb in Cb = f4(PKbx, PKax, Nb, z), z
         * the round's passkey bit in a passkey entry, else 0. */
        if (bt_smp_f4(bt_state.smp[conn_idx].peer_pubkey,
                      bt_state.smp[conn_idx].local_pubkey,
                      bt_state.smp[conn_idx].peer_nonce,
                      bt_smp_z(conn_idx), cb)
            != TIKU_DRV_OK) {
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
        for (i = 0U; i < 16U; ++i) {
            if (cb[i] != bt_state.smp[conn_idx].peer_confirm[i]) {
                bt_smp_send_failed(conn_idx, SMP_ERR_CONFIRM_VALUE_FAILED);
                return;
            }
        }
        TIKU_BT_PRINTF("p14.smp: Nb in, Cb checks\n");
        if (bt_smp_pk_more(conn_idx)) {
#if (TIKU_BT_PASSKEY + 0)
            bt_smp_pk_next(conn_idx);      /* the next passkey bit */
#endif
            return;
        }
        bt_state.smp[conn_idx].state      = SMP_WAITING_DHCHECK;
        bt_state.smp[conn_idx].pending_f5 = 1U;
        bt_smp_numeric(conn_idx);
        (void)bt_smp_try_derive_keys(conn_idx);   /* Ea goes out from it */
        return;
    }

    case SMP_OP_PAIRING_DHKEY_CHECK: {
        uint8_t Na[16], Nb[16], A[7], B[7], iocap[3], eb[16];
        if (len < 17U
            || bt_state.smp[conn_idx].state != SMP_WAITING_DHCHECK
            || bt_state.smp[conn_idx].pending_f5) {
            break;
        }
        bt_smp_nonces(conn_idx, Na, Nb);
        bt_smp_addrs(conn_idx, A, B);
        for (i = 0U; i < 3U; ++i) iocap[i] = bt_state.smp[conn_idx].peer_iocap[i];
        if (bt_smp_f6(bt_state.smp[conn_idx].mackey, Nb, Na,
                      bt_smp_r(conn_idx), iocap, B, A, eb) != TIKU_DRV_OK) {
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
        for (i = 0U; i < 16U; ++i) {
            if (eb[i] != pdu[1U + i]) {
                bt_smp_send_failed(conn_idx, SMP_ERR_DHKEY_CHECK_FAILED);
                return;
            }
        }
        TIKU_BT_PRINTF("p14.smp: Eb checks: paired\n");
        bt_smp_bond(conn_idx);
        if (bt_smp_start_encryption(conn_idx, bt_state.smp[conn_idx].ltk)
            != TIKU_DRV_OK) {
            bt_smp_session_reset(conn_idx);
        }
        return;
    }

    case SMP_OP_PAIRING_FAILED:
        if (len >= 2U) {
            TIKU_BT_PRINTF("p14.smp: peer sent Pairing Failed "
                            "reason=0x%02x\n", pdu[1]);
        }
        bt_smp_session_reset(conn_idx);
        return;

#if (TIKU_BT_PRIVACY + 0)
    case SMP_OP_IDENTITY_INFO:
    case SMP_OP_IDENTITY_ADDR_INFO:
        bt_smp_take_key(conn_idx, pdu, len);
        return;
#else
    case SMP_OP_IDENTITY_INFO:
    case SMP_OP_IDENTITY_ADDR_INFO:
#endif
    case SMP_OP_SIGNING_INFO:
        /* Keys a responder distributes unasked: taken, not kept. */
        TIKU_BT_PRINTF("p14.smp: key 0x%02x from the responder\n", pdu[0]);
        return;

    default:
        break;
    }
    TIKU_BT_PRINTF("p14.smp: unexpected opcode 0x%02x (state=%u)\n", pdu[0],
                    bt_state.smp[conn_idx].state);
    bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
}

/*---------------------------------------------------------------------------*/
/* SMP main handler                                                          */
/*---------------------------------------------------------------------------*/
/**
 * @brief The responder's check of the initiator's Ea (held in the session)
 *        under the derived MacKey: Eb back and the bond, or Pairing Failed.
 */
static void bt_smp_resp_check_ea(uint8_t conn_idx)
{
    uint8_t Na[16], Nb[16];
    uint8_t A_init[7], A_resp[7];
    uint8_t Ea_exp[16];
    uint8_t i;
    int     match = 1;

    bt_state.smp[conn_idx].have_peer_check = 0U;
    for (i = 0U; i < 16U; ++i) Na[i] = bt_state.smp[conn_idx].peer_nonce[i];
    for (i = 0U; i < 16U; ++i) Nb[i] = bt_state.smp[conn_idx].local_nonce[i];
    bt_smp_addr_block(bt_state.smp[conn_idx].peer_addr_type,
                      bt_state.conns[conn_idx].info.peer_addr, A_init);
    bt_smp_own_block(conn_idx, A_resp);
    /* Expected Ea = f6(MacKey, Na, Nb, rb, IOcapA, A_init, A_resp), rb the
     * passkey or 0, IOcapA the initiator's Pairing Request bytes as on the
     * wire. */
    if (bt_smp_f6(bt_state.smp[conn_idx].mackey, Na, Nb, bt_smp_r(conn_idx),
                  bt_state.smp[conn_idx].peer_iocap,
                  A_init, A_resp, Ea_exp) != TIKU_DRV_OK) {
        bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
        return;
    }
    for (i = 0U; i < 16U; ++i) {
        if (Ea_exp[i] != bt_state.smp[conn_idx].peer_check[i]) match = 0;
    }
    if (!match) {
        bt_smp_send_failed(conn_idx, SMP_ERR_DHKEY_CHECK_FAILED);
        return;
    }
    /* Peer's Ea is valid. Compute and emit Eb -- spec
     * requires responder to send DHKey Check in response to
     * receiving the initiator's DHKey Check. */
    if (bt_smp_send_dhkey_check(conn_idx) != TIKU_DRV_OK) {
        bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
        return;
    }
    /* Persist bond + wait for LE LTK Request (the chip raises it
     * once the central issues LL_ENC_REQ on the link). */
    bt_smp_bond(conn_idx);
    bt_state.smp[conn_idx].state = SMP_ENCRYPTING;
}

/**
 * @brief Handle one incoming SMP PDU on L2CAP CID 6
 *
 * Drives the LE-SC Just-Works peripheral pairing state machine. See
 * the comment block above bt_aes128_ecb for the full sequence.
 *
 * @param conn_idx  Connection table index
 * @param pdu       SMP PDU bytes (opcode at [0])
 * @param len       Length of @p pdu in bytes
 */
static void bt_handle_smp(uint8_t conn_idx, const uint8_t *pdu,
                          uint16_t len)
{
    if (len < 1U) return;
    if (bt_state.conns[conn_idx].info.role == 0U) {   /* this end: central */
        bt_handle_smp_initiator(conn_idx, pdu, len);
        return;
    }
    switch (pdu[0]) {
    case SMP_OP_PAIRING_REQUEST: {
        if (bt_pairing_busy(conn_idx)) {
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
        if (len < 7U) {
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
        /* Peer's IOcap block sits at pdu[1..3]: IOCap, OOB, AuthReq.
         * SMP Pairing Request octet order is IOcap || OOB || AuthReq
         * but the IOcap input to f6 is AuthReq || OOB || IOcap --
         * keep that ordering distinction crisp by storing as on-wire
         * (octet 1..3) and re-laying-out into f6 form on use. */
        bt_state.smp[conn_idx].peer_iocap[0] = pdu[1]; /* IOCap   */
        bt_state.smp[conn_idx].peer_iocap[1] = pdu[2]; /* OOB     */
        bt_state.smp[conn_idx].peer_iocap[2] = pdu[3]; /* AuthReq */
        /* Legacy pairing not supported: refuse if peer didn't set SC. */
        if ((pdu[3] & SMP_AUTHREQ_SC) == 0U) {
            bt_smp_send_failed(conn_idx, SMP_ERR_PAIRING_NOT_SUPPORTED);
            TIKU_BT_PRINTF("p14.smp: peer requested legacy pairing "
                            "(AuthReq=0x%02x); LE-SC only\n", pdu[3]);
            return;
        }
#if (TIKU_BT_PASSKEY + 0)
        if (pdu[1] > TIKU_BT_IO_KEYBOARD_DISPLAY) {
            bt_smp_send_failed(conn_idx, SMP_ERR_INVALID_PARAMETERS);
            return;
        }
#endif
        /* Build Pairing Response: this end's IO capability, OOB=0,
         * AuthReq=SC|Bonding (and MITM unless NoInputNoOutput),
         * MaxKeySize=16. Of the keys the initiator asks to swap, only
         * identity keys: it may send its IRK and identity address, and this
         * end sends its own once the link is encrypted (see the Encryption
         * Change handler). EncKey is legacy and SignKey unused, so neither
         * is offered. */
        {
            uint8_t rsp[7];
            uint8_t peer_initkd = (len >= 6U) ? pdu[5] : 0U;
            uint8_t peer_respkd = (len >= 7U) ? pdu[6] : 0U;
            rsp[0] = SMP_OP_PAIRING_RESPONSE;
#if (TIKU_BT_PASSKEY + 0)
            rsp[1] = bt_io_cap;
#else
            rsp[1] = 0x03U;                           /* IOCap NoIN/NoOUT */
#endif
            rsp[2] = 0x00U;                           /* OOB no           */
            rsp[3] = BT_SMP_AUTHREQ;
            rsp[4] = 16U;                             /* MaxKeySize       */
            rsp[5] = (uint8_t)(peer_initkd & SMP_KEYDIST_ID);
            rsp[6] = (uint8_t)(peer_respkd & SMP_KEYDIST_ID);
            bt_state.smp[conn_idx].own_iocap[0] = rsp[1];
            bt_state.smp[conn_idx].own_iocap[1] = rsp[2];
            bt_state.smp[conn_idx].own_iocap[2] = rsp[3];
            (void)bt_send_acl(bt_state.conns[conn_idx].info.handle,
                              L2CAP_CID_SMP, rsp, sizeof rsp);
        }
        /* Cache peer addr in LE form for f5/f6 / bond keying. */
        {
            int k;
            for (k = 0; k < 6; ++k) {
                bt_state.smp[conn_idx].peer_addr_le[k] =
                    bt_state.conns[conn_idx].info.peer_addr[5 - k];
            }
            bt_state.smp[conn_idx].peer_addr_type =
                bt_state.conns[conn_idx].info.peer_addr_type;
        }
        /* Pull entropy and pre-arm chip-side P-256 public key fetch. */
        if (bt_rand_bytes(bt_state.smp[conn_idx].local_nonce, 16U) != 0) {
            TIKU_BT_PRINTF("p14.smp: no entropy for the nonce\n");
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
        bt_smp_session_reset(conn_idx);           /* responder's side */
        bt_state.smp[conn_idx].own_keys =
            (uint8_t)(((len >= 7U) ? pdu[6] : 0U) & SMP_KEYDIST_ID);
#if (TIKU_BT_PRIVACY + 0)
        bt_state.smp[conn_idx].peer_keys =
            (uint8_t)(((len >= 6U) ? pdu[5] : 0U) & SMP_KEYDIST_ID);
#endif
        bt_state.smp[conn_idx].state             = SMP_WAITING_PUBKEY;
        TIKU_BT_PRINTF("p14.smp: Pairing Request -> Pairing Response "
                        "(LE-SC)\n");
#if (TIKU_BT_PASSKEY + 0)
        if (bt_smp_choose(conn_idx, pdu[1], bt_io_cap,
                          (uint8_t)(pdu[3] | bt_state.smp[conn_idx]
                                                 .own_iocap[2])) != 0) {
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
#endif
        if (bt_smp_local_key(conn_idx) != TIKU_DRV_OK) {
            TIKU_BT_PRINTF("p14.smp: no local P-256 key pair\n");
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
        break;
    }

    case SMP_OP_PAIRING_PUBLIC_KEY: {
        uint8_t i;
        if (len < 65U) {
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
        if (bt_state.smp[conn_idx].state != SMP_WAITING_PUBKEY) {
            TIKU_BT_PRINTF("p14.smp: unexpected Public Key (state=%u)\n",
                            bt_state.smp[conn_idx].state);
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
        for (i = 0U; i < 64U; ++i) {
            bt_state.smp[conn_idx].peer_pubkey[i] = pdu[1U + i];
        }
        bt_state.smp[conn_idx].have_peer_pubkey  = 1U;
        bt_state.smp[conn_idx].pending_pubkey_tx = 1U;
        /* Kick chip-side DHKey computation as soon as the local key is in
         * too, so it overlaps with the SMP confirm-exchange. */
        if (bt_smp_try_request_dhkey(conn_idx) != TIKU_DRV_OK) {
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
        /* If the local pubkey is already in hand from the chip, fire off
         * pubkey + confirm now. Otherwise the pubkey-complete handler
         * will trigger it later. */
        bt_smp_try_send_pubkey_confirm(conn_idx);
        TIKU_BT_PRINTF("p14.smp: received peer Public Key\n");
        break;
    }

    case SMP_OP_PAIRING_RANDOM: {
        uint8_t i;
        if (len < 17U) {
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
        if (bt_state.smp[conn_idx].state != SMP_WAITING_RANDOM) {
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
        for (i = 0U; i < 16U; ++i) {
            bt_state.smp[conn_idx].peer_nonce[i] = pdu[1U + i];
        }
        bt_state.smp[conn_idx].have_peer_random = 1U;
#if (TIKU_BT_PASSKEY + 0)
        /* A passkey round: the initiator committed to Nai in
         * Cai = f4(PKax, PKbx, Nai, z). */
        if (bt_smp_by_passkey(conn_idx)) {
            uint8_t ca[16];
            if (bt_smp_f4(bt_state.smp[conn_idx].peer_pubkey,
                          bt_state.smp[conn_idx].local_pubkey,
                          bt_state.smp[conn_idx].peer_nonce,
                          bt_smp_z(conn_idx), ca) != TIKU_DRV_OK) {
                bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
                return;
            }
            for (i = 0U; i < 16U; ++i) {
                if (ca[i] != bt_state.smp[conn_idx].peer_confirm[i]) {
                    bt_smp_send_failed(conn_idx,
                                       SMP_ERR_CONFIRM_VALUE_FAILED);
                    return;
                }
            }
        }
#endif
        /* Send the Pairing Random (Nb). */
        {
            uint8_t pdu_out[17];
            pdu_out[0] = SMP_OP_PAIRING_RANDOM;
            for (i = 0U; i < 16U; ++i) {
                pdu_out[1U + i] = bt_state.smp[conn_idx].local_nonce[i];
            }
            (void)bt_send_acl(bt_state.conns[conn_idx].info.handle,
                              L2CAP_CID_SMP, pdu_out, sizeof pdu_out);
            TIKU_BT_PRINTF("p14.smp: sent Pairing Random Nb\n");
        }
        if (bt_smp_pk_more(conn_idx)) {
            break;                        /* the next passkey bit's Cai */
        }
        bt_state.smp[conn_idx].state      = SMP_WAITING_DHCHECK;
        bt_state.smp[conn_idx].pending_f5 = 1U;
        bt_smp_numeric(conn_idx);
        (void)bt_smp_try_derive_keys(conn_idx);
        break;
    }

#if (TIKU_BT_PASSKEY + 0)
    case SMP_OP_PAIRING_CONFIRM: {
        uint8_t i;
        /* A passkey round's Cai; the answer waits for the passkey. */
        if (len < 17U || !bt_smp_by_passkey(conn_idx)
            || bt_state.smp[conn_idx].state != SMP_WAITING_CONFIRM
            || bt_state.smp[conn_idx].held_confirm) {
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
        for (i = 0U; i < 16U; ++i) {
            bt_state.smp[conn_idx].peer_confirm[i] = pdu[1U + i];
        }
        bt_state.smp[conn_idx].held_confirm = 1U;
        bt_smp_pk_next(conn_idx);
        break;
    }
#endif

    case SMP_OP_PAIRING_DHKEY_CHECK: {
        uint8_t i;
        if (len < 17U) {
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
        if (bt_state.smp[conn_idx].state != SMP_WAITING_DHCHECK) {
            bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
            return;
        }
        for (i = 0U; i < 16U; ++i) {
            bt_state.smp[conn_idx].peer_check[i] = pdu[1U + i];
        }
        bt_state.smp[conn_idx].have_peer_check = 1U;
        /* A quick initiator's Ea can beat a slow controller's DHKey (the
         * EM9305 under a Mac), or the user's yes to a numeric comparison:
         * held, and checked once f5 has run and the user agreed. */
        if (bt_state.smp[conn_idx].pending_f5) {
            TIKU_BT_PRINTF("p14.smp: DH Check Ea before the DHKey, held\n");
            break;
        }
        if (!BT_SMP_USER_OK(conn_idx)) {
            TIKU_BT_PRINTF("p14.smp: DH Check Ea held for the user\n");
            break;
        }
        bt_smp_resp_check_ea(conn_idx);
        break;
    }

    case SMP_OP_PAIRING_FAILED: {
        if (len >= 2U) {
            TIKU_BT_PRINTF("p14.smp: peer sent Pairing Failed "
                            "reason=0x%02x\n", pdu[1]);
        }
        bt_smp_session_reset(conn_idx);
        break;
    }

    case SMP_OP_SECURITY_REQUEST:
        /* From an already-paired central; honoured by
         * doing nothing here (the chip drives the encryption restart
         * via LE LTK Request when the central asks). */
        TIKU_BT_PRINTF("p14.smp: Security Request received (ignored)\n");
        break;

#if (TIKU_BT_PRIVACY + 0)
    case SMP_OP_IDENTITY_INFO:
    case SMP_OP_IDENTITY_ADDR_INFO:
        bt_smp_take_key(conn_idx, pdu, len);
        break;
#else
    case SMP_OP_IDENTITY_INFO:
    case SMP_OP_IDENTITY_ADDR_INFO:
#endif
    case SMP_OP_SIGNING_INFO:
        /* Keys the initiator distributes after encryption that this
         * build does not keep: taken, not kept. */
        TIKU_BT_PRINTF("p14.smp: key 0x%02x from the initiator\n", pdu[0]);
        break;

    default:
        TIKU_BT_PRINTF("p14.smp: unknown opcode 0x%02x\n", pdu[0]);
        bt_smp_send_failed(conn_idx, SMP_ERR_UNSPECIFIED_REASON);
        break;
    }
}

/*---------------------------------------------------------------------------*/
/* LE LTK Request -- central asks for the bond LTK                          */
/*---------------------------------------------------------------------------*/
/*
 * Triggered by the central via LL_ENC_REQ; the chip surfaces it as
 * LE Meta subevent 0x05. The bond is looked up by peer addr (or falls
 * back to the in-memory SMP session if pairing just completed) and the
 * LTK returned -- or an LTK Request Negative Reply is sent when no key
 * is held for this peer.
 */

/**
 * @brief Handle one LE Long Term Key Request meta-event
 *
 * @param pkt  HCI event bytes including the type byte at offset 0
 * @param len  Length of @p pkt in bytes
 */
static void bt_handle_le_ltk_request(const uint8_t *pkt, int len)
{
    /* Layout (after pkt[3]=subevt 0x05):
     *   [4..5]   connection handle (LE)
     *   [6..13]  random_number (8 B, LE)
     *   [14..15] ediv (2 B, LE)
     * For LE-SC, random_number and ediv are both 0. */
    uint16_t handle;
    int      conn_idx;
    uint8_t  ltk[16];
    int      have_ltk = 0;
    uint8_t  k;

    if (len < 16) return;
    handle   = (uint16_t)(pkt[4] | ((uint16_t)pkt[5] << 8));
    conn_idx = bt_conn_find(handle);
    if (conn_idx < 0) {
        TIKU_BT_PRINTF("p14.smp: LE LTK Request for unknown handle "
                        "0x%04x\n", handle);
        return;
    }

    /* Try in-memory session first (just-paired path). */
    if (bt_state.smp[conn_idx].state == SMP_ENCRYPTING
        || bt_state.smp[conn_idx].state == SMP_ENCRYPTED) {
        for (k = 0U; k < 16U; ++k) ltk[k] = bt_state.smp[conn_idx].ltk[k];
        have_ltk = 1;
    } else {
        /* Reconnect path: look up by peer addr. */
        tiku_bt_bond_record_t rec;
        uint8_t addr_le[6];
        int     j;
        for (j = 0; j < 6; ++j) {
            addr_le[j] =
                bt_state.conns[conn_idx].info.peer_addr[5 - j];
        }
        if (bt_bond_find_by_addr(
                bt_state.conns[conn_idx].info.peer_addr_type,
                addr_le, &rec) == TIKU_DRV_OK) {
            for (k = 0U; k < 16U; ++k) ltk[k] = rec.ltk[k];
            have_ltk = 1;
            /* Hydrate the SMP session so the ENCRYPTED state lands. */
            for (k = 0U; k < 16U; ++k) {
                bt_state.smp[conn_idx].ltk[k] = ltk[k];
            }
        }
    }

    if (have_ltk) {
        uint8_t cmd[4 + 18];
        cmd[0] = HCI_PKT_TYPE_CMD;
        cmd[1] = (uint8_t)(HCI_OP_LE_LTK_REQUEST_REPLY & 0xFFU);
        cmd[2] = (uint8_t)((HCI_OP_LE_LTK_REQUEST_REPLY >> 8) & 0xFFU);
        cmd[3] = 18U;
        cmd[4] = (uint8_t)(handle & 0xFFU);
        cmd[5] = (uint8_t)((handle >> 8) & 0xFFU);
        for (k = 0U; k < 16U; ++k) cmd[6U + k] = ltk[k];
        (void)tiku_bt_send(cmd, sizeof cmd);
        bt_state.smp[conn_idx].state = SMP_ENCRYPTING;
        TIKU_BT_PRINTF("p14.smp: LE LTK Request -> Reply with stored "
                        "LTK (handle=0x%04x)\n", handle);
    } else {
        uint8_t cmd[4 + 2];
        cmd[0] = HCI_PKT_TYPE_CMD;
        cmd[1] = (uint8_t)(HCI_OP_LE_LTK_REQUEST_NEGATIVE_REPLY & 0xFFU);
        cmd[2] = (uint8_t)((HCI_OP_LE_LTK_REQUEST_NEGATIVE_REPLY >> 8) & 0xFFU);
        cmd[3] = 2U;
        cmd[4] = (uint8_t)(handle & 0xFFU);
        cmd[5] = (uint8_t)((handle >> 8) & 0xFFU);
        (void)tiku_bt_send(cmd, sizeof cmd);
        TIKU_BT_PRINTF("p14.smp: LE LTK Request -> Negative Reply "
                        "(no bond, handle=0x%04x)\n", handle);
    }
}

/*---------------------------------------------------------------------------*/
/* GAP advertising (phase 7) helpers                                         */
/*---------------------------------------------------------------------------*/
/*
 * Bluetooth Core Spec, Vol 6 Part B 2.3.1 (Advertising Channel PDU
 * payload) caps the AD records at 31 bytes for legacy advertising.
 * Each AD record is `[len][type][data...]` where `len` covers `type`
 * + `data`. The advertising data therefore lays out as:
 *
 *   [02][AD_TYPE_FLAGS][AD_FLAGS_LE_GENERAL_DISC]
 *   [N+1][AD_TYPE_COMPLETE_LOCAL_NAME][name × N]
 *
 * That's 3 + 2 + N bytes; the chip pads the remaining bytes to 31
 * with zeros (the full 31 go out in the LE_Set_Advertising_Data
 * payload anyway).
 */

/** Length of the local-name string, capped at the advertising limit. */
static uint8_t bt_strlen_capped(const char *s, uint8_t cap)
{
    uint8_t n = 0U;
    while (n < cap && s[n] != '\0') ++n;
    return n;
}

#if (TIKU_BT_EXTENDED + 0)
static int bt_ext_advertise_setup(uint8_t properties, uint8_t primary,
                                   uint8_t secondary, uint16_t interval,
                                   const uint8_t *ad, uint8_t ad_len,
                                   const uint8_t *rsp, uint8_t rsp_len);
static int bt_ext_named(const char *name, uint8_t name_len,
                          uint8_t adv_type, const uint8_t *uuid128);
#endif

/**
 * @brief Issue the LE advertising-bring-up command sequence
 *
 * Each command's Command Complete event is awaited and the status
 * byte checked; a non-zero status anywhere aborts the chain. Caller
 * should leave bt_state.advertising clear when this returns non-OK.
 *
 * @param name      Local name to embed in the Complete Local Name AD
 *                  record. Need NOT be NUL-terminated; @p name_len is
 *                  authoritative.
 * @param name_len  Length of @p name in bytes (1..26).
 * @param adv_type  0x00 ADV_IND (connectable) or 0x03 ADV_NONCONN_IND
 * @param uuid128   A 128-bit service UUID for the scan response of a
 *                  connectable advert, or NULL
 * @return TIKU_DRV_OK on success, TIKU_DRV_ERR_INVALID if any
 *         Command Complete event reports a non-zero status,
 *         or a transport error from bt_hci_cmd_response().
 */
static int bt_advertise_setup(const char *name, uint8_t name_len,
                              uint8_t adv_type, const uint8_t *uuid128)
{
    int     rc;
    int     n;
    uint8_t evt[64];

#if (TIKU_BT_EXTENDED + 0)
    if (bt_state.ext_commands) {
        return bt_ext_named(name, name_len, adv_type, uuid128);
    }
#endif
    /* Step 0: belt-and-braces LE_Set_Advertising_Enable(0). The chip
     * returns "Command Disallowed" (status 0x0C) on Set_Adv_Params
     * if its internal adv state machine is mid-transition (most
     * commonly: right after a connection drop, where the
     * link-layer cleanup hasn't fully released the adv state yet).
     * Disabling first puts the chip into a known state. Ignore
     * the rc -- it'll fail harmlessly if adv was already off. */
    {
        uint8_t en0 = 0U;
        (void)bt_hci_cmd_response(HCI_OP_LE_SET_ADV_ENABLE, &en0, 1U,
                                  evt, sizeof evt, &n);
    }
    /* With privacy on, a private address older than its time is renewed
     * while advertising is off. */
    bt_rpa_refresh(0U);

    /* Step 1: LE_Set_Advertising_Parameters (15 bytes).
     *   interval_min = 0x00A0 (100 ms, 0.625 ms units)
     *   interval_max = 0x00F0 (150 ms)
     *   adv_type     = 0x00 ADV_IND (connectable, scannable, undirected)
     *   own_addr_type= public, or random static where the controller
     *                  has no public address, or random for a private one
     *   peer_*       = 0 (only used for directed advertising)
     *   channel_map  = 0x07 (all three advertising channels 37/38/39)
     *   filter       = 0x00 accept all
     */
    {
        const uint8_t params[15] = {
            0xA0U, 0x00U,                     /* interval_min LE */
            0xF0U, 0x00U,                     /* interval_max LE */
            adv_type,                         /* ADV_IND / NONCONN */
            bt_own_type(),                    /* own_addr_type */
            0x00U,                            /* peer_addr_type */
            0x00U, 0x00U, 0x00U, 0x00U,
            0x00U, 0x00U,                     /* peer_addr (zeros) */
            0x07U,                            /* channel map all */
            0x00U,                            /* filter policy */
        };
        rc = bt_hci_cmd_response(HCI_OP_LE_SET_ADV_PARAMS,
                                 params, sizeof params,
                                 evt, sizeof evt, &n);
        if (rc != TIKU_DRV_OK || n < 7 || evt[6] != 0x00U) {
            TIKU_BT_PRINTF("p7.A: LE_Set_Adv_Params FAIL rc=%d "
                            "status=0x%02x\n", rc,
                            (n >= 7) ? evt[6] : 0xFFU);
            return (rc == TIKU_DRV_OK) ? TIKU_DRV_ERR_INVALID : rc;
        }
        TIKU_BT_PRINTF("p7.A: LE_Set_Adv_Params OK "
                        "(100..150ms, %s)\n",
                        adv_type == 0x00U ? "ADV_IND" : "ADV_NONCONN_IND");
    }

    /* Step 2: LE_Set_Advertising_Data (32 bytes: 1 len + 31 data). */
    {
        uint8_t  payload[32] = {0};
        uint8_t  data[31]    = {0};
        uint8_t  off         = 0U;

        /* Flags AD record (3 bytes): len, type, value. */
        data[off++] = 0x02U;
        data[off++] = AD_TYPE_FLAGS;
        data[off++] = AD_FLAGS_LE_GENERAL_DISC;

        /* Complete Local Name AD record (2 + name_len bytes). */
        data[off++] = (uint8_t)(1U + name_len);
        data[off++] = AD_TYPE_COMPLETE_LOCAL_NAME;
        {
            uint8_t i;
            for (i = 0U; i < name_len; ++i) data[off + i] = (uint8_t)name[i];
            off = (uint8_t)(off + name_len);
        }

        payload[0] = off;                /* Advertising_Data_Length */
        {
            uint8_t i;
            for (i = 0U; i < 31U; ++i) payload[1U + i] = data[i];
        }

        rc = bt_hci_cmd_response(HCI_OP_LE_SET_ADV_DATA,
                                 payload, sizeof payload,
                                 evt, sizeof evt, &n);
        if (rc != TIKU_DRV_OK || n < 7 || evt[6] != 0x00U) {
            TIKU_BT_PRINTF("p7.B: LE_Set_Adv_Data FAIL rc=%d "
                            "status=0x%02x\n", rc,
                            (n >= 7) ? evt[6] : 0xFFU);
            return (rc == TIKU_DRV_OK) ? TIKU_DRV_ERR_INVALID : rc;
        }
        TIKU_BT_PRINTF("p7.B: LE_Set_Adv_Data OK (%u B used "
                        "of 31)\n", off);
    }

    /* Step 2b: a connectable advert's scan response: the service UUID
     * as a Complete List of 128-bit Service UUIDs (18 bytes), or
     * nothing, which clears one an earlier advert set. */
    if (adv_type == 0x00U) {
        uint8_t payload[32] = {0};
        if (uuid128 != (const uint8_t *)0) {
            uint8_t k;
            payload[0] = 18U;            /* Scan_Response_Data_Length */
            payload[1] = 17U;            /* AD length: type + 16 bytes */
            payload[2] = 0x07U;          /* Complete List, 128-bit     */
            for (k = 0U; k < 16U; ++k) payload[3U + k] = uuid128[k];
        }
        rc = bt_hci_cmd_response(HCI_OP_LE_SET_SCAN_RSP_DATA,
                                 payload, sizeof payload,
                                 evt, sizeof evt, &n);
        if (rc != TIKU_DRV_OK || n < 7 || evt[6] != 0x00U) {
            TIKU_BT_PRINTF("p7.B: LE_Set_Scan_Rsp_Data FAIL rc=%d "
                            "status=0x%02x\n", rc,
                            (n >= 7) ? evt[6] : 0xFFU);
            return (rc == TIKU_DRV_OK) ? TIKU_DRV_ERR_INVALID : rc;
        }
    }

    /* Step 3: LE_Set_Advertising_Enable(1). */
    {
        uint8_t en = 1U;
        rc = bt_hci_cmd_response(HCI_OP_LE_SET_ADV_ENABLE,
                                 &en, 1U, evt, sizeof evt, &n);
        if (rc != TIKU_DRV_OK || n < 7 || evt[6] != 0x00U) {
            TIKU_BT_PRINTF("p7.C: LE_Set_Adv_Enable(1) FAIL rc=%d "
                            "status=0x%02x\n", rc,
                            (n >= 7) ? evt[6] : 0xFFU);
            return (rc == TIKU_DRV_OK) ? TIKU_DRV_ERR_INVALID : rc;
        }
        /* Cache for the ATT layer's Device Name response. */
        {
            uint8_t i;
            for (i = 0U; i < name_len; ++i) bt_state.adv_name[i] = name[i];
            bt_state.adv_name_len = name_len;
        }
        /* TIKU_PRINTF doesn't support %.*s; copy into a NUL-terminated
         * local so %s renders properly. name_len is capped at
         * TIKU_BT_ADV_NAME_MAX (26) so the buffer fits. */
        {
            char nz[TIKU_BT_ADV_NAME_MAX + 1];
            uint8_t i;
            for (i = 0U; i < name_len; ++i) nz[i] = name[i];
            nz[name_len] = '\0';
            TIKU_BT_PRINTF("p7.C: LE_Set_Adv_Enable(1) OK *** "
                            "advertising as \"%s\" ***\n", nz);
        }
    }
    return TIKU_DRV_OK;
}

/*---------------------------------------------------------------------------*/
/* GAP scanning (phase 8) helpers                                            */
/*---------------------------------------------------------------------------*/

/** Convert milliseconds to chip 0.625 ms units, clamped to the LE
 *  HCI 16-bit valid range [0x0004 .. 0x4000] (= 2.5 ms .. 10.24 s). */
static uint16_t bt_ms_to_chip_units(uint16_t ms)
{
    uint32_t v = ((uint32_t)ms * 1000UL) / 625UL;
    if (v < 0x0004UL) v = 0x0004UL;
    if (v > 0x4000UL) v = 0x4000UL;
    return (uint16_t)v;
}

#if (TIKU_BT_EXTENDED + 0)
/** @brief Send an extended GAP command and check its completion status. */
static int bt_ext_command(uint16_t opcode, const uint8_t *p, uint8_t len)
{
    uint8_t evt[16];
    int n;
    int rc = bt_hci_cmd_response(opcode, p, len, evt, sizeof evt, &n);
    if (rc != TIKU_DRV_OK) return rc;
    if (n < 7 || evt[6] != 0U) return TIKU_DRV_ERR_INVALID;
    if (opcode == HCI_OP_LE_SET_EXT_ADV_PARAMS && n >= 8 && p && p[0] == 0U) {
        bt_state.adv_tx_power = (int8_t)evt[7];
    }
    return TIKU_DRV_OK;
}

/** @brief Set the controller preference for subsequent connections. */
static int bt_ext_default_phy(uint8_t phy)
{
    uint8_t mask = (uint8_t)(1U << (phy - 1U));
    uint8_t p[3] = {0U, mask, mask};
    return bt_ext_command(HCI_OP_LE_SET_DEFAULT_PHY, p, sizeof p);
}

/** @brief Validate the advertising PHYs against local controller features. */
static int bt_ext_phys(uint8_t primary, uint8_t secondary)
{
    if (!bt_state.ready || !bt_state.ext_commands) {
        return TIKU_DRV_ERR_NOT_PRESENT;
    }
    if ((primary != 1U && primary != 3U) || secondary < 1U || secondary > 3U) {
        return TIKU_DRV_ERR_INVALID;
    }
    if (((primary == 3U || secondary == 3U)
         && !(bt_state.le_feat & LE_FEAT_CODED_PHY))
        || (secondary == 2U && !(bt_state.le_feat & LE_FEAT_2M_PHY))) {
        return TIKU_DRV_ERR_NOT_PRESENT;
    }
    return TIKU_DRV_OK;
}

/** @brief Load advertising or scan-response data in bounded HCI fragments. */
static int bt_ext_data(uint16_t opcode, uint8_t set, const uint8_t *data, uint8_t len)
{
    uint8_t p[252];
    uint16_t offset = 0U;
    do {
        uint8_t n = (uint8_t)(len - offset);
        int rc;
        if (n > 248U) n = 248U;
        p[0] = set;
        p[1] = len <= 248U ? 3U : (offset == 0U ? 1U : 2U);
        p[2] = 0U;
        p[3] = n;
        if (n != 0U) memcpy(&p[4], data + offset, n);
        rc = bt_ext_command(opcode, p, (uint8_t)(4U + n));
        if (rc != TIKU_DRV_OK) return rc;
        offset += n;
    } while (offset < len);
    return TIKU_DRV_OK;
}

/** @brief Set one controller advertising handle's enable state. */
static int bt_extra_enable(uint8_t set, uint8_t on)
{
    uint8_t p[6] = {on, 1U, set, 0U, 0U, 0U};
    int rc = bt_ext_command(HCI_OP_LE_SET_EXT_ADV_ENABLE, p, sizeof p);
    if (rc == TIKU_DRV_OK) {
        if (on) bt_state.extra_advertising |= (uint8_t)(1U << set);
        else bt_state.extra_advertising &= (uint8_t)~(1U << set);
    }
    return rc;
}

/** @brief Assign an independent random address while this set is disabled. */
static int bt_extra_address(uint8_t set)
{
    uint8_t p[7] = {set};
    uint8_t private = 0U;
    int rc;
#if (TIKU_BT_PRIVACY + 0)
    if (bt_local.privacy) {
        uint8_t prand[3], hash[3];
        if (bt_local.magic != BT_LOCAL_MAGIC || bt_rand_bytes(prand, 3U) != 0)
            return TIKU_DRV_ERR_NOT_PRESENT;
        prand[0] = (uint8_t)((prand[0] & 0x3FU) | 0x40U);
        if ((prand[0] == 0x40U && !prand[1] && !prand[2]) ||
            (prand[0] == 0x7FU && prand[1] == 0xFFU && prand[2] == 0xFFU)) prand[2] ^= 1U;
        rc = bt_rpa_hash(bt_local.irk, prand, hash);
        if (rc != TIKU_DRV_OK) return rc;
        p[1] = hash[2]; p[2] = hash[1]; p[3] = hash[0];
        p[4] = prand[2]; p[5] = prand[1]; p[6] = prand[0];
        private = 1U;
    } else
#endif
    {
        uint8_t i;
        for (i = 0U; i < 6U; ++i) p[1U + i] = bt_state.bd_addr[5U - i];
        p[1] ^= set;
        p[6] |= 0xC0U;
        if (!(p[6] & 0x3FU) && !p[5] && !p[4] && !p[3] && !p[2] && !p[1]) p[2] = 1U;
        if (p[6] == 0xFFU && p[5] == 0xFFU && p[4] == 0xFFU && p[3] == 0xFFU &&
            p[2] == 0xFFU && p[1] == 0xFFU) p[2] ^= 1U;
    }
    rc = bt_ext_command(HCI_OP_LE_SET_ADV_SET_ADDR, p, sizeof p);
    if (rc == TIKU_DRV_OK) {
        bt_state.extra_address_at[set] = (uint32_t)tiku_clock_seconds();
        if (private) bt_state.extra_private |= (uint8_t)(1U << set);
        else bt_state.extra_private &= (uint8_t)~(1U << set);
    }
    return rc;
}

#if (TIKU_BT_PRIVACY + 0)
/** @brief Rotate active sets independently; a failed address change leaves its set off. */
static void bt_extra_refresh(uint8_t force)
{
    uint8_t set;
    if (bt_waiting || bt_rx_depth) return;
    for (set = 1U; set < TIKU_BT_ADV_SET_MAX; ++set) {
        uint8_t bit = (uint8_t)(1U << set);
        if (!(bt_state.extra_advertising & bit)) continue;
        if (!force && !!(bt_state.extra_private & bit) == !!bt_local.privacy &&
            (!bt_local.privacy || (uint32_t)(tiku_clock_seconds() - bt_state.extra_address_at[set]) < bt_local.rpa_s)) continue;
        if (bt_extra_enable(set, 0U) != TIKU_DRV_OK) continue;
        if (bt_extra_address(set) == TIKU_DRV_OK) (void)bt_extra_enable(set, 1U);
    }
}
#endif

int tiku_bt_advertising_sets(void)
{
    uint8_t evt[16];
    int n, rc;
    if (!bt_state.ready || !bt_state.ext_commands) return TIKU_DRV_ERR_NOT_PRESENT;
    rc = bt_hci_cmd_response(HCI_OP_LE_READ_ADV_SETS, NULL, 0U, evt, sizeof evt, &n);
    if (rc != TIKU_DRV_OK) return rc;
    if (n < 8 || evt[6] || !evt[7]) return TIKU_DRV_ERR_INVALID;
    return evt[7] < TIKU_BT_ADV_SET_MAX ? evt[7] : TIKU_BT_ADV_SET_MAX;
}

int tiku_bt_advertise_set_active(uint8_t set)
{
    if (!set) return !!bt_state.advertising;
    return set < TIKU_BT_ADV_SET_MAX && !!(bt_state.extra_advertising & (1U << set));
}

/** @brief Switch off the periodic train of a set that has one enabled. */
static int bt_periodic_off(uint8_t set)
{
#if (TIKU_BT_PERIODIC + 0)
    uint8_t p[2] = {0U, set};
    if (bt_state.periodic_sets & (1U << set)) {
        int rc = bt_ext_command(HCI_OP_LE_SET_PER_ADV_ENABLE, p, 2U);
        if (rc != TIKU_DRV_OK) return rc;
        bt_state.periodic_sets &= (uint8_t)~(1U << set);
    }
#else
    (void)set;
#endif
    return TIKU_DRV_OK;
}

int tiku_bt_advertise_set_stop(uint8_t set)
{
    int rc;
    if (!set) return tiku_bt_advertise_stop();
    if (set >= TIKU_BT_ADV_SET_MAX) return TIKU_DRV_ERR_INVALID;
    if (!bt_state.ready || !bt_state.ext_commands) return TIKU_DRV_ERR_NOT_PRESENT;
    /* A controller keeps a train going with its set off: both stop here. */
    rc = bt_periodic_off(set);
    if (rc != TIKU_DRV_OK) return rc;
    if (!tiku_bt_advertise_set_active(set)) return TIKU_DRV_OK;
    return bt_extra_enable(set, 0U);
}

/** @brief Set up set 1..N-1 and, unless @p hold, start it: its data as AdvData, or as the scan response of a scannable set. */
static int bt_extra_set(uint8_t set, uint8_t scannable, uint8_t hold, uint8_t primary, uint8_t secondary,
    uint16_t interval_ms, const uint8_t *ad, uint8_t ad_len)
{
    uint8_t p[25] = {0};
    uint16_t iv = bt_ms_to_chip_units(interval_ms);
    int rc = bt_ext_phys(primary, secondary);
    if (rc != TIKU_DRV_OK) return rc;
    if (!set || set >= TIKU_BT_ADV_SET_MAX || ad_len > TIKU_BT_EXT_ADV_MAX || (!ad && ad_len))
        return TIKU_DRV_ERR_INVALID;
    rc = tiku_bt_advertising_sets();
    if (rc < 0) return rc;
    if (set >= (unsigned)rc) return TIKU_DRV_ERR_NOT_PRESENT;
    rc = tiku_bt_advertise_set_stop(set);
    if (rc != TIKU_DRV_OK) return rc;
    if (iv < 0x20U) iv = 0x20U;
    p[0] = set;
    p[1] = scannable ? 2U : 0U;
    p[3] = (uint8_t)iv; p[4] = (uint8_t)(iv >> 8);
    p[6] = p[3]; p[7] = p[4];
    p[9] = 7U; p[10] = 1U; p[19] = 0x7FU;
    p[20] = primary; p[22] = secondary; p[23] = set;
    rc = bt_ext_command(HCI_OP_LE_SET_EXT_ADV_PARAMS, p, sizeof p);
    if (rc == TIKU_DRV_OK) rc = bt_extra_address(set);
    /* A scannable set carries no AD data: what an earlier use left is discarded. */
    if (rc == TIKU_DRV_OK && scannable) rc = bt_ext_data(HCI_OP_LE_SET_EXT_ADV_DATA, set, ad, 0U);
    if (rc == TIKU_DRV_OK) rc = bt_ext_data(scannable ? HCI_OP_LE_SET_EXT_SCAN_RSP
                                                      : HCI_OP_LE_SET_EXT_ADV_DATA, set, ad, ad_len);
    if (rc == TIKU_DRV_OK && !hold) rc = bt_extra_enable(set, 1U);
    if (rc == TIKU_DRV_OK) bt_wake_runner();
    return rc;
}

int tiku_bt_advertise_set(uint8_t set, uint8_t primary, uint8_t secondary,
    uint16_t interval_ms, const uint8_t *ad, uint8_t ad_len)
{
    return bt_extra_set(set, 0U, 0U, primary, secondary, interval_ms, ad, ad_len);
}

int tiku_bt_advertise_set_scannable(uint8_t set, uint8_t primary, uint8_t secondary,
    uint16_t interval_ms, const uint8_t *rsp, uint8_t rsp_len)
{
    if (rsp_len == 0U) return TIKU_DRV_ERR_INVALID;
    return bt_extra_set(set, 1U, 0U, primary, secondary, interval_ms, rsp, rsp_len);
}

#if (TIKU_BT_PERIODIC + 0)
/** @brief Give set @p set's periodic train its data, whole or as a first fragment of 248 bytes and the last. */
static int bt_periodic_load(uint8_t set, const uint8_t *data, uint8_t len)
{
    uint8_t p[3U + 248U];
    uint8_t off = 0U;
    int rc;
    p[0] = set;
    do {
        uint8_t n = (uint8_t)(len - off);
        if (n > 248U) n = 248U;
        p[1] = len <= 248U ? 3U : (off == 0U ? 1U : 2U);
        p[2] = n;
        if (n != 0U) memcpy(&p[3], data + off, n);
        rc = bt_ext_command(HCI_OP_LE_SET_PER_ADV_DATA, p, (uint8_t)(3U + n));
        if (rc != TIKU_DRV_OK) return rc;
        off = (uint8_t)(off + n);
    } while (off < len);
    return TIKU_DRV_OK;
}

int tiku_bt_periodic_data(uint8_t set, const uint8_t *data, uint8_t len)
{
    if (!set || set >= TIKU_BT_ADV_SET_MAX || (!data && len)) return TIKU_DRV_ERR_INVALID;
    if (!bt_state.ready || !bt_state.ext_commands) return TIKU_DRV_ERR_NOT_PRESENT;
    /* A running train takes its data whole, in one command. */
    if (len > 248U || !(bt_state.periodic_sets & (1U << set))) return TIKU_DRV_ERR_INVALID;
    return bt_periodic_load(set, data, len);
}

int tiku_bt_periodic_advertise(uint8_t set, uint8_t primary, uint8_t secondary,
    uint16_t interval_ms, const uint8_t *ad, uint8_t ad_len,
    const uint8_t *data, uint8_t len)
{
    uint8_t p[7];
    uint32_t iv = ((uint32_t)interval_ms * 4UL) / 5UL;
    int rc;
    if (len > TIKU_BT_EXT_ADV_MAX || (!data && len)) return TIKU_DRV_ERR_INVALID;
    /* The set's own advertising, which leads scanners to the train, then the
     * train: its interval in 1.25 ms units, its data, and both switched on. */
    rc = bt_extra_set(set, 0U, 1U, primary, secondary, 100U, ad, ad_len);
    if (rc != TIKU_DRV_OK) return rc;
    if (iv < 6UL) iv = 6UL;
    if (iv > 0xFFFFUL) iv = 0xFFFFUL;
    p[0] = set;
    p[1] = (uint8_t)iv; p[2] = (uint8_t)(iv >> 8);
    p[3] = p[1]; p[4] = p[2];
    p[5] = 0U; p[6] = 0U;
    rc = bt_ext_command(HCI_OP_LE_SET_PER_ADV_PARAMS, p, 7U);
    if (rc != TIKU_DRV_OK) return rc;
    rc = bt_periodic_load(set, data, len);
    if (rc != TIKU_DRV_OK) return rc;
    p[0] = 1U; p[1] = set;
    rc = bt_ext_command(HCI_OP_LE_SET_PER_ADV_ENABLE, p, 2U);
    if (rc == TIKU_DRV_OK) bt_state.periodic_sets |= (uint8_t)(1U << set);
    if (rc == TIKU_DRV_OK) rc = bt_extra_enable(set, 1U);
    if (rc == TIKU_DRV_OK) bt_wake_runner();
    return rc;
}

int tiku_bt_periodic_stop(uint8_t set)
{
    if (!set || set >= TIKU_BT_ADV_SET_MAX) return TIKU_DRV_ERR_INVALID;
    return tiku_bt_advertise_set_stop(set);
}

int tiku_bt_periodic_sync(uint8_t addr_type, const uint8_t addr[6], uint8_t sid,
    uint16_t timeout_ms)
{
    uint8_t p[14] = {0};
    uint16_t to = (uint16_t)(timeout_ms / 10U);
    uint8_t status = 0U;
    uint8_t i;
    int rc;
    if (!bt_state.ready || !bt_state.ext_commands) return TIKU_DRV_ERR_NOT_PRESENT;
    if (addr == (const uint8_t *)0 || sid > 15U) return TIKU_DRV_ERR_INVALID;
    if (bt_state.psync.state != 0U) return TIKU_BT_ERR_BUSY;
    if (to < 10U) to = 10U;
    if (to > 0x4000U) to = 0x4000U;
    p[1] = sid;
    p[2] = addr_type;
    for (i = 0U; i < 6U; ++i) p[3U + i] = addr[5U - i];
    p[11] = (uint8_t)to; p[12] = (uint8_t)(to >> 8);
    rc = bt_hci_cmd_status(HCI_OP_LE_PER_CREATE_SYNC, p, sizeof p, &status);
    if (rc != TIKU_DRV_OK) return rc;
    if (status != 0U) return TIKU_DRV_ERR_INVALID;
    memset(&bt_state.psync, 0, sizeof bt_state.psync);
    bt_state.psync.state = 1U;
    bt_state.psync.sid = sid;
    bt_state.psync_len = 0U;
    bt_wake_runner();
    return TIKU_DRV_OK;
}

int tiku_bt_periodic_sync_stop(void)
{
    uint8_t p[2];
    int rc = TIKU_DRV_OK;
    if (!bt_state.ready || !bt_state.ext_commands) return TIKU_DRV_ERR_NOT_PRESENT;
    if (bt_state.psync.state == 1U) {
        rc = bt_ext_command(HCI_OP_LE_PER_CREATE_SYNC_CANCEL, (const uint8_t *)0, 0U);
    } else if (bt_state.psync.state == 2U) {
        p[0] = (uint8_t)bt_state.psync_handle;
        p[1] = (uint8_t)(bt_state.psync_handle >> 8);
        rc = bt_ext_command(HCI_OP_LE_PER_TERMINATE_SYNC, p, 2U);
    }
    if (rc == TIKU_DRV_OK) bt_state.psync.state = 0U;
    return rc;
}

void tiku_bt_periodic_sync_info(tiku_bt_periodic_sync_t *out)
{
    if (out != (tiku_bt_periodic_sync_t *)0) *out = bt_state.psync;
}

/** @brief Follow the sync: established or not, a report's fragment, or lost. */
static void bt_periodic_event(const uint8_t *pkt, int len)
{
    if (pkt[3] == 0x0EU && len >= 19) {
        if (bt_state.psync.state != 1U) return;
        if (pkt[4] != 0U) {
            bt_state.psync.state = 0U;
            return;
        }
        bt_state.psync_handle = (uint16_t)(pkt[5] | ((uint16_t)pkt[6] << 8));
        bt_state.psync.state = 2U;
        bt_state.psync.phy = pkt[15];
        bt_state.psync.interval = (uint16_t)(pkt[16] | ((uint16_t)pkt[17] << 8));
        bt_state.psync_len = 0U;
    } else if (pkt[3] == 0x0FU && len >= 11 && len >= 11 + pkt[10]) {
        uint8_t n = pkt[10];
        uint8_t i;
        if (bt_state.psync.state != 2U ||
            (uint16_t)(pkt[4] | ((uint16_t)pkt[5] << 8)) != bt_state.psync_handle) return;
        /* The first bytes of the report are kept, and its whole length counted. */
        for (i = 0U; i < n && bt_state.psync_len + i < TIKU_BT_PERIODIC_KEEP; ++i) {
            bt_state.psync_data[bt_state.psync_len + i] = pkt[11U + i];
        }
        bt_state.psync_len = (uint16_t)(bt_state.psync_len + n);
        if (pkt[9] == 1U) return;
        if (pkt[9] == 0U) {
            bt_state.psync.len = bt_state.psync_len;
            memcpy(bt_state.psync.data, bt_state.psync_data, TIKU_BT_PERIODIC_KEEP);
            bt_state.psync.rssi_dbm = (int8_t)pkt[7];
            bt_state.psync.reports++;
        }
        bt_state.psync_len = 0U;
    } else if (pkt[3] == 0x10U && len >= 6) {
        if (bt_state.psync.state == 2U) bt_state.psync.state = 0U;
    }
}
#endif

/** @brief Configure and enable advertising set zero; failures leave it off. */
static int bt_ext_advertise_setup(uint8_t properties, uint8_t primary,
                                   uint8_t secondary, uint16_t interval,
                                   const uint8_t *ad, uint8_t ad_len,
                                   const uint8_t *rsp, uint8_t rsp_len)
{
    uint8_t p[25] = {0};
    const uint8_t enable[6] = {1U, 1U, 0U, 0U, 0U, 0U};
    uint16_t iv = bt_ms_to_chip_units(interval);
    int rc;

    if ((properties & 1U) && tiku_bt_connection_count() >= TIKU_BT_CONN_MAX) return TIKU_BT_ERR_BUSY;
    rc = tiku_bt_advertise_stop();
    if (rc != TIKU_DRV_OK) return rc;
    bt_rpa_refresh(0U);
    if (iv < 0x20U) iv = 0x20U;
    p[1] = properties;
    p[3] = (uint8_t)iv; p[4] = (uint8_t)(iv >> 8);
    p[6] = p[3]; p[7] = p[4];
    p[9] = 7U;
    p[10] = bt_own_type();
    p[19] = 0x7FU;
    p[20] = primary;
    p[22] = secondary;
    rc = bt_ext_command(HCI_OP_LE_SET_EXT_ADV_PARAMS, p, sizeof p);
    if (rc != TIKU_DRV_OK) return rc;
    if (p[10] == 1U) {
        uint8_t address[7] = {0};
        const uint8_t *own = bt_state.bd_addr;
        uint8_t i;
#if (TIKU_BT_PRIVACY + 0)
        if (bt_local.privacy && bt_state.rpa_live) own = bt_state.rpa;
#endif
        for (i = 0U; i < 6U; ++i) address[1U + i] = own[5U - i];
        rc = bt_ext_command(HCI_OP_LE_SET_ADV_SET_ADDR, address, 7U);
        if (rc != TIKU_DRV_OK) return rc;
    }
    rc = bt_ext_data(HCI_OP_LE_SET_EXT_ADV_DATA, 0U, ad, ad_len);
    if (rc != TIKU_DRV_OK) return rc;
    if (properties & 2U) {
        rc = bt_ext_data(HCI_OP_LE_SET_EXT_SCAN_RSP, 0U, rsp, rsp_len);
        if (rc != TIKU_DRV_OK) return rc;
    }
    if (properties & 1U) {
        rc = bt_ext_default_phy(secondary);
        if (rc != TIKU_DRV_OK) return rc;
    }
    rc = bt_ext_command(HCI_OP_LE_SET_EXT_ADV_ENABLE, enable, sizeof enable);
    if (rc == TIKU_DRV_OK) {
        bt_state.advertising = 1U;
        bt_wake_runner();
    }
    return rc;
}

/** @brief Encode the local name and optional service UUID for set zero. */
static int bt_ext_named(const char *name, uint8_t name_len,
                          uint8_t adv_type, const uint8_t *uuid128)
{
    uint8_t ad[49] = {2U, AD_TYPE_FLAGS, AD_FLAGS_LE_GENERAL_DISC};
    uint8_t rsp[18] = {17U, 7U};
    uint8_t len = (uint8_t)(5U + name_len);
    uint8_t rsp_len = 0U;
    uint8_t ext = bt_state.adv_primary != 0U;
    uint8_t properties = ext ? 1U : (adv_type == 0U ? 0x13U : 0x10U);
    int rc;
    ad[3] = (uint8_t)(name_len + 1U);
    ad[4] = AD_TYPE_COMPLETE_LOCAL_NAME;
    memcpy(&ad[5], name, name_len);
    if (uuid128 != (const uint8_t *)0) {
        memcpy(&rsp[2], uuid128, 16U);
        if (ext) {
            memcpy(&ad[len], rsp, sizeof rsp);
            len = (uint8_t)(len + sizeof rsp);
        } else if (adv_type == 0U) rsp_len = sizeof rsp;
    }
    rc = bt_ext_advertise_setup(properties,
                                ext ? bt_state.adv_primary : 1U,
                                ext ? bt_state.adv_secondary : 1U,
                                100U, ad, len, rsp, rsp_len);
    if (rc == TIKU_DRV_OK) {
        memcpy(bt_state.adv_name, name, name_len);
        bt_state.adv_name_len = name_len;
    }
    return rc;
}

/** @brief Select a named advertising format, retaining it after success. */
static int bt_advertise_select(const char *name, uint8_t type,
                                 const uint8_t *uuid, uint8_t primary,
                                 uint8_t secondary)
{
    uint8_t previous_primary = bt_state.adv_primary;
    uint8_t previous_secondary = bt_state.adv_secondary;
    int rc;
    bt_state.adv_primary = primary;
    bt_state.adv_secondary = secondary;
    rc = bt_advertise_begin(name, type, uuid);
    if (rc != TIKU_DRV_OK) {
        bt_state.adv_primary = previous_primary;
        bt_state.adv_secondary = previous_secondary;
    }
    return rc;
}

int tiku_bt_advertise_extended(const char *name, const uint8_t *uuid128,
                                uint8_t primary, uint8_t secondary)
{
    int rc = bt_ext_phys(primary, secondary);
    if (rc != TIKU_DRV_OK) return rc;
    if (name == (const char *)0 || name[0] == '\0') return TIKU_DRV_ERR_INVALID;
    return bt_advertise_select(name, 0U, uuid128, primary, secondary);
}

int tiku_bt_advertise_extended_raw(uint8_t connectable, uint8_t primary,
                                    uint8_t secondary, uint16_t interval_ms,
                                    const uint8_t *ad, uint8_t ad_len)
{
    int rc = bt_ext_phys(primary, secondary);
    if (rc != TIKU_DRV_OK) return rc;
    if (connectable > 1U || ad_len > TIKU_BT_EXT_ADV_MAX
        || (ad == (const uint8_t *)0 && ad_len != 0U)) {
        return TIKU_DRV_ERR_INVALID;
    }
    rc = bt_ext_advertise_setup(connectable, primary, secondary, interval_ms,
                                ad, ad_len, (const uint8_t *)0, 0U);
    if (rc == TIKU_DRV_OK) {
        bt_state.adv_primary = primary;
        bt_state.adv_secondary = secondary;
    }
    return rc;
}

int tiku_bt_scan_extended(uint8_t phys, uint8_t active,
                           uint16_t interval_ms, uint16_t window_ms)
{
    uint8_t p[13] = {0};
    const uint8_t enable[6] = {1U, 1U, 0U, 0U, 0U, 0U};
    uint8_t len = 3U;
    uint8_t mask;
    uint16_t iv, wn;
    int rc;
    if (!bt_state.ready || !bt_state.ext_commands) return TIKU_DRV_ERR_NOT_PRESENT;
    if (phys == 0U || (phys & ~5U)) return TIKU_DRV_ERR_INVALID;
    if ((phys & 4U) && !(bt_state.le_feat & LE_FEAT_CODED_PHY)) {
        return TIKU_DRV_ERR_NOT_PRESENT;
    }
    if (bt_state.scanning) {
        rc = tiku_bt_scan_stop();
        if (rc != TIKU_DRV_OK) return rc;
    }
    bt_rpa_refresh(0U);
    iv = bt_ms_to_chip_units(interval_ms);
    wn = bt_ms_to_chip_units(window_ms);
    if (wn > iv) wn = iv;
    p[0] = bt_own_type();
    p[2] = phys;
    for (mask = 1U; mask <= 4U; mask <<= 2) {
        if (!(phys & mask)) continue;
        p[len++] = active ? 1U : 0U;
        p[len++] = (uint8_t)iv; p[len++] = (uint8_t)(iv >> 8);
        p[len++] = (uint8_t)wn; p[len++] = (uint8_t)(wn >> 8);
    }
    rc = bt_ext_command(HCI_OP_LE_SET_EXT_SCAN_PARAMS, p, len);
    if (rc != TIKU_DRV_OK) return rc;
    bt_state.scan_count = 0U;
    bt_state.scan_fault = 0U;
    memset(bt_state.fragments, 0, sizeof bt_state.fragments);
    rc = bt_ext_command(HCI_OP_LE_SET_EXT_SCAN_ENABLE, enable, sizeof enable);
    if (rc == TIKU_DRV_OK) {
        bt_state.scanning = 1U;
        bt_wake_runner();
    }
    return rc;
}

/** @brief Initiate on the selected primary PHY and await command acceptance. */
static int bt_ext_create_connection(void)
{
    uint8_t p[26] = {0};
    uint8_t status;
    uint8_t i;
    int rc;
    p[1] = bt_own_type();
    p[2] = bt_state.conn_peer_type;
    for (i = 0U; i < 6U; ++i) p[3U + i] = bt_state.conn_peer[5U - i];
    p[9] = bt_state.conn_phy == 3U ? 4U : 1U;
    p[10] = 0x60U;
    p[12] = 0x30U;
    p[14] = 0x18U;
    p[16] = 0x28U;
    p[20] = 0xF4U; p[21] = 1U;
    rc = bt_ext_default_phy(bt_state.conn_phy);
    if (rc != TIKU_DRV_OK) return rc;
    rc = bt_hci_cmd_status(HCI_OP_LE_EXT_CREATE_CONNECTION, p, sizeof p,
                            &status);
    if (rc != TIKU_DRV_OK) return rc;
    return status == 0U ? TIKU_DRV_OK : TIKU_DRV_ERR_INVALID;
}
#endif

/*
 * The AD payload uses the standard `[len][type][data]` records; the
 * scan walks them until it finds a Complete (0x09) or Shortened
 * (0x08) Local Name record. The output is NOT NUL-terminated --
 * caller uses the returned length.
 */

/**
 * @brief Extract the local name AD record (type 0x08 or 0x09) into out
 *
 * @param ad       Pointer to the AD payload bytes (post-header,
 * the record stream)
 * @param ad_len   Length of @p ad in bytes (0..31 for legacy adv)
 * @param out      Destination buffer for the extracted name
 * @param out_max  Capacity of @p out; the name is truncated to fit
 * @return Number of name bytes written (0 if no name AD record found)
 */
static uint8_t bt_extract_name(const uint8_t *ad, uint8_t ad_len,
                               char *out, uint8_t out_max)
{
    uint8_t i = 0U;
    while (i < ad_len) {
        uint8_t rec_len = ad[i];
        uint8_t type;
        if (rec_len == 0U) break;
        if (i + 1U + rec_len > ad_len) break;       /* truncated */
        type = ad[i + 1U];
        if (type == AD_TYPE_COMPLETE_LOCAL_NAME
            || type == AD_TYPE_INCOMPLETE_LOCAL_NAME) {
            uint8_t name_len = (uint8_t)(rec_len - 1U);
            uint8_t copy     = (name_len < out_max) ? name_len : out_max;
            uint8_t k;
            for (k = 0U; k < copy; ++k) out[k] = (char)ad[i + 2U + k];
            return copy;
        }
        i = (uint8_t)(i + 1U + rec_len);
    }
    return 0U;
}

/** @brief Find an advertiser by address and, on extended profiles, type/SID.
 *  @return Cache index, or -1 if absent. */
static int bt_scan_find(const uint8_t addr[6], uint8_t addr_type,
                         uint8_t sid)
{
    uint8_t i, k;
    for (i = 0U; i < bt_state.scan_count; ++i) {
        int eq = 1;
#if (TIKU_BT_EXTENDED + 0)
        if (bt_state.scan[i].addr_type != addr_type
            || bt_state.scan[i].sid != sid) continue;
#else
        (void)addr_type;
        (void)sid;
#endif
        for (k = 0U; k < 6U; ++k) {
            if (bt_state.scan[i].addr[k] != addr[k]) { eq = 0; break; }
        }
        if (eq) return (int)i;
    }
    return -1;
}

/**
 * @brief Insert or update an entry from an LE Advertising Report
 *
 * @p addr_le is six bytes in the on-wire little-endian order (LSB
 * first); they are reversed into MSB-first display order before
 * caching so callers (the `bt list` shell and tests) don't have to
 * re-reverse. RSSI / name are overwritten on every sighting -- later
 * beacons are more accurate than the first; SCAN_RSP usually carries
 * the long name where ADV_IND only had the short form. A full cache
 * takes a new device in place of its weakest entry, when it is heard
 * louder: in a busy room the list keeps the nearest devices. Under a
 * name filter (tiku_bt_scan_filter) a new device must carry the prefix.
 *
 * @param evt_type   HCI LE Advertising Report event_type
 *                   (0 ADV_IND ... 4 SCAN_RSP)
 * @param addr_type  0 = public, 1 = random
 * @param addr_le    BD_ADDR in wire order (LSB first)
 * @param ad         AD payload bytes from the report
 * @param ad_len     Length of @p ad in bytes
 * @param rssi       Received signal strength in dBm (signed)
 * @param primary    Primary advertising PHY
 * @param secondary  Secondary advertising PHY, or zero for legacy PDUs
 * @param sid        Advertising SID, or 255 when absent
 * @param ext        One for extended advertising PDUs
 */
static int bt_advertises_hid(const uint8_t *ad, unsigned len)
{
    for (unsigned at = 0; at < len;) {
        unsigned size = ad[at++];
        if (!size || size > len - at)
            break;
        unsigned type = ad[at];
        if (type == 0x19 && size == 3 && ((ad[at + 1] | (unsigned)ad[at + 2] << 8) >> 6) == 15)
            return 1;
        if (type == 2 || type == 3 || type == 0x16) {
            unsigned end = type == 0x16 && size >= 3 ? 3 : size;
            for (unsigned j = 1; j + 1 < end; j += 2)
                if (ad[at + j] == 0x12 && ad[at + j + 1] == 0x18)
                    return 1;
        }
        at += size;
    }
    return 0;
}

static void bt_scan_cache_add(uint8_t evt_type, uint8_t addr_type,
                              const uint8_t addr_le[6],
                              const uint8_t *ad, uint8_t ad_len,
                              int8_t rssi, uint8_t primary,
                              uint8_t secondary, uint8_t sid, uint8_t ext)
{
    uint8_t addr_msb[6];
    char    namebuf[TIKU_BT_SCAN_NAME_MAX];
    uint8_t n;
    int     idx;
    int     k;
    tiku_bt_scan_entry_t *e;

    for (k = 0; k < 6; ++k) addr_msb[k] = addr_le[5 - k];
    n = bt_extract_name(ad, ad_len, namebuf, sizeof namebuf);

    idx = bt_scan_find(addr_msb, addr_type, sid);
    if (idx < 0) {
        /* Under a name filter a device joins once a report names it. */
        if (bt_state.scan_prefix_len > n) return;
        for (k = 0; k < (int)bt_state.scan_prefix_len; ++k) {
            if (namebuf[k] != bt_state.scan_prefix[k]) return;
        }
        if (bt_state.scan_count < TIKU_BT_SCAN_MAX) {
            idx = (int)bt_state.scan_count;
            bt_state.scan_count = (uint8_t)(bt_state.scan_count + 1U);
        } else {
            uint8_t i;
            idx = 0;
            for (i = 1U; i < TIKU_BT_SCAN_MAX; ++i) {
                if (bt_state.scan[i].rssi_dbm < bt_state.scan[idx].rssi_dbm) {
                    idx = (int)i;
                }
            }
            if (rssi <= bt_state.scan[idx].rssi_dbm) return;
        }
        e = &bt_state.scan[idx];
        for (k = 0; k < 6; ++k) e->addr[k] = addr_msb[k];
        e->addr_type = addr_type;
        e->name_len  = 0U;
        e->hid = 0;
    } else {
        e = &bt_state.scan[idx];
    }

#if (TIKU_BT_EXTENDED + 0)
    e->primary_phy = primary;
    e->secondary_phy = secondary;
    e->sid = sid;
    e->extended = ext;
#else
    (void)primary;
    (void)secondary;
    (void)sid;
    (void)ext;
#endif
    e->hid |= bt_advertises_hid(ad, ad_len);
    e->evt_type = evt_type;
    e->rssi_dbm = rssi;
    if (n > 0U) {                              /* never erase a known name */
        e->name_len = n;
        for (k = 0; k < (int)n; ++k) e->name[k] = namebuf[k];
    }
}

void tiku_bt_scan_filter(const char *prefix)
{
    uint8_t n = 0U;
    if (prefix != (const char *)0) {
        while (prefix[n] != '\0' && n < TIKU_BT_SCAN_NAME_MAX) {
            bt_state.scan_prefix[n] = prefix[n];
            ++n;
        }
    }
    bt_state.scan_prefix_len = n;
}

#if (TIKU_BT_EXTENDED + 0)
/** @brief Translate extended properties to the legacy report-hook vocabulary. */
static uint8_t bt_ext_legacy_type(uint8_t properties)
{
    if (properties & 8U) return 4U;
    if (properties & 4U) return 1U;
    if (properties & 1U) return 0U;
    if (properties & 2U) return 2U;
    return 3U;
}

/** @brief Reassemble complete extended reports, keyed by advertiser and SID. */
static void bt_ext_reports(const uint8_t *pkt, int len)
{
    int off = 5;
    uint8_t r;
    if (len < 5 || pkt[2] + 3 != len || pkt[4] == 0U || pkt[4] > 10U) return;
    if (bt_state.scan_fault) return;
    /* Validate the full event before accepting any of its reports. */
    for (r = 0U; r < pkt[4]; ++r) {
        if (off + 24 > len || off + 24 + pkt[off + 23] > len) return;
        off += 24 + pkt[off + 23];
    }
    if (off != len) return;
    off = 5;
    for (r = 0U; r < pkt[4]; ++r) {
        const uint8_t *p = &pkt[off];
        const uint8_t *data = &p[24];
        uint8_t n = p[23];
        uint8_t key[11];
        uint8_t status = (uint8_t)((p[0] >> 5) & 3U);
        uint8_t type = bt_ext_legacy_type(p[0]);
        int slot = -1;
        int free_slot = -1;
        int i;
        off += 24 + n;
        /* Anonymous adverts cannot identify a connection target or a chain. */
        if (p[1] != 0U || p[2] > 3U || (p[0] & 0x80U)
            || (p[9] != 1U && p[9] != 3U) || p[10] > 3U
            || (p[11] > 15U && p[11] != 0xFFU)) continue;
        key[0] = (uint8_t)(p[0] & 0x1FU);
        memcpy(&key[1], &p[2], 10U);
        for (i = 0; i < 2; ++i) {
            if (!bt_state.fragments[i].active) free_slot = i;
            else if (memcmp(key, bt_state.fragments[i].key, sizeof key) == 0) {
                slot = i;
                break;
            }
        }
        if (status >= 2U) {
            if (slot >= 0) bt_state.fragments[slot].active = 0U;
            continue;
        }
        if (status == 1U && slot < 0) {
            if (free_slot < 0) {
                bt_state.scan_fault = 1U;
                return;
            }
            slot = free_slot;
            bt_state.fragments[slot].active = 1U;
            bt_state.fragments[slot].discard = 0U;
            bt_state.fragments[slot].len = 0U;
            memcpy(bt_state.fragments[slot].key, key, sizeof key);
        }
        if (slot >= 0) {
            if ((unsigned)bt_state.fragments[slot].len + n > TIKU_BT_EXT_ADV_MAX) {
                bt_state.fragments[slot].discard = 1U;
            }
            if (!bt_state.fragments[slot].discard) {
                memcpy(&bt_state.fragments[slot].data[bt_state.fragments[slot].len],
                       data, n);
                bt_state.fragments[slot].len =
                    (uint8_t)(bt_state.fragments[slot].len + n);
            }
            if (status == 1U) continue;
            bt_state.fragments[slot].active = 0U;
            if (bt_state.fragments[slot].discard) continue;
            data = bt_state.fragments[slot].data;
            n = bt_state.fragments[slot].len;
        }
        bt_scan_cache_add(type, p[2], &p[3], data, n, (int8_t)p[13],
                          p[9], p[10], p[11], (p[0] & 16U) == 0U);
        /* The legacy hook receives legacy PDUs even during an extended scan. */
        if ((p[0] & 16U) && bt_state.adv_hook != (tiku_bt_adv_hook_t)0) {
            bt_state.adv_hook(type, p[2], &p[3], data, n, (int8_t)p[13]);
        }
    }
}
#endif

/*
 * Layout starting at the type byte returned by tiku_bt_recv:
 * [0]    0x04        HCI event packet type
 * [1]    0x3E        Event code (LE_Meta_Event)
 * [2]    plen        bytes remaining after this byte
 * [3]    subevent    e.g. 0x02 = LE_Advertising_Report
 * [4..]  subevent-specific data
 * For LE_Advertising_Report (Core Spec Vol 4 Part E 7.7.65.2):
 * [4]    num_reports
 * per report:
 * [.]  event_type (1)
 * [.]  addr_type  (1)
 * [.]  addr       (6, LSB first on the wire)
 * [.]  data_len   (1)
 * [.]  data       (data_len)
 * [.]  rssi       (1, signed)
 * num_reports is almost always 1 on the CYW43439 (the chip rarely
 * bundles in legacy 1M-PHY mode), but the spec allows >1 so this loops.
 */

/**
 * @brief Decode one HCI_LE_Meta_Event packet
 *
 * @param pkt  Event packet bytes including the type byte (offset 0)
 * @param len  Length of @p pkt in bytes
 */
static void bt_handle_le_meta(const uint8_t *pkt, int len)
{
#if (TIKU_BT_EXTENDED + 0)
    if (len < 4 || pkt[1] != HCI_EVT_LE_META) return;
    if (pkt[3] == 0x11U) {
        bt_state.scanning = 0U;
        memset(bt_state.fragments, 0, sizeof bt_state.fragments);
        return;
    }
    if (pkt[3] == 0x12U && len >= 9) {
        if (pkt[5] == 0U) bt_state.advertising = 0U;
        else if (pkt[5] < TIKU_BT_ADV_SET_MAX)
            bt_state.extra_advertising &= (uint8_t)~(1U << pkt[5]);
        return;
    }
    if (pkt[3] == 0x0DU) {
        bt_ext_reports(pkt, len);
        return;
    }
#if (TIKU_BT_PERIODIC + 0)
    if (pkt[3] >= 0x0EU && pkt[3] <= 0x10U) {
        bt_periodic_event(pkt, len);
        return;
    }
#endif
#endif
    if (len < 5) return;
    if (pkt[1] != HCI_EVT_LE_META) return;

    /* LE Connection Complete (Core Spec Vol 4 Part E 7.7.65.1).
     * Payload layout (after pkt[3] subevent byte):
     *   [4]    status                (1)
     *   [5..6] handle                (2 LE)
     *   [7]    role                  (1)
     *   [8]    peer_addr_type        (1)
     *   [9..14] peer_addr            (6 LSB-first)
     *   [15..16] conn_interval       (2 LE, 1.25 ms units)
     *   [17..18] conn_latency        (2 LE)
     *   [19..20] supervision_timeout (2 LE, 10 ms units)
     *   [21]   master_clock_accuracy (1) -- unused here
     * The Enhanced Connection Complete (0x0A), which a controller may
     * send instead, puts the local and peer resolvable private
     * addresses (6 + 6) before the interval.
     */
    if ((pkt[3] == LE_SUBEVT_CONNECTION_COMPLETE && len >= 22)
        || (pkt[3] == LE_SUBEVT_ENH_CONNECTION_COMPLETE && len >= 34)) {
        uint8_t  status = pkt[4];
        uint16_t handle = (uint16_t)(pkt[5] | ((uint16_t)pkt[6] << 8));
        int      at     = (pkt[3] == LE_SUBEVT_CONNECTION_COMPLETE) ? 15
                                                                    : 27;
        int      idx;

        uint8_t  was_connecting = bt_state.connecting;

        if (status || pkt[7] == 0U) bt_state.connecting = 0U;
        if (status != 0x00U) {
            TIKU_BT_PRINTF("p9: LE Connection Complete FAIL "
                            "status=0x%02x handle=0x%04x\n", status, handle);
#if (TIKU_BT_CONNECT_RETRY + 0)
            if (status == HCI_STATUS_CONN_NOT_ESTABLISHED && was_connecting) {
                bt_connect_again();
            }
#else
            (void)was_connecting;
#endif
            return;
        }
        if (bt_conn_find(handle) >= 0) return;
        idx = bt_conn_alloc();
        if (idx < 0) {
            TIKU_BT_PRINTF("p9: LE Connection Complete -- no free "
                            "slot, dropping (handle=0x%04x)\n", handle);
            return;
        }
        {
            tiku_bt_connection_t *c = &bt_state.conns[idx].info;
            int k;
            c->handle              = handle;
            c->role                = pkt[7];
            c->peer_addr_type      = pkt[8];
            for (k = 0; k < 6; ++k) c->peer_addr[k] = pkt[14 - k];
            c->conn_interval_units =
                (uint16_t)(pkt[at] | ((uint16_t)pkt[at + 1] << 8));
            c->conn_latency        =
                (uint16_t)(pkt[at + 2] | ((uint16_t)pkt[at + 3] << 8));
            c->supv_timeout_units  =
                (uint16_t)(pkt[at + 4] | ((uint16_t)pkt[at + 5] << 8));
        }
        bt_state.conns[idx].in_use    = 1U;
        bt_state.conns[idx].acl_inflight = 0U;
        memset(bt_state.cccd_value[idx], 0, sizeof bt_state.cccd_value[idx]);
        bt_state.conns[idx].info.att_mtu   = ATT_MTU_DEFAULT;
        bt_state.conns[idx].info.tx_octets = BT_LL_OCTETS_MIN;
        bt_state.conns[idx].rx_need   = 0U;
#if (TIKU_BT_LINK_UPDATE + 0)
        /* The runner reads the initial PHY on extended-capable profiles. */
        bt_state.conns[idx].info.rx_octets = BT_LL_OCTETS_MIN;
        bt_state.conns[idx].info.tx_phy    = TIKU_BT_PHY_1M;
        bt_state.conns[idx].info.rx_phy    = TIKU_BT_PHY_1M;
#if (TIKU_BT_EXTENDED + 0)
        if (bt_state.ext_commands) {
            bt_state.conns[idx].info.tx_phy = 0U;
            bt_state.conns[idx].info.rx_phy = 0U;
        }
#endif
        bt_state.conns[idx].upd_due        = 1U;
#endif
#if (TIKU_BT_PRIVACY + 0)
        /* The address this end connected from: a private one in the
         * controller then, else its identity. */
        bt_state.conns[idx].own_type = bt_own_type();
        {
            const uint8_t *own = bt_state.conns[idx].own_type == 1U
                                         && bt_local.privacy
                                         && bt_state.rpa_live
                                     ? bt_state.rpa : bt_state.bd_addr;
            int k;
            for (k = 0; k < 6; ++k) bt_state.conns[idx].own_addr[k] = own[k];
        }
#endif
#if (TIKU_BT_SERVICE_CHANGED + 0)
        bt_state.conns[idx].sc_cccd    = 0U;
        bt_state.conns[idx].sc_waiting = 0U;
#endif
        bt_smp_session_reset((uint8_t)idx);
        /* When advertising as ADV_IND, the chip auto-stops on
         * connection (per Core Spec). Reflect that in the local state. */
        if (pkt[7] == 1U) bt_state.advertising = 0U;
        {
            const tiku_bt_connection_t *c = &bt_state.conns[idx].info;
            TIKU_BT_PRINTF("p9: *** connected to "
                            "%02x:%02x:%02x:%02x:%02x:%02x role=%s "
                            "handle=0x%04x ***\n",
                            c->peer_addr[0], c->peer_addr[1],
                            c->peer_addr[2], c->peer_addr[3],
                            c->peer_addr[4], c->peer_addr[5],
                            c->role == 1 ? "peripheral" : "central",
                            c->handle);
        }
        /* Phase 14: as the peripheral, kick the central into starting
         * pairing/encryption by sending an SMP Security Request. iOS
         * never auto-pairs without this; without a Pairing Request
         * the LE-SC machinery is never exercised. AuthReq = SC
         * + Bonding (+ MITM with an IO capability) to match what the
         * Pairing Response will offer. */
        if (bt_state.conns[idx].info.role == 1U /* peripheral */) {
            uint8_t sec_req[2];
            sec_req[0] = SMP_OP_SECURITY_REQUEST;
            sec_req[1] = BT_SMP_AUTHREQ;
            (void)bt_send_acl(bt_state.conns[idx].info.handle,
                              L2CAP_CID_SMP, sec_req, sizeof sec_req);
            TIKU_BT_PRINTF("p14.smp: Security Request sent "
                           "(SC+Bonding) — awaiting Pairing Request\n");
        }
        return;
    }

    /* LE Data Length Change: handle(2), then the payload the link
     * layer now sends per PDU (2) and its airtime, and the same two for
     * receiving.  Outgoing ACL fragments are cut to the TX payload. */
    if (pkt[3] == LE_SUBEVT_DATA_LENGTH_CHANGE && len >= 14) {
        uint16_t handle = (uint16_t)((pkt[4] | ((uint16_t)pkt[5] << 8))
                                     & 0x0FFFU);
        uint16_t tx     = (uint16_t)(pkt[6] | ((uint16_t)pkt[7] << 8));
        int      idx    = bt_conn_find(handle);

        if (idx >= 0 && tx >= BT_LL_OCTETS_MIN && tx <= 251U) {
            bt_state.conns[idx].info.tx_octets = tx;
        }
#if (TIKU_BT_LINK_UPDATE + 0)
        if (idx >= 0) {
            bt_state.conns[idx].info.rx_octets =
                (uint16_t)(pkt[10] | ((uint16_t)pkt[11] << 8));
        }
#endif
        TIKU_BT_PRINTF("p9: data length handle=0x%04x tx=%u B\n",
                        handle, tx);
        return;
    }

#if (TIKU_BT_LINK_UPDATE + 0)
    /* LE PHY Update Complete: status, handle(2), TX PHY, RX PHY. */
    if (pkt[3] == LE_SUBEVT_PHY_UPDATE_COMPLETE && len >= 9) {
        uint16_t handle = (uint16_t)((pkt[5] | ((uint16_t)pkt[6] << 8))
                                     & 0x0FFFU);
        int      idx    = bt_conn_find(handle);

        if (idx >= 0 && pkt[4] == 0x00U) {
            bt_state.conns[idx].info.tx_phy = pkt[7];
            bt_state.conns[idx].info.rx_phy = pkt[8];
        }
        TIKU_BT_PRINTF("p9: PHY handle=0x%04x status=0x%02x tx=%u rx=%u\n",
                        handle, pkt[4], pkt[7], pkt[8]);
        return;
    }
#endif

    /* Phase 14: chip-side P-256 pubkey readback complete. Payload:
     *   [4]    status
     *   [5..68] 64-byte public key (LE byte order, X || Y) */
    if (pkt[3] == LE_SUBEVT_READ_LOCAL_P256_PUBKEY_CPL && len >= 69) {
#if TIKU_BT_CONN_MAX > 1
        uint8_t owner = bt_state.pubkey_owner;
        bt_state.pubkey_owner = 0U;
        if (!owner || owner > TIKU_BT_CONN_MAX) return;
#endif
        if (pkt[4] != 0x00U) {
            TIKU_BT_PRINTF("p14.smp: P256_PubKey_Complete status=0x%02x\n",
                            pkt[4]);
            return;
        }
        /* Deliver the completion to its pairing session. */
        {
            uint8_t i;
            for (i = 0U; i < TIKU_BT_CONN_MAX; ++i) {
#if TIKU_BT_CONN_MAX > 1
                if (i + 1U != owner) continue;
#endif
                if (!bt_state.conns[i].in_use)             continue;
                if (bt_state.smp[i].have_pubkey)           continue;
                if (bt_state.smp[i].state == SMP_IDLE ||
                    bt_state.smp[i].state == SMP_ENCRYPTED) continue;
                {
                    uint8_t k;
                    for (k = 0U; k < 64U; ++k) {
                        bt_state.smp[i].local_pubkey[k] = pkt[5U + k];
                    }
                }
                bt_state.smp[i].have_pubkey = 1U;
                if (bt_smp_try_request_dhkey((uint8_t)i) != TIKU_DRV_OK) {
                    bt_smp_send_failed((uint8_t)i,
                                       SMP_ERR_UNSPECIFIED_REASON);
                    break;
                }
                /* The initiator sends its key once the Pairing Response
                 * is in; the responder its key + Pairing Confirm once
                 * the peer's key is. */
                if (bt_state.smp[i].initiator) {
                    bt_smp_init_try_send_pka((uint8_t)i);
                } else {
                    bt_smp_try_send_pubkey_confirm((uint8_t)i);
                }
                break;
            }
        }
        return;
    }

    /* Phase 14: chip-side DHKey computation complete. Payload:
     *   [4]    status
     *   [5..36] 32-byte DHKey */
    if (pkt[3] == LE_SUBEVT_GENERATE_DHKEY_COMPLETE && len >= 37) {
#if TIKU_BT_CONN_MAX > 1
        uint8_t owner = bt_state.dhkey_owner;
        bt_state.dhkey_owner = 0U;
        if (!owner || owner > TIKU_BT_CONN_MAX) return;
#endif
        if (pkt[4] != 0x00U) {
            TIKU_BT_PRINTF("p14.smp: DHKey_Complete status=0x%02x\n",
                            pkt[4]);
            return;
        }
        {
            uint8_t i;
            for (i = 0U; i < TIKU_BT_CONN_MAX; ++i) {
#if TIKU_BT_CONN_MAX > 1
                if (i + 1U != owner) continue;
#endif
                if (!bt_state.conns[i].in_use)         continue;
                if (bt_state.smp[i].have_dhkey)        continue;
                if (bt_state.smp[i].state == SMP_IDLE ||
                    bt_state.smp[i].state == SMP_ENCRYPTED) continue;
                {
                    uint8_t k;
                    for (k = 0U; k < 32U; ++k) {
                        bt_state.smp[i].dhkey[k] = pkt[5U + k];
                    }
                }
                bt_state.smp[i].have_dhkey = 1U;
                /* Derivation is only valid once the local nonce and
                 * the peer's are both set, which is the
                 * SMP_WAITING_DHCHECK state. Otherwise just cache. */
                (void)bt_smp_try_derive_keys((uint8_t)i);
                break;
            }
        }
        return;
    }

    /* Phase 14: encryption-restart trigger -- the chip asks for
     * the LTK for an active link. */
    if (pkt[3] == LE_SUBEVT_LONG_TERM_KEY_REQUEST) {
        bt_handle_le_ltk_request(pkt, len);
        return;
    }

#if (TIKU_BT_LINK_UPDATE + 0)
    /* LE Connection Update Complete: status, handle(2), then the interval,
     * latency and supervision timeout (2 each). */
    if (pkt[3] == LE_SUBEVT_CONN_UPDATE_COMPLETE && len >= 13) {
        uint16_t handle = (uint16_t)((pkt[5] | ((uint16_t)pkt[6] << 8))
                                     & 0x0FFFU);
        uint16_t units  = (uint16_t)(pkt[7] | ((uint16_t)pkt[8] << 8));
        int      idx    = bt_conn_find(handle);

        if (idx >= 0 && pkt[4] == 0x00U) {
            bt_state.conns[idx].info.conn_interval_units = units;
            bt_state.conns[idx].info.conn_latency =
                (uint16_t)(pkt[9] | ((uint16_t)pkt[10] << 8));
            bt_state.conns[idx].info.supv_timeout_units =
                (uint16_t)(pkt[11] | ((uint16_t)pkt[12] << 8));
        }
        TIKU_BT_PRINTF("p9: interval handle=0x%04x status=0x%02x units=%u\n",
                        handle, pkt[4], units);
        return;
    }

    /* LE Remote Connection Parameter Request: handle(2), interval min and
     * max, latency, supervision timeout (2 each).  Accepted as asked. */
    if (pkt[3] == LE_SUBEVT_REMOTE_CONN_PARAM_REQUEST && len >= 14) {
        uint8_t cmd[4 + 14];
        uint8_t k;

        cmd[0] = HCI_PKT_TYPE_CMD;
        cmd[1] = (uint8_t)(HCI_OP_LE_REMOTE_CONN_PARAM_REPLY & 0xFFU);
        cmd[2] = (uint8_t)(HCI_OP_LE_REMOTE_CONN_PARAM_REPLY >> 8);
        cmd[3] = 14U;
        for (k = 0U; k < 10U; ++k) cmd[4U + k] = pkt[4U + k];
        for (k = 14U; k < 18U; ++k) cmd[k] = 0U;   /* CE lengths */
        (void)tiku_bt_send(cmd, sizeof cmd);
        TIKU_BT_PRINTF("p9: the peer asked for %u-%u x 1.25 ms: accepted\n",
                        (unsigned)(pkt[6] | ((uint16_t)pkt[7] << 8)),
                        (unsigned)(pkt[8] | ((uint16_t)pkt[9] << 8)));
        return;
    }
#endif

    if (pkt[3] != LE_SUBEVT_ADVERTISING_REPORT) return;

    {
        uint8_t num_reports = pkt[4];
        int     off         = 5;
        uint8_t r;
        for (r = 0U; r < num_reports; ++r) {
            uint8_t        evt_type;
            uint8_t        addr_type;
            const uint8_t *addr;
            uint8_t        data_len;
            const uint8_t *data;
            int8_t         rssi;

            if (off + 9 > len) return;       /* per-report fixed prefix */
            evt_type  = pkt[off + 0];
            addr_type = pkt[off + 1];
            addr      = &pkt[off + 2];
            data_len  = pkt[off + 8];
            if (off + 9 + (int)data_len + 1 > len) return;
            data      = &pkt[off + 9];
            rssi      = (int8_t)pkt[off + 9 + data_len];

            bt_scan_cache_add(evt_type, addr_type, addr,
                              data, data_len, rssi, 1U, 0U, 0xFFU, 0U);
            if (bt_state.adv_hook != (tiku_bt_adv_hook_t)0) {
                bt_state.adv_hook(evt_type, addr_type, addr, data,
                                  data_len, rssi);
            }

            off += 9 + (int)data_len + 1;
        }
    }
}

/*
 * Disconnection Complete (event 0x05) is the only non-LE-Meta event
 * handled today. LE Meta (0x3E) is delegated to
 * bt_handle_le_meta which handles Connection Complete + Advertising
 * Report. Everything else is logged at info level and dropped.
 */

/**
 * @brief Top-level HCI event dispatcher (definition for forward decl)
 *
 * @param pkt  Event bytes including the type byte at offset 0
 * @param len  Length of @p pkt in bytes
 */
static void bt_handle_hci_event(const uint8_t *pkt, int len)
{
    if (len < 3 || pkt[0] != HCI_PKT_TYPE_EVENT) return;

    /* Number Of Completed Packets: Num_Handles, then a handle and a count
     * for each; a count is ACL buffers the controller has freed. */
    if (pkt[1] == HCI_EVT_NUM_COMPLETED_PACKETS && len >= 4) {
        uint8_t i;
        for (i = 0U; i < pkt[3] && 7 + 4 * (int)i < len; ++i) {
            uint16_t c = (uint16_t)(pkt[6U + 4U * i]
                                    | ((uint16_t)pkt[7U + 4U * i] << 8));
            uint16_t handle = (uint16_t)(pkt[4U + 4U * i] |
                                         ((uint16_t)pkt[5U + 4U * i] << 8));
            int link = bt_conn_find(handle);
            if (link < 0) continue;
            if (c > bt_state.conns[link].acl_inflight)
                c = bt_state.conns[link].acl_inflight;
            bt_state.conns[link].acl_inflight -= (uint8_t)c;
            bt_state.acl_inflight -= (uint8_t)c;
        }
        return;
    }

    if (pkt[1] == HCI_EVT_DISCONNECTION_COMPLETE && len >= 6) {
        /* Layout: status(1) + handle(2 LE) + reason(1) */
        uint8_t  status = pkt[3];
        uint16_t handle = (uint16_t)(pkt[4] | ((uint16_t)pkt[5] << 8));
        uint8_t  reason = pkt[6];
        int      idx    = bt_conn_find(handle);
#if (TIKU_BT_CONNECT_RETRY + 0)
        uint8_t  central = (idx >= 0 && bt_state.conns[idx].info.role == 0U);
#endif
        if (idx >= 0) {
            bt_state.conns[idx].in_use  = 0U;
            bt_state.conns[idx].rx_need = 0U;
            /* Disconnect releases this link's controller credits and subscriptions. */
            bt_state.acl_inflight -= bt_state.conns[idx].acl_inflight;
            bt_state.conns[idx].acl_inflight = 0U;
            memset(bt_state.cccd_value[idx], 0, sizeof bt_state.cccd_value[idx]);
            /* Phase 14: clear any in-flight SMP session for the link. */
            bt_smp_session_reset((uint8_t)idx);
            TIKU_BT_PRINTF("p9: *** disconnected handle=0x%04x "
                            "reason=0x%02x status=0x%02x ***\n",
                            handle, reason, status);
#if (TIKU_BT_CONNECT_RETRY + 0)
            /* The ESP32 controller reports the link up at CONNECT_IND and
             * ends it with this reason when the peer never answers. */
            if (central && reason == HCI_STATUS_CONN_NOT_ESTABLISHED) {
                bt_connect_again();
            }
#endif
        }
        /* Auto-readvertise: ADV_IND advertising auto-stops on the
         * chip when the link comes up, so without this the device
         * disappears from scans after every connect/disconnect
         * cycle. Restart with whatever name was last in use; falls
         * back to "TikuPico" if advertise was never set up. */
        if (bt_state.adv_wanted && bt_state.adv_name_len > 0U
            && tiku_bt_connection_count() < TIKU_BT_CONN_MAX) {
            char nz[TIKU_BT_ADV_NAME_MAX + 1];
            uint8_t i;
            for (i = 0U; i < bt_state.adv_name_len; ++i) nz[i] = bt_state.adv_name[i];
            nz[bt_state.adv_name_len] = '\0';
            TIKU_BT_PRINTF("p7: auto-readvertise after disconnect "
                           "(name=\"%s\")\n", nz);
            (void)bt_advertise_begin(nz, bt_state.adv_type,
                                     bt_state.adv_uuid128);
        }
        return;
    }
    /* Phase 14: Encryption Change (event 0x08).
     *   Layout: status(1) + handle(2 LE) + enabled(1)
     *     enabled 0 = OFF, 1 = AES-CCM, 2 = AES-CCM (LE Secure Conn). */
    if (pkt[1] == HCI_EVT_ENCRYPTION_CHANGE && len >= 7) {
        uint8_t  status  = pkt[3];
        uint16_t handle  = (uint16_t)(pkt[4] | ((uint16_t)pkt[5] << 8));
        uint8_t  enabled = pkt[6];
        int      idx     = bt_conn_find(handle);
        TIKU_BT_PRINTF("p14.smp: *** encryption change handle=0x%04x "
                        "status=0x%02x mode=%u ***\n",
                        handle, status, enabled);
        if (idx >= 0 && status == 0x00U && enabled != 0U) {
            bt_state.smp[idx].state = SMP_ENCRYPTED;
            TIKU_BT_PRINTF("p14.smp: *** link encrypted ***\n");
            /* The identity keys a fresh pairing promised, now that the
             * link is encrypted: the responder's first, the initiator's
             * once the responder's are in. */
            if ((bt_state.smp[idx].own_keys & SMP_KEYDIST_ID) != 0U
#if (TIKU_BT_PRIVACY + 0)
                && (bt_state.conns[idx].info.role == 1U
                    || bt_state.smp[idx].peer_keys == 0U)
#endif
                ) {
                bt_smp_send_keys((uint8_t)idx);
            }
#if (TIKU_BT_SERVICE_CHANGED + 0)
            bt_sc_on_encrypted((uint8_t)idx);
#endif
        }
        return;
    }
    /* Phase 14: Encryption Key Refresh Complete -- same outcome as
     * Encryption Change for this purpose; mark link encrypted. */
    if (pkt[1] == HCI_EVT_ENCRYPTION_KEY_REFRESH_COMPLETE && len >= 6) {
        uint8_t  status = pkt[3];
        uint16_t handle = (uint16_t)(pkt[4] | ((uint16_t)pkt[5] << 8));
        int      idx    = bt_conn_find(handle);
        TIKU_BT_PRINTF("p14.smp: encryption key refresh handle=0x%04x "
                        "status=0x%02x\n", handle, status);
        if (idx >= 0 && status == 0x00U) {
            bt_state.smp[idx].state = SMP_ENCRYPTED;
#if (TIKU_BT_SERVICE_CHANGED + 0)
            bt_sc_on_encrypted((uint8_t)idx);
#endif
        }
        return;
    }
    if (pkt[1] == HCI_EVT_LE_META) {
        bt_handle_le_meta(pkt, len);
        return;
    }
    /* Drop quietly. Command Complete/Status events are consumed by
     * bt_hci_cmd_response which has its own discrimination logic. */
}

/* Forward declarations for the Phase 11 demo service so bt_init
 * can register it. Full definitions live further down (next to
 * tiku_bt_notify so the callback lifetime is obvious). */
static const tiku_bt_service_t bt_demo_service;
static void                    bt_demo_push_uptime(void);

/* Periodic notification timer. Armed once the first LE connection
 * comes up (in EVENT mode -- the runner's protothread reacts to
 * TIKU_EVENT_TIMER); stopped when the last connection goes away.
 * Replaces a per-tick "has a second boundary passed?" check
 * with a real one-shot-then-rearm event timer. */
static struct tiku_timer bt_demo_notify_timer;
static uint8_t           bt_demo_notify_armed;

/*---------------------------------------------------------------------------*/
/* PUBLIC API                                                                */
/*---------------------------------------------------------------------------*/

/*
 * Called by the transport driver from its own init function, AFTER
 * the chip-side bring-up + tiku_bt_register_transport() succeed. The
 * stack does no chip-level work here -- just resets module state,
 * registers the demo service, and runs HCI_Reset / Read_Local_Version
 * / Read_BD_ADDR to (a) clear controller state and (b) cache the
 * chip's identity for the `bt status` shell command.
 */

/**
 * @brief Bring the protocol stack online once a transport is registered
 *
 * @return TIKU_DRV_OK once initialisation completes. Identity-query
 * failures (no Command Complete within ~1 s) are non-fatal:
 * bt_state.bd_addr stays zero and tiku_bt_addr() reports
 * TIKU_DRV_ERR_NOT_PRESENT until a re-init succeeds.
 */
int tiku_bt_init(void)
{
#if (TIKU_BT_EXTENDED + 0)
    bt_state.ext_commands = 0U;
#if (TIKU_BT_PERIODIC + 0)
    bt_state.psync.state = 0U;
    bt_state.periodic_sets = 0U;
#endif
    bt_state.extra_advertising = bt_state.extra_private = 0U;
    bt_state.adv_tx_power = 127;
    bt_state.adv_primary = 0U;
    bt_state.adv_secondary = 0U;
    bt_state.conn_phy = TIKU_BT_PHY_1M;
    bt_state.scan_fault = 0U;
    memset(bt_state.fragments, 0, sizeof bt_state.fragments);
#endif
    bt_state.ready         = 0U;
    bt_state.advertising   = 0U;
    bt_state.adv_wanted    = 0U;
#if TIKU_BT_CONN_MAX > 1
    bt_state.pubkey_owner = bt_state.dhkey_owner = 0U;
#endif
    bt_state.connecting    = 0U;
    bt_state.adv_name_len  = 0U;
    bt_state.scanning      = 0U;
    bt_state.scan_count    = 0U;
    {
        uint8_t k;
        for (k = 0U; k < 6U; ++k) bt_state.bd_addr[k] = 0U;
    }
    {
        uint8_t k;
        for (k = 0U; k < TIKU_BT_CONN_MAX; ++k) {
            bt_state.conns[k].in_use    = 0U;
            bt_state.conns[k].acl_inflight = 0U;
            bt_state.conns[k].info.att_mtu   = ATT_MTU_DEFAULT;
            bt_state.conns[k].info.tx_octets = BT_LL_OCTETS_MIN;
            bt_state.conns[k].rx_need   = 0U;
        }
    }
    bt_state.acl_len      = 0U;
    bt_state.acl_num      = 0U;
    bt_state.acl_inflight = 0U;
    /* user_svc_count is not cleared on re-init -- services
     * registered at boot survive a re-init, which matches the
     * convention used by tiku_drv_registry. */
    memset(bt_state.cccd_value, 0, sizeof bt_state.cccd_value);
    /* Register the built-in demo service exactly once per boot. */
    if (bt_state.user_svc_count == 0U) {
        (void)tiku_bt_register_service(&bt_demo_service);
    }
    bt_demo_notify_armed = 0U;

    /* Arena-backed scratch (id=0xB1). Idempotent: re-init reuses the
     * backing buffer. The arena lets `ps` / region listings see BT's
     * memory budget rather than the buffer being an invisible
     * static .bss array (paired with the transport's id=0xB2 arena). */
    if (bt_scratch_cmd == (uint8_t *)0) {
#if defined(PLATFORM_ESP32S31) || defined(TIKU_BOARD_ESP32_P4X_FUNCTION_EV_BOARD)
        tiku_mem_request_t request = TIKU_MEM_REQUEST_DEFAULT;
        request.allocation_class = TIKU_MEM_FIXED;
        tiku_mem_err_t err = tiku_mem_workspace_open(&bt_arena,
                              BT_ARENA_BYTES, &request);
#elif defined(PLATFORM_ESP32C6) || (TIKU_DRV_BLE_IPC_ENABLE + 0)
        /* The port reserves the host's static SRAM as part of its image or IPC region. */
        tiku_mem_err_t err = tiku_mem_workspace_open(&bt_arena,
                              BT_ARENA_BYTES, NULL);
#else
        tiku_mem_err_t err = tiku_arena_create(&bt_arena, bt_arena_buf,
                              (tiku_mem_arch_size_t)sizeof bt_arena_buf,
                              /* id */ 0xB1U);
#endif
        if (err != TIKU_MEM_OK) {
            TIKU_BT_PRINTF("tiku_arena_create err=%d\n", (int)err);
            return TIKU_DRV_ERR_NOT_PRESENT;
        }
        bt_scratch_cmd = (uint8_t *)tiku_arena_alloc(&bt_arena,
                              BT_SCRATCH_CMD_SIZE);
        if (bt_scratch_cmd == (uint8_t *)0) {
            TIKU_BT_PRINTF("arena alloc FAIL (need %u B)\n",
                            (unsigned)BT_SCRATCH_CMD_SIZE);
            return TIKU_DRV_ERR_INVALID;
        }
        {
            tiku_mem_stats_t s;
            if (tiku_arena_stats(&bt_arena, &s) == TIKU_MEM_OK) {
                TIKU_BT_PRINTF("arena id=0xB1 used=%lu/%lu B\n",
                                (unsigned long)s.used_bytes,
                                (unsigned long)s.total_bytes);
            }
        }
    }

    /* Spawn the BT runner if it isn't already in the registry.
     * tiku_process_register kicks the process with TIKU_EVENT_INIT
     * which the runner's protothread treats as a wake-up. Idempotent
     * by design: a registered process keeps its slot. */
    (void)tiku_process_register("bt", &tiku_bt_runner);

    /* From here on the transport is up; let public-API guards through. */
    bt_state.ready = 1U;

    /* Phase 6.D: HCI_Reset, then Read_Local_Version + Read_BD_ADDR.
     * Reset clears the controller's state. The other two cache chip
     * identity for the `bt status` shell command (and confirm the
     * transport survives more than one round trip). */
    {
        uint8_t evt[64];
        int n;

        if (bt_hci_cmd_response(HCI_OP_RESET, (const uint8_t *)0, 0U,
                                evt, sizeof evt, &n) == TIKU_DRV_OK
            && n >= 7 && evt[6] == 0U) {
            TIKU_BT_PRINTF("p6.D: HCI_Reset OK (status=0x00)\n");
        }

        /* After a Reset a controller sends no LE Meta events (event mask
         * bit 61) and only the default LE sub-events; ask for what this
         * stack handles.  Some firmware sends them unasked (the CYW43's),
         * a spec-following controller (the ESP32-C61's) does not. */
        {
            /* Default events, Encryption Key Refresh Complete and LE Meta. */
            static const uint8_t mask[8] = {
                0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x9F, 0x00, 0x20
            };
            /* Connection Complete, Advertising Report, Connection Update
             * Complete, Remote Features, LTK Request, Data Length Change,
             * P-256 Public Key, DHKey: sub-events 1-5 and 7-9; with
             * TIKU_BT_LINK_UPDATE, Remote Connection Parameter Request (6)
             * and PHY Update Complete (12) too.  Extended profiles add
             * Enhanced Connection Complete, Extended Advertising Report,
             * Scan Timeout and Advertising Set Terminated; TIKU_BT_PERIODIC
             * adds Periodic Advertising Sync Established, Report and Sync
             * Lost (13-15). */
            static const uint8_t le_mask[8] = {
                (uint8_t)(0xDFU | ((TIKU_BT_LINK_UPDATE + 0) ? 0x20U : 0U)),
                (uint8_t)(0x01U | ((TIKU_BT_EXTENDED + 0) ? 0x12U : 0U)
                         | ((TIKU_BT_PERIODIC + 0) ? 0xE0U : 0U)
                         | ((TIKU_BT_LINK_UPDATE + 0) ? 0x08U
                                                                  : 0x00U)),
                (TIKU_BT_EXTENDED + 0) ? 0x03U : 0U,
                0x00, 0x00, 0x00, 0x00, 0x00
            };

            if (bt_hci_cmd_response(HCI_OP_SET_EVENT_MASK, mask, 8U,
                                    evt, sizeof evt, &n) != TIKU_DRV_OK
                || n < 7 || evt[6] != 0U) {
                TIKU_BT_PRINTF("p6.D: Set_Event_Mask refused\n");
            }
            if (bt_hci_cmd_response(HCI_OP_LE_SET_EVENT_MASK, le_mask, 8U,
                                    evt, sizeof evt, &n) != TIKU_DRV_OK
                || n < 7 || evt[6] != 0U) {
                TIKU_BT_PRINTF("p6.D: LE_Set_Event_Mask refused\n");
            }
        }

        /* ACL flow control: the payload one HCI ACL packet carries and the
         * packets the controller buffers.  A controller whose LE links
         * share the BR/EDR buffers answers LE_Read_Buffer_Size with 0, and
         * Read_Buffer_Size then gives them (ACL length(2), SCO length(1),
         * ACL count(2), SCO count(2)).  Unknown leaves the sends unpaced. */
        if (bt_hci_cmd_response(HCI_OP_LE_READ_BUFFER_SIZE,
                                (const uint8_t *)0, 0U,
                                evt, sizeof evt, &n) == TIKU_DRV_OK
            && n >= 10 && evt[6] == 0U) {
            bt_state.acl_len = (uint16_t)(evt[7] | ((uint16_t)evt[8] << 8));
            bt_state.acl_num = evt[9];
        }
        if (bt_state.acl_len == 0U
            && bt_hci_cmd_response(HCI_OP_READ_BUFFER_SIZE,
                                   (const uint8_t *)0, 0U,
                                   evt, sizeof evt, &n) == TIKU_DRV_OK
            && n >= 14 && evt[6] == 0U) {
            uint16_t num = (uint16_t)(evt[10] | ((uint16_t)evt[11] << 8));
            bt_state.acl_len = (uint16_t)(evt[7] | ((uint16_t)evt[8] << 8));
            bt_state.acl_num = (uint8_t)((num > 255U) ? 255U : num);
        }
        if (bt_state.acl_len == 0U) bt_state.acl_num = 0U;
        TIKU_BT_PRINTF("p6.D: ACL buffers %u x %u B\n",
                        (unsigned)bt_state.acl_num,
                        (unsigned)bt_state.acl_len);

#if (TIKU_BT_LINK_UPDATE + 0) || (TIKU_BT_EXTENDED + 0)
        /* Cache local LE features and set initial data-length and PHY
         * preferences. Extended GAP operations select the preference for
         * subsequent connections; bt_link_update reads their initial PHY. */
        bt_state.le_feat = 0U;
        if (bt_hci_cmd_response(HCI_OP_LE_READ_LOCAL_FEATURES,
                                (const uint8_t *)0, 0U,
                                evt, sizeof evt, &n) == TIKU_DRV_OK
            && n >= 9 && evt[6] == 0U) {
            bt_state.le_feat = (uint16_t)(evt[7] | ((uint16_t)evt[8] << 8));
        }
#if (TIKU_BT_EXTENDED + 0)
        bt_state.ext_commands = (bt_state.le_feat & LE_FEAT_EXT_ADV) != 0U;
#endif
        if (bt_state.le_feat & LE_FEAT_DATA_LENGTH) {
            static const uint8_t dl[4] = {
                (uint8_t)BT_LL_OCTETS_MAX, 0x00U,
                (uint8_t)(BT_LL_TIME_MAX & 0xFFU), (uint8_t)(BT_LL_TIME_MAX >> 8)
            };
            (void)bt_hci_cmd_response(HCI_OP_LE_WRITE_DEFAULT_DATA_LENGTH,
                                      dl, sizeof dl, evt, sizeof evt, &n);
        }
        if (bt_state.le_feat & LE_FEAT_2M_PHY) {
            static const uint8_t phy[3] = { 0x00U, 0x03U, 0x03U };
            (void)bt_hci_cmd_response(HCI_OP_LE_SET_DEFAULT_PHY, phy,
                                      sizeof phy, evt, sizeof evt, &n);
        }
        TIKU_BT_PRINTF("p6.D: LE features 0x%04x (data length %s, 2M %s)\n",
                        (unsigned)bt_state.le_feat,
                        (bt_state.le_feat & LE_FEAT_DATA_LENGTH) ? "yes" : "no",
                        (bt_state.le_feat & LE_FEAT_2M_PHY) ? "yes" : "no");
#endif

        if (bt_hci_cmd_response(HCI_OP_READ_LOCAL_VERSION,
                                (const uint8_t *)0, 0U,
                                evt, sizeof evt, &n) == TIKU_DRV_OK
            && n >= 15 && evt[6] == 0U) {
            /* Cmd Complete payload after status (evt[6]):
             *   evt[7]  HCI_Version
             *   evt[8..9]  HCI_Revision LE
             *   evt[10] LMP_Version
             *   evt[11..12] Manufacturer LE
             *   evt[13..14] LMP_Subversion LE
             */
            bt_state.version.hci_version    = evt[7];
            bt_state.version.hci_revision   =
                (uint16_t)(evt[8]  | ((uint16_t)evt[9]  << 8));
            bt_state.version.lmp_version    = evt[10];
            bt_state.version.manufacturer   =
                (uint16_t)(evt[11] | ((uint16_t)evt[12] << 8));
            bt_state.version.lmp_subversion =
                (uint16_t)(evt[13] | ((uint16_t)evt[14] << 8));
            TIKU_BT_PRINTF("p6.D: Read_Local_Version hci=%u lmp=%u "
                            "mfr=0x%04x sub=0x%04x\n",
                            bt_state.version.hci_version,
                            bt_state.version.lmp_version,
                            bt_state.version.manufacturer,
                            bt_state.version.lmp_subversion);
        }

        if (bt_hci_cmd_response(HCI_OP_READ_BD_ADDR,
                                (const uint8_t *)0, 0U,
                                evt, sizeof evt, &n) == TIKU_DRV_OK
            && n >= 13 && evt[6] == 0U) {
            /* BD_ADDR is LE on the wire — reverse to MSB-first so
             * the cached form matches conventional MAC notation. */
            int i;
            for (i = 0; i < 6; ++i) bt_state.bd_addr[i] = evt[12 - i];
            TIKU_BT_PRINTF("p6.D: BD_ADDR = %02x:%02x:%02x:%02x:%02x:%02x\n",
                            bt_state.bd_addr[0], bt_state.bd_addr[1],
                            bt_state.bd_addr[2], bt_state.bd_addr[3],
                            bt_state.bd_addr[4], bt_state.bd_addr[5]);
        }
        bt_random_static_addr(evt, sizeof evt);
#if (TIKU_BT_PRIVACY + 0)
        /* The Reset cleared any private address in the controller. */
        bt_state.rpa_live = 0U;
        bt_local_ready();
#endif

        /* SMP's AES: the controller's LE Encrypt when it answers one,
         * else the stack's own.  P-256 is found out at the first
         * pairing, from the controller's answer to the key request. */
        bt_state.sw_aes  = 0U;
        bt_state.sw_p256 = 0U;
#if (TIKU_BT_SW_CRYPTO + 0)
        {
            static const uint8_t blk[32] = {0};
            if (bt_hci_cmd_response(HCI_OP_LE_ENCRYPT, blk, 32U,
                                    evt, sizeof evt, &n) != TIKU_DRV_OK
                || n < 23 || evt[6] != 0U) {
                bt_state.sw_aes = 1U;
            }
            TIKU_BT_PRINTF("p6.D: SMP AES from the %s\n",
                            bt_state.sw_aes ? "stack" : "controller");
        }
#endif
    }

#ifdef BT_SMP_SELFTEST
    /* Validate the AES-CMAC + f4/f5/f6 KDFs against the Core Spec
     * Vol 3 Part H 2.7 sample vectors before going on-air. Failing
     * any vector means the chip-side AES is broken or the byte-
     * ordering is off; surface it loudly. */
    (void)bt_smp_selftest();
#endif

    return TIKU_DRV_OK;
}

uint8_t tiku_bt_addr_type(void)
{
    return bt_state.addr_type;
}

/** Return 1 once bring-up cached a non-zero BD_ADDR (= identity is real). */
static int bt_identity_ready(void)
{
    int i;
    for (i = 0; i < 6; ++i) {
        if (bt_state.bd_addr[i] != 0U) return 1;
    }
    return 0;
}

int tiku_bt_addr(uint8_t out[6])
{
    int i;
    if (!bt_identity_ready()) return TIKU_DRV_ERR_NOT_PRESENT;
    for (i = 0; i < 6; ++i) out[i] = bt_state.bd_addr[i];
    return TIKU_DRV_OK;
}

int tiku_bt_local_version(tiku_bt_version_t *out)
{
    if (!bt_identity_ready()) return TIKU_DRV_ERR_NOT_PRESENT;
    *out = bt_state.version;
    return TIKU_DRV_OK;
}

const char *tiku_bt_fw_version(void)
{
    /* The transport knows its controller's firmware (the CYW43's BTFW
     * header string, the ESP32-C61 library's build id). */
    if (g_bt_transport != 0 && g_bt_transport->version != 0) {
        return g_bt_transport->version();
    }
    return "";
}

/*---------------------------------------------------------------------------*/
/* GAP advertising — public API                                              */
/*---------------------------------------------------------------------------*/

/**
 * @brief Start advertising @p name as @p adv_type, with @p uuid128 in a
 *        connectable advert's scan response (NULL: none).
 */
static int bt_advertise_begin(const char *name, uint8_t adv_type,
                              const uint8_t *uuid128)
{
    uint8_t name_len;
    int     rc;

    if (bt_state.ready == 0U) return TIKU_DRV_ERR_NOT_PRESENT;
    if (name == (const char *)0) return TIKU_DRV_ERR_INVALID;
    name_len = bt_strlen_capped(name, TIKU_BT_ADV_NAME_MAX);
    if (name_len == 0U) return TIKU_DRV_ERR_INVALID;

    /* If advertising was already running, stop first so the chip accepts
     * the new parameters cleanly. */
    if (bt_state.advertising) {
        rc = tiku_bt_advertise_stop();
        if (rc != TIKU_DRV_OK) return rc;
    }

    rc = bt_advertise_setup(name, name_len, adv_type, uuid128);
    if (rc == TIKU_DRV_OK) {
        bt_state.advertising = 1U;
        bt_state.adv_wanted  = 1U;
        bt_state.adv_type    = adv_type;
        bt_state.adv_uuid128 = uuid128;
        /* An advertiser's connection arrives as an event: the runner must
         * be polling for it. */
        bt_wake_runner();
    }
    return rc;
}

int tiku_bt_advertise_start(const char *name)
{
#if (TIKU_BT_EXTENDED + 0)
    return bt_advertise_select(name, 0x00U, (const uint8_t *)0, 0U, 0U);
#else
    return bt_advertise_begin(name, 0x00U, (const uint8_t *)0);
#endif
}

int tiku_bt_advertise_service(const char *name, const uint8_t *uuid128)
{
#if (TIKU_BT_EXTENDED + 0)
    return bt_advertise_select(name, 0x00U, uuid128, 0U, 0U);
#else
    return bt_advertise_begin(name, 0x00U, uuid128);
#endif
}

int tiku_bt_advertise_beacon(const char *name)
{
#if (TIKU_BT_EXTENDED + 0)
    return bt_advertise_select(name, 0x03U, (const uint8_t *)0, 0U, 0U);
#else
    return bt_advertise_begin(name, 0x03U, (const uint8_t *)0);
#endif
}

int tiku_bt_advertise_raw(uint8_t adv_type, uint16_t interval_ms,
                          const uint8_t *ad, uint8_t ad_len)
{
    uint8_t  params[15] = {0};
    uint8_t  payload[32] = {0};
    uint8_t  evt[64];
    uint8_t  en = 1U;
    uint16_t iv;
    uint8_t  k;
    int      n;
    int      rc;

    if (bt_state.ready == 0U) return TIKU_DRV_ERR_NOT_PRESENT;
    if (ad_len > 31U || (ad == (const uint8_t *)0 && ad_len != 0U)) {
        return TIKU_DRV_ERR_INVALID;
    }
#if (TIKU_BT_EXTENDED + 0)
    if (bt_state.ext_commands) {
        uint8_t properties;
        if (adv_type == 0U) properties = 0x13U;
        else if (adv_type == 2U) properties = 0x12U;
        else if (adv_type == 3U) properties = 0x10U;
        else return TIKU_DRV_ERR_INVALID;
        rc = bt_ext_advertise_setup(properties, 1U, 1U, interval_ms,
                                    ad, ad_len, (const uint8_t *)0, 0U);
        if (rc == TIKU_DRV_OK) bt_state.adv_primary = 0U;
        return rc;
    }
#endif
    if (bt_state.advertising) {
        (void)tiku_bt_advertise_stop();
    }
    /* Interval in 0.625 ms units, both ends of the range; then the
     * caller's type, the public address (a private one with privacy on),
     * all three channels. */
    iv = bt_ms_to_chip_units(interval_ms);
    if (iv < 0x0020U) iv = 0x0020U;
    params[0] = (uint8_t)(iv & 0xFFU);
    params[1] = (uint8_t)((iv >> 8) & 0xFFU);
    params[2] = params[0];
    params[3] = params[1];
    params[4] = adv_type;
    params[13] = 0x07U;
#if (TIKU_BT_PRIVACY + 0)
    bt_rpa_refresh(0U);
    if (bt_local.privacy && bt_state.rpa_live) params[5] = 0x01U;
#endif
    rc = bt_hci_cmd_response(HCI_OP_LE_SET_ADV_PARAMS, params, sizeof params,
                             evt, sizeof evt, &n);
    if (rc != TIKU_DRV_OK || n < 7 || evt[6] != 0x00U) {
        return (rc == TIKU_DRV_OK) ? TIKU_DRV_ERR_INVALID : rc;
    }
    payload[0] = ad_len;
    for (k = 0U; k < ad_len; ++k) payload[1U + k] = ad[k];
    rc = bt_hci_cmd_response(HCI_OP_LE_SET_ADV_DATA, payload, sizeof payload,
                             evt, sizeof evt, &n);
    if (rc != TIKU_DRV_OK || n < 7 || evt[6] != 0x00U) {
        return (rc == TIKU_DRV_OK) ? TIKU_DRV_ERR_INVALID : rc;
    }
    rc = bt_hci_cmd_response(HCI_OP_LE_SET_ADV_ENABLE, &en, 1U,
                             evt, sizeof evt, &n);
    if (rc != TIKU_DRV_OK || n < 7 || evt[6] != 0x00U) {
        return (rc == TIKU_DRV_OK) ? TIKU_DRV_ERR_INVALID : rc;
    }
    bt_state.advertising = 1U;
    bt_state.adv_wanted  = 0U;           /* no re-advertise of a raw set */
    bt_wake_runner();
    return TIKU_DRV_OK;
}

void tiku_bt_set_adv_hook(tiku_bt_adv_hook_t fn)
{
    bt_state.adv_hook = fn;
}

int tiku_bt_adv_tx_power(int8_t *dbm)
{
    uint8_t evt[16];
    int     n;
    int     rc;

    if (bt_state.ready == 0U) return TIKU_DRV_ERR_NOT_PRESENT;
#if (TIKU_BT_EXTENDED + 0)
    if (bt_state.ext_commands) {
        if (dbm == (int8_t *)0) return TIKU_DRV_ERR_INVALID;
        if (bt_state.adv_tx_power == 127) return TIKU_DRV_ERR_NOT_PRESENT;
        *dbm = bt_state.adv_tx_power;
        return TIKU_DRV_OK;
    }
#endif
    rc = bt_hci_cmd_response(HCI_OP_LE_READ_ADV_TX_POWER, (const uint8_t *)0,
                             0U, evt, sizeof evt, &n);
    if (rc != TIKU_DRV_OK) return rc;
    if (n < 8 || evt[6] != 0x00U) return TIKU_DRV_ERR_INVALID;
    *dbm = (int8_t)evt[7];
    return TIKU_DRV_OK;
}

int tiku_bt_advertise_stop(void)
{
    int     rc;
    int     n;
    uint8_t evt[64];
    uint8_t en = 0U;

    if (bt_state.ready == 0U) return TIKU_DRV_ERR_NOT_PRESENT;

#if (TIKU_BT_EXTENDED + 0)
    if (bt_state.ext_commands) {
        const uint8_t disable[6] = {0U, 1U, 0U, 0U, 0U, 0U};
        if (bt_state.extra_advertising) {
            rc = bt_state.advertising ?
                bt_ext_command(HCI_OP_LE_SET_EXT_ADV_ENABLE, disable, 6U) : TIKU_DRV_OK;
        } else {
            const uint8_t all[2] = {0U, 0U};
            rc = bt_ext_command(HCI_OP_LE_SET_EXT_ADV_ENABLE, all, 2U);
        }
        if (rc != TIKU_DRV_OK) return rc;
        bt_state.advertising = 0U;
        bt_state.adv_wanted = 0U;
        return TIKU_DRV_OK;
    }
#endif
    rc = bt_hci_cmd_response(HCI_OP_LE_SET_ADV_ENABLE, &en, 1U,
                             evt, sizeof evt, &n);
    bt_state.advertising = 0U;
    bt_state.adv_wanted  = 0U;
    if (rc != TIKU_DRV_OK || n < 7) return rc;
    /* status byte non-zero usually means "already disabled" — fine. */
    return TIKU_DRV_OK;
}

int tiku_bt_is_advertising(void)
{
#if (TIKU_BT_EXTENDED + 0)
    if (bt_state.extra_advertising) return 1;
#endif
    return bt_state.advertising ? 1 : 0;
}

/** @brief Start the named advert last started again, from the address
 *         privacy now gives. */
static void bt_readvertise(void)
{
    char    nz[TIKU_BT_ADV_NAME_MAX + 1];
    uint8_t i;

    for (i = 0U; i < bt_state.adv_name_len; ++i) nz[i] = bt_state.adv_name[i];
    nz[bt_state.adv_name_len] = '\0';
    (void)bt_advertise_begin(nz, bt_state.adv_type, bt_state.adv_uuid128);
}

#if (TIKU_BT_PRIVACY + 0)
int tiku_bt_set_privacy(uint8_t on, uint16_t seconds)
{
    bt_local_t l;
    uint16_t   mpu_saved;

    if (bt_state.ready == 0U) return TIKU_DRV_ERR_NOT_PRESENT;
    if (seconds != 0U && (seconds < 10U || seconds > 3600U)) {
        return TIKU_DRV_ERR_INVALID;
    }
    bt_local_ready();
    if (bt_local.magic != BT_LOCAL_MAGIC) return TIKU_DRV_ERR_NOT_PRESENT;
    l = bt_local;
    l.privacy = on ? 1U : 0U;
    if (seconds != 0U) l.rpa_s = seconds;
    mpu_saved = tiku_mpu_unlock_nvm();
    bt_local = l;
    tiku_mpu_lock_nvm(mpu_saved);
#if (TIKU_BT_EXTENDED + 0)
    bt_extra_refresh(1U);
#endif
    /* Turned on, a fresh private address; a running advert starts again
     * from it, else the controller takes it while nothing is on air. */
    if (on) bt_state.rpa_live = 0U;
    if (bt_state.advertising && bt_state.adv_wanted
        && bt_state.adv_name_len > 0U) {
        bt_readvertise();
    } else if (!bt_state.advertising && !bt_state.scanning
               && !bt_state.connecting) {
        bt_rpa_refresh(1U);
    }
    if (on && !bt_state.rpa_live && !bt_state.scanning
        && !bt_state.connecting) {
        /* The controller refused the private address: privacy stays
         * off. */
        l.privacy = 0U;
        mpu_saved = tiku_mpu_unlock_nvm();
        bt_local = l;
        tiku_mpu_lock_nvm(mpu_saved);
        return TIKU_DRV_ERR_NOT_PRESENT;
    }
    return TIKU_DRV_OK;
}

int tiku_bt_privacy(uint16_t *seconds, uint8_t addr[6])
{
    uint8_t on = (uint8_t)(bt_local.magic == BT_LOCAL_MAGIC
                           && bt_local.privacy);
    uint8_t k;

    if (seconds != (uint16_t *)0) {
        *seconds = (bt_local.magic == BT_LOCAL_MAGIC) ? bt_local.rpa_s
                                                      : BT_RPA_SECONDS;
    }
    if (addr != (uint8_t *)0) {
        for (k = 0U; k < 6U; ++k) {
            addr[k] = (on && bt_state.rpa_live) ? bt_state.rpa[k] : 0U;
        }
    }
    return on;
}
#endif

/*---------------------------------------------------------------------------*/
/* GAP scanning — public API                                                 */
/*---------------------------------------------------------------------------*/

/*
 * The runner TIKU_PROCESS_YIELDs while BT is fully idle (no scan,
 * no advert, no connection). Without an explicit wake, flipping
 * scan/advertise on from the shell process wouldn't re-dispatch
 * the runner. The event id is not interpreted by the runner --
 * any post unblocks the PT_YIELD.
 */

/**
 * @brief Wake the BT runner so it re-evaluates its loop condition
 */
static void bt_wake_runner(void)
{
    (void)tiku_process_post(&tiku_bt_runner, TIKU_EVENT_POLL, NULL);
}

/*---------------------------------------------------------------------------*/
/* Power                                                                     */
/*---------------------------------------------------------------------------*/

int tiku_bt_power(uint8_t on)
{
#if (TIKU_BT_ON_DEMAND + 0)
    return tiku_bt_controller_power(on);
#else
    (void)on;
    return TIKU_DRV_ERR_NOT_PRESENT;
#endif
}

void tiku_bt_shutdown(void)
{
    uint8_t k;

    if (bt_state.ready) {
        uint8_t evt[16];
        int     n;
        (void)bt_hci_cmd_response(HCI_OP_RESET, (const uint8_t *)0, 0U,
                                  evt, sizeof evt, &n);
    }
#if (TIKU_BT_EXTENDED + 0)
    bt_state.ext_commands = 0U;
#if (TIKU_BT_PERIODIC + 0)
    bt_state.psync.state = 0U;
    bt_state.periodic_sets = 0U;
#endif
    bt_state.extra_advertising = bt_state.extra_private = 0U;
    bt_state.adv_tx_power = 127;
    bt_state.adv_primary = 0U;
    bt_state.scan_fault = 0U;
    memset(bt_state.fragments, 0, sizeof bt_state.fragments);
#endif
    bt_state.ready        = 0U;
    bt_state.advertising  = 0U;
    bt_state.adv_wanted   = 0U;
    bt_state.connecting   = 0U;
    bt_state.adv_name_len = 0U;
    bt_state.scanning     = 0U;
    bt_state.acl_inflight = 0U;
    for (k = 0U; k < TIKU_BT_CONN_MAX; ++k) {
        bt_state.conns[k].in_use  = 0U;
        bt_state.conns[k].acl_inflight = 0U;
        bt_state.conns[k].rx_need = 0U;
        bt_state.smp[k].state     = SMP_IDLE;
    }
#if (TIKU_BT_PASSKEY + 0)
    bt_state.auth_need = TIKU_BT_AUTH_NONE;
#endif
#if (TIKU_BT_PRIVACY + 0)
    bt_state.rpa_live = 0U;
#endif
    bt_wake_runner();       /* back to waiting for an event */
}

int tiku_bt_scan_start(uint8_t active, uint16_t interval_ms,
                             uint16_t window_ms)
{
    int     rc;
    int     n;
    uint8_t evt[64];

    if (bt_state.ready == 0U) return TIKU_DRV_ERR_NOT_PRESENT;
#if (TIKU_BT_EXTENDED + 0)
    if (bt_state.ext_commands) {
        return tiku_bt_scan_extended(TIKU_BT_SCAN_1M, active,
                                      interval_ms, window_ms);
    }
#endif
    if (interval_ms < 3U)  interval_ms = 3U;
    if (window_ms   < 3U)  window_ms   = 3U;
    if (window_ms > interval_ms) window_ms = interval_ms;

    /* Reset the cache; otherwise stale entries from a prior scan
     * mingle with the new run and confuse the user. */
    bt_state.scan_count = 0U;

    /* LE_Set_Scan_Parameters: 7 bytes. */
    {
        uint16_t iv = bt_ms_to_chip_units(interval_ms);
        uint16_t wn = bt_ms_to_chip_units(window_ms);
        uint8_t params[7];
        params[0] = active ? 0x01U : 0x00U;          /* type */
        params[1] = (uint8_t)(iv & 0xFFU);
        params[2] = (uint8_t)((iv >> 8) & 0xFFU);
        params[3] = (uint8_t)(wn & 0xFFU);
        params[4] = (uint8_t)((wn >> 8) & 0xFFU);
        params[5] = 0x00U;                           /* own_addr public */
        params[6] = 0x00U;                           /* filter accept-all */
#if (TIKU_BT_PRIVACY + 0)
        /* An active scan's requests carry the private address too. */
        bt_rpa_refresh(0U);
        if (bt_local.privacy && bt_state.rpa_live) params[5] = 0x01U;
#endif
        rc = bt_hci_cmd_response(HCI_OP_LE_SET_SCAN_PARAMS, params, 7U,
                                 evt, sizeof evt, &n);
        if (rc != TIKU_DRV_OK || n < 7 || evt[6] != 0x00U) {
            TIKU_BT_PRINTF("p8.A: LE_Set_Scan_Params FAIL rc=%d "
                            "status=0x%02x\n", rc,
                            (n >= 7) ? evt[6] : 0xFFU);
            return (rc == TIKU_DRV_OK) ? TIKU_DRV_ERR_INVALID : rc;
        }
        TIKU_BT_PRINTF("p8.A: LE_Set_Scan_Params OK "
                        "(%s, interval %ums, window %ums)\n",
                        active ? "active" : "passive",
                        interval_ms, window_ms);
    }

    /* LE_Set_Scan_Enable: 2 bytes. Filter_Duplicates=1 lets the chip
     * deduplicate at the link layer; host-side dedup stays because
     * the chip's filter applies per scan window and clears on every
     * Set_Scan_Enable(0). */
    {
        uint8_t en[2] = { 0x01U, 0x01U };
        rc = bt_hci_cmd_response(HCI_OP_LE_SET_SCAN_ENABLE, en, 2U,
                                 evt, sizeof evt, &n);
        if (rc != TIKU_DRV_OK || n < 7 || evt[6] != 0x00U) {
            TIKU_BT_PRINTF("p8.A: LE_Set_Scan_Enable(1) FAIL rc=%d "
                            "status=0x%02x\n", rc,
                            (n >= 7) ? evt[6] : 0xFFU);
            return (rc == TIKU_DRV_OK) ? TIKU_DRV_ERR_INVALID : rc;
        }
        TIKU_BT_PRINTF("p8.A: LE_Set_Scan_Enable(1) OK *** "
                        "scan running ***\n");
    }
    bt_state.scanning = 1U;
    bt_wake_runner();
    return TIKU_DRV_OK;
}

int tiku_bt_scan_stop(void)
{
    int     rc;
    int     n;
    uint8_t evt[64];
    uint8_t en[2] = { 0x00U, 0x00U };

    if (bt_state.ready == 0U) return TIKU_DRV_ERR_NOT_PRESENT;
#if (TIKU_BT_EXTENDED + 0)
    if (bt_state.ext_commands) {
        const uint8_t disable[6] = {0};
        rc = bt_ext_command(HCI_OP_LE_SET_EXT_SCAN_ENABLE, disable, 6U);
        if (rc != TIKU_DRV_OK) return rc;
        bt_state.scanning = 0U;
        bt_state.scan_fault = 0U;
        memset(bt_state.fragments, 0, sizeof bt_state.fragments);
        bt_wake_runner();
        return TIKU_DRV_OK;
    }
#endif
    bt_state.scanning = 0U;
    rc = bt_hci_cmd_response(HCI_OP_LE_SET_SCAN_ENABLE, en, 2U,
                             evt, sizeof evt, &n);
    if (rc == TIKU_DRV_OK) {
        TIKU_BT_PRINTF("p8.A: scan stopped (%u devices found)\n",
                        bt_state.scan_count);
    }
    bt_wake_runner();
    return rc;
}

int tiku_bt_is_scanning(void)
{
    return bt_state.scanning ? 1 : 0;
}

void tiku_bt_scan_clear(void)
{
    bt_state.scan_count = 0U;
}

uint8_t tiku_bt_scan_count(void)
{
    return bt_state.scan_count;
}

uint8_t tiku_bt_scan_results(tiku_bt_scan_entry_t *out,
                                   uint8_t max)
{
    uint8_t n;
    uint8_t i;
    if (out == (tiku_bt_scan_entry_t *)0) return 0U;
    n = (bt_state.scan_count < max) ? bt_state.scan_count : max;
    for (i = 0U; i < n; ++i) out[i] = bt_state.scan[i];
    return n;
}

int tiku_bt_scan_entry(uint8_t index, tiku_bt_scan_entry_t *out)
{
    if (out == (tiku_bt_scan_entry_t *)0 || index >= bt_state.scan_count) {
        return 0;
    }
    *out = bt_state.scan[index];
    return 1;
}

/*---------------------------------------------------------------------------*/
/* Connection management — public API                                        */
/*---------------------------------------------------------------------------*/

uint8_t tiku_bt_connection_count(void)
{
    uint8_t i;
    uint8_t n = 0U;
    for (i = 0U; i < TIKU_BT_CONN_MAX; ++i) {
        if (bt_state.conns[i].in_use) ++n;
    }
    return n;
}

uint8_t tiku_bt_connections(tiku_bt_connection_t *out,
                                  uint8_t max)
{
    uint8_t i;
    uint8_t n = 0U;
    if (out == (tiku_bt_connection_t *)0) return 0U;
    for (i = 0U; i < TIKU_BT_CONN_MAX && n < max; ++i) {
        if (bt_state.conns[i].in_use) out[n++] = bt_state.conns[i].info;
    }
    return n;
}

int tiku_bt_pair(uint16_t handle)
{
    int     idx = -1;
    uint8_t i;

    if (bt_state.ready == 0U) return TIKU_DRV_ERR_NOT_PRESENT;
    if (handle == 0xFFFFU) {
        for (i = 0U; i < TIKU_BT_CONN_MAX && idx < 0; ++i) {
            if (bt_state.conns[i].in_use) idx = (int)i;
        }
        if (idx < 0) return TIKU_DRV_ERR_NOT_PRESENT;
    } else {
        idx = bt_conn_find(handle);
        if (idx < 0) return TIKU_DRV_ERR_INVALID;
    }
    if (bt_state.conns[idx].info.role == 0U) {
        /* The central pairs afresh; the new key replaces a bond. */
        return bt_smp_init_start((uint8_t)idx);
    }
    {
        /* The peripheral asks the central to pair (SC + Bonding). */
        uint8_t sec_req[2];
        sec_req[0] = SMP_OP_SECURITY_REQUEST;
        sec_req[1] = BT_SMP_AUTHREQ;
        bt_smp_send((uint8_t)idx, sec_req, sizeof sec_req);
    }
    return TIKU_DRV_OK;
}

#if (TIKU_BT_PASSKEY + 0)
int tiku_bt_set_io_capability(uint8_t io)
{
    if (io > TIKU_BT_IO_KEYBOARD_DISPLAY) return TIKU_DRV_ERR_INVALID;
    bt_io_cap = io;
    return TIKU_DRV_OK;
}

uint8_t tiku_bt_io_capability(void)
{
    return bt_io_cap;
}

uint8_t tiku_bt_auth_pending(uint32_t *number)
{
    if (number != (uint32_t *)0) *number = bt_state.auth_number;
    return bt_state.auth_need;
}

int tiku_bt_auth_passkey(uint32_t passkey)
{
    uint8_t i = bt_state.auth_conn;

    if (bt_state.auth_need != TIKU_BT_AUTH_ENTER || passkey > 999999UL) {
        return TIKU_DRV_ERR_INVALID;
    }
    bt_state.smp[i].passkey      = passkey;
    bt_state.smp[i].have_passkey = 1U;
    bt_state.auth_need           = TIKU_BT_AUTH_NONE;
    bt_smp_pk_next(i);
    return TIKU_DRV_OK;
}

int tiku_bt_auth_confirm(uint8_t yes)
{
    uint8_t i    = bt_state.auth_conn;
    uint8_t need = bt_state.auth_need;

    if (need == TIKU_BT_AUTH_NONE) return TIKU_DRV_ERR_INVALID;
    if (!yes) {
        bt_smp_send_failed(i, (need == TIKU_BT_AUTH_CONFIRM)
                                  ? SMP_ERR_NUMERIC_COMPARISON_FAILED
                                  : SMP_ERR_PASSKEY_ENTRY_FAILED);
        return TIKU_DRV_OK;
    }
    if (need != TIKU_BT_AUTH_CONFIRM) return TIKU_DRV_ERR_INVALID;
    bt_state.smp[i].user_ok = 1U;
    bt_state.auth_need      = TIKU_BT_AUTH_NONE;
    /* The DHKey check waited on the yes once the keys were in; before
     * then, the key derivation sends or checks it. */
    if (bt_state.smp[i].state != SMP_WAITING_DHCHECK
        || bt_state.smp[i].pending_f5) {
        return TIKU_DRV_OK;
    }
    if (bt_state.smp[i].initiator) {
        if (bt_smp_init_send_ea(i) != TIKU_DRV_OK) {
            bt_smp_send_failed(i, SMP_ERR_UNSPECIFIED_REASON);
        }
    } else if (bt_state.smp[i].have_peer_check) {
        bt_smp_resp_check_ea(i);
    }
    return TIKU_DRV_OK;
}
#endif

int tiku_bt_disconnect(uint16_t handle)
{
    int     idx;
    int     rc;
    int     n;
    uint8_t evt[64];
    uint8_t params[3];

    if (bt_state.ready == 0U) return TIKU_DRV_ERR_NOT_PRESENT;

    /* Convenience: 0xFFFF = first active link. Useful for single-
     * connection demos where the caller doesn't track handles. */
    if (handle == 0xFFFFU) {
        uint8_t i;
        idx = -1;
        for (i = 0U; i < TIKU_BT_CONN_MAX; ++i) {
            if (bt_state.conns[i].in_use) {
                idx = (int)i;
                handle = bt_state.conns[i].info.handle;
                break;
            }
        }
        if (idx < 0) return TIKU_DRV_ERR_NOT_PRESENT;
    } else {
        idx = bt_conn_find(handle);
        if (idx < 0) return TIKU_DRV_ERR_INVALID;
    }

    /* HCI_Disconnect parameters: handle(2 LE) + reason(1).
     * Reason 0x13 = "Remote User Terminated Connection" -- the
     * spec-recommended value for an application-initiated tear-down. */
    params[0] = (uint8_t)(handle & 0xFFU);
    params[1] = (uint8_t)((handle >> 8) & 0xFFU);
    params[2] = 0x13U;

    /* HCI_Disconnect replies with Command STATUS (event 0x0F), not
     * Command Complete. bt_hci_cmd_response polls for CC, so
     * it will time out. Instead just queue the command and let the
     * runner observe the asynchronous Disconnection Complete event. */
    {
        uint8_t cmd[7];
        cmd[0] = HCI_PKT_TYPE_CMD;
        cmd[1] = (uint8_t)(HCI_OP_DISCONNECT & 0xFFU);
        cmd[2] = (uint8_t)((HCI_OP_DISCONNECT >> 8) & 0xFFU);
        cmd[3] = 3U;
        cmd[4] = params[0];
        cmd[5] = params[1];
        cmd[6] = params[2];
        rc = tiku_bt_send(cmd, sizeof cmd);
        if (rc != TIKU_DRV_OK) return rc;
    }
    (void)evt; (void)n;
    TIKU_BT_PRINTF("p9: disconnect requested for handle 0x%04x\n",
                    handle);
    return TIKU_DRV_OK;
}

/*---------------------------------------------------------------------------*/
/* GATT client (phase 13)                                                    */
/*---------------------------------------------------------------------------*/

/**
 * @brief Initiate a connection to the cached peer on the selected PHY.
 * @return TIKU_DRV_OK after sending, or a transport error; the extended path
 *         also checks Command Status and returns INVALID on refusal.
 */
static int bt_create_connection(void)
{
    uint8_t cmd[4 + 25];
    uint8_t *params = &cmd[4];
    int      k;

#if (TIKU_BT_EXTENDED + 0)
    if (bt_state.ext_commands) {
        return bt_ext_create_connection();
    }
#endif
    cmd[0] = HCI_PKT_TYPE_CMD;
    cmd[1] = (uint8_t)(HCI_OP_LE_CREATE_CONNECTION & 0xFFU);
    cmd[2] = (uint8_t)((HCI_OP_LE_CREATE_CONNECTION >> 8) & 0xFFU);
    cmd[3] = 25U;
    params[0]  = 0x60U; params[1]  = 0x00U;    /* scan_interval LE  */
    params[2]  = 0x30U; params[3]  = 0x00U;    /* scan_window LE    */
    params[4]  = 0x00U;                         /* filter_policy     */
    params[5]  = bt_state.conn_peer_type;
    /* Reverse MSB-first display order to wire LSB-first. */
    for (k = 0; k < 6; ++k) params[6 + k] = bt_state.conn_peer[5 - k];
    params[12] = bt_own_type();                 /* own_addr_type     */
    params[13] = 0x18U; params[14] = 0x00U;    /* conn_interval_min */
    params[15] = 0x28U; params[16] = 0x00U;    /* conn_interval_max */
    params[17] = 0x00U; params[18] = 0x00U;    /* latency           */
    params[19] = 0xF4U; params[20] = 0x01U;    /* supv_timeout 5s   */
    params[21] = 0x00U; params[22] = 0x00U;    /* min_ce_length     */
    params[23] = 0x00U; params[24] = 0x00U;    /* max_ce_length     */
    return tiku_bt_send(cmd, sizeof cmd);
}

#if (TIKU_BT_CONNECT_RETRY + 0)
/**
 * @brief Send the last LE Create Connection again, while retries remain.
 *
 * Called when a link this side requested ended before its first packet
 * (status 0x3E): the peer did not hear, or did not answer, the CONNECT_IND.
 */
static void bt_connect_again(void)
{
    if (bt_state.conn_retries == 0U) return;
    --bt_state.conn_retries;
    if (bt_create_connection() == TIKU_DRV_OK) {
        bt_state.connecting = 1U;
        TIKU_BT_PRINTF("p9: LE_Create_Connection sent again (%u left)\n",
                        bt_state.conn_retries);
    }
}
#endif

/** @brief Cache the peer and start initiation, retaining its retry settings. */
static int bt_connect_begin(const uint8_t peer_addr[6],
                              uint8_t peer_addr_type)
{
    int rc;
    int k;

    if (bt_state.ready == 0U) return TIKU_DRV_ERR_NOT_PRESENT;

    for (k = 0; k < 6; ++k) bt_state.conn_peer[k] = peer_addr[k];
    bt_state.conn_peer_type = peer_addr_type;
#if (TIKU_BT_CONNECT_RETRY + 0)
    bt_state.conn_retries   = BT_CONNECT_RETRIES;
#endif
    bt_rpa_refresh(0U);
    rc = bt_create_connection();
    if (rc == TIKU_DRV_OK) {
        bt_state.connecting = 1U;
        TIKU_BT_PRINTF("p13: LE_Create_Connection requested "
                        "(peer %02x:%02x:%02x:%02x:%02x:%02x "
                        "type=%s)\n",
                        peer_addr[0], peer_addr[1], peer_addr[2],
                        peer_addr[3], peer_addr[4], peer_addr[5],
                        peer_addr_type == 0U ? "public" : "random");
        bt_wake_runner();
    }
    return rc;
}

int tiku_bt_cancel_connect(void)
{
    uint8_t event[12];
    int n = 0;
    if (!bt_state.connecting)
        return TIKU_DRV_OK;
    int rc = bt_hci_cmd_response(0x200e, NULL, 0, event, sizeof event, &n);
    if (rc || n < 7 || event[6])
        return TIKU_DRV_ERR_NOT_PRESENT;
    bt_state.connecting = 0;
#if (TIKU_BT_CONNECT_RETRY + 0)
    bt_state.conn_retries = 0;
#endif
    return TIKU_DRV_OK;
}

int tiku_bt_connect_to(const uint8_t peer_addr[6], uint8_t peer_addr_type)
{
#if (TIKU_BT_EXTENDED + 0)
    return tiku_bt_connect_phy(peer_addr, peer_addr_type, TIKU_BT_PHY_1M);
#else
    return bt_connect_begin(peer_addr, peer_addr_type);
#endif
}

#if (TIKU_BT_EXTENDED + 0)
int tiku_bt_connect_phy(const uint8_t peer_addr[6], uint8_t peer_addr_type,
                          uint8_t phy)
{
    if (!bt_state.ready) return TIKU_DRV_ERR_NOT_PRESENT;
    if (peer_addr == (const uint8_t *)0 || peer_addr_type > 1U
        || (phy != TIKU_BT_PHY_1M && phy != TIKU_BT_PHY_CODED)) {
        return TIKU_DRV_ERR_INVALID;
    }
    if (phy == TIKU_BT_PHY_CODED && (!bt_state.ext_commands
        || !(bt_state.le_feat & LE_FEAT_CODED_PHY))) {
        return TIKU_DRV_ERR_NOT_PRESENT;
    }
    if (bt_state.connecting || tiku_bt_connection_count() >= TIKU_BT_CONN_MAX) {
        return TIKU_BT_ERR_BUSY;
    }
    bt_state.conn_phy = phy;
    return bt_connect_begin(peer_addr, peer_addr_type);
}
#endif

void tiku_bt_client_receiver(tiku_bt_client_receiver_t receiver)
{
    client_receiver = receiver;
}

int tiku_bt_client_request(uint16_t connection, const uint8_t *pdu, uint16_t length)
{
    int idx = bt_conn_find(connection);
    if (!bt_state.ready || idx < 0 || !pdu || !length || length > bt_state.conns[idx].info.att_mtu)
        return TIKU_DRV_ERR_INVALID;
    return bt_send_acl(connection, L2CAP_CID_ATT, pdu, length);
}

int tiku_bt_secure_link(uint16_t connection)
{
    int idx = bt_conn_find(connection);
    if (idx < 0 || bt_state.conns[idx].info.role)
        return TIKU_DRV_ERR_INVALID;
    bt_smp_init_secure((uint8_t)idx);
    return TIKU_DRV_OK;
}

int tiku_bt_link_encrypted(uint16_t connection)
{
    int idx = bt_conn_find(connection);
    return idx >= 0 && bt_state.smp[idx].state == SMP_ENCRYPTED;
}

int tiku_bt_client_read(uint16_t conn_handle, uint16_t attr_handle)
{
    uint8_t pdu[3];
    if (bt_state.ready == 0U) return TIKU_DRV_ERR_NOT_PRESENT;
    if (bt_conn_find(conn_handle) < 0) return TIKU_DRV_ERR_INVALID;
    pdu[0] = ATT_OP_READ_REQ;
    pdu[1] = (uint8_t)(attr_handle & 0xFFU);
    pdu[2] = (uint8_t)((attr_handle >> 8) & 0xFFU);
    TIKU_BT_PRINTF("p13: client Read handle 0x%04x\n", attr_handle);
    return bt_send_acl(conn_handle, L2CAP_CID_ATT, pdu, 3U);
}

int tiku_bt_client_write(uint16_t conn_handle, uint16_t attr_handle,
                               const uint8_t *value, uint16_t len)
{
    if (bt_state.ready == 0U) return TIKU_DRV_ERR_NOT_PRESENT;
    if (bt_conn_find(conn_handle) < 0) return TIKU_DRV_ERR_INVALID;
    if (value == (const uint8_t *)0) return TIKU_DRV_ERR_INVALID;
    if ((uint32_t)len + 3U
        > (uint32_t)bt_att_mtu((uint8_t)bt_conn_find(conn_handle))) {
        return TIKU_DRV_ERR_INVALID;
    }
    {
        uint8_t  pdu[BT_ATT_MTU_MAX];
        uint16_t i;
        pdu[0] = ATT_OP_WRITE_REQ;
        pdu[1] = (uint8_t)(attr_handle & 0xFFU);
        pdu[2] = (uint8_t)((attr_handle >> 8) & 0xFFU);
        for (i = 0U; i < len; ++i) pdu[3U + i] = value[i];
        TIKU_BT_PRINTF("p13: client Write handle 0x%04x len=%u\n",
                        attr_handle, len);
        return bt_send_acl(conn_handle, L2CAP_CID_ATT, pdu,
                           (uint16_t)(3U + len));
    }
}

int tiku_bt_client_discover_services(uint16_t conn_handle)
{
    uint8_t pdu[7];
    if (bt_state.ready == 0U) return TIKU_DRV_ERR_NOT_PRESENT;
    if (bt_conn_find(conn_handle) < 0) return TIKU_DRV_ERR_INVALID;
    pdu[0] = ATT_OP_READ_BY_GROUP_TYPE_REQ;
    pdu[1] = 0x01U; pdu[2] = 0x00U;            /* start = 0x0001 */
    pdu[3] = 0xFFU; pdu[4] = 0xFFU;            /* end   = 0xFFFF */
    pdu[5] = (uint8_t)(UUID_PRIMARY_SERVICE & 0xFFU);
    pdu[6] = (uint8_t)((UUID_PRIMARY_SERVICE >> 8) & 0xFFU);
    TIKU_BT_PRINTF("p13: client discover services on handle 0x%04x\n",
                    conn_handle);
    return bt_send_acl(conn_handle, L2CAP_CID_ATT, pdu, 7U);
}

int tiku_bt_client_subscribe(uint16_t conn_handle,
                                   uint16_t cccd_handle)
{
    /* CCCD value: bit 0 = notify, bit 1 = indicate. This enables
     * notifications by default; callers wanting indications can use
     * tiku_bt_client_write with 0x02. */
    static const uint8_t subscribe_value[2] = { 0x01U, 0x00U };
    return tiku_bt_client_write(conn_handle, cccd_handle,
                                      subscribe_value, 2U);
}

/*---------------------------------------------------------------------------*/
/* GATT server registration (phase 11) + notifications (phase 12)            */
/*---------------------------------------------------------------------------*/

int tiku_bt_register_service(const tiku_bt_service_t *svc)
{
    if (svc == (const tiku_bt_service_t *)0) return TIKU_DRV_ERR_INVALID;
    if (svc->char_count > TIKU_BT_CHAR_MAX) return TIKU_DRV_ERR_INVALID;
    if (bt_state.user_svc_count >= TIKU_BT_SVC_MAX) {
        return TIKU_DRV_ERR_INVALID;
    }
    bt_state.user_svc[bt_state.user_svc_count] = svc;
    bt_state.user_svc_count =
        (uint8_t)(bt_state.user_svc_count + 1U);
    TIKU_BT_PRINTF("p11: service 0x%04x registered (%u chars)\n",
                    svc->uuid, svc->char_count);
#if (TIKU_BT_SERVICE_CHANGED + 0)
    /* The handles after it moved: a peer that asked is told now, a bonded
     * one that is away when it next encrypts the link. */
    {
        uint8_t i;
        for (i = 0U; i < TIKU_BT_CONN_MAX; ++i) {
            if (bt_state.conns[i].in_use) bt_sc_indicate(i);
        }
    }
#endif
    return TIKU_DRV_OK;
}

int tiku_bt_notify(uint16_t char_uuid, const uint8_t *value,
                         uint16_t len)
{
    uint8_t n_attrs;
    int     char_idx;

    if (bt_state.ready == 0U || value == (const uint8_t *)0) {
        return TIKU_DRV_ERR_INVALID;
    }
    n_attrs = bt_att_snapshot(bt_att_table);
    char_idx = bt_att_find_char_value(bt_att_table, n_attrs, char_uuid);
    if (char_idx < 0) return TIKU_DRV_ERR_INVALID;
    return tiku_bt_notify_char(bt_att_table[char_idx].char_ref, value, len);
}

/** @brief The CCCD slot of characteristic @p c, or -1 if it has none. */
static int bt_cccd_find(const tiku_bt_char_t *c)
{
    uint8_t k;
    for (k = 0U; k < bt_state.cccd_count; ++k) {
        if (bt_state.cccd_char[k] == c) return (int)k;
    }
    return -1;
}

int tiku_bt_subscribed(const tiku_bt_char_t *c)
{
    int slot = bt_cccd_find(c);
    if (slot < 0) return 0;
    for (unsigned i = 0; i < TIKU_BT_CONN_MAX; i++)
        if (bt_state.conns[i].in_use && (bt_state.cccd_value[i][slot] & 1U)) return 1;
    return 0;
}

uint16_t tiku_bt_notify_max(void)
{
    uint8_t  i;
    uint16_t minimum = 0;

    for (i = 0U; i < TIKU_BT_CONN_MAX; ++i) {
        if (bt_state.conns[i].in_use) {
            /* 3 bytes of notification header, 4 of L2CAP: one ACL packet
             * the link layer carries whole. */
            uint16_t m    = (uint16_t)(bt_att_mtu(i) - 3U);
            uint16_t frag = (uint16_t)(bt_acl_frag_max((int)i) - 7U);
            uint16_t limit = (m < frag) ? m : frag;
            if (!minimum || limit < minimum) minimum = limit;
        }
    }
    return minimum;
}

int tiku_bt_notify_char(const tiku_bt_char_t *c, const uint8_t *value,
                        uint16_t len)
{
    int     char_idx;
    int     cccd_slot;
    uint8_t n_attrs;
    uint8_t conn_idx;

    if (bt_state.ready == 0U || value == (const uint8_t *)0
        || c == (const tiku_bt_char_t *)0) {
        return TIKU_DRV_ERR_INVALID;
    }
#if TIKU_BT_CONN_MAX > 1
    /* Consume completion events before checking the multicast credit budget. */
    tiku_bt_poll();
    if (!bt_state.ready) return TIKU_DRV_ERR_NOT_PRESENT;
#endif
    n_attrs = bt_att_snapshot(bt_att_table);
    char_idx = bt_att_find_char(bt_att_table, n_attrs, c);
    if (char_idx < 0) return TIKU_DRV_ERR_INVALID;

    /* No CCCD allocated for this char (it wasn't NOTIFY/INDICATE
     * capable, or no client read it yet to trigger allocation).
     * Treat as "no subscriber" -- silent no-op. */
    cccd_slot = bt_cccd_find(c);
    if (cccd_slot < 0) return TIKU_DRV_OK;
#if TIKU_BT_CONN_MAX > 1
    unsigned subscribers = 0;
    for (unsigned link = 0; link < TIKU_BT_CONN_MAX; link++)
        if (bt_state.conns[link].in_use && (bt_state.cccd_value[link][cccd_slot] & 1U))
            subscribers++;
    if (!subscribers) return TIKU_DRV_OK;
    if (len > tiku_bt_notify_max()) return TIKU_DRV_ERR_INVALID;
    if (bt_state.acl_num && subscribers + bt_state.acl_inflight > bt_state.acl_num)
        return TIKU_BT_ERR_BUSY;
#endif
    /* Deliver notifications to this characteristic's subscribed links. */
    for (conn_idx = 0U; conn_idx < TIKU_BT_CONN_MAX; ++conn_idx) {
        uint8_t  pdu[BT_ATT_MTU_MAX];
        uint16_t value_handle;
        uint16_t i;

        if (!bt_state.conns[conn_idx].in_use ||
            !(bt_state.cccd_value[conn_idx][cccd_slot] & 1U)) continue;
        if ((uint32_t)len + 3U > (uint32_t)bt_att_mtu(conn_idx)) {
            return TIKU_DRV_ERR_INVALID;
        }
        /* A notification waits for no controller buffer: with none free
         * now, take what the controller has sent back once, then refuse
         * and let the caller retry. */
        if (bt_state.acl_num != 0U
            && bt_state.acl_inflight >= bt_state.acl_num) {
            (void)bt_rx_one();
            if (bt_state.acl_inflight >= bt_state.acl_num) {
                return TIKU_BT_ERR_BUSY;
            }
        }
        value_handle = bt_att_table[char_idx].handle;
        pdu[0] = ATT_OP_HANDLE_VALUE_NOTIFY;
        pdu[1] = (uint8_t)(value_handle & 0xFFU);
        pdu[2] = (uint8_t)((value_handle >> 8) & 0xFFU);
        for (i = 0U; i < len; ++i) pdu[3U + i] = value[i];
        if (bt_send_acl(bt_state.conns[conn_idx].info.handle,
                        L2CAP_CID_ATT, pdu, (uint16_t)(3U + len))
            != TIKU_DRV_OK) {
            return TIKU_DRV_ERR_IO;
        }
    }
    return TIKU_DRV_OK;
}

int tiku_bt_security(void)
{
    uint8_t i;

    for (i = 0U; i < TIKU_BT_CONN_MAX; ++i) {
        if (bt_state.conns[i].in_use == 0U) continue;
        switch (bt_state.smp[i].state) {
        case SMP_IDLE:       return 0;
        case SMP_ENCRYPTING: return 2;
        case SMP_ENCRYPTED:  return 3;
        default:             return 1;
        }
    }
    return 0;
}

/*---------------------------------------------------------------------------*/
/* Built-in "Tiku Stats" demo service                                        */
/*---------------------------------------------------------------------------*/
/*
 * Single characteristic exposing the uptime in seconds (uint32 LE).
 * Properties: READ + NOTIFY. The runner pushes a notification once
 * per second when any peer has CCCD bit 0 set; otherwise the value
 * is still readable on demand.
 */

static int bt_demo_uptime_read(void *user, uint8_t *out,
                               uint16_t out_max, uint16_t *out_len)
{
    uint32_t s;
    (void)user;
    if (out_max < 4U) return 1;
    s = tiku_clock_seconds();
    out[0] = (uint8_t)(s & 0xFFU);
    out[1] = (uint8_t)((s >> 8) & 0xFFU);
    out[2] = (uint8_t)((s >> 16) & 0xFFU);
    out[3] = (uint8_t)((s >> 24) & 0xFFU);
    *out_len = 4U;
    return 0;
}

static const tiku_bt_char_t bt_demo_chars[] = {
    {
        .uuid             = UUID_TIKU_UPTIME_CHAR,
        .properties       = (uint8_t)(TIKU_BT_PROP_READ
                                    | TIKU_BT_PROP_NOTIFY),
        .static_value     = (const uint8_t *)0,
        .static_value_len = 0U,
        .on_read          = bt_demo_uptime_read,
        .on_write         = (tiku_bt_char_write_t)0,
        .user             = (void *)0,
    },
};

static const tiku_bt_service_t bt_demo_service = {
    .uuid       = UUID_TIKU_STATS_SERVICE,
    .chars      = bt_demo_chars,
    .char_count = 1U,
};

/**
 * @brief Push the current uptime as a NOTIFY PDU
 *
 * Driven by the BT runner when the periodic 1 s timer fires (see
 * tiku_bt_runner thread). No-op when no peer has subscribed; the
 * CCCD bit check is inside tiku_bt_notify.
 */
static void bt_demo_push_uptime(void)
{
    uint32_t now = tiku_clock_seconds();
    uint8_t  buf[4];
    buf[0] = (uint8_t)(now & 0xFFU);
    buf[1] = (uint8_t)((now >> 8) & 0xFFU);
    buf[2] = (uint8_t)((now >> 16) & 0xFFU);
    buf[3] = (uint8_t)((now >> 24) & 0xFFU);
    (void)tiku_bt_notify(UUID_TIKU_UPTIME_CHAR, buf, 4U);
}

#if (TIKU_BT_LINK_UPDATE + 0)
/*---------------------------------------------------------------------------*/
/* Link updates: data length and PHY                                         */
/*---------------------------------------------------------------------------*/

/**
 * @brief The connection index of @p handle, or of the first link for
 *        0xFFFF, into *@p idx.
 * @return TIKU_DRV_OK; TIKU_DRV_ERR_NOT_PRESENT if BT isn't up or no link
 *         is active; TIKU_DRV_ERR_INVALID for an unknown handle
 */
static int bt_link_of(uint16_t handle, int *idx)
{
    uint8_t i;

    if (bt_state.ready == 0U) return TIKU_DRV_ERR_NOT_PRESENT;
    if (handle == 0xFFFFU) {
        for (i = 0U; i < TIKU_BT_CONN_MAX; ++i) {
            if (bt_state.conns[i].in_use) {
                *idx = (int)i;
                return TIKU_DRV_OK;
            }
        }
        return TIKU_DRV_ERR_NOT_PRESENT;
    }
    *idx = bt_conn_find(handle);
    return (*idx < 0) ? TIKU_DRV_ERR_INVALID : TIKU_DRV_OK;
}

/** @brief Validate a link's PHY request and submit its HCI coding preference. */
static int bt_set_phy(uint16_t handle, uint8_t phy, uint8_t coding)
{
    uint8_t p[7];
    uint8_t st  = 0xFFU;
    int     idx = -1;
    int     rc  = bt_link_of(handle, &idx);

    if (rc != TIKU_DRV_OK) return rc;
    if ((phy != TIKU_BT_PHY_1M && phy != TIKU_BT_PHY_2M &&
         phy != TIKU_BT_PHY_CODED) || coding > TIKU_BT_CODED_S8) {
        return TIKU_DRV_ERR_INVALID;
    }
    if (phy == TIKU_BT_PHY_2M && (bt_state.le_feat & LE_FEAT_2M_PHY) == 0U) {
        return TIKU_DRV_ERR_NOT_PRESENT;
    }
    if (phy == TIKU_BT_PHY_CODED && (bt_state.le_feat & LE_FEAT_CODED_PHY) == 0U) {
        return TIKU_DRV_ERR_NOT_PRESENT;
    }
    handle = bt_state.conns[idx].info.handle;
    p[0] = (uint8_t)(handle & 0xFFU);
    p[1] = (uint8_t)(handle >> 8);
    p[2] = 0x00U;                           /* a preference both ways    */
    p[3] = (uint8_t)(1U << (phy - 1U));     /* TX: 1M=1, 2M=2, Coded=4  */
    p[4] = p[3];                            /* RX the same               */
    p[5] = coding;
    p[6] = 0x00U;
    rc = bt_hci_cmd_status(HCI_OP_LE_SET_PHY, p, sizeof p, &st);
    if (rc != TIKU_DRV_OK) return rc;
    return (st == 0x00U) ? TIKU_DRV_OK : TIKU_DRV_ERR_INVALID;
}

int tiku_bt_set_phy(uint16_t handle, uint8_t phy)
{
    return bt_set_phy(handle, phy, TIKU_BT_CODED_ANY);
}

int tiku_bt_set_coded_phy(uint16_t handle, uint8_t coding)
{
    return bt_set_phy(handle, TIKU_BT_PHY_CODED, coding);
}

int tiku_bt_set_interval(uint16_t handle, uint16_t units)
{
    uint8_t  p[14];
    uint8_t  st  = 0xFFU;
    int      idx = -1;
    int      rc  = bt_link_of(handle, &idx);
    uint16_t lat, to;
    uint32_t need;

    if (rc != TIKU_DRV_OK) return rc;
    if (units < 6U || units > 3200U) return TIKU_DRV_ERR_INVALID;
    /* The link's latency stays; its supervision timeout too, raised where
     * the new interval needs more: over (1 + latency) x interval x 2. */
    lat = bt_state.conns[idx].info.conn_latency;
    to  = bt_state.conns[idx].info.supv_timeout_units;
    need = ((1UL + lat) * (uint32_t)units * 1250UL * 2UL) / 10000UL + 1UL;
    if (to < need) to = (need > 3200UL) ? 3200U : (uint16_t)need;
    handle = bt_state.conns[idx].info.handle;
    p[0]  = (uint8_t)(handle & 0xFFU);
    p[1]  = (uint8_t)(handle >> 8);
    p[2]  = (uint8_t)(units & 0xFFU);
    p[3]  = (uint8_t)(units >> 8);
    p[4]  = p[2];
    p[5]  = p[3];
    p[6]  = (uint8_t)(lat & 0xFFU);
    p[7]  = (uint8_t)(lat >> 8);
    p[8]  = (uint8_t)(to & 0xFFU);
    p[9]  = (uint8_t)(to >> 8);
    p[10] = 0U; p[11] = 0U; p[12] = 0U; p[13] = 0U;   /* CE lengths */
    rc = bt_hci_cmd_status(HCI_OP_LE_CONN_UPDATE, p, sizeof p, &st);
    if (rc != TIKU_DRV_OK) return rc;
    return (st == 0x00U) ? TIKU_DRV_OK : TIKU_DRV_ERR_INVALID;
}

int tiku_bt_set_data_length(uint16_t handle, uint16_t octets)
{
    uint8_t  p[6];
    uint8_t  evt[16];
    uint16_t us;
    int      n   = 0;
    int      idx = -1;
    int      rc  = bt_link_of(handle, &idx);

    if (rc != TIKU_DRV_OK) return rc;
    if (octets < BT_LL_OCTETS_MIN || octets > BT_LL_OCTETS_MAX) {
        return TIKU_DRV_ERR_INVALID;
    }
    if ((bt_state.le_feat & LE_FEAT_DATA_LENGTH) == 0U) {
        return TIKU_DRV_ERR_NOT_PRESENT;
    }
    /* The time such a packet takes on the 1M PHY with its MIC: 14 octets
     * of framing besides the payload, 8 us each. */
    us = (uint16_t)((octets + 14U) * 8U);
    handle = bt_state.conns[idx].info.handle;
    p[0] = (uint8_t)(handle & 0xFFU);
    p[1] = (uint8_t)(handle >> 8);
    p[2] = (uint8_t)(octets & 0xFFU);
    p[3] = (uint8_t)(octets >> 8);
    p[4] = (uint8_t)(us & 0xFFU);
    p[5] = (uint8_t)(us >> 8);
    rc = bt_hci_cmd_response(HCI_OP_LE_SET_DATA_LENGTH, p, sizeof p,
                             evt, sizeof evt, &n);
    if (rc != TIKU_DRV_OK) return rc;
    return (n >= 7 && evt[6] == 0x00U) ? TIKU_DRV_OK : TIKU_DRV_ERR_INVALID;
}

/**
 * @brief Request 251-byte packets and a central's 247-byte ATT MTU.
 *        Read the initial PHY on extended profiles; request 2M for 1M links.
 */
static void bt_link_update(uint8_t i)
{
    uint16_t h = bt_state.conns[i].info.handle;

    if (bt_state.le_feat & LE_FEAT_DATA_LENGTH) {
        (void)tiku_bt_set_data_length(h, BT_LL_OCTETS_MAX);
    }
#if (TIKU_BT_EXTENDED + 0)
    if (bt_state.ext_commands) {
        uint8_t p[2] = {(uint8_t)h, (uint8_t)(h >> 8)};
        uint8_t evt[12];
        int n;
        if (bt_hci_cmd_response(HCI_OP_LE_READ_PHY, p, 2U, evt, sizeof evt,
                                 &n) == TIKU_DRV_OK && n >= 11 && evt[6] == 0U
            && evt[7] == p[0] && evt[8] == p[1]) {
            bt_state.conns[i].info.tx_phy = evt[9];
            bt_state.conns[i].info.rx_phy = evt[10];
        }
    }
#endif
    if ((bt_state.le_feat & LE_FEAT_2M_PHY)
#if (TIKU_BT_EXTENDED + 0)
        && (!bt_state.ext_commands
            || (bt_state.conns[i].info.tx_phy == TIKU_BT_PHY_1M
                && bt_state.conns[i].info.rx_phy == TIKU_BT_PHY_1M))
#endif
        ) {
        (void)tiku_bt_set_phy(h, TIKU_BT_PHY_2M);
    }
    if (bt_state.conns[i].info.role == 0U) {
        uint8_t req[3];
        req[0] = ATT_OP_EXCHANGE_MTU_REQ;
        req[1] = (uint8_t)(BT_ATT_MTU_MAX & 0xFFU);
        req[2] = (uint8_t)(BT_ATT_MTU_MAX >> 8);
        (void)bt_send_acl(h, L2CAP_CID_ATT, req, sizeof req);
    }
}

int tiku_bt_bench(uint32_t bytes, uint32_t *ms)
{
    const tiku_bt_char_t *c = &bt_demo_chars[0];
    uint8_t           buf[BT_ATT_MTU_MAX];
    uint32_t          sent = 0UL;
    tiku_clock_time_t t0;
    tiku_clock_time_t moved;
    uint16_t          k;

    if (ms != (uint32_t *)0) *ms = 0UL;
    if (bt_state.ready == 0U || !tiku_bt_subscribed(c)) {
        return TIKU_DRV_ERR_NOT_PRESENT;
    }
    for (k = 0U; k < (uint16_t)sizeof buf; ++k) buf[k] = (uint8_t)k;
    t0 = tiku_clock_time();
    moved = t0;
    while (sent < bytes) {
        uint16_t n = tiku_bt_notify_max();
        int      rc;

        if (n == 0U) return TIKU_DRV_ERR_IO;          /* the link went down */
        if ((uint32_t)n > bytes - sent) n = (uint16_t)(bytes - sent);
        rc = tiku_bt_notify_char(c, buf, n);
        if (rc == TIKU_DRV_OK) {
            sent += n;
            moved = tiku_clock_time();
            continue;
        }
        /* No controller buffer free: wait for one, two seconds at most. */
        if (rc != TIKU_BT_ERR_BUSY
            || (tiku_clock_time_t)(tiku_clock_time() - moved)
                   > (tiku_clock_time_t)(2U * TIKU_CLOCK_SECOND)) {
            return TIKU_DRV_ERR_IO;
        }
        tiku_watchdog_kick();
        bt_transport_wait(1U);
    }
    if (ms != (uint32_t *)0) {
        *ms = (uint32_t)(((uint32_t)(tiku_clock_time_t)(tiku_clock_time() - t0)
                          * 1000UL) / (uint32_t)TIKU_CLOCK_SECOND);
    }
    return TIKU_DRV_OK;
}
#endif

void tiku_bt_poll(void)
{
    /* Bound the per-tick drain: a busy room can produce dozens of
     * adverts per second; each tick caps at 8 packets so the runner
     * is not monopolised. The runner ticks at ~128 Hz so the
     * effective throughput is ~1024 packets/s -- well above what a
     * legacy LE radio can deliver. */
    if (bt_state.ready == 0U) return;
#if (TIKU_BT_EXTENDED + 0)
    if (bt_state.scan_fault) {
        if (tiku_bt_scan_stop() != TIKU_DRV_OK) return;
        TIKU_BT_PRINTF("bt: scan stopped: extended report capacity exceeded\n");
    }
#endif
    if (bt_state.scanning == 0U
        && !tiku_bt_is_advertising()
        && bt_state.connecting == 0U
        && !BT_PSYNC_ACTIVE
        && bt_any_connection() == 0) {
        /* Nothing on-air that could produce events. The empty-ring
         * recv() costs one bp_read32 (~30 us) plus the runner-loop
         * overhead -- skip entirely. */
        return;
    }
    {
        uint8_t i;
        for (i = 0U; i < 8U; ++i) {
            if (bt_rx_one() <= 0) break;
        }
    }
#if (TIKU_BT_LINK_UPDATE + 0)
    /* A new link's upgrades go out from here, outside any event handler
     * and any command's wait. */
    if (bt_rx_depth == 0U && !bt_waiting) {
        uint8_t i;
        for (i = 0U; i < TIKU_BT_CONN_MAX; ++i) {
            if (bt_state.conns[i].in_use && bt_state.conns[i].upd_due) {
                bt_state.conns[i].upd_due = 0U;
                bt_link_update(i);
            }
        }
    }
#endif
}

/*---------------------------------------------------------------------------*/
/* BT runner protothread                                                     */
/*---------------------------------------------------------------------------*/
/*
 * Replaces the old "tiku_bt_poll() inside WHD's runner" coupling.
 * Wake policy mirrors the WHD runner: a 1-tick wait while BT is
 * active (scan / advert / connection up), plain YIELD when idle.
 * The 1 s notification cadence is driven by a tiku_timer in EVENT
 * mode so tiku_clock_seconds() is not sampled 128x per second
 * just to detect a boundary crossing.
 */
TIKU_PROCESS_THREAD(tiku_bt_runner, ev, data)
{
    static struct tiku_timer rx_drain_timer;

    TIKU_PROCESS_BEGIN();

    (void)ev;
    (void)data;

    while (1) {
        /* Active = need to service the chip's BT2H ring on every
         * tick (scan delivers adverts, advert/conn delivers ACL).
         * Idle = nothing inbound is possible until shell or peer
         * flips state, so plain YIELD is the right power posture. */
        if (bt_state.ready
            && (bt_state.scanning
                || tiku_bt_is_advertising()
                || bt_state.connecting
                || BT_PSYNC_ACTIVE
                || bt_any_connection())) {
            PT_WAIT_UNTIL_TIMEOUT(process_pt, &rx_drain_timer, 0, 1U);
        } else {
            TIKU_PROCESS_WAIT_EVENT();
        }

        /* Drain pending events / ACL from the BT2H ring. Cheap
         * (one bp_read32) when nothing is queued. */
        tiku_bt_poll();
#if TIKU_BT_CONN_MAX > 1
        if (bt_state.ready && bt_state.adv_wanted && !bt_state.advertising &&
            !bt_state.connecting && tiku_bt_connection_count() < TIKU_BT_CONN_MAX)
            bt_readvertise();
#endif

#if (TIKU_BT_PRIVACY + 0)
#if (TIKU_BT_EXTENDED + 0)
        bt_extra_refresh(0U);
#endif
        /* An advert running past its private address's time starts again
         * from a new one. */
        if (bt_local.privacy && bt_state.rpa_live && bt_state.advertising
            && bt_state.adv_wanted && bt_state.adv_name_len > 0U
            && (uint32_t)(tiku_clock_seconds() - bt_state.rpa_at)
                   >= (uint32_t)bt_local.rpa_s) {
            bt_readvertise();
        }
#endif

        /* Connection-presence drives the periodic uptime push. Arm
         * the timer the first time an active link appears; stop
         * it the first time they are all gone. The CCCD-subscriber
         * check lives inside bt_demo_push_uptime / tiku_bt_notify, so
         * even an armed timer is harmless without a real client. */
        if (bt_any_connection()) {
            /* By expiry, not by its event: while a link is up the wait
             * above runs on the drain timer, and a demo-timer event that
             * lands in it is spent there. */
            if (bt_demo_notify_armed == 0U) {
                tiku_timer_set_event(&bt_demo_notify_timer,
                                     TIKU_CLOCK_SECOND);
                bt_demo_notify_armed = 1U;
            } else if (tiku_timer_expired(&bt_demo_notify_timer)) {
                bt_demo_push_uptime();
                tiku_timer_set_event(&bt_demo_notify_timer,
                                     TIKU_CLOCK_SECOND);
            }
        } else if (bt_demo_notify_armed) {
            tiku_timer_stop(&bt_demo_notify_timer);
            bt_demo_notify_armed = 0U;
        }
    }

    TIKU_PROCESS_END();
}

/*---------------------------------------------------------------------------*/
/* SMP bonding store                                                         */
/*---------------------------------------------------------------------------*/
/*
 * Fixed 48-byte records in durable memory, each tagged with a magic that
 * tells a stored bond from blank NVM; bt_bond_turn is the slot a full
 * store gives up next, so new peers replace the old ones in turn.
 */
static TIKU_DURABLE tiku_bt_bond_record_t bt_bond_nvm[TIKU_BT_BOND_MAX];
static TIKU_DURABLE uint8_t               bt_bond_turn;

/**
 * @brief The slot of the bond for the peer at @p addr (MSB-first) of type
 *        @p addr_type: by its address, or (TIKU_BT_PRIVACY) by the IRK that
 *        resolves the private address it is.
 * @return The slot, or -1
 */
static int bt_bond_lookup(uint8_t addr_type, const uint8_t addr[6])
{
    uint8_t slot;
    uint8_t k;

    for (slot = 0U; slot < TIKU_BT_BOND_MAX; ++slot) {
        const tiku_bt_bond_record_t *b = &bt_bond_nvm[slot];
        if (b->magic != TIKU_BT_BOND_MAGIC || b->peer_addr_type != addr_type) {
            continue;
        }
        for (k = 0U; k < 6U && b->peer_addr[k] == addr[k]; ++k) {
        }
        if (k == 6U) return (int)slot;
    }
#if (TIKU_BT_PRIVACY + 0)
    /* A resolvable private address: its two top bits are 01. */
    if (addr_type == 1U && (addr[0] & 0xC0U) == 0x40U) {
        for (slot = 0U; slot < TIKU_BT_BOND_MAX; ++slot) {
            const tiku_bt_bond_record_t *b = &bt_bond_nvm[slot];
            uint8_t h[3];
            if (b->magic != TIKU_BT_BOND_MAGIC
                || (b->flags & TIKU_BT_BOND_F_IRK) == 0UL) {
                continue;
            }
            if (bt_rpa_hash(b->irk, addr, h) == TIKU_DRV_OK
                && h[0] == addr[3] && h[1] == addr[4] && h[2] == addr[5]) {
                TIKU_BT_PRINTF("privacy: %02x:%02x:%02x:%02x:%02x:%02x is "
                               "bond slot %u\n", addr[0], addr[1], addr[2],
                               addr[3], addr[4], addr[5], (unsigned)slot);
                return (int)slot;
            }
        }
    }
#endif
    return -1;
}

int tiku_bt_peer_bond(uint8_t type, const uint8_t address[6])
{
    return address ? bt_bond_lookup(type, address) : -1;
}

/**
 * @brief Store @p rec: in the slot its peer holds, else an empty one, else
 *        the next slot in turn.  A peer found through its IRK keeps its
 *        identity address and IRK.
 *
 * @return The slot the record went to
 */
static uint8_t bt_bond_keep(const tiku_bt_bond_record_t *rec)
{
    tiku_bt_bond_record_t keep = *rec;
    const tiku_bt_bond_record_t *b;
    int     found = bt_bond_lookup(rec->peer_addr_type, rec->peer_addr);
    uint8_t slot;
    uint8_t k;

    if (found >= 0) {
        slot = (uint8_t)found;
    } else {
        for (slot = 0U; slot < TIKU_BT_BOND_MAX
                        && bt_bond_nvm[slot].magic == TIKU_BT_BOND_MAGIC;
             ++slot) {
        }
        if (slot == TIKU_BT_BOND_MAX) {
            uint16_t mpu_saved = tiku_mpu_unlock_nvm();
            slot = (uint8_t)(bt_bond_turn % TIKU_BT_BOND_MAX);
            bt_bond_turn = (uint8_t)((slot + 1U) % TIKU_BT_BOND_MAX);
            tiku_mpu_lock_nvm(mpu_saved);
        }
    }
    b = &bt_bond_nvm[slot];
#if (TIKU_BT_PRIVACY + 0)
    if (found >= 0 && (b->flags & TIKU_BT_BOND_F_IRK) != 0UL) {
        keep.peer_addr_type = b->peer_addr_type;
        for (k = 0U; k < 6U; ++k) keep.peer_addr[k] = b->peer_addr[k];
        for (k = 0U; k < 16U; ++k) keep.irk[k] = b->irk[k];
        keep.flags |= TIKU_BT_BOND_F_IRK;
    }
#endif
#if (TIKU_BT_SERVICE_CHANGED + 0)
    /* The same key stored again (a bonded peer encrypting anew) keeps its
     * Service Changed state; a new key is a new bond. */
    if (b->magic == TIKU_BT_BOND_MAGIC) {
        for (k = 0U; k < 16U && b->ltk[k] == rec->ltk[k]; ++k) {
        }
        if (k == 16U) {
            keep.flags = (keep.flags & 0xFFUL) | (b->flags & ~0xFFUL);
        }
    }
#endif
    (void)k;
    (void)tiku_bt_bond_save(slot, &keep);
    return slot;
}

int tiku_bt_bond_save(uint8_t slot, const tiku_bt_bond_record_t *rec)
{
    if (slot >= TIKU_BT_BOND_MAX || rec == (const tiku_bt_bond_record_t *)0) {
        return TIKU_DRV_ERR_INVALID;
    }
    {
        uint16_t mpu_saved = tiku_mpu_unlock_nvm();
        bt_bond_nvm[slot]       = *rec;
        bt_bond_nvm[slot].magic = TIKU_BT_BOND_MAGIC;
        tiku_mpu_lock_nvm(mpu_saved);
    }
    return TIKU_DRV_OK;
}

int tiku_bt_bond_load(uint8_t slot, tiku_bt_bond_record_t *out)
{
    uint8_t i;
    if (slot >= TIKU_BT_BOND_MAX || out == (tiku_bt_bond_record_t *)0) {
        return TIKU_DRV_ERR_INVALID;
    }
    if (bt_bond_nvm[slot].magic == TIKU_BT_BOND_MAGIC) {
        *out = bt_bond_nvm[slot];
    } else {
        /* Empty slot -- return a zeroed record with magic=0 so the
         * caller can distinguish "no bond" from "real bond" without
         * a separate is_present() probe. */
        uint8_t *p = (uint8_t *)out;
        for (i = 0U; i < (uint8_t)sizeof *out; ++i) p[i] = 0U;
    }
    return TIKU_DRV_OK;
}

int tiku_bt_bond_clear(uint8_t slot)
{
    if (slot >= TIKU_BT_BOND_MAX) return TIKU_DRV_ERR_INVALID;
    {
        uint16_t mpu_saved = tiku_mpu_unlock_nvm();
        uint8_t *p = (uint8_t *)&bt_bond_nvm[slot];
        uint8_t  i;
        for (i = 0U; i < (uint8_t)sizeof bt_bond_nvm[slot]; ++i) p[i] = 0U;
        tiku_mpu_lock_nvm(mpu_saved);
    }
    return TIKU_DRV_OK;
}

/**
 * @brief Find a bond record by peer addr (Phase 14 reconnect path)
 *
 * @param addr_type  0 public, 1 random
 * @param addr_le    6 bytes in LE wire order (matches HCI / SMP)
 * @param out        Destination record on hit
 * @return TIKU_DRV_OK on hit, TIKU_DRV_ERR_NOT_PRESENT on miss
 */
static int bt_bond_find_by_addr(uint8_t addr_type, const uint8_t addr_le[6],
                                tiku_bt_bond_record_t *out)
{
    uint8_t msb[6];
    uint8_t k;
    int     slot;

    for (k = 0U; k < 6U; ++k) msb[k] = addr_le[5U - k];
    slot = bt_bond_lookup(addr_type, msb);
    if (slot < 0) return TIKU_DRV_ERR_NOT_PRESENT;
    *out = bt_bond_nvm[slot];
    return TIKU_DRV_OK;
}

#if (TIKU_BT_SERVICE_CHANGED + 0) || (TIKU_BT_PRIVACY + 0)
/** @brief The bond slot of connection @p conn_idx's peer, or -1. */
static int bt_bond_slot_of(uint8_t conn_idx)
{
    const tiku_bt_connection_t *c = &bt_state.conns[conn_idx].info;
    return bt_bond_lookup(c->peer_addr_type, c->peer_addr);
}
#endif

#if (TIKU_BT_PRIVACY + 0)
/**
 * @brief Keep the identity a peer distributed in the bond its pairing on
 *        @p conn_idx made: its identity address (type @p id_type, LE wire
 *        order) and its IRK; another bond for the same identity is an older
 *        one and goes.
 */
static void bt_bond_identity(uint8_t conn_idx, uint8_t id_type,
                             const uint8_t id_le[6])
{
    tiku_bt_bond_record_t rec;
    int     slot = bt_bond_slot_of(conn_idx);
    uint8_t has_irk = 0U;
    uint8_t s, k;

    if (slot < 0) return;
    rec = bt_bond_nvm[slot];
    rec.peer_addr_type = (uint8_t)(id_type & 1U);
    for (k = 0U; k < 6U; ++k) rec.peer_addr[k] = id_le[5U - k];
    for (k = 0U; k < 16U; ++k) {
        rec.irk[k] = bt_state.smp[conn_idx].peer_irk[k];
        has_irk = (uint8_t)(has_irk | rec.irk[k]);
    }
    rec.flags = has_irk ? (rec.flags | TIKU_BT_BOND_F_IRK)
                        : (rec.flags & ~TIKU_BT_BOND_F_IRK);
    for (s = 0U; s < TIKU_BT_BOND_MAX; ++s) {
        const tiku_bt_bond_record_t *b = &bt_bond_nvm[s];
        if ((int)s == slot || b->magic != TIKU_BT_BOND_MAGIC
            || b->peer_addr_type != rec.peer_addr_type) {
            continue;
        }
        for (k = 0U; k < 6U && b->peer_addr[k] == rec.peer_addr[k]; ++k) {
        }
        if (k == 6U) (void)tiku_bt_bond_clear(s);
    }
    (void)tiku_bt_bond_save((uint8_t)slot, &rec);
    TIKU_BT_PRINTF("p14.smp: peer identity %02x:%02x:%02x:%02x:%02x:%02x "
                   "%s in slot %u\n", rec.peer_addr[0], rec.peer_addr[1],
                   rec.peer_addr[2], rec.peer_addr[3], rec.peer_addr[4],
                   rec.peer_addr[5], has_irk ? "and its IRK kept"
                                             : "kept (no IRK)",
                   (unsigned)slot);
}
#endif

#if (TIKU_BT_SERVICE_CHANGED + 0)
/*---------------------------------------------------------------------------*/
/* Service Changed                                                           */
/*---------------------------------------------------------------------------*/

/**
 * @brief A 16-bit digest of the attribute layout a client discovers: each
 *        attribute's handle and type, and the values of the service and
 *        characteristic declarations (CRC-16/CCITT).  The Device Name's
 *        value is left out: it follows the advertised name.
 */
static uint16_t bt_gatt_digest(void)
{
    uint16_t crc = 0xFFFFU;
    uint8_t  n = bt_att_snapshot(bt_att_table), i, j, len, b;

    for (i = 0U; i < n; ++i) {
        const bt_att_entry_t *e = &bt_att_table[i];
        uint8_t head[4];
        const uint8_t *p;

        head[0] = (uint8_t)e->handle;
        head[1] = (uint8_t)(e->handle >> 8);
        head[2] = (uint8_t)e->uuid;
        head[3] = (uint8_t)(e->uuid >> 8);
        for (j = 0U; j < 3U; ++j) {
            if (j == 0U) {
                p = head; len = 4U;
            } else if (j == 1U) {
                p = e->uuid128; len = (p != (const uint8_t *)0) ? 16U : 0U;
            } else {
                p = e->value;
                len = (e->uuid == UUID_PRIMARY_SERVICE ||
                       e->uuid == UUID_CHARACTERISTIC) ? e->value_len : 0U;
            }
            for (b = 0U; b < len; ++b) {
                uint8_t bit;
                crc ^= (uint16_t)((uint16_t)p[b] << 8);
                for (bit = 0U; bit < 8U; ++bit) {
                    crc = (crc & 0x8000U) ? (uint16_t)((crc << 1) ^ 0x1021U)
                                          : (uint16_t)(crc << 1);
                }
            }
        }
    }
    return crc;
}

/**
 * @brief Keep, in the bond of an encrypted link (or one encrypting again),
 *        whether its peer wants Service Changed and the layout it has seen.
 */
static void bt_sc_remember(uint8_t conn_idx)
{
    tiku_bt_bond_record_t rec;
    uint32_t flags;
    int slot;

    if (bt_state.smp[conn_idx].state != SMP_ENCRYPTED &&
        bt_state.smp[conn_idx].state != SMP_ENCRYPTING) {
        return;
    }
    slot = bt_bond_slot_of(conn_idx);
    if (slot < 0) return;
    rec = bt_bond_nvm[slot];
    /* Its own bits only: the AuthReq and the IRK flag stay. */
    flags = rec.flags & ~(BT_BOND_F_SC | (0xFFFFUL << BT_BOND_DIGEST_POS));
    if (bt_state.conns[conn_idx].sc_cccd & 0x0002U) {
        /* An unconfirmed indication leaves the layout the peer last saw. */
        uint32_t digest = (bt_state.conns[conn_idx].sc_waiting &&
                           (rec.flags & BT_BOND_F_SC))
                              ? (rec.flags >> BT_BOND_DIGEST_POS)
                              : (uint32_t)bt_gatt_digest();
        flags |= BT_BOND_F_SC | (digest << BT_BOND_DIGEST_POS);
    }
    if (flags != rec.flags) {
        rec.flags = flags;
        (void)tiku_bt_bond_save((uint8_t)slot, &rec);
    }
}

/** @brief Indicate Service Changed, the whole range, to a peer that asked;
 *         one at a time until it confirms. */
static void bt_sc_indicate(uint8_t conn_idx)
{
    uint8_t pdu[7];
    uint8_t k;

    if (!(bt_state.conns[conn_idx].sc_cccd & 0x0002U) ||
        bt_state.conns[conn_idx].sc_waiting) {
        return;
    }
    pdu[0] = ATT_OP_HANDLE_VALUE_IND;
    pdu[1] = (uint8_t)BT_SC_VALUE_HANDLE;
    pdu[2] = (uint8_t)(BT_SC_VALUE_HANDLE >> 8);
    for (k = 0U; k < 4U; ++k) pdu[3U + k] = att_val_svc_changed[k];
    if (bt_send_acl(bt_state.conns[conn_idx].info.handle, L2CAP_CID_ATT,
                    pdu, sizeof pdu) == TIKU_DRV_OK) {
        bt_state.conns[conn_idx].sc_waiting = 1U;
        TIKU_BT_PRINTF("p12: Service Changed indicated\n");
    }
}

/** @brief The peer confirmed the indication: the layout it saw is now the
 *         one its bond records. */
static void bt_sc_confirmed(uint8_t conn_idx)
{
    if (!bt_state.conns[conn_idx].sc_waiting) return;
    bt_state.conns[conn_idx].sc_waiting = 0U;
    TIKU_BT_PRINTF("p12: Service Changed confirmed\n");
    bt_sc_remember(conn_idx);
}

/**
 * @brief On a bonded link's encryption: a peer that asked for Service
 *        Changed has its CCCD back, and hears of a layout that differs from
 *        the one its bond records.  A peer that subscribed before its first
 *        encryption, as macOS does, has that kept in its new bond.
 */
static void bt_sc_on_encrypted(uint8_t conn_idx)
{
    int slot = bt_bond_slot_of(conn_idx);
    uint32_t flags;

    if (slot < 0) return;
    flags = bt_bond_nvm[slot].flags;
    if (!(flags & BT_BOND_F_SC)) {
        bt_sc_remember(conn_idx);
        return;
    }
    bt_state.conns[conn_idx].sc_cccd |= 0x0002U;
    if ((uint16_t)(flags >> BT_BOND_DIGEST_POS) != bt_gatt_digest()) {
        bt_sc_indicate(conn_idx);
    }
}
#endif /* TIKU_BT_SERVICE_CHANGED */
