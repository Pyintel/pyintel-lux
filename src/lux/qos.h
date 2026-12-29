/**
 * Pyintel Lux — Zero-Heap Delivery Mode (QoS) & ACK_RETRY Engine
 *
 * Provides three delivery semantics:
 *   - LUX_QOS_FIRE_FORGET (0): Single best-effort emit; no tracking.
 *   - LUX_QOS_ACK_RETRY   (1): Tracked in a fixed-size static in-flight table;
 *                              retries on timeout via injected `now_ms` until
 *                              a matching ACK arrives or `max_retries` is
 *                              exhausted, invoking completion callback.
 *   - LUX_QOS_STREAM      (2): Single unacked streaming emit; no tracking.
 *
 * ACK Wire Payload (7 bytes, explicit little-endian):
 *   [0..1] magic       ('L', 'A' = 0x4C, 0x41)
 *   [2..3] target_peer (uint16_t LE, original sender being acknowledged)
 *   [4..5] seq_num     (uint16_t LE, sequence number being acknowledged)
 *   [6]    status      (uint8_t, lux_qos_ack_status_t)
 *
 * Portable C/C++17 API without Arduino.h or heap allocation.
 */

#ifndef LUX_QOS_H
#define LUX_QOS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "lux.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── Capacity, Timing & ACK Wire Constants ──────────────────────────── */
#define LUX_QOS_MAX_INFLIGHT        8u
#define LUX_QOS_MAX_FRAME_SIZE      256u
#define LUX_QOS_DEFAULT_RETRY_MS    250u
#define LUX_QOS_DEFAULT_MAX_RETRIES 3u

#define LUX_QOS_ACK_MAGIC_0         0x4Cu  /* 'L' */
#define LUX_QOS_ACK_MAGIC_1         0x41u  /* 'A' */
#define LUX_QOS_ACK_PAYLOAD_SIZE    7u

/* ── QoS & Completion Enums ─────────────────────────────────────────── */
typedef enum {
    LUX_QOS_FIRE_FORGET = 0,
    LUX_QOS_ACK_RETRY   = 1,
    LUX_QOS_STREAM      = 2
} lux_qos_t;

typedef enum {
    LUX_QOS_RESULT_OK        = 0,
    LUX_QOS_RESULT_EXHAUSTED = 1,
    LUX_QOS_RESULT_CANCELLED = 2
} lux_qos_result_t;

typedef enum {
    LUX_QOS_ACK_STATUS_OK = 0
} lux_qos_ack_status_t;

/* ── ACK Wire Payload Struct ────────────────────────────────────────── */
typedef struct {
    uint16_t target_peer; /* Original sender being acknowledged */
    uint16_t seq_num;     /* Sequence number being acknowledged */
    uint8_t  status;      /* lux_qos_ack_status_t               */
} lux_qos_ack_t;

/* ── Callbacks ──────────────────────────────────────────────────────── */

/**
 * Emits a frame over the chosen bearer. Called immediately on lux_qos_send()
 * and on each retry for LUX_QOS_ACK_RETRY.
 * Returns true if the bearer accepted the frame, false otherwise.
 */
typedef bool (*lux_qos_emit_fn)(uint16_t dst_peer,
                                uint16_t seq_num,
                                lux_qos_t qos,
                                const uint8_t *frame,
                                size_t frame_len,
                                void *user_ctx);

/**
 * Invoked when a tracked LUX_QOS_ACK_RETRY entry finishes (ACK received,
 * retries exhausted, or explicitly cancelled).
 * `attempts` is the total number of emit calls performed (1 + retries sent).
 */
typedef void (*lux_qos_complete_fn)(uint16_t dst_peer,
                                    uint16_t seq_num,
                                    lux_qos_result_t result,
                                    uint8_t attempts,
                                    void *user_ctx);

/* ── Policy Config, Slot & Manager Context ──────────────────────────── */
typedef struct {
    uint32_t retry_interval_ms; /* Time between retransmission attempts */
    uint8_t  max_retries;       /* Retries after initial TX (total TX = 1 + max_retries) */
} lux_qos_config_t;

typedef struct {
    bool     in_use;
    uint16_t dst_peer;
    uint16_t seq_num;
    uint8_t  retries_used;
    uint8_t  attempts;
    uint32_t last_tx_ms;
    uint16_t frame_len;
    uint8_t  frame[LUX_QOS_MAX_FRAME_SIZE];
} lux_qos_slot_t;

