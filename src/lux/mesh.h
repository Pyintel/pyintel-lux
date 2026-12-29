/**
 * Pyintel Lux — Canonical Zero-Heap Mesh Engine Header
 *
 * Portable C/C++17 core (no Arduino.h dependency) shared by both the
 * Arduino library (src/Lux.cpp) and the standalone mesh module (lux-mesh/).
 *
 * Provides:
 *   - Full-frame CRC-16/CCITT-FALSE over mesh envelope + inner header + payload
 *   - Strict bounds-checked frame packing, parsing, and relay hop decrement
 *   - Fixed-size zero-heap (origin_id, seq_num) deduplication ring cache
 *   - Multi-hop loop prevention and TTL enforcement
 *   - CRC-32 UUID hashing and platform-specific Node ID derivation
 */

#ifndef LUX_MESH_H
#define LUX_MESH_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "lux.h"
#include "transport.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LUX_MESH_SYNC_0          0x4D   /* 'M' */
#define LUX_MESH_SYNC_1          0x58   /* 'X' */
#define LUX_MESH_HEADER_SIZE     12
#define LUX_MESH_MIN_PACKET_SIZE (LUX_MESH_HEADER_SIZE + LUX_HEADER_SIZE)
#define LUX_MESH_MAX_PACKET_SIZE (LUX_MESH_HEADER_SIZE + LUX_HEADER_SIZE + LUX_MAX_PAYLOAD_SIZE)

#define LUX_NODE_BROADCAST       0xFFFF
#define LUX_NODE_INVALID         0x0000
#define LUX_MAX_PEERS            16
#define LUX_MAX_HANDLERS         8
#define LUX_DEFAULT_HOP_LIMIT    4
#define LUX_PEER_TIMEOUT_MS      5000
#define LUX_DEDUP_CACHE_SIZE     32
#define LUX_DEDUP_WINDOW_MS      5000

#if defined(__GNUC__) || defined(__clang__)
#define LUX_MESH_PACKED __attribute__((packed))
#elif defined(_MSC_VER)
#define LUX_MESH_PACKED
#pragma pack(push, 1)
#else
#define LUX_MESH_PACKED
#endif

/**
 * 12-Byte Mesh Header Envelope (prepended to inner Lux frame)
 */
typedef struct LUX_MESH_PACKED {
    uint8_t  sync[2];        /* 0x4D 0x58 ('MX')                  */
    uint32_t net_hash;       /* CRC-32 of network UUID string     */
    uint16_t src_node;       /* Sender's unique 16-bit Node ID    */
    uint16_t dst_node;       /* 0xFFFF for broadcast, or unicast  */
    uint8_t  hop_count;      /* TTL / hop limit (decremented)     */
    uint8_t  flags;          /* [7:4]=flags, [3:0]=transport_id   */
} lux_mesh_envelope_t;

#if defined(_MSC_VER)
#pragma pack(pop)
#endif

/** Discovered Peer Node Metadata */
typedef struct LuxPeer {
    uint16_t node_id;              /* Peer's unique 16-bit ID */
    uint8_t  transports;           /* Bitmask of active transports */
    int8_t   rssi;                 /* Best signal strength (-dBm), 0 = wired */
    uint32_t last_seen_ms;         /* Timestamp of last frame */
    uint32_t uptime_ms;            /* Peer's reported uptime */
    uint16_t rx_count;             /* Total frames received from peer */
    uint16_t tx_count;             /* Total frames sent to peer */
    bool     alive;                /* true if heard from within timeout */
} LuxPeer;

/** Symbol Message Handler Callback */
typedef void (*LuxMessageHandler)(uint16_t from_node, uint16_t symbol, const uint8_t *payload, uint8_t len);

/** Handler Slot Entry */
typedef struct {
    uint16_t          symbol_id;
    LuxMessageHandler handler;
} lux_handler_slot_t;

/** Debug Verbosity */
typedef enum {
    LUX_DEBUG_OFF     = 0,
    LUX_DEBUG_ERRORS  = 1,
    LUX_DEBUG_TRAFFIC = 2,
    LUX_DEBUG_FULL    = 3,
} lux_debug_level_t;

/* ── Full-Frame Integrity & Wire Codec Types ─────────────────────── */
typedef enum {
    LUX_FRAME_OK                    =  0,
    LUX_FRAME_ERR_NULL              = -1,
    LUX_FRAME_ERR_TOO_SHORT         = -2,
    LUX_FRAME_ERR_SYNC              = -3,
    LUX_FRAME_ERR_PAYLOAD_TOO_LARGE = -4,
    LUX_FRAME_ERR_TRUNCATED         = -5,
    LUX_FRAME_ERR_CRC               = -6,
    LUX_FRAME_ERR_BUFFER_TOO_SMALL  = -7,
} lux_mesh_frame_status_t;

typedef struct {
    lux_mesh_envelope_t env;
    lux_frame_header_t  inner;
    const uint8_t      *payload;
    uint8_t             payload_len;
    size_t              total_len;
} lux_mesh_parsed_frame_t;

/* ── Zero-Heap Deduplication Ring Cache ──────────────────────────── */
typedef struct {
    uint16_t origin_id;
    uint16_t seq_num;
    uint32_t timestamp_ms;
    bool     valid;
} lux_dedup_entry_t;

