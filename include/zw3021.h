/*
 * Public request API for the HLK-ZW3021 fingerprint sensor driver.
 * Callers (e.g. behavior drivers) queue a request and return immediately;
 * the driver's worker thread powers the sensor and runs it.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

enum zw3021_request_type {
    ZW3021_REQ_ENROLL,
    ZW3021_REQ_DELETE,
    ZW3021_REQ_CLEAR,
    ZW3021_REQ_READ_ENROLLED,
    ZW3021_REQ_DELETE_BOTH,
};

struct zw3021_match {
    const char *state;
    uint16_t id;
    uint32_t sequence;
};

struct zw3021_status {
    uint32_t sequence;
    uint16_t id;
    enum zw3021_request_type type;
    bool busy;
    int result;
    uint8_t stage;
    uint8_t confirm;
    bool storage_error;
    uint8_t captured;
    uint8_t total;
    int finger;
    struct zw3021_match match;
};

/* A sequence identifies one accepted request, even across concurrent clients. */
int zw3021_submit(enum zw3021_request_type type, uint16_t id, uint32_t *sequence);
struct zw3021_status zw3021_get_status(void);

/* Serialize RPC output edits against template changes. */
bool zw3021_begin_edit(void);
void zw3021_end_edit(void);

/* Returns 0 if queued, -EBUSY if a request is already pending/running. */
int zw3021_request_enroll(uint16_t id);
int zw3021_request_delete(uint16_t id);
int zw3021_request_clear(void);

/* Queues a PS_ReadIndexTable(page 0) query, covering fingerprint template
 * IDs 0-255. Returns 0 if queued, -EBUSY if a request is already
 * pending/running. Poll zw3021_is_busy() and then call
 * zw3021_get_enrolled() once it clears. */
int zw3021_request_read_enrolled(void);

/* Tracks queued and running management requests. */
bool zw3021_is_busy(void);

/* True without a BLE RPC client, or after UART-safe parameters are negotiated. */
bool zw3021_ble_rpc_sensor_ready(void);

/* Returns -EAGAIN while a management request runs, before the first successful
 * refresh, or after a failed mutation/refresh. Successful mutations update a
 * previously valid bitmap. */
int zw3021_get_enrolled(uint16_t id, bool *has_template);
