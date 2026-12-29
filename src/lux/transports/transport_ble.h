/**
 * Pyintel Lux - Bluetooth Low Energy (BLE) Multi-Bearer Transport Driver
 * Cross-vendor wireless bridging between Nordic nRF52 (CLUE/Feather) and ESP32/ESP32-S3.
 *
 * Implements zero-heap BLE 4.2 Legacy Advertising fragmentation & reassembly
 * (preserving full Lux mesh frames up to LUX_BLE_MAX_FRAME_SIZE bytes) and a
 * thread-safe / ISR-safe fixed-capacity RX ring buffer.
 */

#ifndef LUX_TRANSPORT_BLE_H
#define LUX_TRANSPORT_BLE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "../transport.h"

#ifdef __cplusplus
#include <atomic>
typedef std::atomic<uint8_t> lux_ble_atomic_u8_t;
#else
typedef volatile uint8_t lux_ble_atomic_u8_t;
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* -- BLE Platform Capability Macros -------------------------------------- */
#if defined(ESP32)
  #define LUX_BLE_HAS_TX                1
  #define LUX_BLE_HAS_RX                1
#elif defined(ARDUINO_NRF52_ADAFRUIT) || defined(NRF52_SERIES) || defined(ARDUINO_ARCH_NRF52)
  #define LUX_BLE_HAS_TX                1
  #define LUX_BLE_HAS_RX                1
#else
  #define LUX_BLE_HAS_TX                0
  #define LUX_BLE_HAS_RX                0
#endif

/* -- BLE Legacy Advertising & Fragmentation Constants -------------------- */
#define LUX_BLE_COMPANY_ID_0            0xFFu
#define LUX_BLE_COMPANY_ID_1            0xFFu

/* Fragment PDU header: ['L', 'B', msg_id, (idx<<4)|total, total_len_lo, total_len_hi] */
#define LUX_BLE_FRAG_MAGIC_0            0x4Cu  /* 'L' */
#define LUX_BLE_FRAG_MAGIC_1            0x42u  /* 'B' */
#define LUX_BLE_FRAG_HEADER_SIZE        6u
#define LUX_BLE_FRAG_MAX_CHUNK          18u    /* Payload bytes per fragment */
#define LUX_BLE_FRAG_MAX_PDU            (LUX_BLE_FRAG_HEADER_SIZE + LUX_BLE_FRAG_MAX_CHUNK) /* 24B */

/* Spec-compliant BLE 4.2 Legacy ADV PDU: 3B Flags + 2B AD hdr + 2B CID + 24B Frag = 31B */
#define LUX_BLE_ADV_MAX_LEN             31u

#define LUX_BLE_MAX_FRAGS               15u    /* 4-bit fragment count (1..15) */
#define LUX_BLE_MAX_FRAME_SIZE          256u   /* Full mesh frame (12B + 14B + <=128B) + margin */
#define LUX_BLE_REASSEMBLY_SLOTS        4u
#define LUX_BLE_REASSEMBLY_TIMEOUT_MS   5000u

/* Power-of-2 RX ring buffer depth */
#define LUX_BLE_RX_QUEUE_SIZE           8u

/* -- Reassembly Types ---------------------------------------------------- */
typedef enum {
    LUX_BLE_REASM_INVALID    = -1,
    LUX_BLE_REASM_INCOMPLETE =  0,
    LUX_BLE_REASM_COMPLETE   =  1,
    LUX_BLE_REASM_DUPLICATE  =  2
} lux_ble_reasm_status_t;

typedef struct {
    bool     active;
    uint16_t sender_tag;
    uint8_t  msg_id;
    uint8_t  frag_total;
    uint16_t total_len;
    uint16_t received_mask;
    uint32_t last_update_ms;
    uint8_t  buf[LUX_BLE_MAX_FRAME_SIZE];
} lux_ble_reasm_slot_t;