typedef struct {
    lux_qos_config_t    config;
    lux_qos_emit_fn     emit_fn;
    void               *emit_ctx;
    lux_qos_complete_fn complete_fn;
    void               *complete_ctx;
    uint32_t            tx_acked;
    uint32_t            tx_exhausted;
    uint32_t            tx_retries;
    uint32_t            stale_acks;
    lux_qos_slot_t      slots[LUX_QOS_MAX_INFLIGHT];
} lux_qos_mgr_t;

/* ── Public C API ───────────────────────────────────────────────────── */

/** Return default ACK_RETRY policy configuration. */
lux_qos_config_t lux_qos_default_config(void);

/**
 * Initialize a QoS manager with optional config (nullptr uses defaults),
 * required emit callback, and optional completion callback.
 */
void lux_qos_init(lux_qos_mgr_t *mgr,
                  const lux_qos_config_t *cfg,
                  lux_qos_emit_fn emit_fn,
                  void *emit_ctx,
                  lux_qos_complete_fn complete_fn,
                  void *complete_ctx);

/** Update retry interval and max retry count at runtime. */
void lux_qos_set_config(lux_qos_mgr_t *mgr, const lux_qos_config_t *cfg);

/**
 * Serialize an ACK struct into LUX_QOS_ACK_PAYLOAD_SIZE (7) LE wire bytes.
 * Returns LUX_QOS_ACK_PAYLOAD_SIZE on success, or 0 on invalid arguments.
 */
size_t lux_qos_serialize_ack(const lux_qos_ack_t *ack,
                             uint8_t *out_buf,
                             size_t out_cap);

/**
 * Parse and validate a 7-byte LE ACK wire payload.
 * Returns true if magic and length are valid.
 */
bool lux_qos_parse_ack(const uint8_t *in_buf,
                       size_t in_len,
                       lux_qos_ack_t *out_ack);

/**
 * Queue and emit a frame under the requested QoS mode.
 *   - FIRE_FORGET / STREAM: calls emit_fn once; returns LUX_OK or LUX_ERR_TRANSPORT.
 *   - ACK_RETRY: stores a copy in a free in-flight slot and emits immediately
 *     (attempt 1, retries_used = 0). Returns LUX_ERR_OVERFLOW if table is full,
 *     frame exceeds LUX_QOS_MAX_FRAME_SIZE, or `(dst_peer, seq_num)` is already
 *     in flight.
 */
lux_status_t lux_qos_send(lux_qos_mgr_t *mgr,
                          uint16_t dst_peer,
                          uint16_t seq_num,
                          lux_qos_t qos,
                          const uint8_t *frame,
                          size_t frame_len,
                          uint32_t now_ms);

/**
 * Advance retry timers at `now_ms`.
 * Retries overdue entries while `retries_used < max_retries`; otherwise clears
 * the slot and invokes `complete_fn(..., LUX_QOS_RESULT_EXHAUSTED, attempts, ...)`.
 */
void lux_qos_tick(lux_qos_mgr_t *mgr, uint32_t now_ms);

/**
 * Process a parsed ACK received from `from_peer`.
 * Matches an active slot with `(dst_peer == from_peer && seq_num == ack->seq_num)`.
 * If matched, frees slot, invokes `complete_fn(..., LUX_QOS_RESULT_OK, ...)`,
 * and returns true. Unmatched/stale ACKs increment `stale_acks` and return false.
 */
bool lux_qos_on_ack(lux_qos_mgr_t *mgr,
                    uint16_t from_peer,
                    const lux_qos_ack_t *ack);

/** Parse a raw 7-byte wire ACK payload and pass it to lux_qos_on_ack(). */
bool lux_qos_on_ack_payload(lux_qos_mgr_t *mgr,
                            uint16_t from_peer,
                            const uint8_t *payload,
                            size_t payload_len);

/**
 * Cancel an active in-flight ACK_RETRY entry.
 * Invokes `complete_fn(..., LUX_QOS_RESULT_CANCELLED, attempts, ...)` if found.
 * Returns true if an entry was cancelled.
 */
bool lux_qos_cancel(lux_qos_mgr_t *mgr, uint16_t dst_peer, uint16_t seq_num);

/** Return number of active in-flight ACK_RETRY entries. */
uint8_t lux_qos_inflight_count(const lux_qos_mgr_t *mgr);

/** Human-readable name for a QoS mode. */
const char *lux_qos_name(lux_qos_t qos);

#ifdef __cplusplus
}
#endif

#endif /* LUX_QOS_H */
