/**
 * Pyintel Lux — Unified Zero-Heap Mesh Fragmentation & Reassembly Engine
 *
 * Bearer-agnostic fragmentation layer adapting to per-bearer payload MTUs
 * (e.g., 240B ESP-NOW/nRF, 128B LoRa, 20B BLE) with fixed-size static
 * reassembly slots, out-of-order reassembly, duplicate idempotency,
 * deterministic timeout expiry via injected `now_ms`, and strict bounds checks.
 *
 * Wire header (6 bytes, explicit little-endian):
 *   [0..1] msg_id    (uint16_t LE)
 *   [2]    frag_idx  (uint8_t,  0 .. frag_cnt - 1)
 *   [3]    frag_cnt  (uint8_t,  1 .. LUX_FRAG_MAX_FRAGS)
 *   [4..5] data_len  (uint16_t LE, chunk payload bytes following header)
 *
 * Portable C/C++17 API without Arduino.h or heap allocation.
 */

#ifndef LUX_FRAG_H
#define LUX_FRAG_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Wire & Capacity Constants ──────────────────────────────────────── */
#define LUX_FRAG_HEADER_SIZE        6u
#define LUX_FRAG_MAX_MSG_SIZE       256u
#define LUX_FRAG_MAX_FRAGS          32u   /* Fits in uint32_t received_mask */
#define LUX_FRAG_REASSEMBLY_SLOTS   4u
#define LUX_FRAG_DEFAULT_TIMEOUT_MS 5000u

/* Reference per-bearer payload MTUs (including 6B fragment header) */
#define LUX_FRAG_MTU_ESPNOW         240u  /* 234B chunk max */
#define LUX_FRAG_MTU_NRF            240u  /* 234B chunk max */
#define LUX_FRAG_MTU_LORA           128u  /* 122B chunk max */
#define LUX_FRAG_MTU_BLE            20u   /*  14B chunk max */

/* ── Header & Reassembly Types ──────────────────────────────────────── */
typedef struct {
    uint16_t msg_id;    /* Message identifier (scoped per sender)         */
    uint8_t  frag_idx;  /* 0-based fragment index [0 .. frag_cnt - 1]     */
    uint8_t  frag_cnt;  /* Total fragment count   [1 .. LUX_FRAG_MAX_FRAGS] */
    uint16_t data_len;  /* Payload bytes immediately following header     */
} lux_frag_header_t;

typedef enum {
    LUX_FRAG_REASM_INVALID    = -1,
    LUX_FRAG_REASM_INCOMPLETE =  0,
    LUX_FRAG_REASM_COMPLETE   =  1,
    LUX_FRAG_REASM_DUPLICATE  =  2
} lux_frag_reasm_status_t;

typedef struct {
    bool     active;
    bool     complete;
    bool     has_last_frag;
    uint16_t sender_id;
    uint16_t msg_id;
    uint8_t  frag_cnt;
    uint16_t chunk_size;
    uint16_t total_len;
    uint32_t received_mask;
    uint32_t last_update_ms;
    uint8_t  buf[LUX_FRAG_MAX_MSG_SIZE];
} lux_frag_slot_t;

typedef struct {
    uint32_t        timeout_ms;
    lux_frag_slot_t slots[LUX_FRAG_REASSEMBLY_SLOTS];
} lux_frag_reassembler_t;

/* ── Wire Header Codec (Explicit Little-Endian) ─────────────────────── */

/**
 * Serialize a fragment header into 6 little-endian wire bytes.
 * Returns LUX_FRAG_HEADER_SIZE (6) on success, or 0 on invalid arguments.
 */
size_t lux_frag_serialize_header(const lux_frag_header_t *hdr,
                                 uint8_t *out_buf,
                                 size_t out_cap);

/**
 * Parse and structurally validate a 6-byte little-endian fragment header.
 * Returns true if valid (`frag_cnt` in 1..LUX_FRAG_MAX_FRAGS,
 * `frag_idx < frag_cnt`, `data_len > 0`).
 */
