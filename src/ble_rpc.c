/*
 * Standalone BLE GATT transport for the JSON RPC command dispatch in
 * src/rpc_commands.c, letting a browser (Web Bluetooth) configure the
 * sensor without a USB cable and without depending on ZMK Studio or the
 * split link to the central half.
 *
 * This is a second, independent BLE connection/advertising set on top of
 * whatever ZMK's own split link (peripheral.c) is doing -- that file is
 * untouched. ZMK's peripheral.c only does directed advertising to the
 * already-known central, which a browser could never discover; this file
 * runs its own undirected, connectable extended-advertising set
 * (CONFIG_BT_EXT_ADV_MAX_ADV_SET must be >= 2) so a browser can find and
 * connect to this board as a second, unrelated peer.
 *
 * Protocol is identical to serial_rpc.c's (see rpc_commands.c): flat JSON
 * lines, brace-balance framed. The GATT service/characteristic UUIDs here
 * are our own, unrelated to ZMK Studio's.
 *
 * Security: both characteristics require an encrypted connection
 * (BT_GATT_PERM_*_ENCRYPT), forcing BLE pairing/bonding before any RPC
 * command works -- consistent with rpc_commands.c's write-only design:
 * the goal is that nobody can read or write a fingerprint's output string
 * without first pairing with the physical device.
 */

#include "zw3021.h"
#include "zw3021_rpc_commands.h"

#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#if defined(CONFIG_ZW3021_BLE_RPC_ACTIVE_PROFILE)
#include <zmk/ble.h>
#include <zmk/events/ble_active_profile_changed.h>
#endif
#include <zephyr/sys/ring_buffer.h>

LOG_MODULE_REGISTER(zw3021_ble_rpc, CONFIG_ZMK_LOG_LEVEL);

/* Randomly generated, unrelated to ZMK Studio's UUIDs. */
#define ZW3021_BLE_SERVICE_UUID                                                                  \
    BT_UUID_128_ENCODE(0x3dbb63ed, 0xa039, 0x44dd, 0xa1ed, 0xac9710c5c8c8)
#define ZW3021_BLE_REQUEST_CHRC_UUID                                                              \
    BT_UUID_128_ENCODE(0xe893459f, 0x555a, 0x40e3, 0x9247, 0x08ffa74bc37d)
#define ZW3021_BLE_RESPONSE_CHRC_UUID                                                             \
    BT_UUID_128_ENCODE(0xa11fbda1, 0x5857, 0x4073, 0xa78d, 0x1597c55edb0e)

#define ZW3021_BLE_LINE_MAX 176
#define ZW3021_BLE_TX_RINGBUF_LEN 1024
/* One notification chunk. Larger responses (notably get_slots) remain
 * newline-framed in the ring and are emitted over several notifications. */
#define ZW3021_BLE_TX_CHUNK_MAX 224
/* Discard a partial request if no byte has arrived for this long (the BLE
 * counterpart of serial_rpc.c's stale-partial discard -- without it, a
 * request that never finished poisoned the brace/string framing state for
 * every request after it, until the browser disconnected). Must comfortably
 * exceed one BLE connection interval (~1s here) plus write-retry backoff,
 * since one request's chunked GATT writes legitimately arrive that far
 * apart. */
#define ZW3021_BLE_RX_STALE_MS 5000

struct rpc_request {
    uint32_t generation;
    char line[ZW3021_BLE_LINE_MAX];
};
/* Only ATT RX touches incoming. Only the RPC worker touches processing. */
static struct rpc_request incoming, processing;
static uint16_t rx_pos;
static int rx_brace_depth;
static bool rx_in_string;
static bool rx_escape_next;
static bool rx_discard;
static int64_t rx_last_byte_time;

/* Completed request lines are handed off to the processing thread through a
 * small queue -- not a single shared buffer + semaphore, which a second
 * request completing before the thread had consumed the first could
 * silently overwrite. */
K_MSGQ_DEFINE(zw3021_ble_rpc_msgq, sizeof(struct rpc_request), 2, 4);

static struct bt_conn *ble_rpc_conn;
static struct bt_le_ext_adv *ble_rpc_adv;