typedef struct {
    lux_dedup_entry_t entries[LUX_DEDUP_CACHE_SIZE];
    uint8_t           head;
} lux_dedup_cache_t;

/* ── Canonical Multi-Hop Mesh Routing Core ───────────────────────── */
typedef enum {
    LUX_INGEST_DROP        = 0,
    LUX_INGEST_LOCAL       = (1 << 0),
    LUX_INGEST_RELAY       = (1 << 1),
    LUX_INGEST_LOCAL_RELAY = (LUX_INGEST_LOCAL | LUX_INGEST_RELAY),
} lux_mesh_ingest_action_t;

typedef struct {
    uint32_t          net_hash;
    uint16_t          node_id;
    uint16_t          seq_counter;
    bool              relay_enabled;
    lux_dedup_cache_t dedup;
} lux_mesh_core_t;

/* ── Wire Integrity & Frame Codec Functions ──────────────────────── */

/**
 * Compute full-frame CRC-16/CCITT-FALSE over:
 *   1. Entire 12-byte mesh envelope [0..11]
 *   2. Inner Lux header bytes [0..11] (everything before crc16 field)
 *   3. Entire payload [0..payload_len-1]
 * Returns 0 if frame is NULL, truncated, or payload_len > LUX_MAX_PAYLOAD_SIZE.
 */
uint16_t lux_mesh_compute_crc16(const uint8_t *frame, size_t frame_len);

/**
 * Pack a complete mesh frame (envelope + inner header + payload) and write
 * the full-frame CRC-16 into inner->crc16.
 * Returns total packed byte length, or 0 on invalid arguments / buffer too small.
 */
size_t lux_mesh_pack_frame(uint8_t *out_buf, size_t out_cap,
                           uint32_t net_hash,
                           uint16_t src_node, uint16_t dst_node,
                           uint8_t hop_count, uint8_t flags,
                           uint16_t seq_num, uint16_t symbol_id,
                           uint32_t timestamp_us, uint8_t payload_type,
                           const uint8_t *payload, uint8_t payload_len);

/**
 * Strictly validate and parse a raw mesh frame buffer.
 * Validates buffer length >= LUX_MESH_MIN_PACKET_SIZE + payload_len and
 * payload_len <= LUX_MAX_PAYLOAD_SIZE BEFORE reading header fields or payload,
 * verifies mesh & inner sync bytes, and verifies full-frame CRC-16.
 */
lux_mesh_frame_status_t lux_mesh_parse_frame(const uint8_t *buf, size_t buf_len,
                                             lux_mesh_parsed_frame_t *out_frame);

/**
 * Decrement hop_count in place and recompute full-frame CRC-16 for relay.
 * Returns false if frame is invalid or hop_count == 0 (TTL expired).
 */
bool lux_mesh_prepare_relay(uint8_t *frame_buf, size_t frame_len);

/* ── Deduplication Cache Functions ───────────────────────────────── */
void lux_dedup_init(lux_dedup_cache_t *cache);

/**
 * Check whether (origin_id, seq_num) was already seen within LUX_DEDUP_WINDOW_MS.
 * If unseen, records it in the ring buffer and returns false.
 * If duplicate, returns true.
 */
bool lux_dedup_check_and_record(lux_dedup_cache_t *cache,
                                uint16_t origin_id, uint16_t seq_num,
                                uint32_t now_ms);

/* ── Canonical Mesh Core Functions ───────────────────────────────── */
void lux_mesh_core_init(lux_mesh_core_t *core, uint32_t net_hash, uint16_t node_id);
void lux_mesh_core_set_relay(lux_mesh_core_t *core, bool enable);

/**
 * Process an incoming raw mesh frame through the canonical pipeline:
 *   1. Bounds-checked parse + full-frame CRC-16 verification
 *   2. Network hash match
 *   3. Loop prevention (drops frames with src_node == core->node_id)
 *   4. Multi-hop (origin_id, seq_num) deduplication
 *   5. Local delivery check (dst_node == node_id or broadcast)
 *   6. Relay check (relay_enabled && dst_node != node_id && hop_count > 0);
 *      if relaying, decrements hop_count and updates full-frame CRC-16 in frame_buf.
 *
 * out_parsed (if non-NULL) receives the parsed frame metadata as received
 * (before any in-place relay hop decrement).
 * out_status (if non-NULL) receives the frame parse status.
 */
uint8_t lux_mesh_core_process_rx(lux_mesh_core_t *core,
                                 uint8_t *frame_buf, size_t frame_len,
                                 uint32_t now_ms,
                                 lux_mesh_parsed_frame_t *out_parsed,
                                 lux_mesh_frame_status_t *out_status);

/* ── Hashing & Node ID Utilities ─────────────────────────────────── */

/**
 * Compute CRC-32 of a string (used for Network UUID hash)
 */
uint32_t lux_crc32(const char *str);

/**
 * Generate a unique 16-bit Node ID from hardware identifiers
 */
uint16_t lux_generate_node_id(void);

#ifdef __cplusplus
}
#endif

#endif /* LUX_MESH_H */