bool lux_frag_parse_header(const uint8_t *in_buf,
                           size_t in_len,
                           lux_frag_header_t *out_hdr);

/* ── MTU Sizing & Fragmentation Helpers ─────────────────────────────── */

/**
 * Return usable payload bytes per fragment for `bearer_mtu`,
 * or 0 if `bearer_mtu <= LUX_FRAG_HEADER_SIZE`.
 */
uint16_t lux_frag_chunk_size(uint16_t bearer_mtu);

/**
 * Return number of fragments required to transmit `msg_len` bytes over
 * `bearer_mtu`, or 0 if invalid (empty, oversized, MTU too small, or
 * exceeds LUX_FRAG_MAX_FRAGS).
 */
uint8_t lux_frag_count(size_t msg_len, uint16_t bearer_mtu);

/**
 * Encode fragment `frag_idx` of `msg[0..msg_len-1]` for `bearer_mtu` into
 * `out_pdu[0..out_cap-1]`.
 * Returns total encoded PDU bytes (header + chunk <= bearer_mtu), or 0 on error.
 */
size_t lux_frag_encode_one(const uint8_t *msg,
                           size_t msg_len,
                           uint16_t msg_id,
                           uint8_t frag_idx,
                           uint16_t bearer_mtu,
                           uint8_t *out_pdu,
                           size_t out_cap);

/* ── Zero-Heap Reassembly Engine ────────────────────────────────────── */

/**
 * Initialize a fragment reassembler. Passing `timeout_ms == 0` selects
 * LUX_FRAG_DEFAULT_TIMEOUT_MS.
 */
void lux_frag_reasm_init(lux_frag_reassembler_t *ctx, uint32_t timeout_ms);

/** Clear all reassembly slots while preserving the configured timeout. */
void lux_frag_reasm_reset(lux_frag_reassembler_t *ctx);

/** Expire any slot idle for >= timeout_ms at `now_ms`. */
void lux_frag_reasm_gc(lux_frag_reassembler_t *ctx, uint32_t now_ms);

/** Return number of currently active (occupied) reassembly slots. */
uint8_t lux_frag_reasm_active_count(const lux_frag_reassembler_t *ctx);

/**
 * Feed one received fragment PDU into the reassembler.
 *
 * Single-fragment messages (`frag_cnt == 1`) complete immediately via the
 * fast path without consuming a reassembly slot (duplicates for single-fragment
 * messages are expected to be filtered by the mesh dedup cache).
 *
 * Multi-fragment messages (`frag_cnt >= 2`) use the static slot table keyed
 * by `(sender_id, msg_id)`:
 *   - Supports arbitrary out-of-order delivery.
 *   - Duplicate fragments return LUX_FRAG_REASM_DUPLICATE without mutating state
 *     or refreshing the timeout timestamp.
 *   - Completed slots remain marked complete until timeout or eviction so late
 *     duplicate trailing fragments still return LUX_FRAG_REASM_DUPLICATE.
 *   - Rejects malformed, mismatched, oversized, or out-of-bounds fragments
 *     with LUX_FRAG_REASM_INVALID.
 *
 * On LUX_FRAG_REASM_COMPLETE, copies the reassembled message into
 * `out_msg[0..*out_len-1]`. If `out_cap` is smaller than the completed message,
 * returns LUX_FRAG_REASM_INVALID without setting the final fragment bit.
 */
lux_frag_reasm_status_t lux_frag_reasm_feed(lux_frag_reassembler_t *ctx,
                                            uint16_t sender_id,
                                            uint16_t bearer_mtu,
                                            const uint8_t *frag_pdu,
                                            size_t frag_len,
                                            uint32_t now_ms,
                                            uint8_t *out_msg,
                                            size_t out_cap,
                                            size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* LUX_FRAG_H */