RING_BUF_DECLARE(tx_ring_buf, ZW3021_BLE_TX_RINGBUF_LEN);
static struct k_spinlock tx_state_lock;
static uint32_t tx_connection_generation;
static struct k_work_q zw3021_ble_tx_wq;
#if defined(CONFIG_ZW3021_BLE_RPC_ACTIVE_PROFILE)
/* The advertising connection need not be the host that writes the RPC. */
static struct bt_conn *adv_peer;

static bool active_peer(struct bt_conn *conn) {
    return !zmk_ble_active_profile_is_open() &&
           bt_addr_le_cmp(bt_conn_get_dst(conn), zmk_ble_active_profile_addr()) == 0 &&
           bt_conn_get_security(conn) >= BT_SECURITY_L2;
}
#else
static bool ble_rpc_conn_params_ready;
#endif

/* Only touched by tx_work_handler, which runs exclusively on the dedicated
 * tx work queue below -- effectively single-threaded. */
static uint8_t tx_chunk[ZW3021_BLE_TX_CHUNK_MAX];

static uint16_t notify_size_for_conn(struct bt_conn *conn) {
    /* A notification payload is capped by the negotiated ATT MTU minus its
     * 3-byte header -- NOT by the link-layer data length
     * (bt_conn_info.le.data_len->tx_max_len), which is negotiated
     * independently and can exceed the MTU (e.g. DLE 251 vs an ATT MTU of
     * ~185 on macOS). Chunks sized off the LL value made
     * bt_gatt_notify_cb() fail with -EMSGSIZE whenever more than one
     * response was queued at once, silently dropping part of the response
     * stream. */
    uint16_t mtu = conn ? bt_gatt_get_mtu(conn) : 0;
    uint16_t size = (mtu > 23) ? (mtu - 3) : 20;
    return MIN(size, sizeof(tx_chunk));
}

static void tx_work_handler(struct k_work *work) {
    ARG_UNUSED(work);

    for (;;) {
        struct bt_conn *conn = NULL;
        uint32_t generation;

        k_spinlock_key_t key = k_spin_lock(&tx_state_lock);
        if (ble_rpc_conn) {
            conn = bt_conn_ref(ble_rpc_conn);
        }
        generation = tx_connection_generation;
        k_spin_unlock(&tx_state_lock, key);

        if (!conn) {
            return;
        }

        uint16_t chunk_size = notify_size_for_conn(conn);
        key = k_spin_lock(&tx_state_lock);
        bool current_connection =
            ble_rpc_conn == conn && tx_connection_generation == generation;
        uint32_t got =
            current_connection ? ring_buf_peek(&tx_ring_buf, tx_chunk, chunk_size) : 0;
        k_spin_unlock(&tx_state_lock, key);
        if (got == 0) {
            bt_conn_unref(conn);
            return;
        }

        struct bt_gatt_notify_params params = {0};
        static struct bt_uuid_128 resp_uuid = BT_UUID_INIT_128(ZW3021_BLE_RESPONSE_CHRC_UUID);
        params.uuid = &resp_uuid.uuid;
        params.data = tx_chunk;
        params.len = got;

        int attempts = 5;
        int err;
        do {
#if defined(CONFIG_ZW3021_BLE_RPC_ACTIVE_PROFILE)
            key = k_spin_lock(&tx_state_lock);
            current_connection = ble_rpc_conn == conn && generation == tx_connection_generation;
            k_spin_unlock(&tx_state_lock, key);
            if (!current_connection || !active_peer(conn)) {
                err = -ENOTCONN;
                break;
            }
#endif
            err = bt_gatt_notify_cb(conn, &params);
            if (err == 0 || err == -ENOTCONN) {
                break;
            }
            k_sleep(K_MSEC(20));
        } while (attempts-- > 0);

        if (err) {
            bt_conn_unref(conn);
            if (err != -ENOTCONN) {
                LOG_WRN("zw3021: BLE RPC notify deferred: %d", err);
                k_work_reschedule_for_queue(&zw3021_ble_tx_wq,
                                            k_work_delayable_from_work(work), K_MSEC(100));
            }
            return;
        }

        /* Remove bytes only after the stack has accepted the notification.
         * If a disconnect/reconnect reset the ring while notify was in
         * progress, the generation mismatch prevents us from consuming bytes
         * belonging to the new connection. */
        key = k_spin_lock(&tx_state_lock);
        bool same_connection =
            ble_rpc_conn == conn && tx_connection_generation == generation;
        if (same_connection) {
            ring_buf_get(&tx_ring_buf, NULL, got);
        }
        bool more = same_connection && ring_buf_size_get(&tx_ring_buf) > 0;
        k_spin_unlock(&tx_state_lock, key);
        bt_conn_unref(conn);

        if (!more) {
            return;
        }
    }
}

