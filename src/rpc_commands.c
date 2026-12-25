/*
 * Transport-agnostic JSON RPC command dispatch for managing
 * per-fingerprint-ID output strings (see include/zw3021_storage.h) and
 * triggering enrollment, without ever writing the actual secret strings
 * to git. Shared by src/serial_rpc.c (USB CDC-ACM) and src/ble_rpc.c
 * (standalone BLE GATT service) -- both just frame incoming bytes into
 * complete JSON lines and call zw3021_rpc_process_line(), which sends its
 * response back out via the tx callback the caller provides. Deliberately
 * not a full JSON parser: request/response fields are flat (no nesting),
 * found by simple substring search, matching zmk-module-Fingerprint's
 * serial_rpc.c design.
 *
 * Request:  {"cmd":"<name>","req_id":<int>,"finger_id":<int>,"value":"<str>","enter":<bool>}
 * Response: {"ok":true,"req_id":<int>,"data":{...}}
 *        or {"ok":false,"req_id":<int>,"message":"..."}
 *
 * Supported cmd values: ping, get_status, get_fingers, get_finger,
 * update_finger, delete_finger, set_finger_enter, set_finger_name,
 * enroll_start, enroll_status, delete_template, refresh_enroll_map,
 * get_enrolled.
 *
 * delete_finger vs delete_template: delete_finger only clears the NVS
 * output string/enter flag (the fingerprint template is untouched).
 * delete_template runs PS_DeleteChar on the sensor itself, permanently
 * removing the enrolled fingerprint at that ID -- irreversible, and
 * queued through the same busy/one-at-a-time mechanism as enroll_start.
 * delete_output also removes the output after template deletion succeeds.
 * enroll_start requires confirm_replace because enrollment revokes old output.
 *
 * WRITE-ONLY BY DESIGN: get_finger never returns the stored output
 * string, only whether one exists (data.has_value) and the "send enter"
 * flag (data.enter). Neither this USB console nor the BLE GATT service
 * has any authentication beyond BLE's own pairing/encryption (see
 * ble_rpc.c) -- echoing the raw value back would let anyone who can
 * reach either console read out every stored secret without ever
 * triggering a fingerprint match, defeating the point of gating it
 * behind one. update_finger/set_finger_enter can still write blind.
 * data.name (the slot's display label, set via set_finger_name) is NOT
 * a secret and IS returned as-is -- it's just a UI label for the slot,
 * never typed out, and independent of whatever output string is stored
 * there (delete_finger clears the string/enter flag but not the name).
 */

#include "zw3021.h"
#include "zw3021_rpc_commands.h"
#include "zw3021_storage.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(zw3021_rpc_commands, CONFIG_ZMK_LOG_LEVEL);

/* Enrollment IDs are only bounded by ZW3021's own template capacity
 * (100 per the datasheet); this is just how far get_fingers scans.
 */
#define ZW3021_RPC_SCAN_MAX_ID 100
#define ZW3021_RPC_RESPONSE_MAX 224
#define ZW3021_STATUS_RESPONSE_MAX 352
#define ZW3021_RPC_UI_SLOT_COUNT 5
#define ZW3021_RPC_SLOTS_RESPONSE_MAX 896

/* ===== Minimal JSON helpers (flat objects only, no nesting) ===== */

/* Returns 0 on success, -1 if the key is missing, and 1 if a value was
 * present but didn't fit in out (i.e. the closing quote was never reached).
 * Callers treat 1 as a distinct "too long" error: silently storing a
 * truncated prefix of e.g. a password would be worse than rejecting it. */
static int json_find_string(const char *json, const char *key, char *out, size_t out_size) {
    char search[32];
    snprintf(search, sizeof(search), "\"%s\":\"", key);

    const char *p = strstr(json, search);
    if (!p) {
        return -1;
    }
    p += strlen(search);

    size_t i = 0;
    while (*p && *p != '"' && i < out_size - 1) {
        if (*p == '\\' && *(p + 1)) {
            p++;
        }
        out[i++] = *p++;
    }
    out[i] = '\0';
    return (*p == '"') ? 0 : 1;
}

static int json_find_int(const char *json, const char *key, int def) {
    char search[32];
    snprintf(search, sizeof(search), "\"%s\":", key);

    const char *p = strstr(json, search);
    if (!p) {
        return def;
    }
    p += strlen(search);
    while (*p == ' ') {
        p++;
    }
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        return atoi(p);
    }
    return def;
}