typedef struct {
    lux_ble_reasm_slot_t slots[LUX_BLE_REASSEMBLY_SLOTS];
} lux_ble_reassembler_t;

/* -- Thread-Safe / ISR-Safe Fixed-Capacity RX Ring Buffer ---------------- */
typedef struct {
    uint8_t  data[LUX_BLE_MAX_FRAME_SIZE];
    uint16_t len;
    int8_t   rssi;
} lux_ble_rx_packet_t;

typedef struct {
    lux_ble_rx_packet_t slots[LUX_BLE_RX_QUEUE_SIZE];
    lux_ble_atomic_u8_t head;
    lux_ble_atomic_u8_t tail;
    int8_t              last_rssi;
} lux_ble_rx_queue_t;

/* -- Portable, Zero-Heap Framing / Reassembly / Queue API ---------------- */

/** Return number of BLE fragments required for frame_len (1..15), or 0 if invalid. */
uint8_t lux_ble_frag_count(size_t frame_len);

/**
 * Encode fragment `frag_idx` of `frame[0..frame_len-1]` into `out_pdu[0..out_cap-1]`.
 * Returns encoded fragment PDU length (7..24), or 0 on invalid arguments / bounds.
 */
size_t lux_ble_encode_fragment(const uint8_t *frame, size_t frame_len,
                               uint8_t msg_id, uint8_t frag_idx,
                               uint8_t *out_pdu, size_t out_cap);

/**
 * Wrap a fragment PDU into a BLE 4.2 Legacy Advertising packet (Flags + Mfg AD).
 * Returns total ADV bytes written (<= 31), or 0 on invalid arguments / bounds.
 */
size_t lux_ble_build_adv_packet(const uint8_t *frag_pdu, size_t frag_len,
                                uint8_t *out_adv, size_t out_cap);

/**
 * Strictly parse raw BLE Advertising LTV payload to locate a Lux fragment PDU
 * inside Manufacturer Specific Data (AD type 0xFF, Company ID 0xFFFF, magic 'LB').
 * Returns fragment length (7..24) and sets *out_frag_ptr, or 0 if not found / malformed.
 */
size_t lux_ble_extract_adv_fragment(const uint8_t *adv_payload, size_t adv_len,
                                    const uint8_t **out_frag_ptr);

/** Initialize / reset a zero-heap BLE fragment reassembler. */
void lux_ble_reassembler_init(lux_ble_reassembler_t *ctx);

/**
 * Feed one validated fragment PDU into the reassembler.
 * On LUX_BLE_REASM_COMPLETE, copies the full frame into out_frame[0..*out_len-1].
 */
lux_ble_reasm_status_t lux_ble_reassembler_feed(lux_ble_reassembler_t *ctx,
                                                uint16_t sender_tag,
                                                const uint8_t *frag_pdu,
                                                size_t frag_len,
                                                uint32_t now_ms,
                                                uint8_t *out_frame,
                                                size_t out_cap,
                                                size_t *out_len);

/** Initialize / reset a BLE RX ring buffer. */
void lux_ble_rx_queue_init(lux_ble_rx_queue_t *q);

/** Push a complete reassembled frame into the RX ring buffer (returns false if full/invalid). */
bool lux_ble_rx_queue_push(lux_ble_rx_queue_t *q, const uint8_t *data, size_t len, int8_t rssi);

/** Pop the oldest frame from the RX ring buffer (returns bytes copied, or 0 if empty). */
size_t lux_ble_rx_queue_pop(lux_ble_rx_queue_t *q, uint8_t *out_buf, size_t max_len, int8_t *out_rssi);

/** Return current number of queued frames in the RX ring buffer. */
uint8_t lux_ble_rx_queue_count(const lux_ble_rx_queue_t *q);

/* -- Global Lux Transport Instance --------------------------------------- */
extern lux_transport_t lux_transport_ble;

#ifdef __cplusplus
}
#endif

#endif /* LUX_TRANSPORT_BLE_H */