static K_WORK_DELAYABLE_DEFINE(tx_work, tx_work_handler);

/* Dedicated work queue: tx_work_handler k_sleep()s while retrying congested
 * notifies (up to ~120ms per chunk), which must not stall the shared system
 * work queue that ZMK itself and Zephyr's BT host run deferred work on. */
static K_THREAD_STACK_DEFINE(zw3021_ble_tx_wq_stack, 1024);

static void transmit(uint32_t generation, const char *data, size_t len) {
    /* All-or-nothing put, serialized across the two producer contexts (the
     * RPC processing thread, and framing errors sent from BT RX context):
     * a partial or interleaved put would corrupt the newline framing of
     * every response after it, while dropping a whole line only times out
     * the one command it belonged to. */
    k_spinlock_key_t key = k_spin_lock(&tx_state_lock);
    bool connected = ble_rpc_conn != NULL && generation == tx_connection_generation;
    bool fits = connected && ring_buf_space_get(&tx_ring_buf) >= len;
    if (fits) {
        ring_buf_put(&tx_ring_buf, (const uint8_t *)data, len);
    }
    k_spin_unlock(&tx_state_lock, key);

    if (!fits) {
        if (connected) {
            LOG_WRN("zw3021: BLE RPC tx ring full, dropping response");
        }
        return;
    }
    k_work_reschedule_for_queue(&zw3021_ble_tx_wq, &tx_work, K_NO_WAIT);
}

static void send_reply(const char *data, size_t len) {
    transmit(processing.generation, data, len);
}

static void send_framing_error(const char *data, size_t len) {
    transmit(incoming.generation, data, len);
}

static void rx_reset(void) {
    rx_pos = 0;
    rx_brace_depth = 0;
    rx_in_string = false;
    rx_escape_next = false;
}

static void feed_byte(uint8_t b) {
    int64_t now = k_uptime_get();
    if ((rx_pos > 0 || rx_discard) && (now - rx_last_byte_time) > ZW3021_BLE_RX_STALE_MS) {
        if (rx_pos > 0) {
            LOG_WRN("zw3021: BLE RPC: discarding stale partial message");
        }
        rx_reset();
        rx_discard = false;
    }
    rx_last_byte_time = now;

    if (rx_discard) {
        /* Discarding the tail of an over-long message. Resyncing on a
         * quote/brace inside that tail would poison rx_in_string /
         * rx_brace_depth for everything after it; the browser client ends
         * every request with '\n', so that's where the bad message
         * reliably ends and clean framing can resume. (A non-newline
         * client is still recovered by the stale timeout above.) */
        if (b == '\n') {
            rx_discard = false;
        }
        return;
    }

    if (rx_pos == 0 && (b == '\n' || b == '\r' || b == ' ')) {
        return;
    }

    if (rx_pos >= sizeof(incoming.line) - 1) {
        rx_reset();
        rx_discard = true;
        zw3021_rpc_send_framing_error("line too long", send_framing_error);
        return;
    }

    incoming.line[rx_pos++] = (char)b;

    if (rx_escape_next) {
        rx_escape_next = false;
    } else if (rx_in_string && b == '\\') {
        rx_escape_next = true;
    } else if (b == '"') {
        rx_in_string = !rx_in_string;
    } else if (!rx_in_string && b == '{') {
        rx_brace_depth++;
    } else if (!rx_in_string && b == '}' && rx_brace_depth > 0) {
        rx_brace_depth--;
        if (rx_brace_depth == 0) {
            incoming.line[rx_pos] = '\0';
            /* Hand off to the processing thread rather than blocking the
             * BT RX context (matches ZMK Studio's own rpc.c pattern). */
            if (k_msgq_put(&zw3021_ble_rpc_msgq, &incoming, K_NO_WAIT) != 0) {
                LOG_WRN("zw3021: BLE RPC request queue full, dropping request");
                zw3021_rpc_send_framing_error("busy", send_framing_error);
            }
            rx_pos = 0;
        }
    }
}