/* Escapes '"' and '\' for safe embedding inside a JSON string literal in a
 * response we build ourselves (needed once a stored value -- the display
 * name -- can contain arbitrary UTF-8 text instead of only known-safe
 * primitives like booleans/integers). Drops raw control characters rather
 * than \u-escaping them: they're not meaningful in a display label anyway.
 * Truncates safely if it would overflow out_size (never emits a dangling
 * escape or writes past the buffer).
 */
static void json_escape(const char *src, char *out, size_t out_size) {
    size_t o = 0;
    for (const char *p = src; *p != '\0' && o + 1 < out_size; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            if (o + 2 >= out_size) {
                break;
            }
            out[o++] = '\\';
            out[o++] = (char)c;
        } else if (c < 0x20) {
            continue;
        } else {
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
}

static bool json_find_bool(const char *json, const char *key, bool def) {
    char search[32];
    snprintf(search, sizeof(search), "\"%s\":", key);

    const char *p = strstr(json, search);
    if (!p) {
        return def;
    }
    p += strlen(search);
    while (*p == ' ') {
        p++;
    }
    if (strncmp(p, "true", 4) == 0) {
        return true;
    }
    if (strncmp(p, "false", 5) == 0) {
        return false;
    }
    return def;
}

/* ===== Response senders ===== */

/* Response buffers are stack-local, not a shared static: requests are
 * processed concurrently on the serial RPC thread and the BLE RPC thread
 * when both transports are in use (USB cable plugged in while a browser is
 * connected over Bluetooth), and a shared buffer let the two transports
 * corrupt each other's responses. */

static void rpc_send_ok(int req_id, const char *data_json, zw3021_rpc_tx_fn tx) {
    char buf[ZW3021_RPC_RESPONSE_MAX];
    int pos = snprintf(buf, sizeof(buf), "{\"ok\":true,\"req_id\":%d,\"data\":%s}\n",
                        req_id, data_json ? data_json : "{}");
    if (pos > 0 && (size_t)pos < sizeof(buf)) {
        tx(buf, (size_t)pos);
    }
}

static void rpc_send_error(int req_id, const char *message, zw3021_rpc_tx_fn tx) {
    char buf[ZW3021_RPC_RESPONSE_MAX];
    int pos = snprintf(buf, sizeof(buf), "{\"ok\":false,\"req_id\":%d,\"message\":\"%s\"}\n",
                        req_id, message);
    if (pos > 0 && (size_t)pos < sizeof(buf)) {
        tx(buf, (size_t)pos);
    }
}

/* ===== Command handlers ===== */

static void cmd_ping(const char *line, int req_id, zw3021_rpc_tx_fn tx) {
    ARG_UNUSED(line);
    rpc_send_ok(req_id, "{\"pong\":true,\"operations\":true}", tx);
}

static void cmd_get_status(const char *line, int req_id, zw3021_rpc_tx_fn tx) {
    ARG_UNUSED(line);
    struct zw3021_status state = zw3021_get_status();
    /* Format in one buffer to keep the serial RPC thread's stack bounded. */
    char response[ZW3021_STATUS_RESPONSE_MAX];
    const char *finger = state.finger < 0 ? "null" : (state.finger ? "true" : "false");
    int len = snprintf(response, sizeof(response),
                       "{\"ok\":true,\"req_id\":%d,\"data\":"
                       "{\"busy\":%s,\"ble_ready\":%s,\"sequence\":%u,\"finger_id\":%u,\"result\":%d,"
                       "\"stage\":%u,\"confirm\":%u,\"storage_error\":%s,\"timeout\":%s,"
                       "\"finger\":%s,\"captured\":%u,\"total\":%u,"
                       "\"match\":\"%s\",\"match_id\":%u,\"match_seq\":%u}}\n",
                       req_id, state.busy ? "true" : "false",
                       zw3021_ble_rpc_sensor_ready() ? "true" : "false",
                       (unsigned int)state.sequence, state.id,
                       state.result, state.stage, state.confirm, state.storage_error ? "true" : "false",
                       state.result == -ETIMEDOUT ? "true" : "false", finger, state.captured,
                       state.total, state.match.state, state.match.id, (unsigned int)state.match.sequence);
    if (len < 0 || (size_t)len >= sizeof(response)) {
        rpc_send_error(req_id, "status overflow", tx);
        return;
    }
    tx(response, (size_t)len);
}

static void cmd_get_fingers(const char *line, int req_id, zw3021_rpc_tx_fn tx) {
    ARG_UNUSED(line);
    char data[ZW3021_RPC_RESPONSE_MAX - 32];
    int pos = snprintf(data, sizeof(data), "{\"ids\":[");
    bool first = true;
    char scratch[ZW3021_STORAGE_MAX_LEN + 1];

    for (int id = 1; id <= ZW3021_RPC_SCAN_MAX_ID && (size_t)pos < sizeof(data) - 8; id++) {
        if (zw3021_storage_get((uint16_t)id, scratch, sizeof(scratch)) == 0) {
            pos += snprintf(data + pos, sizeof(data) - pos, "%s%d", first ? "" : ",", id);
            first = false;
        }
    }
    snprintf(data + pos, sizeof(data) - pos, "]}");
    rpc_send_ok(req_id, data, tx);
}

struct slot_output {
    bool has_value;
    bool enter;
    char name[ZW3021_STORAGE_NAME_MAX_LEN + 1];
};

static bool read_output(uint16_t id, struct slot_output *slot) {
    char value[ZW3021_STORAGE_MAX_LEN + 1];
    int ret = zw3021_storage_get(id, value, sizeof(value));
    if ((ret && ret != -ENOENT) || zw3021_storage_get_enter(id, &slot->enter)) {
        return false;
    }
    slot->has_value = ret == 0;
    slot->name[0] = 0;
    ret = zw3021_storage_get_name(id, slot->name, sizeof(slot->name));
    return ret == 0 || ret == -ENOENT;
}

static void cmd_get_finger(const char *line, int req_id, zw3021_rpc_tx_fn tx) {
    int id = json_find_int(line, "finger_id", -1);
    if (id <= 0 || id > 255) {
        rpc_send_error(req_id, "missing or invalid finger_id", tx);
        return;
    }

    /* Deliberately does not return the stored value itself -- see the
     * WRITE-ONLY BY DESIGN note at the top of this file. The display name
     * is not a secret, so it's returned as-is (escaped for JSON safety). */
    struct slot_output slot;
    if (!read_output(id, &slot)) {
        rpc_send_error(req_id, "storage read failed", tx);
        return;
    }
    char name_esc[ZW3021_STORAGE_NAME_MAX_LEN * 2 + 1];
    json_escape(slot.name, name_esc, sizeof(name_esc));

    char data[ZW3021_RPC_RESPONSE_MAX - 32];
    snprintf(data, sizeof(data), "{\"finger_id\":%d,\"has_value\":%s,\"enter\":%s,\"name\":\"%s\"}", id,
             slot.has_value ? "true" : "false", slot.enter ? "true" : "false", name_esc);
    rpc_send_ok(req_id, data, tx);
}

static void cmd_get_slots(const char *line, int req_id, zw3021_rpc_tx_fn tx) {
    ARG_UNUSED(line);
    char buf[ZW3021_RPC_SLOTS_RESPONSE_MAX];
    int pos =
        snprintf(buf, sizeof(buf), "{\"ok\":true,\"req_id\":%d,\"data\":{\"s\":[", req_id);

    for (int id = 1; id <= ZW3021_RPC_UI_SLOT_COUNT; id++) {
        struct slot_output slot;
        if (!read_output(id, &slot)) {
            rpc_send_error(req_id, "storage read failed", tx);
            return;
        }
        char name_esc[ZW3021_STORAGE_NAME_MAX_LEN * 2 + 1];
        json_escape(slot.name, name_esc, sizeof(name_esc));

        bool has_template = false;
        bool template_valid = zw3021_get_enrolled((uint16_t)id, &has_template) == 0;
        int written = snprintf(
            buf + pos, sizeof(buf) - (size_t)pos, "%s[%d,%d,%d,\"%s\",%d,%d]",
            id == 1 ? "" : ",", id, slot.has_value ? 1 : 0, slot.enter ? 1 : 0, name_esc,
            template_valid ? 1 : 0, (template_valid && has_template) ? 1 : 0);
        if (written < 0 || (size_t)written >= sizeof(buf) - (size_t)pos) {
            rpc_send_error(req_id, "slot response too large", tx);
            return;
        }
        pos += written;
    }

    int written = snprintf(buf + pos, sizeof(buf) - (size_t)pos, "]}}\n");
    if (written > 0 && (size_t)written < sizeof(buf) - (size_t)pos) {
        tx(buf, (size_t)(pos + written));
    } else {
        rpc_send_error(req_id, "slot response too large", tx);
    }
}

static void cmd_set_finger_name(const char *line, int req_id, zw3021_rpc_tx_fn tx) {
    int id = json_find_int(line, "finger_id", -1);
    char name[ZW3021_STORAGE_NAME_MAX_LEN + 1];

    if (id <= 0 || id > 255) {
        rpc_send_error(req_id, "missing or invalid finger_id", tx);
        return;
    }
    int nret = json_find_string(line, "name", name, sizeof(name));
    if (nret < 0) {
        rpc_send_error(req_id, "missing name", tx);
        return;
    }
    /* Distinct error for over-long input: the storage layer would reject it
     * anyway, but as a generic "storage write failed". */
    if (nret > 0 || strlen(name) >= ZW3021_STORAGE_NAME_MAX_LEN) {
        rpc_send_error(req_id, "name too long (max 47 bytes)", tx);
        return;
    }

    int ret = zw3021_storage_set_name((uint16_t)id, name);
    if (ret != 0) {
        rpc_send_error(req_id, "storage write failed", tx);
        return;
    }
    rpc_send_ok(req_id, NULL, tx);
}

static void cmd_set_finger_enter(const char *line, int req_id, zw3021_rpc_tx_fn tx) {
    int id = json_find_int(line, "finger_id", -1);
    if (id <= 0 || id > 255) {
        rpc_send_error(req_id, "missing or invalid finger_id", tx);
        return;
    }
    bool enable = json_find_bool(line, "enter", false);

    int ret = zw3021_storage_set_enter((uint16_t)id, enable);
    if (ret != 0) {
        rpc_send_error(req_id, "storage write failed", tx);
        return;
    }
    rpc_send_ok(req_id, NULL, tx);
}

static void cmd_update_finger(const char *line, int req_id, zw3021_rpc_tx_fn tx) {
    int id = json_find_int(line, "finger_id", -1);
    char value[ZW3021_STORAGE_MAX_LEN + 1];

    if (id <= 0 || id > 255) {
        rpc_send_error(req_id, "missing or invalid finger_id", tx);
        return;
    }
    int vret = json_find_string(line, "value", value, sizeof(value));
    if (vret < 0) {
        rpc_send_error(req_id, "missing value", tx);
        return;
    }
    /* Distinct error for over-long input: the storage layer would reject it
     * anyway, but as a generic "storage write failed". */
    if (vret > 0 || strlen(value) >= ZW3021_STORAGE_MAX_LEN) {
        rpc_send_error(req_id, "value too long (max 31 chars)", tx);
        return;
    }

    if (value[strspn(value, "0123456789abcdefghijklmnopqrstuvwxyz"
                           "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()-_=+.,")] != '\0') {
        rpc_send_error(req_id, "unsupported output character", tx);
        return;
    }
    int ret = zw3021_storage_set((uint16_t)id, value);
    if (ret != 0) {
        rpc_send_error(req_id, "storage write failed", tx);
        return;
    }
    rpc_send_ok(req_id, NULL, tx);
}

static void cmd_delete_finger(const char *line, int req_id, zw3021_rpc_tx_fn tx) {
    int id = json_find_int(line, "finger_id", -1);
    if (id <= 0 || id > 255) {
        rpc_send_error(req_id, "missing or invalid finger_id", tx);
        return;
    }

    /* Also clears id's "send enter" flag (zw3021_storage_delete). */
    if (zw3021_storage_delete((uint16_t)id) != 0) {
        rpc_send_error(req_id, "storage delete failed", tx);
        return;
    }
    rpc_send_ok(req_id, NULL, tx);
}

static void submit_request(enum zw3021_request_type type, uint16_t id, int req_id,
                           zw3021_rpc_tx_fn tx) {
    uint32_t sequence;
    int ret = zw3021_submit(type, id, &sequence);
    if (ret != 0) {
        rpc_send_error(req_id, ret == -EBUSY ? "busy" : "sensor unavailable", tx);
        return;
    }
    char data[32];
    snprintf(data, sizeof(data), "{\"sequence\":%u}", (unsigned int)sequence);
    rpc_send_ok(req_id, data, tx);
}

static void cmd_refresh_enroll_map(const char *line, int req_id, zw3021_rpc_tx_fn tx) {
    ARG_UNUSED(line);
    submit_request(ZW3021_REQ_READ_ENROLLED, 0, req_id, tx);
}

static void cmd_get_enrolled(const char *line, int req_id, zw3021_rpc_tx_fn tx) {
    int id = json_find_int(line, "finger_id", -1);
    if (id <= 0 || id > 255) {
        rpc_send_error(req_id, "missing or invalid finger_id", tx);
        return;
    }

    bool has_template = false;
    /* Successful mutations update the cache; failed operations invalidate it. */
    bool valid = zw3021_get_enrolled((uint16_t)id, &has_template) == 0;

    char data[ZW3021_RPC_RESPONSE_MAX - 32];
    snprintf(data, sizeof(data), "{\"finger_id\":%d,\"valid\":%s,\"has_template\":%s}", id,
             valid ? "true" : "false", (valid && has_template) ? "true" : "false");
    rpc_send_ok(req_id, data, tx);
}

static void cmd_delete_template(const char *line, int req_id, zw3021_rpc_tx_fn tx) {
    int id = json_find_int(line, "finger_id", -1);
    if (id <= 0 || id > 255) {
        rpc_send_error(req_id, "missing or invalid finger_id", tx);
        return;
    }

    bool both = json_find_bool(line, "delete_output", false);
    submit_request(both ? ZW3021_REQ_DELETE_BOTH : ZW3021_REQ_DELETE, id, req_id, tx);
}

static void cmd_enroll_start(const char *line, int req_id, zw3021_rpc_tx_fn tx) {
    int id = json_find_int(line, "finger_id", -1);
    if (id <= 0 || id > 255) {
        rpc_send_error(req_id, "missing or invalid finger_id", tx);
        return;
    }
    if (!json_find_bool(line, "confirm_replace", false)) {
        rpc_send_error(req_id, "confirm_replace required", tx);
        return;
    }
    submit_request(ZW3021_REQ_ENROLL, id, req_id, tx);
}

struct rpc_command {
    const char *name;
    void (*handler)(const char *line, int req_id, zw3021_rpc_tx_fn tx);
    bool edits_output;
};

static const struct rpc_command rpc_commands[] = {
    {"ping", cmd_ping},
    {"get_status", cmd_get_status},
    {"get_fingers", cmd_get_fingers},
    {"get_finger", cmd_get_finger},
    {"get_slots", cmd_get_slots},
    {"update_finger", cmd_update_finger, true},
    {"delete_finger", cmd_delete_finger, true},
    {"set_finger_enter", cmd_set_finger_enter, true},
    {"set_finger_name", cmd_set_finger_name},
    {"delete_template", cmd_delete_template},
    {"enroll_start", cmd_enroll_start},
    {"enroll_status", cmd_get_status},
    {"refresh_enroll_map", cmd_refresh_enroll_map},
    {"get_enrolled", cmd_get_enrolled},
};

void zw3021_rpc_send_framing_error(const char *message, zw3021_rpc_tx_fn tx) {
    rpc_send_error(-1, message, tx);
}

void zw3021_rpc_process_line(const char *line, zw3021_rpc_tx_fn tx) {
    char cmd[24];
    if (json_find_string(line, "cmd", cmd, sizeof(cmd)) != 0) {
        rpc_send_error(-1, "missing cmd field", tx);
        return;
    }

    int req_id = json_find_int(line, "req_id", -1);

    for (size_t i = 0; i < ARRAY_SIZE(rpc_commands); i++) {
        if (strcmp(cmd, rpc_commands[i].name) == 0) {
            if (rpc_commands[i].edits_output && !zw3021_begin_edit()) {
                rpc_send_error(req_id, "busy", tx);
                return;
            }
            rpc_commands[i].handler(line, req_id, tx);
            if (rpc_commands[i].edits_output) {
                zw3021_end_edit();
            }
            return;
        }
    }

    rpc_send_error(req_id, "unknown command", tx);
}