static ssize_t on_request_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                                 const void *buf, uint16_t len, uint16_t offset, uint8_t flags) {
#if defined(CONFIG_ZW3021_BLE_RPC_ACTIVE_PROFILE)
    if (!active_peer(conn)) {
        return BT_GATT_ERR(BT_ATT_ERR_AUTHORIZATION);
    }
#endif
    k_spinlock_key_t key = k_spin_lock(&tx_state_lock);
#if defined(CONFIG_ZW3021_BLE_RPC_ACTIVE_PROFILE)
    if (!ble_rpc_conn && bt_addr_le_cmp(bt_conn_get_dst(conn), zmk_ble_active_profile_addr()) == 0) {
        ble_rpc_conn = bt_conn_ref(conn);
        tx_connection_generation++;
        ring_buf_reset(&tx_ring_buf);
    }
#endif
    if (ble_rpc_conn != conn) {
        k_spin_unlock(&tx_state_lock, key);
        return BT_GATT_ERR(BT_ATT_ERR_AUTHORIZATION);
    }
    uint32_t generation = tx_connection_generation;
    k_spin_unlock(&tx_state_lock, key);
    if (incoming.generation != generation) {
        rx_reset();
        rx_discard = false;
        incoming.generation = generation;
    }
    ARG_UNUSED(attr);
    ARG_UNUSED(offset);
    ARG_UNUSED(flags);

    const uint8_t *bytes = buf;
    for (uint16_t i = 0; i < len; i++) {
        feed_byte(bytes[i]);
    }
    return len;
}

static void on_response_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value) {
    ARG_UNUSED(attr);
    LOG_DBG("zw3021: BLE RPC notifications %s", value == BT_GATT_CCC_NOTIFY ? "enabled" : "disabled");
}

BT_GATT_SERVICE_DEFINE(zw3021_rpc_svc, BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_128(ZW3021_BLE_SERVICE_UUID)),
                        BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(ZW3021_BLE_REQUEST_CHRC_UUID),
                                                BT_GATT_CHRC_WRITE, BT_GATT_PERM_WRITE_ENCRYPT, NULL,
                                                on_request_write, NULL),
                        BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(ZW3021_BLE_RESPONSE_CHRC_UUID),
                                                BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE, NULL, NULL,
                                                NULL),
                        BT_GATT_CCC(on_response_ccc_changed,
                                    BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT));

static void rpc_processing_thread(void *p1, void *p2, void *p3) {
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    for (;;) {
        k_msgq_get(&zw3021_ble_rpc_msgq, &processing, K_FOREVER);
        k_spinlock_key_t key = k_spin_lock(&tx_state_lock);
        struct bt_conn *peer = ble_rpc_conn && processing.generation == tx_connection_generation
                                   ? bt_conn_ref(ble_rpc_conn) : NULL;
        k_spin_unlock(&tx_state_lock, key);
        if (!peer) {
            continue;
        }
#if defined(CONFIG_ZW3021_BLE_RPC_ACTIVE_PROFILE)
        if (!active_peer(peer)) {
            bt_conn_unref(peer);
            continue;
        }
#endif
        zw3021_rpc_process_line(processing.line, send_reply);
        bt_conn_unref(peer);
    }
}

K_THREAD_DEFINE(zw3021_ble_rpc_tid, 2560, rpc_processing_thread, NULL, NULL, NULL, 10, 0, 0);

static int start_advertising(void);

/* Right after a disconnect, bt_le_ext_adv_start() has been observed to
 * fail transiently (-ENOMEM on real hardware) -- the Bluetooth stack
 * needs a moment to reclaim the just-closed connection's resources
 * before it can start advertising again. Retry with capped exponential
 * backoff rather than giving up (which would require a power cycle to
 * reconnect at all). */
#define BLE_RPC_ADV_RETRY_INITIAL_DELAY_MS 500
#define BLE_RPC_ADV_RETRY_MAX_DELAY_MS 5000

static uint32_t adv_retry_delay_ms = BLE_RPC_ADV_RETRY_INITIAL_DELAY_MS;

static void start_adv_work_handler(struct k_work *work) {
    ARG_UNUSED(work);
    int err = start_advertising();
    if (err) {
        LOG_WRN("zw3021: BLE RPC advertising start failed (%d), retrying in %u ms", err,
                adv_retry_delay_ms);
        struct k_work_delayable *dwork = k_work_delayable_from_work(work);
        k_work_schedule(dwork, K_MSEC(adv_retry_delay_ms));
        adv_retry_delay_ms = MIN(adv_retry_delay_ms * 2, BLE_RPC_ADV_RETRY_MAX_DELAY_MS);
    } else {
        adv_retry_delay_ms = BLE_RPC_ADV_RETRY_INITIAL_DELAY_MS;
    }
}

static K_WORK_DELAYABLE_DEFINE(start_adv_work, start_adv_work_handler);

static void schedule_advertising_start(uint32_t delay_ms) {
    k_work_schedule(&start_adv_work, K_MSEC(delay_ms));
}

#if defined(CONFIG_ZW3021_BLE_RPC_ACTIVE_PROFILE)
static void on_ext_adv_connected(struct bt_le_ext_adv *adv, struct bt_le_ext_adv_connected_info *info) {
    ARG_UNUSED(adv);
    k_spinlock_key_t key = k_spin_lock(&tx_state_lock);
    adv_peer = info->conn;
    k_spin_unlock(&tx_state_lock, key);
}
#else
/* Default BLE connection parameters service a connection event every
 * 30-50ms with zero peripheral latency -- i.e. the radio needs
 * high-priority interrupt time roughly 20-30 times per second for the
 * entire lifetime of the connection, not just while data is flowing.
 * Confirmed on real hardware: this alone (no notifications/polling
 * needed) was enough to make the ZW3021's PS_HandShake response never
 * arrive, even with its own receive timeout raised to a full second.
 * Lengthening just the interval (below) fixed that.
 *
 * Peripheral latency was initially set to 4 (letting the peripheral
 * skip up to 4 connection events) on top of the longer interval, but
 * that was a mistake for this protocol: it lets the peripheral sleep
 * through several intervals at a time, so our own request/response
 * round trip can end up waiting up to (1 + latency) * interval before
 * either side notices the other has something to send -- confirmed on
 * real hardware: enroll_start reached the firmware and started
 * enrollment successfully, but its RPC acknowledgement arrived too late
 * for the browser's 10s command timeout. Latency 0 keeps every
 * connection event serviced immediately, so this doesn't happen; the
 * longer interval alone is what protects the sensor's UART timing.
 * Supervision timeout must exceed (1 + latency) * interval_max * 2
 * (spec-mandated slack included below).
 */
#define BLE_RPC_CONN_INTERVAL_MIN 400 /* 500ms (units of 1.25ms) */
#define BLE_RPC_CONN_INTERVAL_MAX 800 /* 1000ms */
#define BLE_RPC_CONN_LATENCY 0
#define BLE_RPC_CONN_TIMEOUT 400 /* 4000ms (units of 10ms) */

static void on_ext_adv_connected(struct bt_le_ext_adv *adv, struct bt_le_ext_adv_connected_info *info) {
    ARG_UNUSED(adv);
    struct bt_conn *new_conn = bt_conn_ref(info->conn);
    struct bt_conn *old_conn;

    k_spinlock_key_t key = k_spin_lock(&tx_state_lock);
    old_conn = ble_rpc_conn;
    ble_rpc_conn = new_conn;
    tx_connection_generation++;
    ring_buf_reset(&tx_ring_buf);
    ble_rpc_conn_params_ready = false;
    k_spin_unlock(&tx_state_lock, key);
    if (old_conn) {
        bt_conn_unref(old_conn);
    }

    LOG_INF("zw3021: BLE RPC client connected");

    int err = bt_conn_le_param_update(
        info->conn, BT_LE_CONN_PARAM(BLE_RPC_CONN_INTERVAL_MIN, BLE_RPC_CONN_INTERVAL_MAX,
                                    BLE_RPC_CONN_LATENCY, BLE_RPC_CONN_TIMEOUT));
    if (err) {
        LOG_WRN("zw3021: BLE RPC connection param update request failed: %d", err);
    }
}

#endif

static struct bt_le_ext_adv_cb ext_adv_cb = {
    .connected = on_ext_adv_connected,
};

#if defined(CONFIG_ZW3021_BLE_RPC_ACTIVE_PROFILE)
/* BT_SEL can leave the previous HID link connected. Release only its RPC
 * ownership, not the physical link or advertising connection. */
static int rpc_profile_changed(const zmk_event_t *event) {
    ARG_UNUSED(event);
    struct bt_conn *old = NULL;
    k_spinlock_key_t key = k_spin_lock(&tx_state_lock);
    if (ble_rpc_conn && (zmk_ble_active_profile_is_open() ||
        bt_addr_le_cmp(bt_conn_get_dst(ble_rpc_conn), zmk_ble_active_profile_addr()) != 0)) {
        old = ble_rpc_conn;
        ble_rpc_conn = NULL;
        tx_connection_generation++;
        ring_buf_reset(&tx_ring_buf);
    }
    k_spin_unlock(&tx_state_lock, key);
    if (old) {
        bt_conn_unref(old);
    }
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(zw3021_rpc_profile, rpc_profile_changed);
ZMK_SUBSCRIPTION(zw3021_rpc_profile, zmk_ble_active_profile_changed);
#endif

static void on_disconnected(struct bt_conn *conn, uint8_t reason) {
    ARG_UNUSED(reason);
    struct bt_conn *old_conn = NULL;

    k_spinlock_key_t key = k_spin_lock(&tx_state_lock);
#if defined(CONFIG_ZW3021_BLE_RPC_ACTIVE_PROFILE)
    bool restart = conn == adv_peer;
    if (restart) {
        adv_peer = NULL;
    }
#else
    bool restart = conn == ble_rpc_conn;
#endif
    if (conn == ble_rpc_conn) {
        old_conn = ble_rpc_conn;
        ble_rpc_conn = NULL;
        tx_connection_generation++;
        ring_buf_reset(&tx_ring_buf);
    }
    k_spin_unlock(&tx_state_lock, key);

    if (restart) {
        schedule_advertising_start(BLE_RPC_ADV_RETRY_INITIAL_DELAY_MS);
    }
    if (!old_conn) {
        return;
    }
    LOG_INF("zw3021: BLE RPC client disconnected");
    bt_conn_unref(old_conn);
    /* Stale queued requests are rejected by generation, including on reconnect. */
}

#if !defined(CONFIG_ZW3021_BLE_RPC_ACTIVE_PROFILE)
/* bt_conn_le_param_update() above is just a request --
 * the central can ignore or partially honor it. Log what was actually
 * negotiated so real hardware testing can confirm whether the longer
 * interval requested in on_ext_adv_connected() actually took effect. */
static void on_le_param_updated(struct bt_conn *conn, uint16_t interval, uint16_t latency,
                                 uint16_t timeout) {
    k_spinlock_key_t key = k_spin_lock(&tx_state_lock);
    bool current = conn == ble_rpc_conn;
    if (current) {
        ble_rpc_conn_params_ready = interval >= BLE_RPC_CONN_INTERVAL_MIN && latency == BLE_RPC_CONN_LATENCY;
    }
    k_spin_unlock(&tx_state_lock, key);
    if (!current) {
        return;
    }
    LOG_INF("zw3021: BLE RPC conn params updated: interval=%u (%u ms) latency=%u timeout=%u (%u ms)",
            interval, interval * 5 / 4, latency, timeout, timeout * 10);
}

#endif

BT_CONN_CB_DEFINE(zw3021_ble_rpc_conn_cb) = {
    .disconnected = on_disconnected,
#if !defined(CONFIG_ZW3021_BLE_RPC_ACTIVE_PROFILE)
    .le_param_updated = on_le_param_updated,
#endif
};

bool zw3021_ble_rpc_sensor_ready(void) {
#if defined(CONFIG_ZW3021_BLE_RPC_ACTIVE_PROFILE)
    /* HID mode deliberately keeps the host's low-latency interval. */
    return true;
#else
    k_spinlock_key_t key = k_spin_lock(&tx_state_lock);
    bool ready = ble_rpc_conn == NULL || ble_rpc_conn_params_ready;
    k_spin_unlock(&tx_state_lock, key);
    return ready;
#endif
}

/* No device-name field here: FLAGS (3 bytes) + a 128-bit service UUID
 * (18 bytes) already use most of the legacy 31-byte advertising payload
 * budget, and Web Bluetooth clients match by service UUID (see
 * docs/index.html), not by name. */
static const struct bt_data ad[] = {
    BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
    BT_DATA_BYTES(BT_DATA_UUID128_ALL, ZW3021_BLE_SERVICE_UUID),
};

static int start_advertising(void) {
    if (!ble_rpc_adv) {
        /* Plain BT_LE_ADV_CONN (no BT_LE_ADV_OPT_USE_NAME): the explicit
         * ad[] below already uses most of the legacy 31-byte advertising
         * payload budget, and clients match by service UUID, not name. */
        int err = bt_le_ext_adv_create(BT_LE_ADV_CONN, &ext_adv_cb, &ble_rpc_adv);
        if (err) {
            LOG_ERR("zw3021: failed to create BLE RPC advertising set: %d", err);
            return err;
        }
    }

    int err = bt_le_ext_adv_set_data(ble_rpc_adv, ad, ARRAY_SIZE(ad), NULL, 0);
    if (err) {
        LOG_ERR("zw3021: failed to set BLE RPC advertising data: %d", err);
        return err;
    }

    err = bt_le_ext_adv_start(ble_rpc_adv, NULL);
    if (err) {
        LOG_ERR("zw3021: failed to start BLE RPC advertising: %d", err);
        return err;
    }

    LOG_INF("zw3021: BLE RPC advertising started");
    return 0;
}

/* bt_le_ext_adv_create() fails with -EAGAIN if called before the BT
 * identity address is ready, which only happens once settings_load() has
 * run (main.c calls it after all SYS_INIT hooks, including this one, have
 * already executed) -- confirmed on real hardware: "No ID address. App
 * must call settings_load()" logged immediately before this failure.
 * ZMK's own zmk_peripheral_ble_init() (src/split/bluetooth/peripheral.c)
 * hits the same ordering problem and solves it the same way: register a
 * settings handler whose h_commit callback -- called once, after
 * settings_load() finishes loading everything -- does the actual
 * BT setup instead of doing it directly at SYS_INIT time.
 */
#if IS_ENABLED(CONFIG_SETTINGS)

static int ble_rpc_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                                 void *cb_arg) {
    ARG_UNUSED(name);
    ARG_UNUSED(len);
    ARG_UNUSED(read_cb);
    ARG_UNUSED(cb_arg);
    return 0;
}

static int ble_rpc_settings_commit(void) {
    schedule_advertising_start(0);
    return 0;
}

static struct settings_handler zw3021_ble_rpc_settings_handler = {
    .name = "zw3021_ble_rpc",
    .h_set = ble_rpc_settings_set,
    .h_commit = ble_rpc_settings_commit,
};
#endif

static int zw3021_ble_rpc_init(void) {
    k_work_queue_start(&zw3021_ble_tx_wq, zw3021_ble_tx_wq_stack,
                       K_THREAD_STACK_SIZEOF(zw3021_ble_tx_wq_stack), 10, NULL);
#if IS_ENABLED(CONFIG_SETTINGS)
    return settings_register(&zw3021_ble_rpc_settings_handler);
#else
    schedule_advertising_start(0);
    return 0;
#endif
}

SYS_INIT(zw3021_ble_rpc_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
